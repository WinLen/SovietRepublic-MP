// SPDX-License-Identifier: GPL-3.0-only
// Core & Determinism Test Suites (#1, #2, #3, #48, #49, #50).

#include "test_harness.h"
#include "../core/c3d_guards.h"
#include "../core/plugin_conflict.h"
#include "../game/imgui_hook.h"
#include "../transport/lan_discovery.h"
#include "../session/smoke_chaos_poison.h"
#include "../session/smoke_world_probe.h"
#include "../session/weather.h"
#include <mmsystem.h>
#include <mmreg.h>
#include <atomic>
#include <limits>
#include <new>
#include <stdarg.h>
#include <string>
#include <thread>

// ---------------------------------------------------------------------------
// Test 1: RVA Invariants, POD SEH Memory Helpers & Thread-Safe InitOnce Locks
// ---------------------------------------------------------------------------

static bool SubTest_PowerHighAndLateToolStubRegressions()
{
    // 1. All 14 category wrappers are non-zero, pairwise distinct, and match SOVIET64.exe v1.2.0.9.
    static const unsigned int kExpectedWrappers[ROAD_SYNC_CATEGORY_COUNT] = {
        0x3EF150u, 0x3CFEC0u, 0x3D0310u, 0x3D3290u, 0x3F3790u, 0x3F5910u, 0x3D2880u,
        0x3D77E0u, 0x3D9F30u, 0x3CDC90u, 0x3EB000u, 0x3E8190u, 0x3F5ED0u, 0x3EE750u,
    };
    unsigned int seenWrappers[ROAD_SYNC_CATEGORY_COUNT] = {};
    for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
        const unsigned int rva = RoadSync_GetCategoryWrapperRvaForTest(c);
        TEST_CHECK(rva != 0u);
        TEST_CHECK(rva == kExpectedWrappers[c]);
        for (int j = 0; j < c; ++j) {
            TEST_CHECK(seenWrappers[j] != rva);
        }
        seenWrappers[c] = rva;
    }
    TEST_CHECK(RoadSync_GetCategoryWrapperRvaForTest(-1) == 0u);
    TEST_CHECK(RoadSync_GetCategoryWrapperRvaForTest(ROAD_SYNC_CATEGORY_COUNT) == 0u);

    // 2. kToolCalls table has zero duplicates and covers all 187 Late tool dispatch sites.
    TEST_CHECK(SimPatches_AllToolCallSitesUniqueForTest());
    TEST_CHECK(SimPatches_GetToolCallCountForTest() == 187u);

    static const unsigned kAddedToolSites[][2] = {
        { 0x3318ECu, 0x3EE750u }, { 0x331B04u, 0x3EF150u }, { 0x331C30u, 0x3EF150u }, { 0x33208Du, 0x43C3E0u },
        { 0x3321C9u, 0x3CFEC0u }, { 0x3321EFu, 0x3CFEC0u }, { 0x332322u, 0x3D0310u }, { 0x3325F1u, 0x3D77E0u },
        { 0x33263Fu, 0x3D77E0u }, { 0x332666u, 0x3D77E0u }, { 0x33268Du, 0x3D77E0u }, { 0x3326B4u, 0x3D77E0u },
        { 0x332727u, 0x3D77E0u }, { 0x3327C0u, 0x3D9F30u }, { 0x33285Au, 0x3D9F30u }, { 0x332DB7u, 0x1EF1D0u },
        { 0x332DD7u, 0x1F5AE0u }, { 0x333334u, 0x6168F0u }, { 0x33337Au, 0x61F3D0u },
    };
    for (const auto& pair : kAddedToolSites) {
        TEST_CHECK(SimPatches_HasToolCallForTest(pair[0], pair[1]));
    }
    return true;
}

static bool SubTest_PurchaseV1209CaptureRegressions()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 3 mock buildings: [0] depot/customs, [1] customsRub, [2] customsUsd
    std::vector<BYTE> depot(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> cRub(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> cUsd(BUILDING_STRUCT_BYTES, 0);
    *(int*)(depot.data() + 0) = 101;
    *(int*)(cRub.data() + 0)  = 102;
    *(int*)(cUsd.data() + 0)  = 103;
    std::vector<BYTE*> blds = { depot.data(), cRub.data(), cUsd.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, blds);

    // 2 vehicle types: [0] container (cat=9), [1] vanilla truck (cat=1)
    std::vector<BYTE> vtypes(2u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    BYTE* vtCont = vtypes.data() + 0u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* vtTruck = vtypes.data() + 1u * WORLD_VEHICLE_TYPE_STRIDE;
    strcpy_s((char*)(vtCont + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "vehicles/container_iso.ini");
    strcpy_s((char*)(vtTruck + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "vehicles/skoda_706_rth.ini");
    *(unsigned*)(vtCont + VEH_TYPE_CATEGORY_OFFSET) = 9u;
    *(unsigned*)(vtTruck + VEH_TYPE_CATEGORY_OFFSET) = 1u;
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET) = vtypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = vtypes.data() + vtypes.size();

    // Used vehicle market at world + 0x78 (cat 1 record = 0x28 bytes)
    std::vector<BYTE> market(0xC0, 0);
    std::vector<BYTE> usedRec(0x28, 0);
    *(BYTE**)(usedRec.data() + 0) = vtTruck;
    *(double*)(usedRec.data() + 8) = 4.25;
    *(double*)(usedRec.data() + 16) = 9.5;
    *(BYTE**)(market.data() + 0x00) = usedRec.data();
    *(BYTE**)(market.data() + 0x08) = usedRec.data() + usedRec.size();
    *(BYTE**)(world + 0x78) = market.data();

    // Container resource table at world + 0xC350 and lookup vector at world + 0x12928
    std::vector<BYTE> resPool(0x380, 0);
    *(BYTE**)(world + 0xC350) = resPool.data();
    *(BYTE**)(world + 0xC358) = resPool.data() + resPool.size();
    std::vector<BYTE*> rowPtrs = { resPool.data() };
    WriteMockVectorHeader(world + 0x12928, rowPtrs);

    // Root + child window linked through WINDOW_PARENT_OFFSET (+0x6C8)
    std::vector<BYTE> rootWin(0x700, 0);
    std::vector<BYTE> subWin(0x700, 0);
    *(BYTE**)(rootWin.data() + 0x2C0) = cRub.data();
    *(BYTE**)(rootWin.data() + 0x2C8) = cUsd.data();
    subWin[0x20] = 1; // hover
    *(unsigned*)(subWin.data() + 0x23C) = 1u; // RUB purchase
    *(BYTE**)(subWin.data() + 0x240) = depot.data();
    *(unsigned*)(subWin.data() + 0x248) = 14u; // USED_TARGET
    subWin[0x2B8] = 1; // refill
    *(BYTE**)(subWin.data() + 0x6C8) = rootWin.data();

    // Mock v1.2.0.9 stack frame at [rsp+0x68]=win, [rsp+0x70]=type, [rsp+0x7C]=row
    std::vector<BYTE> mockStack(0x100, 0);
    *(BYTE**)(mockStack.data() + 0x68) = subWin.data();
    *(BYTE**)(mockStack.data() + 0x70) = vtTruck;
    *(int*)(mockStack.data() + 0x7C) = 0;

    CONTEXT ctx = {};
    ctx.Rsp = (DWORD64)(uintptr_t)mockStack.data();
    ctx.R14 = (DWORD64)(uintptr_t)world;
    ctx.R12 = (DWORD64)(uintptr_t)vtTruck;
    ctx.Rsi = (DWORD64)(uintptr_t)subWin.data();
    ctx.R13 = 0xDEADBEEFULL; // stale v1.1.1.9 register MUST be ignored
    ctx.Rbx = 0ULL;
    const double rub = 12345.0;
    const double usd = 6789.0;
    const float avail = 0.25f;
    memcpy(&ctx.Xmm9, &rub, sizeof(rub));
    memcpy(&ctx.Xmm10, &usd, sizeof(usd));
    memcpy(&ctx.Xmm8, &avail, sizeof(avail));

    PurchaseMsg msg = {};
    const char* why = "";
    BYTE* outType = nullptr;
    TEST_CHECK(Purchase_CaptureForTest(&ctx, &msg, &why, &outType) == 1);
    TEST_CHECK(outType == vtTruck);
    TEST_CHECK(msg.kind == 1u && msg.typeIndex == 1u);
    TEST_CHECK(msg.depot.place == 0 && msg.depot.id == 101);
    TEST_CHECK(msg.customsRub.place == 1 && msg.customsRub.id == 102);
    TEST_CHECK(msg.customsUsd.place == 2 && msg.customsUsd.id == 103);
    TEST_CHECK(msg.rubles == 12345.0 && msg.dollars == 6789.0 && msg.avail == 0.25f);
    TEST_CHECK(msg.refill == 1 && msg.used == 1);
    TEST_CHECK_NEAR(msg.usedAge, 4.25, 1e-9);
    TEST_CHECK_NEAR(msg.usedAge2, 9.5, 1e-9);

    // Container category == 9 reads row from [rsp+0x7C]
    *(BYTE**)(mockStack.data() + 0x70) = vtCont;
    ctx.R12 = (DWORD64)(uintptr_t)vtCont;
    *(unsigned*)(subWin.data() + 0x248) = 0u;
    TEST_CHECK(Purchase_CaptureForTest(&ctx, &msg, &why, &outType) == 1);
    TEST_CHECK(outType == vtCont && msg.resIndex == 0);

    // kind == 0xB auto-replace resolves both newType ([rsp+0x70]) and targetType (*win+0x240)
    BYTE* targetEntry = vtCont;
    *(unsigned*)(subWin.data() + 0x23C) = 0xBu;
    *(BYTE**)(subWin.data() + 0x240) = (BYTE*)&targetEntry;
    *(BYTE**)(mockStack.data() + 0x70) = vtTruck;
    ctx.R13 = 0ULL;
    TEST_CHECK(Purchase_CaptureForTest(&ctx, &msg, &why, &outType) == 1);
    TEST_CHECK(outType == vtTruck && msg.kind == 0xBu && msg.typeIndex == 1u && msg.resIndex == 0);

    // Wrong world register (R14 != world) refuses with "registers"
    ctx.R14 = 0ULL;
    TEST_CHECK(Purchase_CaptureForTest(&ctx, &msg, &why, &outType) == 2);
    TEST_CHECK(strcmp(why, "registers") == 0);

    // End-to-end Purchase_OnPress: uses capturedType (NOT stale R13=0) for SaveSync_CheckVehicleDlcAllowed
    static const struct { unsigned rva; unsigned char b[16]; } kPurchaseSigs[] = {
        { 0x4033A0, { 0x44,0x89,0x4c,0x24,0x20,0x53,0x56,0x41,0x54,0x41,0x55,0x41,0x56,0x48,0x83,0xec } },
        { 0x64FA50, { 0x48,0x89,0x5c,0x24,0x08,0x48,0x89,0x6c,0x24,0x10,0x48,0x89,0x74,0x24,0x18,0x57 } },
        { 0x7A76D0, { 0x48,0x85,0xd2,0x0f,0x84,0xee,0x01,0x00,0x00,0x48,0x89,0x5c,0x24,0x20,0x57,0x48 } },
        { 0x403E6F, { 0x48,0x83,0xec,0x70,0x48,0xc7,0x45,0xd8,0xfe,0xff,0xff,0xff,0x48,0x89,0x58,0x08 } },
        { 0x420960, { 0x44,0x89,0x4c,0x24,0x20,0x4c,0x89,0x44,0x24,0x18,0x48,0x89,0x54,0x24,0x10,0x48 } },
        { 0x003430, { 0x48,0x89,0x74,0x24,0x10,0x57,0x48,0x83,0xec,0x30,0x48,0x8b,0xfa,0x48,0x8b,0xf1 } },
        { 0x2C7380, { 0x48,0x85,0xd2,0x0f,0x84,0xef,0x05,0x00,0x00,0x4c,0x8b,0xdc,0x4d,0x89,0x43,0x18 } },
        { 0x054960, { 0x48,0x89,0x5c,0x24,0x08,0x57,0x48,0x83,0xec,0x20,0x48,0x8b,0x41,0x08,0x48,0x8b } },
        { 0x409EB0, { 0x40,0x55,0x56,0x57,0x48,0x8d,0xac,0x24,0x70,0xff,0xff,0xff,0x48,0x81,0xec,0x90 } },
        { 0x409930, { 0x48,0x89,0x5c,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x57,0x48,0x83,0xec,0x20,0x48 } },
        { 0x0E42F0, { 0x48,0x83,0xec,0x28,0x4c,0x8b,0x49,0x10,0x4c,0x8b,0xc1,0x48,0x8b,0x51,0x08,0x49 } },
        { 0x68A0B0, { 0x48,0x85,0xd2,0x0f,0x84,0x26,0x01,0x00,0x00,0x57,0x48,0x83,0xec,0x20,0x66,0x0f } },
        { 0x688650, { 0x48,0x85,0xd2,0x0f,0x84,0xde,0x00,0x00,0x00,0x53,0x48,0x83,0xec,0x20,0x48,0x8b } },
        { 0x63C410, { 0x48,0x85,0xd2,0x0f,0x84,0xf0,0x00,0x00,0x00,0x57,0x48,0x83,0xec,0x20,0x8b,0x82 } },
    };
    for (const auto& s : kPurchaseSigs) {
        memcpy(g_mockExeBuffer + s.rva, s.b, sizeof(s.b));
    }
    // Simulate TwoStates H_CreateVehicle 15-byte inline hook at 0x403E60 (RoutinesOk must still pass via 0x403E6F)
    const unsigned char kHookedPrologue15[15] = {
        0xFF, 0x25, 0x00, 0x00, 0x00, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x90
    };
    memcpy(g_mockExeBuffer + 0x403E60, kHookedPrologue15, sizeof(kHookedPrologue15));
    strcpy_s((char*)(vtTruck + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "dlc2/vehicles/biomes_truck.ini");
    *(unsigned*)(subWin.data() + 0x23C) = 1u;
    *(BYTE**)(subWin.data() + 0x240) = depot.data();
    *(unsigned*)(subWin.data() + 0x248) = 0u;
    *(BYTE**)(mockStack.data() + 0x70) = vtTruck;
    ctx.R14 = (DWORD64)(uintptr_t)world;
    ctx.R12 = (DWORD64)(uintptr_t)vtTruck;
    ctx.R13 = 0ULL;
    ctx.Rip = (DWORD64)(uintptr_t)(g_mockExeBuffer + 0x852B08u);
    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");
    SaveSync_SetTestDlcLists("dlc1,dlc2", "dlc1"); // dlc2 unshared -> blocked!
    Commands_SetSession(COMMANDS_HOST);
    Purchase_ResetDiagStatsForTest();
    TEST_CHECK(!Purchase_OnPress(true, &ctx));
    VehicleSyncDiagStats diag = {};
    Purchase_GetDiagStats(&diag);
    TEST_CHECK(diag.purchasesAttempted == 1 && diag.purchasesBlockedDlc == 1);
    Commands_SetSession(COMMANDS_OFF);
    SaveSync_SetTestDlcLists("", "");
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    Purchase_ResetDiagStatsForTest();

    ResetMockWorldMemory();
    return true;
}

static std::string g_capturePricesLogBuf;
static void CapturePricesLogSink(const char* fmt, ...)
{
    if (!fmt) return;
    char buf[512] = {};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    g_capturePricesLogBuf.append(buf);
    g_capturePricesLogBuf.push_back('\n');
}

static bool SubTest_PurchaseCapturePricesEdgeCases()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> depot(BUILDING_STRUCT_BYTES, 0);
    *(int*)(depot.data() + 0) = 301;
    std::vector<BYTE*> blds = { depot.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, blds);

    std::vector<BYTE> vtypes(WORLD_VEHICLE_TYPE_STRIDE, 0);
    strcpy_s((char*)(vtypes.data() + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "vehicles/tatra_148.ini");
    *(unsigned*)(vtypes.data() + VEH_TYPE_CATEGORY_OFFSET) = 1u;
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET) = vtypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = vtypes.data() + vtypes.size();

    std::vector<BYTE> win(0x700, 0);
    win[0x20] = 1;
    *(BYTE**)(win.data() + 0x240) = depot.data();

    std::vector<BYTE> mockStack(0x100, 0);
    *(BYTE**)(mockStack.data() + 0x68) = win.data();
    *(BYTE**)(mockStack.data() + 0x70) = vtypes.data();

    CONTEXT ctx = {};
    ctx.Rsp = (DWORD64)(uintptr_t)mockStack.data();
    ctx.R14 = (DWORD64)(uintptr_t)world;
    ctx.R12 = (DWORD64)(uintptr_t)vtypes.data();
    ctx.Rsi = (DWORD64)(uintptr_t)win.data();
    const double rub = 25000.0;
    const double usd = 0.0;
    memcpy(&ctx.Xmm9, &rub, sizeof(rub));
    memcpy(&ctx.Xmm10, &usd, sizeof(usd));

    g_mockHost.log = &CapturePricesLogSink;
    const float badAvails[3] = {
        std::numeric_limits<float>::quiet_NaN(),
        std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity()
    };

    // kinds 5/6/7 (licence & factory blueprint) must NOT refuse on uninitialized/non-finite xmm8 (avail)
    const unsigned blueprintKinds[3] = { 5u, 6u, 7u };
    for (unsigned k : blueprintKinds) {
        *(unsigned*)(win.data() + 0x23C) = k;
        for (float badAvail : badAvails) {
            memcpy(&ctx.Xmm8, &badAvail, sizeof(badAvail));
            PurchaseMsg msg = {};
            const char* why = "";
            g_capturePricesLogBuf.clear();
            TEST_CHECK(Purchase_CaptureForTest(&ctx, &msg, &why, nullptr) == 1);
            TEST_CHECK(msg.kind == k && msg.avail == 0.0f);
        }
    }

    // kinds 1/2 (vehicle purchases) MUST still refuse non-finite avail and log exact values
    const unsigned vehKinds[2] = { 1u, 2u };
    for (unsigned k : vehKinds) {
        *(unsigned*)(win.data() + 0x23C) = k;
        for (int idx = 0; idx < 2; ++idx) {
            memcpy(&ctx.Xmm8, &badAvails[idx], sizeof(float));
            PurchaseMsg msg = {};
            const char* why = "";
            g_capturePricesLogBuf.clear();
            TEST_CHECK(Purchase_CaptureForTest(&ctx, &msg, &why, nullptr) == 2);
            TEST_CHECK(strcmp(why, "prices") == 0);
            char expectedPrefix[64] = {};
            _snprintf_s(expectedPrefix, sizeof(expectedPrefix), _TRUNCATE, "refused prices (kind=%u ", k);
            TEST_CHECK(g_capturePricesLogBuf.find(expectedPrefix) != std::string::npos);
            TEST_CHECK(g_capturePricesLogBuf.find("rub=25000") != std::string::npos);
            TEST_CHECK(g_capturePricesLogBuf.find("avail=") != std::string::npos);
        }
    }

    // Invalid rubles/dollars on kind 5 still refuses with "prices" and logs exact values
    *(unsigned*)(win.data() + 0x23C) = 5u;
    const float validAvail = 0.0f;
    memcpy(&ctx.Xmm8, &validAvail, sizeof(validAvail));
    const double negRub = -50.0;
    memcpy(&ctx.Xmm9, &negRub, sizeof(negRub));
    PurchaseMsg msgBad = {};
    const char* whyBad = "";
    g_capturePricesLogBuf.clear();
    TEST_CHECK(Purchase_CaptureForTest(&ctx, &msgBad, &whyBad, nullptr) == 2);
    TEST_CHECK(strcmp(whyBad, "prices") == 0);
    TEST_CHECK(g_capturePricesLogBuf.find("refused prices (kind=5 rub=-50 usd=0 ") != std::string::npos);

    g_mockHost.log = &MockHost_Log;
    g_capturePricesLogBuf.clear();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Sub4GbHeapPointersAndDepotCheck()
{
    // Allocate a block below 4 GB (high 32 bits == 0) to simulate Windows x64 sub-4 GB heap addresses.
    void* lowMem = nullptr;
    for (uintptr_t addr = 0x10000000ULL; addr <= 0xEC000000ULL && !lowMem; addr += 0x04000000ULL) {
        lowMem = VirtualAlloc((LPVOID)addr, 0x4000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    if (!lowMem) {
        // Fallback loop in case all strided slots are occupied on the host machine.
        for (uintptr_t addr = 0x10000000ULL; addr <= 0xEFFF0000ULL && !lowMem; addr += 0x00100000ULL) {
            lowMem = VirtualAlloc((LPVOID)addr, 0x4000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        }
    }
    TEST_CHECK(lowMem != nullptr);
    if (!lowMem) return false;

    const uint64_t lowAddr = (uint64_t)(uintptr_t)lowMem;
    TEST_CHECK((lowAddr >> 32) == 0ULL);
    TEST_CHECK(IsPointerLikeX64(lowAddr));
    TEST_CHECK(!IsPointerLikeX64(lowAddr | 1ULL));
    TEST_CHECK(!IsPointerLikeX64(lowAddr | 4ULL));

    BYTE* base = (BYTE*)lowMem;
    memset(base, 0, 0x4000);
    BYTE* lowBld = base;
    BYTE* lowBldType = base + 0x0800;
    BYTE* lowVeh = base + 0x1000;
    BYTE* lowVehType = base + 0x2800;

    *(BYTE**)(lowBld + 0x5B0) = nullptr;
    *(BYTE**)(lowBld + 0x318) = lowBldType;
    *(int32_t*)(lowBldType + BLD_TYPE_CAT_OFF) = 0x0E; // Road depot category
    *(int32_t*)(lowBldType + 0x36C) = 0;

    *(BYTE**)(lowVeh + 0x1748) = lowVehType;
    *(int32_t*)(lowVehType + VEH_TYPE_CATEGORY_OFFSET) = 1;    // Road vehicle category

    TEST_CHECK(SimPatches_TestIsVehicleAtDepotOrStop(lowBld, lowVeh, 0) == 1);
    TEST_CHECK(SimPatches_TestIsVehicleAtDepotOrStop(lowBld, nullptr, 0) == 1);

    TEST_CHECK(VirtualFree(lowMem, 0, MEM_RELEASE) != 0);
    return true;
}

static bool SubTest_LowPtrValidCacheAndRoadSyncOpNew()
{
    void* page = nullptr;
    for (uintptr_t addr = 0x10000000ULL; addr <= 0xEC000000ULL && !page; addr += 0x04000000ULL) {
        page = VirtualAlloc(reinterpret_cast<LPVOID>(addr), 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    if (!page) {
        page = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    TEST_CHECK(page != nullptr);
    if (!page) return false;

    *reinterpret_cast<volatile uint64_t*>(page) = 0xCAFEBABE12345678ULL;
    const uint64_t pAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(page));
    const bool isLow1Tb = ((pAddr >> 32) < 0x100ULL);

    DiagPerfSnapshot snap = {};
    DiagPerf_TakeSnapshot(&snap);
    SafeMem_InvalidatePointerCache();

    for (int i = 0; i < 5000; ++i) {
        TEST_CHECK(SafeMem_IsLowPtrValidCached(pAddr));
        if (isLow1Tb) {
            TEST_CHECK(IsPointerLikeX64(pAddr));
        }
    }
    TEST_CHECK(SafeMem_IsLowPtrValidCached(pAddr + 8ULL));
    DiagPerf_TakeSnapshot(&snap);
    TEST_CHECK(snap.buckets[DIAG_PERF_VIRTUAL_QUERY].count <= 2);

    // Explicit invalidation forces a single VirtualQuery miss on next probe.
    TEST_CHECK(SafeMem_IsLowPtrValidCached(pAddr));
    for (int i = 0; i < 100; ++i) {
        TEST_CHECK(SafeMem_IsLowPtrValidCached(pAddr));
    }
    SafeMem_InvalidatePointerCache();
    TEST_CHECK(SafeMem_IsLowPtrValidCached(pAddr));
    DiagPerf_TakeSnapshot(&snap);
    TEST_CHECK(snap.buckets[DIAG_PERF_VIRTUAL_QUERY].count == 2);

    // Negative results (PAGE_NOACCESS and unmapped) are never cached.
    void* noAccessPage = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    TEST_CHECK(noAccessPage != nullptr);
    const uint64_t noAccessAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(noAccessPage));
    DiagPerf_TakeSnapshot(&snap);
    TEST_CHECK(!SafeMem_IsLowPtrValidCached(noAccessAddr));
    TEST_CHECK(!SafeMem_IsLowPtrValidCached(noAccessAddr));
    TEST_CHECK(!SafeMem_IsLowPtrValidCached(0x00000002DEADBEE0ULL));
    TEST_CHECK(!SafeMem_IsLowPtrValidCached(0x00000002DEADBEE0ULL));
    DiagPerf_TakeSnapshot(&snap);
    TEST_CHECK(snap.buckets[DIAG_PERF_VIRTUAL_QUERY].count == 4);

    // __except fault in SafeReadPod / SafeBytesMatch invalidates the cache.
    TEST_CHECK(SafeMem_IsLowPtrValidCached(pAddr));
    uint64_t dummy = 0;
    TEST_CHECK(!SafeReadPod(noAccessPage, &dummy));
    TEST_CHECK(SafeMem_IsLowPtrValidCached(pAddr));
    DiagPerf_TakeSnapshot(&snap);
    TEST_CHECK(snap.buckets[DIAG_PERF_VIRTUAL_QUERY].count == 2);
    TEST_CHECK(VirtualFree(noAccessPage, 0, MEM_RELEASE) != 0);

    // Post-VirtualFree failure after invalidation.
    TEST_CHECK(SafeMem_IsLowPtrValidCached(pAddr));
    TEST_CHECK(VirtualFree(page, 0, MEM_RELEASE) != 0);
    page = nullptr;
    SafeMem_InvalidatePointerCache();
    TEST_CHECK(!SafeMem_IsLowPtrValidCached(pAddr));
    if (isLow1Tb) {
        TEST_CHECK(!IsPointerLikeX64(pAddr));
    }

    // RoadSync OPERATOR_NEW_RVA (0x890C14) v1.2.0.9 entry signature (byte 15 = 0xCD)
    ResetMockWorldMemory();
    static const unsigned char kExpectedOpNew[16] = {
        0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
        0xD9, 0xEB, 0x21, 0x48, 0x8B, 0xCB, 0xE8, 0xCD
    };
    static const unsigned char kOldOpNew[16] = {
        0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
        0xD9, 0xEB, 0x21, 0x48, 0x8B, 0xCB, 0xE8, 0xD5
    };
    memcpy(g_mockExeBuffer + 0x890C14u, kExpectedOpNew, sizeof(kExpectedOpNew));
    TEST_CHECK(SafeBytesMatch(g_mockExeBuffer + 0x890C14u, kExpectedOpNew, sizeof(kExpectedOpNew)));
    TEST_CHECK(!SafeBytesMatch(g_mockExeBuffer + 0x890C14u, kOldOpNew, sizeof(kOldOpNew)));
    ResetMockWorldMemory();
    return true;
}

extern void DiagLog_ResetCrashHandlersForTest(void);
extern void DiagLog_SetCrashTestSinkForTest(void (*sink)(const char*, unsigned long, uintptr_t, void*), void* ctx);
extern void DiagLog_SetVehLogCountForTest(long count);
extern long DiagLog_InvokeVehForTest(EXCEPTION_POINTERS* ep);
extern long DiagLog_InvokeUefForTest(EXCEPTION_POINTERS* ep, LPTOP_LEVEL_EXCEPTION_FILTER prevUef);
extern void DiagLog_InvokeTerminateBodyForTest(void);
extern long DiagLog_GetFatalCrashLoggedForTest(void);

struct DiagCrashTestState {
    int vehLogs;
    int uefLogs;
    int termLogs;
    int prevUefCalls;
    unsigned long lastUefCode;
    uintptr_t lastUefAddr;
    bool nestedVehOnUef;
    bool nestedVehOnTerm;
    bool throwBadAllocOnTerm;
    EXCEPTION_POINTERS* nestedAvEp;
};
static DiagCrashTestState* g_diagCrashTestState = nullptr;

static LONG WINAPI DiagTest_MockPrevUef(EXCEPTION_POINTERS*)
{
    if (g_diagCrashTestState) ++g_diagCrashTestState->prevUefCalls;
    return EXCEPTION_CONTINUE_SEARCH;
}

static void DiagTest_CrashSink(const char* sourceTag, unsigned long code, uintptr_t addr, void* ctx)
{
    auto* st = static_cast<DiagCrashTestState*>(ctx);
    if (!st || !sourceTag) return;
    if (strcmp(sourceTag, "VEH") == 0) {
        ++st->vehLogs;
    } else if (strcmp(sourceTag, "UEF") == 0) {
        ++st->uefLogs;
        st->lastUefCode = code;
        st->lastUefAddr = addr;
        if (st->nestedVehOnUef && st->nestedAvEp) {
            (void)DiagLog_InvokeVehForTest(st->nestedAvEp);
        }
    } else if (strcmp(sourceTag, "TERMINATE") == 0) {
        ++st->termLogs;
        if (st->nestedVehOnTerm && st->nestedAvEp) {
            (void)DiagLog_InvokeVehForTest(st->nestedAvEp);
        }
        if (st->throwBadAllocOnTerm) {
            throw std::bad_alloc();
        }
    }
}

static EXCEPTION_POINTERS MakeSyntheticEp(EXCEPTION_RECORD& rec, CONTEXT& ctx, DWORD code, uintptr_t addr)
{
    memset(&rec, 0, sizeof(rec));
    memset(&ctx, 0, sizeof(ctx));
    rec.ExceptionCode = code;
    rec.ExceptionAddress = reinterpret_cast<PVOID>(addr);
    EXCEPTION_POINTERS ep = {};
    ep.ExceptionRecord = &rec;
    ep.ContextRecord = &ctx;
    return ep;
}

static bool SubTest_DiagLogCrashHandlerDeduplication()
{
    struct ScopedCrashReset {
        ~ScopedCrashReset()
        {
            g_diagCrashTestState = nullptr;
            DiagLog_ResetCrashHandlersForTest();
        }
    };
    ScopedCrashReset resetGuard;

    DiagCrashTestState st = {};
    g_diagCrashTestState = &st;
    CONTEXT ctx = {};
    EXCEPTION_RECORD recA = {}, recB = {}, recNested = {};
    EXCEPTION_POINTERS nestedEp = MakeSyntheticEp(recNested, ctx, EXCEPTION_ACCESS_VIOLATION, 0x99990000ULL);
    st.nestedAvEp = &nestedEp;

    auto resetCase = [&]() {
        DiagLog_ResetCrashHandlersForTest();
        st.vehLogs = st.uefLogs = st.termLogs = st.prevUefCalls = 0;
        st.lastUefCode = 0;
        st.lastUefAddr = 0;
        st.nestedVehOnUef = st.nestedVehOnTerm = st.throwBadAllocOnTerm = false;
        DiagLog_SetCrashTestSinkForTest(&DiagTest_CrashSink, &st);
    };

    // 1. VEH logs AV -> UEF receiving exact same (code, addr) via copied EXCEPTION_RECORD skips duplicate dump
    resetCase();
    EXCEPTION_POINTERS epVeh = MakeSyntheticEp(recA, ctx, EXCEPTION_ACCESS_VIOLATION, 0x11223344ULL);
    EXCEPTION_POINTERS epUef = MakeSyntheticEp(recB, ctx, EXCEPTION_ACCESS_VIOLATION, 0x11223344ULL);
    TEST_CHECK(DiagLog_InvokeVehForTest(&epVeh) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(st.vehLogs == 1 && st.uefLogs == 0 && DiagLog_GetFatalCrashLoggedForTest() == 0);
    TEST_CHECK(DiagLog_InvokeUefForTest(&epUef, &DiagTest_MockPrevUef) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(st.uefLogs == 0 && st.prevUefCalls == 1 && DiagLog_GetFatalCrashLoggedForTest() == 1);

    // 2. [P1-6] VEH skips 21st AV (cap > 20) even at same address as 20th -> UEF MUST log it (no blind spot)
    resetCase();
    DiagLog_SetVehLogCountForTest(19);
    EXCEPTION_POINTERS epCap = MakeSyntheticEp(recA, ctx, EXCEPTION_ACCESS_VIOLATION, 0x44556677ULL);
    TEST_CHECK(DiagLog_InvokeVehForTest(&epCap) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(st.vehLogs == 1);
    TEST_CHECK(DiagLog_InvokeVehForTest(&epCap) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(st.vehLogs == 1); // 21st skipped by VEH, stale marker cleared
    TEST_CHECK(DiagLog_InvokeUefForTest(&epCap, &DiagTest_MockPrevUef) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(st.uefLogs == 1 && st.lastUefCode == EXCEPTION_ACCESS_VIOLATION &&
               st.lastUefAddr == 0x44556677ULL && st.prevUefCalls == 1);

    // 3. [P1-6] VEH skips AV while t_safeSehDepth > 0 -> unhandled AV reaching UEF MUST still be logged
    resetCase();
    DiagLog_BeginSafeSeh();
    EXCEPTION_POINTERS epSafe = MakeSyntheticEp(recA, ctx, EXCEPTION_ACCESS_VIOLATION, 0x55667788ULL);
    TEST_CHECK(DiagLog_InvokeVehForTest(&epSafe) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(st.vehLogs == 0);
    TEST_CHECK(DiagLog_InvokeUefForTest(&epSafe, &DiagTest_MockPrevUef) == EXCEPTION_CONTINUE_SEARCH);
    DiagLog_EndSafeSeh();
    TEST_CHECK(st.uefLogs == 1 && st.lastUefAddr == 0x55667788ULL && st.prevUefCalls == 1);

    // 4. [P1-7] Cross-handler re-entrancy: nested AV inside UEF dump must NOT re-enter VEH
    resetCase();
    st.nestedVehOnUef = true;
    EXCEPTION_POINTERS epCpp = MakeSyntheticEp(recA, ctx, 0xE06D7363UL, 0x66778899ULL);
    TEST_CHECK(DiagLog_InvokeVehForTest(&epCpp) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(st.vehLogs == 0); // non-fatal VEH code ignored by VEH
    TEST_CHECK(DiagLog_InvokeUefForTest(&epCpp, &DiagTest_MockPrevUef) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(st.uefLogs == 1 && st.vehLogs == 0 && st.prevUefCalls == 1);

    // 5. [P1-7] DiagTerminateHandler OOM throw safety, nested AV guard, and abort() -> UEF/VEH deduplication
    resetCase();
    st.nestedVehOnTerm = true;
    st.throwBadAllocOnTerm = true;
    DiagLog_InvokeTerminateBodyForTest(); // must swallow std::bad_alloc cleanly!
    TEST_CHECK(st.termLogs == 1 && st.vehLogs == 0 && DiagLog_GetFatalCrashLoggedForTest() == 1);
    EXCEPTION_POINTERS epAbort = MakeSyntheticEp(recA, ctx, 0x40000015UL, 0x778899AAULL);
    EXCEPTION_POINTERS epFastFail = MakeSyntheticEp(recB, ctx, 0xC0000409UL, 0x778899BBULL);
    TEST_CHECK(DiagLog_InvokeUefForTest(&epAbort, &DiagTest_MockPrevUef) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(DiagLog_InvokeVehForTest(&epFastFail) == EXCEPTION_CONTINUE_SEARCH);
    DiagLog_InvokeTerminateBodyForTest();
    TEST_CHECK(st.termLogs == 1 && st.uefLogs == 0 && st.vehLogs == 0 && st.prevUefCalls == 1);
    return true;
}

struct DiagLogCaptureEntry_Core {
    std::string cat;
    std::string body;
};

struct DiagLogCaptureGuard_Core {
    std::vector<DiagLogCaptureEntry_Core> entries;
    static void Callback(const char* cat, const char* body, void* ctx)
    {
        auto* self = static_cast<DiagLogCaptureGuard_Core*>(ctx);
        if (self) {
            self->entries.push_back({ cat ? cat : "", body ? body : "" });
        }
    }
    DiagLogCaptureGuard_Core() { DiagLog_SetPrintfTestSinkForTest(&Callback, this); }
    ~DiagLogCaptureGuard_Core() { DiagLog_SetPrintfTestSinkForTest(nullptr, nullptr); }
    DiagLogCaptureGuard_Core(const DiagLogCaptureGuard_Core&) = delete;
    DiagLogCaptureGuard_Core& operator=(const DiagLogCaptureGuard_Core&) = delete;

    bool HasMatch(const char* cat, const char* substr) const
    {
        for (const auto& e : entries) {
            if ((!cat || e.cat == cat) && e.body.find(substr) != std::string::npos) return true;
        }
        return false;
    }

    int CountMatch(const char* cat, const char* substr) const
    {
        int n = 0;
        for (const auto& e : entries) {
            if ((!cat || e.cat == cat) && e.body.find(substr) != std::string::npos) ++n;
        }
        return n;
    }
};

static bool SubTest_DiagLogCrashHandlerEdgeCases()
{
    struct ScopedCrashReset {
        char cleanupCrashLogPath[MAX_PATH] = {};
        ScopedCrashReset()
        {
            const char* gd = DiagLog_GetGameDir();
            if (gd && gd[0]) {
                char p[MAX_PATH] = {};
                _snprintf_s(p, sizeof(p), _TRUNCATE, "%s\\RepublicMP_LastCrash.log", gd);
                if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) {
                    strncpy_s(cleanupCrashLogPath, p, _TRUNCATE);
                }
            }
        }
        ~ScopedCrashReset()
        {
            g_diagCrashTestState = nullptr;
            DiagLog_ResetCrashHandlersForTest();
            if (cleanupCrashLogPath[0]) {
                DeleteFileA(cleanupCrashLogPath);
            }
        }
    };
    ScopedCrashReset resetGuard;
    const char* diagDir = DiagLog_GetGameDir();
    const int expectedCopyOk = (diagDir && diagDir[0]) ? 1 : 0;

    DiagCrashTestState st = {};
    g_diagCrashTestState = &st;
    CONTEXT ctx = {};
    EXCEPTION_RECORD recA = {}, recB = {};

    auto resetWithSink = [&]() {
        DiagLog_ResetCrashHandlersForTest();
        st = {};
        DiagLog_SetCrashTestSinkForTest(&DiagTest_CrashSink, &st);
    };

    // 1. VEH logs AV at addrA, then UEF receives a DIFFERENT addrB -> UEF MUST log it
    resetWithSink();
    EXCEPTION_POINTERS epA = MakeSyntheticEp(recA, ctx, EXCEPTION_ACCESS_VIOLATION, 0x11223344ULL);
    EXCEPTION_POINTERS epB = MakeSyntheticEp(recB, ctx, EXCEPTION_ACCESS_VIOLATION, 0x11223355ULL);
    TEST_CHECK(DiagLog_InvokeVehForTest(&epA) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(st.vehLogs == 1 && DiagLog_GetVehLogCountForTest() == 1);
    TEST_CHECK(DiagLog_InvokeUefForTest(&epB, &DiagTest_MockPrevUef) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(st.uefLogs == 1 && st.lastUefAddr == 0x11223355ULL && st.prevUefCalls == 1);

    // 2. Nested SafeSEH depth (0 -> 1 -> 2 -> 1 -> 0) and underflow guard
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    DiagLog_BeginSafeSeh();
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 1 && DiagLog_IsInSafeSeh() == 1);
    DiagLog_BeginSafeSeh();
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 2);
    DiagLog_EndSafeSeh();
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 1);
    DiagLog_EndSafeSeh();
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0 && DiagLog_IsInSafeSeh() == 0);
    DiagLog_EndSafeSeh();
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);

    // 3. Non-fatal VEH codes (DBG_PRINTEXCEPTION_C / SetThreadName) preserve t_vehLogged & g_vehLogCount
    resetWithSink();
    EXCEPTION_POINTERS epAv = MakeSyntheticEp(recA, ctx, EXCEPTION_ACCESS_VIOLATION, 0x22334455ULL);
    EXCEPTION_POINTERS epDbg = MakeSyntheticEp(recB, ctx, 0x40010006UL, 0x77770000ULL);
    TEST_CHECK(DiagLog_InvokeVehForTest(&epAv) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(DiagLog_GetVehLogCountForTest() == 1);
    TEST_CHECK(DiagLog_InvokeVehForTest(&epDbg) == EXCEPTION_CONTINUE_SEARCH);
    recB.ExceptionCode = 0x406D1388UL;
    TEST_CHECK(DiagLog_InvokeVehForTest(&epDbg) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(DiagLog_GetVehLogCountForTest() == 1);
    EXCEPTION_POINTERS epSame = MakeSyntheticEp(recB, ctx, EXCEPTION_ACCESS_VIOLATION, 0x22334455ULL);
    TEST_CHECK(DiagLog_InvokeUefForTest(&epSame, &DiagTest_MockPrevUef) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(st.uefLogs == 0 && st.prevUefCalls == 1);

    // 4. Null pointer guards on DiagLog_InvokeVehForTest
    resetWithSink();
    EXCEPTION_POINTERS epNullRec = { nullptr, &ctx };
    EXCEPTION_POINTERS epNullCtx = { &recA, nullptr };
    TEST_CHECK(DiagLog_InvokeVehForTest(nullptr) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(DiagLog_InvokeVehForTest(&epNullRec) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(DiagLog_InvokeVehForTest(&epNullCtx) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(DiagLog_GetVehLogCountForTest() == 0);

    // 5. g_vehLogCount boundary (19 -> 20 logged, 20 -> 21 emits one-shot cap line)
    {
        DiagLogCaptureGuard_Core logs;
        resetWithSink();
        DiagLog_SetVehLogCountForTest(19);
        EXCEPTION_POINTERS ep20 = MakeSyntheticEp(recA, ctx, EXCEPTION_ACCESS_VIOLATION, 0x33445566ULL);
        TEST_CHECK(DiagLog_InvokeVehForTest(&ep20) == EXCEPTION_CONTINUE_SEARCH);
        TEST_CHECK(st.vehLogs == 1 && DiagLog_GetVehLogCountForTest() == 20);
        TEST_CHECK(!logs.HasMatch("CRASH", "[VEH] cap_reached=20 further_veh_suppressed=1"));
        TEST_CHECK(DiagLog_InvokeVehForTest(&ep20) == EXCEPTION_CONTINUE_SEARCH);
        TEST_CHECK(st.vehLogs == 1);
        TEST_CHECK(logs.CountMatch("CRASH", "[VEH] cap_reached=20 further_veh_suppressed=1") == 1);
        TEST_CHECK(DiagLog_InvokeVehForTest(&ep20) == EXCEPTION_CONTINUE_SEARCH);
        TEST_CHECK(logs.CountMatch("CRASH", "[VEH] cap_reached=20 further_veh_suppressed=1") == 1);
    }

    // 6. Real non-sink path: VEH must NOT run FlushAndCopyLastCrashLog; UEF MUST run it even when alreadyLoggedByVeh==true
    {
        DiagLogCaptureGuard_Core logs;
        DiagLog_ResetCrashHandlersForTest();
        DiagLog_SetFrameThreadIdForTest(GetCurrentThreadId());
        EXCEPTION_POINTERS epRealAv = MakeSyntheticEp(recA, ctx, EXCEPTION_ACCESS_VIOLATION, 0x00401000ULL);
        recA.NumberParameters = 2;
        recA.ExceptionInformation[0] = 0; // READ
        recA.ExceptionInformation[1] = 0x00001234ULL;
        ctx.Rsp = 0; // skip readable stack pages deterministically
        TEST_CHECK(DiagLog_InvokeVehForTest(&epRealAv) == EXCEPTION_CONTINUE_SEARCH);
        TEST_CHECK(logs.HasMatch("CRASH", "[VEH] EXCEPTION 0xC0000005"));
        TEST_CHECK(logs.HasMatch("CRASH", "Access Violation: READ at address"));
        TEST_CHECK(!logs.HasMatch("CRASH", "[CRASH_FLUSH]"));

        EXCEPTION_POINTERS epRealUef = MakeSyntheticEp(recB, ctx, EXCEPTION_ACCESS_VIOLATION, 0x00401000ULL);
        TEST_CHECK(DiagLog_InvokeUefForTest(&epRealUef, &DiagTest_MockPrevUef) == EXCEPTION_CONTINUE_SEARCH);
        TEST_CHECK(!logs.HasMatch("CRASH", "[UEF] EXCEPTION"));
        char expFlushAv[128] = {};
        _snprintf_s(expFlushAv, sizeof(expFlushAv), _TRUNCATE,
                    "[CRASH_FLUSH] copyOk=%d netSent=0 unsafeCode=0 isFrameThread=1 code=0xC0000005", expectedCopyOk);
        TEST_CHECK(logs.HasMatch("CRASH", expFlushAv));
    }

    // 7. Real non-sink EXCEPTION_STACK_OVERFLOW on non-frame thread: skips stack walk & marks unsafeCode=1 isFrameThread=0
    {
        DiagLogCaptureGuard_Core logs;
        DiagLog_ResetCrashHandlersForTest();
        EXCEPTION_POINTERS epOverflow = MakeSyntheticEp(recA, ctx, EXCEPTION_STACK_OVERFLOW, 0x00402000ULL);
        TEST_CHECK(DiagLog_InvokeUefForTest(&epOverflow, &DiagTest_MockPrevUef) == EXCEPTION_CONTINUE_SEARCH);
        TEST_CHECK(logs.HasMatch("CRASH", "[UEF] EXCEPTION 0xC00000FD"));
        TEST_CHECK(!logs.HasMatch("CRASH", "Stack[00]"));
        char expFlushOvf[128] = {};
        _snprintf_s(expFlushOvf, sizeof(expFlushOvf), _TRUNCATE,
                    "[CRASH_FLUSH] copyOk=%d netSent=0 unsafeCode=1 isFrameThread=0 code=0xC00000FD", expectedCopyOk);
        TEST_CHECK(logs.HasMatch("CRASH", expFlushOvf));
    }
    return true;
}

static int g_corePlanStartCalls = 0;
static BYTE g_corePlanStartSeenAuto = 0xFF;
static __int64 __fastcall CoreTest_MockPlanStart(__int64, unsigned char, unsigned char, __int64, __int64)
{
    ++g_corePlanStartCalls;
    if (g_mockExeBuffer) {
        g_corePlanStartSeenAuto = *(const BYTE*)(g_mockExeBuffer + WORLD_RVA + WORLD_AUTO_SEARCH_OFFICES_OFFSET);
    }
    return 0;
}

static bool SubTest_ReadSegOwnerCoordsAndBuildModeAutoSearch()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    if (!H) TsmBind(&g_mockHost);
    TEST_CHECK(RVA_STD_DEALLOCATE == 0x001A90u);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    *(int*)(world + BUILD_MODE_RUB_OFFSET) = 1;
    *(int*)(world + BUILD_MODE_USD_OFFSET) = 0;
    *(int*)(world + BUILD_MODE_B00_OFFSET) = 70;
    *(int*)(world + BUILD_MODE_B04_OFFSET) = 20;
    *(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) = 1;

    // 1. BuildMode_Read populates autoSearch + hasAutoSearch=1; BuildMode_Describe prints autoSearch
    BuildMode bm1 = BuildMode_Read();
    TEST_CHECK(bm1.rub == 1 && bm1.usd == 0 && bm1.b00 == 70 && bm1.b04 == 20);
    TEST_CHECK(bm1.hasAutoSearch == 1u && bm1.autoSearch == 1u);
    char desc[96] = {};
    BuildMode_Describe(bm1, desc, sizeof(desc));
    TEST_CHECK(strstr(desc, "autoSearch=1") != nullptr);

    // 2. Legacy 4-field aggregate init {0,0,0,0} has hasAutoSearch==0 -> MUST NOT clobber WORLD+0xC838
    BuildMode legacyDef = { 0, 0, 0, 0 };
    TEST_CHECK(legacyDef.hasAutoSearch == 0u);
    BuildMode_Write(legacyDef);
    TEST_CHECK(*(int*)(world + BUILD_MODE_RUB_OFFSET) == 0);
    TEST_CHECK(*(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) == 1u);
    TEST_CHECK(BuildMode_Equal(BuildMode_Read(), legacyDef));

    // 3. When both modes have hasAutoSearch==1, BuildMode_Equal distinguishes autoSearch 0 vs 1
    BuildMode bmAuto0 = bm1;
    bmAuto0.autoSearch = 0u;
    TEST_CHECK(!BuildMode_Equal(bm1, bmAuto0));
    BuildMode_Write(bmAuto0);
    TEST_CHECK(*(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) == 0u);
    TEST_CHECK(BuildMode_Equal(BuildMode_Read(), bmAuto0));

    // 4. RoadSync_ApplyCommandPlanStart mirrors WORLD+0xC838 during replay and restores local value after
    const RoadSyncCategoryInfo* roadInfo = RoadSync_GetCategoryInfo(ROAD_SYNC_CATEGORY_ROAD);
    TEST_CHECK(roadInfo != nullptr);
    std::vector<BYTE> mockRoadNet(0xB00, 0);
    *(BYTE**)(world + roadInfo->managerOffset) = mockRoadNet.data();
    WriteAbsJmp12(g_mockExeBuffer + 0x54BF10u, (void*)&CoreTest_MockPlanStart);

    g_corePlanStartCalls = 0;
    g_corePlanStartSeenAuto = 0xFF;
    *(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) = 0u;
    RoadSyncPlanStartMsg planMsg = {};
    planMsg.category = ROAD_SYNC_CATEGORY_ROAD;
    planMsg.mode = bm1; // hasAutoSearch=1, autoSearch=1
    TEST_CHECK(RoadSync_ApplyCommandPlanStart(planMsg));
    TEST_CHECK(g_corePlanStartCalls == 1 && g_corePlanStartSeenAuto == 1u);
    TEST_CHECK(*(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) == 0u);

    // 5. ReadSegOwnerCoords edge cases & rate-limited [ROAD_SYNC] read_seg_owner_reject logs
    RoadSync_ClearPlannedSegments();
    DiagLogCaptureGuard_Core logs;
    float ox = 0.0f, oz = 0.0f;
    TEST_CHECK(!RoadSync_ReadSegOwnerCoordsForTest(0x3E9LL, &ox, &oz));
    TEST_CHECK(!RoadSync_ReadSegOwnerCoordsForTest(0x100001LL, &ox, &oz));
    TEST_CHECK(logs.HasMatch("WARN", "[ROAD_SYNC] read_seg_owner_reject") && logs.HasMatch("WARN", "reason=bad_seg"));

    std::vector<BYTE> seg(0x200, 0), ownerBld(BUILDING_STRUCT_BYTES, 0), n0(0x60, 0), n1(0x60, 0);
    *(float*)(ownerBld.data() + OBJ_POS_OFFSET) = 111.0f;
    *(float*)(ownerBld.data() + OBJ_POS_OFFSET + 8) = 222.0f;
    *(float*)(n0.data() + 4) = 10.0f; *(float*)(n0.data() + 12) = 20.0f;
    *(float*)(n1.data() + 4) = 30.0f; *(float*)(n1.data() + 12) = 40.0f;
    *(BYTE**)(seg.data() + 0x138) = ownerBld.data();
    *(BYTE**)(seg.data() + 0x20) = n0.data();
    *(BYTE**)(seg.data() + 0x28) = n1.data();

    // Valid ownerBld takes priority over n0/n1
    TEST_CHECK(RoadSync_ReadSegOwnerCoordsForTest((__int64)seg.data(), &ox, &oz));
    TEST_CHECK_NEAR(ox, 111.0f, 1e-4f);
    TEST_CHECK_NEAR(oz, 222.0f, 1e-4f);

    // Low/unmapped ownerBld falls through to valid n0/n1 midpoint
    *(__int64*)(seg.data() + 0x138) = 0x3E9LL;
    TEST_CHECK(RoadSync_ReadSegOwnerCoordsForTest((__int64)seg.data(), &ox, &oz));
    TEST_CHECK_NEAR(ox, 20.0f, 1e-4f);
    TEST_CHECK_NEAR(oz, 30.0f, 1e-4f);

    // NaN/+Inf/-Inf ownerBld falls through to valid n0/n1 midpoint
    *(BYTE**)(seg.data() + 0x138) = ownerBld.data();
    *(float*)(ownerBld.data() + OBJ_POS_OFFSET) = std::numeric_limits<float>::quiet_NaN();
    TEST_CHECK(RoadSync_ReadSegOwnerCoordsForTest((__int64)seg.data(), &ox, &oz));
    TEST_CHECK_NEAR(ox, 20.0f, 1e-4f);
    *(float*)(ownerBld.data() + OBJ_POS_OFFSET) = std::numeric_limits<float>::infinity();
    *(float*)(ownerBld.data() + OBJ_POS_OFFSET + 8) = -std::numeric_limits<float>::infinity();
    TEST_CHECK(RoadSync_ReadSegOwnerCoordsForTest((__int64)seg.data(), &ox, &oz));
    TEST_CHECK_NEAR(ox, 20.0f, 1e-4f);

    // Bad ownerBld + null nodes -> false + reason=bad_owner
    *(__int64*)(seg.data() + 0x138) = 0x3E9LL;
    *(__int64*)(seg.data() + 0x20) = 0;
    *(__int64*)(seg.data() + 0x28) = 0;
    TEST_CHECK(!RoadSync_ReadSegOwnerCoordsForTest((__int64)seg.data(), &ox, &oz));
    TEST_CHECK(logs.HasMatch("WARN", "reason=bad_owner"));

    // Valid n0 + bad n1 -> false + reason=bad_nodes
    *(__int64*)(seg.data() + 0x138) = 0;
    *(BYTE**)(seg.data() + 0x20) = n0.data();
    *(__int64*)(seg.data() + 0x28) = 0x3E9LL;
    TEST_CHECK(!RoadSync_ReadSegOwnerCoordsForTest((__int64)seg.data(), &ox, &oz));
    TEST_CHECK(logs.HasMatch("WARN", "reason=bad_nodes"));

    // n0/n1 with NaN -> false + reason=nonfinite
    *(BYTE**)(seg.data() + 0x28) = n1.data();
    *(float*)(n1.data() + 4) = std::numeric_limits<float>::quiet_NaN();
    TEST_CHECK(!RoadSync_ReadSegOwnerCoordsForTest((__int64)seg.data(), &ox, &oz));
    TEST_CHECK(logs.HasMatch("WARN", "reason=nonfinite"));

    // Rate-limit <= 16/session and reset in RoadSync_ClearPlannedSegments()
    RoadSync_ClearPlannedSegments();
    logs.entries.clear();
    for (int i = 0; i < 24; ++i) {
        TEST_CHECK(!RoadSync_ReadSegOwnerCoordsForTest(0x3E9LL, &ox, &oz));
    }
    TEST_CHECK(logs.CountMatch("WARN", "[ROAD_SYNC] read_seg_owner_reject") == 16);
    RoadSync_ClearPlannedSegments();
    TEST_CHECK(!RoadSync_ReadSegOwnerCoordsForTest(0x3E9LL, &ox, &oz));
    TEST_CHECK(logs.CountMatch("WARN", "[ROAD_SYNC] read_seg_owner_reject") == 17);
    RoadSync_ClearPlannedSegments();
    return true;
}

bool Test_RvaAndSafeMem()
{
    ResetMockWorldMemory();

    // Verify canonical RVAs match AGENTS.md Section 3
    TEST_CHECK(WORLD_RVA == 0xA1EF20);
    TEST_CHECK(VEC_BUILDINGS_BEGIN_RVA == 0xA30AD8);
    TEST_CHECK(VEC_CONSTRUCTIONS_BEGIN_RVA == 0xA30BF8);
    TEST_CHECK(WORKSHOP_MGR_PTR_RVA == 0xA2C368);
    TEST_CHECK(MANAGER_RESET_STATE_OFFSET == 0x408);
    TEST_CHECK(MGR_ROUTE_BEGIN_OFFSET == 0x410);
    TEST_CHECK(HEADER_BIN_DATA_OFFSET == 0x260);
    TEST_CHECK(HEADER_BIN_RECORD_SIZE == 0x80);
    TEST_CHECK(WORLD_WORK_RESOURCE_PTR_OFF == 0xC368);
    TEST_CHECK(WORLD_ECON_TAB_OFFSET == 0xC6FC);
    TEST_CHECK(WORLD_LOANS_OFFSET == 0x10C70);
    TEST_CHECK(WORLD_LOAN_SELECTED_OFFSET == 0x10C88);
    TEST_CHECK(WORLD_LOAN_REPAY_AMOUNT_OFF == 0x10CA8);
    TEST_CHECK(WORLD_LOAN_STATS_OFFSET == 0x117B8);
    TEST_CHECK(RVA_VEC_LOAN_PUSH_BACK == 0x46D480);
    TEST_CHECK(RVA_TAKE_LOAN == 0x4DF5B0);
    TEST_CHECK(RVA_GET_MAX_AVAILABLE_BORROW == 0x4DF7F0);
    TEST_CHECK(RVA_STEP_ONE_LOAN_DAY == 0x4DF900);
    TEST_CHECK(RVA_STEP_ALL_LOANS_DAILY == 0x4DFAD0);
    TEST_CHECK(RVA_CALC_INTEREST_RATE == 0x4DFEF0);
    TEST_CHECK(sizeof(SovietLoan) == 0x28);
    TEST_CHECK(offsetof(SovietLoan, yearInterestRate) == 0x00);
    TEST_CHECK(offsetof(SovietLoan, loanSubType) == 0x0C);
    TEST_CHECK(offsetof(SovietLoan, remainingPrincipal) == 0x14);
    TEST_CHECK(offsetof(SovietLoan, unpaidPenaltyBalance) == 0x18);
    TEST_CHECK(offsetof(SovietLoan, totalPaidSoFar) == 0x24);
    TEST_CHECK(sizeof(LsLoanCommand) == 84);
    TEST_CHECK(RVA_HUD_DRAW_BTN_FRAME == 0x46AA70);
    TEST_CHECK(RVA_MINIMAP_DRAW_CONTENT == 0x4E42F0);
    TEST_CHECK(RVA_MINIMAP_DRAW_BUTTONS == 0x4E63B0);
    TEST_CHECK(WORLD_MINIMAP_PTR_OFFSET == 0xD4A0);
    TEST_CHECK(MINIMAP_TOOLTIP_WSTR_RVA == 0xA2C560);
    TEST_CHECK(HUD_QUAD_STAGE_RVA == 0xA08070);
    TEST_CHECK(HUD_SOLID_TEX_PTR_RVA == 0xA2ABE8);
    TEST_CHECK(HUD_PIN_ICON_TEX_PTR_RVA == 0xA2A460);
    TEST_CHECK(HUD_MAP_CAMERA_TEX_PTR_RVA == 0xA2A868);
    TEST_CHECK_NEAR(MINIMAP_CAMERA_ICON_MAP_FRACTION, 0.15f, 1e-4f);
    TEST_CHECK_NEAR(MINIMAP_CAMERA_ICON_MAX_PX, 70.0f, 1e-4f);
    TEST_CHECK(HUD_QUAD_ROT_RVA == 0xA08318);
    TEST_CHECK(HUD_MIDDLEPOINT_OBJ_RVA == 0xA34D90);
    TEST_CHECK(HUD_FMT_WSTR_RVA == 0x8FD6E0);
    TEST_CHECK(HUD_BASIC_PASS_STR_RVA == 0x8B708C);
    TEST_CHECK(RVA_IAT_CREATE_MANAGED_TEX == 0x8B1518);
    TEST_CHECK(RVA_IAT_HUD_HIT_TEST_QUAD == 0x8B18F0);
    TEST_CHECK(RVA_IAT_HUD_DRAW_QUAD == 0x8B1900);
    TEST_CHECK(RVA_IAT_HUD_GET_MOUSE_POS == 0x8B1908);
    TEST_CHECK(RVA_IAT_TEXT_PRINT_ALL == 0x8B1910);
    TEST_CHECK(RVA_IAT_TEXT_DRAW_W == 0x8B1920);
    TEST_CHECK(RVA_IAT_HUD_END_DRAW == 0x8B1998);
    TEST_CHECK(RVA_IAT_HUD_BEGIN_DRAW == 0x8B19B8);
    TEST_CHECK(WORLD_STUDIOS_BEGIN_OFFSET == 0xD2D0u);
    TEST_CHECK(WORLD_STUDIOS_END_OFFSET == 0xD2D8u);
    TEST_CHECK(STUDIO_BUILDING_OFFSET == 0x150u);
    TEST_CHECK(STUDIO_BROADCAST_SLIDERS_OFFSET == 0x138u);
    TEST_CHECK(BLD_UPBRINGING_SLIDERS_OFFSET == 0x13A0u);
    TEST_CHECK(BLD_MIN_LOYALTY_EMPLOYEES_OFFSET == 0x13D8u);
    TEST_CHECK(BLD_MIN_LOYALTY_CITIZENS_OFFSET == 0x13E0u);
    TEST_CHECK(BLD_ALERT_GOODS_MISSING_OFFSET == 0x126Du);
    TEST_CHECK(BLD_ALERT_MAIN_TOGGLE_OFFSET == 0x1270u);
    TEST_CHECK(BLD_ALERT_FINISHED_OFFSET == 0x0E10u);
    TEST_CHECK(BLD_POLLUTION_ALERT_TOGGLE_OFFSET == 0x0DFCu);
    TEST_CHECK(BLD_POLLUTION_ALERT_THRESH_OFFSET == 0x0E3Cu);
    TEST_CHECK(SETTINGS_FIELD_UPBRINGING == 1002);
    TEST_CHECK(SETTINGS_FIELD_BROADCAST == 1003);
    TEST_CHECK(RVA_CIT_SEVERE_ILLNESS_TICK == 0x874C29u);
    TEST_CHECK(RVA_CIT_SEVERE_ILLNESS_RESUME == 0x874C43u);
    TEST_CHECK(RVA_WATER_HEALTH_STEP == 0x1C9740u);
    TEST_CHECK(RVA_VEHICLE_CARGO_TRADE == 0x6BDD00u);
    TEST_CHECK(RVA_BLD_COUNT_LIMIT_CHECK == 0x61ACF0u);
    TEST_CHECK(RVA_BLD_COUNT_LIMIT_GET == 0x61AD90u);
    TEST_CHECK(RVA_BLD_COUNT_LIMIT_TOOLTIP == 0x7EA697u);
    TEST_CHECK(RVA_BLD_COUNT_LIMIT_TOOLTIP_FOUND == 0x7EA72Au);
    TEST_CHECK(RVA_BLD_COUNT_LIMIT_TOOLTIP_SKIP == 0x7EA930u);

    TEST_CHECK(TwoStates_GetShowMinimapBorders() == true);
    TwoStates_SetShowMinimapBorders(false);
    TEST_CHECK(TwoStates_GetShowMinimapBorders() == false);
    TwoStates_SetShowMinimapBorders(true);
    TEST_CHECK(TwoStates_GetShowMinimapBorders() == true);

    // SafeReadPod / SafeWritePod on valid memory
    uint64_t val = 0;
    uint64_t target = 0x1122334455667788ULL;
    TEST_CHECK(SafeReadPod(&target, &val));
    TEST_CHECK(val == 0x1122334455667788ULL);
    TEST_CHECK(SafeWritePod(&target, 0xAABBCCDDEEFF0011ULL));
    TEST_CHECK(target == 0xAABBCCDDEEFF0011ULL);

    // SafeReadPod / SafeWritePod on nullptr and PAGE_NOACCESS memory (SEH protection)
    TEST_CHECK(!SafeReadPod<uint64_t>(nullptr, &val));
    void* noAccessPage = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    TEST_CHECK(noAccessPage != nullptr);
    TEST_CHECK(!SafeReadPod<uint64_t>(noAccessPage, &val));
    TEST_CHECK(!SafeWritePod<uint64_t>(noAccessPage, 42ULL));
    VirtualFree(noAccessPage, 0, MEM_RELEASE);

    // SafeCountStdVector tests
    std::vector<uint64_t> items = { 10, 20, 30, 40, 50 };
    BYTE vecHdr[24] = {};
    WriteMockVectorHeader(vecHdr, items);
    TEST_CHECK(SafeCountStdVector(vecHdr, sizeof(uint64_t), 100) == 5);
    TEST_CHECK(SafeCountStdVector(vecHdr, sizeof(uint64_t), 3) == 0); // exceeds maxElements

    // Corrupted vector header (end < begin)
    *(uintptr_t*)(vecHdr + 0x00) = 0x2000;
    *(uintptr_t*)(vecHdr + 0x08) = 0x1000;
    TEST_CHECK(SafeCountStdVector(vecHdr, sizeof(uint64_t), 100) == 0);

    // Invariant #12: IsPointerLikeX64 including low Windows x64 heap segments (v >= 0x00100000 && high < 0x100, including < 4 GB)
    TEST_CHECK(!IsPointerLikeX64(0ULL));
    TEST_CHECK(!IsPointerLikeX64(100ULL));
    TEST_CHECK(!IsPointerLikeX64(0x00000000FFFFFFFFULL)); // two 32-bit ints/floats with high == 0
    TEST_CHECK(IsPointerLikeX64((uint64_t)(uintptr_t)&target));

    // Unmapped low-heap address (high == 2, but not committed) -> must return false
    TEST_CHECK(!IsPointerLikeX64(0x00000002deadbeefULL & ~3ULL));

    TEST_CHECK(SubTest_Sub4GbHeapPointersAndDepotCheck());
    void* lowPage = nullptr;
    for (uintptr_t hi = 1; hi < 0x100 && !lowPage; ++hi) {
        lowPage = VirtualAlloc((LPVOID)(hi << 32), 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    if (lowPage) {
        *(uint64_t*)lowPage = 0x12345678ULL;
        TEST_CHECK(IsPointerLikeX64((uint64_t)(uintptr_t)lowPage));
        VirtualFree(lowPage, 0, MEM_RELEASE);
    }

    // Multithreaded stress test of TsmEnsureCriticalSection + TsmScopedCsLock
    static INIT_ONCE s_testOnce = INIT_ONCE_STATIC_INIT;
    static CRITICAL_SECTION s_testCs;
    int sharedCounter = 0;
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&]() {
            for (int k = 0; k < 1000; ++k) {
                TsmScopedCsLock guard(&s_testOnce, &s_testCs);
                ++sharedCounter;
            }
        });
    }
    for (auto& th : threads) th.join();
    TEST_CHECK(sharedCounter == 8000);

    // SafeBytesMatch & TsmCheckRoutineTable tests
    const unsigned char pattern[4] = { 0x48, 0x89, 0x5C, 0x24 };
    memcpy(g_mockExeBuffer + 0x12340, pattern, 4);
    TEST_CHECK(SafeBytesMatch(g_mockExeBuffer + 0x12340, pattern, 4));
    TEST_CHECK(!SafeBytesMatch(g_mockExeBuffer + 0x12341, pattern, 4));
    TEST_CHECK(!SafeBytesMatch(nullptr, pattern, 4));

    const TsmRoutineSig sigs[1] = { { 0x12340, { 0x48, 0x89, 0x5C, 0x24 }, 4 } };
    int sigCache = -1;
    unsigned badRva = 0;
    TEST_CHECK(TsmCheckRoutineTable(g_mockExeBuffer, &sigCache, sigs, 1, &badRva));
    TEST_CHECK(sigCache == 1 && badRva == 0);
    g_mockExeBuffer[0x12340] = 0x90;
    sigCache = -1;
    TEST_CHECK(!TsmCheckRoutineTable(g_mockExeBuffer, &sigCache, sigs, 1, &badRva));
    TEST_CHECK(sigCache == 0 && badRva == 0x12340);

    // SafeIsWorldLoaded & SafeIsToolGuardBusy tests
    TEST_CHECK(!SafeIsWorldLoaded(g_mockExeBuffer));
    std::vector<BYTE*> dummyBlds = { g_mockExeBuffer + 0x2000 };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_RVA + WORLD_BUILDINGS_OFFSET, dummyBlds);
    TEST_CHECK(SafeIsWorldLoaded(g_mockExeBuffer));
    dummyBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_RVA + WORLD_BUILDINGS_OFFSET, dummyBlds);

    BYTE* worldPtr = g_mockExeBuffer + WORLD_RVA;
    TEST_CHECK(!SafeIsToolGuardBusy((uintptr_t)worldPtr));
    worldPtr[TOOL_GUARD2_OFFSET] = 1;
    TEST_CHECK(SafeIsToolGuardBusy((uintptr_t)worldPtr));
    worldPtr[TOOL_GUARD2_OFFSET] = 0;
    TEST_CHECK(!SafeIsToolGuardBusy((uintptr_t)worldPtr));

    // Cold-start concurrent SaveSync_GetLocalDllCrc() race test (first call in process)
    {
        std::atomic<int> ready{ 0 };
        std::atomic<bool> go{ false };
        unsigned int crcs[8] = {};
        std::vector<std::thread> crcThreads;
        for (int t = 0; t < 8; ++t) {
            crcThreads.emplace_back([&, t]() {
                ready.fetch_add(1, std::memory_order_acq_rel);
                while (!go.load(std::memory_order_acquire)) {
                    YieldProcessor();
                }
                crcs[t] = SaveSync_GetLocalDllCrc();
            });
        }
        while (ready.load(std::memory_order_acquire) < 8) {
            Sleep(0);
        }
        go.store(true, std::memory_order_release);
        for (auto& th : crcThreads) {
            th.join();
        }
        TEST_CHECK(crcs[0] != 0u);
        for (int t = 1; t < 8; ++t) {
            TEST_CHECK(crcs[t] == crcs[0]);
        }
    }

    // Lock-free QPC profiler, timer resolution probe, and SteamP2P perf query checks
    {
        DiagPerfSnapshot drain = {};
        DiagPerf_TakeSnapshot(&drain);

        DiagPerf_Record(DIAG_PERF_EARLY, 1000);
        DiagPerf_Record(DIAG_PERF_EARLY, 3000);
        DiagPerf_RecordVirtualQuery(2000);
        DiagPerf_RecordMalloc(4096);
        DiagPerf_RecordMalloc(8192);

        DiagPerfSnapshot snap = {};
        DiagPerf_TakeSnapshot(&snap);
        TEST_CHECK(snap.buckets[DIAG_PERF_EARLY].count == 2);
        TEST_CHECK(snap.buckets[DIAG_PERF_EARLY].totalMs > 0.0);
        TEST_CHECK(snap.buckets[DIAG_PERF_EARLY].avgMs > 0.0);
        TEST_CHECK(snap.buckets[DIAG_PERF_EARLY].maxMs >= snap.buckets[DIAG_PERF_EARLY].avgMs);
        TEST_CHECK(snap.buckets[DIAG_PERF_VIRTUAL_QUERY].count >= 1);
        TEST_CHECK(snap.mallocCalls >= 2);
        TEST_CHECK(snap.mallocBytes >= 12288);
        TEST_CHECK(snap.winTimerResMs > 0.0 && snap.winTimerResMs <= 20.0);

        DiagPerfSnapshot cleared = {};
        DiagPerf_TakeSnapshot(&cleared);
        TEST_CHECK(cleared.buckets[DIAG_PERF_EARLY].count == 0);
        TEST_CHECK(cleared.mallocCalls == 0);
        TEST_CHECK(cleared.mallocBytes == 0);

        const double timerMs = DiagLog_QueryTimerResolutionMs();
        TEST_CHECK(timerMs > 0.0 && timerMs <= 20.0);

        bool p2pConn = true, p2pRelay = true;
        int32_t p2pQueued = -1;
        SteamP2P_GetPerfStats(&p2pConn, &p2pRelay, &p2pQueued);
        TEST_CHECK(!p2pConn && !p2pRelay && p2pQueued == 0);
    }

    // Phase 0 telemetry: new buckets, batch recording, formatting, and SimPatches_WaitRender(false)
    {
        DiagPerfSnapshot drain = {};
        DiagPerf_TakeSnapshot(&drain);

        const DiagPerfBucket newBuckets[] = {
            DIAG_PERF_INTERFRAME_GAP,
            DIAG_PERF_PREPARE_NATIVE,
            DIAG_PERF_PREPARE_MOD,
            DIAG_PERF_BEFORE_AFTER_EARLY,
            DIAG_PERF_PRIVATE_LATE,
            DIAG_PERF_UI_SWITCHES,
            DIAG_PERF_MALLOC_ZERO,
        };
        for (DiagPerfBucket b : newBuckets) {
            const int64_t cnt = (b == DIAG_PERF_MALLOC_ZERO) ? 256 : 4;
            const int64_t tot = (b == DIAG_PERF_MALLOC_ZERO) ? 64000 : 10000;
            const int64_t mx  = (b == DIAG_PERF_MALLOC_ZERO) ? 1000 : 4000;
            DiagPerf_RecordBatch(b, cnt, tot, mx);
        }
        DiagPerf_RecordBatch(DIAG_PERF_TS_ECON_HOOK, 5, 10000, 4000);
        // Boundary checks: count<=0, invalid bucket, negative ticks
        DiagPerf_RecordBatch(DIAG_PERF_INTERFRAME_GAP, 0, 999, 999);
        DiagPerf_RecordBatch(DIAG_PERF_BUCKET_COUNT, 1, 100, 100);
        DiagPerf_RecordBatch(DIAG_PERF_PRIVATE_LATE, 1, -50, -50);
        DiagPerf_RecordMallocBatch(256, 65536);
        DiagPerf_RecordMalloc(4096);

        SimPatches_WaitRender(true);
        SimPatches_WaitRender(false);

        DiagPerfSnapshot snap = {};
        DiagPerf_TakeSnapshot(&snap);
        TEST_CHECK(snap.buckets[DIAG_PERF_WAIT_RENDER].count == 0);
        TEST_CHECK(snap.buckets[DIAG_PERF_INTERFRAME_GAP].count == 4);
        TEST_CHECK(snap.buckets[DIAG_PERF_PREPARE_NATIVE].count == 4);
        TEST_CHECK(snap.buckets[DIAG_PERF_PREPARE_MOD].count == 4);
        TEST_CHECK(snap.buckets[DIAG_PERF_BEFORE_AFTER_EARLY].count == 4);
        TEST_CHECK(snap.buckets[DIAG_PERF_PRIVATE_LATE].count == 5);
        TEST_CHECK(snap.buckets[DIAG_PERF_UI_SWITCHES].count == 4);
        TEST_CHECK(snap.buckets[DIAG_PERF_MALLOC_ZERO].count == 256);
        TEST_CHECK(snap.buckets[DIAG_PERF_TS_ECON_HOOK].count == 5);
        TEST_CHECK_NEAR(snap.buckets[DIAG_PERF_TS_ECON_HOOK].avgMs,
                        snap.buckets[DIAG_PERF_TS_ECON_HOOK].totalMs / 5.0, 1e-9);
        TEST_CHECK(snap.buckets[DIAG_PERF_TS_ECON_HOOK].maxMs > 0.0);
        TEST_CHECK(snap.mallocCalls >= 257);
        TEST_CHECK(snap.mallocBytes >= 65536 + 4096);

        char mainLine[1024] = {};
        char rndLine[2048] = {};
        DiagLog_FormatPerfMainLine(snap, mainLine, sizeof(mainLine));
        DiagLog_FormatPerfRndLine(snap, false, true, 128, rndLine, sizeof(rndLine));
        TEST_CHECK(strstr(mainLine, "PerfMain:") != nullptr);
        TEST_CHECK(strstr(mainLine, "tsHook=") != nullptr);
        TEST_CHECK(strstr(mainLine, "ms/") != nullptr);
        TEST_CHECK(strstr(mainLine, "us(n=5)") != nullptr);
        TEST_CHECK(strstr(rndLine, "PerfRnd: fg=") != nullptr);
        TEST_CHECK(strstr(rndLine, "uiSw=") != nullptr);
        TEST_CHECK(strstr(rndLine, "gap=") != nullptr);
        TEST_CHECK(strstr(rndLine, "prepNat=") != nullptr);
        TEST_CHECK(strstr(rndLine, "prepMod=") != nullptr);
        TEST_CHECK(strstr(rndLine, "baEarly=") != nullptr);
        TEST_CHECK(strstr(rndLine, "privLate=") != nullptr);
        TEST_CHECK(strstr(rndLine, "mzEst=") != nullptr);
        TEST_CHECK(strstr(rndLine, "P2P(conn=0 relay=1 sendQ=128B)") != nullptr);

        // Zero-count snapshot must not emit NaN/Inf
        DiagPerfSnapshot zeroSnap = {};
        DiagLog_FormatPerfMainLine(zeroSnap, mainLine, sizeof(mainLine));
        DiagLog_FormatPerfRndLine(zeroSnap, false, false, 0, rndLine, sizeof(rndLine));
        TEST_CHECK(strstr(mainLine, "tsHook=0.0ms/0.00us(n=0)") != nullptr);
        TEST_CHECK(strstr(rndLine, "fg=0 ") != nullptr);
        TEST_CHECK(strstr(mainLine, "nan") == nullptr && strstr(mainLine, "inf") == nullptr);
        TEST_CHECK(strstr(rndLine, "nan") == nullptr && strstr(rndLine, "inf") == nullptr);
    }

    if (!SubTest_PowerHighAndLateToolStubRegressions()) return false;
    if (!SubTest_PurchaseV1209CaptureRegressions()) return false;
    if (!SubTest_PurchaseCapturePricesEdgeCases()) return false;
    if (!SubTest_LowPtrValidCacheAndRoadSyncOpNew()) return false;
    if (!SubTest_DiagLogCrashHandlerDeduplication()) return false;
    if (!SubTest_DiagLogCrashHandlerEdgeCases()) return false;
    if (!SubTest_ReadSegOwnerCoordsAndBuildModeAutoSearch()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Test 2: World Object References (WorldRefs: Buildings, Constructions, Vehicles, Lines, Nodes)
// ---------------------------------------------------------------------------

bool Test_WorldRefs()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // Create 2 completed buildings (list 0 at WORLD_BUILDINGS_OFFSET = 0x11BB0)
    // and 2 unfinished/demolition constructions (list 1 at WORLD_CONSTRUCTIONS_OFFSET = 0x11CD0)
    std::vector<BYTE> bld0(128, 0), bld1(128, 0), con0(128, 0), con1(128, 0);
    *(unsigned*)bld0.data() = 1001u;
    *(unsigned*)bld1.data() = 1002u;
    *(unsigned*)con0.data() = 2001u;
    *(unsigned*)con1.data() = 2002u;

    std::vector<BYTE*> bldVec = { bld0.data(), bld1.data() };
    std::vector<BYTE*> conVec = { con0.data(), con1.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conVec);

    RouteRef refB1 = kNoRef, refC1 = kNoRef;
    TEST_CHECK(Ref_Building((U64)bld1.data(), refB1));
    TEST_CHECK(refB1.list == 0 && refB1.place == 1 && refB1.check == 1002u);
    TEST_CHECK(Ref_BuildingAt(refB1) == (U64)bld1.data());

    TEST_CHECK(Ref_Building((U64)con1.data(), refC1));
    TEST_CHECK(refC1.list == 1 && refC1.place == 1 && refC1.check == 2002u);
    TEST_CHECK(Ref_BuildingAt(refC1) == (U64)con1.data());

    // Tamper check ID -> Ref_BuildingAt must reject
    RouteRef badRef = refB1;
    badRef.check = 9999u;
    TEST_CHECK(Ref_BuildingAt(badRef) == 0);
    badRef = refB1;
    badRef.place = 5;
    TEST_CHECK(Ref_BuildingAt(badRef) == 0);

    // Vehicles (WORLD_VEHICLES_OFFSET = 0x128C0, ID at +0x04)
    std::vector<BYTE> veh0(64, 0), veh1(64, 0);
    *(unsigned*)(veh0.data() + VEH_ID_OFFSET) = 501u;
    *(unsigned*)(veh1.data() + VEH_ID_OFFSET) = 502u;
    std::vector<BYTE*> vehVec = { veh0.data(), veh1.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehVec);

    RouteRef refV = kNoRef;
    TEST_CHECK(Ref_Vehicle((U64)veh1.data(), refV));
    TEST_CHECK(refV.place == 1 && refV.check == 502u);
    TEST_CHECK(Ref_VehicleAt(refV) == (U64)veh1.data());

    // Lines (WORLD_LINES_OFFSET = 0x128B0 points to a lines manager with 2 vectors at +0x00 and +0x18)
    std::vector<BYTE> lineMgr(0x40, 0), lineObj(32, 0);
    *(unsigned*)(lineObj.data() + 4) = 77u;
    *(unsigned*)(lineObj.data() + 8) = 88u;
    std::vector<BYTE*> lineList1 = { lineObj.data() };
    WriteMockVectorHeader(lineMgr.data() + 0x18, lineList1);
    *(BYTE**)(world + WORLD_LINES_OFFSET) = lineMgr.data();

    RouteRef refL = kNoRef;
    TEST_CHECK(Ref_Line((U64)lineObj.data(), refL));
    TEST_CHECK(refL.list == 1 && refL.place == 0);
    TEST_CHECK(Ref_LineAt(refL) == (U64)lineObj.data());

    // Nodes (road network at world + 0xF908, rail network at world + 0xFAC0, node vector at +0x298)
    std::vector<BYTE> railNet(0x300, 0), nodeObj(32, 0);
    *(unsigned*)(nodeObj.data() + 4)   = 0x41200000u; // float X
    *(unsigned*)(nodeObj.data() + 0xC) = 0x42200000u; // float Z
    std::vector<BYTE*> nodeVec = { nodeObj.data() };
    WriteMockVectorHeader(railNet.data() + 0x298, nodeVec);
    *(BYTE**)(world + 0xFAC8) = railNet.data();

    RouteRef refN = kNoRef;
    TEST_CHECK(Ref_Node((U64)nodeObj.data(), refN));
    TEST_CHECK(refN.list == 0xFAC8 && refN.place == 0);
    TEST_CHECK(Ref_NodeAt(refN) == (U64)nodeObj.data());
    TEST_CHECK(Ref_NodeCheck((U64)nodeObj.data()) == refN.check);

    // Ref_SetStandInVector, Ref_IndexInVector, Ref_AtVectorIndex
    BYTE standIn[24] = {};
    U64 ptrArray[3] = { 0x1001, 0x1002, 0x1003 };
    Ref_SetStandInVector(standIn, ptrArray, sizeof(ptrArray));
    TEST_CHECK(Ref_IndexInVector((U64)standIn, 0x1002) == 1u);
    TEST_CHECK(Ref_IndexInVector((U64)standIn, 0x9999) == 0xFFFFFFFFu);
    TEST_CHECK(Ref_AtVectorIndex((U64)standIn, 2u) == 0x1003ULL);
    TEST_CHECK(Ref_AtVectorIndex((U64)standIn, 3u) == 0ULL);

    // Ref_DefPtr and Ref_DefPtrAt (Resource stride 0x340 and VehicleType stride 0xA0C8)
    std::vector<BYTE> fakeResources(WORLD_RESOURCE_STRIDE * 4, 0);
    std::vector<BYTE> fakeVehTypes(WORLD_VEHICLE_TYPE_STRIDE * 3, 0);
    *(U64*)(world + WORLD_RESOURCES_OFFSET)     = (U64)fakeResources.data();
    *(U64*)(world + WORLD_RESOURCES_OFFSET + 8) = (U64)(fakeResources.data() + fakeResources.size());
    *(U64*)(world + WORLD_VEHICLE_TYPES_OFFSET)     = (U64)fakeVehTypes.data();
    *(U64*)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = (U64)(fakeVehTypes.data() + fakeVehTypes.size());

    unsigned char defTag = 99;
    unsigned defIdx = 99;
    U64 resolvedDef = 123;
    TEST_CHECK(Ref_DefPtr(0, defTag, defIdx) && defTag == 0 && defIdx == 0);
    TEST_CHECK(Ref_DefPtrAt(0, 0, resolvedDef) && resolvedDef == 0);

    U64 res2Ptr = (U64)(fakeResources.data() + 2 * WORLD_RESOURCE_STRIDE);
    TEST_CHECK(Ref_DefPtr(res2Ptr, defTag, defIdx) && defTag == 1 && defIdx == 2u);
    TEST_CHECK(Ref_DefPtrAt(defTag, defIdx, resolvedDef) && resolvedDef == res2Ptr);

    U64 vt1Ptr = (U64)(fakeVehTypes.data() + 1 * WORLD_VEHICLE_TYPE_STRIDE);
    TEST_CHECK(Ref_DefPtr(vt1Ptr, defTag, defIdx) && defTag == 2 && defIdx == 1u);
    TEST_CHECK(Ref_DefPtrAt(defTag, defIdx, resolvedDef) && resolvedDef == vt1Ptr);

    // Unaligned pointer inside Resource table and out-of-bounds index must fail
    TEST_CHECK(!Ref_DefPtr(res2Ptr + 4, defTag, defIdx));
    TEST_CHECK(!Ref_DefPtrAt(1, 10, resolvedDef));

    // Tag 3: Heap-allocated utility & waste Resource* pointer slots at WORLD_RES_PTR_SLOTS_BEGIN_OFF .. END_OFF
    // (e.g. waste_toxic at world + 0xC400 -> slot index (0xC400 - 0xC360) / 8 = 39)
    std::vector<BYTE> fakeWasteToxic(WORLD_RESOURCE_STRIDE, 0);
    strcpy_s((char*)fakeWasteToxic.data(), 32, "waste_toxic");
    const unsigned kToxicSlotIdx = (0xC4A0u - WORLD_RES_PTR_SLOTS_BEGIN_OFF) / 8u;
    *(U64*)(world + WORLD_RES_PTR_SLOTS_BEGIN_OFF + (size_t)kToxicSlotIdx * 8u) = (U64)fakeWasteToxic.data();
    TEST_CHECK(Ref_DefPtr((U64)fakeWasteToxic.data(), defTag, defIdx) && defTag == 3 && defIdx == kToxicSlotIdx);
    TEST_CHECK(Ref_DefPtrAt(defTag, defIdx, resolvedDef) && resolvedDef == (U64)fakeWasteToxic.data());
    TEST_CHECK(!Ref_DefPtrAt(3, 999, resolvedDef));

    // Tag 4: Waste resource vector at WORLD_WASTE_RESOURCES_OFFSET (world + 0x12060)
    std::vector<BYTE> fakeWasteOther(WORLD_RESOURCE_STRIDE, 0);
    strcpy_s((char*)fakeWasteOther.data(), 32, "waste_other");
    std::vector<BYTE*> wasteVec = { fakeWasteToxic.data(), fakeWasteOther.data() };
    WriteMockVectorHeader(world + WORLD_WASTE_RESOURCES_OFFSET, wasteVec);
    TEST_CHECK(Ref_DefPtr((U64)fakeWasteOther.data(), defTag, defIdx) && defTag == 4 && defIdx == 1u);
    TEST_CHECK(Ref_DefPtrAt(defTag, defIdx, resolvedDef) && resolvedDef == (U64)fakeWasteOther.data());
    TEST_CHECK(!Ref_DefPtrAt(4, 10, resolvedDef));

    bldVec.clear(); conVec.clear(); wasteVec.clear();
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conVec);
    WriteMockVectorHeader(world + WORLD_WASTE_RESOURCES_OFFSET, wasteVec);
    *(U64*)(world + WORLD_RES_PTR_SLOTS_BEGIN_OFF + (size_t)kToxicSlotIdx * 8u) = 0;
    *(BYTE**)(world + 0xFAC8) = nullptr;
    *(U64*)(world + WORLD_RESOURCES_OFFSET) = 0;
    *(U64*)(world + WORLD_RESOURCES_OFFSET + 8) = 0;
    *(U64*)(world + WORLD_VEHICLE_TYPES_OFFSET) = 0;
    *(U64*)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = 0;

    return true;
}

// ---------------------------------------------------------------------------
// Test 3: Deterministic State Hashing (StateHash_Compute & Per-Object Records)
// ---------------------------------------------------------------------------

bool Test_StateHash()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    *(int*)(world + WORLD_DAY_OFFSET)        = 145;
    *(int*)(world + WORLD_YEAR_OFFSET)       = 1965;
    *(float*)(world + WORLD_PROGRESS_OFFSET) = 0.375f;
    *(double*)(world + WORLD_USD_OFFSET)     = 250000.0;
    *(double*)(world + WORLD_RUB_OFFSET)     = 1500000.0;

    // Construct a mock building with 1 storage slot containing 1 resource entry {"steel", 42.5f}
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> slot(BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> entry(0x10, 0);
    const char* steelName = "steel";
    *(const char**)(entry.data() + 0x00) = steelName;
    *(float*)(entry.data() + 0x08)       = 42.5f;

    // Slot is a vector of 0x10-byte entries at slot + 0x00
    *(BYTE**)(slot.data() + 0x00) = entry.data();
    *(BYTE**)(slot.data() + 0x08) = entry.data() + 0x10;

    *(int*)(bld.data() + 0x00)                  = 10;     // index
    *(float*)(bld.data() + BLD_PROGRESS_OFFSET) = 1.0f;   // finished
    *(float*)(bld.data() + BLD_PRODUCED_OFFSET) = 120.0f; // produced
    *(BYTE**)(bld.data() + BLD_STORAGE_OFFSET)       = slot.data();
    *(BYTE**)(bld.data() + BLD_STORAGE_OFFSET + 0x8) = slot.data() + BLD_STORAGE_SLOT_SIZE;

    std::vector<BYTE*> bldVec = { bld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    // Construct a mock vehicle
    std::vector<BYTE> veh(VEHICLE_STRUCT_BYTES, 0);
    *(int*)(veh.data() + VEH_ID_OFFSET)        = 7;
    *(int*)(veh.data() + VEH_SCHED_IDX_OFFSET) = 2;
    *(float*)(veh.data() + VEH_POS_OFFSET + 0) = 125.0f;
    *(float*)(veh.data() + VEH_POS_OFFSET + 4) = 15.0f;
    *(float*)(veh.data() + VEH_POS_OFFSET + 8) = -340.0f;
    std::vector<BYTE*> vehVec = { veh.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehVec);

    // Construct a mock citizen living in `bld`
    std::vector<BYTE> cit(0x800, 0);
    *(BYTE**)(cit.data() + 0x20)  = bld.data();
    *(float*)(cit.data() + 0xD4)  = 28.5f;
    *(float*)(cit.data() + 0x620) = 10.0f;
    std::vector<BYTE*> citVec = { cit.data() };
    WriteMockVectorHeader(world + WORLD_CITIZENS_OFFSET, citVec);

    StateSummary s1 = {}, s2 = {};
    TEST_CHECK(StateHash_Compute(&s1));
    TEST_CHECK(StateHash_Compute(&s2));
    TEST_CHECK(memcmp(&s1, &s2, sizeof(StateSummary)) == 0);
    TEST_CHECK(s1.buildings == 1 && s1.vehicles == 1 && s1.citizens == 1);
    TEST_CHECK_NEAR(s1.storageTotal, 42.5, 1e-4);
    TEST_CHECK_NEAR(s1.productionTotal, 120.0, 1e-4);
    TEST_CHECK_NEAR(s1.ageTotal, 28.5, 1e-4);

    // Mutate storage amount -> only hashBuildings should change
    *(float*)(entry.data() + 0x08) = 43.0f;
    StateSummary sBldMut = {};
    TEST_CHECK(StateHash_Compute(&sBldMut));
    TEST_CHECK(sBldMut.hashBuildings != s1.hashBuildings);
    TEST_CHECK(sBldMut.hashClock == s1.hashClock);
    TEST_CHECK(sBldMut.hashVehicles == s1.hashVehicles);
    TEST_CHECK(sBldMut.hashCitizens == s1.hashCitizens);

    // Mutate vehicle position -> only hashVehiclesPos should change (not hashVehicles cargo/schedule)
    *(float*)(veh.data() + VEH_POS_OFFSET + 0) = 126.0f;
    StateSummary sVehPosMut = {};
    TEST_CHECK(StateHash_Compute(&sVehPosMut));
    TEST_CHECK(sVehPosMut.hashVehicles == sBldMut.hashVehicles);
    TEST_CHECK(sVehPosMut.hashVehiclesPos != sBldMut.hashVehiclesPos);

    // Mutate treasury balance -> rub/usd updated, while hashClock stays strictly tied to simulation clock
    *(double*)(world + WORLD_RUB_OFFSET) = 1500004.14;
    StateSummary sRubMut = {};
    TEST_CHECK(StateHash_Compute(&sRubMut));
    TEST_CHECK(sRubMut.hashClock == sVehPosMut.hashClock);
    TEST_CHECK_NEAR(sRubMut.rub, 1500004.14, 1e-4);

    // Mutate simulation dayProgress -> hashClock changes
    *(float*)(world + WORLD_PROGRESS_OFFSET) = 0.500f;
    StateSummary sClkMut = {};
    TEST_CHECK(StateHash_Compute(&sClkMut));
    TEST_CHECK(sClkMut.hashClock != sRubMut.hashClock);

    // DLC building token extraction & list checks
    char dlcTok[16] = {};
    TEST_CHECK(SaveSync_ExtractBuildingDlcToken("DLC3_swimming_hall", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(strcmp(dlcTok, "dlc3") == 0);
    TEST_CHECK(SaveSync_ExtractBuildingDlcToken("dlc2_residential01", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(strcmp(dlcTok, "dlc2") == 0);
    TEST_CHECK(!SaveSync_ExtractBuildingDlcToken("shop_prior", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(SaveSync_IsDlcTokenInList("dlc2,dlc3", "dlc2"));
    TEST_CHECK(SaveSync_IsDlcTokenInList("dlc2,dlc3", "dlc3"));
    TEST_CHECK(!SaveSync_IsDlcTokenInList("dlc2,dlc3", "dlc1"));
    TEST_CHECK(!SaveSync_IsDlcTokenInList("", "dlc3"));

    // Per-object records extraction
    std::vector<BuildingRecord> bldRecs;
    std::vector<VehicleRecord> vehRecs;
    std::vector<CitizenRecord> citRecs;
    TEST_CHECK(StateHash_BuildingRecords(bldRecs) && bldRecs.size() == 1);
    TEST_CHECK(bldRecs[0].index == 10 && bldRecs[0].slots == 1 && bldRecs[0].slotEntries[0] == 1);
    TEST_CHECK(StateHash_VehicleRecords(vehRecs) && vehRecs.size() == 1);
    TEST_CHECK(vehRecs[0].index == 7);
    TEST_CHECK(StateHash_CitizenRecords(citRecs) && citRecs.size() == 1);
    TEST_CHECK(citRecs[0].home == 10);

    return true;
}

// ---------------------------------------------------------------------------
// Test 48: StateHash, VehicleSoftSync, Legacy Elimination, TwoStates Isolation (Milestone M9.4, Features 37-40)
// ---------------------------------------------------------------------------

#pragma pack(push, 1)
struct LsHash_M9_4 {
    unsigned long long tick;
    StateSummary s;
};
#pragma pack(pop)
static_assert(sizeof(LsHash_M9_4) == 224, "LsHash_M9_4 must be exactly 224 bytes");

static bool SubTest_M9_4_StateSummaryAndHashing()
{
    // Feature 37 + Tier-2 Co-op Plugin SDK: StateSummary struct layout (216 bytes, 8-byte aligned)
    TEST_CHECK(sizeof(StateSummary) == 216);
    TEST_CHECK(sizeof(LsHash_M9_4) == 224);

    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    *(int*)(world + WORLD_DAY_OFFSET)        = 210;
    *(int*)(world + WORLD_YEAR_OFFSET)       = 1968;
    *(float*)(world + WORLD_PROGRESS_OFFSET) = 0.450f;
    *(double*)(world + WORLD_USD_OFFSET)     = 500000.0;
    *(double*)(world + WORLD_RUB_OFFSET)     = 2000000.0;

    // Base building vector at WORLD_BUILDINGS_OFFSET
    std::vector<BYTE> bld1(BUILDING_STRUCT_BYTES, 0);
    *(int*)(bld1.data() + 0x00) = 101;
    *(float*)(bld1.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    std::vector<BYTE*> bldVec = { bld1.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    // Constructions vector at WORLD_CONSTRUCTIONS_OFFSET (0x11CD0)
    std::vector<BYTE> con1(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> con2(BUILDING_STRUCT_BYTES, 0);
    *(int*)(con1.data() + 0x00) = 501;
    *(float*)(con1.data() + BLD_PROGRESS_OFFSET) = 0.35f;
    *(int*)(con2.data() + 0x00) = 502;
    *(float*)(con2.data() + BLD_PROGRESS_OFFSET) = 0.80f;
    std::vector<BYTE*> conVec = { con1.data(), con2.data() };
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conVec);

    // Engineering networks at 0xF7A0 .. 0xFAF0 (roads at 0xF7A0, rails at 0xFA28)
    std::vector<BYTE> roadMgr(0x300, 0);
    std::vector<BYTE> roadSeg(0x200, 0);
    roadSeg[SEG_TYPE_OFFSET] = 1;
    *(short*)(roadSeg.data() + SEG_DIRECTION_OFFSET) = 2;
    std::vector<BYTE*> roadSegVec = { roadSeg.data() };
    WriteMockVectorHeader(roadMgr.data() + MGR_SEGMENTS_BEGIN_OFFSET, roadSegVec);
    *(BYTE**)(world + 0xF840) = roadMgr.data();

    // Lines manager at 0x128B0 with lines vector at +0x18
    std::vector<BYTE> linesMgr(0x100, 0);
    std::vector<BYTE> line1(0x80, 0);
    *(int*)(line1.data() + 0x04) = 42;
    *(int*)(line1.data() + 0x08) = 3;
    std::vector<BYTE*> linesList = { line1.data() };
    WriteMockVectorHeader(linesMgr.data() + 0x18, linesList);
    *(BYTE**)(world + WORLD_LINES_OFFSET) = linesMgr.data();

    // Loans vector at 0x10BD0
    SovietLoan loan1 = {};
    loan1.loanType = 1;
    loan1.initialDays = 360;
    loan1.daysRemaining = 360;
    loan1.initialPrincipal = 100000.0f;
    loan1.remainingPrincipal = 100000.0f;
    loan1.yearInterestRate = 0.05f;
    std::vector<SovietLoan> loansVec = { loan1 };
    WriteMockVectorHeader(world + WORLD_LOANS_OFFSET, loansVec);

    // Research unlocks bitmask at 0x1175C and items at 0x11778
    memset(world + WORLD_RESEARCH_UNLOCKS_OFFSET, 0, WORLD_RESEARCH_UNLOCKS_BYTES);
    *(uint8_t*)(world + WORLD_RESEARCH_UNLOCKS_OFFSET) = 0x08; // tech 3 unlocked

    std::vector<BYTE> resBuf(2 * RESEARCH_ITEM_STRIDE, 0);
    *(float*)(resBuf.data() + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.75f;
    *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET) = resBuf.data();
    *(BYTE**)(world + WORLD_RESEARCH_VEC_END_OFFSET)   = resBuf.data() + resBuf.size();

    // TwoStates per-state balances
    double initRub[2] = { 1200000.0, 800000.0 };
    double initUsd[2] = { 300000.0, 200000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_OnWorldLoaded();

    StateSummary sBase = {};
    TEST_CHECK(StateHash_Compute(&sBase));
    TEST_CHECK(sBase.constructions == 2);
    TEST_CHECK(sBase.lines == 1);
    TEST_CHECK(sBase.loans == 1);
    TEST_CHECK_NEAR(sBase.rubState[0], 1200000.0, 1e-4);
    TEST_CHECK_NEAR(sBase.rubState[1], 800000.0, 1e-4);
    TEST_CHECK_NEAR(sBase.usdState[0], 300000.0, 1e-4);
    TEST_CHECK_NEAR(sBase.usdState[1], 200000.0, 1e-4);
    TEST_CHECK(sBase.hashConstructions != 0);
    TEST_CHECK(sBase.hashNetworks != 0);
    TEST_CHECK(sBase.hashLines != 0);
    TEST_CHECK(sBase.hashLoans != 0);
    TEST_CHECK(sBase.hashResearch != 0);

    // Mutate construction progress -> hashConstructions changes
    *(float*)(con1.data() + BLD_PROGRESS_OFFSET) = 0.50f;
    StateSummary sConMut = {};
    TEST_CHECK(StateHash_Compute(&sConMut));
    TEST_CHECK(sConMut.hashConstructions != sBase.hashConstructions);
    TEST_CHECK(sConMut.hashLines == sBase.hashLines);

    // Mutate loan interest -> hashLoans changes
    loansVec[0].yearInterestRate = 0.08f;
    WriteMockVectorHeader(world + WORLD_LOANS_OFFSET, loansVec);
    StateSummary sLoanMut = {};
    TEST_CHECK(StateHash_Compute(&sLoanMut));
    TEST_CHECK(sLoanMut.hashLoans != sBase.hashLoans);

    // Mutate research progress -> hashResearch changes
    *(float*)(resBuf.data() + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.90f;
    TwoStates_BeforeStep(world);
    TwoStates_AfterStep(world);
    StateSummary sResMut = {};
    TEST_CHECK(StateHash_Compute(&sResMut));
    TEST_CHECK(sResMut.hashResearch != sBase.hashResearch);

    // Compare with LockstepNet_CompareSummaryForTest
    char what[256] = {};
    TEST_CHECK(LockstepNet_CompareSummaryForTest(sBase, sConMut, what, sizeof(what)));
    TEST_CHECK(strstr(what, "con-progress") != nullptr);

    // Mutate construction count -> "constructions " in what
    StateSummary sConCountMut = sBase;
    sConCountMut.constructions++;
    what[0] = '\0';
    TEST_CHECK(LockstepNet_CompareSummaryForTest(sBase, sConCountMut, what, sizeof(what)));
    TEST_CHECK(strstr(what, "constructions") != nullptr);

    what[0] = '\0';
    TEST_CHECK(LockstepNet_CompareSummaryForTest(sBase, sLoanMut, what, sizeof(what)));
    TEST_CHECK(strstr(what, "loans") != nullptr);

    // Pure position drift (hashVehiclesPos) must NOT trigger hard desync
    StateSummary sVehPosOnly = sBase;
    sVehPosOnly.hashVehiclesPos ^= 0xCAFEBABEULL;
    what[0] = '\0';
    TEST_CHECK(!LockstepNet_CompareSummaryForTest(sBase, sVehPosOnly, what, sizeof(what)));
    TEST_CHECK(what[0] == '\0');

    return true;
}

static bool SubTest_M9_4_VehicleSoftSyncRemediation()
{
    // Feature 38: Fuel, speed, 4-class passengers, machinery on construction sites, cargo mismatch resilience
    TEST_CHECK(VEH_FUEL_OFFSET == 0x5F0u);
    TEST_CHECK(VEH_SPEED_OFFSET == 0xD44u);
    TEST_CHECK(sizeof(VehicleSoftSyncEntry_M4) == 156);

    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> bus(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(bus.data() + VEH_ID_OFFSET) = 888;
    *(float*)(bus.data() + VEH_POS_OFFSET + 0) = 150.0f;
    *(float*)(bus.data() + VEH_POS_OFFSET + 4) = 20.0f;
    *(float*)(bus.data() + VEH_POS_OFFSET + 8) = 300.0f;
    *(int*)(bus.data() + VEH_SCHED_IDX_OFFSET) = 2;
    *(float*)(bus.data() + VEH_FUEL_OFFSET) = 65.5f;
    *(float*)(bus.data() + VEH_SPEED_OFFSET) = 52.0f;

    struct MockPersonEntry {
        const char* name;
        float amount;
        unsigned int pad;
    };
    static const char kPassLabel[] = "passengers";
    static const char kWorkLabel[] = "workers";
    static const char kStudLabel[] = "students";
    static const char kTourLabel[] = "tourists";
    std::vector<MockPersonEntry> passVector = {
        { kPassLabel, 14.0f, 0 },
        { kWorkLabel, 22.0f, 0 },
        { kStudLabel,  8.0f, 0 },
        { kTourLabel, 11.0f, 0 }
    };
    *(BYTE**)(bus.data() + 0x458) = (BYTE*)passVector.data();
    *(BYTE**)(bus.data() + 0x460) = (BYTE*)(passVector.data() + passVector.size());

    BYTE* vehList[1] = { bus.data() };
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET) = vehList;
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET + 8) = vehList + 1;

    std::vector<BYTE> pkt(4096, 0);
    size_t sz = 0;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &sz, true));
    VehicleSoftSyncMsg_M4* msg = (VehicleSoftSyncMsg_M4*)pkt.data();
    TEST_CHECK(msg->count == 1);
    TEST_CHECK_NEAR(msg->entries[0].fuel, 65.5f, 1e-4f);
    TEST_CHECK_NEAR(msg->entries[0].speed, 52.0f, 1e-4f);
    TEST_CHECK_NEAR(msg->entries[0].passengers, 14.0f, 1e-4f);
    TEST_CHECK_NEAR(msg->entries[0].workers, 22.0f, 1e-4f);
    TEST_CHECK_NEAR(msg->entries[0].students, 8.0f, 1e-4f);
    TEST_CHECK_NEAR(msg->entries[0].tourists, 11.0f, 1e-4f);

    // Apply remote updates to fuel, speed, and passenger categories
    msg->entries[0].fuel = 80.0f;
    msg->entries[0].speed = 60.0f;
    msg->entries[0].passengers = 16.0f;
    msg->entries[0].workers = 25.0f;
    msg->entries[0].students = 10.0f;
    msg->entries[0].tourists = 15.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));

    TEST_CHECK_NEAR(*(float*)(bus.data() + VEH_FUEL_OFFSET), 80.0f, 1e-4f);
    TEST_CHECK_NEAR(*(float*)(bus.data() + VEH_SPEED_OFFSET), 60.0f, 1e-4f);
    TEST_CHECK_NEAR(passVector[0].amount, 16.0f, 1e-4f);
    TEST_CHECK_NEAR(passVector[1].amount, 25.0f, 1e-4f);
    TEST_CHECK_NEAR(passVector[2].amount, 10.0f, 1e-4f);
    TEST_CHECK_NEAR(passVector[3].amount, 15.0f, 1e-4f);

    // Machinery on construction site resolution
    std::vector<BYTE> conBld(BUILDING_STRUCT_BYTES, 0);
    InitMockSoftSyncBuildingIdentity(conBld.data(), 900);
    *(float*)(conBld.data() + BLD_PROGRESS_OFFSET) = 0.40f;
    std::vector<BYTE> excavator(VEHICLE_STRUCT_BYTES, 0);
    *(BYTE**)(excavator.data() + VEH_STOPPED_BLD_OFFSET) = conBld.data();
    TEST_CHECK(VehicleSoftSync_ResolveEffectiveBld(excavator.data()) == conBld.data());

    // In-transit vehicle with active engine path smoothed via EMA (< 50m drift)
    *(uintptr_t*)(bus.data() + 0x6A0) = 0x1000;
    *(uintptr_t*)(bus.data() + 0x6A8) = 0x1020;
    TEST_CHECK(VehicleSoftSync_HasActiveEnginePathForTest(bus.data()));

    msg->entries[0].pos[0] = 162.0f; // 12m drift
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    VehicleSoftSyncDiagStats vssStats = {};
    VehicleSoftSync_GetDiagStats(&vssStats);
    TEST_CHECK(vssStats.posBlended >= 1);

    return true;
}

static bool SubTest_M9_4_LegacyModeElimination()
{
    // Feature 39: Unconditional lockstep mode, legacy channels eliminated
    TEST_CHECK(SaveSync_GetLockstep() == true);

    SaveSync_SetLockstep(false);
    TEST_CHECK(SaveSync_GetLockstep() == true); // Cannot be turned off

    TEST_CHECK(LOCKSTEP_PORT == 5560);

    return true;
}

static bool SubTest_M9_4_TwoStatesRemediation()
{
    // Feature 40: Demolish checks in neutral zone, tourist spawn rating indices, world switches, research retention
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> resBuf(4 * RESEARCH_ITEM_STRIDE, 0);
    for (int i = 0; i < 4; ++i) {
        BYTE* it = resBuf.data() + (size_t)i * RESEARCH_ITEM_STRIDE;
        it[RESEARCH_ITEM_INITIAL_OFFSET]   = 1;
        it[RESEARCH_ITEM_AVAILABLE_OFFSET] = 1;
        *(int32_t*)(it + RESEARCH_ITEM_REQ_WORK_OFFSET) = 20;
    }
    *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET) = resBuf.data();
    *(BYTE**)(world + WORLD_RESEARCH_VEC_END_OFFSET)   = resBuf.data() + resBuf.size();

    std::vector<BYTE> univWest(0x1420, 0), univEast(0x1420, 0);
    *(int*)univWest.data() = 501;
    *(float*)(univWest.data() + OBJ_POS_OFFSET) = -800.0f;
    *(float*)(univWest.data() + BLD_UNIV_STAFF_RATIO_OFFSET) = 0.50f;
    *(int*)univEast.data() = 502;
    *(float*)(univEast.data() + OBJ_POS_OFFSET) = 800.0f;
    *(float*)(univEast.data() + BLD_UNIV_STAFF_RATIO_OFFSET) = 0.50f;

    std::vector<BYTE*> bldVec = { univWest.data(), univEast.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    double initRub[2] = { 500000.0, 500000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_OnWorldLoaded();

    // Select tech 0 for univWest
    TEST_CHECK(TwoStates_ApplyUnivResearchSelection(world, univWest.data(), 1, 0));
    TEST_CHECK(TwoStates_GetUnivResearchIdxForBuilding(world, univWest.data(), 1) == 0);

    // Step university once to accumulate 0.50f progress on tech 0
    TwoStates_BldUnivStepForTest(world, univWest.data());
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 1, 0), 0.50f, 1e-4f);

    BYTE* it0 = resBuf.data() + 0 * RESEARCH_ITEM_STRIDE;
    BYTE* it1 = resBuf.data() + 1 * RESEARCH_ITEM_STRIDE;

    // University research switch must retain accumulated progress without forcing 1.0f instant completion
    TEST_CHECK(TwoStates_ApplyUnivResearchSelection(world, univWest.data(), 1, 1)); // switch from tech 0 to tech 1
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 1, 0), 0.50f, 1e-4f); // Preserved! Not 1.0f!
    TEST_CHECK_NEAR(*(float*)(it0 + RESEARCH_ITEM_PROGRESS_OFFSET), 0.50f, 1e-4f);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 1, 0) == 0); // Not exploit-unlocked!
    TEST_CHECK(*(BYTE**)(it0 + RESEARCH_ITEM_BLD_PTR_OFFSET) == nullptr);
    TEST_CHECK(*(BYTE**)(it1 + RESEARCH_ITEM_BLD_PTR_OFFSET) == univWest.data());

    // Neutral border strip (zone == 0): ownership gate
    int posKey = TwoStates_BuildingPosKey(0.0f, 100.0f);
    TwoStates_RegisterBuildingOwner(posKey, 1);
    TEST_CHECK(TwoStates_CanDemolishAt(0.0f, 100.0f, 1) == true);
    TEST_CHECK(TwoStates_CanDemolishAt(0.0f, 100.0f, 2) == false);

    // Customs tourist spawn calculations with corrected rating indices (USD: trips=5, rate=11; RUB: trips=4, rate=10)
    BYTE* curStat = world + WORLD_STAT_CURRENT_OFFSET;

    // A. USD customs (West, owner 1)
    std::vector<BYTE> bldTypeUsd(0xC00, 0);
    *(uint8_t*)(bldTypeUsd.data() + BLD_TYPE_CAT_OFF) = 0x14;
    *(uint8_t*)(bldTypeUsd.data() + BLD_TYPE_CUSTOMS_SUBTYPE_OFF) = 1; // 1 = USD customs

    std::vector<BYTE> customsUsd(0x1420, 0);
    *(float*)(customsUsd.data() + OBJ_POS_OFFSET) = -1000.0f; // West side
    *(BYTE**)(customsUsd.data() + 0x318) = bldTypeUsd.data();
    *(uint8_t*)(world + WORLD_RESEARCH_UNLOCKS_OFFSET + 11) = 1; // USD visa unlocked
    TwoStates_SetEngineResearchUnlockByteForTest(1, 11, 1);
    TwoStates_SetStateEconExtraCountForTest(1, 5, 4); // 4 trips (tripIdx 5)
    TwoStates_SetStateEconExtraFloatForTest(1, 11, 18.0f); // 18.0f sum (rateIdx 11) -> avg = 4.5f

    *(int32_t*)(curStat + STAT_EXTRA_COUNTS_OFF + 5 * sizeof(int32_t)) = 4; // 4 trips
    float ratingUsdSum = 18.0f; // 18.0f sum -> avg = 4.5f
    memcpy(curStat + STAT_EXTRA_COUNTS_OFF + 11 * sizeof(int32_t), &ratingUsdSum, sizeof(float));

    float avgUsd = 0.0f;
    int32_t spawnUsd = 0;
    TwoStates_CalcCustomsTouristSpawnForTest(world, customsUsd.data(), &avgUsd, &spawnUsd);
    TEST_CHECK_NEAR(avgUsd, 4.5f, 1e-3f);
    TEST_CHECK(spawnUsd == 6); // 2 base + 0 marketing + 4 rating = 6

    // B. RUB customs (East, owner 2)
    std::vector<BYTE> bldTypeRub(0xC00, 0);
    *(uint8_t*)(bldTypeRub.data() + BLD_TYPE_CAT_OFF) = 0x14;
    *(uint8_t*)(bldTypeRub.data() + BLD_TYPE_CUSTOMS_SUBTYPE_OFF) = 0; // 0 = Soviet customs

    std::vector<BYTE> customsRub(0x1420, 0);
    *(float*)(customsRub.data() + OBJ_POS_OFFSET) = 1000.0f; // East side
    *(BYTE**)(customsRub.data() + 0x318) = bldTypeRub.data();
    *(uint8_t*)(world + WORLD_RESEARCH_UNLOCKS_OFFSET + 12) = 1; // RUB visa unlocked
    TwoStates_SetEngineResearchUnlockByteForTest(2, 12, 1);
    TwoStates_SetStateEconExtraCountForTest(2, 4, 5); // 5 trips (tripIdx 4)
    TwoStates_SetStateEconExtraFloatForTest(2, 10, 20.0f); // 20.0f sum (rateIdx 10) -> avg = 4.0f

    *(int32_t*)(curStat + STAT_EXTRA_COUNTS_OFF + 4 * sizeof(int32_t)) = 5; // 5 trips
    float ratingRubSum = 20.0f; // 20.0f sum -> avg = 4.0f
    memcpy(curStat + STAT_EXTRA_COUNTS_OFF + 10 * sizeof(int32_t), &ratingRubSum, sizeof(float));

    float avgRub = 0.0f;
    int32_t spawnRub = 0;
    TwoStates_CalcCustomsTouristSpawnForTest(world, customsRub.data(), &avgRub, &spawnRub);
    TEST_CHECK_NEAR(avgRub, 4.0f, 1e-3f);
    TEST_CHECK(spawnRub == 6);

    // World settings local-per-state exclusion (0xB30..0xB31 only; 0xB32..0xB33 is FormatMoney scratch)
    TEST_CHECK(BuildingSwitches_IsLocalPerStateWorldSettingForTest(0xB20));
    TEST_CHECK(BuildingSwitches_IsLocalPerStateWorldSettingForTest(0xB30));
    TEST_CHECK(BuildingSwitches_IsLocalPerStateWorldSettingForTest(0xB31));
    TEST_CHECK(!BuildingSwitches_IsLocalPerStateWorldSettingForTest(0xB32));
    TEST_CHECK(!BuildingSwitches_IsLocalPerStateWorldSettingForTest(0xB33));
    TEST_CHECK(BuildingSwitches_IsLocalPerStateWorldSettingForTest(0xC838));
    TEST_CHECK(BuildingSwitches_IsLocalPerStateWorldSettingForTest(0xC83B));
    TEST_CHECK(!BuildingSwitches_IsLocalPerStateWorldSettingForTest(0x1000));

    return true;
}

static bool SubTest_M9_4_StrictResearchSimulationIsolation()
{
    // Mandatory R4 requirement:
    // Research and licenses in TwoStates must remain STRICTLY ISOLATED per republic.
    // In TwoStates_BeforeStep / AfterStep, NO OR-merging or union mixing is allowed.
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> resBuf(4 * RESEARCH_ITEM_STRIDE, 0);
    for (int i = 0; i < 4; ++i) {
        BYTE* it = resBuf.data() + (size_t)i * RESEARCH_ITEM_STRIDE;
        it[RESEARCH_ITEM_INITIAL_OFFSET]   = 1;
        it[RESEARCH_ITEM_AVAILABLE_OFFSET] = 1;
        *(int32_t*)(it + RESEARCH_ITEM_REQ_WORK_OFFSET) = 20;
    }
    *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET) = resBuf.data();
    *(BYTE**)(world + WORLD_RESEARCH_VEC_END_OFFSET)   = resBuf.data() + resBuf.size();

    memset(world + WORLD_RESEARCH_UNLOCKS_OFFSET, 0, WORLD_RESEARCH_UNLOCKS_BYTES);

    std::vector<BYTE> vehTypesBuf(3 * WORLD_VEHICLE_TYPE_STRIDE, 0);
    BYTE* vt0 = vehTypesBuf.data() + 0 * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* vt1 = vehTypesBuf.data() + 1 * WORLD_VEHICLE_TYPE_STRIDE;
    strcpy_s((char*)(vt0 + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "t815_dump");
    strcpy_s((char*)(vt1 + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "ikarus_260");
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 0x00) = vehTypesBuf.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 0x08) = vehTypesBuf.data() + vehTypesBuf.size();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 0x10) = vehTypesBuf.data() + vehTypesBuf.size();

    std::vector<BYTE> univWest(0x1420, 0), univEast(0x1420, 0);
    *(int*)univWest.data() = 501;
    *(float*)(univWest.data() + OBJ_POS_OFFSET) = -800.0f;
    *(float*)(univWest.data() + BLD_UNIV_STAFF_RATIO_OFFSET) = 0.50f;
    *(int*)univEast.data() = 502;
    *(float*)(univEast.data() + OBJ_POS_OFFSET) = 800.0f;
    *(float*)(univEast.data() + BLD_UNIV_STAFF_RATIO_OFFSET) = 0.50f;

    std::vector<BYTE*> bldVec = { univWest.data(), univEast.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    double initRub[2] = { 500000.0, 500000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, false, "127.0.0.1:5556");
    TwoStates_OnWorldLoaded();

    // State 1 acquires License 0 ("t815_dump")
    TwoStates_BeginCommand(1);
    vt0[VEH_TYPE_HAS_LICENCE_OFFSET] = 1;
    TwoStates_NotifyVehicleLicenseChanged(world);
    TwoStates_EndCommand(1);

    // State 2 acquires License 1 ("ikarus_260")
    TwoStates_BeginCommand(2);
    vt1[VEH_TYPE_HAS_LICENCE_OFFSET] = 1;
    TwoStates_NotifyVehicleLicenseChanged(world);
    TwoStates_EndCommand(2);

    // Verify initial license isolation
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 1, 0) == true);
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 1, 1) == false);
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 2, 0) == false);
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 2, 1) == true);

    // State 1 researches tech 1 to completion (progress 1.0)
    TwoStates_ApplyUnivResearchSelection(world, univWest.data(), 1, 1);
    TwoStates_BldUnivStepForTest(world, univWest.data());
    TwoStates_BldUnivStepForTest(world, univWest.data());
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 1, 1), 1.00f, 1e-4f);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 1, 1) == 1);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 2, 1) == 0); // State 2 has NOT unlocked tech 1

    // State 2 researches tech 2 to completion (progress 1.0)
    TwoStates_ApplyUnivResearchSelection(world, univEast.data(), 2, 2);
    TwoStates_BldUnivStepForTest(world, univEast.data());
    TwoStates_BldUnivStepForTest(world, univEast.data());
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 2, 2), 1.00f, 1e-4f);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 2, 2) == 1);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 1, 2) == 0); // State 1 has NOT unlocked tech 2

    // Now test BeforeStep: canonical State 1 slice is mounted for simulation without OR-merging
    TwoStates_BeforeStep(world);

    // Verify simulation baseline on world: reflects State 1, NOT the union of State 1 and State 2!
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 1, 1) == 1);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 1, 2) == 0);
    TEST_CHECK(vt0[VEH_TYPE_HAS_LICENCE_OFFSET] == 1);
    TEST_CHECK(vt1[VEH_TYPE_HAS_LICENCE_OFFSET] == 0); // NOT merged!

    // Step finishes: AfterStep restores local player's UI slice
    TwoStates_AfterStep(world);

    // Host (State 1) sees its own licenses and research
    TEST_CHECK(vt0[VEH_TYPE_HAS_LICENCE_OFFSET] == 1);
    TEST_CHECK(vt1[VEH_TYPE_HAS_LICENCE_OFFSET] == 0);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 1, 1) == 1);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 1, 2) == 0);

    // Slices of both states remain bit-exact and isolated
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 1, 0) == true);
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 1, 1) == false);
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 2, 0) == false);
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 2, 1) == true);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 2, 1) == 0);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 2, 2) == 1);

    return true;
}

bool Test_StateHashAndTwoStates_M9_4()
{
    printf("    [SubTest 1: StateSummary & Subsystems Hashing (Feature 37)] ...\n"); fflush(stdout);
    if (!SubTest_M9_4_StateSummaryAndHashing()) return false;

    printf("    [SubTest 2: VehicleSoftSync Remediation & Resilience (Feature 38)] ...\n"); fflush(stdout);
    if (!SubTest_M9_4_VehicleSoftSyncRemediation()) return false;

    printf("    [SubTest 3: Legacy Mode Elimination (Feature 39)] ...\n"); fflush(stdout);
    if (!SubTest_M9_4_LegacyModeElimination()) return false;

    printf("    [SubTest 4: TwoStates Demolish & World Switches (Feature 40)] ...\n"); fflush(stdout);
    if (!SubTest_M9_4_TwoStatesRemediation()) return false;

    printf("    [SubTest 5: Strict Research & License Simulation Isolation (Feature 40)] ...\n"); fflush(stdout);
    if (!SubTest_M9_4_StrictResearchSimulationIsolation()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Test 49: Stress_M9_4_Challenger1 (Adversarial Stress Testing of Features 37 & 38)
// ---------------------------------------------------------------------------

static bool SubTest_M9_4_Challenger1_StateHash14Networks()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    *(int*)(world + WORLD_DAY_OFFSET)        = 100;
    *(int*)(world + WORLD_YEAR_OFFSET)       = 1970;
    *(float*)(world + WORLD_PROGRESS_OFFSET) = 0.5f;

    std::vector<BYTE> bld1(BUILDING_STRUCT_BYTES, 0);
    *(int*)bld1.data() = 1;
    *(float*)(bld1.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    std::vector<BYTE*> bldVec = { bld1.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    StateSummary sBase = {};
    TEST_CHECK(StateHash_Compute(&sBase));

    static const unsigned int kNetworks[14] = {
        0xF840, 0xF848, 0xF8A0, 0xF8F8, 0xF950, 0xF9A8, 0xFA08,
        0xFA60, 0xFAB8, 0xFAC0, 0xFAD0, 0xFAE0, 0xFB38, 0xFB90
    };

    std::vector<BYTE> netMgr(0x300, 0);
    std::vector<BYTE> nodeObj(32, 0);
    std::vector<BYTE*> nodeVec = { nodeObj.data() };
    WriteMockVectorHeader(netMgr.data() + NET_NODES_OFFSET, nodeVec);

    std::vector<BYTE> segObj(0x200, 0);
    segObj[SEG_TYPE_OFFSET] = 1;
    *(short*)(segObj.data() + SEG_DIRECTION_OFFSET) = 0;
    std::vector<BYTE*> segVec = { segObj.data() };
    WriteMockVectorHeader(netMgr.data() + MGR_SEGMENTS_BEGIN_OFFSET, segVec);

    for (unsigned int off : kNetworks) {
        *(BYTE**)(world + off) = netMgr.data();
        StateSummary sNet = {};
        TEST_CHECK(StateHash_Compute(&sNet));
        TEST_CHECK(sNet.hashNetworks != sBase.hashNetworks);

        // Mutate segment type
        segObj[SEG_TYPE_OFFSET] = 7;
        StateSummary sTypeMut = {};
        TEST_CHECK(StateHash_Compute(&sTypeMut));
        TEST_CHECK(sTypeMut.hashNetworks != sNet.hashNetworks);

        // Mutate segment direction
        *(short*)(segObj.data() + SEG_DIRECTION_OFFSET) = 3;
        StateSummary sDirMut = {};
        TEST_CHECK(StateHash_Compute(&sDirMut));
        TEST_CHECK(sDirMut.hashNetworks != sTypeMut.hashNetworks);

        // Reset
        segObj[SEG_TYPE_OFFSET] = 1;
        *(short*)(segObj.data() + SEG_DIRECTION_OFFSET) = 0;
        *(BYTE**)(world + off) = nullptr;
    }

    // Verify per-network DESYNC_DUMP[net] breakdown logging on networks mismatch
    {
        static std::string s_capturedNetLog;
        s_capturedNetLog.clear();
        struct LogCaptureGuard {
            void (*orig)(const char*, ...);
            explicit LogCaptureGuard(void (*capture)(const char*, ...)) : orig(g_mockHost.log)
            {
                g_mockHost.log = capture;
            }
            ~LogCaptureGuard() { g_mockHost.log = orig; }
        } captureGuard([](const char* fmt, ...) {
            if (!fmt) return;
            char buf[512] = {};
            va_list ap;
            va_start(ap, fmt);
            vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
            va_end(ap);
            s_capturedNetLog.append(buf);
            s_capturedNetLog.push_back('\n');
        });

        *(BYTE**)(world + 0xF840) = netMgr.data();
        StateHash_LogDesyncBreakdown("networks ", 6780);
        *(BYTE**)(world + 0xF840) = nullptr;

        TEST_CHECK(s_capturedNetLog.find("DESYNC_DUMP[net] t=6780 i=0 off=0xF840 name=ROAD nodes=1 segs=1 ") != std::string::npos);
        TEST_CHECK(s_capturedNetLog.find("last=(1,0)") != std::string::npos);
        TEST_CHECK(s_capturedNetLog.find("DESYNC_DUMP[net] t=6780 i=13 off=0xFB90 name=WATERPIPE nodes=-1 segs=-1") != std::string::npos);

        // Verify large-map breakdown (>256 segments) reports the true newest segList[nSegs - 1]
        std::vector<BYTE> segLast(0x200, 0);
        segLast[SEG_TYPE_OFFSET] = 9;
        *(short*)(segLast.data() + SEG_DIRECTION_OFFSET) = 2;
        std::vector<BYTE*> largeSegVec(260, segObj.data());
        largeSegVec[259] = segLast.data();
        WriteMockVectorHeader(netMgr.data() + MGR_SEGMENTS_BEGIN_OFFSET, largeSegVec);

        s_capturedNetLog.clear();
        *(BYTE**)(world + 0xF840) = netMgr.data();
        StateHash_LogDesyncBreakdown("networks ", 6781);
        *(BYTE**)(world + 0xF840) = nullptr;

        TEST_CHECK(s_capturedNetLog.find("DESYNC_DUMP[net] t=6781 i=0 off=0xF840 name=ROAD nodes=1 segs=260 ") != std::string::npos);
        TEST_CHECK(s_capturedNetLog.find("last=(9,2)") != std::string::npos);
    }
    return true;
}

static bool SubTest_M9_4_Challenger1_StateHashSubsystemsMutations()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    *(int*)(world + WORLD_DAY_OFFSET)  = 100;
    *(int*)(world + WORLD_YEAR_OFFSET) = 1970;

    std::vector<BYTE> bld1(BUILDING_STRUCT_BYTES, 0);
    *(int*)bld1.data() = 1;
    *(float*)(bld1.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    std::vector<BYTE*> bldVec = { bld1.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    // Constructions
    std::vector<BYTE> con1(BUILDING_STRUCT_BYTES, 0);
    *(int*)con1.data() = 501;
    *(float*)(con1.data() + BLD_PROGRESS_OFFSET) = 0.25f;
    std::vector<BYTE> worker(32, 0);
    std::vector<BYTE*> workerVec = { worker.data() };
    WriteMockVectorHeader(con1.data() + BLD_WORKERS_OFFSET, workerVec);

    std::vector<BYTE> slotBuf(BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> resEntry(0x10, 0);
    const char gravelName[] = "gravel";
    *(const char**)resEntry.data() = gravelName;
    *(float*)(resEntry.data() + 0x08) = 10.0f;
    *(BYTE**)slotBuf.data() = resEntry.data();
    *(BYTE**)(slotBuf.data() + 8) = resEntry.data() + 0x10;
    std::vector<BYTE> slotList(BLD_STORAGE_SLOT_SIZE, 0);
    memcpy(slotList.data(), slotBuf.data(), BLD_STORAGE_SLOT_SIZE);
    *(BYTE**)(con1.data() + BLD_STORAGE_OFFSET) = slotList.data();
    *(BYTE**)(con1.data() + BLD_STORAGE_OFFSET + 8) = slotList.data() + BLD_STORAGE_SLOT_SIZE;

    std::vector<BYTE*> conVec = { con1.data() };
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conVec);

    // Lines
    std::vector<BYTE> linesMgr(0x100, 0);
    std::vector<BYTE> lineA(0x80, 0);
    *(int*)(lineA.data() + 4) = 10;
    *(int*)(lineA.data() + 8) = 2;
    std::vector<BYTE*> lineListA = { lineA.data() };
    WriteMockVectorHeader(linesMgr.data() + 0x00, lineListA);
    std::vector<BYTE> lineB(0x80, 0);
    *(int*)(lineB.data() + 4) = 20;
    *(int*)(lineB.data() + 8) = 4;
    std::vector<BYTE*> lineListB = { lineB.data() };
    WriteMockVectorHeader(linesMgr.data() + 0x18, lineListB);
    *(BYTE**)(world + WORLD_LINES_OFFSET) = linesMgr.data();

    // Loans
    SovietLoan l1 = {};
    l1.loanType = 2;
    l1.initialDays = 180;
    l1.daysRemaining = 120;
    l1.initialPrincipal = 50000.0f;
    l1.remainingPrincipal = 40000.0f;
    l1.yearInterestRate = 0.06f;
    std::vector<SovietLoan> loans = { l1 };
    WriteMockVectorHeader(world + WORLD_LOANS_OFFSET, loans);

    // Research
    memset(world + WORLD_RESEARCH_UNLOCKS_OFFSET, 0, WORLD_RESEARCH_UNLOCKS_BYTES);
    *(uint8_t*)(world + WORLD_RESEARCH_UNLOCKS_OFFSET + 10) = 1;
    std::vector<BYTE> resItems(3 * RESEARCH_ITEM_STRIDE, 0);
    resItems[0 * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_AVAILABLE_OFFSET] = 1;
    *(float*)(resItems.data() + 0 * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.40f;
    *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET) = resItems.data();
    *(BYTE**)(world + WORLD_RESEARCH_VEC_END_OFFSET)   = resItems.data() + resItems.size();

    StateSummary sBase = {};
    TEST_CHECK(StateHash_Compute(&sBase));
    TEST_CHECK(sBase.constructions == 1);
    TEST_CHECK(sBase.lines == 2);
    TEST_CHECK(sBase.loans == 1);

    // Mutate construction workers -> Bucket D4: transient worker occupancy is excluded from hard hashConstructions
    workerVec.clear();
    WriteMockVectorHeader(con1.data() + BLD_WORKERS_OFFSET, workerVec);
    StateSummary sConWorkerMut = {};
    TEST_CHECK(StateHash_Compute(&sConWorkerMut));
    TEST_CHECK(sConWorkerMut.hashConstructions == sBase.hashConstructions);

    // Mutate construction storage slot
    *(float*)(resEntry.data() + 0x08) = 25.0f;
    memcpy(slotList.data(), slotBuf.data(), BLD_STORAGE_SLOT_SIZE);
    StateSummary sConStorageMut = {};
    TEST_CHECK(StateHash_Compute(&sConStorageMut));
    TEST_CHECK(sConStorageMut.hashConstructions != sConWorkerMut.hashConstructions);

    // Mutate loan remaining principal
    loans[0].remainingPrincipal = 25000.0f;
    WriteMockVectorHeader(world + WORLD_LOANS_OFFSET, loans);
    StateSummary sLoanMut = {};
    TEST_CHECK(StateHash_Compute(&sLoanMut));
    TEST_CHECK(sLoanMut.hashLoans != sBase.hashLoans);

    // Mutate research unlock bytes across buffer (WORLD_RESEARCH_UNLOCKS_BYTES = 0x16 = 22 bytes)
    const size_t testUnlockIndices[] = { 0, 5, 11, 21 };
    for (size_t idx : testUnlockIndices) {
        *(uint8_t*)(world + WORLD_RESEARCH_UNLOCKS_OFFSET + idx) ^= 0x55;
        StateSummary sUnlockMut = {};
        TEST_CHECK(StateHash_Compute(&sUnlockMut));
        TEST_CHECK(sUnlockMut.hashResearch != sBase.hashResearch);
        *(uint8_t*)(world + WORLD_RESEARCH_UNLOCKS_OFFSET + idx) ^= 0x55;
    }

    // Mutate research item availability
    resItems[0 * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_AVAILABLE_OFFSET] = 0;
    StateSummary sResAvailMut = {};
    TEST_CHECK(StateHash_Compute(&sResAvailMut));
    TEST_CHECK(sResAvailMut.hashResearch != sBase.hashResearch);

    return true;
}

static bool SubTest_M9_4_Challenger1_EvaluateStateSummaryDiffAudit()
{
    StateSummary a = {}, b = {};
    a.day = 10; a.year = 1970; a.dayProgress = 0.5f;
    a.rub = 100000.0; a.usd = 50000.0;
    a.rubState[0] = 60000.0; a.rubState[1] = 40000.0;
    a.usdState[0] = 30000.0; a.usdState[1] = 20000.0;
    a.buildings = 10; a.constructions = 5; a.vehicles = 20; a.citizens = 500; a.lines = 4; a.loans = 2;
    a.hashClock = 0x1111; a.hashBuildings = 0x2222; a.hashConstructions = 0x3333;
    a.hashVehicles = 0x4444; a.hashVehiclesPos = 0x5555; a.hashCitizens = 0x6666;
    a.hashNetworks = 0x7777; a.hashLines = 0x8888; a.hashLoans = 0x9999; a.hashResearch = 0xAAAA;

    b = a;
    char what[512] = {};

    // 1. Identical summaries -> no diff
    TEST_CHECK(!LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(what[0] == '\0');

    // 2. Pure vehicle position drift -> NO hard desync!
    b.hashVehiclesPos ^= 0xCAFEBABEULL;
    TEST_CHECK(!LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(what[0] == '\0');
    b = a;

    // 3. Count divergences
    b.buildings = a.buildings + 1;
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "buildings ") != nullptr);
    b = a;

    b.constructions = a.constructions + 1;
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "constructions ") != nullptr);
    b = a;

    b.vehicles = a.vehicles + 1;
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "vehicles ") != nullptr);
    b = a;

    b.citizens = a.citizens + 5;
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "citizens ") != nullptr);
    b = a;

    b.lines = a.lines + 1;
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "lines ") != nullptr);
    b = a;

    b.loans = a.loans + 1;
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "loans ") != nullptr);
    b = a;

    // 4. Hash divergences
    b.hashClock ^= 0xFF;
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "clock ") != nullptr);
    b = a;

    b.hashNetworks ^= 0xFF;
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "networks ") != nullptr);
    b = a;

    b.hashResearch ^= 0xFF;
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "research ") != nullptr);
    b = a;

    b.hashVehicles ^= 0xFF; // logical diff
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "veh-logical ") != nullptr);
    b = a;

    b.hashConstructions ^= 0xFF; // soft progress
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "con-progress ") != nullptr);
    b = a;

    b.hashBuildings ^= 0xFF; // soft storage
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "bld-storage ") != nullptr);
    b = a;

    b.hashCitizens ^= 0xFF; // soft citizen age/home
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "citizens-state ") != nullptr);
    b = a;

    // 5. Money diffs (> 1.0)
    b.rub += 5.0;
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "money ") != nullptr);
    b = a;

    b.rubState[1] += 5.0;
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "money ") != nullptr);
    b = a;

    // 6. Compound divergence (4 simultaneous differences)
    b.constructions++;
    b.hashNetworks ^= 0x1234;
    b.hashResearch ^= 0x5678;
    b.usdState[0] += 10.0;
    TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
    TEST_CHECK(strstr(what, "constructions ") != nullptr);
    TEST_CHECK(strstr(what, "networks ") != nullptr);
    TEST_CHECK(strstr(what, "research ") != nullptr);
    TEST_CHECK(strstr(what, "money ") != nullptr);

    return true;
}

static bool SubTest_M9_4_Challenger1_FuelAndSpeedBoundaryFuzzing()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> truck(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(truck.data() + VEH_ID_OFFSET) = 777;
    *(float*)(truck.data() + VEH_POS_OFFSET + 0) = 100.0f;
    *(float*)(truck.data() + VEH_POS_OFFSET + 4) = 10.0f;
    *(float*)(truck.data() + VEH_POS_OFFSET + 8) = 200.0f;
    *(int*)(truck.data() + VEH_SCHED_IDX_OFFSET) = 0;
    *(float*)(truck.data() + VEH_FUEL_OFFSET) = 50.0f;
    *(float*)(truck.data() + VEH_SPEED_OFFSET) = 40.0f;

    BYTE* vehList[1] = { truck.data() };
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET) = vehList;
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET + 8) = vehList + 1;

    std::vector<BYTE> pkt(4096, 0);
    size_t sz = 0;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &sz, true));
    VehicleSoftSyncMsg_M4* msg = (VehicleSoftSyncMsg_M4*)pkt.data();
    TEST_CHECK(msg->count == 1);

    // 1. Valid fuel boundaries: 0.0f (empty) and 150.0f (full)
    msg->entries[0].fuel = 0.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    TEST_CHECK_NEAR(*(float*)(truck.data() + VEH_FUEL_OFFSET), 0.0f, 1e-4f);

    msg->entries[0].fuel = 150.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    TEST_CHECK_NEAR(*(float*)(truck.data() + VEH_FUEL_OFFSET), 150.0f, 1e-4f);

    // 2. Adversarial fuel: negative, NaN, Inf must be REJECTED (retaining 150.0f)
    const float kBadFloats[] = {
        -0.001f, -1.0f, -9999.0f,
        std::numeric_limits<float>::quiet_NaN(),
        std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity()
    };
    for (float badVal : kBadFloats) {
        msg->entries[0].fuel = badVal;
        TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
        TEST_CHECK_NEAR(*(float*)(truck.data() + VEH_FUEL_OFFSET), 150.0f, 1e-4f); // Retained!
    }

    // 3. Valid speed boundaries: 0.0f and 90.0f
    msg->entries[0].fuel = 150.0f;
    msg->entries[0].speed = 0.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    TEST_CHECK_NEAR(*(float*)(truck.data() + VEH_SPEED_OFFSET), 0.0f, 1e-4f);

    msg->entries[0].speed = 90.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    TEST_CHECK_NEAR(*(float*)(truck.data() + VEH_SPEED_OFFSET), 90.0f, 1e-4f);

    // 4. Adversarial speed: negative, NaN, Inf must be REJECTED (retaining 90.0f)
    for (float badVal : kBadFloats) {
        msg->entries[0].speed = badVal;
        TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
        TEST_CHECK_NEAR(*(float*)(truck.data() + VEH_SPEED_OFFSET), 90.0f, 1e-4f); // Retained!
    }

    return true;
}

static bool SubTest_M9_4_Challenger1_Passenger4ClassesAndCargoAsymmetry()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> bus(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(bus.data() + VEH_ID_OFFSET) = 333;
    *(float*)(bus.data() + VEH_POS_OFFSET + 0) = 200.0f;
    *(float*)(bus.data() + VEH_POS_OFFSET + 4) = 15.0f;
    *(float*)(bus.data() + VEH_POS_OFFSET + 8) = 250.0f;
    *(int*)(bus.data() + VEH_SCHED_IDX_OFFSET) = 1;
    *(float*)(bus.data() + VEH_FUEL_OFFSET) = 45.0f;
    *(float*)(bus.data() + VEH_SPEED_OFFSET) = 35.0f;

    // Setup 4 passenger categories in scrambled order
    struct MockPersonEntry {
        const char* name;
        float amount;
        unsigned int pad;
    };
    static const char kTourLabel[] = "tourists";
    static const char kStudLabel[] = "students";
    static const char kWorkLabel[] = "workers";
    static const char kPassLabel[] = "passengers";
    std::vector<MockPersonEntry> passVec = {
        { kTourLabel, 12.0f, 0 },
        { kStudLabel,  9.0f, 0 },
        { kWorkLabel, 28.0f, 0 },
        { kPassLabel, 15.0f, 0 }
    };
    *(BYTE**)(bus.data() + 0x458) = (BYTE*)passVec.data();
    *(BYTE**)(bus.data() + 0x460) = (BYTE*)(passVec.data() + passVec.size());

    // Setup cargo vector with 2 slots
    struct MockCargoEntry {
        const char* res;
        float amount;
        float pad;
    };
    static const char kResGravel[] = "gravel";
    static const char kResSteel[]  = "steel";
    std::vector<MockCargoEntry> cargoVec = {
        { kResGravel, 5.0f, 0.0f },
        { kResSteel, 10.0f, 0.0f }
    };
    *(BYTE**)(bus.data() + VEH_CARGO_OFFSET)     = (BYTE*)cargoVec.data();
    *(BYTE**)(bus.data() + VEH_CARGO_OFFSET + 8) = (BYTE*)(cargoVec.data() + cargoVec.size());

    BYTE* vehList[1] = { bus.data() };
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET) = vehList;
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET + 8) = vehList + 1;

    std::vector<BYTE> pkt(4096, 0);
    size_t sz = 0;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &sz, true));
    VehicleSoftSyncMsg_M4* msg = (VehicleSoftSyncMsg_M4*)pkt.data();
    TEST_CHECK(msg->count == 1);

    // Verify all 4 captured despite scrambled order
    TEST_CHECK_NEAR(msg->entries[0].passengers, 15.0f, 1e-4f);
    TEST_CHECK_NEAR(msg->entries[0].workers, 28.0f, 1e-4f);
    TEST_CHECK_NEAR(msg->entries[0].students, 9.0f, 1e-4f);
    TEST_CHECK_NEAR(msg->entries[0].tourists, 12.0f, 1e-4f);

    // Update with new values
    msg->entries[0].passengers = 20.0f;
    msg->entries[0].workers = 35.0f;
    msg->entries[0].students = 14.0f;
    msg->entries[0].tourists = 18.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    TEST_CHECK_NEAR(passVec[3].amount, 20.0f, 1e-4f); // passengers
    TEST_CHECK_NEAR(passVec[2].amount, 35.0f, 1e-4f); // workers
    TEST_CHECK_NEAR(passVec[1].amount, 14.0f, 1e-4f); // students
    TEST_CHECK_NEAR(passVec[0].amount, 18.0f, 1e-4f); // tourists

    // Adversarial passenger wire input (negative and NaN) must be ignored
    msg->entries[0].passengers = -5.0f;
    msg->entries[0].workers = std::numeric_limits<float>::quiet_NaN();
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    TEST_CHECK_NEAR(passVec[3].amount, 20.0f, 1e-4f); // Unchanged!
    TEST_CHECK_NEAR(passVec[2].amount, 35.0f, 1e-4f); // Unchanged!

    // Cargo slot count asymmetry: Peer claims 6 cargo slots, but local vehicle only has 2
    msg->entries[0].cargoCount = 6;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz)); // No crash, no overrun

    // Corrupted cargo count (250) on wire
    msg->entries[0].cargoCount = 250;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz)); // Clamped safely

    return true;
}

static bool SubTest_M9_4_Challenger1_MachineryAndTransitSmoothing()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // Construction building
    std::vector<BYTE> conBld(BUILDING_STRUCT_BYTES, 0);
    InitMockSoftSyncBuildingIdentity(conBld.data(), 901);
    *(float*)(conBld.data() + BLD_PROGRESS_OFFSET) = 0.45f; // Unfinished construction!

    std::vector<BYTE> crane(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(crane.data() + VEH_ID_OFFSET) = 555;
    *(float*)(crane.data() + VEH_SPEED_OFFSET) = 0.0f; // Stationary!
    *(BYTE**)(crane.data() + VEH_STOPPED_BLD_OFFSET) = conBld.data();

    BYTE* vehList[1] = { crane.data() };
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET) = vehList;
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET + 8) = vehList + 1;

    // In regular sweep (immediate = false), active machinery on construction sites MUST NOT be skipped!
    std::vector<BYTE> pkt(4096, 0);
    size_t sz = 0;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &sz, false));
    VehicleSoftSyncMsg_M4* msg = (VehicleSoftSyncMsg_M4*)pkt.data();
    TEST_CHECK(msg->count == 1);
    TEST_CHECK(msg->entries[0].vehicleId == 555);

    // Completed building with normal stationary vehicle
    *(float*)(conBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *(unsigned char*)(crane.data() + VEH_WORKER_SIM_FLAG_OFFSET) = 0;
    sz = 0;
    VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &sz, false);
    msg = (VehicleSoftSyncMsg_M4*)pkt.data();
    TEST_CHECK(msg->count == 0); // Vehicle was skipped as stationary parked!

    // In immediate sweep, even finished-site parked vehicle is captured
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &sz, true));
    msg = (VehicleSoftSyncMsg_M4*)pkt.data();
    TEST_CHECK(msg->count == 1);

    // In-transit position smoothing vs snapping
    std::vector<BYTE> bus(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(bus.data() + VEH_ID_OFFSET) = 777;
    *(float*)(bus.data() + VEH_POS_OFFSET + 0) = 500.0f;
    *(float*)(bus.data() + VEH_POS_OFFSET + 4) = 20.0f;
    *(float*)(bus.data() + VEH_POS_OFFSET + 8) = 500.0f;
    *(int*)(bus.data() + VEH_SCHED_IDX_OFFSET) = 0;
    *(float*)(bus.data() + VEH_SPEED_OFFSET) = 30.0f;

    // Active engine path via waypoints
    *(uintptr_t*)(bus.data() + 0x6A0) = 0x2000;
    *(uintptr_t*)(bus.data() + 0x6A8) = 0x2030;
    TEST_CHECK(VehicleSoftSync_HasActiveEnginePathForTest(bus.data()));

    vehList[0] = bus.data();
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &sz, true));
    msg = (VehicleSoftSyncMsg_M4*)pkt.data();

    // 10m drift (< 50m): blended
    msg->entries[0].pos[0] = 510.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    VehicleSoftSyncDiagStats stats = {};
    VehicleSoftSync_GetDiagStats(&stats);
    TEST_CHECK(stats.posBlended >= 1);

    // 55m-65m drift (>= 50m) with active path: bounded active-path catch-up (posBlended++, NOT snapped)
    const unsigned long long snappedBefore = stats.posSnapped;
    const unsigned long long blendedBefore = stats.posBlended;
    msg->entries[0].pos[0] = 565.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    VehicleSoftSync_GetDiagStats(&stats);
    TEST_CHECK(stats.posBlended == blendedBefore + 1);
    TEST_CHECK(stats.posSnapped == snappedBefore); // Bounded catch-up, not snapped while navigating!

    // 65m drift without active path: reset bus to 500.0f and clear +0x6A0/+0x6A8 -> snapped!
    *(float*)(bus.data() + VEH_POS_OFFSET + 0) = 500.0f;
    *(uintptr_t*)(bus.data() + 0x6A0) = 0;
    *(uintptr_t*)(bus.data() + 0x6A8) = 0;
    TEST_CHECK(!VehicleSoftSync_HasActiveEnginePathForTest(bus.data()));
    msg->entries[0].pos[0] = 565.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    VehicleSoftSync_GetDiagStats(&stats);
    TEST_CHECK(stats.posSnapped > snappedBefore); // Snapped!

    return true;
}

bool Test_Stress_M9_4_Challenger1()
{
    printf("    [Challenger1-1: Exhaustive 14-Network Sensitivity & Hashing] ...\n"); fflush(stdout);
    if (!SubTest_M9_4_Challenger1_StateHash14Networks()) return false;

    printf("    [Challenger1-2: Subsystem Mutations (Constructions, Lines, Loans, Science)] ...\n"); fflush(stdout);
    if (!SubTest_M9_4_Challenger1_StateHashSubsystemsMutations()) return false;

    printf("    [Challenger1-3: EvaluateStateSummaryDiff Completeness & False Negative Audit] ...\n"); fflush(stdout);
    if (!SubTest_M9_4_Challenger1_EvaluateStateSummaryDiffAudit()) return false;

    printf("    [Challenger1-4: Fuel & Speed Boundary Fuzzing (NaN, Inf, Negatives)] ...\n"); fflush(stdout);
    if (!SubTest_M9_4_Challenger1_FuelAndSpeedBoundaryFuzzing()) return false;

    printf("    [Challenger1-5: 4-Class Passengers & Cargo Slot Asymmetry Stress] ...\n"); fflush(stdout);
    if (!SubTest_M9_4_Challenger1_Passenger4ClassesAndCargoAsymmetry()) return false;

    printf("    [Challenger1-6: Construction Machinery Capture & In-Transit Smoothing] ...\n"); fflush(stdout);
    if (!SubTest_M9_4_Challenger1_MachineryAndTransitSmoothing()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Test 50: Stress_M9_4_Challenger2 (Adversarial Stress Testing of Features 39 & 40)
// ---------------------------------------------------------------------------

#define Test_Stress_M9_4_Challenger2 Test_Stress_M9_4_Challenger2_StaticImpl
#include "m9_4_challenger2_stress.cpp"
#undef Test_Stress_M9_4_Challenger2

bool Test_Stress_M9_4_Challenger2()
{
    return Test_Stress_M9_4_Challenger2_StaticImpl();
}

// ---------------------------------------------------------------------------
// Test: Perf_SiteRandFlatTableAndSwitchInPlaceCompare (M3 Phase 2A-2C)
// ---------------------------------------------------------------------------

static inline unsigned long long TestPerf_RefSplitMix(unsigned long long x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

static inline int TestPerf_ExpectedSiteRand(unsigned long long seed, unsigned site, unsigned callIdx)
{
    unsigned long long x = TestPerf_RefSplitMix(seed ^ ((unsigned long long)site << 32) ^ callIdx);
    return (int)((x >> 33) & 0x7FFF);
}

static bool SubTest_Perf_SiteRandFlatTable()
{
    ResetMockWorldMemory();
    Determinism_SetActiveForTest(true);
    const unsigned long long kSeed = 0x123456789ABCDEF0ULL;
    Determinism_SetSeedForTest(kSeed);

    // 1. 64 distinct RVAs (63 normal + kSiteEmpty sentinel 0xFFFFFFFFu), interleaved 5 draws each
    std::vector<unsigned> sites(64, 0u);
    for (size_t i = 0; i < 63; ++i) {
        sites[i] = (i == 0) ? 0x6A3D15u : (0x100100u + (unsigned)i * 0x1234u);
    }
    sites[63] = 0xFFFFFFFFu; // kSiteEmpty sentinel must bypass flat slots into overflow

    for (unsigned draw = 0; draw < 5; ++draw) {
        for (size_t i = 0; i < sites.size(); ++i) {
            const int got = Determinism_SiteRandForTest(sites[i]);
            const int exp = TestPerf_ExpectedSiteRand(kSeed, sites[i], draw);
            TEST_CHECK(got == exp);
        }
    }
    unsigned flatCount = 0;
    size_t overflowCount = 0;
    Determinism_GetSiteTableStatsForTest(false, &flatCount, &overflowCount);
    TEST_CHECK(flatCount == 63u);
    TEST_CHECK(overflowCount == 1u);

    // 2. Restart clears flat table + overflow and resets call indices to 0
    Determinism_Restart();
    for (size_t i = 0; i < 64; ++i) {
        const unsigned s = 0x200000u + (unsigned)i * 0x100u;
        TEST_CHECK(Determinism_SiteRandForTest(s) == TestPerf_ExpectedSiteRand(kSeed, s, 0u));
    }
    Determinism_GetSiteTableStatsForTest(false, &flatCount, &overflowCount);
    TEST_CHECK(flatCount == 64u);
    TEST_CHECK(overflowCount == 0u);

    // 3. 1700 distinct RVAs (> kSiteMaxLoad 1536) + hash collisions trigger overflow with bit-exact parity
    Determinism_Restart();
    std::vector<unsigned> manySites;
    manySites.reserve(1700);
    for (unsigned i = 0; i < 1700u; ++i) {
        // Stride by 2048 every 4th entry to force hash/linear-probe collisions too
        const unsigned s = (i % 4u == 0u) ? (0x300000u + (i / 4u) * 2048u) : (0x500000u + i * 17u);
        manySites.push_back(s);
    }
    for (unsigned round = 0; round < 3u; ++round) {
        for (unsigned s : manySites) {
            const int got = Determinism_SiteRandForTest(s);
            const int exp = TestPerf_ExpectedSiteRand(kSeed, s, round);
            TEST_CHECK(got == exp);
        }
    }
    Determinism_GetSiteTableStatsForTest(false, &flatCount, &overflowCount);
    TEST_CHECK(flatCount == 1536u);
    TEST_CHECK(overflowCount >= 164u);

    // 4. Determinism_PrivateScope & g_privateWorker stream isolation
    Determinism_Restart();
    const unsigned kSharedSite = 0x412345u;
    for (unsigned c = 0; c < 3u; ++c) {
        TEST_CHECK(Determinism_SiteRandForTest(kSharedSite) == TestPerf_ExpectedSiteRand(kSeed, kSharedSite, c));
    }
    {
        Determinism_PrivateScope priv(true);
        for (unsigned c = 0; c < 5u; ++c) {
            TEST_CHECK(Determinism_SiteRandForTest(kSharedSite) == TestPerf_ExpectedSiteRand(kSeed, kSharedSite, c));
        }
    }
    // Public stream resumes at callIdx = 3
    TEST_CHECK(Determinism_SiteRandForTest(kSharedSite) == TestPerf_ExpectedSiteRand(kSeed, kSharedSite, 3u));

    Determinism_SetPrivateWorker(GetCurrentThreadId());
    TEST_CHECK(Determinism_SiteRandForTest(kSharedSite) == TestPerf_ExpectedSiteRand(kSeed, kSharedSite, 5u));
    Determinism_SetPrivateWorker(0);
    TEST_CHECK(Determinism_SiteRandForTest(kSharedSite) == TestPerf_ExpectedSiteRand(kSeed, kSharedSite, 4u));

    // Verify EXE vs DLL ASLR normalization stability (fix for DLL IAT RNG callers like InviteCitizensNow)
    const uintptr_t exeBaseA = 0x7FF6A0000000ULL;
    const uintptr_t dllBaseA = 0x7FF910000000ULL;
    const uintptr_t exeBaseB = 0x7FF740000000ULL;
    const uintptr_t dllBaseB = 0x7FF8E0000000ULL;
    const size_t dllSize = 0x200000u;
    const unsigned exeRva = 0x00422E60u;
    const unsigned dllOff = 0x0003A120u;
    const unsigned normExeA = Determinism_NormalizeSiteRvaForTest(exeBaseA + exeRva, exeBaseA, dllBaseA, dllSize);
    const unsigned normExeB = Determinism_NormalizeSiteRvaForTest(exeBaseB + exeRva, exeBaseB, dllBaseB, dllSize);
    TEST_CHECK(normExeA == exeRva && normExeB == exeRva);
    const unsigned normDllA = Determinism_NormalizeSiteRvaForTest(dllBaseA + dllOff, exeBaseA, dllBaseA, dllSize);
    const unsigned normDllB = Determinism_NormalizeSiteRvaForTest(dllBaseB + dllOff, exeBaseB, dllBaseB, dllSize);
    TEST_CHECK(normDllA == (0x80000000u | dllOff) && normDllB == normDllA);
    TEST_CHECK(Determinism_SiteRandForTest(normDllA) == TestPerf_ExpectedSiteRand(kSeed, normDllB, 0u));

    Determinism_SetActiveForTest(false);
    return true;
}

static bool SubTest_Perf_KeyDownAndFillingEventCache()
{
    ResetMockWorldMemory();
    Determinism_SetActiveForTest(true);

    // 1. 32-entry retAddr cache in H_getKeyDown
    static const uint8_t kDummyCode[256] = {};
    bool hit = true;
    TEST_CHECK(!Determinism_IsKeyDownSuppressedForTest(kDummyCode + 0, &hit));
    TEST_CHECK(!hit); // cold miss
    TEST_CHECK(!Determinism_IsKeyDownSuppressedForTest(kDummyCode + 0, &hit));
    TEST_CHECK(hit);  // warm hit

    // Insert 48 distinct return addresses (more than 32 slots -> evictions handled cleanly)
    for (size_t i = 0; i < 48; ++i) {
        TEST_CHECK(!Determinism_IsKeyDownSuppressedForTest(kDummyCode + i, &hit));
    }
    // Re-query last address: must be a warm cache hit
    TEST_CHECK(!Determinism_IsKeyDownSuppressedForTest(kDummyCode + 47, &hit));
    TEST_CHECK(hit);

    // 2. H_setEvent g_fillingStartEvent fast-path & invalidation
    std::vector<BYTE> fillingObj(0x100, 0);
    HANDLE hStart = (HANDLE)0x1234;
    HANDLE hOther = (HANDLE)0x5678;
    *(uint64_t*)(g_mockExeBuffer + FILLING_OBJ_RVA) = (uint64_t)(uintptr_t)fillingObj.data();
    *(HANDLE*)(fillingObj.data() + FILLING_START_EVENT_OFFSET) = hStart;
    *(BYTE*)(fillingObj.data() + FILLING_QUIT_OFFSET) = 0;

    Determinism_Restart(); // starts with empty g_fillingStartEvent cache
    bool matched = false;
    bool fastSkip = false;

    // First unrelated SetEvent runs slow path and populates g_fillingStartEvent
    TEST_CHECK(!Determinism_SetEventFastPathForTest(hOther, &matched, &fastSkip));
    TEST_CHECK(!matched);
    TEST_CHECK(!fastSkip);

    // Second unrelated SetEvent hits atomic fast-skip (zero SEH)
    TEST_CHECK(!Determinism_SetEventFastPathForTest(hOther, &matched, &fastSkip));
    TEST_CHECK(!matched);
    TEST_CHECK(fastSkip);

    // Matching Filling event runs check and returns true (active wait)
    TEST_CHECK(Determinism_SetEventFastPathForTest(hStart, &matched, &fastSkip));
    TEST_CHECK(matched);
    TEST_CHECK(!fastSkip);

    // Shutdown (quit = 1) clears queues AND invalidates g_fillingStartEvent
    std::vector<BYTE*> fillingVehs = { fillingObj.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_FILLING_VEHICLES_BEGIN_RVA, fillingVehs);
    *(BYTE*)(fillingObj.data() + FILLING_QUIT_OFFSET) = 1;
    TEST_CHECK(!Determinism_SetEventFastPathForTest(hStart, &matched, &fastSkip));
    TEST_CHECK(matched);
    TEST_CHECK(*(BYTE***)(g_mockExeBuffer + VEC_FILLING_VEHICLES_BEGIN_RVA) ==
               *(BYTE***)(g_mockExeBuffer + VEC_FILLING_VEHICLES_END_RVA));

    // Regression: unrelated SetEvent while quit == 1 must NOT re-cache dying hStart
    TEST_CHECK(!Determinism_SetEventFastPathForTest(hOther, &matched, &fastSkip));
    TEST_CHECK(!matched);
    TEST_CHECK(!fastSkip);

    // Swap to a new startEvent; next SetEvent(hNewStart) directly must NOT fast-skip on stale hStart
    HANDLE hNewStart = (HANDLE)0x9ABC;
    *(HANDLE*)(fillingObj.data() + FILLING_START_EVENT_OFFSET) = hNewStart;
    *(BYTE*)(fillingObj.data() + FILLING_QUIT_OFFSET) = 0;
    TEST_CHECK(Determinism_SetEventFastPathForTest(hNewStart, &matched, &fastSkip));
    TEST_CHECK(matched);
    TEST_CHECK(!fastSkip);

    // Next unrelated SetEvent warms cache to hNewStart, then hits fast-skip
    TEST_CHECK(!Determinism_SetEventFastPathForTest(hOther, &matched, &fastSkip));
    TEST_CHECK(!matched);
    TEST_CHECK(fastSkip);

    // Regression: interleaved H_createEventW(L"FillingrStart") + SetEvent(hOther) before obj+0x60 update
    HANDLE hCreatedSeq = Determinism_CreateEventForTest(L"FillingrStart");
    TEST_CHECK(hCreatedSeq != nullptr);
    TEST_CHECK(!Determinism_SetEventFastPathForTest(hOther, &matched, &fastSkip));
    TEST_CHECK(!matched);
    TEST_CHECK(!fastSkip);
    *(HANDLE*)(fillingObj.data() + FILLING_START_EVENT_OFFSET) = hCreatedSeq;
    TEST_CHECK(Determinism_SetEventFastPathForTest(hCreatedSeq, &matched, &fastSkip));
    TEST_CHECK(matched);
    TEST_CHECK(!fastSkip);
    CloseHandle(hCreatedSeq);

    // Regression: concurrent H_createEventW(L"FillingrStart") vs SetEvent(hOther) stress
    std::atomic<bool> stopWorker{ false };
    std::thread renderHammer([&]() {
        bool m = false;
        bool fs = false;
        while (!stopWorker.load(std::memory_order_acquire)) {
            (void)Determinism_SetEventFastPathForTest(hOther, &m, &fs);
        }
    });
    struct ThreadJoinGuard {
        std::atomic<bool>& stopFlag;
        std::thread& th;
        ThreadJoinGuard(std::atomic<bool>& s, std::thread& t) : stopFlag(s), th(t) {}
        ~ThreadJoinGuard()
        {
            stopFlag.store(true, std::memory_order_release);
            if (th.joinable()) th.join();
        }
        ThreadJoinGuard(const ThreadJoinGuard&) = delete;
        ThreadJoinGuard& operator=(const ThreadJoinGuard&) = delete;
    } hammerGuard(stopWorker, renderHammer);

    for (int iter = 0; iter < 100; ++iter) {
        HANDLE hOldIter = (HANDLE)(uintptr_t)(0x20000u + (unsigned)iter * 4u);
        (void)InterlockedExchangePointer(
            reinterpret_cast<PVOID volatile*>(fillingObj.data() + FILLING_START_EVENT_OFFSET), hOldIter);
        Determinism_Restart();
        (void)Determinism_SetEventFastPathForTest(hOther, &matched, &fastSkip);
        HANDLE hNewIter = Determinism_CreateEventForTest(L"FillingrStart");
        if (!hNewIter) return false;
        YieldProcessor();
        (void)InterlockedExchangePointer(
            reinterpret_cast<PVOID volatile*>(fillingObj.data() + FILLING_START_EVENT_OFFSET), hNewIter);
        const bool waitRes = Determinism_SetEventFastPathForTest(hNewIter, &matched, &fastSkip);
        if (!(waitRes && matched && !fastSkip)) {
            printf("  [DIAG] iter=%d waitRes=%d matched=%d fastSkip=%d hOldIter=%p hNewIter=%p obj60=%p\n",
                   iter, (int)waitRes, (int)matched, (int)fastSkip,
                   (void*)hOldIter, (void*)hNewIter,
                   (void*)(*(HANDLE*)(fillingObj.data() + FILLING_START_EVENT_OFFSET)));
            CloseHandle(hNewIter);
            return false;
        }
        CloseHandle(hNewIter);
    }
    stopWorker.store(true, std::memory_order_release);
    renderHammer.join();

    Determinism_SetActiveForTest(false);
    return true;
}

static bool SubTest_Perf_SwitchInPlaceCompareAndBackoff()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BuildingSwitches_Reset();
    VehicleSwitches_Reset();
    Commands_SetSession(COMMANDS_HOST);

    // Mock building + 1 storage slot
    std::vector<BYTE> bldType(0x400, 0);
    *(int*)(bldType.data() + BLD_TYPE_CAT_OFF) = 0x1C;
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    *(unsigned*)bld.data() = 201u;
    *(BYTE**)(bld.data() + 0x318) = bldType.data();
    float posB[3] = { 100.0f, 0.0f, 100.0f };
    memcpy(bld.data() + 0x350, posB, sizeof(posB));
    *(uint32_t*)(bld.data() + 0x500) = 0x11112222u;

    std::vector<BYTE> bldSlot(BLD_STORAGE_SLOT_SIZE, 0);
    *(uint32_t*)(bldSlot.data() + 0x50) = 0x22223333u;
    *(BYTE**)(bld.data() + BLD_STORAGE_OFFSET) = bldSlot.data();
    *(BYTE**)(bld.data() + BLD_STORAGE_OFFSET + 8) = bldSlot.data() + BLD_STORAGE_SLOT_SIZE;

    // Source slot target building + source slot entry at +0xF78
    std::vector<BYTE> srcBld1(BUILDING_STRUCT_BYTES, 0), srcBld2(BUILDING_STRUCT_BYTES, 0);
    *(unsigned*)srcBld1.data() = 202u;
    *(unsigned*)srcBld2.data() = 203u;
    *(BYTE**)(srcBld1.data() + 0x318) = bldType.data();
    *(BYTE**)(srcBld2.data() + 0x318) = bldType.data();
    float posS1[3] = { 120.0f, 0.0f, 100.0f };
    float posS2[3] = { 140.0f, 0.0f, 100.0f };
    memcpy(srcBld1.data() + 0x350, posS1, sizeof(posS1));
    memcpy(srcBld2.data() + 0x350, posS2, sizeof(posS2));

    struct MockSourceSlot {
        uint64_t source;
        uint64_t kind;
    };
    MockSourceSlot srcSlotEntry = { (uint64_t)(uintptr_t)srcBld1.data(), 1u };
    *(BYTE**)(bld.data() + 0xF78) = (BYTE*)&srcSlotEntry;
    *(BYTE**)(bld.data() + 0xF80) = (BYTE*)(&srcSlotEntry + 1);

    std::vector<BYTE*> mockBlds = { bld.data(), srcBld1.data(), srcBld2.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);

    // Mock vehicle + 1 stop record (0x198) + 1 cargo record (0x10)
    std::vector<BYTE> veh(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(veh.data() + VEH_ID_OFFSET) = 601u;
    *(uint32_t*)(veh.data() + 0x610) = 0x33334444u;
    std::vector<BYTE> stopRec(0x198, 0);
    *(uint32_t*)(stopRec.data() + 0x20) = 0x44445555u;
    *(BYTE**)(veh.data() + 0x638) = stopRec.data();
    *(BYTE**)(veh.data() + 0x640) = stopRec.data() + stopRec.size();
    std::vector<BYTE> cargoRec(0x10, 0);
    *(uint32_t*)(cargoRec.data() + 0x0C) = 1u;
    *(BYTE**)(veh.data() + 0x3B8) = cargoRec.data();
    *(BYTE**)(veh.data() + 0x3C0) = cargoRec.data() + cargoRec.size();
    std::vector<BYTE*> mockVehs = { veh.data() };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_RVA + WORLD_VEHICLES_OFFSET, mockVehs);

    // Mock open windows vector at WORLD_OPEN_WINDOWS_BEGIN_RVA (0x9E19D0)
    std::vector<BYTE> win0(0x300, 0), win1(0x300, 0);
    *(uint64_t*)(win0.data() + SWITCH_WINDOW_OBJECT_OFF) = (uint64_t)(uintptr_t)bld.data();
    *(unsigned*)(win0.data() + SWITCH_WINDOW_KIND_OFF) = 1u;
    *(uint64_t*)(win1.data() + SWITCH_WINDOW_OBJECT_OFF) = (uint64_t)(uintptr_t)veh.data();
    *(unsigned*)(win1.data() + SWITCH_WINDOW_KIND_OFF) = 2u;
    std::vector<BYTE*> openWins = { win0.data(), win1.data() };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA, openWins);

    // 1. 31 clean idle samples -> sampleEvery stays 16, zero mismatch copies
    SwitchPerfStatsForTest bsInit = {}, vsInit = {};
    BuildingSwitches_GetStatsForTest(&bsInit);
    VehicleSwitches_GetStatsForTest(&vsInit);
    g_mockExeBuffer[SWITCH_PRESS_RVA] = 0;
    for (int f = 0; f < 31 * 16; ++f) {
        BuildingSwitches_Before(false);
        BuildingSwitches_After(false);
        VehicleSwitches_Before(false);
        VehicleSwitches_After(false);
    }
    SwitchPerfStatsForTest bs = {}, vs = {};
    BuildingSwitches_GetStatsForTest(&bs);
    VehicleSwitches_GetStatsForTest(&vs);
    TEST_CHECK(bs.sampleEvery == 16u && bs.cleanSamples == 31u);
    TEST_CHECK(vs.sampleEvery == 16u && vs.cleanSamples == 31u);
    TEST_CHECK(bs.mismatchCopyCount == 0 && bs.cmpScratchCapacity == bsInit.cmpScratchCapacity);
    TEST_CHECK(vs.mismatchCopyCount == 0 && vs.cmpScratchCapacity == vsInit.cmpScratchCapacity);

    // 2. 32nd clean sample engages 128-frame idle backoff
    for (int f = 0; f < 16; ++f) {
        BuildingSwitches_Before(false);
        BuildingSwitches_After(false);
        VehicleSwitches_Before(false);
        VehicleSwitches_After(false);
    }
    BuildingSwitches_GetStatsForTest(&bs);
    VehicleSwitches_GetStatsForTest(&vs);
    TEST_CHECK(bs.sampleEvery == 128u && bs.cleanSamples == 32u);
    TEST_CHECK(vs.sampleEvery == 128u && vs.cleanSamples == 32u);

    // 3. 127 frames idle with unchanged WINDOWS_RVA must NOT snapshot; 128th frame snapshots
    const unsigned long long bSnapsAtBackoff = bs.snapshotCount;
    const unsigned long long vSnapsAtBackoff = vs.snapshotCount;
    for (int f = 0; f < 127; ++f) {
        BuildingSwitches_Before(false);
        BuildingSwitches_After(false);
        VehicleSwitches_Before(false);
        VehicleSwitches_After(false);
    }
    BuildingSwitches_GetStatsForTest(&bs);
    VehicleSwitches_GetStatsForTest(&vs);
    TEST_CHECK(bs.snapshotCount == bSnapsAtBackoff);
    TEST_CHECK(vs.snapshotCount == vSnapsAtBackoff);

    BuildingSwitches_Before(false);
    BuildingSwitches_After(false);
    VehicleSwitches_Before(false);
    VehicleSwitches_After(false);
    BuildingSwitches_GetStatsForTest(&bs);
    VehicleSwitches_GetStatsForTest(&vs);
    TEST_CHECK(bs.snapshotCount == bSnapsAtBackoff + 1ull);
    TEST_CHECK(vs.snapshotCount == vSnapsAtBackoff + 1ull);

    // 4. Changing WINDOWS_RVA window object/list resets sampleEvery back to 16 immediately
    *(uint64_t*)(win0.data() + SWITCH_WINDOW_OBJECT_OFF) = (uint64_t)(uintptr_t)srcBld1.data();
    BuildingSwitches_Before(false);
    BuildingSwitches_After(false);
    VehicleSwitches_Before(false);
    VehicleSwitches_After(false);
    BuildingSwitches_GetStatsForTest(&bs);
    VehicleSwitches_GetStatsForTest(&vs);
    TEST_CHECK(bs.sampleEvery == 16u && bs.cleanSamples == 0u);
    TEST_CHECK(vs.sampleEvery == 16u && vs.cleanSamples == 0u);

    // Re-engage 128-frame backoff, then test click instant reset + mismatch copy/revert + scratch reuse
    for (int f = 0; f < 32 * 16; ++f) {
        BuildingSwitches_Before(false);
        BuildingSwitches_After(false);
        VehicleSwitches_Before(false);
        VehicleSwitches_After(false);
    }
    BuildingSwitches_GetStatsForTest(&bs);
    VehicleSwitches_GetStatsForTest(&vs);
    TEST_CHECK(bs.sampleEvery == 128u && vs.sampleEvery == 128u);

    g_mockExeBuffer[SWITCH_PRESS_RVA] = 1;
    BuildingSwitches_Before(false);
    VehicleSwitches_Before(false);
    SourceSlots_Before(false);

    *(uint32_t*)(bld.data() + 0x500) = 0x3F800000u;
    *(uint32_t*)(bldSlot.data() + 0x50) = 0x40000000u;
    *(uint32_t*)(veh.data() + 0x610) = 0x40400000u;
    *(uint32_t*)(stopRec.data() + 0x20) = 0x40800000u;
    srcSlotEntry.source = (uint64_t)(uintptr_t)srcBld2.data();

    BuildingSwitches_After(false);
    VehicleSwitches_After(false);
    SourceSlots_After(false);
    g_mockExeBuffer[SWITCH_PRESS_RVA] = 0;

    // Verify local memory reverted & commands submitted
    TEST_CHECK(*(uint32_t*)(bld.data() + 0x500) == 0x11112222u);
    TEST_CHECK(*(uint32_t*)(bldSlot.data() + 0x50) == 0x22223333u);
    TEST_CHECK(*(uint32_t*)(veh.data() + 0x610) == 0x33334444u);
    TEST_CHECK(*(uint32_t*)(stopRec.data() + 0x20) == 0x44445555u);
    TEST_CHECK(srcSlotEntry.source == (uint64_t)(uintptr_t)srcBld1.data());

    BuildingSwitches_GetStatsForTest(&bs);
    VehicleSwitches_GetStatsForTest(&vs);
    TEST_CHECK(bs.sampleEvery == 16u);
    TEST_CHECK(vs.sampleEvery == 16u);
    TEST_CHECK(bs.mismatchCopyCount == 2ull && bs.cmpScratchCapacity >= BUILDING_STRUCT_BYTES);
    TEST_CHECK(vs.mismatchCopyCount == 2ull && vs.cmpScratchCapacity >= VEHICLE_STRUCT_BYTES);

    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(*(uint32_t*)(bld.data() + 0x500) == 0x3F800000u);
    TEST_CHECK(*(uint32_t*)(bldSlot.data() + 0x50) == 0x40000000u);
    TEST_CHECK(*(uint32_t*)(veh.data() + 0x610) == 0x40400000u);
    TEST_CHECK(*(uint32_t*)(stopRec.data() + 0x20) == 0x40800000u);
    TEST_CHECK(srcSlotEntry.source == (uint64_t)(uintptr_t)srcBld2.data());

    // Subsequent clean clicked frame reuses cmpScratchCapacity without incrementing mismatchCopyCount
    const size_t prevBCap = bs.cmpScratchCapacity;
    const size_t prevVCap = vs.cmpScratchCapacity;
    g_mockExeBuffer[SWITCH_PRESS_RVA] = 1;
    BuildingSwitches_Before(false);
    BuildingSwitches_After(false);
    VehicleSwitches_Before(false);
    VehicleSwitches_After(false);
    g_mockExeBuffer[SWITCH_PRESS_RVA] = 0;
    BuildingSwitches_GetStatsForTest(&bs);
    VehicleSwitches_GetStatsForTest(&vs);
    TEST_CHECK(bs.mismatchCopyCount == 2ull && bs.cmpScratchCapacity == prevBCap);
    TEST_CHECK(vs.mismatchCopyCount == 2ull && vs.cmpScratchCapacity == prevVCap);

    // 5. SEH fault isolation with PAGE_NOACCESS / bad pointers alongside valid objects
    BYTE* badPtr = (BYTE*)0xDEAD000000001000ULL;
    mockBlds = { badPtr, bld.data(), srcBld1.data(), srcBld2.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    mockVehs = { badPtr, veh.data() };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_RVA + WORLD_VEHICLES_OFFSET, mockVehs);

    g_mockExeBuffer[SWITCH_PRESS_RVA] = 1;
    BuildingSwitches_Before(false);
    VehicleSwitches_Before(false);
    SourceSlots_Before(false);
    *(uint32_t*)(bld.data() + 0x500) = 0x41000000u;
    *(uint32_t*)(veh.data() + 0x610) = 0x41200000u;
    srcSlotEntry.source = (uint64_t)(uintptr_t)srcBld1.data();
    BuildingSwitches_After(false);
    VehicleSwitches_After(false);
    SourceSlots_After(false);
    g_mockExeBuffer[SWITCH_PRESS_RVA] = 0;

    TEST_CHECK(*(uint32_t*)(bld.data() + 0x500) == 0x3F800000u);
    TEST_CHECK(*(uint32_t*)(veh.data() + 0x610) == 0x40400000u);
    TEST_CHECK(srcSlotEntry.source == (uint64_t)(uintptr_t)srcBld2.data());

    SourceSlotsPerfStatsForTest sss = {};
    SourceSlots_GetStatsForTest(&sss);
    TEST_CHECK(sss.collectCount >= 2ull && sss.listScratchCapacity >= 4u);

    // 6. >64 open windows (70 windows): window #65 +0x240 mutation resets backoff 128 -> 16
    std::vector<std::vector<BYTE>> manyWins(70, std::vector<BYTE>(0x300, 0));
    std::vector<BYTE*> manyWinPtrs(70, nullptr);
    for (size_t i = 0; i < 70; ++i) {
        *(uint64_t*)(manyWins[i].data() + SWITCH_WINDOW_OBJECT_OFF) = (uint64_t)(uintptr_t)bld.data();
        *(unsigned*)(manyWins[i].data() + SWITCH_WINDOW_KIND_OFF) = 1u;
        manyWinPtrs[i] = manyWins[i].data();
    }
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA, manyWinPtrs);
    BuildingSwitches_Reset();
    VehicleSwitches_Reset();
    g_mockExeBuffer[SWITCH_PRESS_RVA] = 0;
    for (int f = 0; f < 32 * 16; ++f) {
        BuildingSwitches_Before(false);
        BuildingSwitches_After(false);
        VehicleSwitches_Before(false);
        VehicleSwitches_After(false);
    }
    BuildingSwitches_GetStatsForTest(&bs);
    VehicleSwitches_GetStatsForTest(&vs);
    TEST_CHECK(bs.sampleEvery == 128u && vs.sampleEvery == 128u);

    *(uint64_t*)(manyWins[64].data() + SWITCH_WINDOW_OBJECT_OFF) = (uint64_t)(uintptr_t)srcBld1.data();
    BuildingSwitches_Before(false);
    BuildingSwitches_After(false);
    VehicleSwitches_Before(false);
    VehicleSwitches_After(false);
    BuildingSwitches_GetStatsForTest(&bs);
    VehicleSwitches_GetStatsForTest(&vs);
    TEST_CHECK(bs.sampleEvery == 16u && bs.cleanSamples == 0u);
    TEST_CHECK(vs.sampleEvery == 16u && vs.cleanSamples == 0u);

    // 7. Invalid WINDOWS_RVA ({PAGE_NOACCESS, +8}) must still sample at 1/16 (no starvation)
    BYTE* noAccessWinPage = (BYTE*)VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    TEST_CHECK(noAccessWinPage != nullptr);
    if (noAccessWinPage) {
        *(uint64_t*)(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA) = (uint64_t)(uintptr_t)noAccessWinPage;
        *(uint64_t*)(g_mockExeBuffer + WORLD_OPEN_WINDOWS_END_RVA) = (uint64_t)(uintptr_t)(noAccessWinPage + 8);
        BuildingSwitches_Reset();
        VehicleSwitches_Reset();
        for (int f = 0; f < 64; ++f) {
            BuildingSwitches_Before(false);
            BuildingSwitches_After(false);
            VehicleSwitches_Before(false);
            VehicleSwitches_After(false);
        }
        BuildingSwitches_GetStatsForTest(&bs);
        VehicleSwitches_GetStatsForTest(&vs);
        TEST_CHECK(bs.snapshotCount >= 4ull && bs.sampleEvery == 16u);
        TEST_CHECK(vs.snapshotCount >= 4ull && vs.sampleEvery == 16u);
        VirtualFree(noAccessWinPage, 0, MEM_RELEASE);
    }

    Commands_SetSession(COMMANDS_OFF);
    BuildingSwitches_Reset();
    VehicleSwitches_Reset();
    mockBlds.clear();
    mockVehs.clear();
    openWins.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_RVA + WORLD_VEHICLES_OFFSET, mockVehs);
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA, openWins);
    return true;
}

static bool SubTest_Perf_SettingsRoadAnimCoalescedSeh()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    SettingsSync_LockstepReset();
    HeldFrame_Reset();

    // 1. SettingsSync coalesced SEH + actual-size g_lsList with badBld resilience
    std::vector<BYTE> typeBld(0x400, 0);
    *(int*)(typeBld.data() + BLD_TYPE_CAT_OFF) = 0x1C;
    std::vector<BYTE> bld1(BUILDING_STRUCT_BYTES, 0), bld2(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bld1.data() + BLD_TYPE_OFFSET) = typeBld.data();
    *(BYTE**)(bld2.data() + BLD_TYPE_OFFSET) = typeBld.data();
    float pos1[3] = { 10.0f, 0.0f, 10.0f };
    float pos2[3] = { 20.0f, 0.0f, 20.0f };
    memcpy(bld1.data() + OBJ_POS_OFFSET, pos1, sizeof(pos1));
    memcpy(bld2.data() + OBJ_POS_OFFSET, pos2, sizeof(pos2));
    *(float*)(bld1.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET) = 0.25f;
    *(float*)(bld2.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET) = 0.40f;

    BYTE* badBld = (BYTE*)0xDEAD000000002000ULL;
    std::vector<BYTE*> mixedBlds = { bld1.data(), badBld, nullptr, bld2.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mixedBlds);

    Commands_SetSession(COMMANDS_HOST);
    SettingsSync_LockstepBaseline();
    *(float*)(bld2.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET) = 0.90f;
    SettingsSync_LockstepDetect();
    TEST_CHECK_NEAR(*(float*)(bld2.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET), 0.40f, 1e-5f);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK_NEAR(*(float*)(bld2.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET), 0.90f, 1e-5f);
    SettingsSync_LockstepReset();

    // 2. RoadSync_LockstepDirections sorted vector baseline + detect + revert
    const RoadSyncCategoryInfo* fcInfo = RoadSync_GetCategoryInfo(ROAD_SYNC_CATEGORY_FACTORYCONN);
    TEST_CHECK(fcInfo != nullptr);
    std::vector<BYTE> fcMgr(0x300, 0);
    std::vector<std::vector<BYTE>> fcNodes(8, std::vector<BYTE>(0x80, 0));
    std::vector<std::vector<BYTE>> fcSegs(4, std::vector<BYTE>(0x200, 0));
    std::vector<BYTE*> fcSegPtrs(4, nullptr);
    for (int i = 0; i < 4; ++i) {
        *(float*)(fcNodes[i * 2 + 0].data() + 4) = 100.0f + (float)i * 20.0f;
        *(float*)(fcNodes[i * 2 + 1].data() + 4) = 110.0f + (float)i * 20.0f;
        *(BYTE**)(fcSegs[i].data() + 0x20) = fcNodes[i * 2 + 0].data();
        *(BYTE**)(fcSegs[i].data() + 0x28) = fcNodes[i * 2 + 1].data();
        *(int*)(fcSegs[i].data() + SEG_DIRECTION_OFFSET) = (i % 2) + 1;
        fcSegPtrs[i] = fcSegs[i].data();
    }
    *(BYTE***)(fcMgr.data() + MGR_SEGMENTS_BEGIN_OFFSET) = fcSegPtrs.data();
    *(BYTE***)(fcMgr.data() + MGR_SEGMENTS_END_OFFSET) = fcSegPtrs.data() + fcSegPtrs.size();
    *(BYTE**)(g_mockExeBuffer + WORLD_RVA + fcInfo->managerOffset) = fcMgr.data();

    RoadSync_LockstepDirectionsBaseline();
    *(int*)(fcSegs[1].data() + SEG_DIRECTION_OFFSET) = 0;
    *(int*)(fcSegs[3].data() + SEG_DIRECTION_OFFSET) = 1;
    RoadSync_LockstepDirectionsDetect();
    TEST_CHECK(*(int*)(fcSegs[1].data() + SEG_DIRECTION_OFFSET) == 2);
    TEST_CHECK(*(int*)(fcSegs[3].data() + SEG_DIRECTION_OFFSET) == 2);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(*(int*)(fcSegs[1].data() + SEG_DIRECTION_OFFSET) == 0);
    TEST_CHECK(*(int*)(fcSegs[3].data() + SEG_DIRECTION_OFFSET) == 1);

    // 3. HeldFrame building animations batch outer SEH + submesh == nullptr skip + badBld isolation
    std::vector<BYTE> animCtrl(0x100, 0);
    *(int32_t*)(animCtrl.data() + ANIM_CTRL_MAX_FRAMES_OFFSET) = 100;
    std::vector<BYTE> submesh(0x200, 0);
    *(BYTE**)(submesh.data() + MESH_ANIM_CTRL_OFFSET) = animCtrl.data();
    std::vector<BYTE> animType(BLD_TYPE_ANIM_SPEED_OFFSET + 0x40u, 0);
    *(BYTE**)(animType.data() + BLD_TYPE_ANIM_SUBMESH_OFFSET) = submesh.data();
    *(float*)(animType.data() + BLD_TYPE_ANIM_SPEED_OFFSET) = 1.0f;

    std::vector<BYTE> animBld(BUILDING_STRUCT_BYTES, 0);
    *(float*)(animBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *(BYTE**)(animBld.data() + BLD_TYPE_OFFSET) = animType.data();
    *(BYTE**)(animBld.data() + BLD_ANIM_SUBMESH_OFFSET) = submesh.data();
    *(float*)(animBld.data() + BLD_ANIM_FRAME_OFFSET) = 10.0f;
    *(float*)(animBld.data() + BLD_PRODUCED_OFFSET) = 5.0f;

    std::vector<BYTE> staticBld(BUILDING_STRUCT_BYTES, 0);
    *(float*)(staticBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *(BYTE**)(staticBld.data() + BLD_TYPE_OFFSET) = animType.data();
    *(BYTE**)(staticBld.data() + BLD_ANIM_SUBMESH_OFFSET) = nullptr;
    *(float*)(staticBld.data() + BLD_ANIM_FRAME_OFFSET) = 7.0f;

    std::vector<BYTE*> animList = { badBld, staticBld.data(), animBld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_RVA + WORLD_BUILDINGS_OFFSET, animList);
    Determinism_SetActiveForTest(true);
    HeldFrame_Reset();

    HeldFrame_BeforeEarly();
    TEST_CHECK_NEAR(*(float*)(animBld.data() + BLD_ANIM_FRAME_OFFSET), 0.0f, 1e-5f);
    TEST_CHECK_NEAR(*(float*)(staticBld.data() + BLD_ANIM_FRAME_OFFSET), 7.0f, 1e-5f);

    *(int*)(g_mockExeBuffer + BLD_PASS_BUCKET_COUNTER_RVA) = 2; // listIndex 2 matches activeBucket 2
    *(float*)(animBld.data() + BLD_ANIM_FRAME_OFFSET) = 3.0f;
    HeldFrame_AfterEarly();
    TEST_CHECK_NEAR(*(float*)(animBld.data() + BLD_ANIM_FRAME_OFFSET), 10.0f, 1e-4f);

    HeldFrame_StepBuildingAnimations(60.0f);
    TEST_CHECK_NEAR(*(float*)(animBld.data() + BLD_ANIM_FRAME_OFFSET), 10.5f, 1e-4f);
    TEST_CHECK_NEAR(*(float*)(staticBld.data() + BLD_ANIM_FRAME_OFFSET), 7.0f, 1e-5f);

    Determinism_SetActiveForTest(false);
    HeldFrame_Reset();
    Commands_SetSession(COMMANDS_OFF);
    mixedBlds.clear();
    animList.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mixedBlds);
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_RVA + WORLD_BUILDINGS_OFFSET, animList);
    *(BYTE**)(g_mockExeBuffer + WORLD_RVA + fcInfo->managerOffset) = nullptr;
    return true;
}

struct MidLoopFaultCtx {
    BYTE* faultBld;
};

static void MidLoopFaultPassBody(void* rawCtx)
{
    MidLoopFaultCtx* ctx = (MidLoopFaultCtx*)rawCtx;
    DWORD oldProt = 0;
    (void)VirtualProtect(ctx->faultBld, 0x2000, PAGE_NOACCESS, &oldProt);
}

static bool SubTest_Perf_RestoreVisibleKeptMidLoopFault()
{
    BYTE* bld0 = (BYTE*)VirtualAlloc(nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    BYTE* bld1 = (BYTE*)VirtualAlloc(nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    BYTE* bld2 = (BYTE*)VirtualAlloc(nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    TEST_CHECK(bld0 != nullptr && bld1 != nullptr && bld2 != nullptr);
    if (!bld0 || !bld1 || !bld2) {
        if (bld0) VirtualFree(bld0, 0, MEM_RELEASE);
        if (bld1) VirtualFree(bld1, 0, MEM_RELEASE);
        if (bld2) VirtualFree(bld2, 0, MEM_RELEASE);
        return false;
    }

    VisibleKept kept[3] = {
        { bld0, 0, 777.0f },
        { bld1, 0, 888.0f },
        { bld2, 0, 999.0f },
    };
    bld0[0x115A] = 1;
    *(float*)(bld0 + 0x115C) = 123.5f;
    bld1[0x115A] = 1;
    *(float*)(bld1 + 0x115C) = 123.5f;
    bld2[0x115A] = 1;
    *(float*)(bld2 + 0x115C) = 123.5f;

    MidLoopFaultCtx ctx = { bld1 };
    bool inPassAfter = true;
    SimPatches_TestBuildingRenderPassRestore(kept, 3, &MidLoopFaultPassBody, &ctx, &inPassAfter);

    TEST_CHECK(bld0[0x115A] == 0);
    TEST_CHECK_NEAR(*(float*)(bld0 + 0x115C), 777.0f, 1e-5f);
    TEST_CHECK(bld2[0x115A] == 0);
    TEST_CHECK_NEAR(*(float*)(bld2 + 0x115C), 999.0f, 1e-5f);
    TEST_CHECK(!inPassAfter);

    VirtualFree(bld0, 0, MEM_RELEASE);
    VirtualFree(bld1, 0, MEM_RELEASE);
    VirtualFree(bld2, 0, MEM_RELEASE);
    return true;
}

static bool SubTest_Perf_SettingsPartialFaultIsolation()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    SettingsSync_LockstepReset();

    BYTE* noAccessPage = (BYTE*)VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    TEST_CHECK(noAccessPage != nullptr);
    if (!noAccessPage) return false;

    // A. FIELD_SLOT0 PAGE_NOACCESS on category 0x1F with nonzero pay/stopped: 0 false commands, preserves pay/stopped
    std::vector<BYTE> type1F(0x400, 0);
    *(int*)(type1F.data() + BLD_TYPE_CAT_OFF) = 0x1F;
    std::vector<BYTE> bld1F(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bld1F.data() + BLD_TYPE_OFFSET) = type1F.data();
    float pos1F[3] = { 30.0f, 0.0f, 10.0f };
    memcpy(bld1F.data() + OBJ_POS_OFFSET, pos1F, sizeof(pos1F));
    *(unsigned short*)(bld1F.data() + 0x608) = 100u;
    *(bld1F.data() + BLD_STOPPED_OFFSET) = 1u;
    *(BYTE**)(bld1F.data() + BLD_STORAGE_OFFSET) = noAccessPage;
    *(BYTE**)(bld1F.data() + BLD_STORAGE_OFFSET + 8) = noAccessPage + BLD_STORAGE_SLOT_SIZE;

    std::vector<BYTE*> bldVec1F = { bld1F.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec1F);
    Commands_SetSession(COMMANDS_HOST);
    SettingsSync_LockstepBaseline();
    SettingsSync_LockstepDetect();
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    TEST_CHECK(*(unsigned short*)(bld1F.data() + 0x608) == 100u);
    TEST_CHECK(*(bld1F.data() + BLD_STOPPED_OFFSET) == 1u);
    SettingsSync_LockstepReset();

    // B. 2-baseline reuse of g_lsBuildings when slot 0 faults on 2nd Baseline()
    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE, 0);
    *(BYTE**)(g_mockExeBuffer + WORLD_RVA + 0xC350) = resTable.data();
    *(BYTE**)(g_mockExeBuffer + WORLD_RVA + 0xC358) = resTable.data() + resTable.size();

    std::vector<BYTE> type4A(0x400, 0);
    *(int*)(type4A.data() + BLD_TYPE_CAT_OFF) = 0x4A;
    std::vector<BYTE> bld4A(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bld4A.data() + BLD_TYPE_OFFSET) = type4A.data();
    float pos4A[3] = { 50.0f, 0.0f, 50.0f };
    memcpy(bld4A.data() + OBJ_POS_OFFSET, pos4A, sizeof(pos4A));
    *(float*)(bld4A.data() + BLD_UPBRINGING_SLIDERS_OFFSET) = 0.90f;

    std::vector<BYTE> slotsBuf(2u * BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> slot0Entries(0x10, 0);
    std::vector<BYTE> slot1Entries(0x10, 0);
    *(BYTE**)(slot0Entries.data() + 0x00) = resTable.data();
    *(float*)(slot0Entries.data() + 0x08) = 0.50f;
    *(float*)(slot0Entries.data() + 0x0C) = 1.0f;
    *(BYTE**)(slot1Entries.data() + 0x00) = resTable.data();
    *(float*)(slot1Entries.data() + 0x08) = 0.20f;
    *(float*)(slot1Entries.data() + 0x0C) = 1.0f;
    *(BYTE**)(slotsBuf.data() + 0u * BLD_STORAGE_SLOT_SIZE + 0x18) = slot0Entries.data();
    *(BYTE**)(slotsBuf.data() + 0u * BLD_STORAGE_SLOT_SIZE + 0x20) = slot0Entries.data() + 0x10;
    *(BYTE**)(slotsBuf.data() + 1u * BLD_STORAGE_SLOT_SIZE + 0x18) = slot1Entries.data();
    *(BYTE**)(slotsBuf.data() + 1u * BLD_STORAGE_SLOT_SIZE + 0x20) = slot1Entries.data() + 0x10;
    *(BYTE**)(bld4A.data() + BLD_STORAGE_OFFSET) = slotsBuf.data();
    *(BYTE**)(bld4A.data() + BLD_STORAGE_OFFSET + 8) = slotsBuf.data() + slotsBuf.size();

    std::vector<BYTE*> bldVec4A = { bld4A.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec4A);
    SettingsSync_LockstepBaseline();

    // Without Reset(), fault slot 0 before 2nd Baseline() reusing g_lsBuildings[0]
    *(BYTE**)(slotsBuf.data() + 0u * BLD_STORAGE_SLOT_SIZE + 0x18) = noAccessPage;
    *(BYTE**)(slotsBuf.data() + 0u * BLD_STORAGE_SLOT_SIZE + 0x20) = noAccessPage + 0x10;
    SettingsSync_LockstepBaseline();

    *(float*)(slot1Entries.data() + 0x08) = 0.70f;
    *(float*)(bld4A.data() + BLD_UPBRINGING_SLIDERS_OFFSET) = 0.10f;
    SettingsSync_LockstepDetect();
    TEST_CHECK_NEAR(*(float*)(slot1Entries.data() + 0x08), 0.20f, 1e-5f);
    TEST_CHECK_NEAR(*(float*)(bld4A.data() + BLD_UPBRINGING_SLIDERS_OFFSET), 0.90f, 1e-5f);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK_NEAR(*(float*)(slot1Entries.data() + 0x08), 0.70f, 1e-5f);
    TEST_CHECK_NEAR(*(float*)(bld4A.data() + BLD_UPBRINGING_SLIDERS_OFFSET), 0.10f, 1e-5f);

    SettingsSync_LockstepReset();
    Commands_SetSession(COMMANDS_OFF);
    bldVec4A.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec4A);
    *(BYTE**)(g_mockExeBuffer + WORLD_RVA + 0xC350) = nullptr;
    *(BYTE**)(g_mockExeBuffer + WORLD_RVA + 0xC358) = nullptr;
    VirtualFree(noAccessPage, 0, MEM_RELEASE);
    return true;
}

bool TestPerf_SiteRandFlatTableAndSwitchInPlaceCompare()
{
    printf("    [Perf 2C-1: SiteRand 2048-Slot Flat Table Parity, Collisions, Overflow & Scopes] ...\n"); fflush(stdout);
    if (!SubTest_Perf_SiteRandFlatTable()) return false;

    printf("    [Perf 2C-2: H_getKeyDown 32-Entry Cache & H_setEvent Filling Fast-Path] ...\n"); fflush(stdout);
    if (!SubTest_Perf_KeyDownAndFillingEventCache()) return false;

    printf("    [Perf 2B: Switch In-Place memcmp, Scratch Reuse, SEH Isolation & 16->128 Backoff] ...\n"); fflush(stdout);
    if (!SubTest_Perf_SwitchInPlaceCompareAndBackoff()) return false;

    printf("    [Perf 2C-3: SettingsSync, RoadSync Directions & HeldFrame Building Anim Coalesced SEH] ...\n"); fflush(stdout);
    if (!SubTest_Perf_SettingsRoadAnimCoalescedSeh()) return false;

    printf("    [Perf 2A-Reg: RestoreVisibleKeptSafe Mid-Loop Fault & Flag Reset] ...\n"); fflush(stdout);
    if (!SubTest_Perf_RestoreVisibleKeptMidLoopFault()) return false;

    printf("    [Perf 2C-Reg: SettingsSync Partial Fault & 2-Baseline Slot Isolation] ...\n"); fflush(stdout);
    if (!SubTest_Perf_SettingsPartialFaultIsolation()) return false;

    return true;
}

bool SubTest_M6_HeldFrameCoalescedGuardAndVisualParity()
{
    ResetMockWorldMemory();
    HeldFrame_Reset();

    constexpr float kPi = 3.14159265358979323846f;
    std::vector<BYTE> loco(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> wagon(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> locoWheels(4 * VEH_WHEEL_STRUCT_STRIDE, 0);
    std::vector<BYTE> wagonWheels(2 * VEH_WHEEL_STRUCT_STRIDE, 0);
    std::vector<BYTE> dummyTarget(0x40, 0);

    auto initVeh = [](std::vector<BYTE>& v, unsigned id, float x, float steer, BYTE* link, BYTE* wheels, size_t nWheels) {
        *(unsigned*)(v.data() + 0x04) = id;
        *(int32_t*)(v.data() + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
        v[VEH_RENDER_VISIBLE_OFFSET] = 1;
        v[VEH_WORKER_SIM_FLAG_OFFSET] = 1;
        *(BYTE**)(v.data() + VEH_LINK_PTR_OFFSET) = link;
        *(float*)(v.data() + 0xD98 + 0x80) = x;
        *(float*)(v.data() + 0xD98 + 0x30) = x;
        *(float*)(v.data() + VEH_STEER_CURRENT_OFFSET) = steer;
        *(float*)(v.data() + VEH_STEER_TARGET_OFFSET) = steer;
        if (wheels && nWheels > 0) {
            *(BYTE**)(v.data() + VEH_WHEELS_BEGIN_OFFSET) = wheels;
            *(BYTE**)(v.data() + VEH_WHEELS_END_OFFSET)   = wheels + nWheels * VEH_WHEEL_STRUCT_STRIDE;
        }
    };

    // Tick 1: initial positions & wheel angles
    initVeh(loco, 801, 100.0f, 0.10f, wagon.data(), locoWheels.data(), 4);
    initVeh(wagon, 802, 80.0f, 0.0f, nullptr, wagonWheels.data(), 2);
    for (int w = 0; w < 4; ++w) *(float*)(locoWheels.data() + (size_t)w * VEH_WHEEL_STRUCT_STRIDE) = 0.2f * (float)(w + 1);
    for (int w = 0; w < 2; ++w) *(float*)(wagonWheels.data() + (size_t)w * VEH_WHEEL_STRUCT_STRIDE) = 0.5f;

    std::vector<BYTE*> vehList = { loco.data() };
    WriteMockVectorHeader(g_mockExeBuffer + 0xA317E8, vehList);
    HeldFrame_OnSimTick(1);

    // Tick 2: advance positions, steer, wheels
    *(float*)(loco.data() + 0xD98 + 0x80) = 104.0f;
    *(float*)(loco.data() + VEH_STEER_CURRENT_OFFSET) = 0.30f;
    *(float*)(loco.data() + VEH_STEER_TARGET_OFFSET) = 0.60f;
    for (int w = 0; w < 4; ++w) *(float*)(locoWheels.data() + (size_t)w * VEH_WHEEL_STRUCT_STRIDE) = 0.4f * (float)(w + 1);
    *(float*)(wagon.data() + 0xD98 + 0x80) = 84.0f;
    for (int w = 0; w < 2; ++w) *(float*)(wagonWheels.data() + (size_t)w * VEH_WHEEL_STRUCT_STRIDE) = 1.5f;
    HeldFrame_OnSimTick(2);

    struct GuardCtx {
        BYTE* loco;
        BYTE* wagon;
        BYTE* locoWheels;
        BYTE* wagonWheels;
        BYTE* dummyTarget;
        float locoSteerMid;
        float locoWheel0Mid;
        float wagonWheel1Mid;
        BYTE locoFlagMid;
        BYTE wagonFlagMid;
    } ctx = { loco.data(), wagon.data(), locoWheels.data(), wagonWheels.data(), dummyTarget.data(), 0, 0, 0, 1, 1 };

    // 1. Coalesced Guard Begin/End: interpolates wheels/steer/nodes, suppresses flags, restores non-pointer bytes
    TEST_CHECK(HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8, 0.5f, [](void* ud) {
        auto* c = (GuardCtx*)ud;
        c->locoFlagMid = c->loco[VEH_WORKER_SIM_FLAG_OFFSET];
        c->wagonFlagMid = c->wagon[VEH_WORKER_SIM_FLAG_OFFSET];
        c->locoSteerMid = *(const float*)(c->loco + VEH_STEER_CURRENT_OFFSET);
        c->locoWheel0Mid = *(const float*)(c->locoWheels + 0 * VEH_WHEEL_STRUCT_STRIDE);
        c->wagonWheel1Mid = *(const float*)(c->wagonWheels + 1 * VEH_WHEEL_STRUCT_STRIDE);
        // Simulate worker writing non-pointer render word outside nodes
        *(uint64_t*)(c->wagon + 0x400) = 0x123456789ABCDEF0ull;
    }, &ctx));
    TEST_CHECK(ctx.locoFlagMid == 0 && ctx.wagonFlagMid == 0);
    TEST_CHECK_NEAR(ctx.locoSteerMid, 0.20f, 1e-4f);
    TEST_CHECK_NEAR(ctx.locoWheel0Mid, 0.30f, 1e-4f);
    TEST_CHECK_NEAR(ctx.wagonWheel1Mid, 1.00f, 1e-4f);
    TEST_CHECK(loco[VEH_WORKER_SIM_FLAG_OFFSET] == 1);
    TEST_CHECK(wagon[VEH_WORKER_SIM_FLAG_OFFSET] == 1);
    TEST_CHECK_NEAR(*(const float*)(loco.data() + VEH_STEER_CURRENT_OFFSET), 0.30f, 1e-5f);
    TEST_CHECK_NEAR(*(const float*)(loco.data() + VEH_STEER_TARGET_OFFSET), 0.60f, 1e-5f);
    TEST_CHECK_NEAR(*(const float*)(locoWheels.data() + 0 * VEH_WHEEL_STRUCT_STRIDE), 0.40f, 1e-5f);
    TEST_CHECK_NEAR(*(const float*)(wagonWheels.data() + 1 * VEH_WHEEL_STRUCT_STRIDE), 1.50f, 1e-5f);
    TEST_CHECK(*(const uint64_t*)(wagon.data() + 0x400) == 0);
    (void)kPi;

    // 2. HeapPointer refusal inside RestoreVehicleCopySeh (must refuse & increment restoreRefusals)
    *(BYTE**)(wagon.data() + 0x408) = dummyTarget.data();
    HeldFrameDiagStats statsBefore = {};
    HeldFrame_GetDiagStats(&statsBefore);
    bool cleanAfterPtrChange = HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8, 0.0f, [](void* ud) {
        auto* c = (GuardCtx*)ud;
        *(BYTE**)(c->wagon + 0x408) = c->dummyTarget + 16;
    }, &ctx);
    HeldFrameDiagStats statsAfter = {};
    HeldFrame_GetDiagStats(&statsAfter);
    TEST_CHECK(!cleanAfterPtrChange);
    TEST_CHECK(statsAfter.restoreRefusals == statsBefore.restoreRefusals + 1);
    TEST_CHECK(*(BYTE**)(wagon.data() + 0x408) == dummyTarget.data() + 16);

    // 3. Batch worker-flag & visual restore fault isolation across unmapped intermediate vehicle
    BYTE* badVehPage = (BYTE*)VirtualAlloc(nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    TEST_CHECK(badVehPage != nullptr);
    if (badVehPage) {
        *(unsigned*)(badVehPage + 0x04) = 803;
        *(int32_t*)(badVehPage + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
        badVehPage[VEH_RENDER_VISIBLE_OFFSET] = 1;
        badVehPage[VEH_WORKER_SIM_FLAG_OFFSET] = 1;
        std::vector<BYTE*> badList = { loco.data(), badVehPage, wagon.data() };
        WriteMockVectorHeader(g_mockExeBuffer + 0xA317E8, badList);
        HeldFrame_OnSimTick(3);
        struct UnmapVehCtx { BYTE* page; DWORD oldProt; } uctx = { badVehPage, 0 };
        HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8, 0.5f, [](void* ud) {
            auto* u = (UnmapVehCtx*)ud;
            VirtualProtect(u->page, 0x2000, PAGE_NOACCESS, &u->oldProt);
        }, &uctx);
        VirtualProtect(badVehPage, 0x2000, uctx.oldProt, &uctx.oldProt);
        TEST_CHECK(loco[VEH_WORKER_SIM_FLAG_OFFSET] == 1);
        TEST_CHECK(wagon[VEH_WORKER_SIM_FLAG_OFFSET] == 1);
        VirtualFree(badVehPage, 0, MEM_RELEASE);
    }

    // 4. HeldFrame_AfterEarly merged building scan safety + PrepareDoorsAndView empty-buildings regression + HeldFrame_Reset clears view caches
    static int s_mockDrawAgentsCalls = 0;
    s_mockDrawAgentsCalls = 0;
    auto mockNodePos = +[](void*, float* out) -> void* {
        if (out) { out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 0.0f; }
        return out;
    };
    auto mockCamZDist = +[](void*, float*) -> float { return 10.0f; };
    auto mockDrawAgents = +[](void*, void*) { ++s_mockDrawAgentsCalls; };

    *(BYTE**)(g_mockExeBuffer + 0x9DDC88) = g_mockExeBuffer + 0x100; // ENGINE_RVA non-null
    *(void**)(g_mockExeBuffer + 0x8B1858) = (void*)mockNodePos;      // NODE_POSITION_IMPORT
    *(void**)(g_mockExeBuffer + 0x8B2058) = (void*)mockCamZDist;     // CAMERA_ZDISTANCE_IMPORT
    *(float*)(g_mockExeBuffer + 0x95256C) = 100.0f;                  // AGENT_NEAR_RVA
    WriteAbsJmp12(g_mockExeBuffer + 0x87E5D0, (void*)mockDrawAgents); // DRAW_AGENTS_RVA

    std::vector<BYTE> viewRender(0x180, 0);
    viewRender[0x178] = 1;
    std::vector<BYTE> viewBld(0x1170, 0);
    *(BYTE**)(viewBld.data() + 0x5D0) = viewRender.data();
    std::vector<BYTE> viewAgent(0x5A0, 0);
    *(BYTE**)(viewAgent.data() + 0x598) = viewBld.data();

    // Frame 1: buildings=1, agents=1 -> DRAW_AGENTS_RVA called once, view caches populated
    std::vector<BYTE*> viewBlds = { viewBld.data() };
    std::vector<BYTE*> viewAgents = { viewAgent.data() };
    WriteMockVectorHeader(g_mockExeBuffer + 0xA30AD8, viewBlds);
    WriteMockVectorHeader(g_mockExeBuffer + 0xA1EF20 + 0x12760, viewAgents);
    HeldFrame_AfterEarly();
    size_t vSz = 0, nSz = 0, kSz = 0;
    HeldFrame_GetViewCacheSizesForTest(&vSz, &nSz, &kSz);
    TEST_CHECK(s_mockDrawAgentsCalls == 1);
    TEST_CHECK(vSz == 1 && nSz == 1 && kSz == 1);

    // Frame 2: buildings=0, agents=1 -> g_viewBuildings MUST be cleared and DRAW_AGENTS_RVA MUST NOT be called
    viewBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + 0xA30AD8, viewBlds);
    viewBld[0x115A] = 0x55;
    HeldFrame_AfterEarly();
    HeldFrame_GetViewCacheSizesForTest(&vSz, nullptr, nullptr);
    TEST_CHECK(s_mockDrawAgentsCalls == 1);
    TEST_CHECK(vSz == 0);
    TEST_CHECK(viewBld[0x115A] == 0x55);

    // Frame 3 + HeldFrame_Reset(): populates view caches again, then HeldFrame_Reset clears all three
    viewBlds = { viewBld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + 0xA30AD8, viewBlds);
    HeldFrame_AfterEarly();
    HeldFrame_GetViewCacheSizesForTest(&vSz, &nSz, &kSz);
    TEST_CHECK(s_mockDrawAgentsCalls == 2);
    TEST_CHECK(vSz == 1 && nSz == 1 && kSz == 1);

    HeldFrame_Reset();
    HeldFrame_GetViewCacheSizesForTest(&vSz, &nSz, &kSz);
    TEST_CHECK(vSz == 0 && nSz == 0 && kSz == 0);

    viewBlds.clear();
    viewAgents.clear();
    WriteMockVectorHeader(g_mockExeBuffer + 0xA30AD8, viewBlds);
    WriteMockVectorHeader(g_mockExeBuffer + 0xA1EF20 + 0x12760, viewAgents);

    *(BYTE***)(g_mockExeBuffer + 0xA317E8) = nullptr;
    *(BYTE***)(g_mockExeBuffer + 0xA317F0) = nullptr;
    ResetMockWorldMemory();
    return true;
}

// ---------------------------------------------------------------------------
// Test 71: Space Program Phase 2 (Presentation RNG, hashSpace, SoftSync, -119 VehicleType, orbits.dta Zip)
// ---------------------------------------------------------------------------

static bool SubTest_Phase2_PresentationRngSites()
{
    TEST_CHECK(Determinism_IsPresentationSiteForTest(RVA_SPACE_MC_RAND1_RET));
    TEST_CHECK(Determinism_IsPresentationSiteForTest(RVA_SPACE_MC_RAND2_RET));
    TEST_CHECK(Determinism_IsPresentationSiteForTest(RVA_SPACE_EXHAUST_RAND_RET));
    TEST_CHECK(Determinism_IsPresentationSiteForTest(RVA_SPACE_SOUND_RAND1_RET));
    TEST_CHECK(Determinism_IsPresentationSiteForTest(RVA_SPACE_SOUND_RAND2_RET));
    TEST_CHECK(Determinism_IsPresentationSiteForTest(RVA_SPACE_SOUND_RAND3_RET));

    // Space simulation RNG call sites must remain part of deterministic simulation stream
    TEST_CHECK(!Determinism_IsPresentationSiteForTest(0x6961AEu));
    TEST_CHECK(!Determinism_IsPresentationSiteForTest(0x6985CCu));
    TEST_CHECK(!Determinism_IsPresentationSiteForTest(0x697458u));
    return true;
}

static bool SubTest_Phase2_StateHashSpaceAndMixedDlcMilestones()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // Minimal buildings vector required for StateHash_Compute to walk world
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE*> bldVec = { bld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    // 2 orbit slots (0x60 bytes each) + global clock at +0x18 + local UI view at +0x14
    std::vector<BYTE> orbits(2u * ORBIT_SLOT_STRIDE, 0);
    *(float*)(orbits.data() + 0x00) = 250.0f;
    *(int32_t*)(orbits.data() + ORBIT_SLOT_TYPE_OFFSET) = 1;
    *(float*)(orbits.data() + ORBIT_SLOT_START_CLOCK_OFFSET) = 12.5f;
    *(float*)(orbits.data() + ORBIT_SLOT_STRIDE + 0x00) = 400.0f;
    *(int32_t*)(orbits.data() + ORBIT_SLOT_STRIDE + ORBIT_SLOT_TYPE_OFFSET) = 2;
    *(float*)(orbits.data() + ORBIT_SLOT_STRIDE + ORBIT_SLOT_START_CLOCK_OFFSET) = 33.25f;

    *(int32_t*)(world + WORLD_ACTIVE_ORBIT_VIEW_OFFSET) = 0;
    *(float*)(world + WORLD_ORBIT_CLOCK_OFFSET) = 45.5f;
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET) = orbits.data();
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8) = orbits.data() + orbits.size();

    // Host VehicleType pool: 119 dlc5 types (zero milestones) + 3 shared types
    std::vector<BYTE> hostTypes(122u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    for (int i = 0; i < 119; ++i) {
        _snprintf_s((char*)(hostTypes.data() + (size_t)i * WORLD_VEHICLE_TYPE_STRIDE + VEH_TYPE_SCRIPT_NAME_OFFSET),
                    64, _TRUNCATE, "media_soviet/dlc5/vehicles/rocket_%03d.ini", i);
    }
    BYTE* hS0 = hostTypes.data() + 119u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* hS1 = hostTypes.data() + 120u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* hS2 = hostTypes.data() + 121u * WORLD_VEHICLE_TYPE_STRIDE;
    strcpy_s((char*)(hS0 + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "media_soviet/vehicles/soyuz_capsule.ini");
    strcpy_s((char*)(hS1 + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "media_soviet/vehicles/tatra_148.ini");
    strcpy_s((char*)(hS2 + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "media_soviet/dlc2/vehicles/skoda_706.ini");
    hS0[VEH_TYPE_ROCKET_FLAG_OFFSET] = 1;
    *(int32_t*)(hS0 + VEH_TYPE_BUILT_IN_PROD_OFFSET) = 5;
    *(int32_t*)(hS0 + VEH_TYPE_SPACE_ORBIT_OFFSET) = 2;
    *(int32_t*)(hS0 + VEH_TYPE_SPACE_REENTRY_OFFSET) = 1;

    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET) = hostTypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = hostTypes.data() + hostTypes.size();

    std::vector<BYTE> station(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> capsule(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(station.data() + VEH_ID_OFFSET) = 9001u;
    *(int32_t*)(station.data() + VEH_ORBIT_INDEX_OFFSET) = 0;
    *(int32_t*)(station.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(station.data() + VEH_SPACE_DOCK_SLOT_OFFSET) = -1;
    *(int32_t*)(station.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 1;
    *(float*)(station.data() + VEH_ROCKET_PROGRESS_OFFSET) = 0.5f;

    *(unsigned*)(capsule.data() + VEH_ID_OFFSET) = 9002u;
    *(BYTE**)(capsule.data() + VEH_TYPE_PTR_OFFSET) = hS0;
    *(int32_t*)(capsule.data() + VEH_ORBIT_INDEX_OFFSET) = 0;
    *(int32_t*)(capsule.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = 1;
    *(BYTE**)(capsule.data() + VEH_SPACE_DOCK_PARTNER_OFFSET) = station.data();
    *(int32_t*)(capsule.data() + VEH_SPACE_DOCK_SLOT_OFFSET) = 2;
    *(int32_t*)(capsule.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 1;
    *(float*)(capsule.data() + VEH_ROCKET_PROGRESS_OFFSET) = 0.75f;

    std::vector<BYTE*> vehVec = { station.data(), capsule.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehVec);

    StateSummary sHost = {};
    TEST_CHECK(StateHash_Compute(&sHost));

    // Local UI orbit view change (+0x14) must NEVER affect hashSpace
    *(int32_t*)(world + WORLD_ACTIVE_ORBIT_VIEW_OFFSET) = 1;
    StateSummary sUiOnly = {};
    TEST_CHECK(StateHash_Compute(&sUiOnly));
    TEST_CHECK(sUiOnly.hashSpace == sHost.hashSpace);

    // Mixed-DLC Client (3 types only, reversed order, mixed path case & slashes) must match Host hashSpace!
    std::vector<BYTE> clientTypes(3u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    BYTE* cS2 = clientTypes.data() + 0u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* cS1 = clientTypes.data() + 1u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* cS0 = clientTypes.data() + 2u * WORLD_VEHICLE_TYPE_STRIDE;
    strcpy_s((char*)(cS2 + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "DLC2\\VEHICLES\\SKODA_706.INI");
    strcpy_s((char*)(cS1 + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "vehicles/tatra_148.ini");
    strcpy_s((char*)(cS0 + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "MEDIA_SOVIET\\VEHICLES\\SOYUZ_CAPSULE.INI");
    cS0[VEH_TYPE_ROCKET_FLAG_OFFSET] = 1;
    *(int32_t*)(cS0 + VEH_TYPE_BUILT_IN_PROD_OFFSET) = 5;
    *(int32_t*)(cS0 + VEH_TYPE_SPACE_ORBIT_OFFSET) = 2;
    *(int32_t*)(cS0 + VEH_TYPE_SPACE_REENTRY_OFFSET) = 1;
    *(BYTE**)(capsule.data() + VEH_TYPE_PTR_OFFSET) = cS0;
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET) = clientTypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = clientTypes.data() + clientTypes.size();

    StateSummary sClient = {};
    TEST_CHECK(StateHash_Compute(&sClient));
    TEST_CHECK(sClient.hashSpace == sHost.hashSpace);

    // Negative zero vs positive zero in orbit slot must normalize identically
    *(uint32_t*)(orbits.data() + ORBIT_SLOT_STRIDE + 0x04) = 0x80000000u;
    StateSummary sNegZero = {};
    TEST_CHECK(StateHash_Compute(&sNegZero));
    TEST_CHECK(sNegZero.hashSpace == sClient.hashSpace);

    // Mutate orbit clock, orbit slot type, rocket progress, and milestone counter -> each mutates hashSpace only
    *(float*)(world + WORLD_ORBIT_CLOCK_OFFSET) = 46.0f;
    StateSummary sClockMut = {};
    TEST_CHECK(StateHash_Compute(&sClockMut));
    TEST_CHECK(sClockMut.hashSpace != sClient.hashSpace);
    TEST_CHECK(sClockMut.hashVehicles == sClient.hashVehicles && sClockMut.hashClock == sClient.hashClock);
    char what[128] = {};
    TEST_CHECK(LockstepNet_CompareSummaryForTest(sClient, sClockMut, what, sizeof(what)));
    TEST_CHECK(strstr(what, "space") != nullptr);

    *(float*)(world + WORLD_ORBIT_CLOCK_OFFSET) = 45.5f;
    *(int32_t*)(orbits.data() + ORBIT_SLOT_TYPE_OFFSET) = 3;
    StateSummary sSlotMut = {};
    TEST_CHECK(StateHash_Compute(&sSlotMut));
    TEST_CHECK(sSlotMut.hashSpace != sClient.hashSpace);

    *(int32_t*)(orbits.data() + ORBIT_SLOT_TYPE_OFFSET) = 1;
    *(float*)(capsule.data() + VEH_ROCKET_PROGRESS_OFFSET) = 0.80f;
    StateSummary sVehSpaceMut = {};
    TEST_CHECK(StateHash_Compute(&sVehSpaceMut));
    TEST_CHECK(sVehSpaceMut.hashSpace != sClient.hashSpace);
    TEST_CHECK(sVehSpaceMut.hashVehicles == sClient.hashVehicles);

    *(float*)(capsule.data() + VEH_ROCKET_PROGRESS_OFFSET) = 0.75f;
    *(int32_t*)(cS0 + VEH_TYPE_SPACE_ORBIT_OFFSET) = 3;
    StateSummary sMilestoneMut = {};
    TEST_CHECK(StateHash_Compute(&sMilestoneMut));
    TEST_CHECK(sMilestoneMut.hashSpace != sClient.hashSpace);

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Phase2_VehicleSoftSyncSpaceExclusion()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> orbits(ORBIT_SLOT_STRIDE, 0);
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET) = orbits.data();
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8) = orbits.data() + orbits.size();

    std::vector<BYTE> rocketType(WORLD_VEHICLE_TYPE_STRIDE, 0);
    rocketType[VEH_TYPE_ROCKET_FLAG_OFFSET] = 1;
    std::vector<BYTE> rocketPartType(WORLD_VEHICLE_TYPE_STRIDE, 0);
    rocketPartType[VEH_TYPE_ROCKETPART_FLAG_OFFSET] = 1;
    std::vector<BYTE> reentryType(WORLD_VEHICLE_TYPE_STRIDE, 0);
    reentryType[VEH_TYPE_SPACECRAFT_FLAG_OFFSET] = 1;
    reentryType[VEH_TYPE_SPACE_REENTRY_FLAG_OFFSET] = 1;

    std::vector<BYTE> rocketFlight(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> rocketOrbit(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> rocketDocked(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> rocketPad(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> landedCapsule(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> rocketPartOnTruck(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> rocketPartOnRocket(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> groundTruck(VEHICLE_STRUCT_BYTES, 0);

    *(unsigned*)(rocketFlight.data() + VEH_ID_OFFSET) = 1001u;
    *(int32_t*)(rocketFlight.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(rocketFlight.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 2; // reentry
    *(float*)(rocketFlight.data() + VEH_SPEED_OFFSET) = 150.0f;
    *(float*)(rocketFlight.data() + VEH_POS_OFFSET) = 500.0f;

    *(unsigned*)(rocketOrbit.data() + VEH_ID_OFFSET) = 1002u;
    *(BYTE**)(rocketOrbit.data() + VEH_TYPE_PTR_OFFSET) = rocketType.data();
    *(int32_t*)(rocketOrbit.data() + VEH_ORBIT_INDEX_OFFSET) = 0; // in valid orbit 0
    *(float*)(rocketOrbit.data() + VEH_SPEED_OFFSET) = 10.0f;

    *(unsigned*)(rocketDocked.data() + VEH_ID_OFFSET) = 1003u;
    *(int32_t*)(rocketDocked.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(BYTE**)(rocketDocked.data() + VEH_SPACE_DOCK_PARTNER_OFFSET) = rocketOrbit.data();
    *(float*)(rocketDocked.data() + VEH_SPEED_OFFSET) = 5.0f;

    // Pad rocket ($SPACE_ROCKET) and landed capsule ($SPACE_SHIP_REENTRY) must be protected from SoftSync
    // (even with real CreateVehicle 0x403FBD defaults: progress = 1.0f, orbitIdx = -1, targetOrbitIdx = -1).
    *(unsigned*)(rocketPad.data() + VEH_ID_OFFSET) = 1004u;
    *(BYTE**)(rocketPad.data() + VEH_TYPE_PTR_OFFSET) = rocketType.data();
    *(int32_t*)(rocketPad.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(rocketPad.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(float*)(rocketPad.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *(int32_t*)(rocketPad.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 0;
    *(float*)(rocketPad.data() + VEH_SPEED_OFFSET) = 1.0f;

    *(unsigned*)(landedCapsule.data() + VEH_ID_OFFSET) = 1006u;
    *(BYTE**)(landedCapsule.data() + VEH_TYPE_PTR_OFFSET) = reentryType.data();
    *(int32_t*)(landedCapsule.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(landedCapsule.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(float*)(landedCapsule.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *(int32_t*)(landedCapsule.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 0;

    // Ground truck with REAL CreateVehicle (0x403FBD) default progress == 1.0f MUST still sync when orbits exist!
    *(unsigned*)(groundTruck.data() + VEH_ID_OFFSET) = 1005u;
    *(int32_t*)(groundTruck.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(groundTruck.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(float*)(groundTruck.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *(float*)(groundTruck.data() + VEH_SPEED_OFFSET) = 45.0f;
    *(float*)(groundTruck.data() + VEH_POS_OFFSET) = 123.0f;

    *(unsigned*)(rocketPartOnTruck.data() + VEH_ID_OFFSET) = 1007u;
    *(BYTE**)(rocketPartOnTruck.data() + VEH_TYPE_PTR_OFFSET) = rocketPartType.data();
    *(int32_t*)(rocketPartOnTruck.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(rocketPartOnTruck.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(float*)(rocketPartOnTruck.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *(BYTE**)(rocketPartOnTruck.data() + VEH_PARENT_PTR_OFFSET) = groundTruck.data();

    // Rocket part (+0x296) attached to a flying rocket IS excluded via parent recursion
    *(unsigned*)(rocketPartOnRocket.data() + VEH_ID_OFFSET) = 1008u;
    *(BYTE**)(rocketPartOnRocket.data() + VEH_TYPE_PTR_OFFSET) = rocketPartType.data();
    *(int32_t*)(rocketPartOnRocket.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(rocketPartOnRocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(float*)(rocketPartOnRocket.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *(BYTE**)(rocketPartOnRocket.data() + VEH_PARENT_PTR_OFFSET) = rocketFlight.data();

    // Earth ground transport of dlc5 vehicles: $SPACE_SHIP container on flatbed truck & $SPACE_ROCKET wagon towed by locomotive
    std::vector<BYTE> carriedShip(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(carriedShip.data() + VEH_ID_OFFSET) = 1009u;
    *(BYTE**)(carriedShip.data() + VEH_TYPE_PTR_OFFSET) = reentryType.data();
    *(int32_t*)(carriedShip.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(carriedShip.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(float*)(carriedShip.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *(BYTE**)(carriedShip.data() + VEH_PARENT_PTR_OFFSET) = groundTruck.data();

    std::vector<BYTE> towedRocket(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(towedRocket.data() + VEH_ID_OFFSET) = 1010u;
    *(BYTE**)(towedRocket.data() + VEH_TYPE_PTR_OFFSET) = rocketType.data();
    *(int32_t*)(towedRocket.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(towedRocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(float*)(towedRocket.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *(BYTE**)(towedRocket.data() + VEH_LINK_PTR_OFFSET) = groundTruck.data();

    std::vector<BYTE> padType(0x400, 0);
    *(int32_t*)(padType.data() + BLD_TYPE_CAT_OFF) = (int32_t)BLD_CAT_SPACE_LAUNCH_PAD;
    *(int32_t*)(padType.data() + BLD_TYPE_SUBTYPE_OFF) = (int32_t)BLD_SUBTYPE_SPACE_LAUNCH_PAD_SMALL;
    std::vector<BYTE> launchPad(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(launchPad.data() + BLD_TYPE_OFFSET) = padType.data();

    TEST_CHECK(VehicleSoftSync_IsVehicleInSpaceFlightForTest(world, rocketFlight.data()));
    TEST_CHECK(VehicleSoftSync_IsVehicleInSpaceFlightForTest(world, rocketOrbit.data()));
    TEST_CHECK(VehicleSoftSync_IsVehicleInSpaceFlightForTest(world, rocketDocked.data()));
    TEST_CHECK(VehicleSoftSync_IsVehicleInSpaceFlightForTest(world, rocketPad.data()));
    TEST_CHECK(VehicleSoftSync_IsVehicleInSpaceFlightForTest(world, landedCapsule.data()));
    TEST_CHECK(VehicleSoftSync_IsVehicleInSpaceFlightForTest(world, rocketPartOnRocket.data()));
    TEST_CHECK(!VehicleSoftSync_IsVehicleInSpaceFlightForTest(world, rocketPartOnTruck.data()));
    TEST_CHECK(!VehicleSoftSync_IsVehicleInSpaceFlightForTest(world, groundTruck.data()));
    TEST_CHECK(!VehicleSoftSync_IsVehicleInSpaceFlightForTest(world, carriedShip.data()));
    TEST_CHECK(!VehicleSoftSync_IsVehicleInSpaceFlightForTest(world, towedRocket.data()));
    // Once the towed rocket enters a Launch Pad building, it IS excluded from SoftSync immediately
    *(BYTE**)(towedRocket.data() + VEH_CUR_BLD_OFFSET) = launchPad.data();
    TEST_CHECK(VehicleSoftSync_IsVehicleInSpaceFlightForTest(world, towedRocket.data()));
    *(BYTE**)(towedRocket.data() + VEH_CUR_BLD_OFFSET) = nullptr;

    // Active transfer progress strictly inside (0, 1) with valid world orbits IS excluded
    std::vector<BYTE> activeTransfer(VEHICLE_STRUCT_BYTES, 0);
    *(int32_t*)(activeTransfer.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(activeTransfer.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(float*)(activeTransfer.data() + VEH_ROCKET_PROGRESS_OFFSET) = 0.5f;
    TEST_CHECK(VehicleSoftSync_IsVehicleInSpaceFlightForTest(world, activeTransfer.data()));

    // Verify 0-initialized truck is NOT falsely skipped even when world has active orbits
    std::vector<BYTE> zeroTruck(VEHICLE_STRUCT_BYTES, 0);
    TEST_CHECK(!VehicleSoftSync_IsVehicleInSpaceFlightForTest(world, zeroTruck.data()));
    TEST_CHECK(!VehicleSoftSync_IsVehicleInSpaceFlightForTest(nullptr, zeroTruck.data()));

    std::vector<BYTE*> vehList = {
        rocketFlight.data(), rocketOrbit.data(), rocketDocked.data(), rocketPad.data(),
        landedCapsule.data(), rocketPartOnRocket.data(), rocketPartOnTruck.data(), groundTruck.data()
    };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);

    // Build immediate packet: only rocketPartOnTruck (1007) and groundTruck (1005) may be captured
    std::vector<BYTE> pkt(4096, 0);
    size_t pktSz = 0;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &pktSz, true));
    const VehicleSoftSyncMsg_M4* msg = (const VehicleSoftSyncMsg_M4*)pkt.data();
    TEST_CHECK(msg->count == 2u);
    TEST_CHECK((msg->entries[0].vehicleId == 1007u && msg->entries[1].vehicleId == 1005u) ||
               (msg->entries[0].vehicleId == 1005u && msg->entries[1].vehicleId == 1007u));

    // Client defense-in-depth: spoofed packet targeting rocketFlight (place 0, id 1001) must NOT alter its position
    VehicleSoftSyncMsg_M4 spoof = {};
    spoof.count = 1u;
    spoof.entries[0].place = 0;
    spoof.entries[0].vehicleId = 1001u;
    spoof.entries[0].currentBldId = -1;
    spoof.entries[0].pos[0] = 9999.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(&spoof, sizeof(spoof)));
    TEST_CHECK_NEAR(*(float*)(rocketFlight.data() + VEH_POS_OFFSET), 500.0f, 1e-4);

    // Child translation guard: carried $SPACE_SHIP container translates WITH flatbed truck, while active rocket does NOT
    *(float*)(carriedShip.data() + VEH_POS_OFFSET) = 123.0f;
    std::vector<BYTE*> children = { rocketFlight.data(), carriedShip.data() };
    WriteMockVectorHeader(groundTruck.data() + VEH_CHILDREN_BEGIN_OFFSET, children);
    VehicleSoftSync_TranslateWithChildrenForTest(groundTruck.data(), 10.0f, 0.0f, 0.0f, false);
    TEST_CHECK_NEAR(*(float*)(groundTruck.data() + VEH_POS_OFFSET), 133.0f, 1e-4);
    TEST_CHECK_NEAR(*(float*)(carriedShip.data() + VEH_POS_OFFSET), 133.0f, 1e-4);
    TEST_CHECK_NEAR(*(float*)(rocketFlight.data() + VEH_POS_OFFSET), 500.0f, 1e-4);

    ResetMockWorldMemory();
    return true;
}

static U64 g_phase2CapturedHalfTypePtr = 0;
static void __fastcall Phase2_MockCargoDestroy(U64) {}
static void __fastcall Phase2_MockCargoCopy(U64, U64 src)
{
    U64 b = 0, e = 0;
    if (SafeReadPod((const BYTE*)(src + 0x68), &b) && SafeReadPod((const BYTE*)(src + 0x70), &e) && b && e >= b + 8) {
        SafeReadPod((const BYTE*)b, &g_phase2CapturedHalfTypePtr);
    }
}

static bool SubTest_Phase2_MixedDlcWorldRefsShift119()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // Host has 122 VehicleTypes: 0..118 dlc5 rockets, 119 Workshop truck, 120 vanilla truck, 121 unnamed mock
    std::vector<BYTE> hostTypes(122u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    for (int i = 0; i < 119; ++i) {
        _snprintf_s((char*)(hostTypes.data() + (size_t)i * WORLD_VEHICLE_TYPE_STRIDE + VEH_TYPE_SCRIPT_NAME_OFFSET),
                    64, _TRUNCATE, "media_soviet/dlc5/vehicles/rocket_%03d.ini", i);
    }
    strcpy_s((char*)(hostTypes.data() + 119u * WORLD_VEHICLE_TYPE_STRIDE + VEH_TYPE_SCRIPT_NAME_OFFSET),
             64, "media_soviet/workshop_wip/3123456789/kamaz_5320.ini");
    strcpy_s((char*)(hostTypes.data() + 120u * WORLD_VEHICLE_TYPE_STRIDE + VEH_TYPE_SCRIPT_NAME_OFFSET),
             64, "media_soviet/vehicles/tatra_148.ini");

    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET) = hostTypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = hostTypes.data() + hostTypes.size();

    U64 hostWorkshopVt = (U64)(hostTypes.data() + 119u * WORLD_VEHICLE_TYPE_STRIDE);
    U64 hostDlc5Vt = (U64)(hostTypes.data() + 12u * WORLD_VEHICLE_TYPE_STRIDE);
    U64 hostUnnamedVt = (U64)(hostTypes.data() + 121u * WORLD_VEHICLE_TYPE_STRIDE);

    BYTE encWs[136] = {}, encDlc5[136] = {}, encUnnamed[136] = {};
    size_t lenWs = 0, lenDlc5 = 0, lenUnnamed = 0;
    TEST_CHECK(Ref_EncodeDefPtrBytes(hostWorkshopVt, encWs, sizeof(encWs), lenWs));
    TEST_CHECK(encWs[0] == 5u && lenWs > 6u);
    TEST_CHECK(Ref_EncodeDefPtrBytes(hostDlc5Vt, encDlc5, sizeof(encDlc5), lenDlc5));
    TEST_CHECK(encDlc5[0] == 5u && lenDlc5 > 6u);
    TEST_CHECK(Ref_EncodeDefPtrBytes(hostUnnamedVt, encUnnamed, sizeof(encUnnamed), lenUnnamed));
    TEST_CHECK(encUnnamed[0] == 2u && lenUnnamed == 5u);

    // Switch world to Client without dlc5 (2 types only: Workshop at index 0, vanilla at index 1)
    std::vector<BYTE> clientTypes(2u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    strcpy_s((char*)(clientTypes.data() + 0u * WORLD_VEHICLE_TYPE_STRIDE + VEH_TYPE_SCRIPT_NAME_OFFSET),
             64, "WORKSHOP_WIP\\3123456789\\KAMAZ_5320.INI");
    strcpy_s((char*)(clientTypes.data() + 1u * WORLD_VEHICLE_TYPE_STRIDE + VEH_TYPE_SCRIPT_NAME_OFFSET),
             64, "media_soviet/vehicles/tatra_148.ini");
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET) = clientTypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = clientTypes.data() + clientTypes.size();

    U64 decoded = 0;
    size_t at = 0;
    TEST_CHECK(Ref_DecodeDefPtrBytes(encWs, lenWs, at, decoded));
    TEST_CHECK(at == lenWs && decoded == (U64)(clientTypes.data() + 0u * WORLD_VEHICLE_TYPE_STRIDE));

    // Unshared dlc5 rocket must fail cleanly instead of aliasing clientTypes[0]
    at = 0;
    TEST_CHECK(!Ref_DecodeDefPtrBytes(encDlc5, lenDlc5, at, decoded));

    // End-to-end CargoSettings_ApplyCommand decode using tag==5 Workshop VehicleType inside vector index 3 (+0x68)
    const unsigned char sigDestroy[27] = {
        0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x33, 0xff,
        0x48, 0x8b, 0x89, 0xb0, 0x00, 0x00, 0x00, 0x48, 0x85, 0xc9, 0x74, 0x2c
    };
    const unsigned char sigCopy[16]    = { 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0xc7, 0x44, 0x24, 0x20, 0xfe };
    const unsigned char sigRefresh[16] = { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x54, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48 };
    memcpy(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, sigDestroy, sizeof(sigDestroy));
    memcpy(g_mockExeBuffer + 0x21FBF0, sigCopy, 16);
    memcpy(g_mockExeBuffer + 0x4BFC10, sigRefresh, 16);

    std::vector<BYTE> stopVeh(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> stopRec(0x198, 0);
    *(unsigned*)(stopVeh.data() + VEH_ID_OFFSET) = 4242u;
    *(BYTE**)(stopVeh.data() + 0x638) = stopRec.data();
    *(BYTE**)(stopVeh.data() + 0x640) = stopRec.data() + 0x198;
    std::vector<BYTE*> vehList = { stopVeh.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);

    RouteRef stopRef = kNoRef, noTarget = kNoRef;
    TEST_CHECK(Ref_Vehicle((U64)stopVeh.data(), stopRef));

    BYTE primeBuf[64] = {};
    *(unsigned*)primeBuf = 0x32534743u;
    CargoSettings_ApplyCommand(primeBuf, sizeof(primeBuf));
    WriteAbsJmp12(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, (void*)&Phase2_MockCargoDestroy);
    WriteAbsJmp12(g_mockExeBuffer + 0x21FBF0, (void*)&Phase2_MockCargoCopy);

    std::vector<BYTE> pkt;
    auto pushRaw = [&](const void* p, size_t n) { pkt.insert(pkt.end(), (const BYTE*)p, (const BYTE*)p + n); };
    unsigned magic = 0x32534743u, recTotal = 1u, zeroVec = 0u, oneVec = 1u;
    BYTE kind = 0, half = 0, linkActive = 0, scalars[22] = {};
    unsigned short recIdx = 0;
    U64 tail190 = 0;
    pushRaw(&magic, 4);
    pushRaw(&kind, 1);
    pushRaw(&half, 1);
    pushRaw(&recIdx, 2);
    pushRaw(&recTotal, 4);
    pushRaw(&stopRef, sizeof(stopRef));
    pushRaw(&noTarget, sizeof(noTarget));
    pushRaw(&linkActive, 1);
    pushRaw(&tail190, 8);
    pushRaw(scalars, sizeof(scalars));
    for (int v = 0; v < 7; ++v) {
        if (v == 3) {
            pushRaw(&oneVec, 4);
            pushRaw(encWs, lenWs);
        } else {
            pushRaw(&zeroVec, 4);
        }
    }
    g_phase2CapturedHalfTypePtr = 0;
    TEST_CHECK(CargoSettings_ApplyCommand(pkt.data(), pkt.size()));
    TEST_CHECK(g_phase2CapturedHalfTypePtr == (U64)(clientTypes.data() + 0u * WORLD_VEHICLE_TYPE_STRIDE));

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Phase2_OrbitsDtaSaveZipRoundTrip()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path tmpRoot = fs::path(g_mockBaseDir) / "phase2_orbits_zip";
    fs::path srcDir = tmpRoot / "save_src";
    fs::path dstDir = tmpRoot / "save_dst";
    fs::path zipPath = tmpRoot / "save.zip";
    fs::remove_all(tmpRoot, ec);
    fs::create_directories(srcDir, ec);

    // Build exact SOVIET64 orbits.dta payload: float clock + int32 count(2) + 2 x 0x60-byte slots
    std::vector<BYTE> orbitsBytes(4u + 4u + 2u * ORBIT_SLOT_STRIDE, 0);
    *(float*)(orbitsBytes.data() + 0) = 123.75f;
    *(int32_t*)(orbitsBytes.data() + 4) = 2;
    for (size_t s = 0; s < 2u; ++s) {
        BYTE* slot = orbitsBytes.data() + 8u + s * ORBIT_SLOT_STRIDE;
        *(float*)(slot + 0x00) = (float)(200 + s * 100);
        *(int32_t*)(slot + ORBIT_SLOT_TYPE_OFFSET) = (int32_t)(s + 1);
        *(float*)(slot + ORBIT_SLOT_START_CLOCK_OFFSET) = (float)(10.5f + s * 5.25f);
    }

    auto writeBin = [](const fs::path& p, const void* data, size_t len) -> bool {
        FILE* f = nullptr;
        if (_wfopen_s(&f, p.wstring().c_str(), L"wb") != 0 || !f) return false;
        size_t wr = fwrite(data, 1, len, f);
        fclose(f);
        return wr == len;
    };
    const char hdr[] = "HDR";
    TEST_CHECK(writeBin(srcDir / "header.bin", hdr, sizeof(hdr)));
    TEST_CHECK(writeBin(srcDir / "orbits.dta", orbitsBytes.data(), orbitsBytes.size()));

    TEST_CHECK(ZipSaveDirectory(srcDir.string().c_str(), zipPath.string().c_str(), nullptr, nullptr));
    TEST_CHECK(UnzipToDirectory(zipPath.string().c_str(), dstDir.string().c_str(), nullptr, nullptr));

    FILE* fIn = nullptr;
    TEST_CHECK(_wfopen_s(&fIn, (dstDir / "orbits.dta").wstring().c_str(), L"rb") == 0 && fIn != nullptr);
    std::vector<BYTE> roundTrip(orbitsBytes.size(), 0);
    size_t rd = fread(roundTrip.data(), 1, roundTrip.size(), fIn);
    int extraByte = fgetc(fIn);
    fclose(fIn);

    TEST_CHECK(rd == orbitsBytes.size() && extraByte == EOF);
    TEST_CHECK(memcmp(roundTrip.data(), orbitsBytes.data(), orbitsBytes.size()) == 0);
    fs::remove_all(tmpRoot, ec);
    return true;
}

bool Test_SpaceProgramPhase2_DeterminismOrbitsSoftSyncMixedDlc()
{
    return SubTest_Phase2_PresentationRngSites() &&
           SubTest_Phase2_StateHashSpaceAndMixedDlcMilestones() &&
           SubTest_Phase2_VehicleSoftSyncSpaceExclusion() &&
           SubTest_Phase2_MixedDlcWorldRefsShift119() &&
           SubTest_Phase2_OrbitsDtaSaveZipRoundTrip();
}

// ---------------------------------------------------------------------------
// Test 72: Space Program DLC Phase 3 (4 Space kSites, Zero-Pre-Mutation
//          Deorbit/Reentry/Abort, Pad Switches, VehicleSwitches, Camera+0x14)
// ---------------------------------------------------------------------------

static int g_p3HasReentryCalls = 0;
static int g_p3SetupReentryCalls = 0;
static int g_p3SetupDeorbitCalls = 0;
static unsigned char g_p3HasReentryRet = 1;

static int g_p3LaunchCalls = 0;
static int g_p3AttachCalls = 0;
static int g_p3DetachCalls = 0;
static uint32_t g_p3SeenPadWords[5] = {};
static int g_p3ShiftCancelOrigCalls = 0;
static BYTE* g_p3AutoReplaceSeenTarget = nullptr;
static BYTE* g_p3AutoReplaceSeenNew = nullptr;

static void __fastcall Phase3_MockLaunchRocket(U64 veh, int)
{
    ++g_p3LaunchCalls;
    U64 curBld = 0;
    if (IsPointerLikeX64(veh) && SafeReadPod((const U64*)(veh + VEH_CUR_BLD_OFFSET), &curBld) && IsPointerLikeX64(curBld)) {
        SafeReadPod((const uint32_t*)(curBld + BLD_LAUNCH_PAD_ORBIT_TYPE_OFF), &g_p3SeenPadWords[0]);
        SafeMemcpyPod(&g_p3SeenPadWords[1], (const void*)(curBld + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF), 16u);
    }
    // Simulate vanilla 0x698CF1..0x698E88 + 0x17BB0 camera hijack on launch
    BYTE* cam = g_mockExeBuffer + CAMERA_RVA;
    *(float*)(cam + CAMERA_POS_OFFSET) = 9876.0f;
    BYTE* camMgr = *(BYTE**)(g_mockExeBuffer + WORLD_RVA + WORLD_CAMERA_MGR_PTR_OFF);
    if (camMgr && IsPointerLikeX64((U64)(uintptr_t)camMgr)) {
        camMgr[CAM_MGR_FOLLOW_ACTIVE_OFF] = 1;
        *(U64*)(camMgr + CAM_MGR_RIDE_VEH_PTR_OFF) = veh;
        BYTE* pid0 = *(BYTE**)(camMgr + CAM_MGR_PID_PTRS_OFFSET);
        if (pid0 && IsPointerLikeX64((U64)(uintptr_t)pid0)) {
            *(uint64_t*)(pid0 + 0x58) = 0xDEADBEEFULL;
        }
    }
}

static void __fastcall Phase3_MockOrbitAttach(U64, U64, int)
{
    ++g_p3AttachCalls;
}

static void __fastcall Phase3_MockOrbitDetach(U64)
{
    ++g_p3DetachCalls;
}

static void __fastcall Phase3_MockShiftCancelOrig(__int64)
{
    ++g_p3ShiftCancelOrigCalls;
}

static void __fastcall Phase3_MockSetAutoReplace(BYTE*, BYTE* targetType, BYTE* newType)
{
    g_p3AutoReplaceSeenTarget = targetType;
    g_p3AutoReplaceSeenNew = newType;
}

static unsigned char __fastcall Phase3_MockHasReentry(unsigned long long)
{
    ++g_p3HasReentryCalls;
    return g_p3HasReentryRet;
}

static void __fastcall Phase3_MockSetupReentry(unsigned long long)
{
    ++g_p3SetupReentryCalls;
}

static void __fastcall Phase3_MockSetupDeorbit(unsigned long long)
{
    ++g_p3SetupDeorbitCalls;
}

static void Phase3_ResetSpaceActionMockCounters(unsigned char hasReentryRet)
{
    g_p3HasReentryCalls = 0;
    g_p3SetupReentryCalls = 0;
    g_p3SetupDeorbitCalls = 0;
    g_p3HasReentryRet = hasReentryRet;
}

static bool SubTest_Phase3_SpaceKSitesAndPreconditions()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    double initRub[2] = { 1000000.0, 1000000.0 };
    double initUsd[2] = { 500000.0, 500000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_OnWorldLoaded();

    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_SPACE_LAUNCH_NEW_ORBIT_RVA, FN_SPACE_LAUNCH_ROCKET_RVA));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_SPACE_LAUNCH_CATCH_ORBIT_RVA, FN_SPACE_LAUNCH_ROCKET_RVA));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_SPACE_ORBIT_ATTACH_RVA, FN_SPACE_ORBIT_ATTACH_RVA));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_SPACE_ORBIT_DETACH_RVA, FN_SPACE_ORBIT_DETACH_RVA));
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_SPACE_LAUNCH_NEW_ORBIT_RVA), "VI") == 0);
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_SPACE_LAUNCH_CATCH_ORBIT_RVA), "VI") == 0);
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_SPACE_ORBIT_ATTACH_RVA), "VVI") == 0);
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_SPACE_ORBIT_DETACH_RVA), "V") == 0);

    // Install real executable mock handlers at Space target RVAs so preconditions prove invocation vs skip
    g_p3LaunchCalls = g_p3AttachCalls = g_p3DetachCalls = 0;
    memset(g_p3SeenPadWords, 0, sizeof(g_p3SeenPadWords));
    WriteAbsJmp12(g_mockExeBuffer + FN_SPACE_LAUNCH_ROCKET_RVA, (void*)&Phase3_MockLaunchRocket);
    WriteAbsJmp12(g_mockExeBuffer + FN_SPACE_ORBIT_ATTACH_RVA, (void*)&Phase3_MockOrbitAttach);
    WriteAbsJmp12(g_mockExeBuffer + FN_SPACE_ORBIT_DETACH_RVA, (void*)&Phase3_MockOrbitDetach);

    // Setup mock camera + camera manager + 7 PID structs (0x78 bytes each) for remote launch camera isolation
    std::vector<BYTE> camMgr(CAM_MGR_STRUCT_BYTES, 0);
    std::vector<std::vector<BYTE>> pids(CAM_MGR_PID_COUNT, std::vector<BYTE>(CAM_MGR_PID_STRUCT_BYTES, 0));
    for (int i = 0; i < CAM_MGR_PID_COUNT; ++i) {
        *(uint64_t*)(pids[i].data() + 0x58) = 0x11110000ULL + (uint64_t)i;
        *(BYTE**)(camMgr.data() + CAM_MGR_PID_PTRS_OFFSET + (size_t)i * sizeof(BYTE*)) = pids[i].data();
    }
    *(BYTE**)(world + WORLD_CAMERA_MGR_PTR_OFF) = camMgr.data();
    *(float*)(g_mockExeBuffer + CAMERA_RVA + CAMERA_POS_OFFSET) = 321.5f;

    std::vector<BYTE> padType(0x400u, 0);
    *(int32_t*)(padType.data() + BLD_TYPE_CAT_OFF) = (int32_t)BLD_CAT_SPACE_LAUNCH_PAD;
    *(int32_t*)(padType.data() + BLD_TYPE_SUBTYPE_OFF) = (int32_t)BLD_SUBTYPE_SPACE_LAUNCH_PAD_SMALL;

    std::vector<BYTE> pad(BUILDING_STRUCT_BYTES, 0);
    *(unsigned*)(pad.data() + 0x00) = 6001u;
    *(BYTE**)(pad.data() + BLD_TYPE_OFFSET) = padType.data();
    *(float*)(pad.data() + OBJ_POS_OFFSET) = -300.0f;
    *(uint32_t*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_TYPE_OFF) = 2u;
    *(float*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF + 0u) = 51.6f;
    *(float*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF + 4u) = 12.5f;
    *(float*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF + 8u) = 350.0f;
    *(float*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF + 12u) = 300.0f;

    std::vector<BYTE> rocket(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> station(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> foreignRocket(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> foreignStation(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(rocket.data() + VEH_ID_OFFSET) = 5001u;
    *(float*)(rocket.data() + VEH_POS_OFFSET) = 100.0f;
    *(U64*)(rocket.data() + VEH_CUR_BLD_OFFSET) = (U64)(uintptr_t)pad.data();
    *(int32_t*)(rocket.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(rocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 0;

    *(unsigned*)(station.data() + VEH_ID_OFFSET) = 5002u;
    *(float*)(station.data() + VEH_POS_OFFSET) = 100.0f;
    *(int32_t*)(station.data() + VEH_ORBIT_INDEX_OFFSET) = 0;
    *(int32_t*)(station.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 1;

    *(unsigned*)(foreignRocket.data() + VEH_ID_OFFSET) = 5003u;
    *(float*)(foreignRocket.data() + VEH_POS_OFFSET) = 400.0f;
    *(U64*)(foreignRocket.data() + VEH_CUR_BLD_OFFSET) = (U64)(uintptr_t)pad.data();
    *(int32_t*)(foreignRocket.data() + VEH_ORBIT_INDEX_OFFSET) = -1;

    *(unsigned*)(foreignStation.data() + VEH_ID_OFFSET) = 5004u;
    *(float*)(foreignStation.data() + VEH_POS_OFFSET) = 400.0f;
    *(int32_t*)(foreignStation.data() + VEH_ORBIT_INDEX_OFFSET) = 0;
    *(int32_t*)(foreignStation.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 1;

    std::vector<BYTE*> vehList = { rocket.data(), station.data(), foreignRocket.data(), foreignStation.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);

    std::vector<BYTE> orbits(ORBIT_SLOT_STRIDE, 0);
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET) = orbits.data();
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8) = orbits.data() + orbits.size();

    TwoStates_RegisterVehicleOwner(5001, 1);
    TwoStates_RegisterVehicleOwner(5002, 1);
    TwoStates_RegisterVehicleOwner(5003, 2);
    TwoStates_RegisterVehicleOwner(5004, 2);

    // Two-States ownership enforcement on Space sites (including (ownCraft, foreignStation))
    U64 launchOkArgs[7] = { (U64)(uintptr_t)rocket.data(), (U64)(unsigned)-1, 0, 0, 0, 0, 0 };
    U64 launchForeignArgs[7] = { (U64)(uintptr_t)foreignRocket.data(), (U64)(unsigned)-1, 0, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_SPACE_LAUNCH_NEW_ORBIT_RVA, launchOkArgs));
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_SPACE_LAUNCH_NEW_ORBIT_RVA, launchForeignArgs));

    U64 attachOkArgs[7] = { (U64)(uintptr_t)rocket.data(), (U64)(uintptr_t)station.data(), 2, 0, 0, 0, 0 };
    U64 attachForeignCraft[7] = { (U64)(uintptr_t)foreignRocket.data(), (U64)(uintptr_t)station.data(), 2, 0, 0, 0, 0 };
    U64 attachForeignStation[7] = { (U64)(uintptr_t)rocket.data(), (U64)(uintptr_t)foreignStation.data(), 2, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_SPACE_ORBIT_ATTACH_RVA, attachOkArgs));
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_SPACE_ORBIT_ATTACH_RVA, attachForeignCraft));
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_SPACE_ORBIT_ATTACH_RVA, attachForeignStation));

    U64 detachOkArgs[7] = { (U64)(uintptr_t)rocket.data(), 0, 0, 0, 0, 0, 0 };
    U64 detachForeignArgs[7] = { (U64)(uintptr_t)foreignRocket.data(), 0, 0, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_SPACE_ORBIT_DETACH_RVA, detachOkArgs));
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_SPACE_ORBIT_DETACH_RVA, detachForeignArgs));

    // Item #11 + #12: Launch captures 5 pad orbit dwords, applies them before 0x698720 even after clamping,
    // and preserves local camera + PIDs when replaying a REMOTE launch!
    BYTE msg[256] = {};
    size_t msgSize = 0;
    TEST_CHECK(GameCalls_CaptureMsgForTest(SITE_SPACE_LAUNCH_NEW_ORBIT_RVA, launchOkArgs, msg, sizeof(msg), &msgSize));
    // Simulate Mission Control clamping pad fields on non-click frames before boundary
    *(uint32_t*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_TYPE_OFF) = 0u;
    *(float*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF + 0u) = 0.0f;
    *(float*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF + 8u) = 100.0f;

    TwoStates_BeginCommand(1);
    Commands_BeginRemoteReplayScope();
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize));
    Commands_EndRemoteReplayScope();
    TwoStates_EndCommand(1);
    TEST_CHECK(g_p3LaunchCalls == 1);
    TEST_CHECK(g_p3SeenPadWords[0] == 2u);
    float seenIncl = 0.0f, seenApo = 0.0f;
    memcpy(&seenIncl, &g_p3SeenPadWords[1], 4);
    memcpy(&seenApo, &g_p3SeenPadWords[3], 4);
    TEST_CHECK_NEAR(seenIncl, 51.6f, 1e-4f);
    TEST_CHECK_NEAR(seenApo, 350.0f, 1e-4f);
    // Remote replay MUST restore CAMERA_RVA, camMgr, and all 7 PID structs (no camera hijack)
    TEST_CHECK_NEAR(*(float*)(g_mockExeBuffer + CAMERA_RVA + CAMERA_POS_OFFSET), 321.5f, 1e-4f);
    TEST_CHECK(camMgr[CAM_MGR_FOLLOW_ACTIVE_OFF] == 0);
    TEST_CHECK(*(U64*)(camMgr.data() + CAM_MGR_RIDE_VEH_PTR_OFF) == 0);
    TEST_CHECK(*(uint64_t*)(pids[0].data() + 0x58) == 0x11110000ULL);

    // Local replay (not remote): camera follow IS allowed to activate
    TwoStates_BeginCommand(1);
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize));
    TwoStates_EndCommand(1);
    TEST_CHECK(g_p3LaunchCalls == 2);
    TEST_CHECK(camMgr[CAM_MGR_FOLLOW_ACTIVE_OFF] == 1);
    TEST_CHECK(*(U64*)(camMgr.data() + CAM_MGR_RIDE_VEH_PTR_OFF) == (U64)(uintptr_t)rocket.data());

    // Invalid launches MUST NOT invoke 0x698720:
    // (a) foreign owner on replay, (b) double-click flightState!=0 or orbitIdx!=-1, (c) off-pad, (d) OOB orbit
    TwoStates_BeginCommand(2);
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize));
    TwoStates_EndCommand(2);
    TEST_CHECK(g_p3LaunchCalls == 2);

    *(int32_t*)(rocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 1;
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize));
    TEST_CHECK(g_p3LaunchCalls == 2);
    *(int32_t*)(rocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 0;
    *(int32_t*)(rocket.data() + VEH_ORBIT_INDEX_OFFSET) = 0;
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize));
    TEST_CHECK(g_p3LaunchCalls == 2);
    *(int32_t*)(rocket.data() + VEH_ORBIT_INDEX_OFFSET) = -1;

    *(U64*)(rocket.data() + VEH_CUR_BLD_OFFSET) = 0;
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize));
    TEST_CHECK(g_p3LaunchCalls == 2);
    *(U64*)(rocket.data() + VEH_CUR_BLD_OFFSET) = (U64)(uintptr_t)pad.data();

    U64 launchOob[7] = { (U64)(uintptr_t)rocket.data(), 99u, 0, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_CaptureMsgForTest(SITE_SPACE_LAUNCH_CATCH_ORBIT_RVA, launchOob, msg, sizeof(msg), &msgSize));
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize));
    TEST_CHECK(g_p3LaunchCalls == 2);

    // Attach preconditions: mismatch orbit, flightState!=1, dockPartner!=0, negative slot, (ownCraft, foreignStation)
    TEST_CHECK(GameCalls_CaptureMsgForTest(SITE_SPACE_ORBIT_ATTACH_RVA, attachOkArgs, msg, sizeof(msg), &msgSize));
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize)); // rocket orbit (-1) != station orbit (0)
    TEST_CHECK(g_p3AttachCalls == 0);
    *(int32_t*)(rocket.data() + VEH_ORBIT_INDEX_OFFSET) = 0;
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize)); // flightState == 0 != 1
    TEST_CHECK(g_p3AttachCalls == 0);
    *(int32_t*)(rocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 1;
    *(U64*)(rocket.data() + VEH_SPACE_DOCK_PARTNER_OFFSET) = (U64)(uintptr_t)station.data();
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize)); // dockPartner != 0
    TEST_CHECK(g_p3AttachCalls == 0);
    *(U64*)(rocket.data() + VEH_SPACE_DOCK_PARTNER_OFFSET) = 0;
    // Valid attach -> MUST invoke 0x693B00!
    TwoStates_BeginCommand(1);
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize));
    TwoStates_EndCommand(1);
    TEST_CHECK(g_p3AttachCalls == 1);
    // Replay-side (ownCraft, foreignStation) -> MUST NOT invoke 0x693B00!
    TEST_CHECK(GameCalls_CaptureMsgForTest(SITE_SPACE_ORBIT_ATTACH_RVA, attachForeignStation, msg, sizeof(msg), &msgSize));
    TwoStates_BeginCommand(1);
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize));
    TwoStates_EndCommand(1);
    TEST_CHECK(g_p3AttachCalls == 1);

    // Detach preconditions: (a) link==0 && dockPartner==0 skipped, (b) approach-only link==0 && dockPartner!=0 skipped without invoking 0x693D40 ([P2] fix),
    // (c) docked link!=0 invokes 0x693D40, (d) foreign craft skipped on replay
    TEST_CHECK(GameCalls_CaptureMsgForTest(SITE_SPACE_ORBIT_DETACH_RVA, detachOkArgs, msg, sizeof(msg), &msgSize));
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize));
    TEST_CHECK(g_p3DetachCalls == 0);
    *(U64*)(rocket.data() + VEH_SPACE_DOCK_PARTNER_OFFSET) = (U64)(uintptr_t)station.data();
    *(int32_t*)(rocket.data() + VEH_SPACE_DOCK_SLOT_OFFSET) = 2;
    rocket[VEH_SPACE_DOCK_APPROACH_FLAG_OFF] = 1;
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize));
    TEST_CHECK(g_p3DetachCalls == 0);
    TEST_CHECK(*(U64*)(rocket.data() + VEH_SPACE_DOCK_PARTNER_OFFSET) == (U64)(uintptr_t)station.data());
    *(U64*)(rocket.data() + VEH_LINK_PTR_OFFSET) = (U64)(uintptr_t)station.data();
    TwoStates_BeginCommand(2);
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize)); // foreign owner skipped
    TwoStates_EndCommand(2);
    TEST_CHECK(g_p3DetachCalls == 0);
    TwoStates_BeginCommand(1);
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize)); // valid docked detach invokes 0x693D40!
    TwoStates_EndCommand(1);
    TEST_CHECK(g_p3DetachCalls == 1);

    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Phase3_SpaceKSitesSpLobbyAndClientTwoStates()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    g_p3LaunchCalls = g_p3AttachCalls = g_p3DetachCalls = 0;
    WriteAbsJmp12(g_mockExeBuffer + FN_SPACE_LAUNCH_ROCKET_RVA, (void*)&Phase3_MockLaunchRocket);
    WriteAbsJmp12(g_mockExeBuffer + FN_SPACE_ORBIT_ATTACH_RVA, (void*)&Phase3_MockOrbitAttach);
    WriteAbsJmp12(g_mockExeBuffer + FN_SPACE_ORBIT_DETACH_RVA, (void*)&Phase3_MockOrbitDetach);

    std::vector<BYTE> padType(0x400u, 0);
    *(int32_t*)(padType.data() + BLD_TYPE_CAT_OFF) = (int32_t)BLD_CAT_SPACE_LAUNCH_PAD;
    *(int32_t*)(padType.data() + BLD_TYPE_SUBTYPE_OFF) = (int32_t)BLD_SUBTYPE_SPACE_LAUNCH_PAD_SMALL;

    std::vector<BYTE> pad(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(pad.data() + BLD_TYPE_OFFSET) = padType.data();
    std::vector<BYTE> rocket(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> station(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(rocket.data() + VEH_ID_OFFSET) = 5201u;
    *(U64*)(rocket.data() + VEH_CUR_BLD_OFFSET) = (U64)(uintptr_t)pad.data();
    *(int32_t*)(rocket.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(unsigned*)(station.data() + VEH_ID_OFFSET) = 5202u;
    *(int32_t*)(station.data() + VEH_ORBIT_INDEX_OFFSET) = 0;
    std::vector<BYTE*> vehList = { rocket.data(), station.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);

    U64 launchNew[7] = { (U64)(uintptr_t)rocket.data(), (U64)(unsigned)-1, 0, 0, 0, 0, 0 };
    U64 launchCatch[7] = { (U64)(uintptr_t)rocket.data(), 0, 0, 0, 0, 0, 0 };
    U64 attachArgs[7] = { (U64)(uintptr_t)rocket.data(), (U64)(uintptr_t)station.data(), 1, 0, 0, 0, 0 };
    U64 detachArgs[7] = { (U64)(uintptr_t)rocket.data(), 0, 0, 0, 0, 0, 0 };

    // 1. Single-Player passthrough: all 4 Space kSites invoke native target directly with 0 Lockstep commands
    Commands_SetSession(COMMANDS_OFF);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_SPACE_LAUNCH_NEW_ORBIT_RVA, launchNew, nullptr));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_SPACE_LAUNCH_CATCH_ORBIT_RVA, launchCatch, nullptr));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_SPACE_ORBIT_ATTACH_RVA, attachArgs, nullptr));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_SPACE_ORBIT_DETACH_RVA, detachArgs, nullptr));
    TEST_CHECK(g_p3LaunchCalls == 2 && g_p3AttachCalls == 1 && g_p3DetachCalls == 1);
    TEST_CHECK(!Commands_Due(0));

    // 2. Waiting Lobby blocks all 4 Space kSites without invoking target or submitting Lockstep commands
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    TEST_CHECK(SaveSync_IsWaitingLobbyActive());
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_SPACE_LAUNCH_NEW_ORBIT_RVA, launchNew, nullptr));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_SPACE_LAUNCH_CATCH_ORBIT_RVA, launchCatch, nullptr));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_SPACE_ORBIT_ATTACH_RVA, attachArgs, nullptr));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_SPACE_ORBIT_DETACH_RVA, detachArgs, nullptr));
    TEST_CHECK(g_p3LaunchCalls == 2 && g_p3AttachCalls == 1 && g_p3DetachCalls == 1);
    TEST_CHECK(!Commands_Due(0));
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");

    // 3. Client-side (State 2) Two-States ownership enforcement (including (ownCraft, foreignStation))
    double initRub[2] = { 1000000.0, 1000000.0 };
    double initUsd[2] = { 500000.0, 500000.0 };
    TwoStates_OnSessionJoined(false, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_OnWorldLoaded();
    TwoStates_RegisterVehicleOwner(5201, 2); // Client's own craft
    TwoStates_RegisterVehicleOwner(5202, 1); // Host's foreign station

    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_SPACE_LAUNCH_NEW_ORBIT_RVA, launchNew));
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_SPACE_ORBIT_ATTACH_RVA, attachArgs)); // (ownCraft, foreignStation)
    U64 hostDetach[7] = { (U64)(uintptr_t)station.data(), 0, 0, 0, 0, 0, 0 };
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_SPACE_ORBIT_DETACH_RVA, hostDetach));
    TwoStates_RegisterVehicleOwner(5202, 2);
    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_SPACE_ORBIT_ATTACH_RVA, attachArgs));

    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Phase3_SpaceActionZeroPreMutationAndReplay()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> reentryType(WORLD_VEHICLE_TYPE_STRIDE, 0);
    reentryType[VEH_TYPE_SPACECRAFT_FLAG_OFFSET] = 1;
    reentryType[VEH_TYPE_SPACE_REENTRY_FLAG_OFFSET] = 1; // +0x29A $SPACE_SHIP_REENTRY
    std::vector<BYTE> nonReentryType(WORLD_VEHICLE_TYPE_STRIDE, 0);
    nonReentryType[VEH_TYPE_SPACECRAFT_FLAG_OFFSET] = 1; // +0x298 only, +0x29A == 0

    std::vector<BYTE> rocket(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> foreignRocket(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(rocket.data() + VEH_ID_OFFSET) = 5101u;
    *(float*)(rocket.data() + VEH_POS_OFFSET) = 100.0f;
    *(BYTE**)(rocket.data() + VEH_TYPE_PTR_OFFSET) = reentryType.data();
    *(float*)(rocket.data() + VEH_ROCKET_PROGRESS_OFFSET) = 0.25f;
    *(int32_t*)(rocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = 3;
    *(int32_t*)(rocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 1;

    *(unsigned*)(foreignRocket.data() + VEH_ID_OFFSET) = 5102u;
    *(float*)(foreignRocket.data() + VEH_POS_OFFSET) = 400.0f;
    *(BYTE**)(foreignRocket.data() + VEH_TYPE_PTR_OFFSET) = reentryType.data();
    *(float*)(foreignRocket.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *(int32_t*)(foreignRocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = 3;
    *(int32_t*)(foreignRocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 1;

    std::vector<BYTE*> vehList = { rocket.data(), foreignRocket.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);

    Commands_SetSession(COMMANDS_HOST);
    GameCalls_SetSpaceActionFnsForTest(&Phase3_MockHasReentry, &Phase3_MockSetupReentry, &Phase3_MockSetupDeorbit);

    // 1. Targeted Reentry: ZERO pre-mutation at capture, applied only at Commands_Boundary
    Phase3_ResetSpaceActionMockCounters(1);
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_REENTRY_TARGETED, 0));
    TEST_CHECK_NEAR(*(float*)(rocket.data() + VEH_ROCKET_PROGRESS_OFFSET), 0.25f, 1e-6f);
    TEST_CHECK(*(int32_t*)(rocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) == 3);
    TEST_CHECK(g_p3HasReentryCalls == 0 && g_p3SetupReentryCalls == 0 && g_p3SetupDeorbitCalls == 0);
    TEST_CHECK(Commands_Due(10));
    Commands_Boundary(10);
    TEST_CHECK(*(uint32_t*)(rocket.data() + VEH_ROCKET_PROGRESS_OFFSET) == 0x3F7FBE77u);
    TEST_CHECK(*(int32_t*)(rocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) == -2);
    TEST_CHECK(g_p3HasReentryCalls == 1 && g_p3SetupReentryCalls == 1 && g_p3SetupDeorbitCalls == 1);

    // Duplicate reentry while already reentering (progress < 1.0f && targetOrbit == -2) MUST be skipped
    Phase3_ResetSpaceActionMockCounters(1);
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_REENTRY_TARGETED, 0));
    Commands_Boundary(10);
    TEST_CHECK(g_p3HasReentryCalls == 0 && g_p3SetupReentryCalls == 0 && g_p3SetupDeorbitCalls == 0);

    // Non-reentry craft (+0x29A == 0) MUST be rejected for targeted reentry
    *(float*)(rocket.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *(int32_t*)(rocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = 2;
    *(BYTE**)(rocket.data() + VEH_TYPE_PTR_OFFSET) = nonReentryType.data();
    Phase3_ResetSpaceActionMockCounters(1);
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_REENTRY_TARGETED, 0));
    Commands_Boundary(10);
    TEST_CHECK(*(int32_t*)(rocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) == 2 && g_p3SetupDeorbitCalls == 0);
    *(BYTE**)(rocket.data() + VEH_TYPE_PTR_OFFSET) = reentryType.data();

    // 2. Simple Deorbit (flightState == 1, hasReentry == 0 -> SetupReentry skipped, SetupDeorbit called)
    *(float*)(rocket.data() + VEH_ROCKET_PROGRESS_OFFSET) = 0.50f;
    *(int32_t*)(rocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = 2;
    Phase3_ResetSpaceActionMockCounters(0);
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_DEORBIT_OR_ABORT, 0));
    TEST_CHECK_NEAR(*(float*)(rocket.data() + VEH_ROCKET_PROGRESS_OFFSET), 0.50f, 1e-6f);
    TEST_CHECK(*(int32_t*)(rocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) == 2);
    Commands_Boundary(11);
    TEST_CHECK(*(uint32_t*)(rocket.data() + VEH_ROCKET_PROGRESS_OFFSET) == 0x3F7FBE77u);
    TEST_CHECK(*(int32_t*)(rocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) == -1);
    TEST_CHECK(g_p3HasReentryCalls == 1 && g_p3SetupReentryCalls == 0 && g_p3SetupDeorbitCalls == 1);

    // Duplicate deorbit while already deorbiting (progress < 1.0f && targetOrbit == -1) MUST be skipped
    Phase3_ResetSpaceActionMockCounters(0);
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_DEORBIT_OR_ABORT, 0));
    Commands_Boundary(11);
    TEST_CHECK(g_p3SetupDeorbitCalls == 0);

    // Targeted Reentry while ALREADY deorbiting (progress < 1.0f && targetOrbit == -1) MUST ALSO be skipped (0x816C40)
    Phase3_ResetSpaceActionMockCounters(1);
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_REENTRY_TARGETED, 0));
    Commands_Boundary(11);
    TEST_CHECK(*(int32_t*)(rocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) == -1 && g_p3SetupDeorbitCalls == 0);

    // 3. Emergency Abort: rejected while on Launch Pad (curBld != 0) or carried (parent != 0) per 0x813BB6..0x813BE0;
    //    succeeds when airborne (flightState == 0, curBld == 0, parent == 0, progress == 1.0f, variant == 1 -> 11)
    *(int32_t*)(rocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 0;
    *(float*)(rocket.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *(int32_t*)(rocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    std::vector<BYTE> dummyPad(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(rocket.data() + VEH_CUR_BLD_OFFSET) = dummyPad.data();
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_DEORBIT_OR_ABORT, 1));
    Commands_Boundary(12);
    TEST_CHECK(*(int32_t*)(rocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) == 0);
    *(BYTE**)(rocket.data() + VEH_CUR_BLD_OFFSET) = nullptr;
    *(BYTE**)(rocket.data() + VEH_PARENT_PTR_OFFSET) = foreignRocket.data();
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_DEORBIT_OR_ABORT, 1));
    Commands_Boundary(12);
    TEST_CHECK(*(int32_t*)(rocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) == 0);
    *(BYTE**)(rocket.data() + VEH_PARENT_PTR_OFFSET) = nullptr;

    TEST_CHECK(GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_DEORBIT_OR_ABORT, 1));
    TEST_CHECK(*(int32_t*)(rocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) == 0);
    Commands_Boundary(12);
    TEST_CHECK(*(int32_t*)(rocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) == 11);
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_DEORBIT_OR_ABORT, 0));
    Commands_Boundary(13);
    TEST_CHECK(*(int32_t*)(rocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) == 11);

    // 4. Stale reentry blocked if trajectory (+0x738) non-empty, docked (+0x4A0 != 0), or docked children (+0x488..+0x490)
    *(int32_t*)(rocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 1;
    *(int32_t*)(rocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = 4;
    BYTE dummyTraj[64] = {};
    *(U64*)(rocket.data() + VEH_WAYPOINTS_BEGIN_OFFSET) = (U64)(uintptr_t)dummyTraj;
    *(U64*)(rocket.data() + VEH_WAYPOINTS_BEGIN_OFFSET + 8) = (U64)(uintptr_t)(dummyTraj + 16);
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_REENTRY_TARGETED, 0));
    Commands_Boundary(14);
    TEST_CHECK(*(int32_t*)(rocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) == 4);
    *(U64*)(rocket.data() + VEH_WAYPOINTS_BEGIN_OFFSET) = 0;
    *(U64*)(rocket.data() + VEH_WAYPOINTS_BEGIN_OFFSET + 8) = 0;
    *(U64*)(rocket.data() + VEH_LINK_PTR_OFFSET) = (U64)(uintptr_t)foreignRocket.data();
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_REENTRY_TARGETED, 0));
    Commands_Boundary(15);
    TEST_CHECK(*(int32_t*)(rocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) == 4);
    *(U64*)(rocket.data() + VEH_LINK_PTR_OFFSET) = 0;
    // Docked children vector (+0x488..+0x490) >= 8 bytes MUST block reentry
    U64 childSlot[1] = { (U64)(uintptr_t)foreignRocket.data() };
    *(U64*)(rocket.data() + VEH_CARRIED_BEGIN_OFFSET) = (U64)(uintptr_t)childSlot;
    *(U64*)(rocket.data() + VEH_CARRIED_END_OFFSET) = (U64)(uintptr_t)(childSlot + 1);
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_REENTRY_TARGETED, 0));
    Commands_Boundary(15);
    TEST_CHECK(*(int32_t*)(rocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) == 4);
    *(U64*)(rocket.data() + VEH_CARRIED_BEGIN_OFFSET) = 0;
    *(U64*)(rocket.data() + VEH_CARRIED_END_OFFSET) = 0;

    // 5. Two-States (capture & replay) + Waiting Lobby block with zero mutation
    double initRub[2] = { 1000000.0, 1000000.0 };
    double initUsd[2] = { 500000.0, 500000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_OnWorldLoaded();
    TwoStates_RegisterVehicleOwner(5101, 1);
    TwoStates_RegisterVehicleOwner(5102, 2);
    TEST_CHECK(!GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)foreignRocket.data(), SPACE_SITE_DEORBIT_OR_ABORT, 0));
    TEST_CHECK(!Commands_Due(16));

    // Replay-side ownership validation: State 1 command targeting State 2 foreignRocket MUST be ignored
    struct TestSpaceActionWire { RouteRef veh; uint8_t kind; uint8_t var; uint16_t res; } foreignCmd = {};
    TEST_CHECK(Ref_Vehicle((U64)(uintptr_t)foreignRocket.data(), foreignCmd.veh));
    foreignCmd.kind = SPACE_ACT_REENTRY_TARGETED;
    TwoStates_BeginCommand(1);
    TEST_CHECK(GameCalls_ApplySpaceActionCommand(&foreignCmd, sizeof(foreignCmd)));
    TwoStates_EndCommand(1);
    TEST_CHECK(*(int32_t*)(foreignRocket.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) == 3);

    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    TEST_CHECK(SaveSync_IsWaitingLobbyActive());
    TEST_CHECK(!GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_REENTRY_TARGETED, 0));
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");

    GameCalls_SetSpaceActionFnsForTest(nullptr, nullptr, nullptr);
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Phase3_SpaceActionPatchBytesAndJumpTargets()
{
    ResetMockWorldMemory();
    static const BYTE kReentryOrig[22] = {
        0x41, 0xC7, 0x87, 0x68, 0x1A, 0x00, 0x00, 0x77, 0xBE, 0x7F, 0x3F,
        0x41, 0xC7, 0x87, 0x60, 0x17, 0x00, 0x00, 0xFE, 0xFF, 0xFF, 0xFF
    };
    static const BYTE kDeorbitOrig[22] = {
        0x41, 0x83, 0xBF, 0x6C, 0x1A, 0x00, 0x00, 0x01, 0x75, 0x1B,
        0x41, 0xC7, 0x87, 0x68, 0x1A, 0x00, 0x00, 0x77, 0xBE, 0x7F, 0x3F, 0x41
    };
    BYTE* pReentry = g_mockExeBuffer + SITE_SPACE_REENTRY_PATCH_RVA;
    BYTE* pDeorbit = g_mockExeBuffer + SITE_SPACE_DEORBIT_ABORT_PATCH_RVA;
    BYTE* pRelaySlot = g_mockExeBuffer + 0x7E0000u;

    // Atomic check: if either site differs, NEITHER site may be half-patched
    memcpy(pReentry, kReentryOrig, 22);
    memcpy(pDeorbit, kDeorbitOrig, 22);
    pReentry[0] = 0xCC;
    TEST_CHECK(!GameCalls_InstallSpaceActionPatchesForTest(pRelaySlot));
    TEST_CHECK(pReentry[0] == 0xCC);
    TEST_CHECK(memcmp(pDeorbit, kDeorbitOrig, 22) == 0);

    // Exact bytes at both sites -> 2/2 patched with exact mov rcx, r15; mov edx, kind; call; jmp 0x819815; nop*4
    memcpy(pReentry, kReentryOrig, 22);
    memcpy(pDeorbit, kDeorbitOrig, 22);
    TEST_CHECK(GameCalls_InstallSpaceActionPatchesForTest(pRelaySlot));

    const BYTE* sites[2] = { pReentry, pDeorbit };
    const uint32_t kinds[2] = { SPACE_SITE_REENTRY_TARGETED, SPACE_SITE_DEORBIT_OR_ABORT };
    for (int i = 0; i < 2; ++i) {
        const BYTE* s = sites[i];
        TEST_CHECK(s[0] == 0x49 && s[1] == 0x8B && s[2] == 0xCF && s[3] == 0xBA);
        uint32_t kindImm = 0;
        memcpy(&kindImm, s + 4, 4);
        TEST_CHECK(kindImm == kinds[i]);
        TEST_CHECK(s[8] == 0xE8 && s[13] == 0xE9);
        TEST_CHECK(s[18] == 0x90 && s[19] == 0x90 && s[20] == 0x90 && s[21] == 0x90);

        int32_t callRel = 0, jmpRel = 0;
        memcpy(&callRel, s + 9, 4);
        memcpy(&jmpRel, s + 14, 4);
        const BYTE* relay = (s + 13) + callRel;
        const BYTE* jmpTgt = (s + 18) + jmpRel;
        TEST_CHECK(jmpTgt == g_mockExeBuffer + SITE_SPACE_VEH_WIN_EXIT_RVA);
        TEST_CHECK(relay[0] == 0xFF && relay[1] == 0x25);
        U64 absFn = 0;
        memcpy(&absFn, relay + 6, 8);
        TEST_CHECK(absFn != 0);
    }

    memset(pReentry, 0, 22);
    memset(pDeorbit, 0, 22);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Phase3_LaunchPadOrbitSwitches()
{
    ResetMockWorldMemory();
    std::vector<BYTE> padType(0x400, 0);
    *(int32_t*)(padType.data() + BLD_TYPE_CAT_OFF) = (int32_t)BLD_CAT_SPACE_LAUNCH_PAD; // 0x2F
    *(int32_t*)(padType.data() + BLD_TYPE_SUBTYPE_OFF) = (int32_t)BLD_SUBTYPE_SPACE_LAUNCH_PAD_SMALL; // 0x2D
    std::vector<BYTE> bigPadType(0x400, 0);
    *(int32_t*)(bigPadType.data() + BLD_TYPE_CAT_OFF) = (int32_t)BLD_CAT_SPACE_LAUNCH_PAD; // 0x2F
    *(int32_t*)(bigPadType.data() + BLD_TYPE_SUBTYPE_OFF) = (int32_t)BLD_SUBTYPE_SPACE_LAUNCH_PAD_BIG; // 0x30
    std::vector<BYTE> airportParkType(0x400, 0);
    *(int32_t*)(airportParkType.data() + BLD_TYPE_CAT_OFF) = (int32_t)BLD_CAT_SPACE_LAUNCH_PAD; // 0x2F ($TYPE_AIRPLANE_PARKING)
    *(int32_t*)(airportParkType.data() + BLD_TYPE_SUBTYPE_OFF) = 0; // ordinary airport apron (NOT launch pad!)
    std::vector<BYTE> pollType(0x400, 0);
    *(int32_t*)(pollType.data() + BLD_TYPE_CAT_OFF) = (int32_t)BLD_CAT_POLLUTION_MONITOR; // 0x24

    std::vector<BYTE> pad(BUILDING_STRUCT_BYTES, 0);
    *(unsigned*)(pad.data() + 0x00) = 6201u;
    *(BYTE**)(pad.data() + 0x318) = padType.data();
    *(float*)(pad.data() + OBJ_POS_OFFSET) = 100.0f;
    *(uint32_t*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_TYPE_OFF) = 1u;
    *(uint32_t*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF) = 0x42B40000u; // 90.0f
    *(uint32_t*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF + 4u) = 0x42340000u; // 45.0f

    std::vector<BYTE> bigPad(BUILDING_STRUCT_BYTES, 0);
    *(unsigned*)(bigPad.data() + 0x00) = 6203u;
    *(BYTE**)(bigPad.data() + 0x318) = bigPadType.data();

    std::vector<BYTE> airportPark(BUILDING_STRUCT_BYTES, 0);
    *(unsigned*)(airportPark.data() + 0x00) = 6204u;
    *(BYTE**)(airportPark.data() + 0x318) = airportParkType.data();

    std::vector<BYTE> pollBld(BUILDING_STRUCT_BYTES, 0);
    *(unsigned*)(pollBld.data() + 0x00) = 6202u;
    *(BYTE**)(pollBld.data() + 0x318) = pollType.data();

    // Launch Pads (0x2F + subtype 0x2D/0x30) whitelist 0x0CD8 and 0x0E34..0x0E40;
    // normal Airplane Parking (0x2F/0x00) and Pollution Monitor (0x24) MUST NOT whitelist 0x0E34..0x0E40!
    TEST_CHECK(!BuildingSwitches_IsExcludedBuildingOffset(BLD_LAUNCH_PAD_ORBIT_TYPE_OFF));
    TEST_CHECK(BuildingSwitches_IsNonPointerBuildingWordForTest(BLD_LAUNCH_PAD_ORBIT_TYPE_OFF, (U64)(uintptr_t)pad.data()));
    TEST_CHECK(BuildingSwitches_IsNeverNoiseBuildingWordForTest(BLD_LAUNCH_PAD_ORBIT_TYPE_OFF, (U64)(uintptr_t)pad.data()));
    for (unsigned off = BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF; off < BLD_LAUNCH_PAD_ORBIT_PARAMS_END_OFF; off += 4u) {
        TEST_CHECK(!BuildingSwitches_IsExcludedBuildingOffset(off));
        TEST_CHECK(BuildingSwitches_IsNonPointerBuildingWordForTest(off, (U64)(uintptr_t)pad.data()));
        TEST_CHECK(BuildingSwitches_IsNeverNoiseBuildingWordForTest(off, (U64)(uintptr_t)pad.data()));
        TEST_CHECK(BuildingSwitches_IsNonPointerBuildingWordForTest(off, (U64)(uintptr_t)bigPad.data()));
        TEST_CHECK(BuildingSwitches_IsNeverNoiseBuildingWordForTest(off, (U64)(uintptr_t)bigPad.data()));
        TEST_CHECK(!BuildingSwitches_IsNonPointerBuildingWordForTest(off, (U64)(uintptr_t)airportPark.data()));
        TEST_CHECK(!BuildingSwitches_IsNeverNoiseBuildingWordForTest(off, (U64)(uintptr_t)airportPark.data()));
        TEST_CHECK(!BuildingSwitches_IsNonPointerBuildingWordForTest(off, (U64)(uintptr_t)pollBld.data()));
        TEST_CHECK(!BuildingSwitches_IsNeverNoiseBuildingWordForTest(off, (U64)(uintptr_t)pollBld.data()));
        TEST_CHECK(!BuildingSwitches_IsNonPointerBuildingWordForTest(off, 0));
    }

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE*> bldVec = { pad.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    BuildingSwitches_Reset();
    Commands_SetSession(COMMANDS_HOST);

    // Non-click sampled frames changing 0xE34 on Launch Pad must NOT mark it as noise
    g_mockExeBuffer[SWITCH_PRESS_RVA] = 0;
    for (int f = 0; f < 16; ++f) {
        BuildingSwitches_Before(false);
        if (f == 15) *(uint32_t*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF) = 0x42700000u; // 60.0f
        BuildingSwitches_After(false);
    }

    // Click frame changing 0xCD8 and 0xE34 must revert immediately and apply at Commands_Boundary
    const uint32_t expectedBeforeClick = *(uint32_t*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF);
    g_mockExeBuffer[SWITCH_PRESS_RVA] = 1;
    BuildingSwitches_Before(false);
    *(uint32_t*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_TYPE_OFF) = 2u;
    *(uint32_t*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF) = 0x43340000u; // 180.0f
    BuildingSwitches_After(false);
    g_mockExeBuffer[SWITCH_PRESS_RVA] = 0;

    TEST_CHECK(*(uint32_t*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_TYPE_OFF) == 1u);
    TEST_CHECK(*(uint32_t*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF) == expectedBeforeClick);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(*(uint32_t*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_TYPE_OFF) == 2u);
    TEST_CHECK(*(uint32_t*)(pad.data() + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF) == 0x43340000u);

    Commands_SetSession(COMMANDS_OFF);
    BuildingSwitches_Reset();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Phase3_VehicleSwitchesSpaceExclusions()
{
    const unsigned kExcludedSpaceOffs[] = {
        0x0664u, 0x1418u,
        0x175Cu, 0x1760u, 0x1764u, 0x1768u, 0x176Cu, 0x1770u,
        0x1774u, 0x1790u, 0x17B4u,
        0x1860u, 0x1864u, 0x1938u, 0x193Cu,
        0x1A68u, 0x1A6Cu,
        0x1AD8u, 0x1AE0u, 0x1AF0u, 0x1B08u, 0x1B10u,
        0x1B50u, 0x1B60u, 0x1B74u, 0x1B78u, 0x1B80u, 0x1B94u
    };
    for (unsigned off : kExcludedSpaceOffs) {
        TEST_CHECK(VehicleSwitches_IsListWordForTest(0, off));
    }
    // Tight boundary checks outside newly excluded Space ranges
    TEST_CHECK(!VehicleSwitches_IsListWordForTest(0, 0x0660u));
    TEST_CHECK(!VehicleSwitches_IsListWordForTest(0, 0x0668u));
    TEST_CHECK(!VehicleSwitches_IsListWordForTest(0, 0x185Cu));
    TEST_CHECK(!VehicleSwitches_IsListWordForTest(0, 0x1868u));
    TEST_CHECK(!VehicleSwitches_IsListWordForTest(0, 0x1934u));
    TEST_CHECK(!VehicleSwitches_IsListWordForTest(0, 0x1940u));
    TEST_CHECK(!VehicleSwitches_IsListWordForTest(0, 0x1B98u));
    return true;
}

static bool SubTest_Phase3_SpaceToolsAndWorldCamera14Isolation()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    Commands_SetSession(COMMANDS_HOST);

    static const char kOrbitalAttach[] = "orbital_attach";
    static const char kCatchOrbit[] = "catch_orbit";
    static const char kUncarriedVeh[] = "vehicle_unknown";

    TEST_CHECK(SimPatches_HasToolCallForTest(SITE_TOOL_ORBITAL_ATTACH_RVA, FN_TOOL_ORBITAL_ATTACH_RVA));

    *(const char**)(world + WORLD_SELECTED_TOOL_PTR_OFF) = kOrbitalAttach;
    Commands_PutAwayUncarriedToolForTest();
    TEST_CHECK(*(const char**)(world + WORLD_SELECTED_TOOL_PTR_OFF) == kOrbitalAttach);

    *(const char**)(world + WORLD_SELECTED_TOOL_PTR_OFF) = kCatchOrbit;
    Commands_PutAwayUncarriedToolForTest();
    TEST_CHECK(*(const char**)(world + WORLD_SELECTED_TOOL_PTR_OFF) == kCatchOrbit);

    *(const char**)(world + WORLD_SELECTED_TOOL_PTR_OFF) = kUncarriedVeh;
    Commands_PutAwayUncarriedToolForTest();
    TEST_CHECK(*(const char**)(world + WORLD_SELECTED_TOOL_PTR_OFF) == nullptr);

    // WORLD+0x14 (local 3D Earth camera/orbit view) must never hash into StateSummary, enter BuildingSwitches,
    // be clobbered by remote command replay, or allow F6 flat-map camera jump
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE*> bldVec = { bld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);
    *(float*)(world + WORLD_ORBIT_CLOCK_OFFSET) = 12.5f;
    std::vector<BYTE> orbit(ORBIT_SLOT_STRIDE, 0);
    *(int32_t*)(orbit.data() + ORBIT_SLOT_TYPE_OFFSET) = 2;
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET) = orbit.data();
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8) = orbit.data() + orbit.size();

    *(int32_t*)(world + WORLD_ACTIVE_ORBIT_VIEW_OFFSET) = -1;
    StateSummary sA = {};
    TEST_CHECK(StateHash_Compute(&sA));
    *(int32_t*)(world + WORLD_ACTIVE_ORBIT_VIEW_OFFSET) = 0;
    StateSummary sB = {};
    TEST_CHECK(StateHash_Compute(&sB));
    *(int32_t*)(world + WORLD_ACTIVE_ORBIT_VIEW_OFFSET) = 2;
    StateSummary sC = {};
    TEST_CHECK(StateHash_Compute(&sC));
    TEST_CHECK(sA.hashSpace == sB.hashSpace && sB.hashSpace == sC.hashSpace);
    TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(WORLD_ACTIVE_ORBIT_VIEW_OFFSET));
    TEST_CHECK(!Commands_Due(0));

    // Remote replay scope saves & restores WORLD+0x14
    *(int32_t*)(world + WORLD_ACTIVE_ORBIT_VIEW_OFFSET) = 3;
    Commands_BeginRemoteReplayScope();
    *(int32_t*)(world + WORLD_ACTIVE_ORBIT_VIEW_OFFSET) = -1;
    Commands_EndRemoteReplayScope();
    TEST_CHECK(*(int32_t*)(world + WORLD_ACTIVE_ORBIT_VIEW_OFFSET) == 3);

    // Non-tautological orbit-view suppression: in orbit view (WORLD+0x14 == 3), JumpCameraToPartner returns early
    // BEFORE emitting the "not connected" toast (0 toasts) and JumpCameraTo refuses; in ground view (-1), toast fires.
    TwoStates_ClearToastsForTest();
    TEST_CHECK(!TwoStates_JumpCameraToPartner());
    TEST_CHECK(TwoStates_GetToastCountForTest() == 0);
    TEST_CHECK(!TwoStates_JumpCameraTo(100.0f, 200.0f));
    *(int32_t*)(world + WORLD_ACTIVE_ORBIT_VIEW_OFFSET) = -1;
    TEST_CHECK(!TwoStates_JumpCameraToPartner());
    TEST_CHECK(TwoStates_GetToastCountForTest() == 1);
    TwoStates_ClearToastsForTest();

    Commands_SetSession(COMMANDS_OFF);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Phase3_HardeningRegressions()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Item #1: Shift-Cancel uses v1.2.0.9 TOOL_GUARD1/2/3_OFFSET (0xFEC/0xFEE/0xFF3), NOT stale 0xFBC/0xFBE/0xFC3
    g_p3ShiftCancelOrigCalls = 0;
    WriteAbsJmp12(g_mockExeBuffer + 0x22F270u, (void*)&Phase3_MockShiftCancelOrig);
    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");
    Commands_SetSession(COMMANDS_HOST);
    g_mockExeBuffer[SWITCH_PRESS_RVA] = 1;
    world[TOOL_GUARD1_OFFSET] = 1;
    RoadSync_ShiftCancelTool((__int64)world);
    TEST_CHECK(!Commands_Due(0)); // blocked by v1.2.0.9 guard
    world[TOOL_GUARD1_OFFSET] = 0;
    world[0xFBC] = 1; // stale v1.1.1.13 offset must NOT suppress click
    RoadSync_ShiftCancelTool((__int64)world);
    TEST_CHECK(Commands_Due(0));
    Commands_Boundary(0);
    world[0xFBC] = 0;
    g_mockExeBuffer[SWITCH_PRESS_RVA] = 0;
    Commands_SetSession(COMMANDS_OFF);

    // 2. Item #4: Mixed-DLC Auto-Replace resolves targetType by canonical targetScriptName across +-119 shift,
    //    strips "media_soviet/" so >64-char paths never truncate, and enforces DLC on both targetType & newType
    std::vector<BYTE> clientTypes(4u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    strcpy_s((char*)(clientTypes.data() + 0u * WORLD_VEHICLE_TYPE_STRIDE + VEH_TYPE_SCRIPT_NAME_OFFSET), 128, "vehicles/kamaz_5320.ini");
    strcpy_s((char*)(clientTypes.data() + 1u * WORLD_VEHICLE_TYPE_STRIDE + VEH_TYPE_SCRIPT_NAME_OFFSET), 128, "vehicles/tatra_148.ini");
    strcpy_s((char*)(clientTypes.data() + 2u * WORLD_VEHICLE_TYPE_STRIDE + VEH_TYPE_SCRIPT_NAME_OFFSET), 128, "media_soviet/dlc5/vehicles/rocket_soyuz.ini");
    strcpy_s((char*)(clientTypes.data() + 3u * WORLD_VEHICLE_TYPE_STRIDE + VEH_TYPE_SCRIPT_NAME_OFFSET), 128,
             "media_soviet/vehicles/heavy_tractor_k701_long_variant_name_1984/script.ini");
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET) = clientTypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = clientTypes.data() + clientTypes.size();
    std::vector<BYTE> mockMgr(64, 0);
    *(BYTE**)(world + WORLD_AUTO_REPLACE_MGR_OFFSET) = mockMgr.data();
    g_p3AutoReplaceSeenTarget = g_p3AutoReplaceSeenNew = nullptr;
    WriteAbsJmp12(g_mockExeBuffer + RVA_SET_AUTO_REPLACE, (void*)&Phase3_MockSetAutoReplace);
    SaveSync_SetTestDlcLists("dlc1,dlc5", "dlc1"); // dlc5 unshared

    PurchaseMsg ar = {};
    ar.kind = 0xB;
    ar.typeIndex = 120u; // shifted Host index
    ar.resIndex = 119;   // shifted Host index (would be OOB on Client without targetScriptName!)
    strcpy_s(ar.scriptName, sizeof(ar.scriptName), "MEDIA_SOVIET\\VEHICLES\\TATRA_148.INI");
    strcpy_s(ar.targetScriptName, sizeof(ar.targetScriptName), "MEDIA_SOVIET\\VEHICLES\\KAMAZ_5320.INI");
    TEST_CHECK(Purchase_ApplyAutoReplaceForTest(ar));
    TEST_CHECK(g_p3AutoReplaceSeenTarget == clientTypes.data() + 0u * WORLD_VEHICLE_TYPE_STRIDE);
    TEST_CHECK(g_p3AutoReplaceSeenNew == clientTypes.data() + 1u * WORLD_VEHICLE_TYPE_STRIDE);

    // 74-char raw path ("media_soviet/...") normalizes via Ref_ReadVehicleTypeScriptName into 61 chars (< 64) cleanly!
    TEST_CHECK(Ref_ReadVehicleTypeScriptName((U64)(uintptr_t)(clientTypes.data() + 3u * WORLD_VEHICLE_TYPE_STRIDE),
                                             ar.targetScriptName, sizeof(ar.targetScriptName)));
    TEST_CHECK(Purchase_ApplyAutoReplaceForTest(ar));
    TEST_CHECK(g_p3AutoReplaceSeenTarget == clientTypes.data() + 3u * WORLD_VEHICLE_TYPE_STRIDE);

    // Unshared dlc5 targetType or newType MUST be refused on both replay and clear-submit
    strcpy_s(ar.targetScriptName, sizeof(ar.targetScriptName), "media_soviet/dlc5/vehicles/rocket_soyuz.ini");
    TEST_CHECK(!Purchase_ApplyAutoReplaceForTest(ar));
    TEST_CHECK(!Purchase_SubmitAutoReplaceClear(clientTypes.data() + 2u * WORLD_VEHICLE_TYPE_STRIDE));

    // 3. Item #6: CargoSettings decode failure MUST NOT call WriteRecordMeta or Replace
    const unsigned char sigDestroy[27] = {
        0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x33, 0xff,
        0x48, 0x8b, 0x89, 0xb0, 0x00, 0x00, 0x00, 0x48, 0x85, 0xc9, 0x74, 0x2c
    };
    const unsigned char sigCopy[16]    = { 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0xc7, 0x44, 0x24, 0x20, 0xfe };
    const unsigned char sigRefresh[16] = { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x54, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48 };
    memcpy(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, sigDestroy, sizeof(sigDestroy));
    memcpy(g_mockExeBuffer + 0x21FBF0, sigCopy, 16);
    memcpy(g_mockExeBuffer + 0x4BFC10, sigRefresh, 16);
    std::vector<BYTE> stopVeh(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> stopRec(0x198, 0);
    *(unsigned*)(stopVeh.data() + VEH_ID_OFFSET) = 4243u;
    *(U64*)(stopRec.data() + 0x190) = 0x12345678ULL;
    *(BYTE**)(stopVeh.data() + 0x638) = stopRec.data();
    *(BYTE**)(stopVeh.data() + 0x640) = stopRec.data() + 0x198;
    std::vector<BYTE*> vehList = { stopVeh.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);
    RouteRef stopRef = kNoRef, noTarget = kNoRef;
    TEST_CHECK(Ref_Vehicle((U64)(uintptr_t)stopVeh.data(), stopRef));
    WriteAbsJmp12(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, (void*)&Phase2_MockCargoDestroy);
    WriteAbsJmp12(g_mockExeBuffer + 0x21FBF0, (void*)&Phase2_MockCargoCopy);
    // Build truncated/bad-decode packet with mutated recTail190 = 0x99999999: must return false & NOT overwrite +0x190
    std::vector<BYTE> badPkt;
    auto pushRaw = [&](const void* p, size_t n) { badPkt.insert(badPkt.end(), (const BYTE*)p, (const BYTE*)p + n); };
    unsigned magic = 0x32534743u, recTotal = 1u;
    BYTE kind = 0, half = 0, linkActive = 1, scalars[22] = {};
    unsigned short recIdx = 0;
    U64 newTail = 0x99999999ULL;
    pushRaw(&magic, 4); pushRaw(&kind, 1); pushRaw(&half, 1); pushRaw(&recIdx, 2); pushRaw(&recTotal, 4);
    pushRaw(&stopRef, sizeof(stopRef)); pushRaw(&noTarget, sizeof(noTarget)); pushRaw(&linkActive, 1); pushRaw(&newTail, 8);
    pushRaw(scalars, sizeof(scalars)); // intentionally omit vectors -> Decode fails
    g_phase2CapturedHalfTypePtr = 0xCAFEULL;
    TEST_CHECK(!CargoSettings_ApplyCommand(badPkt.data(), badPkt.size()));
    TEST_CHECK(*(U64*)(stopRec.data() + 0x190) == 0x12345678ULL); // WriteRecordMeta NOT called!
    TEST_CHECK(g_phase2CapturedHalfTypePtr == 0xCAFEULL);         // Replace NOT called!

    // 4. Item #7: Ref_FindBuildMenuRecord name-scan fallback when DLC shifts build-menu index
    std::vector<BYTE> menuBuf(3u * 0x2D0u, 0);
    strcpy_s((char*)(menuBuf.data() + 0u * 0x2D0u), 32, "terrain_raise");
    strcpy_s((char*)(menuBuf.data() + 1u * 0x2D0u), 32, "road_sign_stop");
    strcpy_s((char*)(menuBuf.data() + 2u * 0x2D0u), 32, "tree_pine");
    *(BYTE**)(world + 0xD320) = menuBuf.data();
    *(BYTE**)(world + 0xD328) = menuBuf.data() + menuBuf.size();
    TEST_CHECK(Ref_FindBuildMenuRecord((U64)(uintptr_t)world, 1, "road_sign_stop", 32) == (U64)(uintptr_t)(menuBuf.data() + 0x2D0u));
    TEST_CHECK(Ref_FindBuildMenuRecord((U64)(uintptr_t)world, 0, "tree_pine", 32) == (U64)(uintptr_t)(menuBuf.data() + 2u * 0x2D0u));
    TEST_CHECK(Ref_FindBuildMenuRecord((U64)(uintptr_t)world, 99, "road_sign_stop", 32) == (U64)(uintptr_t)(menuBuf.data() + 0x2D0u));
    TEST_CHECK(Ref_FindBuildMenuRecord((U64)(uintptr_t)world, 0, "missing_tool", 32) == 0);

    // 5. Item #17: Disconnect clears DLC session masks; Ref_DefPtr/Ref_DefPtrAt SEH-guards invalid waste vector
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    SaveSync_RequestDisconnect();
    uint32_t hMask = 1, cMask = 1, comMask = 1;
    SaveSync_GetDlcMasks(&hMask, &cMask, &comMask);
    TEST_CHECK(hMask == 0 && cMask == 0 && comMask == 0);

    *(U64*)(world + WORLD_WASTE_RESOURCES_OFFSET) = 0x10000000ULL;
    *(U64*)(world + WORLD_WASTE_RESOURCES_OFFSET + 8) = 0x10000020ULL;
    unsigned char tag = 0;
    unsigned idx = 0;
    U64 outPtr = 0;
    TEST_CHECK(!Ref_DefPtr(0x12345678ULL, tag, idx));
    TEST_CHECK(!Ref_DefPtrAt(4, 0, outPtr));

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Phase3_CargoAndLineAcceptDlcFilter()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    Commands_SetSession(COMMANDS_HOST);
    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");

    std::vector<BYTE> vtypes(2u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    strcpy_s((char*)(vtypes.data() + 0u * WORLD_VEHICLE_TYPE_STRIDE + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "vehicles/kamaz_5320.ini");
    strcpy_s((char*)(vtypes.data() + 1u * WORLD_VEHICLE_TYPE_STRIDE + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "media_soviet/dlc5/vehicles/rocket_soyuz.ini");
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET) = vtypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = vtypes.data() + vtypes.size();
    BYTE* baseVt = vtypes.data() + 0u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* dlc5Vt = vtypes.data() + 1u * WORLD_VEHICLE_TYPE_STRIDE;

    // 1. CargoSettings::Encode blocks unshared dlc5 VehicleType on vehicle stop half
    const unsigned char sigDestroy[27] = {
        0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x33, 0xff,
        0x48, 0x8b, 0x89, 0xb0, 0x00, 0x00, 0x00, 0x48, 0x85, 0xc9, 0x74, 0x2c
    };
    const unsigned char sigCopy[16]    = { 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0xc7, 0x44, 0x24, 0x20, 0xfe };
    const unsigned char sigRefresh[16] = { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x54, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48 };
    memcpy(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, sigDestroy, sizeof(sigDestroy));
    memcpy(g_mockExeBuffer + 0x21FBF0, sigCopy, 16);
    memcpy(g_mockExeBuffer + 0x4BFC10, sigRefresh, 16);

    std::vector<BYTE> stopVeh(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> stopRec(0x198, 0);
    *(unsigned*)(stopVeh.data() + VEH_ID_OFFSET) = 4299u;
    *(BYTE**)(stopVeh.data() + 0x638) = stopRec.data();
    *(BYTE**)(stopVeh.data() + 0x640) = stopRec.data() + 0x198;
    std::vector<BYTE*> vehList = { stopVeh.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);

    std::vector<BYTE> vehWin(0x600, 0);
    *(unsigned*)(vehWin.data() + 0x248) = 1u; // VEHICLE_WINDOW
    *(BYTE**)(vehWin.data() + 0x240) = stopVeh.data();
    std::vector<BYTE*> winList = { vehWin.data() };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA, winList);

    // Prime CargoSettings::Ready() before redirecting DESTROY/COPY to mocks
    g_mockExeBuffer[SWITCH_PRESS_RVA] = 1;
    CargoSettings_Before(false);
    CargoSettings_After(false);
    WriteAbsJmp12(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, (void*)&Phase2_MockCargoDestroy);
    WriteAbsJmp12(g_mockExeBuffer + 0x21FBF0, (void*)&Phase2_MockCargoCopy);

    SaveSync_SetTestDlcLists("dlc1,dlc5", "dlc1"); // dlc5 unshared
    U64 defSlot[1] = { (U64)(uintptr_t)dlc5Vt };
    CargoSettings_Before(false);
    *(U64*)(stopRec.data() + 0x68) = (U64)(uintptr_t)defSlot;
    *(U64*)(stopRec.data() + 0x70) = (U64)(uintptr_t)(defSlot + 1);
    CargoSettings_After(false);
    TEST_CHECK(!Commands_Due(0)); // blocked by SaveSync_CheckVehicleDlcAllowed

    // Shared dlc5 -> CargoSettings submits LS_CMD_CARGO_SETTINGS
    *(U64*)(stopRec.data() + 0x68) = 0;
    *(U64*)(stopRec.data() + 0x70) = 0;
    SaveSync_SetTestDlcLists("dlc1,dlc5", "dlc1,dlc5");
    CargoSettings_Before(false);
    *(U64*)(stopRec.data() + 0x68) = (U64)(uintptr_t)defSlot;
    *(U64*)(stopRec.data() + 0x70) = (U64)(uintptr_t)(defSlot + 1);
    CargoSettings_After(false);
    TEST_CHECK(Commands_Due(0));
    Commands_SetSession(COMMANDS_OFF);
    Commands_SetSession(COMMANDS_HOST);
    g_mockExeBuffer[SWITCH_PRESS_RVA] = 0;

    // 2. LineAccept::Encode blocks unshared dlc5 VehicleType in BOTH HALF_PAIRS (+0x08) and kHalfPtrs (+0x68)
    const unsigned char sigLCopy[16] = { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0x11, 0x05, 0x00, 0x00, 0x48, 0x8b, 0xc4, 0x44, 0x88, 0x48, 0x20 };
    const unsigned char sigLMerge[16] = { 0x48, 0x89, 0x4c, 0x24, 0x08, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41 };
    const unsigned char sigLDirty[16] = { 0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48 };
    const unsigned char sigLVeh[16]   = { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0xf5, 0x02, 0x00, 0x00, 0x53, 0x41, 0x56, 0x48, 0x83, 0xec, 0x38 };
    const unsigned char sigLName[16]  = { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0x78, 0x01, 0x00, 0x00, 0x4c, 0x8b, 0xdc, 0x56, 0x48, 0x81, 0xec };
    memcpy(g_mockExeBuffer + 0x4BBCB0, sigLCopy, 16);
    memcpy(g_mockExeBuffer + 0x4BAA20, sigLMerge, 16);
    memcpy(g_mockExeBuffer + 0x245730, sigLDirty, 16);
    memcpy(g_mockExeBuffer + 0x4BDAD0, sigLVeh, 16);
    memcpy(g_mockExeBuffer + 0x4BFA80, sigLName, 16);

    std::vector<BYTE> lineMgr(0x60, 0);
    std::vector<BYTE> lineObj(0x290, 0);
    std::vector<BYTE> lineCopy(0x290, 0);
    std::vector<BYTE> lineRec(0x198, 0);
    std::vector<BYTE*> linePtrs = { lineObj.data() };
    WriteMockVectorHeader(lineMgr.data(), linePtrs);
    *(BYTE**)(world + 0x128B8) = lineMgr.data();
    *(BYTE**)(lineCopy.data() + 0x228) = lineRec.data();
    *(BYTE**)(lineCopy.data() + 0x230) = lineRec.data() + lineRec.size();

    // Test HALF_PAIRS (+0x08) with unshared dlc5 VehicleType
    SaveSync_SetTestDlcLists("dlc1,dlc5", "dlc1");
    U64 pairSlot[2] = { (U64)(uintptr_t)dlc5Vt, 0u };
    *(U64*)(lineRec.data() + 0x08) = (U64)(uintptr_t)pairSlot;
    *(U64*)(lineRec.data() + 0x10) = (U64)(uintptr_t)(pairSlot + 2);
    TEST_CHECK(LineAccept_Capture((U64)(uintptr_t)lineObj.data(), (U64)(uintptr_t)lineCopy.data()));
    TEST_CHECK(!Commands_Due(0));

    // Test kHalfPtrs (+0x68) with unshared dlc5 VehicleType
    *(U64*)(lineRec.data() + 0x08) = 0;
    *(U64*)(lineRec.data() + 0x10) = 0;
    *(U64*)(lineRec.data() + 0x68) = (U64)(uintptr_t)defSlot;
    *(U64*)(lineRec.data() + 0x70) = (U64)(uintptr_t)(defSlot + 1);
    TEST_CHECK(LineAccept_Capture((U64)(uintptr_t)lineObj.data(), (U64)(uintptr_t)lineCopy.data()));
    TEST_CHECK(!Commands_Due(0));

    // Test base-game VehicleType in kHalfPtrs (+0x68) -> allowed & submitted
    U64 baseSlot[1] = { (U64)(uintptr_t)baseVt };
    *(U64*)(lineRec.data() + 0x68) = (U64)(uintptr_t)baseSlot;
    *(U64*)(lineRec.data() + 0x70) = (U64)(uintptr_t)(baseSlot + 1);
    TEST_CHECK(LineAccept_Capture((U64)(uintptr_t)lineObj.data(), (U64)(uintptr_t)lineCopy.data()));
    TEST_CHECK(Commands_Due(0));

    // 3. Replay-side DLC defense-in-depth: Ref_DecodeDefPtrBytes blocks unshared dlc5 VehicleTypes
    //    for both tag==5 (scriptName) and tag==2 (indexed), defending CargoSettings & LineAccept Decode()
    BYTE encDlc5[136] = {};
    size_t lenDlc5 = 0;
    TEST_CHECK(Ref_EncodeDefPtrBytes((U64)(uintptr_t)dlc5Vt, encDlc5, sizeof(encDlc5), lenDlc5));
    TEST_CHECK(encDlc5[0] == 5u);
    SaveSync_SetTestDlcLists("dlc1,dlc5", "dlc1"); // dlc5 unshared
    U64 decPtr = 0;
    size_t decAt = 0;
    TEST_CHECK(!Ref_DecodeDefPtrBytes(encDlc5, lenDlc5, decAt, decPtr));
    BYTE encTag2[5] = { 2u, 1u, 0u, 0u, 0u }; // tag == 2, index == 1 (dlc5Vt)
    decAt = 0;
    TEST_CHECK(!Ref_DecodeDefPtrBytes(encTag2, sizeof(encTag2), decAt, decPtr));
    SaveSync_SetTestDlcLists("dlc1,dlc5", "dlc1,dlc5"); // dlc5 shared -> allowed
    decAt = 0;
    TEST_CHECK(Ref_DecodeDefPtrBytes(encDlc5, lenDlc5, decAt, decPtr) && decPtr == (U64)(uintptr_t)dlc5Vt);

    Commands_SetSession(COMMANDS_OFF);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    ResetMockWorldMemory();
    return true;
}

bool Test_SpaceProgramPhase3_MutatorsPadSwitchesAndCameraIsolation()
{
    return SubTest_Phase3_SpaceKSitesAndPreconditions() &&
           SubTest_Phase3_SpaceKSitesSpLobbyAndClientTwoStates() &&
           SubTest_Phase3_SpaceActionZeroPreMutationAndReplay() &&
           SubTest_Phase3_SpaceActionPatchBytesAndJumpTargets() &&
           SubTest_Phase3_LaunchPadOrbitSwitches() &&
           SubTest_Phase3_VehicleSwitchesSpaceExclusions() &&
           SubTest_Phase3_SpaceToolsAndWorldCamera14Isolation() &&
           SubTest_Phase3_HardeningRegressions() &&
           SubTest_Phase3_CargoAndLineAcceptDlcFilter();
}

// ---------------------------------------------------------------------------
// Test 73: Space Program Phase 4 (True Space Race in Two-States Mode)
// ---------------------------------------------------------------------------

static BYTE* g_p4SpawnedVehPtr = nullptr;
static BYTE* g_p4ProdSpawnBld = nullptr;
static int   g_p4RemoveOrbitCalls = 0;
static int   g_p4LastRemovedOrbitIdx = -99;
static int   g_p4BorderCargoCalls = 0;
static float g_p4BorderSeenProg0 = 0.0f;
static float g_p4BorderSeenProg1 = 0.0f;
static int   g_p4McWinCalls = 0;
static int   g_p4McSeenBlds = 0;
static int   g_p4McSeenVehs = 0;
static size_t g_p4McSeenOrbits = 0;
static int   g_p4TopBarCalls = 0;
static BYTE* g_p4TopBarSeenMcPtr = nullptr;
static double g_p4OrbitRewardRub = 0.0;
static double g_p4OrbitRewardUsd = 0.0;
static float  g_p4OrbitStatUsd = 0.0f;
static float  g_p4OrbitStatRub = 0.0f;
static bool   g_p4OrbitCreateNewOrbit = false;
static int    g_p4OrbitSeenPopupAllowed = -1;

static void Phase4_InitTwoStates(bool isHost)
{
    ResetMockWorldMemory();
    double initRub[2] = { 1000000.0, 1000000.0 };
    double initUsd[2] = { 500000.0, 500000.0 };
    TwoStates_OnSessionJoined(isHost, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_OnWorldLoaded();
    TwoStates_ResetSpaceForTest();
}

static BYTE* __fastcall Phase4_MockCreateVehicle(BYTE*, BYTE* vt, BYTE*, uintptr_t, uintptr_t,
                                                  uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                                                  uintptr_t, uintptr_t)
{
    if (vt) {
        *(int32_t*)(vt + VEH_TYPE_BUILT_IN_PROD_OFFSET) += 1;
    }
    return g_p4SpawnedVehPtr;
}

static void __fastcall Phase4_MockProdLineStep(BYTE* world, BYTE* bld)
{
    if (!world || !bld || !g_p4SpawnedVehPtr) return;
    // Append spawned vehicle to WORLD_VEHICLES_OFFSET and increment +0x9CE4 on its VehicleType
    std::vector<BYTE*> vehList;
    BYTE* const* curB = *(BYTE* const**)(world + WORLD_VEHICLES_OFFSET);
    BYTE* const* curE = *(BYTE* const**)(world + WORLD_VEHICLES_OFFSET + 8);
    if (curB && curE >= curB) {
        vehList.assign(curB, curE);
    }
    vehList.push_back(g_p4SpawnedVehPtr);
    static std::vector<BYTE*> s_p4VehBacking;
    s_p4VehBacking = vehList;
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, s_p4VehBacking);

    BYTE* vt = *(BYTE**)(g_p4SpawnedVehPtr + VEH_TYPE_PTR_OFFSET);
    if (vt) {
        *(int32_t*)(vt + VEH_TYPE_BUILT_IN_PROD_OFFSET) += 1;
    }
    (void)g_p4ProdSpawnBld;
}

static void __fastcall Phase4_MockOrbitStep(BYTE* veh)
{
    if (!veh) return;
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    BYTE* vt = *(BYTE**)(veh + VEH_TYPE_PTR_OFFSET);
    if (vt) {
        *(int32_t*)(vt + VEH_TYPE_SPACE_ORBIT_OFFSET) += 1;
    }
    if (fabs(g_p4OrbitRewardRub) > 1e-6) {
        *(double*)(world + WORLD_RUB_OFFSET) += g_p4OrbitRewardRub;
    }
    if (fabs(g_p4OrbitRewardUsd) > 1e-6) {
        *(double*)(world + WORLD_USD_OFFSET) += g_p4OrbitRewardUsd;
    }
    if (fabsf(g_p4OrbitStatUsd) > 1e-6f) {
        *(float*)(world + WORLD_STAT_CURRENT_OFFSET + STAT_VEHICLES_EXPORT_USD_OFF) += g_p4OrbitStatUsd;
    }
    if (fabsf(g_p4OrbitStatRub) > 1e-6f) {
        *(float*)(world + WORLD_STAT_CURRENT_OFFSET + STAT_VEHICLES_EXPORT_RUB_OFF) += g_p4OrbitStatRub;
    }
    if (g_p4OrbitCreateNewOrbit) {
        static std::vector<BYTE> s_p4OrbitBacking;
        BYTE* orbB = *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET);
        BYTE* orbE = *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8);
        size_t oldBytes = (orbB && orbE >= orbB) ? (size_t)(orbE - orbB) : 0u;
        s_p4OrbitBacking.assign(oldBytes + ORBIT_SLOT_STRIDE, 0);
        if (oldBytes > 0) memcpy(s_p4OrbitBacking.data(), orbB, oldBytes);
        *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET) = s_p4OrbitBacking.data();
        *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8) = s_p4OrbitBacking.data() + s_p4OrbitBacking.size();
    }
    g_p4OrbitSeenPopupAllowed = (int)Commands_OnCreatePopupWindow(
        (long long)(uintptr_t)world, 4, (long long)(uintptr_t)veh, 4, 0,
        WINDOW_POPUP_TYPE_SPACE_PAYOUT, 0, 0, 0);
}

static void __fastcall Phase4_MockReentryStep(BYTE* veh)
{
    if (!veh) return;
    BYTE* vt = *(BYTE**)(veh + VEH_TYPE_PTR_OFFSET);
    if (vt) {
        *(int32_t*)(vt + VEH_TYPE_SPACE_REENTRY_OFFSET) += 1;
    }
}

static void __fastcall Phase4_MockRemoveOrbit(BYTE* world, int orbitIdx)
{
    ++g_p4RemoveOrbitCalls;
    g_p4LastRemovedOrbitIdx = orbitIdx;
    BYTE* orbB = *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET);
    BYTE* orbE = *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8);
    if (orbB && orbE > orbB && orbitIdx >= 0) {
        size_t cnt = (size_t)(orbE - orbB) / ORBIT_SLOT_STRIDE;
        if ((size_t)orbitIdx < cnt) {
            for (size_t i = (size_t)orbitIdx; i + 1 < cnt; ++i) {
                memcpy(orbB + i * ORBIT_SLOT_STRIDE, orbB + (i + 1) * ORBIT_SLOT_STRIDE, ORBIT_SLOT_STRIDE);
            }
            *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8) = orbE - ORBIT_SLOT_STRIDE;
        }
    }
}

static void __fastcall Phase4_MockSpawnBorderCargo(BYTE* world)
{
    ++g_p4BorderCargoCalls;
    BYTE* resB = *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET);
    BYTE* resE = *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET + 8);
    if (resB && resE >= resB + 2u * RESEARCH_ITEM_STRIDE) {
        g_p4BorderSeenProg0 = *(const float*)(resB + 0u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET);
        g_p4BorderSeenProg1 = *(const float*)(resB + 1u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET);
    }
}

static void __fastcall Phase4_MockMissionControlWin(BYTE* world, BYTE*)
{
    ++g_p4McWinCalls;
    BYTE* const* bb = *(BYTE* const**)(world + WORLD_BUILDINGS_OFFSET);
    BYTE* const* be = *(BYTE* const**)(world + WORLD_BUILDINGS_OFFSET + 8);
    g_p4McSeenBlds = (bb && be >= bb) ? (int)(be - bb) : -1;
    BYTE* const* vb = *(BYTE* const**)(world + WORLD_VEHICLES_OFFSET);
    BYTE* const* ve = *(BYTE* const**)(world + WORLD_VEHICLES_OFFSET + 8);
    g_p4McSeenVehs = (vb && ve >= vb) ? (int)(ve - vb) : -1;
    BYTE* ob = *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET);
    BYTE* oe = *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8);
    g_p4McSeenOrbits = (ob && oe >= ob) ? ((size_t)(oe - ob) / ORBIT_SLOT_STRIDE) : 0u;
}

static void __fastcall Phase4_MockTopBarHudDraw(BYTE* world)
{
    ++g_p4TopBarCalls;
    g_p4TopBarSeenMcPtr = *(BYTE**)(world + WORLD_MISSION_CONTROL_BLD_PTR_OFF);
}

static bool SubTest_Phase4_HardeningAndRvaRegressions()
{
    // Verified SOVIET64.exe v1.2.0.9 RVA & struct offset invariants fixed in Phase 4
    TEST_CHECK(CIT_RIDING_VEHICLE_PTR_OFF == 0x060u);
    TEST_CHECK(RESEARCH_ITEM_REQ_WORK_OFFSET == 0x5Cu);
    TEST_CHECK(RVA_PROD_LINE_STEP == 0x1E42C0u);
    TEST_CHECK(RVA_CREATE_VEHICLE == 0x403E60u);
    TEST_CHECK(RVA_SPACE_VEH_ORBIT_STEP == 0x695AC0u);
    TEST_CHECK(RVA_SPACE_VEH_REENTRY_STEP == 0x692790u);
    TEST_CHECK(RVA_REMOVE_ORBIT == 0x41DAB0u);
    TEST_CHECK(RVA_SPAWN_SPACE_CARGO_AT_BORDER == 0x314A60u);
    TEST_CHECK(RVA_MISSION_CONTROL_WINDOW == 0x78DB70u);
    TEST_CHECK(RVA_TOP_BAR_HUD_DRAW == 0x94020u);

    Phase4_InitTwoStates(true);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    g_p3LaunchCalls = g_p3DetachCalls = 0;
    WriteAbsJmp12(g_mockExeBuffer + FN_SPACE_LAUNCH_ROCKET_RVA, (void*)&Phase3_MockLaunchRocket);
    WriteAbsJmp12(g_mockExeBuffer + FN_SPACE_ORBIT_DETACH_RVA, (void*)&Phase3_MockOrbitDetach);

    // Non-LaunchPad building ($TYPE_AIRPLANE_PARKING: cat=0x2F, sub=0) MUST be blocked on Launch replay ([P2] #2)
    std::vector<BYTE> nonPadType(0x400u, 0);
    *(int32_t*)(nonPadType.data() + BLD_TYPE_CAT_OFF) = (int32_t)BLD_CAT_SPACE_LAUNCH_PAD;
    *(int32_t*)(nonPadType.data() + BLD_TYPE_SUBTYPE_OFF) = 0;
    std::vector<BYTE> nonPad(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(nonPad.data() + BLD_TYPE_OFFSET) = nonPadType.data();
    *(float*)(nonPad.data() + OBJ_POS_OFFSET) = -100.0f;

    std::vector<BYTE> krazType(WORLD_VEHICLE_TYPE_STRIDE, 0); // all space flags 0 ([P2] #3)
    std::vector<BYTE> rocket(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> partner(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(rocket.data() + VEH_ID_OFFSET) = 6101u;
    *(float*)(rocket.data() + VEH_POS_OFFSET) = -100.0f;
    *(BYTE**)(rocket.data() + VEH_TYPE_PTR_OFFSET) = krazType.data();
    *(U64*)(rocket.data() + VEH_CUR_BLD_OFFSET) = (U64)(uintptr_t)nonPad.data();
    *(int32_t*)(rocket.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(unsigned*)(partner.data() + VEH_ID_OFFSET) = 6102u;
    std::vector<BYTE*> vehs = { rocket.data(), partner.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehs);
    TwoStates_RegisterVehicleOwner(6101, 1);

    U64 launchArgs[7] = { (U64)(uintptr_t)rocket.data(), (U64)(unsigned)-1, 0, 0, 0, 0, 0 };
    BYTE msg[256] = {};
    size_t msgSize = 0;
    TEST_CHECK(GameCalls_CaptureMsgForTest(SITE_SPACE_LAUNCH_NEW_ORBIT_RVA, launchArgs, msg, sizeof(msg), &msgSize));
    TwoStates_BeginCommand(1);
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize));
    TwoStates_EndCommand(1);
    TEST_CHECK(g_p3LaunchCalls == 0); // [P2] #2 rejected non-launchpad

    // Non-spacecraft Kraz_255 rejected on replay by Deorbit/Reentry ([P2] #3)
    Commands_SetSession(COMMANDS_HOST);
    Phase3_ResetSpaceActionMockCounters(1);
    GameCalls_SetSpaceActionFnsForTest(&Phase3_MockHasReentry, &Phase3_MockSetupReentry, &Phase3_MockSetupDeorbit);
    *(U64*)(rocket.data() + VEH_CUR_BLD_OFFSET) = 0;
    *(int32_t*)(rocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 1;
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest((U64)(uintptr_t)rocket.data(), SPACE_SITE_DEORBIT_OR_ABORT, 0));
    Commands_Boundary(10);
    TEST_CHECK(g_p3SetupDeorbitCalls == 0);

    // Detach with linkPtr == 0 && dockPartner != 0 skips without touching partner ([P2] #1)
    *(U64*)(rocket.data() + VEH_SPACE_DOCK_PARTNER_OFFSET) = (U64)(uintptr_t)partner.data();
    *(U64*)(rocket.data() + VEH_LINK_PTR_OFFSET) = 0;
    U64 detachArgs[7] = { (U64)(uintptr_t)rocket.data(), 0, 0, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_CaptureMsgForTest(SITE_SPACE_ORBIT_DETACH_RVA, detachArgs, msg, sizeof(msg), &msgSize));
    TwoStates_BeginCommand(1);
    TEST_CHECK(GameCalls_ApplyCommand(msg, msgSize));
    TwoStates_EndCommand(1);
    TEST_CHECK(g_p3DetachCalls == 0);
    TEST_CHECK(*(U64*)(rocket.data() + VEH_SPACE_DOCK_PARTNER_OFFSET) == (U64)(uintptr_t)partner.data());

    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Phase4_MilestonesAndResearchUnlockIsolation()
{
    Phase4_InitTwoStates(true); // State 1 local
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 2 VehicleTypes: index 0 vs 1 (dlc5 rocket), plus 2 research items for $REQUIRE_MISSION parity
    std::vector<BYTE> vtypes(2u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    BYTE* vtSoyuz = vtypes.data() + 0u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* vtCargo = vtypes.data() + 1u * WORLD_VEHICLE_TYPE_STRIDE;
    strcpy_s((char*)(vtSoyuz + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "media_soviet/dlc5/vehicles/rocket_soyuz.ini");
    strcpy_s((char*)(vtCargo + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "dlc5\\vehicles\\cargo_progress.ini");
    vtSoyuz[VEH_TYPE_ROCKET_FLAG_OFFSET] = 1;
    vtCargo[VEH_TYPE_SPACECRAFT_FLAG_OFFSET] = 1;
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET) = vtypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = vtypes.data() + vtypes.size();

    std::vector<BYTE> resVec(2u * RESEARCH_ITEM_STRIDE, 0);
    *(float*)(resVec.data() + 0u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET) = 1.0f;
    *(float*)(resVec.data() + 1u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.0f;
    *(int32_t*)(resVec.data() + 1u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_REQ_WORK_OFFSET) = 1; // +0x5C verified
    *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET) = resVec.data();
    *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET + 8) = resVec.data() + resVec.size();
    // Ensure State 2 has 0.0f progress on item 0 while State 1 holds 1.0f
    TwoStates_BeginCommand(2);
    *(float*)(resVec.data() + 0u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.0f;
    TwoStates_EndCommand(2);

    std::vector<BYTE> fac1(BUILDING_STRUCT_BYTES, 0);
    *(float*)(fac1.data() + OBJ_POS_OFFSET) = -350.0f; // State 1
    std::vector<BYTE> newRocket(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(newRocket.data() + VEH_ID_OFFSET) = 6201u;
    *(float*)(newRocket.data() + VEH_POS_OFFSET) = 50.0f; // near border: must inherit State 1 via H_ProdLineStep!
    *(BYTE**)(newRocket.data() + VEH_TYPE_PTR_OFFSET) = vtSoyuz;

    g_p4SpawnedVehPtr = newRocket.data();
    g_p4ProdSpawnBld = fac1.data();
    std::vector<BYTE*> initVehs;
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, initVehs);

    // 1. State 1 builds rocket via H_ProdLineStep -> +0x9CE4 == 1 ONLY in State 1; vehicle owner == 1
    TwoStates_InvokeProdLineStepForTest(world, fac1.data(), &Phase4_MockProdLineStep);
    int b1 = -1, o1 = -1, r1 = -1;
    TEST_CHECK(TwoStates_GetSpaceMilestoneForTest(1, "dlc5/vehicles/rocket_soyuz.ini", &b1, &o1, &r1));
    TEST_CHECK(b1 == 1 && o1 == 0 && r1 == 0);
    TEST_CHECK(!TwoStates_GetSpaceMilestoneForTest(2, "dlc5/vehicles/rocket_soyuz.ini", &b1, &o1, &r1));
    TEST_CHECK(TwoStates_GetVehicleOwner(6201, newRocket.data()) == 1);

    // Non-factory CreateVehicle (factoryBuilt == 0) MUST NOT attribute milestone as factory production
    TwoStates_InvokeCreateVehicleForTest(world, vtCargo, fac1.data(), 0, &Phase4_MockCreateVehicle);
    TEST_CHECK(!TwoStates_GetSpaceMilestoneForTest(1, "dlc5/vehicles/cargo_progress.ini", &b1, &o1, &r1));

    // Factory CreateVehicle (factoryBuilt == 1) on fac2 (State 2) sets built ONLY in State 2
    std::vector<BYTE> fac2(BUILDING_STRUCT_BYTES, 0);
    *(float*)(fac2.data() + OBJ_POS_OFFSET) = 350.0f; // State 2
    std::vector<BYTE> cargo2(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(cargo2.data() + VEH_ID_OFFSET) = 6202u;
    *(BYTE**)(cargo2.data() + VEH_TYPE_PTR_OFFSET) = vtCargo;
    g_p4SpawnedVehPtr = cargo2.data();
    TwoStates_InvokeCreateVehicleForTest(world, vtCargo, fac2.data(), 1, &Phase4_MockCreateVehicle);
    int b2 = -1, o2 = -1, r2 = -1;
    TEST_CHECK(TwoStates_GetSpaceMilestoneForTest(2, "MEDIA_SOVIET/DLC5/VEHICLES/CARGO_PROGRESS.INI", &b2, &o2, &r2));
    TEST_CHECK(b2 == 1 && o2 == 0 && r2 == 0);
    TEST_CHECK(!TwoStates_GetSpaceMilestoneForTest(1, "dlc5/vehicles/cargo_progress.ini", &b1, &o1, &r1));

    // 2. Orbit & Reentry steps isolate +0x9CE8 / +0x9CEC strictly to owner's slice and preserve previous mount;
    //    furthermore, State 2 launching the SAME vtSoyuz after State 1 ALREADY reached orbit==1 still records orbit==1 in State 2!
    g_p4OrbitRewardRub = 0.0;
    g_p4OrbitRewardUsd = 0.0;
    g_p4OrbitStatUsd = 0.0f;
    g_p4OrbitStatRub = 0.0f;
    g_p4OrbitCreateNewOrbit = false;
    TwoStates_InvokeSpaceOrbitStepForTest(newRocket.data(), &Phase4_MockOrbitStep);
    TwoStates_InvokeSpaceReentryStepForTest(cargo2.data(), &Phase4_MockReentryStep);
    TEST_CHECK(TwoStates_GetSpaceMilestoneForTest(1, "dlc5/vehicles/rocket_soyuz.ini", &b1, &o1, &r1));
    TEST_CHECK(b1 == 1 && o1 == 1 && r1 == 0);
    TEST_CHECK(TwoStates_GetSpaceMilestoneForTest(2, "dlc5/vehicles/cargo_progress.ini", &b2, &o2, &r2));
    TEST_CHECK(b2 == 1 && o2 == 0 && r2 == 1);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 1, 0) == 1);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 2, 0) == 0);
    TEST_CHECK(TwoStates_GetSpaceMilestoneMountStateForTest() == 1);

    // Same vtSoyuz for State 2 right after State 1's mount: must detect 0 -> 1 cleanly!
    std::vector<BYTE> s2Soyuz(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(s2Soyuz.data() + VEH_ID_OFFSET) = 6203u;
    *(BYTE**)(s2Soyuz.data() + VEH_TYPE_PTR_OFFSET) = vtSoyuz;
    TwoStates_RegisterVehicleOwner(6203, 2);
    TwoStates_InvokeSpaceOrbitStepForTest(s2Soyuz.data(), &Phase4_MockOrbitStep);
    TEST_CHECK(TwoStates_GetSpaceMilestoneForTest(2, "dlc5/vehicles/rocket_soyuz.ini", &b2, &o2, &r2));
    TEST_CHECK(o2 == 1);
    TEST_CHECK(TwoStates_GetSpaceMilestoneForTest(1, "dlc5/vehicles/rocket_soyuz.ini", &b1, &o1, &r1));
    TEST_CHECK(b1 == 1 && o1 == 1);

    // 3. Space cargo unlocks (WORLD+0x11BA8..0x11BA9) remain isolated per state
    TwoStates_BeginCommand(1);
    world[WORLD_SPACE_CARGO_WEST_UNLOCK_OFF] = 1;
    world[WORLD_SPACE_CARGO_EAST_UNLOCK_OFF] = 0;
    TwoStates_EndCommand(1);
    TwoStates_BeginCommand(2);
    TEST_CHECK(world[WORLD_SPACE_CARGO_WEST_UNLOCK_OFF] == 0);
    world[WORLD_SPACE_CARGO_EAST_UNLOCK_OFF] = 1;
    TwoStates_EndCommand(2);
    TEST_CHECK(world[WORLD_SPACE_CARGO_WEST_UNLOCK_OFF] == 1);
    TEST_CHECK(world[WORLD_SPACE_CARGO_EAST_UNLOCK_OFF] == 0);

    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Phase4_OrbitPayoutAndPopupSuppression()
{
    Phase4_InitTwoStates(true); // Host = State 1 local
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> vtypes(1u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    strcpy_s((char*)(vtypes.data() + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "dlc5/vehicles/sat_comm.ini");
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET) = vtypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = vtypes.data() + vtypes.size();

    std::vector<BYTE> craft2(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(craft2.data() + VEH_ID_OFFSET) = 6302u;
    *(BYTE**)(craft2.data() + VEH_TYPE_PTR_OFFSET) = vtypes.data();
    TwoStates_RegisterVehicleOwner(6302, 2);

    std::vector<BYTE> craft1(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(craft1.data() + VEH_ID_OFFSET) = 6301u;
    *(BYTE**)(craft1.data() + VEH_TYPE_PTR_OFFSET) = vtypes.data();
    TwoStates_RegisterVehicleOwner(6301, 1);

    std::vector<BYTE*> vehs = { craft2.data(), craft1.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehs);

    // State 2 orbit commercial payout on Host (local == 1): USD/RUB + STAT+0x190/+0x194 attributed to State 2, popup 0x27 suppressed
    g_p4OrbitRewardRub = 8000.0;
    g_p4OrbitRewardUsd = 12000.0;
    g_p4OrbitStatUsd = 12000.0f;
    g_p4OrbitStatRub = 8000.0f;
    g_p4OrbitCreateNewOrbit = false;
    g_p4OrbitSeenPopupAllowed = -1;

    TwoStates_InvokeSpaceOrbitStepForTest(craft2.data(), &Phase4_MockOrbitStep);
    TEST_CHECK(g_p4OrbitSeenPopupAllowed == 0); // suppressed for local State 1!
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), 1000000.0, 1e-3);
    TEST_CHECK_NEAR(TwoStates_GetDollars(1), 500000.0, 1e-3);
    TEST_CHECK_NEAR(TwoStates_GetRubles(2), 1008000.0, 1e-3);
    TEST_CHECK_NEAR(TwoStates_GetDollars(2), 512000.0, 1e-3);
    float s1Vec[4] = {}, s2Vec[4] = {};
    TwoStates_GetStateEconFloat4ForTest(1, false, s1Vec);
    TwoStates_GetStateEconFloat4ForTest(2, false, s2Vec);
    TEST_CHECK_NEAR(s1Vec[2], 0.0f, 1e-2f);
    TEST_CHECK_NEAR(s2Vec[2], 12000.0f, 1e-2f);
    TEST_CHECK_NEAR(s2Vec[3], 8000.0f, 1e-2f);

    // State 1 orbit commercial payout on Host (local == 1): popup 0x27 ALLOWED (returns non-zero)
    g_p4OrbitSeenPopupAllowed = 0;
    TwoStates_InvokeSpaceOrbitStepForTest(craft1.data(), &Phase4_MockOrbitStep);
    TEST_CHECK(g_p4OrbitSeenPopupAllowed != 0);
    TEST_CHECK_NEAR(TwoStates_GetDollars(1), 512000.0, 1e-3);
    TEST_CHECK(TwoStates_GetSpaceActiveOwner() == 0);

    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Phase4_OrbitOwnershipAndCrashSiteGuards()
{
    Phase4_InitTwoStates(true); // State 1 local
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> orbits(2u * ORBIT_SLOT_STRIDE, 0);
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET) = orbits.data();
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8) = orbits.data() + orbits.size();

    std::vector<BYTE> vtypes(1u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    strcpy_s((char*)(vtypes.data() + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "dlc5/vehicles/sat.ini");
    vtypes[VEH_TYPE_ROCKET_FLAG_OFFSET] = 1;
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET) = vtypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = vtypes.data() + vtypes.size();

    // State 2 launches and creates orbit index 2 via H_SpaceVehOrbitStep
    std::vector<BYTE> c2(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(c2.data() + VEH_ID_OFFSET) = 6402u;
    *(BYTE**)(c2.data() + VEH_TYPE_PTR_OFFSET) = vtypes.data();
    TwoStates_RegisterVehicleOwner(6402, 2);

    const int initOwners[2] = { 1, 1 };
    TwoStates_SetOrbitOwnersForTest(initOwners, 2);
    g_p4OrbitRewardRub = g_p4OrbitRewardUsd = 0.0;
    g_p4OrbitStatUsd = g_p4OrbitStatRub = 0.0f;
    g_p4OrbitCreateNewOrbit = true;
    TwoStates_InvokeSpaceOrbitStepForTest(c2.data(), &Phase4_MockOrbitStep);
    g_p4OrbitCreateNewOrbit = false;
    TEST_CHECK(TwoStates_GetOrbitOwnerCountForTest() == 3u);
    TEST_CHECK(TwoStates_GetOrbitOwner(0) == 1);
    TEST_CHECK(TwoStates_GetOrbitOwner(1) == 1);
    TEST_CHECK(TwoStates_GetOrbitOwner(2) == 2);

    // Negative orbitIdx in H_RemoveOrbit MUST short-circuit safely before origFn (js prologue guard)
    g_p4RemoveOrbitCalls = 0;
    TwoStates_InvokeRemoveOrbitForTest(world, -1, &Phase4_MockRemoveOrbit);
    TEST_CHECK(g_p4RemoveOrbitCalls == 0);
    TEST_CHECK(TwoStates_GetOrbitOwnerCountForTest() == 3u);

    // Valid removal of orbitIdx 1 shifts State 2's orbit down from index 2 -> index 1
    TwoStates_InvokeRemoveOrbitForTest(world, 1, &Phase4_MockRemoveOrbit);
    TEST_CHECK(g_p4RemoveOrbitCalls == 1 && g_p4LastRemovedOrbitIdx == 1);
    TEST_CHECK(TwoStates_GetOrbitOwnerCountForTest() == 2u);
    TEST_CHECK(TwoStates_GetOrbitOwner(0) == 1);
    TEST_CHECK(TwoStates_GetOrbitOwner(1) == 2);

    // Launch Pad ownership & catch_orbit ownership guards
    std::vector<BYTE> padType(0x400u, 0);
    *(int32_t*)(padType.data() + BLD_TYPE_CAT_OFF) = (int32_t)BLD_CAT_SPACE_LAUNCH_PAD;
    *(int32_t*)(padType.data() + BLD_TYPE_SUBTYPE_OFF) = (int32_t)BLD_SUBTYPE_SPACE_LAUNCH_PAD_SMALL;
    std::vector<BYTE> pad1(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> pad2(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(pad1.data() + BLD_TYPE_OFFSET) = padType.data();
    *(float*)(pad1.data() + OBJ_POS_OFFSET) = -300.0f; // State 1
    *(BYTE**)(pad2.data() + BLD_TYPE_OFFSET) = padType.data();
    *(float*)(pad2.data() + OBJ_POS_OFFSET) = +300.0f; // State 2

    std::vector<BYTE> rocket1(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(rocket1.data() + VEH_ID_OFFSET) = 6401u;
    *(BYTE**)(rocket1.data() + VEH_TYPE_PTR_OFFSET) = vtypes.data();
    *(U64*)(rocket1.data() + VEH_CUR_BLD_OFFSET) = (U64)(uintptr_t)pad2.data();
    *(int32_t*)(rocket1.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    std::vector<BYTE*> guardVehs = { rocket1.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, guardVehs);
    TwoStates_RegisterVehicleOwner(6401, 1);

    U64 catchForeignOrbit[7] = { (U64)(uintptr_t)rocket1.data(), 1u, 0, 0, 0, 0, 0 };
    U64 catchOwnOrbit[7] = { (U64)(uintptr_t)rocket1.data(), 0u, 0, 0, 0, 0, 0 };
    // Rocket1 on foreign Pad2 -> blocked even for own orbit
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_SPACE_LAUNCH_CATCH_ORBIT_RVA, catchOwnOrbit));
    // Rocket1 on own Pad1, catching foreign orbit 1 -> blocked
    *(U64*)(rocket1.data() + VEH_CUR_BLD_OFFSET) = (U64)(uintptr_t)pad1.data();
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_SPACE_LAUNCH_CATCH_ORBIT_RVA, catchForeignOrbit));
    // Rocket1 on own Pad1, catching own orbit 0 -> allowed!
    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_SPACE_LAUNCH_CATCH_ORBIT_RVA, catchOwnOrbit));

    // Mid-orbit vehicle with $SPACE_SHIP_REENTRY flag without g_vehicleOwners entry + positive X coord inherits State 1 via orbit[0],
    // docked child inherits State 1 via dockPartner, and cosmonaut citizen riding vehId==0 (+0x60) resolves State 1!
    std::vector<BYTE> reentryVt(WORLD_VEHICLE_TYPE_STRIDE, 0);
    reentryVt[VEH_TYPE_SPACE_REENTRY_FLAG_OFFSET] = 1;
    std::vector<BYTE> midOrbitVeh(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(midOrbitVeh.data() + VEH_ID_OFFSET) = 0u; // vehId == 0!
    *(BYTE**)(midOrbitVeh.data() + VEH_TYPE_PTR_OFFSET) = reentryVt.data();
    *(float*)(midOrbitVeh.data() + VEH_POS_OFFSET) = +450.0f; // State 2 X-coord
    *(int32_t*)(midOrbitVeh.data() + VEH_ORBIT_INDEX_OFFSET) = 0; // State 1 orbit
    std::vector<BYTE> childVeh(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(childVeh.data() + VEH_ID_OFFSET) = 6499u;
    *(float*)(childVeh.data() + VEH_POS_OFFSET) = +450.0f;
    *(int32_t*)(childVeh.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(BYTE**)(childVeh.data() + VEH_SPACE_DOCK_PARTNER_OFFSET) = midOrbitVeh.data();

    std::vector<BYTE> cosmonaut(0x800u, 0);
    *(float*)(cosmonaut.data() + CIT_POS_OFFSET) = +450.0f;
    *(BYTE**)(cosmonaut.data() + CIT_RIDING_VEHICLE_PTR_OFF) = midOrbitVeh.data();

    TEST_CHECK(TwoStates_GetVehicleOwner(0, midOrbitVeh.data()) == 1);
    TEST_CHECK(TwoStates_GetVehicleOwner(6499, childVeh.data()) == 1);
    TEST_CHECK(TwoStates_ResolveCitizenOwnerForTest(cosmonaut.data()) == 1);

    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Phase4_MissionControlHudAndBorderContracts()
{
    Phase4_InitTwoStates(true); // State 1 local
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // Setup buildings (pad1 [S1], mc1 [S1 built], mc2 [S2 built]) + vehicles (s1Veh, s2Veh) + 2 orbits
    std::vector<BYTE> mcType(0x400u, 0);
    *(uint32_t*)(mcType.data() + BLD_TYPE_CAT_OFF) = BLD_CAT_MISSION_CONTROL;
    *(uint32_t*)(mcType.data() + BLD_TYPE_SUBTYPE_OFF) = BLD_SUBTYPE_MISSION_CONTROL;

    std::vector<BYTE> pad1(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> mc1(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> mc2(BUILDING_STRUCT_BYTES, 0);
    *(float*)(pad1.data() + OBJ_POS_OFFSET) = -200.0f;
    *(float*)(mc1.data() + OBJ_POS_OFFSET) = -300.0f;
    *(BYTE**)(mc1.data() + BLD_TYPE_OFFSET) = mcType.data();
    *(float*)(mc1.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *(float*)(mc2.data() + OBJ_POS_OFFSET) = +300.0f;
    *(BYTE**)(mc2.data() + BLD_TYPE_OFFSET) = mcType.data();
    *(float*)(mc2.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    std::vector<BYTE*> bldVec = { pad1.data(), mc1.data(), mc2.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    std::vector<BYTE> v1(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> v2(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(v1.data() + VEH_ID_OFFSET) = 6501u;
    *(unsigned*)(v2.data() + VEH_ID_OFFSET) = 6502u;
    TwoStates_RegisterVehicleOwner(6501, 1);
    TwoStates_RegisterVehicleOwner(6502, 2);
    std::vector<BYTE*> vehVec = { v1.data(), v2.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehVec);

    std::vector<BYTE> orbits(2u * ORBIT_SLOT_STRIDE, 0);
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET) = orbits.data();
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8) = orbits.data() + orbits.size();

    // 1. H_MissionControlWindow filters BLD & VEH to State 1, leaves ALL orbits visible, and restores vectors
    BYTE dummyWin[64] = {};
    g_p4McWinCalls = 0;
    TwoStates_InvokeMissionControlWinForTest(world, dummyWin, &Phase4_MockMissionControlWin);
    TEST_CHECK(g_p4McWinCalls == 1);
    TEST_CHECK(g_p4McSeenBlds == 2); // pad1 + mc1 only
    TEST_CHECK(g_p4McSeenVehs == 1); // v1 only
    TEST_CHECK(g_p4McSeenOrbits == 2u); // ALL orbits remain visible
    BYTE* const* postBb = *(BYTE* const**)(world + WORLD_BUILDINGS_OFFSET);
    BYTE* const* postBe = *(BYTE* const**)(world + WORLD_BUILDINGS_OFFSET + 8);
    BYTE* const* postVb = *(BYTE* const**)(world + WORLD_VEHICLES_OFFSET);
    BYTE* const* postVe = *(BYTE* const**)(world + WORLD_VEHICLES_OFFSET + 8);
    TEST_CHECK((postBe - postBb) == 3);
    TEST_CHECK((postVe - postVb) == 2);

    // 2. H_TopBarHudDraw swaps foreign WORLD+0x11BB0 (mc2) -> local mc1 during draw and restores afterwards
    *(BYTE**)(world + WORLD_MISSION_CONTROL_BLD_PTR_OFF) = mc2.data();
    g_p4TopBarCalls = 0;
    g_p4TopBarSeenMcPtr = nullptr;
    TwoStates_InvokeTopBarHudDrawForTest(world, &Phase4_MockTopBarHudDraw);
    TEST_CHECK(g_p4TopBarCalls == 1);
    TEST_CHECK(g_p4TopBarSeenMcPtr == mc1.data());
    TEST_CHECK(*(BYTE**)(world + WORLD_MISSION_CONTROL_BLD_PTR_OFF) == mc2.data());

    // 3. H_SpawnSpaceCargoAtBorder applies UNION max(s1, s2) research progress during 0x314A60 & restores
    std::vector<BYTE> resVec(2u * RESEARCH_ITEM_STRIDE, 0);
    *(float*)(resVec.data() + 0u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET) = 1.0f;
    *(float*)(resVec.data() + 1u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.25f;
    *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET) = resVec.data();
    *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET + 8) = resVec.data() + resVec.size();
    TwoStates_BeginCommand(2);
    *(float*)(resVec.data() + 0u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.4f;
    *(float*)(resVec.data() + 1u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET) = 1.0f;
    TwoStates_EndCommand(2);

    g_p4BorderCargoCalls = 0;
    g_p4BorderSeenProg0 = g_p4BorderSeenProg1 = 0.0f;
    TwoStates_InvokeSpawnSpaceCargoForTest(world, &Phase4_MockSpawnBorderCargo);
    TEST_CHECK(g_p4BorderCargoCalls == 1);
    TEST_CHECK_NEAR(g_p4BorderSeenProg0, 1.0f, 1e-4f); // State 1 max
    TEST_CHECK_NEAR(g_p4BorderSeenProg1, 1.0f, 1e-4f); // State 2 max
    TEST_CHECK_NEAR(*(float*)(resVec.data() + 0u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET), 1.0f, 1e-4f);
    TEST_CHECK_NEAR(*(float*)(resVec.data() + 1u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET), 0.25f, 1e-4f);

    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Phase4_StateHashPersistenceAndSpIsolation()
{
    Phase4_InitTwoStates(true);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    *(float*)(bld.data() + OBJ_POS_OFFSET) = -100.0f;
    std::vector<BYTE*> bldVec = { bld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    std::vector<BYTE> vtypes(2u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    strcpy_s((char*)(vtypes.data() + 0u * WORLD_VEHICLE_TYPE_STRIDE + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "dlc5/vehicles/rocket_soyuz.ini");
    strcpy_s((char*)(vtypes.data() + 1u * WORLD_VEHICLE_TYPE_STRIDE + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "dlc5/vehicles/cargo_progress.ini");
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET) = vtypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = vtypes.data() + vtypes.size();

    std::vector<BYTE> resVec(2u * RESEARCH_ITEM_STRIDE, 0);
    *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET) = resVec.data();
    *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET + 8) = resVec.data() + resVec.size();

    std::vector<BYTE> orbits(2u * ORBIT_SLOT_STRIDE, 0);
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET) = orbits.data();
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8) = orbits.data() + orbits.size();

    const int ownersInit[2] = { 1, 2 };
    TwoStates_SetOrbitOwnersForTest(ownersInit, 2);
    TwoStates_SetSpaceMilestoneForTest(1, "media_soviet/dlc5/vehicles/rocket_soyuz.ini", 3, 1, 0);
    TwoStates_SetSpaceMilestoneForTest(2, "dlc5/vehicles/cargo_progress.ini", 2, 2, 1);

    // StateHash detects any per-state milestone or orbit owner asymmetry
    StateSummary sumA = {};
    TEST_CHECK(StateHash_Compute(&sumA));
    TwoStates_SetSpaceMilestoneForTest(2, "dlc5/vehicles/cargo_progress.ini", 2, 2, 2);
    StateSummary sumB = {};
    TEST_CHECK(StateHash_Compute(&sumB));
    TEST_CHECK(sumA.hashSpace != sumB.hashSpace);
    const int ownersFlipped[2] = { 2, 1 };
    TwoStates_SetOrbitOwnersForTest(ownersFlipped, 2);
    StateSummary sumC = {};
    TEST_CHECK(StateHash_Compute(&sumC));
    TEST_CHECK(sumB.hashSpace != sumC.hashSpace);

    // Order-independent hash parity when Mixed-DLC case/slashes differ across Host vs Client
    unsigned long long h1 = 0x123456789ABCDEF0ULL, h2 = 0x123456789ABCDEF0ULL;
    TEST_CHECK(TwoStates_HashSpaceMilestones(&h1));
    TwoStates_ResetSpaceForTest();
    TwoStates_SetOrbitOwnersForTest(ownersFlipped, 2);
    TwoStates_SetSpaceMilestoneForTest(2, "MEDIA_SOVIET\\DLC5\\VEHICLES\\CARGO_PROGRESS.INI", 2, 2, 2);
    TwoStates_SetSpaceMilestoneForTest(1, "dlc5\\vehicles\\rocket_soyuz.ini", 3, 1, 0);
    TEST_CHECK(TwoStates_HashSpaceMilestones(&h2));
    TEST_CHECK(h1 == h2);

    // republicmp_coop.ini round-trip serialization + reload parity (for both states' cargo unlocks, milestones, and orbit_owners)
    TwoStates_BeginCommand(1);
    world[WORLD_SPACE_CARGO_WEST_UNLOCK_OFF] = 1;
    world[WORLD_SPACE_CARGO_EAST_UNLOCK_OFF] = 0;
    TwoStates_EndCommand(1);
    TwoStates_BeginCommand(2);
    world[WORLD_SPACE_CARGO_WEST_UNLOCK_OFF] = 0;
    world[WORLD_SPACE_CARGO_EAST_UNLOCK_OFF] = 1;
    TwoStates_EndCommand(2);

    std::filesystem::path coopDir = std::filesystem::path(g_mockBaseDir) / "phase4_coop_save";
    std::error_code ec;
    std::filesystem::create_directories(coopDir, ec);
    TEST_CHECK(TwoStates_WriteSaveMetaToDir(coopDir.string().c_str()));

    TwoStates_ResetSpaceForTest();
    TEST_CHECK(TwoStates_GetOrbitOwnerCountForTest() == 0u);
    TEST_CHECK(TwoStates_ReadSaveMetaFromDir(coopDir.string().c_str(), true));
    TEST_CHECK(TwoStates_GetOrbitOwnerCountForTest() == 2u);
    TEST_CHECK(TwoStates_GetOrbitOwner(0) == 2 && TwoStates_GetOrbitOwner(1) == 1);
    int rb = 0, ro = 0, rr = 0;
    TEST_CHECK(TwoStates_GetSpaceMilestoneForTest(1, "dlc5/vehicles/rocket_soyuz.ini", &rb, &ro, &rr));
    TEST_CHECK(rb == 3 && ro == 1 && rr == 0);
    TEST_CHECK(TwoStates_GetSpaceMilestoneForTest(2, "dlc5/vehicles/cargo_progress.ini", &rb, &ro, &rr));
    TEST_CHECK(rb == 2 && ro == 2 && rr == 2);
    TEST_CHECK(world[WORLD_SPACE_CARGO_WEST_UNLOCK_OFF] == 1 && world[WORLD_SPACE_CARGO_EAST_UNLOCK_OFF] == 0);
    TwoStates_BeginCommand(2);
    TEST_CHECK(world[WORLD_SPACE_CARGO_WEST_UNLOCK_OFF] == 0 && world[WORLD_SPACE_CARGO_EAST_UNLOCK_OFF] == 1);
    TwoStates_EndCommand(2);

    // Legacy meta upgrade without orbit_owners infers orbit owners from orbiting vehicles in WORLD_VEHICLES
    std::vector<BYTE> orbVeh(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(orbVeh.data() + VEH_ID_OFFSET) = 6602u;
    *(int32_t*)(orbVeh.data() + VEH_ORBIT_INDEX_OFFSET) = 1;
    std::vector<BYTE*> orbVehVec = { orbVeh.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, orbVehVec);
    TwoStates_RegisterVehicleOwner(6602, 2);
    TwoStates_SetOrbitOwnersForTest(nullptr, 0);
    TEST_CHECK(TwoStates_WriteSaveMetaToDir(coopDir.string().c_str()));
    TEST_CHECK(TwoStates_ReadSaveMetaFromDir(coopDir.string().c_str(), true));
    TEST_CHECK(TwoStates_GetOrbitOwnerCountForTest() == 2u);
    TEST_CHECK(TwoStates_GetOrbitOwner(1) == 2);
    std::filesystem::remove_all(coopDir, ec);

    // Single-Player isolation after TwoStates_OnSessionEnded()
    TwoStates_OnSessionEnded();
    TEST_CHECK(!TwoStates_IsActive());
    TEST_CHECK(TwoStates_GetOrbitOwnerCountForTest() == 0u);
    g_p4RemoveOrbitCalls = g_p4TopBarCalls = 0;
    TwoStates_InvokeRemoveOrbitForTest(world, 0, &Phase4_MockRemoveOrbit);
    TwoStates_InvokeTopBarHudDrawForTest(world, &Phase4_MockTopBarHudDraw);
    TEST_CHECK(g_p4RemoveOrbitCalls == 1 && g_p4TopBarCalls == 1);
    TEST_CHECK(Commands_OnCreatePopupWindow((long long)(uintptr_t)world, 4, 0, 4, 0,
                                            WINDOW_POPUP_TYPE_SPACE_PAYOUT, 0, 0, 0) != 0);

    ResetMockWorldMemory();
    return true;
}

static BYTE* g_p4McCaptureRocket = nullptr;
static BYTE  g_p4McCapturedLaunchMsg[256] = {};
static size_t g_p4McCapturedLaunchSize = 0;
static bool  g_p4McCaptureOk = false;
static float g_p4BorderSeenProg120 = 0.0f;
static float g_p4BorderSeenProg121 = 0.0f;
static BYTE* g_p4OrbitMockRemoveTarget = nullptr;

static void __fastcall Phase4_MockMcCaptureLaunch(BYTE*, BYTE*)
{
    g_p4McCapturedLaunchSize = 0;
    U64 launchArgs[7] = { (U64)(uintptr_t)g_p4McCaptureRocket, (U64)(unsigned)-1, 0, 0, 0, 0, 0 };
    g_p4McCaptureOk = GameCalls_CaptureMsgForTest(
        SITE_SPACE_LAUNCH_NEW_ORBIT_RVA, launchArgs,
        g_p4McCapturedLaunchMsg, sizeof(g_p4McCapturedLaunchMsg), &g_p4McCapturedLaunchSize);
}

static void __fastcall Phase4_MockLaunchPushesOrbitAndClearsOwners(U64 veh, int)
{
    ++g_p3LaunchCalls;
    // Vanilla 0x698720 resets home/depot fields (+0x4F0/+0x4F8) on launch
    *(U64*)(veh + VEH_HOME_OFFSET) = 0;
    *(U64*)(veh + VEH_DEPOT_OFFSET) = 0;
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    static std::vector<BYTE> s_p4LaunchOrbitBacking;
    BYTE* orbB = *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET);
    BYTE* orbE = *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8);
    size_t oldBytes = (orbB && orbE >= orbB) ? (size_t)(orbE - orbB) : 0u;
    s_p4LaunchOrbitBacking.assign(oldBytes + ORBIT_SLOT_STRIDE, 0);
    if (oldBytes > 0) memcpy(s_p4LaunchOrbitBacking.data(), orbB, oldBytes);
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET) = s_p4LaunchOrbitBacking.data();
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8) = s_p4LaunchOrbitBacking.data() + s_p4LaunchOrbitBacking.size();
}

static void __fastcall Phase4_MockOrbitStepRemoveAndPush(BYTE*)
{
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    // Simulate 0x695AC0 removing orbit 0 AND pushing a new orbit in the same call (net count delta == 0)
    TwoStates_InvokeRemoveOrbitForTest(world, 0, &Phase4_MockRemoveOrbit);
    static std::vector<BYTE> s_p4RepushBacking;
    BYTE* orbB = *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET);
    BYTE* orbE = *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8);
    size_t oldBytes = (orbB && orbE >= orbB) ? (size_t)(orbE - orbB) : 0u;
    s_p4RepushBacking.assign(oldBytes + ORBIT_SLOT_STRIDE, 0);
    if (oldBytes > 0) memcpy(s_p4RepushBacking.data(), orbB, oldBytes);
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET) = s_p4RepushBacking.data();
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8) = s_p4RepushBacking.data() + s_p4RepushBacking.size();
    (void)g_p4OrbitMockRemoveTarget;
}

static void __fastcall Phase4_MockSpawnBorder135(BYTE* world)
{
    ++g_p4BorderCargoCalls;
    BYTE* resB = *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET);
    BYTE* resE = *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET + 8);
    if (resB && resE >= resB + 122u * RESEARCH_ITEM_STRIDE) {
        g_p4BorderSeenProg120 = *(const float*)(resB + 120u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET);
        g_p4BorderSeenProg121 = *(const float*)(resB + 121u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET);
    }
}

static bool SubTest_Phase4_ReviewRegressions()
{
    // 1. [P0-1] Launch captured INSIDE H_MissionControlWindow with preceding foreign vehicles resolves true WORLD index
    Phase4_InitTwoStates(false); // Client (State 2 local)
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    WriteAbsJmp12(g_mockExeBuffer + FN_SPACE_LAUNCH_ROCKET_RVA, (void*)&Phase4_MockLaunchPushesOrbitAndClearsOwners);

    std::vector<BYTE> padType(0x400u, 0);
    *(int32_t*)(padType.data() + BLD_TYPE_CAT_OFF) = (int32_t)BLD_CAT_SPACE_LAUNCH_PAD;
    *(int32_t*)(padType.data() + BLD_TYPE_SUBTYPE_OFF) = (int32_t)BLD_SUBTYPE_SPACE_LAUNCH_PAD_SMALL;
    std::vector<BYTE> pad2(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> pad1(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(pad2.data() + BLD_TYPE_OFFSET) = padType.data();
    *(float*)(pad2.data() + OBJ_POS_OFFSET) = +320.0f; // State 2
    *(BYTE**)(pad1.data() + BLD_TYPE_OFFSET) = padType.data();
    *(float*)(pad1.data() + OBJ_POS_OFFSET) = -320.0f; // State 1

    std::vector<BYTE> s1VehA(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> s1VehB(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> s2Rocket(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(s1VehA.data() + VEH_ID_OFFSET) = 6701u;
    *(unsigned*)(s1VehB.data() + VEH_ID_OFFSET) = 6702u;
    *(unsigned*)(s2Rocket.data() + VEH_ID_OFFSET) = 6703u;
    *(float*)(s2Rocket.data() + VEH_POS_OFFSET) = +320.0f;
    *(U64*)(s2Rocket.data() + VEH_HOME_OFFSET) = (U64)(uintptr_t)pad2.data();
    *(U64*)(s2Rocket.data() + VEH_CUR_BLD_OFFSET) = (U64)(uintptr_t)pad2.data();
    *(int32_t*)(s2Rocket.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(s2Rocket.data() + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 0;

    std::vector<BYTE*> blds = { pad1.data(), pad2.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, blds);
    std::vector<BYTE*> vehs = { s1VehA.data(), s1VehB.data(), s2Rocket.data() }; // s2Rocket is at real index 2, filtered index 0!
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehs);
    TwoStates_RegisterVehicleOwner(6701, 1);
    TwoStates_RegisterVehicleOwner(6702, 1);
    TwoStates_RegisterVehicleOwner(6703, 2);

    BYTE dummyWin[64] = {};
    g_p4McCaptureRocket = s2Rocket.data();
    g_p4McCaptureOk = false;
    TwoStates_InvokeMissionControlWinForTest(world, dummyWin, &Phase4_MockMcCaptureLaunch);
    TEST_CHECK(g_p4McCaptureOk);

    g_p3LaunchCalls = 0;
    TwoStates_BeginCommand(2);
    TEST_CHECK(GameCalls_ApplyCommand(g_p4McCapturedLaunchMsg, g_p4McCapturedLaunchSize));
    TwoStates_EndCommand(2);
    TEST_CHECK(g_p3LaunchCalls == 1);
    TEST_CHECK(TwoStates_GetOrbitOwnerCountForTest() == 1u && TwoStates_GetOrbitOwner(0) == 2);
    // Replay Launch blocks foreign Launch Pad (s2Rocket moved to pad1 under cmdOwner 2)
    *(U64*)(s2Rocket.data() + VEH_CUR_BLD_OFFSET) = (U64)(uintptr_t)pad1.data();
    TwoStates_BeginCommand(2);
    TEST_CHECK(GameCalls_ApplyCommand(g_p4McCapturedLaunchMsg, g_p4McCapturedLaunchSize));
    TwoStates_EndCommand(2);
    TEST_CHECK(g_p3LaunchCalls == 1);

    // 2. [P0-3] Simultaneous RemoveOrbit + PushOrbit inside one H_SpaceVehOrbitStep attributes the pushed orbit cleanly
    std::vector<BYTE> orbInit(2u * ORBIT_SLOT_STRIDE, 0);
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET) = orbInit.data();
    *(BYTE**)(world + WORLD_ORBITS_VEC_OFFSET + 8) = orbInit.data() + orbInit.size();
    const int orbOwnersInit[2] = { 1, 1 };
    TwoStates_SetOrbitOwnersForTest(orbOwnersInit, 2);
    TwoStates_InvokeSpaceOrbitStepForTest(s2Rocket.data(), &Phase4_MockOrbitStepRemoveAndPush);
    TEST_CHECK(TwoStates_GetOrbitOwnerCountForTest() == 2u);
    TEST_CHECK(TwoStates_GetOrbitOwner(0) == 1 && TwoStates_GetOrbitOwner(1) == 2);

    // 3. [P0-2], [P1-1], [P1-2], [P1-6]: Space milestone mounts in ResearchDailyUpdate/BldUnivStep,
    //    135-tech #120/#121 union in H_SpawnSpaceCargoAtBorder, Mixed-DLC key preservation, and cargo unlock hashing
    std::vector<BYTE> vtypes(1u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    strcpy_s((char*)(vtypes.data() + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "dlc5/vehicles/rocket_soyuz.ini");
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET) = vtypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = vtypes.data() + vtypes.size();

    std::vector<BYTE> res135(135u * RESEARCH_ITEM_STRIDE, 0);
    *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET) = res135.data();
    *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET + 8) = res135.data() + res135.size();
    TwoStates_BeginCommand(2);
    for (int i = 0; i < 80; ++i) {
        *(float*)(res135.data() + (size_t)i * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET) = 1.0f;
    }
    *(float*)(res135.data() + 120u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET) = 1.0f;
    *(float*)(res135.data() + 121u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET) = 1.0f;
    TwoStates_EndCommand(2);

    g_p4BorderCargoCalls = 0;
    g_p4BorderSeenProg120 = g_p4BorderSeenProg121 = 0.0f;
    TwoStates_InvokeSpawnSpaceCargoForTest(world, &Phase4_MockSpawnBorder135);
    TEST_CHECK(g_p4BorderCargoCalls == 1);
    TEST_CHECK_NEAR(g_p4BorderSeenProg120, 1.0f, 1e-4f);
    TEST_CHECK_NEAR(g_p4BorderSeenProg121, 1.0f, 1e-4f);

    TwoStates_SetSpaceMilestoneForTest(1, "dlc5/vehicles/uninstalled_dlc_craft.ini", 2, 1, 1);
    std::vector<BYTE> univ2(BUILDING_STRUCT_BYTES, 0);
    *(float*)(univ2.data() + OBJ_POS_OFFSET) = +350.0f;
    TwoStates_BldUnivStepForTest(world, univ2.data());
    TwoStates_ResearchDailyUpdateForTest(world);
    TEST_CHECK(TwoStates_GetSpaceMilestoneMountStateForTest() == 2);

    std::vector<BYTE> s1Soyuz(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(s1Soyuz.data() + VEH_ID_OFFSET) = 6799u;
    *(BYTE**)(s1Soyuz.data() + VEH_TYPE_PTR_OFFSET) = vtypes.data();
    g_p4SpawnedVehPtr = s1Soyuz.data();
    TwoStates_InvokeProdLineStepForTest(world, pad1.data(), &Phase4_MockProdLineStep);
    int ub = 0, uo = 0, ur = 0;
    TEST_CHECK(TwoStates_GetSpaceMilestoneForTest(1, "dlc5/vehicles/uninstalled_dlc_craft.ini", &ub, &uo, &ur));
    TEST_CHECK(ub == 2 && uo == 1 && ur == 1); // Mixed-DLC absent key NOT wiped by CaptureWorldSpaceMilestonesToSlice!

    // [P1-6] spaceCargoUnlocks[2] mutates hashResearch in Two-States AND One-State modes
    StateSummary rHashBefore = {}, rHashAfter = {};
    TEST_CHECK(StateHash_Compute(&rHashBefore));
    TwoStates_BeginCommand(1);
    world[WORLD_SPACE_CARGO_WEST_UNLOCK_OFF] = 1;
    TwoStates_EndCommand(1);
    TEST_CHECK(StateHash_Compute(&rHashAfter));
    TEST_CHECK(rHashBefore.hashResearch != rHashAfter.hashResearch);

    TwoStates_OnSessionEnded();
    world[WORLD_SPACE_CARGO_WEST_UNLOCK_OFF] = 0;
    StateSummary spBefore = {}, spAfter = {};
    TEST_CHECK(StateHash_Compute(&spBefore));
    world[WORLD_SPACE_CARGO_WEST_UNLOCK_OFF] = 1;
    TEST_CHECK(StateHash_Compute(&spAfter));
    TEST_CHECK(spBefore.hashResearch != spAfter.hashResearch);

    ResetMockWorldMemory();
    return true;
}

bool Test_SpaceProgramPhase4_TwoStatesSpaceRace()
{
    return SubTest_Phase4_HardeningAndRvaRegressions() &&
           SubTest_Phase4_MilestonesAndResearchUnlockIsolation() &&
           SubTest_Phase4_OrbitPayoutAndPopupSuppression() &&
           SubTest_Phase4_OrbitOwnershipAndCrashSiteGuards() &&
           SubTest_Phase4_MissionControlHudAndBorderContracts() &&
           SubTest_Phase4_StateHashPersistenceAndSpIsolation() &&
           SubTest_Phase4_ReviewRegressions();
}

// ---------------------------------------------------------------------------
// Test: V1818_ConflictDeterminismAndDesyncDumps
// ---------------------------------------------------------------------------

namespace {

struct V1818MockConflictItem {
    int kind;
    int wasEnabled;
    std::string file;
    std::string path;
};

const std::vector<V1818MockConflictItem>* g_v1818ConflictItems = nullptr;

int V1818MockConflict_Count()
{
    return g_v1818ConflictItems ? static_cast<int>(g_v1818ConflictItems->size()) : 0;
}

int V1818MockConflict_GetInfo(int index, int* kindOut, int* wasEnabledOut,
                              char* fileOut, int fileMax, char* fullPathOut, int pathMax)
{
    if (!g_v1818ConflictItems || index < 0 || static_cast<size_t>(index) >= g_v1818ConflictItems->size()) {
        return 0;
    }
    const auto& it = (*g_v1818ConflictItems)[static_cast<size_t>(index)];
    if (kindOut) *kindOut = it.kind;
    if (wasEnabledOut) *wasEnabledOut = it.wasEnabled;
    if (fileOut && fileMax > 0) strncpy_s(fileOut, static_cast<size_t>(fileMax), it.file.c_str(), _TRUNCATE);
    if (fullPathOut && pathMax > 0) strncpy_s(fullPathOut, static_cast<size_t>(pathMax), it.path.c_str(), _TRUNCATE);
    return 1;
}

const TsmConflictApi g_v1818MockConflictApi = {
    &V1818MockConflict_Count,
    &V1818MockConflict_GetInfo
};

const void* V1818MockHost_Consume(const char* name, unsigned version)
{
    if (name && strcmp(name, TSM_SERVICE_CONFLICTS) == 0 && version == TSM_CONFLICTS_VERSION) {
        return &g_v1818MockConflictApi;
    }
    return MockHost_Consume(name, version);
}

std::wstring V1818Utf8ToWide(const char* s)
{
    if (!s || !s[0]) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 0) return L"";
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, &out[0], n);
    if (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

std::string V1818WideToUtf8(const std::wstring& ws)
{
    if (ws.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, &out[0], n, nullptr, nullptr);
    if (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

bool V1818TouchDummyFile(const std::filesystem::path& p)
{
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    FILE* f = nullptr;
    if (_wfopen_s(&f, p.c_str(), L"wb") != 0 || !f) return false;
    const char stub[2] = { 'M', 'Z' };
    const size_t wr = fwrite(stub, 1, sizeof(stub), f);
    fclose(f);
    return wr == sizeof(stub);
}

struct V1818ScopedTempDir {
    std::filesystem::path root;
    V1818ScopedTempDir()
    {
        wchar_t buf[MAX_PATH] = {};
        _snwprintf_s(buf, _TRUNCATE, L"rmp_v1818_%lu_%llu",
                     static_cast<unsigned long>(GetCurrentProcessId()),
                     static_cast<unsigned long long>(GetTickCount64()));
        root = std::filesystem::temp_directory_path() / buf;
        std::error_code ec;
        std::filesystem::create_directories(root, ec);
    }
    ~V1818ScopedTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    V1818ScopedTempDir(const V1818ScopedTempDir&) = delete;
    V1818ScopedTempDir& operator=(const V1818ScopedTempDir&) = delete;
};

struct V1818LogCaptureGuard {
    static std::vector<std::string>* s_lines;
    std::vector<std::string> lines;

    static void Capture(const char* fmt, ...)
    {
        if (!s_lines || !fmt) return;
        char buf[2048] = {};
        va_list ap;
        va_start(ap, fmt);
        _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
        va_end(ap);
        s_lines->emplace_back(buf);
    }

    V1818LogCaptureGuard()
    {
        s_lines = &lines;
        g_mockHost.log = &Capture;
    }
    ~V1818LogCaptureGuard()
    {
        g_mockHost.log = &MockHost_Log;
        s_lines = nullptr;
    }
    V1818LogCaptureGuard(const V1818LogCaptureGuard&) = delete;
    V1818LogCaptureGuard& operator=(const V1818LogCaptureGuard&) = delete;

    std::string FindFirst(const char* substr) const
    {
        for (const auto& l : lines) {
            if (l.find(substr) != std::string::npos) return l;
        }
        return "";
    }
};
std::vector<std::string>* V1818LogCaptureGuard::s_lines = nullptr;

} // namespace

static bool SubTest_V1818_PluginConflictClassificationAndScan()
{
    struct ScopedConflictReset {
        ~ScopedConflictReset()
        {
            g_v1818ConflictItems = nullptr;
            PluginConflict_ResetForTest();
        }
    } conflictGuard;

    // 1. Classification matrix
    TEST_CHECK(PluginConflict_ClassifyFileName("multiplayer.dll") == TSM_CONFLICT_FOREIGN_MP);
    TEST_CHECK(PluginConflict_ClassifyFileName("MULTIPLAYER.DLL") == TSM_CONFLICT_FOREIGN_MP);
    TEST_CHECK(PluginConflict_ClassifyFileName("wrsr_mp.dll") == TSM_CONFLICT_FOREIGN_MP);
    TEST_CHECK(PluginConflict_ClassifyFileName("RepublicMP_old.dll") == TSM_CONFLICT_DUPLICATE_RMP);
    TEST_CHECK(PluginConflict_ClassifyFileName("RepublicMP (1).dll") == TSM_CONFLICT_DUPLICATE_RMP);

    static const char* const kAllowedDlls[] = {
        "RepublicMP.dll", "RepublicMP.dll.old", "foo.dll_bak",
        "accumulator.dll", "aging.dll", "buildings.dll", "cities.dll",
        "daynight.dll", "depletion.dll", "deposits.dll", "easystart.dll",
        "needs.dll", "resources.dll", "walking.dll"
    };
    for (const char* name : kAllowedDlls) {
        TEST_CHECK(PluginConflict_ClassifyFileName(name) == 0);
    }

    // ModSync blocked plugin ID filter
    static const char* const kBlockedIds[] = {
        "multiplayer", "MULTIPLAYER", "wrsr_mp", "coop", "RepublicMP_old", "RepublicMP (1)"
    };
    for (const char* id : kBlockedIds) {
        TEST_CHECK(PluginConflict_IsBlockedPluginId(id));
    }
    TEST_CHECK(!PluginConflict_IsBlockedPluginId("RepublicMP"));
    TEST_CHECK(!PluginConflict_IsBlockedPluginId("depletion"));
    TEST_CHECK(!PluginConflict_IsBlockedPluginId("cities"));
    TEST_CHECK(!PluginConflict_IsBlockedPluginId("walking"));

    // 2. Temp-dir + mock TsmConflictApi dedup, WarningBlocked -> CriticalLoaded upgrade, Cyrillic UTF-8 path
    V1818ScopedTempDir tmp;
    const std::filesystem::path cyrDir = tmp.root / V1818Utf8ToWide("\xD0\x9F\xD1\x80\xD0\xB8\xD0\xBC\xD0\xB5\xD1\x80");
    const std::filesystem::path pluginDir = cyrDir / L"plugins";
    const std::filesystem::path mpDll = pluginDir / L"multiplayer.dll";
    TEST_CHECK(V1818TouchDummyFile(mpDll));
    const std::string mpUtf8 = V1818WideToUtf8(mpDll.wstring());

    std::vector<V1818MockConflictItem> apiItems = {
        { TSM_CONFLICT_FOREIGN_MP, 1, "multiplayer.dll", mpUtf8 },
        { TSM_CONFLICT_CRITICAL_LOADED, 1, "multiplayer.dll", mpUtf8 }
    };
    g_v1818ConflictItems = &apiItems;
    TsmHost mockHost = g_mockHost;
    mockHost.consume = &V1818MockHost_Consume;

    PluginConflict_ResetForTest();
    PluginConflict_ScanDirectoriesForTest(
        V1818WideToUtf8(pluginDir.wstring()).c_str(),
        V1818WideToUtf8(cyrDir.wstring()).c_str(),
        nullptr,
        &mockHost);
    TEST_CHECK(PluginConflict_HasConflicts());
    TEST_CHECK(PluginConflict_HasLoadedConflict());
    TEST_CHECK(PluginConflict_GetCount() == 1);
    const std::vector<PluginConflictEntry> entriesCrit = PluginConflict_GetEntries();
    TEST_CHECK(entriesCrit.size() == 1);
    TEST_CHECK(entriesCrit[0].severity == PluginConflictSeverity::CriticalLoaded);
    TEST_CHECK(entriesCrit[0].kind == PluginConflictKind::ForeignMpLoaded);
    TEST_CHECK(strstr(entriesCrit[0].fullPath, "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xBC\xD0\xB5\xD1\x80") != nullptr);
    TEST_CHECK(PluginConflict_FormatSummary().find("multiplayer.dll (loaded)") != std::string::npos);
    TEST_CHECK(!PluginConflict_FormatBannerTitle(true).empty());
    TEST_CHECK(!PluginConflict_FormatBannerTitle(false).empty());
    TEST_CHECK(PluginConflict_FormatBannerBody(true).find("multiplayer.dll") != std::string::npos);
    TEST_CHECK(PluginConflict_FormatBannerBody(false).find("multiplayer.dll") != std::string::npos);
    TEST_CHECK(PluginConflict_FormatToast(true).find("multiplayer.dll") != std::string::npos);
    TEST_CHECK(PluginConflict_FormatToast(false).find("multiplayer.dll") != std::string::npos);

    // 3. Dual clean Workshop 3823543010 + 3834234182 -> 0 conflicts; forbidden root RepublicMP.dll -> flagged
    g_v1818ConflictItems = nullptr;
    const std::filesystem::path cleanPlugDir = tmp.root / L"clean_plugins";
    const std::filesystem::path cleanGameDir = tmp.root / L"clean_game";
    const std::filesystem::path wsRoot = tmp.root / L"workshop";
    TEST_CHECK(V1818TouchDummyFile(cleanPlugDir / L"RepublicMP.dll"));
    TEST_CHECK(V1818TouchDummyFile(wsRoot / L"3823543010" / L"TesmioLoader" / L"build" / L"plugins" / L"RepublicMP.dll"));
    TEST_CHECK(V1818TouchDummyFile(wsRoot / L"3834234182" / L"TesmioLoader" / L"build" / L"plugins" / L"RepublicMP.dll"));

    PluginConflict_ResetForTest();
    PluginConflict_ScanDirectoriesForTest(
        V1818WideToUtf8(cleanPlugDir.wstring()).c_str(),
        V1818WideToUtf8(cleanGameDir.wstring()).c_str(),
        V1818WideToUtf8(wsRoot.wstring()).c_str(),
        nullptr);
    TEST_CHECK(!PluginConflict_HasConflicts());
    TEST_CHECK(PluginConflict_GetCount() == 0);

    TEST_CHECK(V1818TouchDummyFile(wsRoot / L"3823543010" / L"RepublicMP.dll"));
    PluginConflict_ScanDirectoriesForTest(
        V1818WideToUtf8(cleanPlugDir.wstring()).c_str(),
        V1818WideToUtf8(cleanGameDir.wstring()).c_str(),
        V1818WideToUtf8(wsRoot.wstring()).c_str(),
        nullptr);
    TEST_CHECK(PluginConflict_HasConflicts());
    TEST_CHECK(!PluginConflict_HasLoadedConflict());
    TEST_CHECK(PluginConflict_GetCount() == 1);
    const std::vector<PluginConflictEntry> entriesWarn = PluginConflict_GetEntries();
    TEST_CHECK(entriesWarn.size() == 1);
    TEST_CHECK(entriesWarn[0].kind == PluginConflictKind::DuplicateRmpOnDisk);
    TEST_CHECK(entriesWarn[0].severity == PluginConflictSeverity::WarningBlocked);
    TEST_CHECK(PluginConflict_FormatSummary().find("RepublicMP.dll (blocked)") != std::string::npos);
    TEST_CHECK(!PluginConflict_FormatBannerTitle(true).empty());
    TEST_CHECK(!PluginConflict_FormatBannerTitle(false).empty());
    TEST_CHECK(PluginConflict_FormatBannerBody(true).find("RepublicMP.dll") != std::string::npos);
    TEST_CHECK(PluginConflict_FormatBannerBody(false).find("RepublicMP.dll") != std::string::npos);
    TEST_CHECK(PluginConflict_FormatToast(true).find("RepublicMP.dll") != std::string::npos);
    TEST_CHECK(PluginConflict_FormatToast(false).find("RepublicMP.dll") != std::string::npos);
    return true;
}

static bool SubTest_V1818_VehForeignSuppressAndCrashUploadJson()
{
    struct ScopedReset {
        char cleanupCrashLogPath[MAX_PATH] = {};
        ScopedReset()
        {
            const char* gd = DiagLog_GetGameDir();
            if (gd && gd[0]) {
                char p[MAX_PATH] = {};
                _snprintf_s(p, sizeof(p), _TRUNCATE, "%s\\RepublicMP_LastCrash.log", gd);
                if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) {
                    strncpy_s(cleanupCrashLogPath, p, _TRUNCATE);
                }
            }
        }
        ~ScopedReset()
        {
            DiagLog_ResetCrashStateForTest();
            PluginConflict_ResetForTest();
            if (cleanupCrashLogPath[0]) {
                DeleteFileA(cleanupCrashLogPath);
            }
        }
    } resetGuard;

    PluginConflict_ResetForTest();
    DiagLog_ResetCrashStateForTest();
    PluginConflict_RegisterForeignRangeForTest(0x7FF910000000ULL, 0x100000u);

    DiagLogCaptureGuard_Core logs;
    CONTEXT ctx = {};
    EXCEPTION_RECORD recForeign = {}, recNormal = {}, recUef = {};
    EXCEPTION_POINTERS epForeign = MakeSyntheticEp(recForeign, ctx, EXCEPTION_ACCESS_VIOLATION, 0x7FF910001234ULL);
    for (int i = 0; i < 25; ++i) {
        TEST_CHECK(DiagLog_InvokeVehForTest(&epForeign) == EXCEPTION_CONTINUE_SEARCH);
    }
    TEST_CHECK(DiagLog_GetVehLogCountForTest() == 0);
    TEST_CHECK(logs.CountMatch("CONFLICT", "First-chance exception") == 1);

    EXCEPTION_POINTERS epNormal = MakeSyntheticEp(recNormal, ctx, EXCEPTION_ACCESS_VIOLATION, 0x00401000ULL);
    TEST_CHECK(DiagLog_InvokeVehForTest(&epNormal) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(DiagLog_GetVehLogCountForTest() == 1);
    TEST_CHECK(logs.HasMatch("CRASH", "[VEH] EXCEPTION 0xC0000005"));

    EXCEPTION_POINTERS epForeignFatal = MakeSyntheticEp(recUef, ctx, EXCEPTION_ACCESS_VIOLATION, 0x7FF910005678ULL);
    TEST_CHECK(DiagLog_InvokeUefForTest(&epForeignFatal, &DiagTest_MockPrevUef) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(logs.HasMatch("CRASH", "[UEF] EXCEPTION 0xC0000005"));

    char faultMod[64] = {};
    TEST_CHECK(CrashUpload_ExtractFaultModuleFromText(
        "[UEF] EXCEPTION 0xC0000005 at multiplayer.dll+0x1234 (0x7FF910005678)", faultMod, sizeof(faultMod)));
    TEST_CHECK(strcmp(faultMod, "multiplayer.dll") == 0);
    memset(faultMod, 0, sizeof(faultMod));
    TEST_CHECK(CrashUpload_ExtractFaultModuleFromText(
        "=== CRASH: 0xC0000005\r\n    C:\\Game\\multiplayer.dll + 0x8310", faultMod, sizeof(faultMod)));
    TEST_CHECK(strcmp(faultMod, "multiplayer.dll") == 0);

    CrashUploadMeta meta = {};
    strncpy_s(meta.reason, "CRASH", _TRUNCATE);
    strncpy_s(meta.role, "HOST", _TRUNCATE);
    strncpy_s(meta.faultModule, faultMod, _TRUNCATE);
    meta.conflictCount = 2;
    strncpy_s(meta.conflictSummary, "multiplayer.dll (loaded), RepublicMP_old.dll (blocked)", _TRUNCATE);
    const std::string json = CrashUpload_BuildReportInfoJson(meta);
    TEST_CHECK(json.find("\"fault_module\": \"multiplayer.dll\"") != std::string::npos);
    TEST_CHECK(json.find("\"conflict_count\": 2") != std::string::npos);
    TEST_CHECK(json.find("\"conflicts\": \"multiplayer.dll (loaded), RepublicMP_old.dll (blocked)\"") != std::string::npos);
    return true;
}

static bool SubTest_V1818_StateHashUtilitiesAndQuantization()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Building transient utilities vs real storage/progress/produced/workers, plus vehicle utility cargo
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> slots(4u * BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> bldEntries(4u * 0x10u, 0);
    for (size_t s = 0; s < 4u; ++s) {
        BYTE* slot = slots.data() + s * BLD_STORAGE_SLOT_SIZE;
        BYTE* ent = bldEntries.data() + s * 0x10u;
        *(BYTE**)(slot + 0x00) = ent;
        *(BYTE**)(slot + 0x08) = ent + 0x10u;
    }
    *(int*)(bld.data() + 0x00) = 1;
    *(float*)(bld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *(float*)(bld.data() + BLD_PRODUCED_OFFSET) = 10.0f;
    *(BYTE**)(bld.data() + BLD_STORAGE_OFFSET) = slots.data();
    *(BYTE**)(bld.data() + BLD_STORAGE_OFFSET + 8) = slots.data() + slots.size();
    std::vector<BYTE*> bldVec = { bld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    std::vector<BYTE> vehCargo(0x10u, 0);
    std::vector<BYTE> veh0(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> vehChild(VEHICLE_STRUCT_BYTES, 0);
    *(int*)(veh0.data() + VEH_ID_OFFSET) = 10;
    *(float*)(veh0.data() + VEH_POS_OFFSET + 0) = 100.00f;
    *(float*)(veh0.data() + VEH_POS_OFFSET + 4) = 20.00f;
    *(float*)(veh0.data() + VEH_POS_OFFSET + 8) = 300.00f;
    *(BYTE**)(veh0.data() + VEH_BAY_TARGET_BLD_OFFSET) = bld.data(); // NOT skipped!
    *(BYTE**)(veh0.data() + VEH_CARGO_OFFSET) = vehCargo.data();
    *(BYTE**)(veh0.data() + VEH_CARGO_OFFSET + 8) = vehCargo.data() + vehCargo.size();

    *(int*)(vehChild.data() + VEH_ID_OFFSET) = 11;
    *(float*)(vehChild.data() + VEH_POS_OFFSET + 0) = 50.0f;
    *(BYTE**)(vehChild.data() + VEH_PARENT_PTR_OFFSET) = veh0.data(); // isChild = true -> skipped!

    std::vector<BYTE*> vehVec = { veh0.data(), vehChild.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehVec);

    StateSummary base = {};
    TEST_CHECK(StateHash_Compute(&base));

    static const char* const kTransientNames[4] = { "eletric", "water", "usagewater", "heat" };
    for (size_t s = 0; s < 4u; ++s) {
        *(const char**)(bldEntries.data() + s * 0x10u + 0x00) = kTransientNames[s];
        *(float*)(bldEntries.data() + s * 0x10u + 0x08) = 123.45f;
    }
    StateSummary sUtil = {};
    TEST_CHECK(StateHash_Compute(&sUtil));
    TEST_CHECK(sUtil.hashBuildings == base.hashBuildings);
    TEST_CHECK_NEAR(sUtil.storageTotal, base.storageTotal, 1e-6);

    static const char* const kRealResNames[4] = { "fuel", "food", "steel", "waste_bio" };
    for (size_t s = 0; s < 4u; ++s) {
        for (size_t k = 0; k < 4u; ++k) {
            *(float*)(bldEntries.data() + k * 0x10u + 0x08) = 0.0f;
        }
        *(const char**)(bldEntries.data() + 0x00) = kRealResNames[s];
        *(float*)(bldEntries.data() + 0x08) = 15.0f;
        StateSummary sReal = {};
        TEST_CHECK(StateHash_Compute(&sReal));
        TEST_CHECK(sReal.hashBuildings != base.hashBuildings);
        TEST_CHECK(sReal.storageTotal > base.storageTotal + 10.0);
    }
    *(float*)(bldEntries.data() + 0x08) = 0.0f;

    // Progress, produced, workers still hash
    *(float*)(bld.data() + BLD_PROGRESS_OFFSET) = 0.50f;
    StateSummary sProg = {};
    TEST_CHECK(StateHash_Compute(&sProg));
    TEST_CHECK(sProg.hashBuildings != base.hashBuildings);
    *(float*)(bld.data() + BLD_PROGRESS_OFFSET) = 1.0f;

    *(float*)(bld.data() + BLD_PRODUCED_OFFSET) = 25.0f;
    StateSummary sProd = {};
    TEST_CHECK(StateHash_Compute(&sProd));
    TEST_CHECK(sProd.hashBuildings == base.hashBuildings);
    TEST_CHECK_NEAR(sProd.productionTotal, base.productionTotal + 15.0, 1e-4);
    *(float*)(bld.data() + BLD_PRODUCED_OFFSET) = 10.0f;

    std::vector<BYTE*> workerVec = { bld.data() }; // dummy pointer element for count
    WriteMockVectorHeader(bld.data() + BLD_WORKERS_OFFSET, workerVec);
    StateSummary sWrk = {};
    TEST_CHECK(StateHash_Compute(&sWrk));
    TEST_CHECK(sWrk.hashBuildings == base.hashBuildings); // Bucket D4: transient worker shift count excluded from hard hashBuildings
    workerVec.clear();
    WriteMockVectorHeader(bld.data() + BLD_WORKERS_OFFSET, workerVec);

    // Vehicle cargo water / usagewater STILL hashes
    *(const char**)(vehCargo.data() + 0x00) = "water";
    *(float*)(vehCargo.data() + 0x08) = 8.0f;
    StateSummary sVehWater = {};
    TEST_CHECK(StateHash_Compute(&sVehWater));
    TEST_CHECK(sVehWater.hashVehicles != base.hashVehicles);
    TEST_CHECK(sVehWater.cargoTotal > base.cargoTotal + 5.0);

    *(const char**)(vehCargo.data() + 0x00) = "usagewater";
    StateSummary sVehUsageWater = {};
    TEST_CHECK(StateHash_Compute(&sVehUsageWater));
    TEST_CHECK(sVehUsageWater.hashVehicles != base.hashVehicles);
    TEST_CHECK(sVehUsageWater.hashVehicles != sVehWater.hashVehicles);

    // 2. hashVehiclesPos 0.10m quantization + child skip + bay target NOT skipped
    *(float*)(veh0.data() + VEH_POS_OFFSET + 0) = 100.001f;
    StateSummary sPosJitter = {};
    TEST_CHECK(StateHash_Compute(&sPosJitter));
    TEST_CHECK(sPosJitter.hashVehiclesPos == base.hashVehiclesPos);

    *(float*)(vehChild.data() + VEH_POS_OFFSET + 0) = 90.0f;
    StateSummary sChildMove = {};
    TEST_CHECK(StateHash_Compute(&sChildMove));
    TEST_CHECK(sChildMove.hashVehiclesPos == base.hashVehiclesPos);

    *(float*)(veh0.data() + VEH_POS_OFFSET + 0) = 100.50f;
    StateSummary sPosDrift = {};
    TEST_CHECK(StateHash_Compute(&sPosDrift));
    TEST_CHECK(sPosDrift.hashVehiclesPos != base.hashVehiclesPos);

    // 3. HashSingleNetworkMgr committed node position teleport detection
    std::vector<BYTE> roadMgr(0x400, 0);
    std::vector<BYTE> node0(32, 0);
    *(float*)(node0.data() + 4) = 50.00f;
    *(float*)(node0.data() + 8) = 10.00f;
    *(float*)(node0.data() + 12) = 80.00f;
    std::vector<BYTE*> nodeVec = { node0.data() };
    WriteMockVectorHeader(roadMgr.data() + NET_NODES_OFFSET, nodeVec);
    *(BYTE**)(world + WORLD_ROAD_MANAGER_OFFSET) = roadMgr.data();

    StateSummary sNetBase = {}, sNetJitter = {}, sNetTeleport = {};
    TEST_CHECK(StateHash_Compute(&sNetBase));
    *(float*)(node0.data() + 4) = 50.001f;
    TEST_CHECK(StateHash_Compute(&sNetJitter));
    TEST_CHECK(sNetJitter.hashNetworks == sNetBase.hashNetworks);

    *(float*)(node0.data() + 4) = 55.00f;
    TEST_CHECK(StateHash_Compute(&sNetTeleport));
    TEST_CHECK(sNetTeleport.hashNetworks != sNetBase.hashNetworks);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1818_DesyncDumpsAndVisibility()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    V1818LogCaptureGuard cap;

    // 1. Buildings: 1300 entries -> [0..1199] multi-slot 0.000 + "eletric"-only inert, [1200] active steel, [1201..1299] inert
    constexpr size_t kNumBlds = 1300;
    std::vector<BYTE> bldsRaw(kNumBlds * BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE*> bldPtrs(kNumBlds, nullptr);
    std::vector<BYTE> inertSlots(2u * BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> inertEntries(2u * 0x10u, 0);
    *(const char**)(inertEntries.data() + 0x00) = "eletric";
    *(float*)(inertEntries.data() + 0x08) = 250.0f;
    *(const char**)(inertEntries.data() + 0x10) = "coal";
    *(float*)(inertEntries.data() + 0x18) = 0.0f;
    *(BYTE**)(inertSlots.data() + 0x00) = inertEntries.data();
    *(BYTE**)(inertSlots.data() + 0x08) = inertEntries.data() + 0x10u;
    *(BYTE**)(inertSlots.data() + BLD_STORAGE_SLOT_SIZE + 0x00) = inertEntries.data() + 0x10u;
    *(BYTE**)(inertSlots.data() + BLD_STORAGE_SLOT_SIZE + 0x08) = inertEntries.data() + 0x20u;

    std::vector<BYTE> activeSlot(BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> activeEntry(0x10u, 0);
    *(const char**)(activeEntry.data() + 0x00) = "steel";
    *(float*)(activeEntry.data() + 0x08) = 12.5f;
    *(BYTE**)(activeSlot.data() + 0x00) = activeEntry.data();
    *(BYTE**)(activeSlot.data() + 0x08) = activeEntry.data() + 0x10u;

    for (size_t i = 0; i < kNumBlds; ++i) {
        BYTE* b = bldsRaw.data() + i * BUILDING_STRUCT_BYTES;
        bldPtrs[i] = b;
        *(int*)(b + 0x00) = static_cast<int>(10000 + i);
        *(float*)(b + BLD_PROGRESS_OFFSET) = 1.0f;
        *(float*)(b + BLD_PRODUCED_OFFSET) = 0.0f;
        if (i == 1200u) {
            *(BYTE**)(b + BLD_STORAGE_OFFSET) = activeSlot.data();
            *(BYTE**)(b + BLD_STORAGE_OFFSET + 8) = activeSlot.data() + BLD_STORAGE_SLOT_SIZE;
        } else {
            *(BYTE**)(b + BLD_STORAGE_OFFSET) = inertSlots.data();
            *(BYTE**)(b + BLD_STORAGE_OFFSET + 8) = inertSlots.data() + inertSlots.size();
        }
    }
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldPtrs);

    // 1b. Test SimPatches_TestNormalizeAllBuildingVisibility across typed & untyped buildings
    std::vector<BYTE> fakeBldType(0x400, 0);
    *(BYTE**)(bldPtrs[0] + BLD_TYPE_OFFSET) = fakeBldType.data();
    bldPtrs[0][0x115A] = 1;
    *(float*)(bldPtrs[0] + 0x115C) = 12.5f;
    *(BYTE**)(bldPtrs[1] + BLD_TYPE_OFFSET) = nullptr;
    bldPtrs[1][0x115A] = 1;
    *(float*)(bldPtrs[1] + 0x115C) = 10.0f;
    SimPatches_TestNormalizeAllBuildingVisibility();
    TEST_CHECK(bldPtrs[0][0x115A] == 0);
    TEST_CHECK_NEAR(*(float*)(bldPtrs[0] + 0x115C), 100000.0f, 1e-3f);
    TEST_CHECK(bldPtrs[1][0x115A] == 0);
    TEST_CHECK_NEAR(*(float*)(bldPtrs[1] + 0x115C), 100000.0f, 1e-3f);

    // 2. Vehicles: 520 entries -> [500] moving + loaded fuel tanker
    constexpr size_t kNumVehs = 520;
    std::vector<BYTE> vehsRaw(kNumVehs * VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE*> vehPtrs(kNumVehs, nullptr);
    std::vector<BYTE> tankerCargo(0x10u, 0);
    *(const char**)(tankerCargo.data() + 0x00) = "fuel";
    *(float*)(tankerCargo.data() + 0x08) = 5.0f;
    for (size_t i = 0; i < kNumVehs; ++i) {
        BYTE* v = vehsRaw.data() + i * VEHICLE_STRUCT_BYTES;
        vehPtrs[i] = v;
        *(unsigned*)(v + VEH_ID_OFFSET) = static_cast<unsigned>(2000 + i);
        if (i == 500u) {
            *(BYTE**)(v + VEH_CUR_BLD_OFFSET) = nullptr;
            *(BYTE**)(v + VEH_CARGO_OFFSET) = tankerCargo.data();
            *(BYTE**)(v + VEH_CARGO_OFFSET + 8) = tankerCargo.data() + 0x10u;
        } else {
            *(BYTE**)(v + VEH_CUR_BLD_OFFSET) = bldPtrs[0];
        }
    }
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehPtrs);

    // 3. Citizens: 3600 entries -> [3500] foreign worker with age diff
    constexpr size_t kNumCits = 3600;
    constexpr size_t kCitBytes = 0x760;
    std::vector<BYTE> citsRaw(kNumCits * kCitBytes, 0);
    std::vector<BYTE*> citPtrs(kNumCits, nullptr);
    for (size_t i = 0; i < kNumCits; ++i) {
        BYTE* c = citsRaw.data() + i * kCitBytes;
        citPtrs[i] = c;
        *(BYTE**)(c + CIT_HOME_BUILDING_OFFSET) = bldPtrs[0];
        *(float*)(c + CIT_AGE_OFFSET) = 25.0f;
        if (i == 3500u) {
            *(BYTE**)(c + CIT_HOME_BUILDING_OFFSET) = nullptr;
            *(int32_t*)(c + CIT_FOREIGN_NATION_OFFSET) = 1; // foreign worker
            *(float*)(c + CIT_AGE_OFFSET) = 31.5f;
        }
    }
    WriteMockVectorHeader(world + WORLD_CITIZENS_OFFSET, citPtrs);

    StateHash_LogDesyncBreakdown("buildings,veh,cit", 777);

    const std::string bldSum = cap.FindFirst("DESYNC_DUMP[bld_sum]");
    TEST_CHECK(!bldSum.empty());
    TEST_CHECK(bldSum.find("inertSkipped=1299") != std::string::npos);
    TEST_CHECK(bldSum.find("dumped=1") != std::string::npos);
    TEST_CHECK(bldSum.find("omittedActive=0") != std::string::npos);
    TEST_CHECK(bldSum.find("liveTick=") != std::string::npos);
    const std::string bldRow = cap.FindFirst("DESYNC_DUMP[bld] t=777 i=1200");
    TEST_CHECK(!bldRow.empty() && bldRow.find("steel=12.500") != std::string::npos);

    TEST_CHECK(!cap.FindFirst("DESYNC_DUMP[veh_bucket] t=777 range=0..127").empty());
    TEST_CHECK(!cap.FindFirst("DESYNC_DUMP[veh_bucket] t=777 range=384..511").empty());
    TEST_CHECK(!cap.FindFirst("DESYNC_DUMP[veh_bucket] t=777 range=512..519").empty());
    const std::string vehRow = cap.FindFirst("DESYNC_DUMP[veh] t=777 i=500");
    TEST_CHECK(!vehRow.empty() && vehRow.find("fuel=5.000") != std::string::npos);

    const std::string citSum = cap.FindFirst("DESYNC_DUMP[cit_sum]");
    TEST_CHECK(!citSum.empty() && citSum.find("liveTick=") != std::string::npos);
    const std::string citBucketA = cap.FindFirst("DESYNC_DUMP[cit_bucket] t=777 range=3072..3583");
    TEST_CHECK(!citBucketA.empty());
    const std::string citForeign = cap.FindFirst("DESYNC_DUMP[cit_foreign] t=777 i=3500");
    TEST_CHECK(!citForeign.empty() && citForeign.find("age=31.50") != std::string::npos);

    // Mutate foreign worker [3500] age and confirm cit_bucket citH catches it
    cap.lines.clear();
    *(float*)(citPtrs[3500] + CIT_AGE_OFFSET) = 44.5f;
    StateHash_LogDesyncBreakdown("cit", 778);
    const std::string citBucketB = cap.FindFirst("DESYNC_DUMP[cit_bucket] t=778 range=3072..3583");
    TEST_CHECK(!citBucketB.empty());
    const size_t posA = citBucketA.find("citH=");
    const size_t posB = citBucketB.find("citH=");
    TEST_CHECK(posA != std::string::npos && posB != std::string::npos);
    TEST_CHECK(citBucketA.substr(posA) != citBucketB.substr(posB));

    // Verify DESYNC_DUMP[bld_sum] includes utilSkipped= from the 1299 inert "eletric" buildings
    TEST_CHECK(bldSum.find("utilSkipped=1299") != std::string::npos);

    // Pure vehicle desync emits DESYNC_DUMP[veh_sum] with liveTick=
    cap.lines.clear();
    StateHash_LogDesyncBreakdown("veh", 779);
    const std::string vehSum = cap.FindFirst("DESYNC_DUMP[veh_sum]");
    TEST_CHECK(!vehSum.empty());
    TEST_CHECK(vehSum.find("total=520") != std::string::npos);
    TEST_CHECK(vehSum.find("overflow=1") != std::string::npos);
    TEST_CHECK(vehSum.find("liveTick=") != std::string::npos);

    // Single building with 2 transient utilities ("eletric"+"heat") + 1 real cargo ("steel") -> utilSkipped=2
    std::vector<BYTE> mixSlot(BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> mixEntries(3u * 0x10u, 0);
    *(const char**)(mixEntries.data() + 0x00) = "eletric";
    *(float*)(mixEntries.data() + 0x08) = 15.0f;
    *(const char**)(mixEntries.data() + 0x10) = "heat";
    *(float*)(mixEntries.data() + 0x18) = 4.0f;
    *(const char**)(mixEntries.data() + 0x20) = "steel";
    *(float*)(mixEntries.data() + 0x28) = 7.5f;
    *(BYTE**)(mixSlot.data() + 0x00) = mixEntries.data();
    *(BYTE**)(mixSlot.data() + 0x08) = mixEntries.data() + mixEntries.size();
    *(BYTE**)(bldPtrs[0] + BLD_STORAGE_OFFSET) = mixSlot.data();
    *(BYTE**)(bldPtrs[0] + BLD_STORAGE_OFFSET + 8) = mixSlot.data() + mixSlot.size();
    std::vector<BYTE*> singleBldVec = { bldPtrs[0] };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, singleBldVec);
    cap.lines.clear();
    StateHash_LogDesyncBreakdown("buildings", 780);
    const std::string bldMixSum = cap.FindFirst("DESYNC_DUMP[bld_sum]");
    TEST_CHECK(!bldMixSum.empty());
    TEST_CHECK(bldMixSum.find("utilSkipped=2") != std::string::npos);

    ResetMockWorldMemory();
    return true;
}

static bool V1818CreateLoopbackPair(SOCKET* outSrv, SOCKET* outCli)
{
    *outSrv = INVALID_SOCKET;
    *outCli = INVALID_SOCKET;
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return false;
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(ls, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(ls, 1) != 0) {
        closesocket(ls);
        return false;
    }
    int alen = static_cast<int>(sizeof(addr));
    if (getsockname(ls, reinterpret_cast<sockaddr*>(&addr), &alen) != 0) {
        closesocket(ls);
        return false;
    }
    SOCKET cli = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (cli == INVALID_SOCKET ||
        connect(cli, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (cli != INVALID_SOCKET) closesocket(cli);
        closesocket(ls);
        return false;
    }
    SOCKET srv = accept(ls, nullptr, nullptr);
    closesocket(ls);
    if (srv == INVALID_SOCKET) {
        closesocket(cli);
        return false;
    }
    *outSrv = srv;
    *outCli = cli;
    return true;
}

namespace {

struct V1818MockPluginEntry {
    const char* id;
    int localEnabled;
};

static const V1818MockPluginEntry* g_v1818MockPlugins = nullptr;
static int g_v1818MockPluginCount = 0;
static std::string g_v1818LastOverrideCsv;

static int V1818MockPlug_Count(void)
{
    return g_v1818MockPluginCount;
}

static int V1818MockPlug_GetInfo(int index, char* idOut, int idMax, char* iniOut, int iniMax,
                                 int* localEnOut, int* effEnOut)
{
    if (!g_v1818MockPlugins || index < 0 || index >= g_v1818MockPluginCount) return 0;
    const auto& p = g_v1818MockPlugins[index];
    if (idOut && idMax > 0) strncpy_s(idOut, static_cast<size_t>(idMax), p.id, _TRUNCATE);
    if (iniOut && iniMax > 0) iniOut[0] = '\0';
    if (localEnOut) *localEnOut = p.localEnabled;
    if (effEnOut) *effEnOut = p.localEnabled;
    return 1;
}

static int V1818MockPlug_SetLocalEnabled(const char*, int) { return 1; }

static int V1818MockPlug_SetSessionOverride(const char*, const char* enabledCsv)
{
    g_v1818LastOverrideCsv = enabledCsv ? enabledCsv : "";
    return 1;
}

static void V1818MockPlug_ClearSessionOverride(void)
{
    g_v1818LastOverrideCsv.clear();
}

static const TsmPluginManagerApi g_v1818MockPluginApi = {
    &V1818MockPlug_Count,
    &V1818MockPlug_GetInfo,
    &V1818MockPlug_SetLocalEnabled,
    &V1818MockPlug_SetSessionOverride,
    &V1818MockPlug_ClearSessionOverride
};

static const void* V1818MockPlugHost_Consume(const char* name, unsigned version)
{
    if (name && strcmp(name, TSM_SERVICE_PLUGINS) == 0 && version == TSM_PLUGINS_VERSION) {
        return &g_v1818MockPluginApi;
    }
    return V1818MockHost_Consume(name, version);
}

} // namespace

static bool IsValidUtf8Strict(const char* s, size_t len)
{
    if (!s) return false;
    if (len == 0u) return true;
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, static_cast<int>(len), nullptr, 0) > 0;
}

static bool SubTest_V1818_DuplicateBlockedDedupAndUtf8Truncation()
{
    struct ScopedConflictReset {
        ~ScopedConflictReset()
        {
            g_v1818ConflictItems = nullptr;
            PluginConflict_ResetForTest();
        }
    } guard;

    // 1. DuplicateRmpBlocked + ForeignMpBlocked -> loaded=0, blocked=2, disk=0
    V1818ScopedTempDir tmp;
    const std::filesystem::path pluginDir = tmp.root / L"plugins";
    const std::filesystem::path mpDll = pluginDir / L"multiplayer.dll";
    const std::filesystem::path dupDll = pluginDir / L"RepublicMP_dup.dll";
    TEST_CHECK(V1818TouchDummyFile(mpDll));
    TEST_CHECK(V1818TouchDummyFile(dupDll));

    std::vector<V1818MockConflictItem> items = {
        { TSM_CONFLICT_FOREIGN_MP, 0, "multiplayer.dll", V1818WideToUtf8(mpDll.wstring()) },
        { TSM_CONFLICT_DUPLICATE_RMP, 0, "RepublicMP_dup.dll", V1818WideToUtf8(dupDll.wstring()) }
    };
    g_v1818ConflictItems = &items;
    TsmHost mockHost = g_mockHost;
    mockHost.consume = &V1818MockHost_Consume;

    PluginConflict_ResetForTest();
    {
        DiagLogCaptureGuard_Core diagLogs;
        PluginConflict_ScanDirectoriesForTest(
            V1818WideToUtf8(pluginDir.wstring()).c_str(),
            V1818WideToUtf8(tmp.root.wstring()).c_str(),
            nullptr,
            &mockHost);
        TEST_CHECK(diagLogs.HasMatch("CONFLICT", "Detected 2 conflicting DLL(s) (loaded=0, blocked=2, disk=0)"));
    }
    TEST_CHECK(PluginConflict_GetCount() == 2);
    TEST_CHECK(!PluginConflict_HasLoadedConflict());
    TEST_CHECK(strcmp(PluginConflict_KindTag(PluginConflictKind::DuplicateRmpBlocked), "DUPLICATE_RMP_BLOCKED") == 0);
    const std::vector<PluginConflictEntry> entries = PluginConflict_GetEntries();
    TEST_CHECK(entries.size() == 2);
    bool sawForeignBlocked = false;
    bool sawDupBlocked = false;
    for (const auto& e : entries) {
        TEST_CHECK(e.severity == PluginConflictSeverity::WarningBlocked);
        if (e.kind == PluginConflictKind::ForeignMpBlocked) sawForeignBlocked = true;
        if (e.kind == PluginConflictKind::DuplicateRmpBlocked) sawDupBlocked = true;
    }
    TEST_CHECK(sawForeignBlocked && sawDupBlocked);

    // 2. \\?\ , \\?\UNC\ , and trailing-slash path deduplication
    items = {
        { TSM_CONFLICT_FOREIGN_MP, 0, "multiplayer.dll", "\\\\?\\C:\\Games\\SR\\plugins\\multiplayer.dll\\" },
        { TSM_CONFLICT_FOREIGN_MP, 0, "multiplayer.dll", "C:\\Games\\SR\\plugins\\multiplayer.dll" },
        { TSM_CONFLICT_FOREIGN_MP, 0, "wrsr_mp.dll", "\\\\?\\UNC\\srv\\share\\plugins\\wrsr_mp.dll\\" },
        { TSM_CONFLICT_FOREIGN_MP, 0, "wrsr_mp.dll", "\\\\srv\\share\\plugins\\wrsr_mp.dll" }
    };
    PluginConflict_ResetForTest();
    PluginConflict_RunStartupScan(&mockHost);
    TEST_CHECK(PluginConflict_GetCount() == 2);

    // 3. PluginConflict_CopyUtf8Truncated never splits Cyrillic 2B or 3B/4B UTF-8 sequences
    static const char kCyr[] =
        "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xBC\xD0\xB5\xD1\x80\xD0\x90\xD0\x91\xD0\x92\xD0\x93";
    char b5[5] = {}, b6[6] = {}, b7[7] = {}, b8[8] = {};
    PluginConflict_CopyUtf8Truncated(b5, sizeof(b5), kCyr);
    PluginConflict_CopyUtf8Truncated(b6, sizeof(b6), kCyr);
    PluginConflict_CopyUtf8Truncated(b7, sizeof(b7), kCyr);
    PluginConflict_CopyUtf8Truncated(b8, sizeof(b8), kCyr);
    TEST_CHECK(IsValidUtf8Strict(b5, strlen(b5)) && strlen(b5) == 4u);
    TEST_CHECK(IsValidUtf8Strict(b6, strlen(b6)) && strlen(b6) == 4u);
    TEST_CHECK(IsValidUtf8Strict(b7, strlen(b7)) && strlen(b7) == 6u);
    TEST_CHECK(IsValidUtf8Strict(b8, strlen(b8)) && strlen(b8) == 6u);

    static const char kMulti[] = "\xE2\x82\xAC\xF0\x9F\x9A\x80";
    char m4[4] = {}, m6[6] = {};
    PluginConflict_CopyUtf8Truncated(m4, sizeof(m4), kMulti);
    PluginConflict_CopyUtf8Truncated(m6, sizeof(m6), kMulti);
    TEST_CHECK(IsValidUtf8Strict(m4, strlen(m4)) && strlen(m4) == 3u);
    TEST_CHECK(IsValidUtf8Strict(m6, strlen(m6)) && strlen(m6) == 3u);
    return true;
}

static bool SubTest_V1818_CrashUploadCp1251ZipAndModSyncDedup()
{
    struct ScopedRestore {
        ~ScopedRestore()
        {
            g_v1818MockPlugins = nullptr;
            g_v1818MockPluginCount = 0;
            g_v1818LastOverrideCsv.clear();
            ModSync_EndSession();
            ModSync_ResetCatalogForTest();
            ModSync_Bind(&g_mockHost);
        }
    } restore;

    // 1. CrashUpload CP-1251 bytes -> valid UTF-8 JSON & [CRASH_UP] Built report zip
    V1818ScopedTempDir tmp;
    const std::filesystem::path diagPath = tmp.root / L"RepublicMP_Diagnostics.log";
    const std::filesystem::path loaderPath = tmp.root / L"tesmioloader.log";
    TEST_CHECK(V1818TouchDummyFile(diagPath));
    TEST_CHECK(V1818TouchDummyFile(loaderPath));
    const std::string dirUtf8 = V1818WideToUtf8(tmp.root.wstring());

    CrashUploadMeta meta = {};
    strncpy_s(meta.reason, "CRASH", _TRUNCATE);
    strncpy_s(meta.role, "HOST", _TRUNCATE);
    strncpy_s(meta.faultModule, "\xCF\xF3\xF2\xFC.dll", _TRUNCATE);
    meta.conflictCount = 1;
    strncpy_s(meta.conflictSummary, "\xCE\xF8\xE8\xE1\xEA\xE0 (blocked)", _TRUNCATE);
    const std::string json = CrashUpload_BuildReportInfoJson(meta);
    TEST_CHECK(IsValidUtf8Strict(json.data(), json.size()));
    TEST_CHECK(json.find("\"fault_module\": \"") != std::string::npos);

    std::vector<unsigned char> zipBytes;
    {
        DiagLogCaptureGuard_Core logs;
        TEST_CHECK(CrashUpload_BuildReportZip(dirUtf8.c_str(), dirUtf8.c_str(), meta, zipBytes));
        TEST_CHECK(!zipBytes.empty());
        TEST_CHECK(logs.HasMatch("CRASH_UP", "Built report zip"));
    }

    // 2. ModSync Filtered conflicting plugin dedup across catalog, required, override + Host exclusion
    static const V1818MockPluginEntry kPlugEntries[] = {
        { "RepublicMP", 1 },
        { "multiplayer", 1 },
        { "RepublicMP_old", 1 }
    };
    g_v1818MockPlugins = kPlugEntries;
    g_v1818MockPluginCount = 3;
    g_v1818LastOverrideCsv.clear();

    TsmHost plugHost = g_mockHost;
    plugHost.consume = &V1818MockPlugHost_Consume;
    ModSync_Bind(&plugHost);
    ModSync_EndSession();
    ModSync_ResetCatalogForTest();

    {
        DiagLogCaptureGuard_Core logs;
        ModSync_RefreshCatalog();
        ModSync_RefreshCatalog();
        TEST_CHECK(logs.CountMatch("MOD_SYNC", "Filtered conflicting plugin 'multiplayer' (stage=catalog)") == 1);
        TEST_CHECK(logs.CountMatch("MOD_SYNC", "Filtered conflicting plugin 'RepublicMP_old' (stage=catalog)") == 1);

        for (int iter = 0; iter < 2; ++iter) {
            SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
            TEST_CHECK(V1818CreateLoopbackPair(&srv, &cli));
            std::thread hostThread([&]() {
#pragma pack(push, 1)
                struct RawHdr { char magic[8]; uint32_t packMode; uint32_t modCount; uint32_t pluginCount; char csv[256]; } hdr = {};
                struct RawResp { char magic[8]; uint32_t status; uint32_t missingCount; char details[64]; } resp = {};
#pragma pack(pop)
                memcpy(hdr.magic, "RPMPMOD4", 8);
                hdr.packMode = static_cast<uint32_t>(MOD_PACK_VANILLA_ONLY);
                strncpy_s(hdr.csv, "multiplayer,RepublicMP", _TRUNCATE);
                if (NetworkSendExact(srv, &hdr, sizeof(hdr))) {
                    (void)NetworkRecvExact(srv, &resp, sizeof(resp));
                }
            });
            char err[256] = {};
            const ModSyncClientResult cres = ModSync_ClientHandshake(cli, err, sizeof(err));
            hostThread.join();
            closesocket(srv);
            closesocket(cli);
            TEST_CHECK(cres == MOD_SYNC_CLIENT_OK);
            ModSync_TickMainThread();
        }
        TEST_CHECK(logs.CountMatch("MOD_SYNC", "Filtered conflicting plugin 'multiplayer' (stage=required)") == 1);
        // RPMPMOD4: blocked IDs are dropped while building the canonical enabled CSV (stage=required),
        // so a conflicting plugin can never reach the main-thread override stage at all.
        TEST_CHECK(logs.CountMatch("MOD_SYNC", "Filtered conflicting plugin 'multiplayer' (stage=override)") == 0);
        TEST_CHECK(g_v1818LastOverrideCsv == "RepublicMP");

        ModSync_EndSession();
        ModSync_RefreshCatalog();
        TEST_CHECK(logs.CountMatch("MOD_SYNC", "Filtered conflicting plugin 'multiplayer' (stage=catalog)") == 2);

        // Host handshake never leaks blocked plugins in enabledPluginsCsv
        SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
        TEST_CHECK(V1818CreateLoopbackPair(&srv, &cli));
        char hostCsv[256] = {};
        std::thread cliThread([&]() {
#pragma pack(push, 1)
            struct RawHdr { char magic[8]; uint32_t packMode; uint32_t modCount; uint32_t pluginCount; char csv[256]; } hdr = {};
            struct RawResp { char magic[8]; uint32_t status; uint32_t missingCount; char details[64]; } resp = {};
#pragma pack(pop)
            if (NetworkRecvExact(cli, &hdr, sizeof(hdr))) {
                strncpy_s(hostCsv, hdr.csv, _TRUNCATE);
                memcpy(resp.magic, "RPMPRESP", 8);
                resp.status = 0;
                (void)NetworkSendExact(cli, &resp, sizeof(resp));
            }
        });
        char err[256] = {};
        const ModSyncHostResult hres = ModSync_HostHandshake(srv, "", err, sizeof(err));
        cliThread.join();
        closesocket(srv);
        closesocket(cli);
        TEST_CHECK(hres == MOD_SYNC_HOST_OK);
        TEST_CHECK(strstr(hostCsv, "multiplayer") == nullptr);
        TEST_CHECK(strstr(hostCsv, "RepublicMP_old") == nullptr);
    }
    return true;
}

static bool SubTest_V1818_GuardPageVisNormDisastersAndSafeRead()
{
    SimPatches_Bind(&g_mockHost);
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    SYSTEM_INFO si = {};
    GetSystemInfo(&si);
    const SIZE_T pageSz = si.dwPageSize;

    // 1. NormalizeAllBuildingVisibility with PAGE_NOACCESS guard page immediately after end
    BYTE* pages = static_cast<BYTE*>(VirtualAlloc(nullptr, pageSz * 2u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    TEST_CHECK(pages != nullptr);
    DWORD oldProt = 0;
    TEST_CHECK(VirtualProtect(pages + pageSz, pageSz, PAGE_NOACCESS, &oldProt) != 0);

    std::vector<BYTE> bld0(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> bld1(BUILDING_STRUCT_BYTES, 0);
    bld0[0x115A] = 1;
    *(float*)(bld0.data() + 0x115C) = 12.5f;
    bld1[0x115A] = 0;
    *(float*)(bld1.data() + 0x115C) = 100000.0f;

    BYTE** vecPtrs = reinterpret_cast<BYTE**>(pages + pageSz - 2u * sizeof(BYTE*));
    vecPtrs[0] = bld0.data();
    vecPtrs[1] = bld1.data();
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET) = vecPtrs;
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET + 8) = vecPtrs + 2;

    {
        V1818LogCaptureGuard cap;
        SimPatches_TestNormalizeAllBuildingVisibility();
        TEST_CHECK(bld0[0x115A] == 0);
        TEST_CHECK_NEAR(*(float*)(bld0.data() + 0x115C), 100000.0f, 1e-3f);
        TEST_CHECK(!cap.FindFirst("SIM_PATCHES: normalized building visibility (count=2, reset=1)").empty());
    }
    VirtualFree(pages, 0, MEM_RELEASE);
    ResetMockWorldMemory();

    // 2. SimPatches_TestDetDisastersHeldSkip called 200x -> 1 log with skips=1 and getter == 200
    *(float*)(world + 0xD300u) = -0.001f;
    const unsigned long long baseSkips = SimPatches_GetDisasterHeldSkips();
    {
        V1818LogCaptureGuard cap;
        for (int i = 0; i < 200; ++i) {
            SimPatches_TestDetDisastersHeldSkip(world);
        }
        TEST_CHECK(SimPatches_GetDisasterHeldSkips() == baseSkips + 200ULL);
        int matchCount = 0;
        for (const auto& l : cap.lines) {
            if (l.find("SIM_PATCHES: DetDisasters skipped on held frame") != std::string::npos) {
                ++matchCount;
                if (baseSkips == 0ULL) {
                    TEST_CHECK(l.find("skips=1, timer=-0.001") != std::string::npos);
                }
            }
        }
        if (baseSkips == 0ULL) {
            TEST_CHECK(matchCount == 1);
        }
    }

    // 3. SafeReadAlignedPtr invalid read log
    BYTE* noAccess = static_cast<BYTE*>(VirtualAlloc(nullptr, pageSz, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS));
    TEST_CHECK(noAccess != nullptr);
    Determinism_ClearFillingWorkQueues(g_mockExeBuffer);
    *(uintptr_t*)(g_mockExeBuffer + FILLING_OBJ_RVA) = reinterpret_cast<uintptr_t>(noAccess);
    {
        DiagLogCaptureGuard_Core logs;
        bool matched = false;
        bool fastSkip = false;
        TEST_CHECK(!Determinism_SetEventFastPathForTest(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x1234)),
                                                        &matched, &fastSkip));
        TEST_CHECK(logs.HasMatch("DET", "SafeReadAlignedPtr guarded invalid read addr="));
    }
    *(uintptr_t*)(g_mockExeBuffer + FILLING_OBJ_RVA) = 0u;
    Determinism_ClearFillingWorkQueues(g_mockExeBuffer);
    VirtualFree(noAccess, 0, MEM_RELEASE);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1818_StateHashLogAndSmokeProbes()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    SmokeProbe_SetExeBase(g_mockExeBuffer);

    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> slots(2u * BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> entries(2u * 0x10u, 0);
    *(const char**)(entries.data() + 0x00) = "eletric";
    *(float*)(entries.data() + 0x08) = 42.0f;
    *(const char**)(entries.data() + 0x10) = "steel";
    *(float*)(entries.data() + 0x18) = 12.0f;
    *(BYTE**)(slots.data() + 0x00) = entries.data();
    *(BYTE**)(slots.data() + 0x08) = entries.data() + 0x10u;
    *(BYTE**)(slots.data() + BLD_STORAGE_SLOT_SIZE + 0x00) = entries.data() + 0x10u;
    *(BYTE**)(slots.data() + BLD_STORAGE_SLOT_SIZE + 0x08) = entries.data() + 0x20u;
    *(int*)(bld.data() + 0x00) = 1;
    *(float*)(bld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *(float*)(bld.data() + OBJ_POS_OFFSET + 0) = 0.0f;
    *(float*)(bld.data() + OBJ_POS_OFFSET + 8) = 0.0f;
    *(BYTE**)(bld.data() + BLD_STORAGE_OFFSET) = slots.data();
    *(BYTE**)(bld.data() + BLD_STORAGE_OFFSET + 8) = slots.data() + slots.size();
    std::vector<BYTE*> bldVec = { bld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    // 1. [STATE_HASH] Transient utility filter active emitted ONCE across 2 StateHash_Compute calls
    StateSummary tmpSum = {};
    Determinism_SetStepCountForTest(10ULL);
    TEST_CHECK(StateHash_Compute(&tmpSum));
    Determinism_SetStepCountForTest(1ULL);
    {
        DiagLogCaptureGuard_Core logs;
        StateSummary s1 = {}, s2 = {};
        TEST_CHECK(StateHash_Compute(&s1));
        TEST_CHECK(StateHash_Compute(&s2));
        TEST_CHECK(logs.CountMatch("STATE_HASH", "Transient utility filter active") == 1);
    }
    Determinism_SetStepCountForTest(0ULL);

    // 2. SmokeProbe_RunUtilityHashInvarianceCheck
    char utilName[64] = {};
    char cargoName[64] = {};
    TEST_CHECK(SmokeProbe_RunUtilityHashInvarianceCheck(utilName, sizeof(utilName), cargoName, sizeof(cargoName)));
    TEST_CHECK(strcmp(utilName, "eletric") == 0);
    TEST_CHECK(strcmp(cargoName, "steel") == 0);
    TEST_CHECK_NEAR(*(float*)(entries.data() + 0x08), 42.0f, 1e-6f);
    TEST_CHECK_NEAR(*(float*)(entries.data() + 0x18), 12.0f, 1e-6f);

    // 3. SmokeProbe_FindMovingActivePathVehicle picks farthest > 40m active-path moving vehicle
    std::vector<BYTE> vNear(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> vChild(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> vFar(VEHICLE_STRUCT_BYTES, 0);
    auto initMovingVeh = [](std::vector<BYTE>& v, unsigned id, float x, float speed) {
        *(unsigned*)(v.data() + VEH_ID_OFFSET) = id;
        *(float*)(v.data() + VEH_POS_OFFSET + 0) = x;
        *(float*)(v.data() + VEH_SPEED_OFFSET) = speed;
        *(uintptr_t*)(v.data() + 0x6A0u) = 0x1000u;
        *(uintptr_t*)(v.data() + 0x6A8u) = 0x1020u;
    };
    initMovingVeh(vNear, 101u, 15.0f, 12.0f);   // too close (15m <= 40m)
    initMovingVeh(vChild, 102u, 200.0f, 12.0f); // child -> ineligible
    *(BYTE**)(vChild.data() + VEH_PARENT_PTR_OFFSET) = vNear.data();
    initMovingVeh(vFar, 103u, 120.0f, 15.0f);   // eligible, 120m > 40m
    std::vector<BYTE*> vehVec = { vNear.data(), vChild.data(), vFar.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehVec);

    unsigned long long chosenPtr = 0ULL;
    unsigned chosenId = 0u;
    float minBldDist = 0.0f;
    TEST_CHECK(SmokeProbe_FindMovingActivePathVehicle(40.0f, &chosenPtr, &chosenId, &minBldDist));
    TEST_CHECK(chosenPtr == reinterpret_cast<unsigned long long>(vFar.data()));
    TEST_CHECK(chosenId == 103u);
    TEST_CHECK_NEAR(minBldDist, 120.0f, 1e-2f);

    // 3b. Rail-spline vehicles (cat in {3,4,5}, 0x67D=0, 0x798!=null) are excluded even when farthest;
    //     road vehicles (cat==1) are preferred over airplanes (cat==8), with fallback to cat==8 when no road qualifies.
    std::vector<BYTE> vtRail(0x400u, 0), vtRoad(0x400u, 0), vtAir(0x400u, 0);
    *(int32_t*)(vtRail.data() + VEH_TYPE_CATEGORY_OFFSET) = 4;
    *(int32_t*)(vtRoad.data() + VEH_TYPE_CATEGORY_OFFSET) = 1;
    *(int32_t*)(vtAir.data() + VEH_TYPE_CATEGORY_OFFSET) = 8;

    std::vector<BYTE> vRail(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> vRoad(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> vAir(VEHICLE_STRUCT_BYTES, 0);
    initMovingVeh(vRail, 201u, 300.0f, 18.0f);
    *(BYTE**)(vRail.data() + VEH_TYPE_PTR_OFFSET) = vtRail.data();
    *(BYTE*)(vRail.data() + VEH_IS_RAIL_FLAG_OFFSET) = 0u;
    *(uintptr_t*)(vRail.data() + VEH_RAIL_CUR_SEG_OFFSET) = 0x2000u;

    initMovingVeh(vAir, 202u, 250.0f, 45.0f);
    *(BYTE**)(vAir.data() + VEH_TYPE_PTR_OFFSET) = vtAir.data();

    initMovingVeh(vRoad, 203u, 110.0f, 14.0f);
    *(BYTE**)(vRoad.data() + VEH_TYPE_PTR_OFFSET) = vtRoad.data();

    std::vector<BYTE*> prefVec = { vRail.data(), vAir.data(), vRoad.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, prefVec);
    int chosenCat = -1;
    float chosenSpeed = 0.0f;
    TEST_CHECK(SmokeProbe_FindMovingActivePathVehicle(40.0f, &chosenPtr, &chosenId, &minBldDist, &chosenCat, &chosenSpeed));
    TEST_CHECK(chosenPtr == reinterpret_cast<unsigned long long>(vRoad.data()));
    TEST_CHECK(chosenId == 203u);
    TEST_CHECK(chosenCat == 1);
    TEST_CHECK_NEAR(chosenSpeed, 14.0f, 1e-4f);
    TEST_CHECK_NEAR(minBldDist, 110.0f, 1e-2f);

    *(float*)(vRoad.data() + VEH_POS_OFFSET + 0) = 15.0f;
    TEST_CHECK(SmokeProbe_FindMovingActivePathVehicle(40.0f, &chosenPtr, &chosenId, &minBldDist, &chosenCat, &chosenSpeed));
    TEST_CHECK(chosenPtr == reinterpret_cast<unsigned long long>(vAir.data()));
    TEST_CHECK(chosenId == 202u);
    TEST_CHECK(chosenCat == 8);
    TEST_CHECK_NEAR(chosenSpeed, 45.0f, 1e-4f);
    TEST_CHECK_NEAR(minBldDist, 250.0f, 1e-2f);

    SmokeProbe_SetExeBase(nullptr);
    ResetMockWorldMemory();
    return true;
}

bool Test_V1818_ConflictDeterminismAndDesyncDumps()
{
    return SubTest_V1818_PluginConflictClassificationAndScan() &&
           SubTest_V1818_VehForeignSuppressAndCrashUploadJson() &&
           SubTest_V1818_StateHashUtilitiesAndQuantization() &&
           SubTest_V1818_DesyncDumpsAndVisibility() &&
           SubTest_V1818_DuplicateBlockedDedupAndUtf8Truncation() &&
           SubTest_V1818_CrashUploadCp1251ZipAndModSyncDedup() &&
           SubTest_V1818_GuardPageVisNormDisastersAndSafeRead() &&
           SubTest_V1818_StateHashLogAndSmokeProbes();
}

// ---------------------------------------------------------------------------
// Wave-2 F1 Wireframe Terrain Pos Restore & PickModes Determinism Suite
// ---------------------------------------------------------------------------

namespace {

struct Wave2MockTerrain {
    float pos[3];
    int getCalls;
    int setCalls;
};

float* Wave2MockTerrainGetPos(void* terrain, float out[3])
{
    auto* t = static_cast<Wave2MockTerrain*>(terrain);
    ++t->getCalls;
    memcpy(out, t->pos, sizeof(t->pos));
    return out;
}

void Wave2MockTerrainSetPos(void* terrain, const float in[3])
{
    auto* t = static_cast<Wave2MockTerrain*>(terrain);
    ++t->setCalls;
    memcpy(t->pos, in, sizeof(t->pos));
}

void Wave2MockWireframeShiftRenderBody(void* ctx)
{
    auto* t = static_cast<Wave2MockTerrain*>(ctx);
    // Exact SOVIET64.exe 0xE053..0xE16E F1 wireframe render pass: y += 0.3f then y -= 0.3f
    volatile float shifted = t->pos[1] + 0.3f;
    t->pos[1] = shifted - 0.3f;
}

void Wave2MockNoOpRenderBody(void* /*ctx*/)
{
}

} // namespace

static bool SubTest_Wave2_RenderWorldTerrainPosRestore()
{
    // Heights where IEEE-754 float32 (y + 0.3f) - 0.3f loses >= 1 ULP (binade crossings & negative fractional)
    static const float kDriftY[3] = { 0.1f, 7.9f, -1.93582141f };
    for (int i = 0; i < 3; ++i) {
        Wave2MockTerrain terrain = { { 123.45f, kDriftY[i], -678.9f }, 0, 0 };
        float saved[3] = {};
        memcpy(saved, terrain.pos, sizeof(saved));

        // Verify float32 (y + 0.3f) - 0.3f genuinely drifts by >= 1 ULP for each test value
        volatile float probe = kDriftY[i] + 0.3f;
        const float drifted = probe - 0.3f;
        TEST_CHECK(memcmp(&drifted, &kDriftY[i], sizeof(float)) != 0);

        const unsigned long long fixesBefore = SimPatches_GetTerrainPosDriftFixes();
        const bool fixed = SimPatches_TestRenderWorldTerrainPosRestore(
            &terrain, &Wave2MockTerrainGetPos, &Wave2MockTerrainSetPos,
            &Wave2MockWireframeShiftRenderBody, &terrain);
        TEST_CHECK(fixed);
        TEST_CHECK(memcmp(terrain.pos, saved, 12u) == 0);
        TEST_CHECK(terrain.setCalls == 1);
        TEST_CHECK(SimPatches_GetTerrainPosDriftFixes() == fixesBefore + 1ULL);
    }

    // Same-binade height 10.1f where (10.1f + 0.3f) - 0.3f is exact in float32 must NOT increment fixes
    Wave2MockTerrain exactTerrain = { { 123.45f, 10.1f, -678.9f }, 0, 0 };
    const unsigned long long fixesExactBefore = SimPatches_GetTerrainPosDriftFixes();
    const bool fixedExact = SimPatches_TestRenderWorldTerrainPosRestore(
        &exactTerrain, &Wave2MockTerrainGetPos, &Wave2MockTerrainSetPos,
        &Wave2MockWireframeShiftRenderBody, &exactTerrain);
    TEST_CHECK(!fixedExact);
    TEST_CHECK(exactTerrain.setCalls == 0);
    TEST_CHECK(SimPatches_GetTerrainPosDriftFixes() == fixesExactBefore);

    // No-op render body (zero drift) must NOT write SetPosition or increment drift fix counter
    Wave2MockTerrain cleanTerrain = { { 1.0f, 10.1f, 2.0f }, 0, 0 };
    const unsigned long long fixesCleanBefore = SimPatches_GetTerrainPosDriftFixes();
    const bool fixedClean = SimPatches_TestRenderWorldTerrainPosRestore(
        &cleanTerrain, &Wave2MockTerrainGetPos, &Wave2MockTerrainSetPos,
        &Wave2MockNoOpRenderBody, &cleanTerrain);
    TEST_CHECK(!fixedClean);
    TEST_CHECK(cleanTerrain.setCalls == 0);
    TEST_CHECK(SimPatches_GetTerrainPosDriftFixes() == fixesCleanBefore);
    return true;
}

static bool SubTest_Wave2_HoverClearAndBuildModePickModes()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. RoadSync_ClearHover / HoverGlobals_Clear preserves 0xF6A0 and 0xF738 (0xA2E658)
    *(world + WORLD_PICK_MODE_A_OFFSET) = 1u;
    *(world + WORLD_PICK_MODE_B_OFFSET) = 1u;
    TEST_CHECK(*(g_mockExeBuffer + 0xA2E658u) == 1u);

    *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E608u) = 0x10101010ll;
    *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E610u) = 0x11112222ll;
    *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E640u) = 0x22223333ll;
    *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E650u) = 0x33334444ll;
    *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E660u) = 0x44445555ll;
    *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E688u) = 0x55556666ll;
    *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E690u) = 0x66667777ll;
    *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E698u) = 0x77778888ll;
    *(g_mockExeBuffer + 0xA2E618u) = 1u;
    *(g_mockExeBuffer + 0xA2E628u) = 1u;
    *(g_mockExeBuffer + 0xA2E6A8u) = 1u;

    RoadSync_ClearHover();
    TEST_CHECK(*reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E608u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E610u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E640u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E650u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E660u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E688u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E690u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E698u) == 0);
    TEST_CHECK(*(g_mockExeBuffer + 0xA2E618u) == 0u);
    TEST_CHECK(*(g_mockExeBuffer + 0xA2E628u) == 0u);
    TEST_CHECK(*(g_mockExeBuffer + 0xA2E6A8u) == 0u);
    TEST_CHECK(*(world + WORLD_PICK_MODE_A_OFFSET) == 1u);
    TEST_CHECK(*(world + WORLD_PICK_MODE_B_OFFSET) == 1u);
    TEST_CHECK(*(g_mockExeBuffer + 0xA2E658u) == 1u);

    // 2. BuildMode sizeof == 20, Read populates pickModes + hasPickModes, Write leaves 0xF6A0/0xF738 untouched
    static_assert(sizeof(BuildMode) == 20, "BuildMode must remain 20 bytes");
    *reinterpret_cast<int*>(world + BUILD_MODE_RUB_OFFSET) = 0;
    *reinterpret_cast<int*>(world + BUILD_MODE_USD_OFFSET) = 0;
    *reinterpret_cast<int*>(world + BUILD_MODE_B00_OFFSET) = 270;
    *reinterpret_cast<int*>(world + BUILD_MODE_B04_OFFSET) = 15;
    *(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) = 1u;

    *(world + WORLD_PICK_MODE_A_OFFSET) = 1u;
    *(world + WORLD_PICK_MODE_B_OFFSET) = 0u;
    BuildMode mA = BuildMode_Read();
    TEST_CHECK(mA.hasPickModes == 1u && mA.pickModes == 0x01u && mA.b00 == 270);

    *(world + WORLD_PICK_MODE_A_OFFSET) = 0u;
    *(world + WORLD_PICK_MODE_B_OFFSET) = 1u;
    BuildMode mB = BuildMode_Read();
    TEST_CHECK(mB.hasPickModes == 1u && mB.pickModes == 0x02u);

    *(world + WORLD_PICK_MODE_A_OFFSET) = 1u;
    *(world + WORLD_PICK_MODE_B_OFFSET) = 1u;
    BuildMode mAB = BuildMode_Read();
    TEST_CHECK(mAB.hasPickModes == 1u && mAB.pickModes == 0x03u);

    BuildMode wZero = {};
    wZero.rub = 1;
    wZero.b00 = 180;
    wZero.hasAutoSearch = 1u;
    wZero.autoSearch = 0u;
    wZero.pickModes = 0u;
    wZero.hasPickModes = 1u;
    BuildMode_Write(wZero);
    TEST_CHECK(*reinterpret_cast<int*>(world + BUILD_MODE_RUB_OFFSET) == 1);
    TEST_CHECK(*reinterpret_cast<int*>(world + BUILD_MODE_B00_OFFSET) == 180);
    TEST_CHECK(*(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) == 0u);
    TEST_CHECK(*(world + WORLD_PICK_MODE_A_OFFSET) == 1u);
    TEST_CHECK(*(world + WORLD_PICK_MODE_B_OFFSET) == 1u);
    return true;
}

static bool SubTest_Wave2_RoadSyncPickFlagsAndPoisonWidth()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. RoadSync_ReadFootpathLinks packs ROAD_SYNC_SNAP_PICK_A | PICK_B | HAS_PICK into seg.snapFlags
    std::vector<BYTE> mgr(0x800, 0);
    mgr[0x748u] = 1u;
    mgr[0x5CBu] = 1u;
    auto seg = std::make_unique<RoadSyncSegment>();

    *(world + WORLD_PICK_MODE_A_OFFSET) = 1u;
    *(world + WORLD_PICK_MODE_B_OFFSET) = 1u;
    RoadSync_ReadFootpathLinks(reinterpret_cast<__int64>(mgr.data()), ROAD_SYNC_CATEGORY_ROAD, *seg);
    TEST_CHECK((seg->snapFlags & ROAD_SYNC_SNAP_HAS_PICK) != 0u);
    TEST_CHECK((seg->snapFlags & ROAD_SYNC_SNAP_PICK_A) != 0u);
    TEST_CHECK((seg->snapFlags & ROAD_SYNC_SNAP_PICK_B) != 0u);
    TEST_CHECK((seg->snapFlags & 0x0Fu) == (0x01u | 0x04u));

    *(world + WORLD_PICK_MODE_A_OFFSET) = 0u;
    *(world + WORLD_PICK_MODE_B_OFFSET) = 1u;
    RoadSync_ReadFootpathLinks(reinterpret_cast<__int64>(mgr.data()), ROAD_SYNC_CATEGORY_ROAD, *seg);
    TEST_CHECK((seg->snapFlags & ROAD_SYNC_SNAP_HAS_PICK) != 0u);
    TEST_CHECK((seg->snapFlags & ROAD_SYNC_SNAP_PICK_A) == 0u);
    TEST_CHECK((seg->snapFlags & ROAD_SYNC_SNAP_PICK_B) != 0u);

    // 2. SmokePoison_ApplyFrameDivergence writes ONLY 1 byte at 0xF6A0 and 0xF738, preserving +1..+3 sentinels
    static const BYTE kSentA[3] = { 0xAAu, 0xBBu, 0xCCu };
    static const BYTE kSentB[3] = { 0xDDu, 0xEEu, 0xFFu };
    memcpy(world + WORLD_PICK_MODE_A_OFFSET + 1u, kSentA, sizeof(kSentA));
    memcpy(world + WORLD_PICK_MODE_B_OFFSET + 1u, kSentB, sizeof(kSentB));

    SmokePoison_InitForTest(true, 0x20261204ULL);
    for (unsigned long long t = 1ULL; t <= 12ULL; ++t) {
        SmokePoison_ApplyFrameDivergence(g_mockExeBuffer, (t & 1ULL) == 0ULL, t, 0x20261204ULL, false);
        TEST_CHECK(*(world + WORLD_PICK_MODE_A_OFFSET) <= 1u);
        TEST_CHECK(*(world + WORLD_PICK_MODE_B_OFFSET) <= 1u);
        TEST_CHECK(memcmp(world + WORLD_PICK_MODE_A_OFFSET + 1u, kSentA, sizeof(kSentA)) == 0);
        TEST_CHECK(memcmp(world + WORLD_PICK_MODE_B_OFFSET + 1u, kSentB, sizeof(kSentB)) == 0);
    }
    SmokePoison_InitForTest(false, 0ULL);
    return true;
}

bool Test_Wave2_F1DeterminismAndPickModes()
{
    printf("    [F1-1: RenderWorld Terrain Pos Bit-Exact Restore (y+-0.3f)] ...\n"); fflush(stdout);
    if (!SubTest_Wave2_RenderWorldTerrainPosRestore()) return false;

    printf("    [F1-2: HoverGlobals_Clear & BuildMode pickModes Isolation] ...\n"); fflush(stdout);
    if (!SubTest_Wave2_HoverClearAndBuildModePickModes()) return false;

    printf("    [F1-3: RoadSync snapFlags Pick Bits & SmokePoison 1-Byte Width] ...\n"); fflush(stdout);
    if (!SubTest_Wave2_RoadSyncPickFlagsAndPoisonWidth()) return false;

    return true;
}

namespace {

struct V1822CrashMockState {
    int vehClearCalls = 0;
    int demolishCalls = 0;
    int destroyCalls = 0;
    int dtorCalls = 0;
    int unlinkCalls = 0;
    int leaveForceCalls = 0;
    int leaveNonForceCalls = 0;
    BYTE* worldPtr = nullptr;
    BYTE* bldPtr = nullptr;
    BYTE* leaveWithoutUnlinkCit = nullptr;
};

static V1822CrashMockState g_v1822CrashMock = {};

static void V1822MockVehClearOrig(BYTE*, unsigned char, unsigned char)
{
    ++g_v1822CrashMock.vehClearCalls;
}

static void V1822MockDemolishOrig(__int64, __int64, unsigned long long, unsigned long long,
                                  unsigned long long, unsigned long long, unsigned long long)
{
    ++g_v1822CrashMock.demolishCalls;
}

static void V1822MockUnlinkBldCitizens(void*, BYTE* bld)
{
    ++g_v1822CrashMock.unlinkCalls;
    // Simulate engine 0x17FE30 skipping citizens that have [cit+0x660] != 0 (0x871F53):
    // leave existing entries in BLD_VISITORS_OFFSET untouched so ScrubBuildingCitizensBeforeDtor
    // must drain them via RVA_FOREIGN_LABOR_STEP (r9b=1) and ClearStaleCitizenBackRefs.
    (void)bld;
}

static void V1822MockCitLeaveBld(void*, BYTE* cit, unsigned char, unsigned char forceIgnorePending, unsigned char)
{
    if (forceIgnorePending) {
        ++g_v1822CrashMock.leaveForceCalls;
    } else {
        ++g_v1822CrashMock.leaveNonForceCalls;
    }
    if (!forceIgnorePending || !cit || cit == g_v1822CrashMock.leaveWithoutUnlinkCit) {
        return;
    }
    uintptr_t zero = 0;
    *reinterpret_cast<uintptr_t*>(cit + CIT_WORK_BLD_OFFSET) = zero;
    *reinterpret_cast<uintptr_t*>(cit + CIT_SERVICE_BLD1_OFFSET) = zero;
}

static void V1822MockBuildingDtorOrig(BYTE*)
{
    ++g_v1822CrashMock.dtorCalls;
}

static void V1822MockDestroyBuildingOrig(void*, BYTE* bld, unsigned char)
{
    ++g_v1822CrashMock.destroyCalls;
    typedef void (*DtorFn)(BYTE*);
    reinterpret_cast<DtorFn>(g_mockExeBuffer + RVA_BUILDING_DTOR)(bld);
}

static int V1822MockInstallInlineHook(void* target, void* detour, void** outOrig,
                                      const unsigned char* expect, size_t expectLen, const char*)
{
    if (!target || !detour || !outOrig || !expect || expectLen == 0) return 0;
    if (memcmp(target, expect, expectLen) != 0) return 0;
    const uintptr_t rva = reinterpret_cast<const BYTE*>(target) - g_mockExeBuffer;
    if (rva == RVA_VEH_CLEAR_AND_PARK) {
        *outOrig = reinterpret_cast<void*>(&V1822MockVehClearOrig);
    } else if (rva == 0x181190u) { // HOOK_DEMOLISH_RVA
        *outOrig = reinterpret_cast<void*>(&V1822MockDemolishOrig);
    } else if (rva == RVA_DESTROY_BUILDING) {
        *outOrig = reinterpret_cast<void*>(&V1822MockDestroyBuildingOrig);
    } else if (rva == RVA_BUILDING_DTOR) {
        *outOrig = reinterpret_cast<void*>(&V1822MockBuildingDtorOrig);
    } else {
        return 0;
    }
    WriteAbsJmp12(reinterpret_cast<BYTE*>(target), detour);
    return 1;
}

struct ScopedExeRegionBackup {
    struct Slice { unsigned rva; std::vector<BYTE> orig; };
    std::vector<Slice> slices;
    void Save(unsigned rva, size_t len)
    {
        Slice s;
        s.rva = rva;
        s.orig.assign(g_mockExeBuffer + rva, g_mockExeBuffer + rva + len);
        slices.push_back(std::move(s));
    }
    ~ScopedExeRegionBackup()
    {
        for (const auto& s : slices) {
            memcpy(g_mockExeBuffer + s.rva, s.orig.data(), s.orig.size());
        }
    }
};

static std::string g_v1822CoreLogBuf;

static void V1822CoreLogSink(const char* fmt, ...)
{
    char buf[1024] = {};
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    g_v1822CoreLogBuf += buf;
    g_v1822CoreLogBuf += '\n';
}

struct ScopedCoreLogSink {
    void (*prev)(const char*, ...);
    explicit ScopedCoreLogSink(void (*next)(const char*, ...)) : prev(g_mockHost.log)
    {
        g_v1822CoreLogBuf.clear();
        g_mockHost.log = next;
    }
    ~ScopedCoreLogSink()
    {
        g_mockHost.log = prev;
        g_v1822CoreLogBuf.clear();
    }
    ScopedCoreLogSink(const ScopedCoreLogSink&) = delete;
    ScopedCoreLogSink& operator=(const ScopedCoreLogSink&) = delete;
};

} // namespace

static bool SubTest_V1822_CrashA_VehClearAndParkAndVectorGuard()
{
    ResetMockWorldMemory();
    HeldFrame_Reset();

    std::vector<BYTE> veh(0x1C30u, 0);
    *(unsigned*)(veh.data() + 0x04) = 991u;
    *(int32_t*)(veh.data() + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
    veh[VEH_RENDER_VISIBLE_OFFSET] = 1u;
    veh[VEH_WORKER_SIM_FLAG_OFFSET] = 1u;
    std::vector<BYTE*> vehList = { veh.data() };
    WriteMockVectorHeader(g_mockExeBuffer + 0xA317E8u, vehList);
    HeldFrame_OnSimTick(1);

    // 1. RestoreVehicleCopySeh refuses HeapPointer(before)->0, 0->HeapPointer(now),
    //    and shrunk std::vector {begin, end, cap} interior end change (STOPS_LIST +0x638..+0x648).
    std::vector<BYTE> heapA(64, 0x11);
    std::vector<BYTE> heapB(64, 0x22);
    std::vector<BYTE> stopsBuf(64, 0x33);

    // 1a. HeapPointer(before) -> 0 must refuse and NOT restore freed pointer
    *(BYTE**)(veh.data() + 0x4F0u) = heapA.data();
    HeldFrameDiagStats stBefore = {}, stAfter = {};
    HeldFrame_GetDiagStats(&stBefore);
    bool cleanA = HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8u, 0.0f, [](void* ud) {
        BYTE* v = reinterpret_cast<BYTE*>(ud);
        *(BYTE**)(v + 0x4F0u) = nullptr;
    }, veh.data());
    HeldFrame_GetDiagStats(&stAfter);
    TEST_CHECK(!cleanA);
    TEST_CHECK(stAfter.restoreRefusals == stBefore.restoreRefusals + 1);
    TEST_CHECK(*(BYTE**)(veh.data() + 0x4F0u) == nullptr);

    // 1b. 0 -> HeapPointer(now) must refuse and NOT clobber newly allocated pointer
    *(BYTE**)(veh.data() + 0x528u) = nullptr;
    stBefore = stAfter;
    struct ZeroToHeapCtx { BYTE* v; BYTE* ptr; } zCtx = { veh.data(), heapB.data() };
    bool cleanB = HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8u, 0.0f, [](void* ud) {
        auto* c = reinterpret_cast<ZeroToHeapCtx*>(ud);
        *(BYTE**)(c->v + 0x528u) = c->ptr;
    }, &zCtx);
    HeldFrame_GetDiagStats(&stAfter);
    TEST_CHECK(!cleanB);
    TEST_CHECK(stAfter.restoreRefusals == stBefore.restoreRefusals + 1);
    TEST_CHECK(*(BYTE**)(veh.data() + 0x528u) == heapB.data());

    // 1c. Shrunk std::vector interior end pointer (+0x638 begin, +0x640 end, +0x648 cap) must refuse
    *(BYTE**)(veh.data() + 0x638u) = stopsBuf.data();
    *(BYTE**)(veh.data() + 0x640u) = stopsBuf.data() + 24;
    *(BYTE**)(veh.data() + 0x648u) = stopsBuf.data() + 64;
    stBefore = stAfter;
    struct VecShrinkCtx { BYTE* v; BYTE* buf; } vsCtx = { veh.data(), stopsBuf.data() };
    bool cleanC = HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8u, 0.0f, [](void* ud) {
        auto* c = reinterpret_cast<VecShrinkCtx*>(ud);
        *(BYTE**)(c->v + 0x640u) = c->buf; // shrink end to begin
    }, &vsCtx);
    HeldFrame_GetDiagStats(&stAfter);
    TEST_CHECK(!cleanC);
    TEST_CHECK(stAfter.restoreRefusals == stBefore.restoreRefusals + 1);
    TEST_CHECK(*(BYTE**)(veh.data() + 0x640u) == stopsBuf.data());

    // 2. RVA_VEH_CLEAR_AND_PARK (0x6F09F0) hook bypasses ONLY while VehicleGuard is active
    struct VerifySiteBytes { unsigned rva; unsigned char bytes[24]; size_t size; };
    static const VerifySiteBytes kSites[] = {
        { 0x87E5D0, { 0x48, 0x8b, 0xc4, 0x48, 0x89, 0x48, 0x08, 0x55, 0x53, 0x41, 0x54, 0x41, 0x55, 0x41, 0x57, 0x48, 0x8d, 0xa8, 0x98, 0xfc, 0xff, 0xff }, 22 },
        { 0x27470E, { 0x48, 0x8d, 0x0d, 0x0b, 0xa8, 0x7a, 0x00, 0xe8 }, 8 },
        { 0x41BD8D, { 0x48, 0x8b, 0x85, 0xd0, 0x28, 0x01, 0x00, 0x48, 0x2b, 0x85, 0xc8, 0x28, 0x01, 0x00 }, 14 },
        { 0x41BEB9, { 0x41, 0x0f, 0xb6, 0xd7, 0xe8, 0x1e, 0x64, 0x28, 0x00 }, 9 },
        { 0x6A238E, { 0x80, 0xb9, 0x18, 0x14, 0x00, 0x00, 0x00 }, 7 },
        { 0x6A239B, { 0x48, 0x8b, 0x89, 0x98, 0x03, 0x00, 0x00 }, 7 },
        { 0x6A2403, { 0x48, 0x8b, 0x9e, 0xa8, 0x03, 0x00, 0x00, 0x48, 0x2b, 0x9e, 0xa0 }, 11 },
        { 0x69FE09, { 0x80, 0xb9, 0x18, 0x14, 0x00, 0x00, 0x00 }, 7 },
        { 0x6AE79E, { 0x48, 0x8b, 0xb1, 0xa0, 0x04, 0x00, 0x00, 0x49, 0x8b, 0xd8, 0x44, 0x0f, 0xb6, 0xe2, 0x4c, 0x8b, 0xf1, 0x80, 0xbe, 0x18, 0x14, 0x00, 0x00, 0x00 }, 24 },
        { RVA_VEH_CLEAR_AND_PARK, { 0x4C, 0x8B, 0xDC, 0x55, 0x53, 0x49, 0x8D, 0xAB, 0xA8, 0xFB, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0x48, 0x05, 0x00, 0x00 }, 19 },
    };
    ScopedExeRegionBackup exeBackup;
    for (const auto& s : kSites) {
        exeBackup.Save(s.rva, s.size);
        memcpy(g_mockExeBuffer + s.rva, s.bytes, s.size);
    }

    TsmHost hookHost = g_mockHost;
    hookHost.installInlineHook = &V1822MockInstallInlineHook;
    HeldFrame_Bind(&hookHost);
    g_v1822CrashMock = {};

    TEST_CHECK(HeldFrame_Verify());
    typedef void (*VehClearFn)(BYTE*, unsigned char, unsigned char);
    auto clearFn = reinterpret_cast<VehClearFn>(g_mockExeBuffer + RVA_VEH_CLEAR_AND_PARK);

    // Outside VehicleGuard -> runs original
    clearFn(veh.data(), 1, 0);
    TEST_CHECK(g_v1822CrashMock.vehClearCalls == 1);

    // Inside VehicleGuard -> bypassed (prevents 0x6F09F0 -> 0x124C10 heap corruption on held frame)
    TEST_CHECK(HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8u, 0.0f, [](void* ud) {
        BYTE* v = reinterpret_cast<BYTE*>(ud);
        reinterpret_cast<VehClearFn>(g_mockExeBuffer + RVA_VEH_CLEAR_AND_PARK)(v, 1, 0);
    }, veh.data()));
    TEST_CHECK(g_v1822CrashMock.vehClearCalls == 1);

    // Outside again -> runs original
    clearFn(veh.data(), 1, 0);
    TEST_CHECK(g_v1822CrashMock.vehClearCalls == 2);

    HeldFrame_Bind(&g_mockHost);
    HeldFrame_Reset();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1822_CrashB_DestroyBuildingCitizenScrub()
{
    ResetMockWorldMemory();
    SaveSync_SetTestWorldLoadInProgress(false);

    static const unsigned char kDemolishExp[15] = {
        0x48, 0x8B, 0xC4, 0x44, 0x88, 0x48, 0x20, 0x44, 0x88, 0x40, 0x18, 0x48, 0x89, 0x50, 0x10
    };
    static const unsigned char kDestroyBldExp[15] = {
        0x48, 0x8B, 0xC4, 0x44, 0x88, 0x40, 0x18, 0x48, 0x89, 0x48, 0x08, 0x55, 0x53, 0x56, 0x57
    };
    static const unsigned char kBldDtorExp[15] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20
    };
    ScopedExeRegionBackup exeBackup;
    exeBackup.Save(0x181190u, 15);
    exeBackup.Save(RVA_DESTROY_BUILDING, 15);
    exeBackup.Save(RVA_BUILDING_DTOR, 15);
    exeBackup.Save(RVA_UNLINK_BLD_CITIZENS, 12);
    exeBackup.Save(RVA_FOREIGN_LABOR_STEP, 12);

    memcpy(g_mockExeBuffer + 0x181190u, kDemolishExp, 15);
    memcpy(g_mockExeBuffer + RVA_DESTROY_BUILDING, kDestroyBldExp, 15);
    memcpy(g_mockExeBuffer + RVA_BUILDING_DTOR, kBldDtorExp, 15);
    WriteAbsJmp12(g_mockExeBuffer + RVA_UNLINK_BLD_CITIZENS, reinterpret_cast<void*>(&V1822MockUnlinkBldCitizens));
    WriteAbsJmp12(g_mockExeBuffer + RVA_FOREIGN_LABOR_STEP, reinterpret_cast<void*>(&V1822MockCitLeaveBld));

    TsmHost hookHost = g_mockHost;
    hookHost.installInlineHook = &V1822MockInstallInlineHook;
    DemolishHook_Bind(&hookHost);
    TEST_CHECK(InstallDemolishHook());

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE*> worldBlds = { bld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, worldBlds);

    std::vector<BYTE> cit1(0x700u, 0);
    std::vector<BYTE> cit2(0x700u, 0);
    *reinterpret_cast<uintptr_t*>(cit1.data() + CIT_PENDING_TASK_OFFSET) = 0x1234ull;
    *reinterpret_cast<BYTE**>(cit1.data() + CIT_WORK_BLD_OFFSET) = bld.data();
    *reinterpret_cast<BYTE**>(cit1.data() + CIT_SERVICE_BLD1_OFFSET) = bld.data();

    *reinterpret_cast<uintptr_t*>(cit2.data() + CIT_PENDING_TASK_OFFSET) = 0x5678ull;
    *reinterpret_cast<BYTE**>(cit2.data() + CIT_CUR_BLD_OFFSET) = bld.data();
    *reinterpret_cast<BYTE**>(cit2.data() + CIT_SERVICE_BLD2_OFFSET) = bld.data();
    *reinterpret_cast<BYTE**>(cit2.data() + CIT_DEST_BLD_OFFSET) = bld.data();

    std::vector<BYTE*> bldWorkers = { cit1.data() };
    std::vector<BYTE*> bldVisitors = { cit2.data() };
    WriteMockVectorHeader(bld.data() + BLD_WORKERS_OFFSET, bldWorkers);
    WriteMockVectorHeader(bld.data() + BLD_VISITORS_OFFSET, bldVisitors);

    // 1. Live runtime DestroyBuilding -> HookedBuildingDtor scrubs both citizens (r9b=1 + ClearStaleCitizenBackRefs)
    g_v1822CrashMock = {};
    g_v1822CrashMock.leaveWithoutUnlinkCit = cit2.data();
    typedef void (*DestroyFn)(void*, BYTE*, unsigned char);
    typedef void (*DtorFn)(BYTE*);
    reinterpret_cast<DestroyFn>(g_mockExeBuffer + RVA_DESTROY_BUILDING)(world, bld.data(), 1);
    TEST_CHECK(g_v1822CrashMock.destroyCalls == 1);
    TEST_CHECK(g_v1822CrashMock.dtorCalls == 1);
    TEST_CHECK(g_v1822CrashMock.unlinkCalls == 1);
    TEST_CHECK(g_v1822CrashMock.leaveForceCalls == 2);
    TEST_CHECK(g_v1822CrashMock.leaveNonForceCalls == 0);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(cit1.data() + CIT_WORK_BLD_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(cit1.data() + CIT_SERVICE_BLD1_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(cit2.data() + CIT_CUR_BLD_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(cit2.data() + CIT_SERVICE_BLD2_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(cit2.data() + CIT_DEST_BLD_OFFSET) == 0);

    // 2. Direct BuildingDtor outside DestroyBuilding (e.g., 0x2B102A world unload) MUST skip citizen scrub
    *reinterpret_cast<BYTE**>(cit1.data() + CIT_WORK_BLD_OFFSET) = bld.data();
    g_v1822CrashMock = {};
    reinterpret_cast<DtorFn>(g_mockExeBuffer + RVA_BUILDING_DTOR)(bld.data());
    TEST_CHECK(g_v1822CrashMock.dtorCalls == 1);
    TEST_CHECK(g_v1822CrashMock.unlinkCalls == 0);
    TEST_CHECK(g_v1822CrashMock.leaveForceCalls == 0);
    TEST_CHECK(*reinterpret_cast<BYTE**>(cit1.data() + CIT_WORK_BLD_OFFSET) == bld.data());

    // 3. DestroyBuilding while SaveSync_IsWorldLoadInProgress() or !SafeIsWorldLoaded MUST skip scrub
    SaveSync_SetTestWorldLoadInProgress(true);
    g_v1822CrashMock = {};
    reinterpret_cast<DestroyFn>(g_mockExeBuffer + RVA_DESTROY_BUILDING)(world, bld.data(), 1);
    TEST_CHECK(g_v1822CrashMock.dtorCalls == 1);
    TEST_CHECK(g_v1822CrashMock.unlinkCalls == 0);
    TEST_CHECK(g_v1822CrashMock.leaveForceCalls == 0);
    TEST_CHECK(*reinterpret_cast<BYTE**>(cit1.data() + CIT_WORK_BLD_OFFSET) == bld.data());
    SaveSync_SetTestWorldLoadInProgress(false);

    *(uintptr_t*)(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA) = 0;
    *(uintptr_t*)(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA + 8) = 0;
    g_v1822CrashMock = {};
    reinterpret_cast<DestroyFn>(g_mockExeBuffer + RVA_DESTROY_BUILDING)(world, bld.data(), 1);
    TEST_CHECK(g_v1822CrashMock.dtorCalls == 1);
    TEST_CHECK(g_v1822CrashMock.unlinkCalls == 0);
    TEST_CHECK(g_v1822CrashMock.leaveForceCalls == 0);

    DemolishHook_Bind(&g_mockHost);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1822_AuditCrashAndDesyncDiagnostics()
{
    ResetMockWorldMemory();
    HeldFrame_Reset();

    // 1. HeldFrame P0 #2: sub-4GB/decommitted ptr classification, two-pass atomic refusal,
    //    restore_refused log (0 logs when clean, logged when >0), and ClearParkSkipped test helper.
    {
        std::vector<BYTE> veh(0x1C30u, 0);
        *(unsigned*)(veh.data() + 0x04) = 991u;
        *(int32_t*)(veh.data() + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
        veh[VEH_RENDER_VISIBLE_OFFSET] = 1u;
        veh[VEH_WORKER_SIM_FLAG_OFFSET] = 1u;
        std::vector<BYTE*> vehList = { veh.data() };
        WriteMockVectorHeader(g_mockExeBuffer + 0xA317E8u, vehList);
        HeldFrame_OnSimTick(1);

        // 1a. Sub-4GB VirtualAlloc pointer (hint scan) + decommitted VirtualFree pointer
        void* lowPtr = nullptr;
        for (uintptr_t hint = 0x40000000ull; hint <= 0x7E000000ull; hint += 0x01000000ull) {
            lowPtr = VirtualAlloc(reinterpret_cast<void*>(hint), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (lowPtr && reinterpret_cast<uintptr_t>(lowPtr) <= 0xFFFFFFFFull) break;
            if (lowPtr) { VirtualFree(lowPtr, 0, MEM_RELEASE); lowPtr = nullptr; }
        }
        void* freedPtr = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        TEST_CHECK(freedPtr != nullptr);
        const uintptr_t freedAddr = reinterpret_cast<uintptr_t>(freedPtr);
        if (freedPtr) {
            *reinterpret_cast<uint64_t*>(freedPtr) = 0xDEADBEEFull;
            VirtualFree(freedPtr, 0, MEM_RELEASE);
        }

        std::vector<BYTE> beforeBuf(0x1C30u, 0), curBuf(0x1C30u, 0);
        *reinterpret_cast<uintptr_t*>(beforeBuf.data() + 0x4F0u) = freedAddr;
        *reinterpret_cast<uintptr_t*>(curBuf.data() + 0x4F0u) = 0u;
        const char* freedReason = HeldFrame_ClassifyQwordRefusalForTest(curBuf.data(), beforeBuf.data(), 0x4F0u);
        TEST_CHECK(freedReason != nullptr && strcmp(freedReason, "ptr_to_null") == 0);
        if (lowPtr) {
            *reinterpret_cast<void**>(beforeBuf.data() + 0x528u) = nullptr;
            *reinterpret_cast<void**>(curBuf.data() + 0x528u) = lowPtr;
            const char* lowReason = HeldFrame_ClassifyQwordRefusalForTest(curBuf.data(), beforeBuf.data(), 0x528u);
            TEST_CHECK(lowReason != nullptr && strcmp(lowReason, "null_to_ptr") == 0);
            VirtualFree(lowPtr, 0, MEM_RELEASE);
        }

        // 1b. Clean restore emits 0 restore_refused logs
        ScopedCoreLogSink logSink(&V1822CoreLogSink);
        HeldFrame_Bind(&g_mockHost);
        *(uint64_t*)(veh.data() + 0x100u) = 0x1122334455667788ull;
        TEST_CHECK(HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8u, 0.0f, [](void* ud) {
            BYTE* v = reinterpret_cast<BYTE*>(ud);
            *(uint64_t*)(v + 0x100u) = 0x2233445566778899ull;
        }, veh.data()));
        TEST_CHECK(*(uint64_t*)(veh.data() + 0x100u) == 0x1122334455667788ull);
        TEST_CHECK(g_v1822CoreLogBuf.find("[HELD_FRAME] restore_refused") == std::string::npos);

        // 1c. Two-pass atomic refusal: freedAddr->0 refusal leaves concurrent scalar change untouched
        *reinterpret_cast<uintptr_t*>(veh.data() + 0x4F0u) = freedAddr;
        *(uint64_t*)(veh.data() + 0x100u) = 0x1122334455667788ull;
        TEST_CHECK(!HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8u, 0.0f, [](void* ud) {
            BYTE* v = reinterpret_cast<BYTE*>(ud);
            *(uint64_t*)(v + 0x100u) = 0xAABBCCDDEEFF0011ull;
            *(void**)(v + 0x4F0u) = nullptr;
        }, veh.data()));
        TEST_CHECK(*(uint64_t*)(veh.data() + 0x100u) == 0xAABBCCDDEEFF0011ull);
        TEST_CHECK(g_v1822CoreLogBuf.find("[HELD_FRAME] restore_refused veh=991 off=0x4F0") != std::string::npos);

        // 1d. HeldFrame_TestClearParkBypass toggles ClearParkSkipped counter
        HeldFrameDiagStats hf0 = {}, hf1 = {}, hf2 = {};
        HeldFrame_GetDiagStats(&hf0);
        HeldFrame_TestClearParkBypass(true);
        HeldFrame_GetDiagStats(&hf1);
        HeldFrame_TestClearParkBypass(false);
        HeldFrame_GetDiagStats(&hf2);
        TEST_CHECK(hf1.clearParkSkipped == hf0.clearParkSkipped + 1ULL);
        TEST_CHECK(hf2.clearParkSkipped == hf1.clearParkSkipped);
    }

    // 2. DemolishHook P1 #4: CIT_HOME_BUILDING_OFFSET scrub, page-boundary vec end, unreadable cit, dtor_scrub log
    {
        static const unsigned char kDemolishExp[15] = {
            0x48, 0x8B, 0xC4, 0x44, 0x88, 0x48, 0x20, 0x44, 0x88, 0x40, 0x18, 0x48, 0x89, 0x50, 0x10
        };
        static const unsigned char kDestroyBldExp[15] = {
            0x48, 0x8B, 0xC4, 0x44, 0x88, 0x40, 0x18, 0x48, 0x89, 0x48, 0x08, 0x55, 0x53, 0x56, 0x57
        };
        static const unsigned char kBldDtorExp[15] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20
        };
        ScopedExeRegionBackup exeBackup;
        exeBackup.Save(0x181190u, 15);
        exeBackup.Save(RVA_DESTROY_BUILDING, 15);
        exeBackup.Save(RVA_BUILDING_DTOR, 15);
        exeBackup.Save(RVA_UNLINK_BLD_CITIZENS, 12);
        exeBackup.Save(RVA_FOREIGN_LABOR_STEP, 12);
        memcpy(g_mockExeBuffer + 0x181190u, kDemolishExp, 15);
        memcpy(g_mockExeBuffer + RVA_DESTROY_BUILDING, kDestroyBldExp, 15);
        memcpy(g_mockExeBuffer + RVA_BUILDING_DTOR, kBldDtorExp, 15);
        WriteAbsJmp12(g_mockExeBuffer + RVA_UNLINK_BLD_CITIZENS, reinterpret_cast<void*>(&V1822MockUnlinkBldCitizens));
        WriteAbsJmp12(g_mockExeBuffer + RVA_FOREIGN_LABOR_STEP, reinterpret_cast<void*>(&V1822MockCitLeaveBld));

        ScopedCoreLogSink logSink(&V1822CoreLogSink);
        TsmHost hookHost = g_mockHost;
        hookHost.installInlineHook = &V1822MockInstallInlineHook;
        DemolishHook_Bind(&hookHost);
        TEST_CHECK(InstallDemolishHook());

        BYTE* world = g_mockExeBuffer + WORLD_RVA;
        std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
        *reinterpret_cast<int*>(bld.data()) = 4242;
        std::vector<BYTE*> worldBlds = { bld.data() };
        WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, worldBlds);

        // Two-page region where page 2 is PAGE_NOACCESS; vec straddles boundary
        BYTE* twoPages = reinterpret_cast<BYTE*>(VirtualAlloc(nullptr, 2u * 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        BYTE* badCitPage = reinterpret_cast<BYTE*>(VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        TEST_CHECK(twoPages != nullptr && badCitPage != nullptr);
        DWORD oldProt = 0;
        if (twoPages) {
            TEST_CHECK(VirtualProtect(twoPages + 4096u, 4096u, PAGE_NOACCESS, &oldProt) != FALSE);
        }
        if (badCitPage) {
            TEST_CHECK(VirtualProtect(badCitPage, 4096u, PAGE_NOACCESS, &oldProt) != FALSE);
        }
        std::vector<BYTE> citGood(0x700u, 0);
        *reinterpret_cast<uintptr_t*>(citGood.data() + CIT_PENDING_TASK_OFFSET) = 0x7777ull;
        *reinterpret_cast<BYTE**>(citGood.data() + CIT_HOME_BUILDING_OFFSET) = bld.data();
        *reinterpret_cast<BYTE**>(citGood.data() + CIT_DEST_BLD_OFFSET) = bld.data();

        BYTE** vecStart = reinterpret_cast<BYTE**>(twoPages + 4096u - 16u);
        vecStart[0] = citGood.data();
        vecStart[1] = badCitPage;
        *reinterpret_cast<BYTE***>(bld.data() + BLD_RESIDENTS_OFFSET) = vecStart;
        *reinterpret_cast<BYTE***>(bld.data() + BLD_RESIDENTS_OFFSET + 8) = vecStart + 4; // ends inside PAGE_NOACCESS

        const unsigned long long scrubBefore = DemolishHook_GetScrubbedCitsCount();
        g_v1822CrashMock = {};
        g_v1822CrashMock.leaveWithoutUnlinkCit = citGood.data();
        typedef void (*DestroyFn)(void*, BYTE*, unsigned char);
        reinterpret_cast<DestroyFn>(g_mockExeBuffer + RVA_DESTROY_BUILDING)(world, bld.data(), 1);

        TEST_CHECK(*reinterpret_cast<uintptr_t*>(citGood.data() + CIT_HOME_BUILDING_OFFSET) == 0);
        TEST_CHECK(*reinterpret_cast<uintptr_t*>(citGood.data() + CIT_DEST_BLD_OFFSET) == 0);
        TEST_CHECK(DemolishHook_GetScrubbedCitsCount() == scrubBefore + 1ULL);
        TEST_CHECK(g_v1822CoreLogBuf.find("[DEMOLISH] dtor_scrub bldIdx=0 bldId=4242") != std::string::npos);

        if (twoPages) VirtualFree(twoPages, 0, MEM_RELEASE);
        if (badCitPage) VirtualFree(badCitPage, 0, MEM_RELEASE);
        DemolishHook_Bind(&g_mockHost);
    }

    // 3. StateHash P2 #8 & DESYNC_DUMP[bld_bucket/bld_tail/net_bucket/net_bucket_skip] + 100.0 quantization parity
    {
        ResetMockWorldMemory();
        BYTE* world = g_mockExeBuffer + WORLD_RVA;
        const size_t kLargeBlds = 1665u;
        std::vector<BYTE> bldsPool(kLargeBlds * BUILDING_STRUCT_BYTES, 0);
        std::vector<BYTE*> bldPtrs(kLargeBlds, nullptr);
        std::vector<BYTE> wrkStub(0x64u, 0);
        std::vector<BYTE*> twoWorkers = { wrkStub.data(), wrkStub.data() };
        for (size_t i = 0; i < kLargeBlds; ++i) {
            BYTE* b = bldsPool.data() + i * BUILDING_STRUCT_BYTES;
            *(int*)b = static_cast<int>(1000u + i);
            *(float*)(b + BLD_PROGRESS_OFFSET) = ((i % 4u) == 0u) ? 0.5f : 1.0f;
            *(float*)(b + BLD_PRODUCED_OFFSET) = 2.5004f;
            WriteMockVectorHeader(b + BLD_WORKERS_OFFSET, twoWorkers);
            bldPtrs[i] = b;
        }
        WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldPtrs);

        // 1100 ROAD nodes & 1100 ROAD segments (> 16 buckets of 64 -> triggers net_bucket_skip)
        const size_t kNetItems = 1100u;
        std::vector<BYTE> nodePool(kNetItems * 32u, 0);
        std::vector<BYTE*> nodePtrs(kNetItems, nullptr);
        std::vector<BYTE> segPool(kNetItems * 0x200u, 0);
        std::vector<BYTE*> segPtrs(kNetItems, nullptr);
        for (size_t i = 0; i < kNetItems; ++i) {
            BYTE* np = nodePool.data() + i * 32u;
            *(float*)(np + 4) = 10.0f + static_cast<float>(i);
            nodePtrs[i] = np;
            BYTE* sp = segPool.data() + i * 0x200u;
            sp[SEG_TYPE_OFFSET] = 1;
            *(short*)(sp + SEG_DIRECTION_OFFSET) = 0;
            *(BYTE**)(sp + 0x20u) = np;
            *(BYTE**)(sp + 0x28u) = np;
            segPtrs[i] = sp;
        }
        std::vector<BYTE> roadMgr(0x400u, 0);
        WriteMockVectorHeader(roadMgr.data() + NET_NODES_OFFSET, nodePtrs);
        WriteMockVectorHeader(roadMgr.data() + MGR_SEGMENTS_BEGIN_OFFSET, segPtrs);
        *(BYTE**)(world + 0xF840u) = roadMgr.data();

        ScopedCoreLogSink logSink(&V1822CoreLogSink);
        StateHash_Bind(&g_mockHost);
        StateHash_LogDesyncBreakdown("bld networks", 42ULL);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[bld_bucket] t=42 range=0..127 n=128 active=128 wrkSum=256 inProgressCnt=32 prodSum=") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[bld_tail] t=42") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[net] t=42 i=0 off=0xF840 name=ROAD nodes=1100 segs=1100") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[net_bucket] t=42 net=ROAD kind=node range=0..63 n=64") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[net_bucket_skip] t=42 net=ROAD kind=node skippedBuckets=2 total=1100") != std::string::npos);

        // Extract first bld_bucket progH for 2.5004f and verify identical progH for 2.5000f (100.0 quantization)
        const size_t p1 = g_v1822CoreLogBuf.find("DESYNC_DUMP[bld_bucket] t=42 range=0..127");
        TEST_CHECK(p1 != std::string::npos);
        const size_t ph1 = g_v1822CoreLogBuf.find("progH=", p1);
        TEST_CHECK(ph1 != std::string::npos);
        const std::string progHashA = g_v1822CoreLogBuf.substr(ph1, 22);

        for (size_t i = 0; i < kLargeBlds; ++i) {
            *(float*)(bldPtrs[i] + BLD_PRODUCED_OFFSET) = 2.5000f;
        }
        g_v1822CoreLogBuf.clear();
        StateHash_LogDesyncBreakdown("bld networks", 43ULL);
        const size_t p2 = g_v1822CoreLogBuf.find("DESYNC_DUMP[bld_bucket] t=43 range=0..127");
        TEST_CHECK(p2 != std::string::npos);
        const size_t ph2 = g_v1822CoreLogBuf.find("progH=", p2);
        TEST_CHECK(ph2 != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.substr(ph2, 22) == progHashA);
    }

    ResetMockWorldMemory();
    HeldFrame_Reset();
    return true;
}

bool Test_V1822_CrashFixes()
{
    printf("    [V1822-1a: Crash A (0x6F09F0 HeldFrame bypass & RestoreVehicleCopySeh pointer/vector guards)] ...\n");
    fflush(stdout);
    if (!SubTest_V1822_CrashA_VehClearAndParkAndVectorGuard()) return false;

    printf("    [V1822-1b: Crash B (DestroyBuilding 0x17B600 / BuildingDtor 0x17D500 citizen scrub & unload guard)] ...\n");
    fflush(stdout);
    if (!SubTest_V1822_CrashB_DestroyBuildingCitizenScrub()) return false;

    printf("    [V1822-1c: Audit #2/#4/#8 HeldFrame two-pass/sub-4GB/ClearParkSkipped, DemolishHook page-bound/CIT_HOME, DESYNC_DUMP buckets] ...\n");
    fflush(stdout);
    if (!SubTest_V1822_AuditCrashAndDesyncDiagnostics()) return false;

    return true;
}

namespace {

struct V1823LoadScopeTracker {
    bool inLoadSawLoading;
    bool inLoadSawLoadCall;
    bool inLoadSawScreenActive;
    bool afterLoadBeforeStopSawLoading;
    bool afterLoadBeforeStopSawLoadCall;
    bool afterLoadBeforeStopSawScreenActive;
};

static V1823LoadScopeTracker g_v1823LoadScope = {};

static void V1823MockLoadWorldBody()
{
    g_v1823LoadScope.inLoadSawLoading = Determinism_WorldLoading();
    g_v1823LoadScope.inLoadSawLoadCall = Determinism_InLoadWorldCall();
    g_v1823LoadScope.inLoadSawScreenActive = Determinism_IsLoadingScreenActiveForTest();
}

static void V1823AfterLoadBeforeStopScreen()
{
    g_v1823LoadScope.afterLoadBeforeStopSawLoading = Determinism_WorldLoading();
    g_v1823LoadScope.afterLoadBeforeStopSawLoadCall = Determinism_InLoadWorldCall();
    g_v1823LoadScope.afterLoadBeforeStopSawScreenActive = Determinism_IsLoadingScreenActiveForTest();
}

} // namespace

bool Test_V1823_LoadingScreenPostLoadRaceGuard()
{
    printf("    [V1823-2b: C3DDLL64 post-load render-sync race guard (StartLoadingScreen..StopLoadingScreen)] ...\n");
    fflush(stdout);

    ResetMockWorldMemory();
    Determinism_Bind(&g_mockHost);
    Determinism_SetSessionLoadPendingForTest(false);
    TEST_CHECK(!Determinism_IsLoadingScreenActiveForTest());
    TEST_CHECK(!Determinism_WorldLoading());

    g_v1823LoadScope = {};
    Determinism_RunLoadingScreenScopeForTest(&V1823MockLoadWorldBody, &V1823AfterLoadBeforeStopScreen);

    TEST_CHECK(g_v1823LoadScope.inLoadSawLoading);
    TEST_CHECK(g_v1823LoadScope.inLoadSawLoadCall);
    TEST_CHECK(g_v1823LoadScope.inLoadSawScreenActive);

    // Crucial post-load window (after HookedLoadWorld returned, before StopLoadingScreen joins 0x4D23B0):
    TEST_CHECK(!g_v1823LoadScope.afterLoadBeforeStopSawLoadCall);
    TEST_CHECK(g_v1823LoadScope.afterLoadBeforeStopSawScreenActive);
    TEST_CHECK(g_v1823LoadScope.afterLoadBeforeStopSawLoading);

    // After StopLoadingScreen returns, loading flags are cleared cleanly
    TEST_CHECK(!Determinism_IsLoadingScreenActiveForTest());
    TEST_CHECK(!Determinism_WorldLoading());
    return true;
}

namespace {

static std::vector<BYTE*> g_perfViewSubmittedAgents;

static void* __fastcall PerfMockNodePosition(void* node, float* out)
{
    if (out && node) {
        out[0] = *reinterpret_cast<const float*>(node);
        out[1] = 0.0f;
        out[2] = 0.0f;
    }
    return out;
}

static float __fastcall PerfMockCamZDistance(void* /*cam*/, float* pos)
{
    return pos ? pos[0] : 1.0e30f;
}

static BYTE* __fastcall PerfMockGetFragment(void* /*models*/, int /*model*/, int /*var*/)
{
    return nullptr;
}

static BYTE* __fastcall PerfMockGetNode(void* /*tree*/, int /*idx*/)
{
    return nullptr;
}

static void __fastcall PerfMockDrawAgents(void* /*unused*/, void* headerPtr)
{
    g_perfViewSubmittedAgents.clear();
    if (!headerPtr) return;
    BYTE** const* hdr = reinterpret_cast<BYTE** const*>(headerPtr);
    if (hdr[0] && hdr[1] && hdr[1] >= hdr[0]) {
        g_perfViewSubmittedAgents.assign(hdr[0], hdr[1]);
    }
}

} // namespace

static bool SubTest_Perf_StateHashRawNetSpaceAndUtilityCache()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Determinism_SetActiveForTest(false);
    Determinism_SetSessionRunningForTest(false);
    Determinism_SetStepCountForTest(2);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Resource table with 20 resources (> 16 triggers trustRangeNegative in TransientUtilCache)
    std::vector<BYTE> resA(20u * WORLD_RESOURCE_STRIDE, 0u);
    std::vector<BYTE> resB(20u * WORLD_RESOURCE_STRIDE, 0u);
    const char* kUtils[4] = { "eletric", "water", "usagewater", "heat" };
    for (int k = 0; k < 4; ++k) {
        strcpy_s(reinterpret_cast<char*>(resA.data() + static_cast<size_t>(k) * WORLD_RESOURCE_STRIDE), 32u, kUtils[k]);
        strcpy_s(reinterpret_cast<char*>(resB.data() + static_cast<size_t>(k) * WORLD_RESOURCE_STRIDE), 32u, kUtils[k]);
    }
    strcpy_s(reinterpret_cast<char*>(resA.data() + 4u * WORLD_RESOURCE_STRIDE), 32u, "steel");
    strcpy_s(reinterpret_cast<char*>(resB.data() + 4u * WORLD_RESOURCE_STRIDE), 32u, "steel");
    for (size_t i = 5u; i < 20u; ++i) {
        char buf[32] = {};
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "mat_%zu", i);
        strcpy_s(reinterpret_cast<char*>(resA.data() + i * WORLD_RESOURCE_STRIDE), 32u, buf);
        strcpy_s(reinterpret_cast<char*>(resB.data() + i * WORLD_RESOURCE_STRIDE), 32u, buf);
    }
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET) = resA.data();
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET + 8u) = resA.data() + resA.size();

    // Building with 5 storage slots (4 transient utilities + 1 real steel)
    struct CargoSlot { const char* res; float amt; float pad; };
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> slotsBuf(5u * BLD_STORAGE_SLOT_SIZE, 0u);
    std::vector<CargoSlot> entries(5u);
    for (size_t s = 0; s < 5u; ++s) {
        entries[s].res = reinterpret_cast<const char*>(resA.data() + s * WORLD_RESOURCE_STRIDE);
        entries[s].amt = (s < 4u) ? (10.0f + static_cast<float>(s)) : 42.5f;
        entries[s].pad = 0.0f;
        BYTE* sl = slotsBuf.data() + s * BLD_STORAGE_SLOT_SIZE;
        *reinterpret_cast<BYTE**>(sl + 0x00u) = reinterpret_cast<BYTE*>(&entries[s]);
        *reinterpret_cast<BYTE**>(sl + 0x08u) = reinterpret_cast<BYTE*>(&entries[s] + 1);
    }
    *reinterpret_cast<int*>(bld.data()) = 101;
    *reinterpret_cast<float*>(bld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *reinterpret_cast<BYTE**>(bld.data() + BLD_STORAGE_OFFSET) = slotsBuf.data();
    *reinterpret_cast<BYTE**>(bld.data() + BLD_STORAGE_OFFSET + 8u) = slotsBuf.data() + slotsBuf.size();
    std::vector<BYTE*> bldVec = { bld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    // 2. Network managers (ROAD at 0xF840, RAIL at 0xF850) with raw node/segment reads + fault isolation
    std::vector<BYTE> roadMgr(0x400u, 0u), railMgr(0x400u, 0u);
    std::vector<BYTE> n0(32u, 0u), n1(32u, 0u), n2(32u, 0u);
    *reinterpret_cast<float*>(n0.data() + 4u) = 10.0f;
    *reinterpret_cast<float*>(n0.data() + 8u) = 20.0f;
    *reinterpret_cast<float*>(n0.data() + 12u) = 30.0f;
    *reinterpret_cast<float*>(n1.data() + 4u) = 40.0f;
    *reinterpret_cast<float*>(n2.data() + 4u) = 55.0f;
    std::vector<BYTE*> roadNodes = { n0.data(), n1.data() };
    std::vector<BYTE*> railNodes = { n2.data() };
    std::vector<BYTE> seg0(0x200u, 0u), seg1(0x200u, 0u);
    seg0[SEG_TYPE_OFFSET] = 3;
    *reinterpret_cast<short*>(seg0.data() + SEG_DIRECTION_OFFSET) = 1;
    *reinterpret_cast<BYTE**>(seg0.data() + 0x20u) = n0.data();
    *reinterpret_cast<BYTE**>(seg0.data() + 0x28u) = n1.data();
    seg1[SEG_TYPE_OFFSET] = 7;
    *reinterpret_cast<BYTE**>(seg1.data() + 0x20u) = n2.data();
    *reinterpret_cast<BYTE**>(seg1.data() + 0x28u) = n2.data();
    std::vector<BYTE*> roadSegs = { seg0.data() };
    std::vector<BYTE*> railSegs = { seg1.data() };
    WriteMockVectorHeader(roadMgr.data() + NET_NODES_OFFSET, roadNodes);
    WriteMockVectorHeader(roadMgr.data() + MGR_SEGMENTS_BEGIN_OFFSET, roadSegs);
    WriteMockVectorHeader(railMgr.data() + NET_NODES_OFFSET, railNodes);
    WriteMockVectorHeader(railMgr.data() + MGR_SEGMENTS_BEGIN_OFFSET, railSegs);
    *reinterpret_cast<BYTE**>(world + 0xF840u) = roadMgr.data();
    *reinterpret_cast<BYTE**>(world + 0xF850u) = railMgr.data();

    // 3. >64 distinct vehTypePtr structs for SpaceTypeCache eviction/hit coverage + child skip + dock partner
    constexpr size_t kTypeCount = 70u;
    std::vector<BYTE> typePool(kTypeCount * WORLD_VEHICLE_TYPE_STRIDE, 0u);
    std::vector<BYTE> vehPool((kTypeCount + 2u) * VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE*> vehVec(kTypeCount + 2u, nullptr);
    for (size_t i = 0; i < kTypeCount; ++i) {
        BYTE* vt = typePool.data() + i * WORLD_VEHICLE_TYPE_STRIDE;
        if (i == 65u) vt[VEH_TYPE_ROCKET_FLAG_OFFSET] = 1u;
        if (i == 66u) vt[VEH_TYPE_SPACECRAFT_FLAG_OFFSET] = 1u;
        if (i == 67u) vt[VEH_TYPE_SPACE_REENTRY_FLAG_OFFSET] = 1u;

        BYTE* v = vehPool.data() + i * VEHICLE_STRUCT_BYTES;
        *reinterpret_cast<unsigned*>(v + VEH_ID_OFFSET) = static_cast<unsigned>(1000u + i);
        *reinterpret_cast<BYTE**>(v + VEH_TYPE_PTR_OFFSET) = vt;
        *reinterpret_cast<int32_t*>(v + VEH_ORBIT_INDEX_OFFSET) = -1;
        *reinterpret_cast<int32_t*>(v + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
        if (i >= 65u && i <= 67u) {
            *reinterpret_cast<int32_t*>(v + VEH_ROCKET_FLIGHT_STATE_OFFSET) = static_cast<int32_t>(i - 64u);
            *reinterpret_cast<int32_t*>(v + VEH_ORBIT_INDEX_OFFSET) = static_cast<int32_t>(i - 65u);
            *reinterpret_cast<int32_t*>(v + VEH_SPACE_DOCK_SLOT_OFFSET) = 2;
            *reinterpret_cast<float*>(v + VEH_ROCKET_PROGRESS_OFFSET) = 0.35f;
        }
        vehVec[i] = v;
    }
    // Vehicle kTypeCount: docked to veh 65; Vehicle kTypeCount+1: child vehicle (must be skipped!)
    BYTE* vDock = vehPool.data() + kTypeCount * VEHICLE_STRUCT_BYTES;
    *reinterpret_cast<unsigned*>(vDock + VEH_ID_OFFSET) = 2065u;
    *reinterpret_cast<BYTE**>(vDock + VEH_TYPE_PTR_OFFSET) = typePool.data() + 66u * WORLD_VEHICLE_TYPE_STRIDE;
    *reinterpret_cast<BYTE**>(vDock + VEH_SPACE_DOCK_PARTNER_OFFSET) = vehVec[65];
    *reinterpret_cast<int32_t*>(vDock + VEH_ORBIT_INDEX_OFFSET) = 0;
    *reinterpret_cast<int32_t*>(vDock + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    vehVec[kTypeCount] = vDock;

    BYTE* vChild = vehPool.data() + (kTypeCount + 1u) * VEHICLE_STRUCT_BYTES;
    *reinterpret_cast<unsigned*>(vChild + VEH_ID_OFFSET) = 2066u;
    *reinterpret_cast<BYTE**>(vChild + VEH_TYPE_PTR_OFFSET) = typePool.data() + 65u * WORLD_VEHICLE_TYPE_STRIDE;
    *reinterpret_cast<BYTE**>(vChild + VEH_PARENT_PTR_OFFSET) = vehVec[65];
    *reinterpret_cast<int32_t*>(vChild + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 3;
    vehVec[kTypeCount + 1u] = vChild;
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehVec);

    StateSummary sBase = {}, sStep3 = {}, sUtilMut = {}, sSteelMut = {};
    TEST_CHECK(StateHash_Compute(&sBase));
    TEST_CHECK_NEAR(sBase.storageTotal, 42.5, 1e-6);

    // Tick 3 hits TransientUtilCache (`curStep >= cache.stepCount`), must produce bit-identical hashes
    Determinism_SetStepCountForTest(3);
    TEST_CHECK(StateHash_Compute(&sStep3));
    TEST_CHECK(sStep3.hashBuildings == sBase.hashBuildings);
    TEST_CHECK(sStep3.hashVehicles == sBase.hashVehicles);
    TEST_CHECK(sStep3.hashSpace == sBase.hashSpace);
    TEST_CHECK(sStep3.hashNetworks == sBase.hashNetworks);

    // Mutating transient utility quantity leaves hashBuildings unchanged
    entries[0].amt = 999.0f;
    entries[2].amt = 555.0f;
    TEST_CHECK(StateHash_Compute(&sUtilMut));
    TEST_CHECK(sUtilMut.hashBuildings == sBase.hashBuildings);

    // Swapping world resources to resB invalidates TransientUtilCache; mutating steel changes hashBuildings
    for (size_t s = 0; s < 5u; ++s) {
        entries[s].res = reinterpret_cast<const char*>(resB.data() + s * WORLD_RESOURCE_STRIDE);
    }
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET) = resB.data();
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET + 8u) = resB.data() + resB.size();
    Determinism_SetStepCountForTest(4);
    TEST_CHECK(StateHash_Compute(&sUtilMut));
    TEST_CHECK(sUtilMut.hashBuildings == sBase.hashBuildings);

    entries[4].amt = 43.0f;
    TEST_CHECK(StateHash_Compute(&sSteelMut));
    TEST_CHECK(sSteelMut.hashBuildings != sBase.hashBuildings);
    entries[4].amt = 42.5f;

    // Mutating space vehicle rocket progress changes hashSpace; mutating inactive vehicle dock slot or child pos does NOT
    *reinterpret_cast<float*>(vehVec[65] + VEH_ROCKET_PROGRESS_OFFSET) = 0.75f;
    StateSummary sSpaceMut = {};
    TEST_CHECK(StateHash_Compute(&sSpaceMut));
    TEST_CHECK(sSpaceMut.hashSpace != sBase.hashSpace);
    *reinterpret_cast<float*>(vehVec[65] + VEH_ROCKET_PROGRESS_OFFSET) = 0.35f;

    *reinterpret_cast<int32_t*>(vehVec[0] + VEH_SPACE_DOCK_SLOT_OFFSET) = 7;
    *reinterpret_cast<float*>(vChild + VEH_POS_OFFSET) = 1234.5f;
    StateSummary sChildMut = {};
    TEST_CHECK(StateHash_Compute(&sChildMut));
    TEST_CHECK(sChildMut.hashSpace == sBase.hashSpace);
    TEST_CHECK(sChildMut.hashVehiclesPos == sBase.hashVehiclesPos);

    // Mutating road segment type & node coord changes hashNetworks
    seg0[SEG_TYPE_OFFSET] = 4;
    StateSummary sNetMut = {};
    TEST_CHECK(StateHash_Compute(&sNetMut));
    TEST_CHECK(sNetMut.hashNetworks != sBase.hashNetworks);
    seg0[SEG_TYPE_OFFSET] = 3;

    // Unmapped/no-access node pointer in roadNodes is caught safely by outer __try without leaking SafeSeh depth
    void* badNode = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    TEST_CHECK(badNode != nullptr);
    roadNodes.push_back(reinterpret_cast<BYTE*>(badNode));
    WriteMockVectorHeader(roadMgr.data() + NET_NODES_OFFSET, roadNodes);
    StateSummary sBad = {};
    TEST_CHECK(!StateHash_Compute(&sBad));
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    VirtualFree(badNode, 0, MEM_RELEASE);

    Determinism_SetStepCountForTest(0);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Perf_HeldFrameFlatViewAndTwoPassRestore()
{
    ResetMockWorldMemory();
    HeldFrame_Reset();

    // 1. Flat BuildViewHashIndex / ViewDistance / CollectNear across >140 buildings & 2 stamp iterations
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> engineDummy(0x1100u, 0u);
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + 0x9DDC88u) = engineDummy.data();
    *reinterpret_cast<void**>(g_mockExeBuffer + 0x8B2008u) = reinterpret_cast<void*>(&PerfMockGetFragment);
    *reinterpret_cast<void**>(g_mockExeBuffer + 0x8B15D0u) = reinterpret_cast<void*>(&PerfMockGetNode);
    *reinterpret_cast<void**>(g_mockExeBuffer + 0x8B1858u) = reinterpret_cast<void*>(&PerfMockNodePosition);
    *reinterpret_cast<void**>(g_mockExeBuffer + 0x8B2058u) = reinterpret_cast<void*>(&PerfMockCamZDistance);
    *reinterpret_cast<float*>(g_mockExeBuffer + 0x95256Cu) = 100.0f; // AGENT_NEAR_RVA
    WriteAbsJmp12(g_mockExeBuffer + 0x87E5D0u, reinterpret_cast<void*>(&PerfMockDrawAgents));

    constexpr size_t kNumBlds = 140u;
    std::vector<BYTE> bldsPool(kNumBlds * BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> renderPool(kNumBlds * 0x180u, 0u);
    std::vector<BYTE*> bldPtrs(kNumBlds, nullptr);
    for (size_t i = 0; i < kNumBlds; ++i) {
        BYTE* b = bldsPool.data() + i * BUILDING_STRUCT_BYTES;
        BYTE* r = renderPool.data() + i * 0x180u;
        r[0x178] = (i == 135u) ? 0u : 1u; // bld 135 is offscreen!
        *reinterpret_cast<BYTE**>(b + 0x5D0u) = r;
        // C3D_NODE position read via PerfMockNodePosition at b + 0x320:
        // dist = 20.0f for i < 100, dist = 250.0f (>= limit 100.0f) for i >= 100
        *reinterpret_cast<float*>(b + 0x320u) = (i < 100u) ? 20.0f : 250.0f;
        bldPtrs[i] = b;
    }
    WriteMockVectorHeader(g_mockExeBuffer + 0xA30AD8u, bldPtrs);

    // 5 mock agents:
    //  [0] first=bld[0] (vis, 20), second=bld[1] (vis, 20) -> NEAR
    //  [1] first=bld[135] (offscreen!), second=bld[2] (vis, 20) -> NEAR (d2 < limit)
    //  [2] first=bld[0] (vis, 20), second=bld[120] (vis, 250 >= limit) -> NOT NEAR
    //  [3] first=null, second=null, other=bld[50] (vis, 20) -> NEAR
    //  [4] first=null, second=null, other=bld[125] (vis, 250) -> NOT NEAR
    std::vector<BYTE> agentPool(5u * 0x600u, 0u);
    std::vector<BYTE*> agentPtrs(5u, nullptr);
    for (size_t i = 0; i < 5u; ++i) agentPtrs[i] = agentPool.data() + i * 0x600u;
    *reinterpret_cast<BYTE**>(agentPtrs[0] + 0x38u) = bldPtrs[0];
    *reinterpret_cast<BYTE**>(agentPtrs[0] + 0x40u) = bldPtrs[1];
    *reinterpret_cast<BYTE**>(agentPtrs[1] + 0x38u) = bldPtrs[135];
    *reinterpret_cast<BYTE**>(agentPtrs[1] + 0x40u) = bldPtrs[2];
    *reinterpret_cast<BYTE**>(agentPtrs[2] + 0x38u) = bldPtrs[0];
    *reinterpret_cast<BYTE**>(agentPtrs[2] + 0x40u) = bldPtrs[120];
    *reinterpret_cast<BYTE**>(agentPtrs[3] + 0x598u) = bldPtrs[50];
    *reinterpret_cast<BYTE**>(agentPtrs[4] + 0x598u) = bldPtrs[125];
    WriteMockVectorHeader(world + 0x12760u, agentPtrs);

    g_perfViewSubmittedAgents.clear();
    HeldFrame_AfterEarly();
    size_t szView = 0, szNear = 0, szKept = 0;
    HeldFrame_GetViewCacheSizesForTest(&szView, &szNear, &szKept);
    TEST_CHECK(szView == 139u);
    TEST_CHECK(g_perfViewSubmittedAgents.size() == 3u);
    TEST_CHECK(g_perfViewSubmittedAgents[0] == agentPtrs[0]);
    TEST_CHECK(g_perfViewSubmittedAgents[1] == agentPtrs[1]);
    TEST_CHECK(g_perfViewSubmittedAgents[2] == agentPtrs[3]);

    // Second pass (stamp increment): move bld[2] offscreen & bld[125] near -> stamp table must not read stale entries
    renderPool[2u * 0x180u + 0x178u] = 0u;
    *reinterpret_cast<float*>(bldPtrs[125] + 0x320u) = 15.0f;
    g_perfViewSubmittedAgents.clear();
    HeldFrame_AfterEarly();
    TEST_CHECK(g_perfViewSubmittedAgents.size() == 3u);
    TEST_CHECK(g_perfViewSubmittedAgents[0] == agentPtrs[0]);
    TEST_CHECK(g_perfViewSubmittedAgents[1] == agentPtrs[3]);
    TEST_CHECK(g_perfViewSubmittedAgents[2] == agentPtrs[4]);

    // 2. RestoreVehicleCopiesBatchPod direct scan: unchanged skip, scalar-only restore, 2-pass atomic refusal
    std::vector<BYTE> veh(VEHICLE_STRUCT_BYTES, 0u);
    *reinterpret_cast<unsigned*>(veh.data() + 0x04u) = 777u;
    *reinterpret_cast<int32_t*>(veh.data() + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
    veh[VEH_RENDER_VISIBLE_OFFSET] = 1u;
    std::vector<BYTE*> vehList = { veh.data() };
    WriteMockVectorHeader(g_mockExeBuffer + 0xA317E8u, vehList);
    HeldFrame_OnSimTick(1);

    // 2a. Unchanged vehicle -> returns true without mutation
    *reinterpret_cast<uint64_t*>(veh.data() + 0x120u) = 0xCAFEBABE11223344ull;
    TEST_CHECK(HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8u, 0.0f, nullptr, nullptr));
    TEST_CHECK(*reinterpret_cast<uint64_t*>(veh.data() + 0x120u) == 0xCAFEBABE11223344ull);

    // 2b. Scalar-only mutation spanning start + tail -> restored cleanly
    *reinterpret_cast<uint64_t*>(veh.data() + 0x1C00u) = 0x123456789ABCDEF0ull;
    TEST_CHECK(HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8u, 0.0f, [](void* ud) {
        BYTE* v = reinterpret_cast<BYTE*>(ud);
        *reinterpret_cast<uint64_t*>(v + 0x120u) = 0x5555555555555555ull;
        *reinterpret_cast<uint64_t*>(v + 0x1C00u) = 0x6666666666666666ull;
    }, veh.data()));
    TEST_CHECK(*reinterpret_cast<uint64_t*>(veh.data() + 0x120u) == 0xCAFEBABE11223344ull);
    TEST_CHECK(*reinterpret_cast<uint64_t*>(veh.data() + 0x1C00u) == 0x123456789ABCDEF0ull);

    // 2c. Pointer change at 0x4F0 after scalar mutation at 0x120 -> 2-pass atomic refusal leaves 0x120 untouched!
    void* heapPtr = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    TEST_CHECK(heapPtr != nullptr);
    *reinterpret_cast<void**>(veh.data() + 0x4F0u) = heapPtr;
    TEST_CHECK(!HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8u, 0.0f, [](void* ud) {
        BYTE* v = reinterpret_cast<BYTE*>(ud);
        *reinterpret_cast<uint64_t*>(v + 0x120u) = 0xAAAAAAAAAAAAAAAAll;
        *reinterpret_cast<void**>(v + 0x4F0u) = nullptr;
    }, veh.data()));
    TEST_CHECK(*reinterpret_cast<uint64_t*>(veh.data() + 0x120u) == 0xAAAAAAAAAAAAAAAAll);
    VirtualFree(heapPtr, 0, MEM_RELEASE);

    // 2d. HeldFrame_OnSimTick must not latch tick if ReadEngineVehicleList fails, so retry on same tick succeeds.
    HeldFrame_Reset();
    WriteMockVectorHeader(g_mockExeBuffer + 0xA317E8u, vehList);
    *reinterpret_cast<float*>(veh.data() + 0xD98u + 0x80u) = 121.0f;
    HeldFrame_OnSimTick(41);
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + 0xA317E8u) = veh.data() + 0x200u;
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + 0xA317F0u) = veh.data(); // end < begin -> invalid
    *reinterpret_cast<float*>(veh.data() + 0xD98u + 0x80u) = 125.0f;
    HeldFrame_OnSimTick(42);
    WriteMockVectorHeader(g_mockExeBuffer + 0xA317E8u, vehList);
    HeldFrame_OnSimTick(42);
    *reinterpret_cast<float*>(veh.data() + 0xD98u + 0x80u) = 128.0f;
    struct RetryCtx { BYTE* v; float xDuring; } rctx = { veh.data(), 0.0f };
    TEST_CHECK(HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8u, 0.5f, [](void* ud) {
        auto* c = static_cast<RetryCtx*>(ud);
        c->xDuring = *reinterpret_cast<const float*>(c->v + 0xD98u + 0x80u);
    }, &rctx));
    TEST_CHECK_NEAR(rctx.xDuring, 123.0f, 1e-4f);

    HeldFrame_Reset();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Perf_DiagLogBatchedFlushAndImmediateErrors()
{
    namespace fs = std::filesystem;
    const fs::path logPath = fs::path(g_mockBaseDir) / "perf_diag_batch_test.log";
    std::error_code ec;
    fs::remove(logPath, ec);
    struct FileGuard {
        fs::path p;
        ~FileGuard() {
            DiagLog_CloseTestFileForTest();
            std::error_code e;
            fs::remove(p, e);
        }
    } guard{ logPath };

    DiagLog_SetTestTickMsForTest(10000ULL);
    TEST_CHECK(DiagLog_OpenTestFileForTest(logPath.string().c_str()));
    DiagLog_ResetFlushStatsForTest();

    // 1. Routine INFO lines within 200ms & < 16KB buffer in memory without WriteFile/FlushFileBuffers
    uint64_t writes = 0, flushes = 0;
    size_t buffered = 0;
    for (int i = 0; i < 5; ++i) {
        DiagLog_Printf("INFO", "batched_routine_line_%d", i);
    }
    DiagLog_GetFlushStatsForTest(&writes, &flushes, &buffered);
    TEST_CHECK(writes == 0ULL && flushes == 0ULL && buffered > 0u);

    // 2. Advancing tick by >= 200ms + DiagLog_FrameTick() flushes buffer
    DiagLog_SetTestTickMsForTest(10250ULL);
    DiagLog_FrameTick();
    DiagLog_GetFlushStatsForTest(&writes, &flushes, &buffered);
    TEST_CHECK(writes >= 1ULL && flushes >= 1ULL && buffered == 0u);

    // 3. Exceeding 16 KB buffer triggers automatic flush without waiting 200ms
    DiagLog_ResetFlushStatsForTest();
    const std::string bigMsg(200u, 'X');
    for (int i = 0; i < 90; ++i) {
        DiagLog_Printf("INFO", "bulk_%d_%s", i, bigMsg.c_str());
    }
    DiagLog_GetFlushStatsForTest(&writes, &flushes, &buffered);
    TEST_CHECK(writes >= 1ULL && flushes >= 1ULL);
    DiagLog_Flush();

    // 4. Immediate flush categories & urgent substrings flush immediately even at +1ms
    static const char* const kUrgentCats[] = {
        "ERROR", "CRASH", "CONFLICT", "STATE", "LOGSEND", "STARTUP", "INIT"
    };
    for (const char* cat : kUrgentCats) {
        DiagLog_ResetFlushStatsForTest();
        DiagLog_SetTestTickMsForTest(10251ULL);
        DiagLog_Printf(cat, "urgent_cat_%s", cat);
        DiagLog_GetFlushStatsForTest(&writes, &flushes, &buffered);
        TEST_CHECK(writes == 1ULL && flushes == 1ULL && buffered == 0u);
    }
    static const char* const kUrgentBodies[] = {
        "prefix [CRASH] body", "prefix [ERROR] body", "LOCKSTEP: DESYNC detected", "peer DISCONNECT event"
    };
    for (const char* body : kUrgentBodies) {
        DiagLog_ResetFlushStatsForTest();
        DiagLog_SetTestTickMsForTest(10252ULL);
        DiagLog_Printf("PLUGIN", "%s", body);
        DiagLog_GetFlushStatsForTest(&writes, &flushes, &buffered);
        TEST_CHECK(writes == 1ULL && flushes == 1ULL && buffered == 0u);
    }

    // 5. Explicit DiagLog_Flush + DiagLog_FlushCrashSafe & contention fallback reach disk without deadlocking
    DiagLog_Printf("INFO", "final_pending_line");
    DiagLog_GetFlushStatsForTest(&writes, &flushes, &buffered);
    TEST_CHECK(buffered > 0u);
    bool acquired = true;
    TEST_CHECK(DiagLog_RunCrashFlushUnderContentionForTest("contention_crash_line", &acquired));
    TEST_CHECK(!acquired);
    TEST_CHECK(DiagLog_FlushCrashSafe());
    DiagLog_GetFlushStatsForTest(&writes, &flushes, &buffered);
    TEST_CHECK(buffered == 0u);
    DiagLog_CloseTestFileForTest();

    std::vector<unsigned char> disk;
    DiagLog_ReadFileTail(logPath.string().c_str(), 65536u, disk);
    std::string text(reinterpret_cast<const char*>(disk.data()), disk.size());
    TEST_CHECK(text.find("batched_routine_line_0") != std::string::npos);
    TEST_CHECK(text.find("urgent_cat_ERROR") != std::string::npos);
    TEST_CHECK(text.find("LOCKSTEP: DESYNC detected") != std::string::npos);
    TEST_CHECK(text.find("contention_crash_line") != std::string::npos);
    TEST_CHECK(text.find("final_pending_line") != std::string::npos);
    return true;
}

bool Test_Perf_StateHashHeldFrameAndDiagLog()
{
    printf("    [Perf Core-1: StateHash raw net reads, SpaceTypeCache & TransientUtilCache parity] ...\n");
    fflush(stdout);
    if (!SubTest_Perf_StateHashRawNetSpaceAndUtilityCache()) return false;

    printf("    [Perf Core-2: HeldFrame flat ViewDistance hash index & RestoreVehicleCopiesBatchPod 2-pass] ...\n");
    fflush(stdout);
    if (!SubTest_Perf_HeldFrameFlatViewAndTwoPassRestore()) return false;

    printf("    [Perf Core-3: DiagLog 16KB/200ms batched flush vs immediate crash/error/desync flush] ...\n");
    fflush(stdout);
    if (!SubTest_Perf_DiagLogBatchedFlushAndImmediateErrors()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Test: v1.8.24+ Five Confirmed Crash Fixes (C3D Wave/BMF, LoadingLoop Quiesce,
//       RemoteReplay OpenWindows, Site/Office Link Scrub, Workshop UAF)
// ---------------------------------------------------------------------------

namespace {

struct MockWaveState {
    std::vector<BYTE> allocBuf;
    HRESULT           nextHr = S_OK;
    WORD              forcedCbSize = 0;
    bool              forceBadCbSize = false;
};

static MockWaveState g_v1824Wave;

static void* __fastcall V1824MockC3dNew(size_t bytes)
{
    g_v1824Wave.allocBuf.assign(bytes, 0u);
    return g_v1824Wave.allocBuf.data();
}

static long __fastcall V1824MockOrigWaveReadMmio(unsigned char* waveFile)
{
    if (!waveFile) return E_POINTER;
    HMMIO hmmio = *reinterpret_cast<HMMIO*>(waveFile + C3D_WAVEFILE_HMMIO_OFF);
    if (!hmmio) return E_FAIL;

    MMCKINFO ckRiff = {};
    if (mmioDescend(hmmio, &ckRiff, nullptr, 0) != MMSYSERR_NOERROR) return E_FAIL;
    MMCKINFO ckFmt = {};
    ckFmt.ckid = mmioFOURCC('f', 'm', 't', ' ');
    if (mmioDescend(hmmio, &ckFmt, &ckRiff, MMIO_FINDCHUNK) != MMSYSERR_NOERROR) return E_FAIL;

    PCMWAVEFORMAT pcm = {};
    if (mmioRead(hmmio, reinterpret_cast<HPSTR>(&pcm), sizeof(pcm)) != static_cast<LONG>(sizeof(pcm))) {
        return E_FAIL;
    }
    WORD cbSize = 0;
    if (pcm.wf.wFormatTag != WAVE_FORMAT_PCM && ckFmt.cksize >= 18u) {
        (void)mmioRead(hmmio, reinterpret_cast<HPSTR>(&cbSize), sizeof(cbSize));
    }
    if (g_v1824Wave.forceBadCbSize) {
        cbSize = g_v1824Wave.forcedCbSize;
    }

    const size_t totalBytes = sizeof(WAVEFORMATEX) + (pcm.wf.wFormatTag == WAVE_FORMAT_PCM ? 0u : cbSize);
    WAVEFORMATEX* pwfx = static_cast<WAVEFORMATEX*>(V1824MockC3dNew(totalBytes));
    memcpy(pwfx, &pcm, sizeof(pcm));
    pwfx->cbSize = (pcm.wf.wFormatTag == WAVE_FORMAT_PCM) ? 0u : cbSize;
    *reinterpret_cast<WAVEFORMATEX**>(waveFile + C3D_WAVEFILE_PWFX_OFF) = pwfx;
    *reinterpret_cast<MMCKINFO*>(waveFile + C3D_WAVEFILE_CKRIFF_OFF) = ckRiff;
    return g_v1824Wave.nextHr;
}

static void AppendLeU32(std::vector<BYTE>& out, uint32_t v)
{
    out.push_back(static_cast<BYTE>(v & 0xFFu));
    out.push_back(static_cast<BYTE>((v >> 8) & 0xFFu));
    out.push_back(static_cast<BYTE>((v >> 16) & 0xFFu));
    out.push_back(static_cast<BYTE>((v >> 24) & 0xFFu));
}

static std::vector<BYTE> BuildTestWavBuffer(WORD formatTag, DWORD fmtSize, WORD cbSizeInFmt)
{
    std::vector<BYTE> wav;
    const DWORD dataBytes = 16u;
    const DWORD riffSize = 4u + (8u + fmtSize) + (8u + dataBytes);
    wav.insert(wav.end(), { 'R', 'I', 'F', 'F' });
    AppendLeU32(wav, riffSize);
    wav.insert(wav.end(), { 'W', 'A', 'V', 'E' });
    wav.insert(wav.end(), { 'f', 'm', 't', ' ' });
    AppendLeU32(wav, fmtSize);

    std::vector<BYTE> fmt(fmtSize, 0u);
    PCMWAVEFORMAT pcm = {};
    pcm.wf.wFormatTag = formatTag;
    pcm.wf.nChannels = 2;
    pcm.wf.nSamplesPerSec = 44100;
    pcm.wf.nAvgBytesPerSec = 44100u * 4u;
    pcm.wf.nBlockAlign = 4;
    pcm.wBitsPerSample = 16;
    memcpy(fmt.data(), &pcm, sizeof(pcm));
    if (fmtSize >= 18u) {
        memcpy(fmt.data() + 16u, &cbSizeInFmt, sizeof(cbSizeInFmt));
    }
    wav.insert(wav.end(), fmt.begin(), fmt.end());
    wav.insert(wav.end(), { 'd', 'a', 't', 'a' });
    AppendLeU32(wav, dataBytes);
    wav.insert(wav.end(), dataBytes, 0x11u);
    return wav;
}

static HMMIO OpenMemoryWav(std::vector<BYTE>& wavBuf)
{
    MMIOINFO mi = {};
    mi.fccIOProc = FOURCC_MEM;
    mi.pchBuffer = reinterpret_cast<HPSTR>(wavBuf.data());
    mi.cchBuffer = static_cast<LONG>(wavBuf.size());
    return mmioOpenA(nullptr, &mi, MMIO_READ);
}

static bool SubTest_V1824_WaveFileReadMmioGuard()
{
    C3dGuards_Bind(&g_mockHost);
    C3dGuards_ResetCountersForTest();

    // Case 1: IEEE_FLOAT (wFormatTag=3) with 16B fmt chunk followed immediately by "data" ('da' = 0x6164)
    {
        std::vector<BYTE> wav = BuildTestWavBuffer(3, 16u, 0);
        HMMIO h = OpenMemoryWav(wav);
        TEST_CHECK(h != nullptr);
        std::vector<BYTE> waveFile(0x60u, 0u);
        *reinterpret_cast<HMMIO*>(waveFile.data() + C3D_WAVEFILE_HMMIO_OFF) = h;
        g_v1824Wave = {};

        const long hr = C3dGuards_InvokeWaveReadMmioForTest(
            waveFile.data(), &V1824MockOrigWaveReadMmio, &V1824MockC3dNew);
        TEST_CHECK(hr == S_OK);
        WAVEFORMATEX* pwfx = *reinterpret_cast<WAVEFORMATEX**>(waveFile.data() + C3D_WAVEFILE_PWFX_OFF);
        TEST_CHECK(pwfx != nullptr);
        TEST_CHECK(pwfx->wFormatTag == 3);
        TEST_CHECK(pwfx->cbSize == 0);
        TEST_CHECK(C3dGuards_GetWaveClampCountForTest() == 1u);
        MMCKINFO* savedRiff = reinterpret_cast<MMCKINFO*>(waveFile.data() + C3D_WAVEFILE_CKRIFF_OFF);
        TEST_CHECK(savedRiff->ckid == FOURCC_RIFF);
        mmioClose(h, 0);
    }

    // Case 2: Valid WAVE_FORMAT_EXTENSIBLE (0xFFFE) with fmt cksize=40, cbSize=22 must be preserved untouched!
    {
        std::vector<BYTE> wav = BuildTestWavBuffer(0xFFFEu, 40u, 22u);
        HMMIO h = OpenMemoryWav(wav);
        TEST_CHECK(h != nullptr);
        std::vector<BYTE> waveFile(0x60u, 0u);
        *reinterpret_cast<HMMIO*>(waveFile.data() + C3D_WAVEFILE_HMMIO_OFF) = h;
        g_v1824Wave = {};

        const long hr = C3dGuards_InvokeWaveReadMmioForTest(
            waveFile.data(), &V1824MockOrigWaveReadMmio, &V1824MockC3dNew);
        TEST_CHECK(hr == S_OK);
        WAVEFORMATEX* pwfx = *reinterpret_cast<WAVEFORMATEX**>(waveFile.data() + C3D_WAVEFILE_PWFX_OFF);
        TEST_CHECK(pwfx != nullptr);
        TEST_CHECK(pwfx->wFormatTag == 0xFFFEu);
        TEST_CHECK(pwfx->cbSize == 22u);
        TEST_CHECK(C3dGuards_GetWaveClampCountForTest() == 1u); // Still 1 (unchanged!)
        mmioClose(h, 0);
    }

    // Case 3: Bogus cbSize=0x6164 on 20-byte non-PCM fmt chunk is clamped down to cksize - 18 = 2
    {
        std::vector<BYTE> wav = BuildTestWavBuffer(3u, 20u, 0x6164u);
        HMMIO h = OpenMemoryWav(wav);
        TEST_CHECK(h != nullptr);
        std::vector<BYTE> waveFile(0x60u, 0u);
        *reinterpret_cast<HMMIO*>(waveFile.data() + C3D_WAVEFILE_HMMIO_OFF) = h;
        g_v1824Wave = {};

        const long hr = C3dGuards_InvokeWaveReadMmioForTest(
            waveFile.data(), &V1824MockOrigWaveReadMmio, &V1824MockC3dNew);
        TEST_CHECK(hr == S_OK);
        WAVEFORMATEX* pwfx = *reinterpret_cast<WAVEFORMATEX**>(waveFile.data() + C3D_WAVEFILE_PWFX_OFF);
        TEST_CHECK(pwfx != nullptr);
        TEST_CHECK(pwfx->cbSize == 2u);
        TEST_CHECK(C3dGuards_GetWaveClampCountForTest() == 2u);
        mmioClose(h, 0);
    }

    // Case 4: Standard PCM (wFormatTag=1, fmt cksize=16) runs original untouched
    {
        std::vector<BYTE> wav = BuildTestWavBuffer(WAVE_FORMAT_PCM, 16u, 0u);
        HMMIO h = OpenMemoryWav(wav);
        TEST_CHECK(h != nullptr);
        std::vector<BYTE> waveFile(0x60u, 0u);
        *reinterpret_cast<HMMIO*>(waveFile.data() + C3D_WAVEFILE_HMMIO_OFF) = h;
        g_v1824Wave = {};

        const long hr = C3dGuards_InvokeWaveReadMmioForTest(
            waveFile.data(), &V1824MockOrigWaveReadMmio, &V1824MockC3dNew);
        TEST_CHECK(hr == S_OK);
        WAVEFORMATEX* pwfx = *reinterpret_cast<WAVEFORMATEX**>(waveFile.data() + C3D_WAVEFILE_PWFX_OFF);
        TEST_CHECK(pwfx != nullptr);
        TEST_CHECK(pwfx->wFormatTag == WAVE_FORMAT_PCM);
        TEST_CHECK(pwfx->cbSize == 0u);
        TEST_CHECK(C3dGuards_GetWaveClampCountForTest() == 2u);
        mmioClose(h, 0);
    }
    return true;
}

static int g_v1824BmfOrigCalls = 0;

static void __fastcall V1824MockOrigRenderBmf(unsigned char*, unsigned char*)
{
    ++g_v1824BmfOrigCalls;
}

static bool SubTest_V1824_RenderBmfVertexBufferGuard()
{
    C3dGuards_Bind(&g_mockHost);
    C3dGuards_ResetCountersForTest();
    g_v1824BmfOrigCalls = 0;

    std::vector<BYTE> mgr(0xD00u, 0u);
    std::vector<BYTE> font(0x100u, 0u);
    std::vector<BYTE> glyphs(3u * C3D_BMF_GLYPH_STRIDE, 0u);
    std::vector<BYTE> pages(2u * C3D_BMF_PAGE_STRIDE, 0u);
    std::vector<BYTE> dummyTex0(64u, 0u);

    // 1. Null mgr/font or null pages/numPages=0 skips original safely
    TEST_CHECK(!C3dGuards_InvokeRenderBmfForTest(nullptr, font.data(), &V1824MockOrigRenderBmf));
    TEST_CHECK(g_v1824BmfOrigCalls == 0);

    *reinterpret_cast<int32_t*>(mgr.data() + C3D_BMF_MGR_NUM_GLYPHS_OFF) = 3;
    *reinterpret_cast<BYTE**>(mgr.data() + C3D_BMF_MGR_GLYPHS_OFF) = glyphs.data();
    *reinterpret_cast<int32_t*>(font.data() + C3D_BMF_FONT_NUM_PAGES_OFF) = 1;
    *reinterpret_cast<BYTE**>(font.data() + C3D_BMF_FONT_PAGES_OFF) = nullptr;
    TEST_CHECK(!C3dGuards_InvokeRenderBmfForTest(mgr.data(), font.data(), &V1824MockOrigRenderBmf));
    TEST_CHECK(g_v1824BmfOrigCalls == 0);

    // 2. Buran-like font: numPages=1, pages[0].texture=valid, glyph[1].page=2 (OOB) -> clamped to -1, orig still runs
    *reinterpret_cast<BYTE**>(font.data() + C3D_BMF_FONT_PAGES_OFF) = pages.data();
    *reinterpret_cast<BYTE**>(pages.data() + C3D_BMF_PAGE_TEXTURE_OFF) = dummyTex0.data();
    *reinterpret_cast<int8_t*>(glyphs.data() + 0u * C3D_BMF_GLYPH_STRIDE + C3D_BMF_GLYPH_PAGE_OFF) = 0;
    *reinterpret_cast<int8_t*>(glyphs.data() + 1u * C3D_BMF_GLYPH_STRIDE + C3D_BMF_GLYPH_PAGE_OFF) = 2;
    *reinterpret_cast<int8_t*>(glyphs.data() + 2u * C3D_BMF_GLYPH_STRIDE + C3D_BMF_GLYPH_PAGE_OFF) = 0;
    TEST_CHECK(!C3dGuards_InvokeRenderBmfForTest(mgr.data(), font.data(), &V1824MockOrigRenderBmf));
    TEST_CHECK(g_v1824BmfOrigCalls == 1);
    TEST_CHECK(*reinterpret_cast<int8_t*>(glyphs.data() + 0u * C3D_BMF_GLYPH_STRIDE + C3D_BMF_GLYPH_PAGE_OFF) == 0);
    TEST_CHECK(*reinterpret_cast<int8_t*>(glyphs.data() + 1u * C3D_BMF_GLYPH_STRIDE + C3D_BMF_GLYPH_PAGE_OFF) == -1);
    TEST_CHECK(*reinterpret_cast<int8_t*>(glyphs.data() + 2u * C3D_BMF_GLYPH_STRIDE + C3D_BMF_GLYPH_PAGE_OFF) == 0);

    // 3. numPages=2 where pages[1].texture == nullptr -> glyph pointing to page 1 is masked to -1
    *reinterpret_cast<int32_t*>(font.data() + C3D_BMF_FONT_NUM_PAGES_OFF) = 2;
    *reinterpret_cast<BYTE**>(pages.data() + C3D_BMF_PAGE_STRIDE + C3D_BMF_PAGE_TEXTURE_OFF) = nullptr;
    *reinterpret_cast<int8_t*>(glyphs.data() + 1u * C3D_BMF_GLYPH_STRIDE + C3D_BMF_GLYPH_PAGE_OFF) = 1;
    TEST_CHECK(!C3dGuards_InvokeRenderBmfForTest(mgr.data(), font.data(), &V1824MockOrigRenderBmf));
    TEST_CHECK(g_v1824BmfOrigCalls == 2);
    TEST_CHECK(*reinterpret_cast<int8_t*>(glyphs.data() + 1u * C3D_BMF_GLYPH_STRIDE + C3D_BMF_GLYPH_PAGE_OFF) == -1);

    // 4. All glyphs valid -> zero skips reported
    *reinterpret_cast<int8_t*>(glyphs.data() + 1u * C3D_BMF_GLYPH_STRIDE + C3D_BMF_GLYPH_PAGE_OFF) = 0;
    TEST_CHECK(C3dGuards_InvokeRenderBmfForTest(mgr.data(), font.data(), &V1824MockOrigRenderBmf));
    TEST_CHECK(g_v1824BmfOrigCalls == 3);
    return true;
}

static std::atomic<bool> g_v1824StopWorker{ false };
static std::atomic<int>  g_v1824WorkerTicks{ 0 };
static int               g_v1824TicksFrozenAtPostLoad = -1;
static bool              g_v1824TicksRemainedFrozen = false;
static bool              g_v1824QuiescedInPostLoad = false;

static void V1824MockLoadingTimerStart(void*)
{
    g_v1824WorkerTicks.fetch_add(1, std::memory_order_acq_rel);
}

static void V1824MockLoadingLoopBody()
{
    int dummyTimer = 0;
    while (!g_v1824StopWorker.load(std::memory_order_acquire)) {
        Determinism_RunLoadingLoopTickForTest(&dummyTimer, &V1824MockLoadingTimerStart);
        Sleep(1);
    }
}

static void V1824QuiesceMockLoadWorldBody()
{
    // Wait briefly so worker advances at least 2 ticks while LoadWorld runs
    for (int i = 0; i < 100 && g_v1824WorkerTicks.load(std::memory_order_acquire) < 2; ++i) {
        Sleep(2);
    }
}

static void V1824QuiesceAfterLoadBeforeStop()
{
    g_v1824QuiescedInPostLoad = Determinism_IsLoadingRenderQuiescedForTest();
    const int snap1 = g_v1824WorkerTicks.load(std::memory_order_acquire);
    Sleep(35);
    const int snap2 = g_v1824WorkerTicks.load(std::memory_order_acquire);
    g_v1824TicksFrozenAtPostLoad = snap1;
    g_v1824TicksRemainedFrozen = (snap1 == snap2);
    g_v1824StopWorker.store(true, std::memory_order_release);
}

static bool SubTest_V1824_LoadingLoopPostLoadQuiesce()
{
    ResetMockWorldMemory();
    Determinism_Bind(&g_mockHost);
    Determinism_SetSessionLoadPendingForTest(false);

    g_v1824StopWorker.store(false, std::memory_order_release);
    g_v1824WorkerTicks.store(0, std::memory_order_release);
    g_v1824TicksFrozenAtPostLoad = -1;
    g_v1824TicksRemainedFrozen = false;
    g_v1824QuiescedInPostLoad = false;

    std::thread worker([]() {
        Determinism_RunLoadingLoopScopeForTest(&V1824MockLoadingLoopBody);
    });

    Determinism_RunLoadingScreenScopeForTest(&V1824QuiesceMockLoadWorldBody, &V1824QuiesceAfterLoadBeforeStop);
    worker.join();
    Determinism_ResetLoadingScreenEventsForTest();

    TEST_CHECK(g_v1824QuiescedInPostLoad);
    TEST_CHECK(g_v1824TicksFrozenAtPostLoad >= 2);
    TEST_CHECK(g_v1824TicksRemainedFrozen);
    TEST_CHECK(!Determinism_IsLoadingRenderQuiescedForTest());
    return true;
}

static void V1824MockDestroyBuilding(void*, unsigned char*, unsigned char) {}
static void V1824MockBuildingDtor(unsigned char*) {}

static bool SubTest_V1824_RemoteReplayOpenWindowAndSiteOfficeScrub()
{
    ResetMockWorldMemory();
    Commands_Bind(&g_mockHost);
    DemolishHook_Bind(&g_mockHost);
    DemolishHook_Reset();
    SaveSync_SetTestSessionState(SESSION_IDLE, false, nullptr);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> bldA(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> bldB(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> office(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> otherOffice(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE*> worldBlds = { bldA.data(), bldB.data(), office.data(), otherOffice.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, worldBlds);

    // Fix 3: Open windows masking + Commands_NotifyBuildingDestroyed + RestoreRemoteReplaySnapshot curBegin guard
    std::vector<BYTE> wnd0(0x300u, 0u);
    std::vector<BYTE> wnd1(0x300u, 0u);
    std::vector<BYTE> wnd1Sub(0x300u, 0u);
    std::vector<BYTE*> subBlds = { bldA.data(), bldB.data() };
    WriteMockVectorHeader(wnd1Sub.data() + WND_SUB_BLDS_BEGIN_OFF, subBlds);
    *reinterpret_cast<BYTE**>(wnd0.data() + WND_BUILDING_PTR_OFFSET) = bldA.data();
    *reinterpret_cast<int32_t*>(wnd0.data() + WND_KIND_OFFSET) = 1;
    *reinterpret_cast<int32_t*>(wnd1.data() + WND_KIND_OFFSET) = 8;
    *reinterpret_cast<BYTE**>(wnd1.data() + WND_SUB_PTR_OFFSET) = wnd1Sub.data();

    std::vector<BYTE*> openWins = { wnd0.data(), wnd1.data() };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA, openWins);

    Commands_BeginRemoteReplayScope();
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(g_mockExeBuffer + WORLD_OPEN_WINDOWS_END_RVA) ==
               *reinterpret_cast<uintptr_t*>(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA));

    DemolishHook_InvokeDestroyBuildingForTest(world, bldA.data(), &V1824MockDestroyBuilding);
    TEST_CHECK(wnd0[WND_SHOULD_CLOSE_OFFSET] == 1u);
    BYTE** subBegin = *reinterpret_cast<BYTE***>(wnd1Sub.data() + WND_SUB_BLDS_BEGIN_OFF);
    BYTE** subEnd   = *reinterpret_cast<BYTE***>(wnd1Sub.data() + WND_SUB_BLDS_END_OFF);
    TEST_CHECK(subEnd - subBegin == 1);
    TEST_CHECK(subBegin[0] == bldB.data());

    Commands_EndRemoteReplayScope();
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(g_mockExeBuffer + WORLD_OPEN_WINDOWS_END_RVA) ==
               reinterpret_cast<uintptr_t>(openWins.data() + openWins.size()));

    // Verify RestoreRemoteReplaySnapshot skips restoring END if open-windows vector reallocated (curBegin != savedOpenWinBegin)
    Commands_BeginRemoteReplayScope();
    std::vector<BYTE*> reallocatedWins = { wnd1.data() };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA, reallocatedWins);
    const uintptr_t expectedEndAfterRealloc = reinterpret_cast<uintptr_t>(reallocatedWins.data() + 1);
    Commands_EndRemoteReplayScope();
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(g_mockExeBuffer + WORLD_OPEN_WINDOWS_END_RVA) == expectedEndAfterRealloc);

    // Fix 4: ScrubBuildingSiteOfficeLinksBeforeDtor + DemolishHook_PruneStaleSiteOfficeLinks
    std::vector<BYTE*> officeSites = { bldA.data(), bldB.data() };
    std::vector<float> officeDists = { 111.0f, 222.0f };
    std::vector<BYTE*> siteAOffices = { office.data() };
    std::vector<BYTE*> siteBOffices = { office.data(), otherOffice.data() };
    WriteMockVectorHeader(office.data() + BLD_ASSIGNED_SITES_BEGIN_OFF, officeSites);
    WriteMockVectorHeader(office.data() + BLD_ASSIGNED_DISTS_BEGIN_OFF, officeDists);
    WriteMockVectorHeader(bldA.data() + BLD_SITE_OFFICES_BEGIN_OFF, siteAOffices);
    WriteMockVectorHeader(bldB.data() + BLD_SITE_OFFICES_BEGIN_OFF, siteBOffices);

    DemolishHook_InvokeBuildingDtorForTest(bldA.data(), &V1824MockBuildingDtor);
    BYTE** offSitesB = *reinterpret_cast<BYTE***>(office.data() + BLD_ASSIGNED_SITES_BEGIN_OFF);
    BYTE** offSitesE = *reinterpret_cast<BYTE***>(office.data() + BLD_ASSIGNED_SITES_END_OFF);
    float* offDistsB = *reinterpret_cast<float**>(office.data() + BLD_ASSIGNED_DISTS_BEGIN_OFF);
    float* offDistsE = *reinterpret_cast<float**>(office.data() + BLD_ASSIGNED_DISTS_END_OFF);
    TEST_CHECK(offSitesE - offSitesB == 1 && offSitesB[0] == bldB.data());
    TEST_CHECK(offDistsE - offDistsB == 1 && offDistsB[0] == 222.0f);

    DemolishHook_InvokeBuildingDtorForTest(office.data(), &V1824MockBuildingDtor);
    BYTE** bOffB = *reinterpret_cast<BYTE***>(bldB.data() + BLD_SITE_OFFICES_BEGIN_OFF);
    BYTE** bOffE = *reinterpret_cast<BYTE***>(bldB.data() + BLD_SITE_OFFICES_END_OFF);
    TEST_CHECK(bOffE - bOffB == 1 && bOffB[0] == otherOffice.data());
    TEST_CHECK(DemolishHook_GetScrubbedSiteLinksCount() >= 2u);

    // Load-time stale link pruning removes pointers absent from WORLD_BUILDINGS / WORLD_CONSTRUCTIONS
    std::vector<BYTE> deadSite(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE*> pruneSites = { deadSite.data(), bldB.data() };
    std::vector<float> pruneDists = { 55.0f, 333.0f };
    WriteMockVectorHeader(office.data() + BLD_ASSIGNED_SITES_BEGIN_OFF, pruneSites);
    WriteMockVectorHeader(office.data() + BLD_ASSIGNED_DISTS_BEGIN_OFF, pruneDists);
    TEST_CHECK(DemolishHook_PruneStaleSiteOfficeLinks(g_mockExeBuffer) == 1u);
    offSitesB = *reinterpret_cast<BYTE***>(office.data() + BLD_ASSIGNED_SITES_BEGIN_OFF);
    offSitesE = *reinterpret_cast<BYTE***>(office.data() + BLD_ASSIGNED_SITES_END_OFF);
    offDistsB = *reinterpret_cast<float**>(office.data() + BLD_ASSIGNED_DISTS_BEGIN_OFF);
    offDistsE = *reinterpret_cast<float**>(office.data() + BLD_ASSIGNED_DISTS_END_OFF);
    TEST_CHECK(offSitesE - offSitesB == 1 && offSitesB[0] == bldB.data());
    TEST_CHECK(offDistsE - offDistsB == 1 && offDistsB[0] == 333.0f);

    ResetMockWorldMemory();
    return true;
}

struct MockWorkshopRefreshCtx {
    std::vector<BYTE>  item1Old;
    std::vector<BYTE>  item2Old;
    std::vector<BYTE>  item1New;
    std::vector<BYTE>  item2New;
    std::vector<BYTE*> mgrVec;
    bool               keepItem1 = true;
    uintptr_t          selSeenInsideRefresh = 0xDEADBEEFull;
};

static MockWorkshopRefreshCtx* g_v1824WsCtx = nullptr;

static void InitMockWorkshopItem(std::vector<BYTE>& buf, uint64_t id)
{
    buf.assign(SOVIET_WORKSHOP_ITEM_SIZE, 0u);
    buf[ITEM_IS_SUBSCRIBED_OFF] = 1u;
    *reinterpret_cast<int32_t*>(buf.data() + ITEM_TYPE_OFF) = 3;
    *reinterpret_cast<uint64_t*>(buf.data() + ITEM_ID_QWORD_OFF) = id;
    _snprintf_s(reinterpret_cast<char*>(buf.data() + ITEM_FOLDER_STR_OFF), 64u, _TRUNCATE,
                "workshop_subscribed/%llu", static_cast<unsigned long long>(id));
}

static void __fastcall V1824MockWorkshopRefresh(void* mgrPtr, bool, bool, bool)
{
    if (!g_v1824WsCtx || !mgrPtr) return;
    g_v1824WsCtx->selSeenInsideRefresh =
        *reinterpret_cast<uintptr_t*>(g_mockExeBuffer + WORKSHOP_SELECTED_ITEM_RVA);
    // Simulate engine freeing old items and populating new allocations
    g_v1824WsCtx->item1Old.clear();
    g_v1824WsCtx->item2Old.clear();
    g_v1824WsCtx->mgrVec.clear();
    if (g_v1824WsCtx->keepItem1) {
        g_v1824WsCtx->mgrVec.push_back(g_v1824WsCtx->item1New.data());
    }
    g_v1824WsCtx->mgrVec.push_back(g_v1824WsCtx->item2New.data());
    WriteMockVectorHeader(reinterpret_cast<BYTE*>(mgrPtr) + WORKSHOP_MGR_ITEMS_BEGIN_OFF, g_v1824WsCtx->mgrVec);
}

static bool SubTest_V1824_WorkshopSelectedItemRefreshUaf()
{
    ResetMockWorldMemory();
    ModSync_Bind(&g_mockHost);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, nullptr);
    Determinism_SetActiveForTest(false);
    ModSync_SetTestSessionFilter(false, nullptr, 0);

    std::vector<BYTE> mgr(0xE8u, 0u);
    MockWorkshopRefreshCtx ctx;
    InitMockWorkshopItem(ctx.item1Old, 111001ull);
    InitMockWorkshopItem(ctx.item2Old, 222002ull);
    InitMockWorkshopItem(ctx.item1New, 111001ull);
    InitMockWorkshopItem(ctx.item2New, 222002ull);
    ctx.mgrVec = { ctx.item1Old.data(), ctx.item2Old.data() };
    WriteMockVectorHeader(mgr.data() + WORKSHOP_MGR_ITEMS_BEGIN_OFF, ctx.mgrVec);
    g_v1824WsCtx = &ctx;

    // Case A: selected item 111001 survives RefreshItems -> cleared during refresh, rebound to new allocation after
    *reinterpret_cast<uintptr_t*>(g_mockExeBuffer + WORKSHOP_SELECTED_ITEM_RVA) =
        reinterpret_cast<uintptr_t>(ctx.item1Old.data());
    *reinterpret_cast<uint8_t*>(g_mockExeBuffer + WORKSHOP_SELECTED_ACTIVE_RVA) = 1u;

    ModSync_InvokeWorkshopRefreshForTest(mgr.data(), &V1824MockWorkshopRefresh);
    TEST_CHECK(ctx.selSeenInsideRefresh == 0u);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(g_mockExeBuffer + WORKSHOP_SELECTED_ITEM_RVA) ==
               reinterpret_cast<uintptr_t>(ctx.item1New.data()));

    // Case B: session filter active excludes 111001 even though RefreshItems re-creates it -> must not rebind hidden item
    const uint64_t allowedOnly222 = 222002ull;
    ModSync_SetTestSessionFilter(true, &allowedOnly222, 1);
    *reinterpret_cast<uint8_t*>(g_mockExeBuffer + WORKSHOP_SELECTED_ACTIVE_RVA) = 1u;
    ModSync_InvokeWorkshopRefreshForTest(mgr.data(), &V1824MockWorkshopRefresh);
    TEST_CHECK(ctx.selSeenInsideRefresh == 0u);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(g_mockExeBuffer + WORKSHOP_SELECTED_ITEM_RVA) == 0u);
    TEST_CHECK(*reinterpret_cast<uint8_t*>(g_mockExeBuffer + WORKSHOP_SELECTED_ACTIVE_RVA) == 0u);
    ModSync_SetTestSessionFilter(false, nullptr, 0);

    // Case C: selected item 111001 is removed during RefreshItems -> pointer & active flag both cleared to 0
    ctx.keepItem1 = false;
    *reinterpret_cast<uintptr_t*>(g_mockExeBuffer + WORKSHOP_SELECTED_ITEM_RVA) =
        reinterpret_cast<uintptr_t>(ctx.item1New.data());
    *reinterpret_cast<uint8_t*>(g_mockExeBuffer + WORKSHOP_SELECTED_ACTIVE_RVA) = 1u;

    ModSync_InvokeWorkshopRefreshForTest(mgr.data(), &V1824MockWorkshopRefresh);
    TEST_CHECK(ctx.selSeenInsideRefresh == 0u);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(g_mockExeBuffer + WORKSHOP_SELECTED_ITEM_RVA) == 0u);
    TEST_CHECK(*reinterpret_cast<uint8_t*>(g_mockExeBuffer + WORKSHOP_SELECTED_ACTIVE_RVA) == 0u);

    g_v1824WsCtx = nullptr;
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1824_WeatherResetHashAndLockstepMute()
{
    ResetMockWorldMemory();
    Weather_Bind(&g_mockHost);
    StateHash_Bind(&g_mockHost);
    Determinism_Bind(&g_mockHost);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Pollute carry-over weather offsets AND non-weather adjacent offsets (0x5C0, 0xE64..0xE84, 0xE9C)
    *reinterpret_cast<float*>(world + WORLD_WEATHER_SNOW_DAY_TIMER_OFFSET) = 9.5f;
    *reinterpret_cast<int32_t*>(world + WORLD_WEATHER_SNOW_ACCUM_FLAG_OFFSET) = 7;
    *reinterpret_cast<int32_t*>(world + WORLD_WEATHER_SEASON_OFFSET) = 3;
    *reinterpret_cast<int32_t*>(world + WORLD_WEATHER_SNOWING_OFFSET) = 1;
    *reinterpret_cast<float*>(world + WORLD_WEATHER_SNOW_TIMER_OFFSET) = 4.2f;
    *reinterpret_cast<float*>(world + WORLD_WEATHER_TEMP_OFFSET) = -12.0f;
    *reinterpret_cast<float*>(world + WORLD_WEATHER_TEMP_TARGET_OFFSET) = -8.0f;
    *reinterpret_cast<float*>(world + WORLD_WEATHER_TEMP_TIMER_OFFSET) = 3.1f;
    *reinterpret_cast<float*>(world + WORLD_WEATHER_WIND_OFFSET) = 11.0f;
    *reinterpret_cast<float*>(world + WORLD_WEATHER_WIND_TARGET_OFFSET) = 12.0f;
    *reinterpret_cast<float*>(world + WORLD_WEATHER_WIND_TIMER_OFFSET) = 1.5f;
    *reinterpret_cast<int32_t*>(world + WORLD_WEATHER_SKY_OFFSET) = 3;
    *reinterpret_cast<float*>(world + WORLD_WEATHER_PRECIP_OFFSET) = 0.95f;
    *reinterpret_cast<float*>(world + WORLD_WEATHER_WETNESS_OFFSET) = 0.35f;

    *reinterpret_cast<int32_t*>(world + WORLD_DAY_START_RESET_OFFSET) = 42;
    *reinterpret_cast<float*>(world + 0xE64u) = 77.0f;
    *reinterpret_cast<float*>(world + 0xE84u) = 88.0f;
    *reinterpret_cast<int32_t*>(world + 0xE9Cu) = 13;

    struct SetSkyOverrideCapture {
        int calls = 0;
        void* world = nullptr;
        int targetSky = -99;
        int fromSky = -99;
        float blend = -1.0f;
        int32_t skyAtCall = -99;
    };
    static SetSkyOverrideCapture s_setSkyCap;
    s_setSkyCap = {};
    struct ScopedSetSkyOverride {
        ScopedSetSkyOverride()
        {
            Weather_SetSetSkyOverrideForTest([](void* wPtr, int targetSky, int fromSky, float blend) {
                ++s_setSkyCap.calls;
                s_setSkyCap.world = wPtr;
                s_setSkyCap.targetSky = targetSky;
                s_setSkyCap.fromSky = fromSky;
                s_setSkyCap.blend = blend;
                if (wPtr) {
                    s_setSkyCap.skyAtCall = *reinterpret_cast<const int32_t*>(
                        static_cast<const BYTE*>(wPtr) + WORLD_WEATHER_SKY_OFFSET);
                }
            });
        }
        ~ScopedSetSkyOverride() { Weather_SetSetSkyOverrideForTest(nullptr); }
    } setSkyGuard;

    *reinterpret_cast<int32_t*>(world + WORLD_WEATHER_SKY_OFFSET) = 2;
    Weather_ResetForDeterministicLoad(g_mockExeBuffer);
    TEST_CHECK(s_setSkyCap.calls == 1);
    TEST_CHECK(s_setSkyCap.world == world);
    TEST_CHECK(s_setSkyCap.targetSky == 0 && s_setSkyCap.fromSky == 0);
    TEST_CHECK_NEAR(s_setSkyCap.blend, 14.999f, 1e-4f);
    TEST_CHECK(s_setSkyCap.skyAtCall == 0);

    TEST_CHECK(*reinterpret_cast<float*>(world + WORLD_WEATHER_SNOW_DAY_TIMER_OFFSET) == 0.0f);
    TEST_CHECK(*reinterpret_cast<int32_t*>(world + WORLD_WEATHER_SNOW_ACCUM_FLAG_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<int32_t*>(world + WORLD_WEATHER_SEASON_OFFSET) == 1);
    TEST_CHECK(*reinterpret_cast<int32_t*>(world + WORLD_WEATHER_SNOWING_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<float*>(world + WORLD_WEATHER_SNOW_TIMER_OFFSET) == 0.0f);
    TEST_CHECK(*reinterpret_cast<float*>(world + WORLD_WEATHER_TEMP_OFFSET) == 24.0f);
    TEST_CHECK(*reinterpret_cast<float*>(world + WORLD_WEATHER_TEMP_TARGET_OFFSET) == 24.0f);
    TEST_CHECK(*reinterpret_cast<float*>(world + WORLD_WEATHER_TEMP_TIMER_OFFSET) == 0.0f);
    TEST_CHECK(*reinterpret_cast<float*>(world + WORLD_WEATHER_WIND_OFFSET) == 0.0f);
    TEST_CHECK(*reinterpret_cast<float*>(world + WORLD_WEATHER_WIND_TARGET_OFFSET) == 0.0f);
    TEST_CHECK(*reinterpret_cast<float*>(world + WORLD_WEATHER_WIND_TIMER_OFFSET) == 0.0f);
    TEST_CHECK(*reinterpret_cast<int32_t*>(world + WORLD_WEATHER_SKY_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<float*>(world + WORLD_WEATHER_PRECIP_OFFSET) == 0.0f);
    TEST_CHECK(*reinterpret_cast<float*>(world + WORLD_WEATHER_WETNESS_OFFSET) == 1.0f);

    // Render/camera/UI fields must remain untouched
    TEST_CHECK(*reinterpret_cast<int32_t*>(world + WORLD_DAY_START_RESET_OFFSET) == 42);
    TEST_CHECK(*reinterpret_cast<float*>(world + 0xE64u) == 77.0f);
    TEST_CHECK(*reinterpret_cast<float*>(world + 0xE84u) == 88.0f);
    TEST_CHECK(*reinterpret_cast<int32_t*>(world + 0xE9Cu) == 13);

    // 2. While Determinism_IsActive() is true, Weather_OnRemote / Weather_SyncTick / Weather_RunStepForTest
    //    must ignore/clear P2P WeatherWire and never overwrite WORLD weather.
    Determinism_SetActiveForTest(true);
    WeatherWire poison = {};
    poison.temperature = -5.0f;
    poison.temperatureTarget = -6.0f;
    poison.temperatureTimer = 2.0f;
    poison.wind = 5.0f;
    poison.windTarget = 6.0f;
    poison.windTimer = 1.0f;
    poison.snowing = 1;
    poison.snowTimer = 4.0f;
    poison.sky = 3;
    poison.wetness = 0.25f;
    Weather_OnRemote(poison);
    TEST_CHECK(!Weather_HasPendingRemoteForTest());
    Weather_SyncTick();
    Weather_RunStepForTest();
    TEST_CHECK(*reinterpret_cast<float*>(world + WORLD_WEATHER_TEMP_OFFSET) == 24.0f);
    TEST_CHECK(*reinterpret_cast<int32_t*>(world + WORLD_WEATHER_SNOWING_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<int32_t*>(world + WORLD_WEATHER_SKY_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<float*>(world + WORLD_WEATHER_WETNESS_OFFSET) == 1.0f);
    Determinism_SetActiveForTest(false);

    // 3. StateHash_Compute hashes safe weather offsets (e.g. 0xEA4 precip) and segment snow vector length
    //    topology ([seg+0xE8..0xF0)), while remaining invariant to render/camera/UI offsets
    //    (0x5C0, 0xE64..0xE84, 0xE9C) and per-subcell mutable tire-track/snowplow bytes.
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE*> blds = { bld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, blds);

    std::vector<BYTE> netMgr(0x300u, 0u);
    std::vector<BYTE> seg(0x200u, 0u);
    std::vector<uint8_t> snowBytes = { 12u, 34u, 56u };
    *reinterpret_cast<int32_t*>(seg.data() + SEG_TYPE_OFFSET) = 1;
    *reinterpret_cast<int32_t*>(seg.data() + SEG_DIRECTION_OFFSET) = 0;
    *reinterpret_cast<uint8_t**>(seg.data() + SEG_SNOW_BEGIN_OFFSET) = snowBytes.data();
    *reinterpret_cast<uint8_t**>(seg.data() + SEG_SNOW_END_OFFSET) = snowBytes.data() + 2u;
    std::vector<BYTE*> segs = { seg.data() };
    WriteMockVectorHeader(netMgr.data() + MGR_SEGMENTS_BEGIN_OFFSET, segs);
    *reinterpret_cast<BYTE**>(world + 0xF840u) = netMgr.data();

    StateSummary sBase = {}, sUnsafeMut = {}, sPrecipMut = {}, sSnowByteMut = {}, sSnowLenMut = {};
    TEST_CHECK(StateHash_Compute(&sBase));

    *reinterpret_cast<int32_t*>(world + WORLD_DAY_START_RESET_OFFSET) = 99;
    *reinterpret_cast<float*>(world + 0xE64u) = -123.0f;
    *reinterpret_cast<float*>(world + 0xE84u) = 456.0f;
    *reinterpret_cast<int32_t*>(world + 0xE9Cu) = 77;
    TEST_CHECK(StateHash_Compute(&sUnsafeMut));
    TEST_CHECK(sUnsafeMut.hashNetworks == sBase.hashNetworks);
    TEST_CHECK(StateHash_All(sUnsafeMut) == StateHash_All(sBase));

    *reinterpret_cast<float*>(world + WORLD_WEATHER_PRECIP_OFFSET) = 0.85f;
    TEST_CHECK(StateHash_Compute(&sPrecipMut));
    TEST_CHECK(sPrecipMut.hashNetworks != sBase.hashNetworks);

    *reinterpret_cast<float*>(world + WORLD_WEATHER_PRECIP_OFFSET) = 0.0f;
    snowBytes[1] = 99u;
    TEST_CHECK(StateHash_Compute(&sSnowByteMut));
    TEST_CHECK(sSnowByteMut.hashNetworks == sBase.hashNetworks);

    *reinterpret_cast<uint8_t**>(seg.data() + SEG_SNOW_END_OFFSET) = snowBytes.data() + 3u;
    TEST_CHECK(StateHash_Compute(&sSnowLenMut));
    TEST_CHECK(sSnowLenMut.hashNetworks != sBase.hashNetworks);

    // 4. DESYNC_DUMP[weather] logs distinct 16-hex weatherH= & netSegH= sub-hashes and skyIni=
    {
        std::vector<BYTE> fakeEngine(0x1000u, 0u);
        std::vector<BYTE> fakeLight(0x300u, 0u);
        strcpy_s(reinterpret_cast<char*>(fakeLight.data() + C3D_LIGHTING_INI_NAME_OFF), 64, "weathers/overcast1.ini");
        *reinterpret_cast<BYTE**>(fakeEngine.data() + C3D_ENGINE_BLEND_FROM_SKY_OFF) = fakeLight.data();
        *reinterpret_cast<BYTE**>(g_mockExeBuffer + ENGINE_RVA) = fakeEngine.data();

        auto captureWeatherDump = [](unsigned long long tick) -> std::string {
            static std::string s_buf;
            s_buf.clear();
            struct HostLogGuard {
                void (*orig)(const char*, ...);
                explicit HostLogGuard(void (*fn)(const char*, ...)) : orig(g_mockHost.log) { g_mockHost.log = fn; }
                ~HostLogGuard() { g_mockHost.log = orig; }
            } guard([](const char* fmt, ...) {
                if (!fmt) return;
                char line[512] = {};
                va_list ap;
                va_start(ap, fmt);
                vsnprintf_s(line, sizeof(line), _TRUNCATE, fmt, ap);
                va_end(ap);
                s_buf.append(line);
                s_buf.push_back('\n');
            });
            StateHash_LogDesyncBreakdown("networks", tick);
            return s_buf;
        };

        const std::string dumpOvercast = captureWeatherDump(42ULL);
        const size_t wPos = dumpOvercast.find("DESYNC_DUMP[weather] t=42 ");
        TEST_CHECK(wPos != std::string::npos);
        const size_t whPos = dumpOvercast.find("weatherH=", wPos);
        const size_t nhPos = dumpOvercast.find("netSegH=", wPos);
        TEST_CHECK(whPos != std::string::npos && nhPos != std::string::npos);
        const std::string weatherHex = dumpOvercast.substr(whPos + 9u, 16u);
        const std::string netSegHex = dumpOvercast.substr(nhPos + 8u, 16u);
        auto isHex16 = [](const std::string& s) {
            if (s.size() != 16u) return false;
            for (char c : s) {
                if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
            }
            return true;
        };
        TEST_CHECK(isHex16(weatherHex) && isHex16(netSegHex));
        TEST_CHECK(weatherHex != netSegHex);
        TEST_CHECK(dumpOvercast.find("skyIni=weathers/overcast1.ini", wPos) != std::string::npos);

        *reinterpret_cast<BYTE**>(fakeEngine.data() + C3D_ENGINE_BLEND_FROM_SKY_OFF) = nullptr;
        const std::string dumpNone = captureWeatherDump(43ULL);
        const size_t wPos2 = dumpNone.find("DESYNC_DUMP[weather] t=43 ");
        TEST_CHECK(wPos2 != std::string::npos);
        TEST_CHECK(dumpNone.find("skyIni=<none>", wPos2) != std::string::npos);
        *reinterpret_cast<BYTE**>(g_mockExeBuffer + ENGINE_RVA) = nullptr;
    }

    ResetMockWorldMemory();
    return true;
}

} // namespace

bool Test_V1824_FiveCrashFixes()
{
    printf("    [V1824-1: C3DDLL64 WaveFile::ReadMMIO short/invalid fmt cbSize guard] ...\n");
    fflush(stdout);
    if (!SubTest_V1824_WaveFileReadMmioGuard()) return false;

    printf("    [V1824-2a: C3DDLL64 RenderBMF_VertexBuffer OOB page & null texture guard] ...\n");
    fflush(stdout);
    if (!SubTest_V1824_RenderBmfVertexBufferGuard()) return false;

    printf("    [V1824-2b: LoadingLoop post-LoadWorld quiesce fence until StopLoadingScreen] ...\n");
    fflush(stdout);
    if (!SubTest_V1824_LoadingLoopPostLoadQuiesce()) return false;

    printf("    [V1824-3&4: RemoteReplay OpenWindows notify/guard & Site/Office link scrub] ...\n");
    fflush(stdout);
    if (!SubTest_V1824_RemoteReplayOpenWindowAndSiteOfficeScrub()) return false;

    printf("    [V1824-5: WORKSHOP_SELECTED_ITEM_RVA UAF save/clear/rebind on RefreshItems] ...\n");
    fflush(stdout);
    if (!SubTest_V1824_WorkshopSelectedItemRefreshUaf()) return false;

    printf("    [V1824-6: Weather deterministic load reset, lockstep mute & precip/snow StateHash] ...\n");
    fflush(stdout);
    if (!SubTest_V1824_WeatherResetHashAndLockstepMute()) return false;

    return true;
}

namespace {

static std::vector<BYTE*> g_v1825CityListStorage;
static int g_v1825CityDeleteResult = 1;
static void* g_v1825LastDeletedCity = nullptr;
static int g_v1825CityDeleteCalls = 0;

static bool MockCityDeleteHandler(void* world, void* city)
{
    (void)world;
    ++g_v1825CityDeleteCalls;
    g_v1825LastDeletedCity = city;
    if (!g_v1825CityDeleteResult) return false;
    auto it = std::find(g_v1825CityListStorage.begin(), g_v1825CityListStorage.end(),
                        static_cast<BYTE*>(city));
    if (it != g_v1825CityListStorage.end()) {
        g_v1825CityListStorage.erase(it);
        BYTE* worldPtr = g_mockExeBuffer + WORLD_RVA;
        WriteMockVectorHeader(worldPtr + 0x103E8u, g_v1825CityListStorage);
    }
    return true;
}

static int g_v1825VehWndClearCalls = 0;
static void* g_v1825LastVehWndCleared = nullptr;

static void MockWndClearCaches(void* world, void* wnd)
{
    (void)world;
    ++g_v1825VehWndClearCalls;
    g_v1825LastVehWndCleared = wnd;
}

static bool SubTest_Wave2Part1_Mode0ResearchIsolation()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> rItems(2u * RESEARCH_ITEM_STRIDE, 0u);
    *reinterpret_cast<int32_t*>(rItems.data() + RESEARCH_ITEM_AVAILABLE_OFFSET) = 1;
    *reinterpret_cast<float*>(rItems.data() + RESEARCH_ITEM_PROGRESS_OFFSET) = 12.5f;
    *reinterpret_cast<BYTE**>(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET) = rItems.data();
    *reinterpret_cast<BYTE**>(world + WORLD_RESEARCH_VEC_END_OFFSET) = rItems.data() + rItems.size();
    world[WORLD_RESEARCH_UNLOCKS_OFFSET] = 0x55u;

    std::filesystem::path dir = std::filesystem::path(g_mockBaseDir) / "v1825_mode0_stale";
    std::filesystem::path outDir = std::filesystem::path(g_mockBaseDir) / "v1825_mode0_out";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::remove_all(outDir, ec);
    std::filesystem::create_directories(dir, ec);
    std::filesystem::create_directories(outDir, ec);

    {
        FILE* f = nullptr;
        TEST_CHECK(fopen_s(&f, (dir / "republicmp_coop.ini").string().c_str(), "wb") == 0 && f);
        fprintf(f,
                "coop_mode=0\n"
                "state1_research_unlocked=1\n"
                "state2_research_unlocked=2\n"
                "engine_research_unlocked=1\n"
                "engine_research_active=1\n"
                "veh_licenses_state1_unlocked=1\n"
                "space_milestones_state1=1,0,0\n"
                "orbit_owners=1,2\n");
        fclose(f);
    }
    {
        FILE* f1 = nullptr;
        FILE* f2 = nullptr;
        BYTE junk[64] = {};
        memset(junk, 0xA5, sizeof(junk));
        TEST_CHECK(fopen_s(&f1, (dir / "research_state1.bin").string().c_str(), "wb") == 0 && f1);
        fwrite(junk, 1, sizeof(junk), f1);
        fclose(f1);
        TEST_CHECK(fopen_s(&f2, (dir / "research_state2.bin").string().c_str(), "wb") == 0 && f2);
        fwrite(junk, 1, sizeof(junk), f2);
        fclose(f2);
    }

    TEST_CHECK(TwoStates_ReadSaveMetaFromDir(dir.string().c_str(), true));
    TEST_CHECK(TwoStates_GetMode() == COOP_MODE_ONE_STATE);
    TEST_CHECK(world[WORLD_RESEARCH_UNLOCKS_OFFSET] == 0x55u);
    TEST_CHECK(*reinterpret_cast<float*>(rItems.data() + RESEARCH_ITEM_PROGRESS_OFFSET) == 12.5f);

    TwoStates_OnAnyWorldLoaded(true);
    TEST_CHECK(world[WORLD_RESEARCH_UNLOCKS_OFFSET] == 0x55u);
    TEST_CHECK(*reinterpret_cast<float*>(rItems.data() + RESEARCH_ITEM_PROGRESS_OFFSET) == 12.5f);

    TEST_CHECK(TwoStates_WriteSaveMetaToDir(outDir.string().c_str()));
    TEST_CHECK(!std::filesystem::exists(outDir / "research_state1.bin", ec));
    TEST_CHECK(!std::filesystem::exists(outDir / "research_state2.bin", ec));

    std::string iniText;
    {
        FILE* f = nullptr;
        TEST_CHECK(fopen_s(&f, (outDir / "republicmp_coop.ini").string().c_str(), "rb") == 0 && f);
        char buf[1024] = {};
        size_t n = fread(buf, 1, sizeof(buf) - 1u, f);
        fclose(f);
        iniText.assign(buf, n);
    }
    TEST_CHECK(iniText.find("coop_mode=0") != std::string::npos);
    TEST_CHECK(iniText.find("state1_research") == std::string::npos);
    TEST_CHECK(iniText.find("engine_research") == std::string::npos);
    TEST_CHECK(iniText.find("space_milestones") == std::string::npos);
    TEST_CHECK(iniText.find("orbit_owners") == std::string::npos);

    std::filesystem::remove_all(dir, ec);
    std::filesystem::remove_all(outDir, ec);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Wave2Part1_CityDeleteReturnAndWindowClose()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> cityA(CITY_STRUCT_BYTES, 0u);
    std::vector<BYTE> cityB(CITY_STRUCT_BYTES, 0u);
    const float posA[3] = { 100.0f, 10.0f, 200.0f };
    const float posB[3] = { 300.0f, 10.0f, 400.0f };
    memcpy(cityA.data() + 4u, posA, sizeof(posA));
    memcpy(cityB.data() + 4u, posB, sizeof(posB));
    unsigned wordsA[3] = {};
    memcpy(wordsA, posA, sizeof(wordsA));
    const unsigned checkA = Ref_FnvWords(wordsA, 3);

    g_v1825CityListStorage = { cityA.data(), cityB.data() };
    WriteMockVectorHeader(world + 0x103E8u, g_v1825CityListStorage);

    std::vector<BYTE> wndA(0x300u, 0u);
    std::vector<BYTE> wndB(0x300u, 0u);
    *reinterpret_cast<uintptr_t*>(wndA.data() + WND_BUILDING_PTR_OFFSET) = reinterpret_cast<uintptr_t>(cityA.data());
    *reinterpret_cast<uintptr_t*>(wndB.data() + WND_BUILDING_PTR_OFFSET) = reinterpret_cast<uintptr_t>(cityB.data());
    std::vector<BYTE*> wins = { wndA.data(), wndB.data() };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA, wins);

    // 1. Engine refuses delete (returns false): list size unchanged, shouldClose untouched, returns false.
    g_v1825CityDeleteResult = 0;
    g_v1825CityDeleteCalls = 0;
    g_v1825LastDeletedCity = nullptr;
    TEST_CHECK(!Rename_InvokeApplyCityDeleteForTest(0u, checkA, &MockCityDeleteHandler));
    TEST_CHECK(g_v1825CityDeleteCalls == 1);
    TEST_CHECK(g_v1825LastDeletedCity == cityA.data());
    TEST_CHECK(g_v1825CityListStorage.size() == 2u);
    TEST_CHECK(wndA[WND_SHOULD_CLOSE_OFFSET] == 0u);
    TEST_CHECK(wndB[WND_SHOULD_CLOSE_OFFSET] == 0u);

    // 2. Engine accepts delete (returns true): matching window marked shouldClose=1, wndB preserved.
    g_v1825CityDeleteResult = 1;
    TEST_CHECK(Rename_InvokeApplyCityDeleteForTest(0u, checkA, &MockCityDeleteHandler));
    TEST_CHECK(g_v1825CityDeleteCalls == 2);
    TEST_CHECK(g_v1825CityListStorage.size() == 1u);
    TEST_CHECK(g_v1825CityListStorage[0] == cityB.data());
    TEST_CHECK(wndA[WND_SHOULD_CLOSE_OFFSET] == 1u);
    TEST_CHECK(wndB[WND_SHOULD_CLOSE_OFFSET] == 0u);

    // 3. Post-CITY_DELETE scrub rebinds >1000m buildings and null-type road construction sites
    //    pointing to deletedCity (or a non-surviving city) onto the nearest surviving city.
    std::vector<BYTE> cityC(CITY_STRUCT_BYTES, 0u);
    std::vector<BYTE> cityDying(CITY_STRUCT_BYTES, 0u);
    std::vector<BYTE> cityNearEast(CITY_STRUCT_BYTES, 0u);
    const float posC[3] = { 2000.0f, 10.0f, 0.0f };
    const float posDying[3] = { 1800.0f, 10.0f, 0.0f };
    const float posNearEast[3] = { 1700.0f, 10.0f, 0.0f };
    memcpy(cityC.data() + 4u, posC, sizeof(posC));
    memcpy(cityDying.data() + 4u, posDying, sizeof(posDying));
    cityDying[CITY_MARKED_FOR_DELETE_OFFSET] = 1u; // marked for delete: must be ignored
    memcpy(cityNearEast.data() + 4u, posNearEast, sizeof(posNearEast));
    g_v1825CityListStorage = { cityB.data(), cityC.data(), cityDying.data(), cityNearEast.data() };
    WriteMockVectorHeader(world + 0x103E8u, g_v1825CityListStorage);

    std::vector<BYTE> farBld(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> farBldType(0x400u, 0u);
    *reinterpret_cast<BYTE**>(farBld.data() + BLD_TYPE_OFFSET) = farBldType.data();
    *reinterpret_cast<float*>(farBld.data() + OBJ_POS_OFFSET) = 1840.0f;
    *reinterpret_cast<float*>(farBld.data() + OBJ_POS_OFFSET + 8u) = 0.0f;
    *reinterpret_cast<uintptr_t*>(farBld.data() + BLD_AREA_PTR_OFF) = reinterpret_cast<uintptr_t>(cityA.data());
    std::vector<BYTE*> farBlds = { farBld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, farBlds);

    std::vector<BYTE> roadSite(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> seg(0x80u, 0u);
    std::vector<BYTE> n0(0x20u, 0u), n1(0x20u, 0u);
    *reinterpret_cast<float*>(n0.data() + 4u) = 250.0f;
    *reinterpret_cast<float*>(n0.data() + 12u) = 380.0f;
    *reinterpret_cast<float*>(n1.data() + 4u) = 350.0f;
    *reinterpret_cast<float*>(n1.data() + 12u) = 420.0f;
    *reinterpret_cast<BYTE**>(seg.data() + RAIL_SEG_NODE0_OFFSET) = n0.data();
    *reinterpret_cast<BYTE**>(seg.data() + RAIL_SEG_NODE1_OFFSET) = n1.data();
    *reinterpret_cast<BYTE**>(roadSite.data() + BLD_TYPE_OFFSET) = nullptr;
    *reinterpret_cast<BYTE**>(roadSite.data() + BLD_CONSTR_SITE_PTR_OFFSET) = seg.data();
    *reinterpret_cast<uintptr_t*>(roadSite.data() + BLD_AREA_PTR_OFF) = reinterpret_cast<uintptr_t>(cityA.data());
    std::vector<BYTE*> conSites = { roadSite.data() };
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conSites);

    TEST_CHECK(Rename_ScrubDeletedCityPtrsForTest(world, cityA.data()) == 2u);
    TEST_CHECK(*reinterpret_cast<BYTE**>(farBld.data() + BLD_AREA_PTR_OFF) == cityNearEast.data());
    TEST_CHECK(*reinterpret_cast<BYTE**>(roadSite.data() + BLD_AREA_PTR_OFF) == cityB.data());

    // Calling again is idempotent (0 residual pointers).
    TEST_CHECK(Rename_ScrubDeletedCityPtrsForTest(world, cityA.data()) == 0u);

    // deletedCity == nullptr still detects removed pointers absent from CITY_LIST.
    *reinterpret_cast<uintptr_t*>(farBld.data() + BLD_AREA_PTR_OFF) = reinterpret_cast<uintptr_t>(cityA.data());
    TEST_CHECK(Rename_ScrubDeletedCityPtrsForTest(world, nullptr) == 1u);
    TEST_CHECK(*reinterpret_cast<BYTE**>(farBld.data() + BLD_AREA_PTR_OFF) == cityNearEast.data());

    // Deleting the last surviving city clears residual BLD_AREA_PTR_OFF pointers to nullptr.
    g_v1825CityListStorage.clear();
    WriteMockVectorHeader(world + 0x103E8u, g_v1825CityListStorage);
    TEST_CHECK(Rename_ScrubDeletedCityPtrsForTest(world, cityB.data()) == 2u);
    TEST_CHECK(*reinterpret_cast<BYTE**>(farBld.data() + BLD_AREA_PTR_OFF) == nullptr);
    TEST_CHECK(*reinterpret_cast<BYTE**>(roadSite.data() + BLD_AREA_PTR_OFF) == nullptr);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Wave2Part1_NotifyDestroyedVehicleWndClear()
{
    ResetMockWorldMemory();
    std::vector<BYTE> bld1(0x100u, 0u);
    std::vector<BYTE> bld2(0x100u, 0u);
    std::vector<BYTE> veh(0x100u, 0u);

    std::vector<BYTE> wndBld(0x300u, 0u);
    std::vector<BYTE> wndVeh(0x300u, 0u);
    std::vector<BYTE> wndLine(0x300u, 0u);
    std::vector<BYTE> lineSub(0x240u, 0u);
    std::vector<uintptr_t> subBlds = {
        reinterpret_cast<uintptr_t>(bld1.data()),
        reinterpret_cast<uintptr_t>(bld2.data()),
    };

    *reinterpret_cast<uintptr_t*>(wndBld.data() + WND_BUILDING_PTR_OFFSET) = reinterpret_cast<uintptr_t>(bld1.data());
    *reinterpret_cast<int32_t*>(wndBld.data() + WND_KIND_OFFSET) = 0;

    *reinterpret_cast<uintptr_t*>(wndVeh.data() + WND_BUILDING_PTR_OFFSET) = reinterpret_cast<uintptr_t>(veh.data());
    *reinterpret_cast<int32_t*>(wndVeh.data() + WND_KIND_OFFSET) = 1;
    *reinterpret_cast<uintptr_t*>(wndVeh.data() + WND_CACHE_PTR0_OFFSET) = 0x11110000ULL;
    *reinterpret_cast<uintptr_t*>(wndVeh.data() + WND_CACHE_PTR1_OFFSET) = 0x22220000ULL;
    *reinterpret_cast<uintptr_t*>(wndVeh.data() + WND_CACHE_PTR2_OFFSET) = 0x33330000ULL;

    WriteMockVectorHeader(lineSub.data() + WND_SUB_BLDS_BEGIN_OFF, subBlds);
    *reinterpret_cast<int32_t*>(wndLine.data() + WND_KIND_OFFSET) = 8;
    *reinterpret_cast<uintptr_t*>(wndLine.data() + WND_SUB_PTR_OFFSET) = reinterpret_cast<uintptr_t>(lineSub.data());

    std::vector<BYTE*> wins = { wndBld.data(), wndVeh.data(), wndLine.data() };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA, wins);

    g_v1825VehWndClearCalls = 0;
    g_v1825LastVehWndCleared = nullptr;
    Commands_SetWndClearCachesForTest(&MockWndClearCaches);
    Commands_BeginRemoteReplayScope();
    TEST_CHECK(Commands_IsApplyingRemote());

    Commands_NotifyBuildingDestroyed(reinterpret_cast<uintptr_t>(bld1.data()));
    TEST_CHECK(wndBld[WND_SHOULD_CLOSE_OFFSET] == 1u);
    TEST_CHECK(g_v1825VehWndClearCalls == 1);
    TEST_CHECK(g_v1825LastVehWndCleared == wndVeh.data());
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(wndVeh.data() + WND_CACHE_PTR0_OFFSET) == 0ULL);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(wndVeh.data() + WND_CACHE_PTR1_OFFSET) == 0ULL);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(wndVeh.data() + WND_CACHE_PTR2_OFFSET) == 0ULL);

    uintptr_t subBeg = *reinterpret_cast<uintptr_t*>(lineSub.data() + WND_SUB_BLDS_BEGIN_OFF);
    uintptr_t subEnd = *reinterpret_cast<uintptr_t*>(lineSub.data() + WND_SUB_BLDS_END_OFF);
    TEST_CHECK(subEnd - subBeg == sizeof(uintptr_t));
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(subBeg) == reinterpret_cast<uintptr_t>(bld2.data()));

    Commands_EndRemoteReplayScope();

    // Probe helper smoke-check: arms around RemoteReplayScope, verifies all 3 window guards & restores vector.
    Commands_ArmRemoteWindowSafetyProbe(reinterpret_cast<uintptr_t>(bld2.data()),
                                        reinterpret_cast<uintptr_t>(veh.data()));
    Commands_BeginRemoteReplayScope();
    Commands_NotifyBuildingDestroyed(reinterpret_cast<uintptr_t>(bld2.data()));
    Commands_EndRemoteReplayScope();
    int trig = 0, bClosed = 0, vCleared = 0, lErased = 0, rest = 0;
    TEST_CHECK(Commands_ReadRemoteWindowSafetyResult(&trig, &bClosed, &vCleared, &lErased, &rest));
    TEST_CHECK(trig == 1 && bClosed == 1 && vCleared == 1 && lErased == 1 && rest == 1);

    Commands_SetWndClearCachesForTest(nullptr);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Wave2Part1_LineAcceptOwnershipGate()
{
    ResetMockWorldMemory();
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_OnWorldLoaded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> borderSov(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> stWest(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> stEast(BUILDING_STRUCT_BYTES, 0u);
    *reinterpret_cast<BYTE**>(world + WORLD_SOVIET_BORDER_BLD_OFF) = borderSov.data();

    const int wKey = TwoStates_BuildingPosKey(-1500.0f, -1500.0f);
    const int eKey = TwoStates_BuildingPosKey(1500.0f, 1500.0f);
    *reinterpret_cast<int32_t*>(stWest.data()) = wKey;
    *reinterpret_cast<float*>(stWest.data() + OBJ_POS_OFFSET) = -1500.0f;
    *reinterpret_cast<float*>(stWest.data() + OBJ_POS_OFFSET + 8u) = -1500.0f;
    *reinterpret_cast<int32_t*>(stEast.data()) = eKey;
    *reinterpret_cast<float*>(stEast.data() + OBJ_POS_OFFSET) = 1500.0f;
    *reinterpret_cast<float*>(stEast.data() + OBJ_POS_OFFSET + 8u) = 1500.0f;

    std::vector<BYTE> vehWest(VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> vehEast(VEHICLE_STRUCT_BYTES, 0u);
    *reinterpret_cast<int32_t*>(vehWest.data() + VEH_ID_OFFSET) = 8101;
    *reinterpret_cast<int32_t*>(vehEast.data() + VEH_ID_OFFSET) = 8102;
    TwoStates_RegisterVehicleOwner(8101, 1);
    TwoStates_RegisterVehicleOwner(8102, 2);

    std::vector<BYTE> line(0x400u, 0u);
    std::vector<BYTE*> vehVec = { vehWest.data() };
    std::vector<BYTE*> stVec = { borderSov.data() };
    WriteMockVectorHeader(line.data() + 0x240u, vehVec);
    WriteMockVectorHeader(line.data() + 0x210u, stVec);

    // 1. Own vehicle + border station only: owner 1 allowed, owner 2 rejected.
    TEST_CHECK(LineAccept_CheckOwnershipForTest(reinterpret_cast<unsigned __int64>(line.data()), 1));
    TEST_CHECK(!LineAccept_CheckOwnershipForTest(reinterpret_cast<unsigned __int64>(line.data()), 2));

    // 2. Rival station only (no vehicles): owner 1 rejected, owner 2 allowed.
    vehVec.clear();
    stVec = { stEast.data() };
    WriteMockVectorHeader(line.data() + 0x240u, vehVec);
    WriteMockVectorHeader(line.data() + 0x210u, stVec);
    TEST_CHECK(!LineAccept_CheckOwnershipForTest(reinterpret_cast<unsigned __int64>(line.data()), 1));
    TEST_CHECK(LineAccept_CheckOwnershipForTest(reinterpret_cast<unsigned __int64>(line.data()), 2));

    // 3. Mixed stations (west + east): owner 1 allowed when no foreign vehicle, blocked when vehEast attached.
    stVec = { stWest.data(), stEast.data() };
    WriteMockVectorHeader(line.data() + 0x210u, stVec);
    TEST_CHECK(LineAccept_CheckOwnershipForTest(reinterpret_cast<unsigned __int64>(line.data()), 1));
    vehVec = { vehEast.data() };
    WriteMockVectorHeader(line.data() + 0x240u, vehVec);
    TEST_CHECK(!LineAccept_CheckOwnershipForTest(reinterpret_cast<unsigned __int64>(line.data()), 1));

    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Wave2Part1_FactoryDirectionOwnership()
{
    ResetMockWorldMemory();
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_OnWorldLoaded();

    RoadSyncDirectionMsg westDir = {};
    westDir.category = ROAD_SYNC_CATEGORY_FACTORYCONN;
    westDir.piece.segStart[0] = -1500.0f;
    westDir.piece.segStart[2] = -1500.0f;
    westDir.piece.segEnd[0] = -1484.0f;
    westDir.piece.segEnd[2] = -1500.0f;
    westDir.direction = 1;

    RoadSyncDirectionMsg eastDir = {};
    eastDir.category = ROAD_SYNC_CATEGORY_FACTORYCONN;
    eastDir.piece.segStart[0] = 1500.0f;
    eastDir.piece.segStart[2] = 1500.0f;
    eastDir.piece.segEnd[0] = 1516.0f;
    eastDir.piece.segEnd[2] = 1500.0f;
    eastDir.direction = 2;

    TEST_CHECK(RoadSync_IsCommandDirectionAllowedForOwner(westDir, 1));
    TEST_CHECK(!RoadSync_IsCommandDirectionAllowedForOwner(westDir, 2));
    TEST_CHECK(!RoadSync_IsCommandDirectionAllowedForOwner(eastDir, 1));
    TEST_CHECK(RoadSync_IsCommandDirectionAllowedForOwner(eastDir, 2));

    TwoStates_BeginCommand(1);
    TEST_CHECK(!RoadSync_ApplyCommandDirection(eastDir));
    TwoStates_EndCommand(1);

    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Wave2Part1_ReadNewestLinePtrEx()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> lineA(0x80u, 0u), lineB(0x80u, 0u), lineC(0x80u, 0u);
    std::vector<BYTE*> k0Vec = { lineA.data() };
    std::vector<BYTE*> k1Vec = { lineB.data() };
    std::vector<BYTE> linesMgr(0x40u, 0u);
    WriteMockVectorHeader(linesMgr.data(), k0Vec);
    WriteMockVectorHeader(linesMgr.data() + 0x18u, k1Vec);
    *reinterpret_cast<BYTE**>(world + WORLD_LINES_OFFSET) = linesMgr.data();

    int k0Before = -1, k1Before = -1;
    TEST_CHECK(GameCalls_ReadLineManagerCounts(&k0Before, &k1Before));
    TEST_CHECK(k0Before == 1 && k1Before == 1);

    unsigned long long linePtr = 0ULL;
    int totalLines = 0;
    // Neither vector grew -> Ex rejects stale selection; legacy picks k0Vec.back().
    TEST_CHECK(!GameCalls_ReadNewestLinePtrEx(k0Before, k1Before, &linePtr, &totalLines));
    TEST_CHECK(totalLines == 2 && linePtr == 0ULL);
    TEST_CHECK(GameCalls_ReadNewestLinePtr(&linePtr, &totalLines));
    TEST_CHECK(linePtr == reinterpret_cast<unsigned long long>(lineA.data()));

    // When k1 grows even though k0 is non-empty, Ex returns k1Vec.back() (lineC).
    k1Vec.push_back(lineC.data());
    WriteMockVectorHeader(linesMgr.data() + 0x18u, k1Vec);
    TEST_CHECK(GameCalls_ReadNewestLinePtrEx(k0Before, k1Before, &linePtr, &totalLines));
    TEST_CHECK(totalLines == 3 && linePtr == reinterpret_cast<unsigned long long>(lineC.data()));

    // GameCalls_IsLinePtrInManager tracks both k0Vec and k1Vec membership.
    TEST_CHECK(GameCalls_IsLinePtrInManager(reinterpret_cast<unsigned long long>(lineA.data())));
    TEST_CHECK(GameCalls_IsLinePtrInManager(reinterpret_cast<unsigned long long>(lineC.data())));
    k1Vec.pop_back();
    WriteMockVectorHeader(linesMgr.data() + 0x18u, k1Vec);
    TEST_CHECK(!GameCalls_IsLinePtrInManager(reinterpret_cast<unsigned long long>(lineC.data())));

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Wave2Part1_LineAcceptPublicGcGuard()
{
    ResetMockWorldMemory();
    const unsigned char sigLCopy[16] = { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0x11, 0x05, 0x00, 0x00, 0x48, 0x8b, 0xc4, 0x44, 0x88, 0x48, 0x20 };
    const unsigned char sigLMerge[16] = { 0x48, 0x89, 0x4c, 0x24, 0x08, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41 };
    const unsigned char sigLDirty[16] = { 0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48 };
    const unsigned char sigLVeh[16] = { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0xf5, 0x02, 0x00, 0x00, 0x53, 0x41, 0x56, 0x48, 0x83, 0xec, 0x38 };
    const unsigned char sigLName[16] = { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0x78, 0x01, 0x00, 0x00, 0x4c, 0x8b, 0xdc, 0x56, 0x48, 0x81, 0xec };
    memcpy(g_mockExeBuffer + 0x4BBCB0, sigLCopy, 16);
    memcpy(g_mockExeBuffer + 0x4BAA20, sigLMerge, 16);
    memcpy(g_mockExeBuffer + 0x245730, sigLDirty, 16);
    memcpy(g_mockExeBuffer + 0x4BDAD0, sigLVeh, 16);
    memcpy(g_mockExeBuffer + 0x4BFA80, sigLName, 16);

    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_OnWorldLoaded();
    Commands_SetSession(COMMANDS_OFF);
    Commands_SetSession(COMMANDS_HOST);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> line(0x290u, 0u);
    std::vector<BYTE*> k0Vec = { line.data() };
    std::vector<BYTE> linesMgr(0x40u, 0u);
    WriteMockVectorHeader(linesMgr.data(), k0Vec);
    *reinterpret_cast<BYTE**>(world + WORLD_LINES_OFFSET) = linesMgr.data();

    std::vector<BYTE> vehWest(VEHICLE_STRUCT_BYTES, 0u);
    *reinterpret_cast<int32_t*>(vehWest.data() + VEH_ID_OFFSET) = 8201;
    TwoStates_RegisterVehicleOwner(8201, 1);
    std::vector<BYTE*> vehVec = { vehWest.data() };
    WriteMockVectorHeader(line.data() + 0x240u, vehVec);

    // 1. 0-station public line: keeps pub=1 (prevents 0x4BC740 private-GC), toggles measure 0->42, restores pre-capture.
    line[1] = 1u;
    *reinterpret_cast<int32_t*>(line.data() + 0x25Cu) = 0;
    unsigned char oldPub = 0u, newPub = 0u;
    int oldMeasure = -1, newMeasure = -1;
    TEST_CHECK(LineAccept_SubmitSmokeTogglePublic(reinterpret_cast<unsigned __int64>(line.data()), 1,
                                                   &oldPub, &newPub, &oldMeasure, &newMeasure));
    TEST_CHECK(oldPub == 1u && newPub == 1u);
    TEST_CHECK(oldMeasure == 0 && newMeasure == 42);
    TEST_CHECK(line[1] == 1u && *reinterpret_cast<const int32_t*>(line.data() + 0x25Cu) == 0);
    TEST_CHECK(Commands_Due(0));
    TEST_CHECK(!LineAccept_CheckOwnershipForTest(reinterpret_cast<unsigned __int64>(line.data()), 2));

    // 2. 2-station public line: allows toggling pub 1->0 and measure 42->43.
    std::vector<BYTE> st1(BUILDING_STRUCT_BYTES, 0u), st2(BUILDING_STRUCT_BYTES, 0u);
    *reinterpret_cast<int32_t*>(st1.data()) = TwoStates_BuildingPosKey(-1200.0f, 0.0f);
    *reinterpret_cast<float*>(st1.data() + OBJ_POS_OFFSET) = -1200.0f;
    *reinterpret_cast<int32_t*>(st2.data()) = TwoStates_BuildingPosKey(-1100.0f, 0.0f);
    *reinterpret_cast<float*>(st2.data() + OBJ_POS_OFFSET) = -1100.0f;
    std::vector<BYTE*> bldVec = { st1.data(), st2.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec);
    WriteMockVectorHeader(line.data() + 0x210u, bldVec);
    *reinterpret_cast<int32_t*>(line.data() + 0x25Cu) = 42;
    Commands_SetSession(COMMANDS_OFF);
    Commands_SetSession(COMMANDS_HOST);
    TEST_CHECK(LineAccept_SubmitSmokeTogglePublic(reinterpret_cast<unsigned __int64>(line.data()), 1,
                                                   &oldPub, &newPub, &oldMeasure, &newMeasure));
    TEST_CHECK(oldPub == 1u && newPub == 0u);
    TEST_CHECK(oldMeasure == 42 && newMeasure == 43);

    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

static void InitMockRoadSeg(std::vector<BYTE>& seg, std::vector<BYTE>& n0, std::vector<BYTE>& n1,
                            float x0, float y0, float z0, float x1, float y1, float z1)
{
    seg.assign(0x80u, 0u);
    n0.assign(0x20u, 0u);
    n1.assign(0x20u, 0u);
    const float p0[3] = { x0, y0, z0 };
    const float p1[3] = { x1, y1, z1 };
    memcpy(n0.data() + 4u, p0, sizeof(p0));
    memcpy(n1.data() + 4u, p1, sizeof(p1));
    *reinterpret_cast<BYTE**>(seg.data() + 0x20u) = n0.data();
    *reinterpret_cast<BYTE**>(seg.data() + 0x28u) = n1.data();
}

static bool SubTest_Wave2Part1_ClearBuildSiteNetworkExclusion()
{
    ResetMockWorldMemory();
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_OnWorldLoaded();
    SmokeProbe_SetExeBase(g_mockExeBuffer);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> roadMgr(0x300u, 0u), pedMgr(0x300u, 0u);
    *reinterpret_cast<BYTE**>(world + 0xF840u) = roadMgr.data();
    *reinterpret_cast<BYTE**>(world + 0xFA08u) = pedMgr.data();

    // West anchor road (-918,20,392)->(-882,20,392): midpoint=(-900,392), perp=(0,0,1).
    std::vector<BYTE> roadSeg, rn0, rn1;
    InitMockRoadSeg(roadSeg, rn0, rn1, -918.0f, 20.0f, 392.0f, -882.0f, 20.0f, 392.0f);
    std::vector<BYTE*> roadSegs = { roadSeg.data() };
    WriteMockVectorHeader(roadMgr.data() + 0x2B0u, roadSegs);

    float cands[4][3] = {};
    int nFound = SmokeProbe_FindClearBuildSites(1, false, 44.0f, cands, nullptr, 4);
    TEST_CHECK(nFound >= 2);
    TEST_CHECK(fabsf(cands[0][0] - (-900.0f)) < 1.0f && fabsf(cands[0][2] - 420.0f) < 1.0f);

    // Place pedestrian path across (-900,420): IsCandidateBuildPosValid must reject it and pick (-900,364).
    std::vector<BYTE> pedSeg, pn0, pn1;
    InitMockRoadSeg(pedSeg, pn0, pn1, -900.0f, 20.0f, 412.0f, -900.0f, 20.0f, 428.0f);
    std::vector<BYTE*> pedSegs = { pedSeg.data() };
    WriteMockVectorHeader(pedMgr.data() + 0x2B0u, pedSegs);

    nFound = SmokeProbe_FindClearBuildSites(1, false, 44.0f, cands, nullptr, 4);
    TEST_CHECK(nFound >= 1);
    TEST_CHECK(fabsf(cands[0][0] - (-900.0f)) < 1.0f && fabsf(cands[0][2] - 364.0f) < 1.0f);

    // SmokeProbe_FindOwnedConstructionOfficePtr must match cat 0x0C ($TYPE_CONSTRUCTION_OFFICE) and skip 0x31.
    std::vector<BYTE> coTypeWrong(0x400u, 0u), coTypeRight(0x400u, 0u);
    *reinterpret_cast<int32_t*>(coTypeWrong.data() + 0x368u) = 0x31;
    *reinterpret_cast<int32_t*>(coTypeRight.data() + 0x368u) = 0x0C;
    std::vector<BYTE> bldWrong(BUILDING_STRUCT_BYTES, 0u), bldRight(BUILDING_STRUCT_BYTES, 0u);
    *reinterpret_cast<BYTE**>(bldWrong.data() + BLD_TYPE_OFFSET) = coTypeWrong.data();
    *reinterpret_cast<float*>(bldWrong.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *reinterpret_cast<float*>(bldWrong.data() + OBJ_POS_OFFSET) = -950.0f;
    *reinterpret_cast<BYTE**>(bldRight.data() + BLD_TYPE_OFFSET) = coTypeRight.data();
    *reinterpret_cast<float*>(bldRight.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *reinterpret_cast<float*>(bldRight.data() + OBJ_POS_OFFSET) = -980.0f;
    std::vector<BYTE*> bldVec = { bldWrong.data(), bldRight.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec);
    float coPos[3] = {};
    int coCat = -1;
    TEST_CHECK(SmokeProbe_FindOwnedConstructionOfficePtr(1, coPos, &coCat) ==
               reinterpret_cast<unsigned long long>(bldRight.data()));
    TEST_CHECK(coCat == 0x0C);

    // SmokeProbe_ReadLastUnfinishedBuilding skips completed (1.0f) & cat==0x14 buildings.
    std::vector<BYTE> unfinType(0x400u, 0u), bldUnfin(BUILDING_STRUCT_BYTES, 0u);
    *reinterpret_cast<int32_t*>(unfinType.data() + 0x368u) = 2;
    *reinterpret_cast<BYTE**>(bldUnfin.data() + BLD_TYPE_OFFSET) = unfinType.data();
    *reinterpret_cast<float*>(bldUnfin.data() + BLD_PROGRESS_OFFSET) = 0.0f;
    *reinterpret_cast<float*>(bldUnfin.data() + OBJ_POS_OFFSET) = -990.0f;
    bldVec = { bldUnfin.data(), bldRight.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec);
    unsigned long long unfinPtr = 0ULL;
    int unfinCat = -1;
    TEST_CHECK(SmokeProbe_ReadLastUnfinishedBuilding(&unfinPtr, coPos, &unfinCat));
    TEST_CHECK(unfinPtr == reinterpret_cast<unsigned long long>(bldUnfin.data()) && unfinCat == 2);

    // SmokeProbe_FindNewestOwnedRoadVehiclePtr scans backwards, filters cat {1,2}, honors excludePtr.
    std::vector<BYTE> vtRoad(0x400u, 0u), vtRail(0x400u, 0u);
    *reinterpret_cast<int32_t*>(vtRoad.data() + VEH_TYPE_CATEGORY_OFFSET) = 1;
    *reinterpret_cast<int32_t*>(vtRail.data() + VEH_TYPE_CATEGORY_OFFSET) = 4;
    std::vector<BYTE> v1(VEHICLE_STRUCT_BYTES, 0u), v2(VEHICLE_STRUCT_BYTES, 0u), v3(VEHICLE_STRUCT_BYTES, 0u);
    *reinterpret_cast<int32_t*>(v1.data() + VEH_ID_OFFSET) = 9001;
    *reinterpret_cast<int32_t*>(v2.data() + VEH_ID_OFFSET) = 9002;
    *reinterpret_cast<int32_t*>(v3.data() + VEH_ID_OFFSET) = 9003;
    *reinterpret_cast<BYTE**>(v1.data() + VEH_TYPE_PTR_OFFSET) = vtRoad.data();
    *reinterpret_cast<BYTE**>(v2.data() + VEH_TYPE_PTR_OFFSET) = vtRoad.data();
    *reinterpret_cast<BYTE**>(v3.data() + VEH_TYPE_PTR_OFFSET) = vtRail.data();
    TwoStates_RegisterVehicleOwner(9001, 1);
    TwoStates_RegisterVehicleOwner(9002, 1);
    TwoStates_RegisterVehicleOwner(9003, 1);
    std::vector<BYTE*> vehVec = { v1.data(), v2.data(), v3.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_VEHICLES_BEGIN_RVA, vehVec);
    TEST_CHECK(SmokeProbe_FindNewestOwnedRoadVehiclePtr(1, 0ULL) == reinterpret_cast<unsigned long long>(v2.data()));
    TEST_CHECK(SmokeProbe_FindNewestOwnedRoadVehiclePtr(1, reinterpret_cast<unsigned long long>(v2.data())) ==
               reinterpret_cast<unsigned long long>(v1.data()));

    SmokeProbe_SetExeBase(nullptr);
    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

} // namespace

bool Test_V1825_Wave2Part1Fixes()
{
    printf("    [V1825-1: Mode=0 Research/License/Space Save Isolation] ...\n");
    fflush(stdout);
    if (!SubTest_Wave2Part1_Mode0ResearchIsolation()) return false;

    printf("    [V1825-2: LS_CMD_CITY_DELETE Engine Return & Window ShouldClose] ...\n");
    fflush(stdout);
    if (!SubTest_Wave2Part1_CityDeleteReturnAndWindowClose()) return false;

    printf("    [V1825-3: Commands_NotifyBuildingDestroyed Vehicle Window Cache Clear] ...\n");
    fflush(stdout);
    if (!SubTest_Wave2Part1_NotifyDestroyedVehicleWndClear()) return false;

    printf("    [V1825-4: LS_CMD_LINE_ACCEPT TwoStates Ownership Gate] ...\n");
    fflush(stdout);
    if (!SubTest_Wave2Part1_LineAcceptOwnershipGate()) return false;

    printf("    [V1825-5: LS_CMD_DIRECTION TwoStates Territory Ownership Guard] ...\n");
    fflush(stdout);
    if (!SubTest_Wave2Part1_FactoryDirectionOwnership()) return false;

    printf("    [V1825-6: GameCalls_ReadNewestLinePtrEx & LineAccept 0x4BC740 GC Guard] ...\n");
    fflush(stdout);
    if (!SubTest_Wave2Part1_ReadNewestLinePtrEx()) return false;
    if (!SubTest_Wave2Part1_LineAcceptPublicGcGuard()) return false;

    printf("    [V1825-7: SmokeProbe_FindClearBuildSites Network Segment Exclusion] ...\n");
    fflush(stdout);
    if (!SubTest_Wave2Part1_ClearBuildSiteNetworkExclusion()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Suite V1827-A: C3D_SOUND3D/2D Voice UAF Guards, Clean-Shutdown & Pure-DESYNC
// PREV_CRASH Filtering, Whitelist SiteRand Isolation & Off-Camera Visibility
// ---------------------------------------------------------------------------

namespace {

struct MockXAudioVoiceStateOut {
    void*    currentBufferContext;
    uint32_t buffersQueued;
    uint32_t reserved0;
    uint64_t reserved1[2];
};

struct MockXAudioVoiceCtx {
    uint32_t      queuedBuffers;
    float         lastVolume;
    float         lastFreq;
    int           getStateCalls;
    int           setVolCalls;
    int           setFreqCalls;
    int           stopCalls;
    int           flushCalls;
    int           playOrigCalls;
    int           refreshOrigCalls;
    unsigned char* clearSoundVoiceOnStop;
};

static MockXAudioVoiceCtx g_v1827VoiceCtx = {};

static void __fastcall MockVoiceGetState(void* /*voice*/, MockXAudioVoiceStateOut* outState, uint32_t /*flags*/)
{
    ++g_v1827VoiceCtx.getStateCalls;
    if (outState) {
        memset(outState, 0, sizeof(*outState));
        outState->buffersQueued = g_v1827VoiceCtx.queuedBuffers;
    }
}

static HRESULT __fastcall MockVoiceSetVolume(void* /*voice*/, float value, uint32_t /*opSet*/)
{
    ++g_v1827VoiceCtx.setVolCalls;
    g_v1827VoiceCtx.lastVolume = value;
    return S_OK;
}

static HRESULT __fastcall MockVoiceSetFreq(void* /*voice*/, float value, uint32_t /*opSet*/)
{
    ++g_v1827VoiceCtx.setFreqCalls;
    g_v1827VoiceCtx.lastFreq = value;
    return S_OK;
}

static HRESULT __fastcall MockVoiceStop(void* /*voice*/, uint32_t /*flags*/, uint32_t /*opSet*/)
{
    ++g_v1827VoiceCtx.stopCalls;
    if (g_v1827VoiceCtx.clearSoundVoiceOnStop) {
        *reinterpret_cast<uintptr_t*>(g_v1827VoiceCtx.clearSoundVoiceOnStop + C3D_SOUND_VOICE_PTR_OFF) = 0u;
    }
    return S_OK;
}

static HRESULT __fastcall MockVoiceFlush(void* /*voice*/)
{
    ++g_v1827VoiceCtx.flushCalls;
    return S_OK;
}

static HRESULT __fastcall MockVoiceNoopSlot(void* /*voice*/)
{
    return S_OK;
}

static void __fastcall MockSoundPlayOrig(unsigned char* /*sound*/, bool /*loop*/)
{
    ++g_v1827VoiceCtx.playOrigCalls;
}

static void __fastcall MockSound3dRefreshOrig(unsigned char* /*sound*/,
                                              const float* /*v0*/,
                                              const float* /*v1*/,
                                              const float* /*v2*/,
                                              const float* /*v3*/,
                                              float /*distOrScale*/)
{
    ++g_v1827VoiceCtx.refreshOrigCalls;
}

static void WriteTextFileV1827(const std::filesystem::path& p, const std::string& content)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, p.c_str(), L"wb") == 0 && f) {
        fwrite(content.data(), 1u, content.size(), f);
        fclose(f);
    }
}

static bool SubTest_V1827_C3dSoundVoiceUafGuards()
{
    C3dGuards_ResetCountersForTest();
    g_v1827VoiceCtx = {};

    // Build a valid mock IXAudio2SourceVoice whose vtable slots point to executable functions in .text.
    alignas(16) BYTE vtableBuf[0x100] = {};
    auto setSlot = [&](size_t off, void* fn) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(fn);
        memcpy(vtableBuf + off, &addr, sizeof(addr));
    };
    setSlot(C3D_XAUDIO2_VTBL_SET_FILTER_OFF, reinterpret_cast<void*>(&MockVoiceNoopSlot));
    setSlot(C3D_XAUDIO2_VTBL_SET_VOLUME_OFF, reinterpret_cast<void*>(&MockVoiceSetVolume));
    setSlot(C3D_XAUDIO2_VTBL_SET_MATRIX_OFF, reinterpret_cast<void*>(&MockVoiceNoopSlot));
    setSlot(C3D_XAUDIO2_VTBL_START_OFF, reinterpret_cast<void*>(&MockVoiceNoopSlot));
    setSlot(C3D_XAUDIO2_VTBL_STOP_OFF, reinterpret_cast<void*>(&MockVoiceStop));
    setSlot(C3D_XAUDIO2_VTBL_SUBMIT_BUF_OFF, reinterpret_cast<void*>(&MockVoiceNoopSlot));
    setSlot(C3D_XAUDIO2_VTBL_FLUSH_BUF_OFF, reinterpret_cast<void*>(&MockVoiceFlush));
    setSlot(C3D_XAUDIO2_VTBL_GET_STATE_OFF, reinterpret_cast<void*>(&MockVoiceGetState));
    setSlot(C3D_XAUDIO2_VTBL_SET_FREQ_OFF, reinterpret_cast<void*>(&MockVoiceSetFreq));

    alignas(16) uintptr_t voiceObj[4] = { reinterpret_cast<uintptr_t>(vtableBuf), 0u, 0u, 0u };
    alignas(16) BYTE xaudioBuf[0x30] = {};
    const uint32_t validAudioBytes = 2048u;
    memcpy(xaudioBuf + 4u, &validAudioBytes, sizeof(validAudioBytes));
    alignas(16) BYTE emitterBuf[0x40] = {};
    const float vec3Valid[3] = { 10.0f, 20.0f, 30.0f };

    alignas(16) BYTE sound3d[0xD0] = {};
    alignas(16) BYTE sound2d[0x40] = {};

    // 1) Exact production UAF crash pointer 0x42211FF8C5D1122B (reused float heap block) on Sound3D & Sound2D:
    //    must return false / no-op, increment skip counter, and NEVER overwrite reused heap bytes at +0x80 / +0x1C!
    const uintptr_t kProdUafVoice = 0x42211FF8C5D1122BULL;
    memcpy(sound3d + C3D_SOUND_VOICE_PTR_OFF, &kProdUafVoice, sizeof(kProdUafVoice));
    sound3d[C3D_SOUND3D_INIT_FLAG_OFF] = 1u;
    const float sentinelHeapFloat = 1234.5f;
    memcpy(sound3d + C3D_SOUND3D_VOLUME_OFF, &sentinelHeapFloat, sizeof(sentinelHeapFloat));

    TEST_CHECK(!C3dGuards_InvokeSound3dIsPlayingForTest(sound3d, nullptr));
    C3dGuards_InvokeSound3dSetVolumeForTest(sound3d, 0.25f, nullptr);
    C3dGuards_InvokeSound3dUpdateVolumeForTest(sound3d, nullptr);
    C3dGuards_InvokeSound3dStopForTest(sound3d, nullptr);
    C3dGuards_InvokeSound3dPlayForTest(sound3d, false, &MockSoundPlayOrig);
    C3dGuards_InvokeSound3dRefreshForTest(sound3d, vec3Valid, vec3Valid, vec3Valid, vec3Valid, 1.0f, &MockSound3dRefreshOrig);

    float preserved3dVol = 0.0f;
    memcpy(&preserved3dVol, sound3d + C3D_SOUND3D_VOLUME_OFF, sizeof(preserved3dVol));
    TEST_CHECK_NEAR(preserved3dVol, sentinelHeapFloat, 1e-5f);
    TEST_CHECK(C3dGuards_GetSoundSkipCountForTest() == 6UL);
    TEST_CHECK(g_v1827VoiceCtx.playOrigCalls == 0 && g_v1827VoiceCtx.refreshOrigCalls == 0);

    memcpy(sound2d + C3D_SOUND_VOICE_PTR_OFF, &kProdUafVoice, sizeof(kProdUafVoice));
    sound2d[C3D_SOUND2D_INIT_FLAG_OFF] = 1u;
    memcpy(sound2d + C3D_SOUND2D_VOLUME_OFF, &sentinelHeapFloat, sizeof(sentinelHeapFloat));
    TEST_CHECK(!C3dGuards_InvokeSound2dIsPlayingForTest(sound2d, nullptr));
    C3dGuards_InvokeSound2dSetVolumeForTest(sound2d, 0.35f, nullptr);
    C3dGuards_InvokeSound2dSetFreqForTest(sound2d, 1.2f, nullptr);
    C3dGuards_InvokeSound2dStopForTest(sound2d, nullptr);
    C3dGuards_InvokeSound2dPlayForTest(sound2d, false, &MockSoundPlayOrig);
    float preserved2dVol = 0.0f;
    memcpy(&preserved2dVol, sound2d + C3D_SOUND2D_VOLUME_OFF, sizeof(preserved2dVol));
    TEST_CHECK_NEAR(preserved2dVol, sentinelHeapFloat, 1e-5f);
    TEST_CHECK(C3dGuards_GetSoundSkipCountForTest() == 11UL);

    // 2) PAGE_NOACCESS voice page and non-executable data-page vtable slot (when mockOrig == nullptr)
    BYTE* noAccessPage = static_cast<BYTE*>(VirtualAlloc(nullptr, 4096u, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS));
    TEST_CHECK(noAccessPage != nullptr);
    const uintptr_t noAccessAddr = reinterpret_cast<uintptr_t>(noAccessPage);
    memcpy(sound3d + C3D_SOUND_VOICE_PTR_OFF, &noAccessAddr, sizeof(noAccessAddr));
    TEST_CHECK(!C3dGuards_InvokeSound3dIsPlayingForTest(sound3d, nullptr));
    VirtualFree(noAccessPage, 0u, MEM_RELEASE);
    SafeMem_InvalidatePointerCache();

    // Non-executable data pointer inside vtable slot +0xC8 must be rejected when executing vtable directly
    alignas(16) BYTE badVtable[0x100] = {};
    const uintptr_t nonExecDataSlot = reinterpret_cast<uintptr_t>(&g_v1827VoiceCtx);
    memcpy(badVtable + C3D_XAUDIO2_VTBL_GET_STATE_OFF, &nonExecDataSlot, sizeof(nonExecDataSlot));
    alignas(16) uintptr_t badVoiceObj[2] = { reinterpret_cast<uintptr_t>(badVtable), 0u };
    const uintptr_t badVoiceAddr = reinterpret_cast<uintptr_t>(badVoiceObj);
    memcpy(sound3d + C3D_SOUND_VOICE_PTR_OFF, &badVoiceAddr, sizeof(badVoiceAddr));
    TEST_CHECK(!C3dGuards_InvokeSound3dIsPlayingForTest(sound3d, nullptr));
    TEST_CHECK(C3dGuards_GetSoundSkipCountForTest() == 13UL);

    // 3) Valid IXAudio2SourceVoice direct vtable dispatch (mockOrig == nullptr) + loop div-by-zero & Stop race guard
    const uintptr_t validVoiceAddr = reinterpret_cast<uintptr_t>(voiceObj);
    const uintptr_t validBufAddr = reinterpret_cast<uintptr_t>(xaudioBuf);
    const uintptr_t validEmitterAddr = reinterpret_cast<uintptr_t>(emitterBuf);
    memcpy(sound3d + C3D_SOUND_VOICE_PTR_OFF, &validVoiceAddr, sizeof(validVoiceAddr));
    memcpy(sound3d + C3D_SOUND_BUFFER_PTR_OFF, &validBufAddr, sizeof(validBufAddr));
    memcpy(sound3d + C3D_SOUND3D_EMITTER_PTR_OFF, &validEmitterAddr, sizeof(validEmitterAddr));
    *reinterpret_cast<float*>(sound3d + C3D_SOUND3D_VOL_FACTOR_OFF) = 0.8f;
    *reinterpret_cast<float*>(sound3d + C3D_SOUND3D_VOLUME_OFF) = 1.0f;
    *reinterpret_cast<float*>(sound3d + C3D_SOUND3D_GLOBAL_VOL_OFF) = 0.5f;

    g_v1827VoiceCtx.queuedBuffers = 2u;
    TEST_CHECK(C3dGuards_InvokeSound3dIsPlayingForTest(sound3d, nullptr));
    g_v1827VoiceCtx.queuedBuffers = 0u;
    TEST_CHECK(!C3dGuards_InvokeSound3dIsPlayingForTest(sound3d, nullptr));
    TEST_CHECK(g_v1827VoiceCtx.getStateCalls == 2);

    C3dGuards_InvokeSound3dSetVolumeForTest(sound3d, 0.5f, nullptr);
    TEST_CHECK(g_v1827VoiceCtx.setVolCalls == 1);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(sound3d + C3D_SOUND3D_VOLUME_OFF), 0.5f, 1e-6f);
    TEST_CHECK_NEAR(g_v1827VoiceCtx.lastVolume, 0.5f * 0.5f * 0.8f, 1e-6f);

    // Loop play with AudioBytes < 512 ((audioBytes >> 9) == 0) must be blocked before integer divide-by-zero
    const uint32_t tinyLoopBytes = 256u;
    memcpy(xaudioBuf + 4u, &tinyLoopBytes, sizeof(tinyLoopBytes));
    C3dGuards_InvokeSound3dPlayForTest(sound3d, true, &MockSoundPlayOrig);
    TEST_CHECK(g_v1827VoiceCtx.playOrigCalls == 0);
    memcpy(xaudioBuf + 4u, &validAudioBytes, sizeof(validAudioBytes));
    C3dGuards_InvokeSound3dPlayForTest(sound3d, true, &MockSoundPlayOrig);
    TEST_CHECK(g_v1827VoiceCtx.playOrigCalls == 1);

    C3dGuards_InvokeSound3dRefreshForTest(sound3d, vec3Valid, vec3Valid, vec3Valid, vec3Valid, 15.0f, &MockSound3dRefreshOrig);
    TEST_CHECK(g_v1827VoiceCtx.refreshOrigCalls == 1);

    // Concurrent destruction during Stop(): if Stop() zeroes [sound+0], FlushSourceBuffers MUST NOT fire on null
    g_v1827VoiceCtx.clearSoundVoiceOnStop = sound3d;
    C3dGuards_InvokeSound3dStopForTest(sound3d, nullptr);
    g_v1827VoiceCtx.clearSoundVoiceOnStop = nullptr;
    TEST_CHECK(g_v1827VoiceCtx.stopCalls == 1 && g_v1827VoiceCtx.flushCalls == 0);

    // Sound2D valid SetFreq + Stop + Flush
    memcpy(sound2d + C3D_SOUND_VOICE_PTR_OFF, &validVoiceAddr, sizeof(validVoiceAddr));
    memcpy(sound2d + C3D_SOUND_BUFFER_PTR_OFF, &validBufAddr, sizeof(validBufAddr));
    sound2d[C3D_SOUND2D_INIT_FLAG_OFF] = 1u;
    C3dGuards_InvokeSound2dSetFreqForTest(sound2d, 1.35f, nullptr);
    TEST_CHECK(g_v1827VoiceCtx.setFreqCalls == 1);
    TEST_CHECK_NEAR(g_v1827VoiceCtx.lastFreq, 1.35f, 1e-6f);
    C3dGuards_InvokeSound2dStopForTest(sound2d, nullptr);
    TEST_CHECK(g_v1827VoiceCtx.stopCalls == 2 && g_v1827VoiceCtx.flushCalls == 1);
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);

    C3dGuards_ResetCountersForTest();
    return true;
}

static bool SubTest_V1827_CleanShutdownMarkerAndPureDesyncPrevCrashFilter()
{
    std::filesystem::path root = std::filesystem::path(g_mockBaseDir) / "v1827_prev_crash";
    std::filesystem::path gameDir = root / "game";
    std::filesystem::path baseDir = root / "loader";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(gameDir, ec);
    std::filesystem::create_directories(baseDir, ec);

    // 1) DiagLog_WriteCleanShutdownMarker writes marker once and is idempotent across repeated detach/atexit calls
    std::filesystem::path liveDiagPath = gameDir / "RepublicMP_Diagnostics.log";
    DiagLog_ResetCrashStateForTest();
    TEST_CHECK(DiagLog_OpenTestFileForTest(liveDiagPath.string().c_str()));
    DiagLog_Printf("STATE", "Session: State=HOST_IN_GAME | WorldLoaded=1");
    DiagLog_WriteCleanShutdownMarker();
    DiagLog_WriteCleanShutdownMarker();
    DiagLog_CloseTestFileForTest();

    std::vector<unsigned char> liveBytes;
    DiagLog_ReadFileTail(liveDiagPath.string().c_str(), 16384u, liveBytes);
    std::string liveText(reinterpret_cast<const char*>(liveBytes.data()), liveBytes.size());
    const std::string kShutdownNeedle = "=== RepublicMP Diagnostics Shutting Down ===";
    const size_t firstShutdown = liveText.find(kShutdownNeedle);
    TEST_CHECK(firstShutdown != std::string::npos);
    TEST_CHECK(liveText.find(kShutdownNeedle, firstShutdown + kShutdownNeedle.size()) == std::string::npos);

    // 2) State=HOST_IN_GAME + clean shutdown marker in RepublicMP_Diagnostics.prev.log -> 0 prev-crash flags
    std::filesystem::path prevDiagPath = gameDir / "RepublicMP_Diagnostics.prev.log";
    std::filesystem::path prevLoaderPath = baseDir / "tesmioloader.prev.log";
    std::filesystem::copy_file(liveDiagPath, prevDiagPath, std::filesystem::copy_options::overwrite_existing, ec);
    TEST_CHECK(DiagLog_DetectPrevCrashFlagsForDir(gameDir.string().c_str(), baseDir.string().c_str()) == 0u);

    // 3) State=HOST_IN_GAME WITHOUT diag shutdown marker, BUT tesmioloader.prev.log has "--- shutdown:" without crash -> 0 flags
    WriteTextFileV1827(prevDiagPath,
        "[2026-12-13 20:00:00.100] [T:100] [STATE   ] Session: State=HOST_IN_GAME | WorldLoaded=1\r\n");
    WriteTextFileV1827(prevLoaderPath,
        "tesmioloader started\r\n"
        "--- shutdown: unpatching hooks cleanly ---\r\n");
    TEST_CHECK(DiagLog_DetectPrevCrashFlagsForDir(gameDir.string().c_str(), baseDir.string().c_str()) == 0u);
    TEST_CHECK(CrashUpload_ResolvePendingPrevCrashFlags(gameDir.string().c_str(), baseDir.string().c_str()) == 0u);

    // 4) State=HOST_IN_GAME WITHOUT diag shutdown marker AND tesmioloader.prev.log lacks "--- shutdown:" -> genuine abnormal exit detected!
    WriteTextFileV1827(prevLoaderPath, "tesmioloader started\r\n");
    const unsigned int abnormalFlags = DiagLog_DetectPrevCrashFlagsForDir(gameDir.string().c_str(), baseDir.string().c_str());
    TEST_CHECK((abnormalFlags & DIAG_PREV_CRASH_DIAG_PREV) != 0u);
    TEST_CHECK((CrashUpload_ResolvePendingPrevCrashFlags(gameDir.string().c_str(), baseDir.string().c_str()) &
                DIAG_PREV_CRASH_DIAG_PREV) != 0u);

    // 5) Pure-DESYNC prior session (clean exit, no crash): excluded from CrashUpload PREV_CRASH, but shared once with peer!
    std::filesystem::remove(gameDir / "RepublicMP_UploadedCrashes.txt", ec);
    std::filesystem::remove(gameDir / "RepublicMP_PrevCrashSent.marker", ec);
    WriteTextFileV1827(prevDiagPath,
        "[2026-12-13 20:15:00.000] [T:100] [SYNC_CHK] DESYNC - tick 120 citizens/buildings mismatch\r\n"
        "[2026-12-13 20:15:05.000] [T:100] [STATE   ] Session: State=IDLE | WorldLoaded=0\r\n"
        "=== RepublicMP Diagnostics Shutting Down ===\r\n");
    WriteTextFileV1827(prevLoaderPath,
        "tesmioloader started\r\n"
        "--- shutdown: unpatching hooks cleanly ---\r\n");

    const unsigned int desyncOnlyFlags = DiagLog_DetectPrevCrashFlagsForDir(gameDir.string().c_str(), baseDir.string().c_str());
    TEST_CHECK(desyncOnlyFlags == DIAG_PREV_DESYNC_DIAG_PREV);
    TEST_CHECK((desyncOnlyFlags & DIAG_PREV_CRASH_ONLY_MASK) == 0u);
    TEST_CHECK(CrashUpload_FilterFreshPrevCrashFlags(gameDir.string().c_str(), baseDir.string().c_str(), desyncOnlyFlags) == 0u);
    TEST_CHECK(CrashUpload_ResolvePendingPrevCrashFlags(gameDir.string().c_str(), baseDir.string().c_str()) == 0u);

    // Peer log sharing still consumes the fresh prior desync log once and deduplicates the second check
    TEST_CHECK(DiagLog_ConsumeFreshPrevCrashForPeer(gameDir.string().c_str(), baseDir.string().c_str()));
    TEST_CHECK(!DiagLog_ConsumeFreshPrevCrashForPeer(gameDir.string().c_str(), baseDir.string().c_str()));

    std::filesystem::remove_all(root, ec);
    return true;
}

static bool SubTest_V1827_PostLoadRngWhitelistAndOffCameraVisNormalization()
{
    ResetMockWorldMemory();
    const DWORD selfTid = GetCurrentThreadId();
    constexpr unsigned kCitizenCtorRngSite = 0x864C29u;

    // 1) Host draws 8,500 waiting-lobby / held-frame / loading-screen RNG values outside IsSharedSimRngWindow,
    //    then enters tick 1 Early. Client draws 0 lobby values and enters tick 1 Early -> sequences MUST match!
    Determinism_SetActiveForTest(true);
    Determinism_SetSeedForTest(0xC0FFEE1234ULL);
    Determinism_Restart();
    Determinism_SetSimRngWindowForTest(selfTid, false, false, false, 0UL);
    TEST_CHECK(!Determinism_IsSharedSimRngWindowForTest());
    for (int i = 0; i < 8500; ++i) {
        (void)Determinism_RuntimeSiteRandForTest(kCitizenCtorRngSite);
    }
    Determinism_SetSimRngWindowForTest(selfTid, true, false, false, 0UL);
    TEST_CHECK(Determinism_IsSharedSimRngWindowForTest());
    const int hostTick1Draws[4] = {
        Determinism_RuntimeSiteRandForTest(kCitizenCtorRngSite),
        Determinism_RuntimeSiteRandForTest(kCitizenCtorRngSite),
        Determinism_RuntimeSiteRandForTest(kCitizenCtorRngSite),
        Determinism_RuntimeSiteRandForTest(kCitizenCtorRngSite),
    };

    // Client: fresh epoch with 0 lobby draws
    Determinism_SetSeedForTest(0xC0FFEE1234ULL);
    Determinism_Restart();
    Determinism_SetSimRngWindowForTest(selfTid, true, false, false, 0UL);
    for (int i = 0; i < 4; ++i) {
        const int cliDraw = Determinism_RuntimeSiteRandForTest(kCitizenCtorRngSite);
        TEST_CHECK(cliDraw == hostTick1Draws[i]);
    }

    // CommandBoundary and Filling worker thread (workerPhase + matching fillingWorkerTid) use shared stream,
    // whereas a non-sim / non-filling thread uses private stream and never shifts t_sites.
    Determinism_SetSeedForTest(0xABCD9876ULL);
    Determinism_Restart();
    Determinism_SetSimRngWindowForTest(selfTid + 999UL, false, false, true, selfTid + 888UL);
    TEST_CHECK(!Determinism_IsSharedSimRngWindowForTest());
    for (int i = 0; i < 64; ++i) {
        (void)Determinism_RuntimeSiteRandForTest(kCitizenCtorRngSite);
    }
    Determinism_SetSimRngWindowForTest(selfTid + 999UL, false, false, true, selfTid);
    TEST_CHECK(Determinism_IsSharedSimRngWindowForTest());
    const int fillingFirstDraw = Determinism_RuntimeSiteRandForTest(kCitizenCtorRngSite);

    Determinism_SetSeedForTest(0xABCD9876ULL);
    Determinism_Restart();
    Determinism_SetSimRngWindowForTest(selfTid, false, true, false, 0UL);
    TEST_CHECK(Determinism_IsSharedSimRngWindowForTest());
    const int cmdBoundaryFirstDraw = Determinism_RuntimeSiteRandForTest(kCitizenCtorRngSite);
    TEST_CHECK(fillingFirstDraw == cmdBoundaryFirstDraw);

    // 2) Post-LoadWorld reset & normalization: resets RNG epoch, static target caches (0x9E039D/3C0/3C8),
    //    and normalizes building (+0x115A/+0x115C) & vehicle (+0x1418/+0x141C) visibility to off-camera (0 / 100000.0f).
    const long epochBefore = Determinism_GetEpochForTest();
    g_mockExeBuffer[STATIC_TARGET_CACHE_SIDE_RVA] = 1u;
    *reinterpret_cast<uint64_t*>(g_mockExeBuffer + STATIC_TARGET_CACHE_PTR_RVA) = 0xDEADBEEF1234ULL;
    *reinterpret_cast<uint64_t*>(g_mockExeBuffer + STATIC_TARGET_CACHE_IDX_RVA) = 42ULL;

    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> veh(VEHICLE_STRUCT_BYTES, 0u);
    bld[0x115Au] = 1u;
    *reinterpret_cast<float*>(bld.data() + 0x115Cu) = 10.0f;
    veh[VEH_RENDER_VISIBLE_OFFSET] = 1u;
    *reinterpret_cast<float*>(veh.data() + VEH_RENDER_DISTANCE_OFFSET) = 35.0f;
    std::vector<BYTE*> bldVec = { bld.data() };
    std::vector<BYTE*> vehVec = { veh.data() };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_THIS_RVA + WORLD_BUILDINGS_OFFSET, bldVec);
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_THIS_RVA + WORLD_VEHICLES_OFFSET, vehVec);

    Determinism_ResetPostLoadStateForTest(g_mockExeBuffer);
    SimPatches_NormalizeWorldAfterLoad(g_mockExeBuffer);

    TEST_CHECK(Determinism_GetEpochForTest() > epochBefore);
    TEST_CHECK(g_mockExeBuffer[STATIC_TARGET_CACHE_SIDE_RVA] == 0u);
    TEST_CHECK(*reinterpret_cast<const uint64_t*>(g_mockExeBuffer + STATIC_TARGET_CACHE_PTR_RVA) == 0ULL);
    TEST_CHECK(*reinterpret_cast<const uint64_t*>(g_mockExeBuffer + STATIC_TARGET_CACHE_IDX_RVA) == 0ULL);
    TEST_CHECK(bld[0x115Au] == 0u);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(bld.data() + 0x115Cu), 100000.0f, 1e-2f);
    TEST_CHECK(veh[VEH_RENDER_VISIBLE_OFFSET] == 0u);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(veh.data() + VEH_RENDER_DISTANCE_OFFSET), 100000.0f, 1e-2f);

    // 3) 0x2F2F35 21B byte patch registered + SimPatches_RunBuildingRenderPassWithSimLockForTest off-camera restore
    unsigned char patchSz = 0u;
    TEST_CHECK(SimPatches_HasBytePatchForTest(BLD_INIT_VIS_PATCH_RVA, &patchSz));
    TEST_CHECK(patchSz == 21u);

    VisibleKept kept = { bld.data(), 1u, 10.0f };
    SimPatches_RunBuildingRenderPassWithSimLockForTest(
        &kept, 1u, true,
        [](void* ctx) {
            BYTE* b = static_cast<BYTE*>(ctx);
            b[0x115Au] = 1u;
            *reinterpret_cast<float*>(b + 0x115Cu) = 220.0f;
        },
        bld.data());
    TEST_CHECK(bld[0x115Au] == 0u);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(bld.data() + 0x115Cu), 100000.0f, 1e-2f);

    Determinism_SetSimRngWindowForTest(0UL, false, false, false, 0UL);
    Determinism_SetActiveForTest(false);
    ResetMockWorldMemory();
    return true;
}

} // namespace

bool Test_AudioUafAndPrevCrashCleanShutdown()
{
    printf("    [V1827-A1: C3D_SOUND3D & C3D_SOUND2D Worker-Thread Voice UAF Guards] ...\n");
    fflush(stdout);
    if (!SubTest_V1827_C3dSoundVoiceUafGuards()) return false;

    printf("    [V1827-A2: Clean-Shutdown Marker, tesmioloader.prev.log Check & Pure-DESYNC PREV_CRASH Filter] ...\n");
    fflush(stdout);
    if (!SubTest_V1827_CleanShutdownMarkerAndPureDesyncPrevCrashFilter()) return false;

    printf("    [V1827-A3: Post-LoadWorld RNG Reset, Whitelist SiteRand Isolation & Off-Camera Visibility] ...\n");
    fflush(stdout);
    if (!SubTest_V1827_PostLoadRngWhitelistAndOffCameraVisNormalization()) return false;

    // Exercise SmokeProbe_SampleTerrainGrid & SmokeProbe_ComputeTerrainGridMaxDelta behavioral invariants
    static float s_mockGridBump = 0.0f;
    auto mockTerrSampler = +[](float x, float z, float* outY) -> bool {
        if (!outY) return false;
        const float rSq = x * x + z * z;
        *outY = 18.0f + ((rSq <= 36.0f) ? s_mockGridBump : 0.0f);
        return true;
    };
    s_mockGridBump = 0.0f;
    SmokeTerrainGridSample gBefore = {};
    TEST_CHECK(SmokeProbe_SampleTerrainGrid(0.0f, 0.0f, 4.0f, &gBefore, mockTerrSampler));
    TEST_CHECK(gBefore.validCount == 25);
    TEST_CHECK_NEAR(gBefore.centerH, 18.0f, 1e-5f);
    TEST_CHECK(SmokeProbe_ComputeTerrainGridMaxDelta(gBefore, gBefore, nullptr) == 0.0f);

    s_mockGridBump = 1.25f;
    SmokeTerrainGridSample gAfter = {};
    TEST_CHECK(SmokeProbe_SampleTerrainGrid(0.0f, 0.0f, 4.0f, &gAfter, mockTerrSampler));
    int changedPts = 0;
    const float maxD = SmokeProbe_ComputeTerrainGridMaxDelta(gBefore, gAfter, &changedPts);
    TEST_CHECK_NEAR(maxD, 1.25f, 1e-5f);
    TEST_CHECK(changedPts >= 5);
    TEST_CHECK(gAfter.hashQ != gBefore.hashQ);
    TEST_CHECK(!SmokeProbe_SampleTerrainGrid(std::numeric_limits<float>::quiet_NaN(), 0.0f, 4.0f, &gAfter, mockTerrSampler));

    return true;
}

// ---------------------------------------------------------------------------
// Regression Suite: v1.8.29 Mode=0 Citizen Shift Speed & BuildMode / PackMode
// ---------------------------------------------------------------------------

extern void CargoSettings_ResetReadyForTest(void);
extern unsigned long long CargoSettings_GetLastSubmittedTail190ForTest(int* outKind);

namespace {

static bool SubTest_V1829_PostLoadClientWorldSettingsMode0VsMode1()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // Seed Host world as loaded from a Mode=0 save (rub=0, usd=1, b00=70, b04=2, autoPopulate=1, autoSearch=1).
    auto seedLoadedHostWorld = [&]() {
        *reinterpret_cast<int*>(world + BUILD_MODE_RUB_OFFSET) = 0;
        *reinterpret_cast<int*>(world + BUILD_MODE_USD_OFFSET) = 1;
        *reinterpret_cast<int*>(world + BUILD_MODE_B00_OFFSET) = 70;
        *reinterpret_cast<int*>(world + BUILD_MODE_B04_OFFSET) = 2;
        world[WORLD_CITIZEN_OPT_BYTE_OFF] = 1u;
        world[WORLD_AUTO_SEARCH_OFFICES_OFFSET] = 1u;
        world[WORLD_CHEAT_MODE_OFFSET] = 1u;
        world[WORLD_DEV_MODE_OFFSET] = 1u;
        world[WORLD_FAST_RESEARCH_CHEAT_OFFSET] = 1u;
        world[WORLD_FAST_CONSTRUCT_CHEAT_OFFSET] = 1u;
        world[WORLD_MAP_EDITOR_MODE_OFFSET] = 1u;
    };

    const int staleClientMode[4] = { 1, 0, -270, 5 };

    // 1. Mode=0 initial join & resync/reconnect MUST preserve Host's loaded BuildMode, autoPopulate & autoSearchOffices.
    seedLoadedHostWorld();
    SaveSync_ApplyPostLoadClientWorldSettingsForTest(
        g_mockExeBuffer, COOP_MODE_ONE_STATE, false, staleClientMode, 0u, 0u, false);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_RUB_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_USD_OFFSET) == 1);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_B00_OFFSET) == 70);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_B04_OFFSET) == 2);
    TEST_CHECK(world[WORLD_CITIZEN_OPT_BYTE_OFF] == 1u);
    TEST_CHECK(world[WORLD_AUTO_SEARCH_OFFICES_OFFSET] == 1u);

    SaveSync_ApplyPostLoadClientWorldSettingsForTest(
        g_mockExeBuffer, COOP_MODE_ONE_STATE, true, staleClientMode, 0u, 0u, true);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_RUB_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_USD_OFFSET) == 1);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_B00_OFFSET) == 70);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_B04_OFFSET) == 2);
    TEST_CHECK(world[WORLD_CITIZEN_OPT_BYTE_OFF] == 1u);
    TEST_CHECK(world[WORLD_AUTO_SEARCH_OFFICES_OFFSET] == 1u);

    // Cheat flags remain scrubbed by Commands_SanitizeCheatState without touching BuildMode/autoSearchOffices.
    TEST_CHECK(Commands_SanitizeCheatState(world));
    TEST_CHECK(world[WORLD_CHEAT_MODE_OFFSET] == 0u);
    TEST_CHECK(world[WORLD_DEV_MODE_OFFSET] == 0u);
    TEST_CHECK(world[WORLD_FAST_RESEARCH_CHEAT_OFFSET] == 0u);
    TEST_CHECK(world[WORLD_FAST_CONSTRUCT_CHEAT_OFFSET] == 0u);
    TEST_CHECK(world[WORLD_MAP_EDITOR_MODE_OFFSET] == 0u);
    TEST_CHECK(world[WORLD_AUTO_SEARCH_OFFICES_OFFSET] == 1u);

    // 2. Mode=1 initial join resets BuildMode to realistic default {0,0,0,0}; resync restores client prefs.
    seedLoadedHostWorld();
    SaveSync_ApplyPostLoadClientWorldSettingsForTest(
        g_mockExeBuffer, COOP_MODE_TWO_STATES, false, staleClientMode, 0u, 0u, false);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_RUB_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_USD_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_B00_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_B04_OFFSET) == 0);

    seedLoadedHostWorld();
    SaveSync_ApplyPostLoadClientWorldSettingsForTest(
        g_mockExeBuffer, COOP_MODE_TWO_STATES, true, staleClientMode, 0u, 0u, true);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_RUB_OFFSET) == 1);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_USD_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_B00_OFFSET) == -270);
    TEST_CHECK(*reinterpret_cast<const int*>(world + BUILD_MODE_B04_OFFSET) == 5);
    TEST_CHECK(world[WORLD_CITIZEN_OPT_BYTE_OFF] == 0u);
    TEST_CHECK(world[WORLD_AUTO_SEARCH_OFFICES_OFFSET] == 0u);

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1829_CitizenShiftMulDeterminismAndVisualIsolation()
{
    ResetMockWorldMemory();

    // 1. Boundary check on null/unmapped pointers.
    TEST_CHECK(!SimPatches_ApplyDeterministicCitizenShiftSpeedMul(nullptr, 0x12345678ULL));
    TEST_CHECK(!SimPatches_ApplyDeterministicCitizenShiftSpeedMul(
        reinterpret_cast<unsigned char*>(static_cast<uintptr_t>(0x1000u)), 0x12345678ULL));

    // 2. Non-degenerate distribution across 64 citizens + idempotency + seed sensitivity.
    const uint64_t seedA = 0x5EED10C557E90001ULL;
    const uint64_t seedB = 0x5EED10C557E90002ULL;
    double sum = 0.0;
    float minVal = 99.0f;
    float maxVal = -99.0f;
    int lowHalf = 0;
    int highHalf = 0;
    int seedChangedCount = 0;
    TEST_CHECK(CIT_POST_SHIFT_REST_TIMER_OFF == 0x10u);
    for (int i = 0; i < 64; ++i) {
        const float mA = SimPatches_ComputeDeterministicCitizenShiftSpeedMul(
            30000 + i, 31000 + (i * 3), 32000 + (i * 7), (i & 1) ? 1 : 0, seedA);
        const float mAgain = SimPatches_ComputeDeterministicCitizenShiftSpeedMul(
            30000 + i, 31000 + (i * 3), 32000 + (i * 7), (i & 1) ? 1 : 0, seedA);
        const float mB = SimPatches_ComputeDeterministicCitizenShiftSpeedMul(
            30000 + i, 31000 + (i * 3), 32000 + (i * 7), (i & 1) ? 1 : 0, seedB);
        TEST_CHECK(mA == mAgain);
        TEST_CHECK(mA >= 0.8f && mA <= 1.2f);
        TEST_CHECK(mB >= 0.8f && mB <= 1.2f);
        if (mA != mB) ++seedChangedCount;
        sum += mA;
        if (mA < minVal) minVal = mA;
        if (mA > maxVal) maxVal = mA;
        if (mA < 1.0f) ++lowHalf;
        else ++highHalf;
    }
    const double mean = sum / 64.0;
    TEST_CHECK(mean > 0.90 && mean < 1.10);
    TEST_CHECK((maxVal - minVal) > 0.20f);
    TEST_CHECK(lowHalf > 10 && highHalf > 10);
    TEST_CHECK(seedChangedCount >= 60);

    // 3. Asymmetric visual placement calls on Host vs 0 calls on Client MUST keep
    //    both the shared simulation SiteRand stream AND [cit + 0x670] bit-identical.
    auto makeForeignWorker = [](int idx) {
        std::vector<BYTE> c(0x750u, 0u);
        const int32_t fn = 30012 + idx;
        const int32_t sn = 31045 + idx;
        const int32_t var = 32003 + idx;
        const uint32_t pbits = 0x3F2B1C3Du ^ static_cast<uint32_t>(idx * 97);
        const int32_t nation = 2;
        memcpy(c.data() + CIT_FIRST_NAME_ID_OFFSET, &fn, sizeof(fn));
        memcpy(c.data() + CIT_SURNAME_ID_OFFSET, &sn, sizeof(sn));
        memcpy(c.data() + CIT_VARIANT_ID_OFFSET, &var, sizeof(var));
        memcpy(c.data() + CIT_PERSONAL_RAND_OFFSET, &pbits, sizeof(pbits));
        memcpy(c.data() + CIT_FOREIGN_NATION_OFFSET, &nation, sizeof(nation));
        return c;
    };

    const DWORD selfTid = GetCurrentThreadId();
    auto mockVisualBody = +[](unsigned char* citPtr, void*) {
        // Simulates 0x86FCB0 + 0x864570 visual mesh placement drawing C3DRandom_*.
        (void)Determinism_RuntimeSiteRandForTest(0x870510u);
        (void)Determinism_RuntimeSiteRandForTest(0x8707E2u);
        (void)Determinism_RuntimeSiteRandForTest(0x8645D4u);
        (void)Determinism_RuntimeSiteRandForTest(0x8646A2u);
        const float asymmetricRandomMul = (Determinism_RuntimeSiteRandForTest(0x8646C0u) & 1) ? 1.19f : 0.81f;
        memcpy(citPtr + CIT_WORK_SPEED_MUL_OFFSET, &asymmetricRandomMul, sizeof(asymmetricRandomMul));
    };

    auto mockOrigWorkSpeed = +[](void*, unsigned char* citPtr) -> float {
        float mul = 0.0f;
        memcpy(&mul, citPtr + CIT_WORK_SPEED_MUL_OFFSET, sizeof(mul));
        return (1.0f / 1.35f) * mul;
    };

    // Host run: 17 visual scaffold refreshes on camera.
    Determinism_SetActiveForTest(true);
    Determinism_SetSeedForTest(seedA);
    Determinism_Restart();
    Determinism_SetSimRngWindowForTest(selfTid, true, false, false, 0UL);
    std::vector<BYTE> hostCit = makeForeignWorker(7);
    TEST_CHECK(SimPatches_ApplyDeterministicCitizenShiftSpeedMul(hostCit.data(), seedA));
    for (int vis = 0; vis < 17; ++vis) {
        SimPatches_RunCitizenVisualPlacementForTest(hostCit.data(), mockVisualBody, nullptr);
    }
    const int hostSimDrawAfter = Determinism_RuntimeSiteRandForTest(0x8654CCu);
    const float hostShiftSpeed = SimPatches_RunCitizenWorkShiftSpeedForTest(nullptr, hostCit.data(), mockOrigWorkSpeed);

    // Client run: 0 visual scaffold refreshes + poisoned CITIZEN::Load value (live-resync case).
    Determinism_SetSeedForTest(seedA);
    Determinism_Restart();
    Determinism_SetSimRngWindowForTest(selfTid, true, false, false, 0UL);
    std::vector<BYTE> clientCit = makeForeignWorker(7);
    const float poisonedResyncMul = 1.1875f;
    memcpy(clientCit.data() + CIT_WORK_SPEED_MUL_OFFSET, &poisonedResyncMul, sizeof(poisonedResyncMul));
    const int clientSimDrawAfter = Determinism_RuntimeSiteRandForTest(0x8654CCu);
    const float clientShiftSpeed = SimPatches_RunCitizenWorkShiftSpeedForTest(nullptr, clientCit.data(), mockOrigWorkSpeed);

    TEST_CHECK(hostSimDrawAfter == clientSimDrawAfter);
    TEST_CHECK(hostShiftSpeed == clientShiftSpeed);
    TEST_CHECK(memcmp(hostCit.data() + CIT_WORK_SPEED_MUL_OFFSET,
                      clientCit.data() + CIT_WORK_SPEED_MUL_OFFSET, sizeof(float)) == 0);

    // 4. [cit + 0x10] (post-shift rest timer) mutation invariance across 45.0f / 12.3f / -0.0143f
    std::vector<BYTE> restCit = makeForeignWorker(11);
    const float restTimers[3] = { 45.0f, 12.3f, -0.0143f };
    float mulByTimer[3] = {};
    for (int k = 0; k < 3; ++k) {
        memcpy(restCit.data() + CIT_POST_SHIFT_REST_TIMER_OFF, &restTimers[k], sizeof(float));
        TEST_CHECK(SimPatches_ApplyDeterministicCitizenShiftSpeedMul(restCit.data(), seedA));
        memcpy(&mulByTimer[k], restCit.data() + CIT_WORK_SPEED_MUL_OFFSET, sizeof(float));
    }
    TEST_CHECK(memcmp(&mulByTimer[0], &mulByTimer[1], sizeof(float)) == 0);
    TEST_CHECK(memcmp(&mulByTimer[0], &mulByTimer[2], sizeof(float)) == 0);

    // 5. SimPatches_NormalizeWorldAfterLoad normalizes [cit + 0x670] across all loaded citizens,
    //    including citizens with non-null [cit + 0x598] (which skip 0x864570 in CITIZEN::Load).
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> loadedCit0 = makeForeignWorker(21);
    std::vector<BYTE> loadedCit1 = makeForeignWorker(22);
    std::vector<BYTE> fakeWorkBld(0x100u, 0u);
    *reinterpret_cast<BYTE**>(loadedCit0.data() + 0x598u) = fakeWorkBld.data();
    *reinterpret_cast<BYTE**>(loadedCit1.data() + 0x598u) = nullptr;
    const float badMul0 = 1.19f;
    const float badMul1 = 0.81f;
    memcpy(loadedCit0.data() + CIT_WORK_SPEED_MUL_OFFSET, &badMul0, sizeof(float));
    memcpy(loadedCit1.data() + CIT_WORK_SPEED_MUL_OFFSET, &badMul1, sizeof(float));
    std::vector<BYTE*> worldCits = { loadedCit0.data(), loadedCit1.data() };
    WriteMockVectorHeader(world + WORLD_CITIZENS_OFFSET, worldCits);

    Determinism_SetSeedForTest(seedA);
    SimPatches_NormalizeWorldAfterLoad(g_mockExeBuffer);
    const float expectCit0 = SimPatches_ComputeDeterministicCitizenShiftSpeedMul(30012 + 21, 31045 + 21, 32003 + 21, 2, seedA);
    const float expectCit1 = SimPatches_ComputeDeterministicCitizenShiftSpeedMul(30012 + 22, 31045 + 22, 32003 + 22, 2, seedA);
    float actualCit0 = 0.0f, actualCit1 = 0.0f;
    memcpy(&actualCit0, loadedCit0.data() + CIT_WORK_SPEED_MUL_OFFSET, sizeof(float));
    memcpy(&actualCit1, loadedCit1.data() + CIT_WORK_SPEED_MUL_OFFSET, sizeof(float));
    TEST_CHECK(memcmp(&actualCit0, &expectCit0, sizeof(float)) == 0);
    TEST_CHECK(memcmp(&actualCit1, &expectCit1, sizeof(float)) == 0);

    Determinism_SetSimRngWindowForTest(0UL, false, false, false, 0UL);
    Determinism_SetActiveForTest(false);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1829_TransientEnvPackModeOverride()
{
    const ModPackMode savedMode = ModSync_GetPackMode();
    std::filesystem::path iniPath = std::filesystem::path(g_mockBaseDir) / "v1829_pack_mode_test.ini";
    std::error_code ec;
    std::filesystem::remove(iniPath, ec);

    {
        FILE* f = nullptr;
        TEST_CHECK(fopen_s(&f, iniPath.string().c_str(), "wb") == 0 && f);
        fprintf(f, "[mods]\r\nauto_sync_mode=0\r\n");
        fclose(f);
    }

    SetEnvironmentVariableA("REPUBLICMP_AUTO_PACK_MODE", "2");
    ModSync_LoadSettingsFromIni(iniPath.string().c_str());
    const ModPackMode overrideMode = ModSync_GetPackMode();

    char diskBuf[128] = {};
    {
        FILE* f = nullptr;
        TEST_CHECK(fopen_s(&f, iniPath.string().c_str(), "rb") == 0 && f);
        size_t n = fread(diskBuf, 1, sizeof(diskBuf) - 1u, f);
        diskBuf[n] = '\0';
        fclose(f);
    }

    SetEnvironmentVariableA("REPUBLICMP_AUTO_PACK_MODE", nullptr);
    ModSync_SetPackMode(savedMode);
    std::filesystem::remove(iniPath, ec);

    TEST_CHECK(overrideMode == MOD_PACK_VANILLA_ONLY);
    TEST_CHECK(strstr(diskBuf, "auto_sync_mode=0") != nullptr);
    return true;
}

struct V1829ForestReallocTestCtx {
    BYTE* type0 = nullptr;
    std::vector<BYTE>* activeSrc = nullptr;
    std::vector<BYTE>* nextDst = nullptr;
};
static V1829ForestReallocTestCtx g_v1829ForestCtx;

static void MockNoopFoliageRefreshV1829(void*, const float*, float) {}

static bool MockForestAddWithReallocV1829(void*, const float* pos, char*)
{
    if (!g_v1829ForestCtx.type0 || !g_v1829ForestCtx.activeSrc || !g_v1829ForestCtx.nextDst) return false;
    std::vector<BYTE>& src = *g_v1829ForestCtx.activeSrc;
    std::vector<BYTE>& dst = *g_v1829ForestCtx.nextDst;
    const size_t oldCount = src.size() / C3D_FOREST_INST_STRIDE;
    dst.assign((oldCount + 1u) * C3D_FOREST_INST_STRIDE, 0u);
    if (!src.empty()) {
        memcpy(dst.data(), src.data(), src.size());
        memset(src.data(), 0xDD, src.size());
    }
    if (pos) {
        memcpy(dst.data() + oldCount * C3D_FOREST_INST_STRIDE, pos, 3u * sizeof(float));
    }
    *reinterpret_cast<BYTE**>(g_v1829ForestCtx.type0 + C3D_FOREST_INST_BEGIN_OFF) = dst.data();
    *reinterpret_cast<BYTE**>(g_v1829ForestCtx.type0 + C3D_FOREST_INST_END_OFF) = dst.data() + dst.size();
    return true;
}

static bool SubTest_V1829_ForestPtrCacheRebaseOnSimThreadRealloc()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    SimPatches_Bind(&g_mockHost);

    std::vector<BYTE> fakeEngine(0x1200u, 0u);
    std::vector<BYTE> fakeForest(0x400u, 0u);
    std::vector<BYTE> typesBuf(2u * C3D_FOREST_TYPE_STRIDE, 0u);
    std::vector<BYTE> oldType0Buf(2u * C3D_FOREST_INST_STRIDE, 0u);
    std::vector<BYTE> newType0Buf;
    std::vector<BYTE> newType0Buf2;
    std::vector<BYTE> type1Buf(1u * C3D_FOREST_INST_STRIDE, 0u);

    oldType0Buf[0u * C3D_FOREST_INST_STRIDE + 0x19u] = 0x42u;
    oldType0Buf[1u * C3D_FOREST_INST_STRIDE + 0x19u] = 0x73u;
    type1Buf[0x19u] = 0x55u;

    BYTE* type0 = typesBuf.data();
    BYTE* type1 = typesBuf.data() + C3D_FOREST_TYPE_STRIDE;
    *reinterpret_cast<BYTE**>(type0 + C3D_FOREST_INST_BEGIN_OFF) = oldType0Buf.data();
    *reinterpret_cast<BYTE**>(type0 + C3D_FOREST_INST_END_OFF) = oldType0Buf.data() + oldType0Buf.size();
    *reinterpret_cast<BYTE**>(type1 + C3D_FOREST_INST_BEGIN_OFF) = type1Buf.data();
    *reinterpret_cast<BYTE**>(type1 + C3D_FOREST_INST_END_OFF) = type1Buf.data() + type1Buf.size();

    std::vector<BYTE*> type0VisHigh = {
        oldType0Buf.data() + 0u * C3D_FOREST_INST_STRIDE,
        oldType0Buf.data() + 1u * C3D_FOREST_INST_STRIDE
    };
    std::vector<BYTE*> type0VisShadow = {
        oldType0Buf.data() + 1u * C3D_FOREST_INST_STRIDE,
        oldType0Buf.data() + 0u * C3D_FOREST_INST_STRIDE
    };
    *reinterpret_cast<BYTE***>(type0 + C3D_FOREST_VIS_HIGH_BEGIN_OFF) = type0VisHigh.data();
    *reinterpret_cast<BYTE***>(type0 + C3D_FOREST_VIS_HIGH_END_OFF) = type0VisHigh.data() + type0VisHigh.size();
    *reinterpret_cast<BYTE***>(type0 + C3D_FOREST_VIS_SHADOW_BEGIN_OFF) = type0VisShadow.data();
    *reinterpret_cast<BYTE***>(type0 + C3D_FOREST_VIS_SHADOW_END_OFF) = type0VisShadow.data() + type0VisShadow.size();

    // Preserve float billboard value vectors at +0xD60 and +0xE50 untouched.
    const uint32_t kBillboardD60Sentinel = 0x3F800000u;
    const uint32_t kBillboardE50Sentinel = 0x40000000u;
    memcpy(type0 + 0xD60u, &kBillboardD60Sentinel, sizeof(kBillboardD60Sentinel));
    memcpy(type0 + 0xE50u, &kBillboardE50Sentinel, sizeof(kBillboardE50Sentinel));

    std::vector<BYTE*> selectedVec = {
        oldType0Buf.data() + 1u * C3D_FOREST_INST_STRIDE,
        type1Buf.data()
    };
    *reinterpret_cast<BYTE***>(fakeForest.data() + C3D_FOREST_SELECTED_BEGIN_OFF) = selectedVec.data();
    *reinterpret_cast<BYTE***>(fakeForest.data() + C3D_FOREST_SELECTED_END_OFF) = selectedVec.data() + selectedVec.size();

    *reinterpret_cast<BYTE**>(fakeForest.data() + C3D_FOREST_TYPES_BEGIN_OFF) = typesBuf.data();
    *reinterpret_cast<BYTE**>(fakeForest.data() + C3D_FOREST_TYPES_END_OFF) = typesBuf.data() + typesBuf.size();
    *reinterpret_cast<BYTE**>(fakeEngine.data() + C3D_ENGINE_FOREST_OFFSET) = fakeForest.data();
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + ENGINE_RVA) = fakeEngine.data();

    std::vector<BYTE> saplingBuf(SAPLING_ENTRY_STRIDE, 0u);
    auto seedSapling = [&](float x, float z) {
        memset(saplingBuf.data(), 0, saplingBuf.size());
        strncpy_s(reinterpret_cast<char*>(saplingBuf.data()), SAPLING_NAME_BYTES, "tree_pine", _TRUNCATE);
        float zeroTimer = 0.0f;
        float pos[3] = { x, 0.0f, z };
        memcpy(saplingBuf.data() + SAPLING_TIMER_OFFSET, &zeroTimer, sizeof(zeroTimer));
        memcpy(saplingBuf.data() + SAPLING_POS_OFFSET, pos, sizeof(pos));
        *reinterpret_cast<BYTE**>(world + WORLD_SAPLING_LIST_BEGIN_OFFSET) = saplingBuf.data();
        *reinterpret_cast<BYTE**>(world + WORLD_SAPLING_LIST_END_OFFSET) = saplingBuf.data() + saplingBuf.size();
    };

    g_v1829ForestCtx = { type0, &oldType0Buf, &newType0Buf };
    SimPatches_SetFoliageAndForestOverridesForTest(&MockNoopFoliageRefreshV1829, &MockForestAddWithReallocV1829);

    seedSapling(10.0f, 20.0f);
    TEST_CHECK(SimPatches_StartQueuedSaplings(reinterpret_cast<__int64>(world)));

    TEST_CHECK(*reinterpret_cast<BYTE***>(type0 + C3D_FOREST_VIS_HIGH_BEGIN_OFF) == type0VisHigh.data());
    TEST_CHECK(*reinterpret_cast<BYTE***>(type0 + C3D_FOREST_VIS_HIGH_END_OFF) ==
               type0VisHigh.data() + type0VisHigh.size());
    TEST_CHECK(type0VisHigh[0] == newType0Buf.data() + 0u * C3D_FOREST_INST_STRIDE);
    TEST_CHECK(type0VisHigh[1] == newType0Buf.data() + 1u * C3D_FOREST_INST_STRIDE);
    TEST_CHECK(type0VisHigh[0][0x19u] == 0x42u);
    TEST_CHECK(type0VisHigh[1][0x19u] == 0x73u);

    TEST_CHECK(*reinterpret_cast<BYTE***>(type0 + C3D_FOREST_VIS_SHADOW_END_OFF) ==
               type0VisShadow.data() + type0VisShadow.size());
    TEST_CHECK(type0VisShadow[0] == newType0Buf.data() + 1u * C3D_FOREST_INST_STRIDE);
    TEST_CHECK(type0VisShadow[1] == newType0Buf.data() + 0u * C3D_FOREST_INST_STRIDE);
    TEST_CHECK(type0VisShadow[0][0x19u] == 0x73u);
    TEST_CHECK(type0VisShadow[1][0x19u] == 0x42u);

    TEST_CHECK(selectedVec[0] == newType0Buf.data() + 1u * C3D_FOREST_INST_STRIDE);
    TEST_CHECK(selectedVec[1] == type1Buf.data());
    TEST_CHECK(memcmp(type0 + 0xD60u, &kBillboardD60Sentinel, sizeof(kBillboardD60Sentinel)) == 0);
    TEST_CHECK(memcmp(type0 + 0xE50u, &kBillboardE50Sentinel, sizeof(kBillboardE50Sentinel)) == 0);

    // Out-of-range pointer in visShadow collapses _Mylast = _Myfirst cleanly on reallocation.
    type0VisShadow[0] = reinterpret_cast<BYTE*>(static_cast<uintptr_t>(0x1234u));
    g_v1829ForestCtx = { type0, &newType0Buf, &newType0Buf2 };
    seedSapling(30.0f, 40.0f);
    TEST_CHECK(SimPatches_StartQueuedSaplings(reinterpret_cast<__int64>(world)));
    TEST_CHECK(*reinterpret_cast<BYTE***>(type0 + C3D_FOREST_VIS_SHADOW_BEGIN_OFF) == type0VisShadow.data());
    TEST_CHECK(*reinterpret_cast<BYTE***>(type0 + C3D_FOREST_VIS_SHADOW_END_OFF) == type0VisShadow.data());

    SimPatches_SetFoliageAndForestOverridesForTest(nullptr, nullptr);
    g_v1829ForestCtx = {};
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1829_CargoStopPreservesRecordNodePtr()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    CargoSettings_ResetReadyForTest();
    Commands_SetSession(COMMANDS_HOST);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    const unsigned char sigDestroy[27] = {
        0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x33, 0xff,
        0x48, 0x8b, 0x89, 0xb0, 0x00, 0x00, 0x00, 0x48, 0x85, 0xc9, 0x74, 0x2c
    };
    const unsigned char sigCopy[16]    = { 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0xc7, 0x44, 0x24, 0x20, 0xfe };
    const unsigned char sigRefresh[16] = { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x54, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48 };
    memcpy(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, sigDestroy, sizeof(sigDestroy));
    memcpy(g_mockExeBuffer + 0x21FBF0, sigCopy, 16);
    memcpy(g_mockExeBuffer + 0x4BFC10, sigRefresh, 16);

    std::vector<BYTE> stopVeh(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> stopRec(0x198, 0);
    const U64 kGoThereMarker = reinterpret_cast<U64>(g_mockExeBuffer + 0xA9F770u);
    *reinterpret_cast<unsigned*>(stopVeh.data() + VEH_ID_OFFSET) = 8829u;
    *reinterpret_cast<U64*>(stopRec.data() + 0x190) = kGoThereMarker;
    *reinterpret_cast<BYTE**>(stopVeh.data() + 0x638) = stopRec.data();
    *reinterpret_cast<BYTE**>(stopVeh.data() + 0x640) = stopRec.data() + stopRec.size();
    std::vector<BYTE*> vehList = { stopVeh.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);

    RouteRef stopRef = kNoRef, noTarget = kNoRef;
    TEST_CHECK(Ref_Vehicle(reinterpret_cast<U64>(stopVeh.data()), stopRef));

    std::vector<BYTE> vehWin(0x600, 0);
    *reinterpret_cast<unsigned*>(vehWin.data() + 0x248) = 1u; // VEHICLE_WINDOW
    *reinterpret_cast<BYTE**>(vehWin.data() + 0x240) = stopVeh.data();
    std::vector<BYTE*> winList = { vehWin.data() };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA, winList);

    // Prime Ready() before redirecting DESTROY/COPY to mocks.
    g_mockExeBuffer[SWITCH_PRESS_RVA] = 1;
    CargoSettings_Before(false);
    CargoSettings_After(false);
    WriteAbsJmp12(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, (void*)&Phase2_MockCargoDestroy);
    WriteAbsJmp12(g_mockExeBuffer + 0x21FBF0, (void*)&Phase2_MockCargoCopy);

    // 1. Valid KIND_STOP command carrying non-zero wire recTail190 MUST NOT overwrite stop+0x190 GoThere ptr.
    std::vector<BYTE> pkt;
    auto pushRaw = [&](const void* p, size_t n) { pkt.insert(pkt.end(), (const BYTE*)p, (const BYTE*)p + n); };
    const unsigned magic = 0x32534743u, recTotal = 1u, zeroVec = 0u;
    const BYTE kind = 0, half = 0, linkActive = 1;
    BYTE scalars[22] = {};
    scalars[0] = 1;
    const unsigned short recIdx = 0;
    const U64 foreignTail190 = 0xDEADBEEFCAFEBABEULL;
    pushRaw(&magic, 4);
    pushRaw(&kind, 1);
    pushRaw(&half, 1);
    pushRaw(&recIdx, 2);
    pushRaw(&recTotal, 4);
    pushRaw(&stopRef, sizeof(stopRef));
    pushRaw(&noTarget, sizeof(noTarget));
    pushRaw(&linkActive, 1);
    pushRaw(&foreignTail190, 8);
    pushRaw(scalars, sizeof(scalars));
    for (int v = 0; v < 7; ++v) pushRaw(&zeroVec, 4);

    TEST_CHECK(CargoSettings_ApplyCommand(pkt.data(), pkt.size()));
    TEST_CHECK(*reinterpret_cast<U64*>(stopRec.data() + 0x190) == kGoThereMarker);

    // 2. UI capture on VEHICLE_WINDOW (KIND_STOP) keeps +0x190 intact and submits wire recTail190 == 0ULL.
    CargoSettings_Before(false);
    stopRec[0x00] ^= 1u;
    CargoSettings_After(false);
    int submittedKind = -1;
    const unsigned long long submittedTail = CargoSettings_GetLastSubmittedTail190ForTest(&submittedKind);
    TEST_CHECK(Commands_Due(0));
    TEST_CHECK(submittedKind == 0 && submittedTail == 0ULL);
    TEST_CHECK(*reinterpret_cast<U64*>(stopRec.data() + 0x190) == kGoThereMarker);

    g_mockExeBuffer[SWITCH_PRESS_RVA] = 0;
    Commands_SetSession(COMMANDS_OFF);
    CargoSettings_ResetReadyForTest();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_SegmentSiteVisPatchAndConstructionVisNormalization()
{
    ResetMockWorldMemory();

    // 1. Verify SEG_SITE_VIS_PATCH_RVA (0x1562A3, 14B) byte patch registration & exact original/patched bytes.
    unsigned char segPatchSz = 0u;
    unsigned char segOrig[32] = {};
    unsigned char segPatch[32] = {};
    static const unsigned char kExpectedOrig[14] = {
        0x0f, 0xb6, 0x88, 0x78, 0x01, 0x00, 0x00, 0x41, 0x88, 0x8a, 0x5a, 0x11, 0x00, 0x00
    };
    static const unsigned char kExpectedPatch[14] = {
        0x41, 0xc6, 0x82, 0x5a, 0x11, 0x00, 0x00, 0x00, 0x8a, 0x88, 0x78, 0x01, 0x00, 0x00
    };
    TEST_CHECK(SimPatches_HasBytePatchForTest(SEG_SITE_VIS_PATCH_RVA, &segPatchSz));
    TEST_CHECK(segPatchSz == 14u);
    TEST_CHECK(SimPatches_GetBytePatchBytesForTest(SEG_SITE_VIS_PATCH_RVA, segOrig, segPatch, &segPatchSz));
    TEST_CHECK(memcmp(segOrig, kExpectedOrig, sizeof(kExpectedOrig)) == 0);
    TEST_CHECK(memcmp(segPatch, kExpectedPatch, sizeof(kExpectedPatch)) == 0);

    // 2. SimPatches_NormalizeWorldAfterLoad normalizes BOTH BUILDINGS_BEGIN_RVA and WORLD_CONSTRUCTIONS_OFFSET.
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> con0(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> con1(BUILDING_STRUCT_BYTES, 0u);

    auto poisonVis = [](BYTE* obj, BYTE vis, float dist) {
        obj[0x115Au] = vis;
        *reinterpret_cast<float*>(obj + 0x115Cu) = dist;
    };
    auto checkOffCam = [](const BYTE* obj) -> bool {
        return obj[0x115Au] == 0u &&
               fabsf(*reinterpret_cast<const float*>(obj + 0x115Cu) - 100000.0f) < 1e-2f;
    };

    poisonVis(bld.data(), 1u, 14.0f);
    poisonVis(con0.data(), 1u, 22.5f);
    poisonVis(con1.data(), 0u, 100000.0f);

    std::vector<BYTE*> bldVec = { bld.data() };
    std::vector<BYTE*> conVec = { con0.data(), con1.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conVec);

    SimPatches_NormalizeWorldAfterLoad(g_mockExeBuffer);
    TEST_CHECK(checkOffCam(bld.data()));
    TEST_CHECK(checkOffCam(con0.data()));
    TEST_CHECK(checkOffCam(con1.data()));

    // 3. SimPatches_TestNormalizeAllBuildingVisibility also normalizes WORLD_CONSTRUCTIONS_OFFSET even when
    //    WORLD_BUILDINGS_OFFSET is empty, and logs combined count/reset across both containers when non-empty.
    *reinterpret_cast<BYTE***>(world + WORLD_BUILDINGS_OFFSET) = nullptr;
    *reinterpret_cast<BYTE***>(world + WORLD_BUILDINGS_OFFSET + 8u) = nullptr;
    poisonVis(con0.data(), 1u, 18.0f);
    poisonVis(con1.data(), 1u, 45.0f);
    SimPatches_TestNormalizeAllBuildingVisibility();
    TEST_CHECK(checkOffCam(con0.data()));
    TEST_CHECK(checkOffCam(con1.data()));

    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);
    poisonVis(bld.data(), 1u, 9.0f);
    poisonVis(con0.data(), 1u, 19.0f);
    {
        V1818LogCaptureGuard cap;
        SimPatches_TestNormalizeAllBuildingVisibility();
        TEST_CHECK(checkOffCam(bld.data()));
        TEST_CHECK(checkOffCam(con0.data()));
        TEST_CHECK(!cap.FindFirst("SIM_PATCHES: normalized building visibility (count=3, reset=2)").empty());
    }

    ResetMockWorldMemory();
    return true;
}

#pragma pack(push, 1)
struct TestVehInlineActionWire {
    RouteRef vehicle;
    uint8_t  actionKind;
    uint8_t  variant;
    uint16_t reserved;
};
#pragma pack(pop)

static bool VerifyPatchedVehicleInlineStub19(const BYTE* site, uint32_t expectedSiteKind, const BYTE* expectedRelay)
{
    if (site[0] != 0x49u || site[1] != 0x8Bu || site[2] != 0xCFu || site[3] != 0xBAu) return false;
    uint32_t kindImm = 0u;
    memcpy(&kindImm, site + 4, sizeof(kindImm));
    if (kindImm != expectedSiteKind) return false;
    if (site[8] != 0xE8u || site[13] != 0xE9u || site[18] != 0x90u) return false;
    int32_t callRel = 0;
    int32_t jmpRel = 0;
    memcpy(&callRel, site + 9, sizeof(callRel));
    memcpy(&jmpRel, site + 14, sizeof(jmpRel));
    const BYTE* callTgt = (site + 13) + callRel;
    const BYTE* jmpTgt = (site + 18) + jmpRel;
    return callTgt == expectedRelay && jmpTgt == (g_mockExeBuffer + SITE_SPACE_VEH_WIN_EXIT_RVA);
}

static bool SubTest_VehicleInlinePatchSitesAndJumpTargets()
{
    ResetMockWorldMemory();
    static const BYTE kRevOrig[23] = {
        0x49, 0x39, 0xB7, 0x48, 0x17, 0x00, 0x00, 0x74, 0x49,
        0x49, 0x8B, 0x87, 0x48, 0x17, 0x00, 0x00,
        0x83, 0xB8, 0xB8, 0x02, 0x00, 0x00, 0x06
    };
    static const BYTE kStopOrig[19] = {
        0x41, 0x38, 0xB7, 0xDF, 0x05, 0x00, 0x00, 0x0F, 0x94, 0xC0,
        0x41, 0x88, 0x87, 0xDF, 0x05, 0x00, 0x00, 0xEB, 0x67
    };
    static const BYTE kRedOrig[19] = {
        0x41, 0x38, 0xB7, 0xE0, 0x05, 0x00, 0x00, 0x0F, 0x94, 0xC0,
        0x41, 0x88, 0x87, 0xE0, 0x05, 0x00, 0x00, 0xEB, 0x37
    };

    BYTE* pRev = g_mockExeBuffer + SITE_VEH_WIN_REVERSE_TURN_PATCH_RVA;
    BYTE* pStop = g_mockExeBuffer + SITE_VEH_WIN_TRAIN_STOP_PATCH_RVA;
    BYTE* pRed = g_mockExeBuffer + SITE_VEH_WIN_IGNORE_RED_PATCH_RVA;
    BYTE* pRelaySlot = g_mockExeBuffer + 0x7E0040u;

    // 1. Atomic negative test: corrupting 1 byte at 0x8197CB refuses patching and leaves all 3 sites untouched.
    memcpy(pRev, kRevOrig, sizeof(kRevOrig));
    memcpy(pStop, kStopOrig, sizeof(kStopOrig));
    memcpy(pRed, kRedOrig, sizeof(kRedOrig));
    pRed[5] ^= 0xFFu;
    TEST_CHECK(!GameCalls_InstallVehicleInlinePatchesForTest(pRelaySlot));
    TEST_CHECK(memcmp(pRev, kRevOrig, sizeof(kRevOrig)) == 0);
    TEST_CHECK(memcmp(pStop, kStopOrig, sizeof(kStopOrig)) == 0);
    TEST_CHECK(pRed[0] == kRedOrig[0] && pRed[5] == static_cast<BYTE>(kRedOrig[5] ^ 0xFFu));

    // 2. Positive install test: all 3 sites patched atomically with exact x64 encoding and branch targets.
    memcpy(pRed, kRedOrig, sizeof(kRedOrig));
    TEST_CHECK(GameCalls_InstallVehicleInlinePatchesForTest(pRelaySlot));
    TEST_CHECK(pRelaySlot[0] == 0xFFu && pRelaySlot[1] == 0x25u);
    U64 relayTargetFn = 0ULL;
    memcpy(&relayTargetFn, pRelaySlot + 6, sizeof(relayTargetFn));
    TEST_CHECK(relayTargetFn != 0ULL);

    TEST_CHECK(pRev[0] == 0x49u && pRev[1] == 0x8Bu && pRev[2] == 0xCFu && pRev[3] == 0xBAu);
    uint32_t revKind = 0u;
    memcpy(&revKind, pRev + 4, sizeof(revKind));
    TEST_CHECK(revKind == static_cast<uint32_t>(SPACE_SITE_VEH_REVERSE_OR_TURN));
    TEST_CHECK(pRev[8] == 0xE8u);
    int32_t revCallRel = 0;
    memcpy(&revCallRel, pRev + 9, sizeof(revCallRel));
    TEST_CHECK((pRev + 13) + revCallRel == pRelaySlot);
    TEST_CHECK(pRev[13] == 0x84u && pRev[14] == 0xC0u && pRev[15] == 0x75u && pRev[16] == 0x2Au);
    const BYTE* jnzTgt = (pRev + 17) + static_cast<int8_t>(pRev[16]);
    TEST_CHECK(jnzTgt == g_mockExeBuffer + SITE_VEH_WIN_STATION_ERR_POPUP_RVA);
    TEST_CHECK(pRev[17] == 0xE9u && pRev[22] == 0x90u);
    int32_t revJmpRel = 0;
    memcpy(&revJmpRel, pRev + 18, sizeof(revJmpRel));
    TEST_CHECK((pRev + 22) + revJmpRel == g_mockExeBuffer + SITE_SPACE_VEH_WIN_EXIT_RVA);

    TEST_CHECK(VerifyPatchedVehicleInlineStub19(pStop, SPACE_SITE_TRAIN_MANUAL_STOP, pRelaySlot));
    TEST_CHECK(VerifyPatchedVehicleInlineStub19(pRed, SPACE_SITE_TRAIN_IGNORE_RED, pRelaySlot));

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_TrainManualStopAndIgnoreRedCaptureReplay()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> vtTrain(WORLD_VEHICLE_TYPE_STRIDE, 0u);
    std::vector<BYTE> vtTram(WORLD_VEHICLE_TYPE_STRIDE, 0u);
    std::vector<BYTE> vtTruck(WORLD_VEHICLE_TYPE_STRIDE, 0u);
    *reinterpret_cast<int32_t*>(vtTrain.data() + VEH_TYPE_CATEGORY_OFFSET) = 4;
    *reinterpret_cast<int32_t*>(vtTram.data() + VEH_TYPE_CATEGORY_OFFSET) = 5;
    *reinterpret_cast<int32_t*>(vtTruck.data() + VEH_TYPE_CATEGORY_OFFSET) = 1;

    std::vector<BYTE> train(VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> tram(VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> truck(VEHICLE_STRUCT_BYTES, 0u);
    *reinterpret_cast<uint32_t*>(train.data() + VEH_ID_OFFSET) = 7101u;
    *reinterpret_cast<BYTE**>(train.data() + VEH_TYPE_PTR_OFFSET) = vtTrain.data();
    *reinterpret_cast<uint32_t*>(tram.data() + VEH_ID_OFFSET) = 7102u;
    *reinterpret_cast<BYTE**>(tram.data() + VEH_TYPE_PTR_OFFSET) = vtTram.data();
    *reinterpret_cast<uint32_t*>(truck.data() + VEH_ID_OFFSET) = 7103u;
    *reinterpret_cast<BYTE**>(truck.data() + VEH_TYPE_PTR_OFFSET) = vtTruck.data();

    std::vector<BYTE*> vehList = { train.data(), tram.data(), truck.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);
    Commands_SetSession(COMMANDS_HOST);

    unsigned long long tick = 20ULL;
    auto captureAndStepToggle = [&](BYTE* veh, int siteKind, unsigned flagOff) -> bool {
        const uint8_t before = veh[flagOff];
        const uint8_t expected = (before == 0u) ? 1u : 0u;
        if (!GameCalls_CaptureSpaceActionForTest(reinterpret_cast<U64>(veh), siteKind, 0u)) return false;
        if (veh[flagOff] != before || !Commands_Due(tick)) return false;
        Commands_Boundary(tick++);
        return veh[flagOff] == expected;
    };

    // 1. Train (cat == 4): ignore-red (+0x5E0) and manual-stop (+0x5DF) toggle 0->1, replay idempotently, and toggle 1->0.
    TEST_CHECK(captureAndStepToggle(train.data(), SPACE_SITE_TRAIN_IGNORE_RED, VEH_RAIL_IGNORE_RED_SIGNAL_OFF));
    TEST_CHECK(train[VEH_RAIL_IGNORE_RED_SIGNAL_OFF] == 1u && train[VEH_RAIL_MANUAL_STOP_OFF] == 0u);

    TestVehInlineActionWire wireCmd = {};
    TEST_CHECK(Ref_Vehicle(reinterpret_cast<U64>(train.data()), wireCmd.vehicle));
    wireCmd.actionKind = SPACE_ACT_TRAIN_IGNORE_RED;
    wireCmd.variant = 1u;
    TEST_CHECK(GameCalls_ApplySpaceActionCommand(&wireCmd, sizeof(wireCmd)));
    TEST_CHECK(GameCalls_ApplySpaceActionCommand(&wireCmd, sizeof(wireCmd)));
    TEST_CHECK(train[VEH_RAIL_IGNORE_RED_SIGNAL_OFF] == 1u);
    TEST_CHECK(captureAndStepToggle(train.data(), SPACE_SITE_TRAIN_IGNORE_RED, VEH_RAIL_IGNORE_RED_SIGNAL_OFF));
    TEST_CHECK(train[VEH_RAIL_IGNORE_RED_SIGNAL_OFF] == 0u);

    TEST_CHECK(captureAndStepToggle(train.data(), SPACE_SITE_TRAIN_MANUAL_STOP, VEH_RAIL_MANUAL_STOP_OFF));
    wireCmd.actionKind = SPACE_ACT_TRAIN_MANUAL_STOP;
    wireCmd.variant = 1u;
    TEST_CHECK(GameCalls_ApplySpaceActionCommand(&wireCmd, sizeof(wireCmd)));
    TEST_CHECK(GameCalls_ApplySpaceActionCommand(&wireCmd, sizeof(wireCmd)));
    TEST_CHECK(train[VEH_RAIL_MANUAL_STOP_OFF] == 1u && train[VEH_RAIL_IGNORE_RED_SIGNAL_OFF] == 0u);
    TEST_CHECK(captureAndStepToggle(train.data(), SPACE_SITE_TRAIN_MANUAL_STOP, VEH_RAIL_MANUAL_STOP_OFF));
    TEST_CHECK(train[VEH_RAIL_MANUAL_STOP_OFF] == 0u);

    // 2. Tram/metro (cat == 5): both flags toggle 0->1 and 1->0 cleanly.
    TEST_CHECK(captureAndStepToggle(tram.data(), SPACE_SITE_TRAIN_IGNORE_RED, VEH_RAIL_IGNORE_RED_SIGNAL_OFF));
    TEST_CHECK(captureAndStepToggle(tram.data(), SPACE_SITE_TRAIN_IGNORE_RED, VEH_RAIL_IGNORE_RED_SIGNAL_OFF));
    TEST_CHECK(captureAndStepToggle(tram.data(), SPACE_SITE_TRAIN_MANUAL_STOP, VEH_RAIL_MANUAL_STOP_OFF));
    TEST_CHECK(captureAndStepToggle(tram.data(), SPACE_SITE_TRAIN_MANUAL_STOP, VEH_RAIL_MANUAL_STOP_OFF));

    // 3. Road truck (cat == 1): rejected upfront on capture (0 queued commands) and unmutated on wire replay.
    const U64 truckAddr = reinterpret_cast<U64>(truck.data());
    TEST_CHECK(!GameCalls_CaptureSpaceActionForTest(truckAddr, SPACE_SITE_TRAIN_IGNORE_RED, 0u));
    TEST_CHECK(!GameCalls_CaptureSpaceActionForTest(truckAddr, SPACE_SITE_TRAIN_MANUAL_STOP, 0u));
    TEST_CHECK(!Commands_Due(tick));

    TestVehInlineActionWire truckCmd = {};
    TEST_CHECK(Ref_Vehicle(truckAddr, truckCmd.vehicle));
    truckCmd.actionKind = SPACE_ACT_TRAIN_IGNORE_RED;
    truckCmd.variant = 1u;
    TEST_CHECK(GameCalls_ApplySpaceActionCommand(&truckCmd, sizeof(truckCmd)));
    truckCmd.actionKind = SPACE_ACT_TRAIN_MANUAL_STOP;
    TEST_CHECK(GameCalls_ApplySpaceActionCommand(&truckCmd, sizeof(truckCmd)));
    TEST_CHECK(truck[VEH_RAIL_IGNORE_RED_SIGNAL_OFF] == 0u && truck[VEH_RAIL_MANUAL_STOP_OFF] == 0u);

    truckCmd.actionKind = 8u;
    TEST_CHECK(!GameCalls_ApplySpaceActionCommand(&truckCmd, sizeof(truckCmd)));

    Commands_SetSession(COMMANDS_OFF);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_VehicleReverseTurnAndTwoStatesOwnership()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> vtTrain(WORLD_VEHICLE_TYPE_STRIDE, 0u);
    std::vector<BYTE> vtCable(WORLD_VEHICLE_TYPE_STRIDE, 0u);
    *reinterpret_cast<int32_t*>(vtTrain.data() + VEH_TYPE_CATEGORY_OFFSET) = 4;
    *reinterpret_cast<int32_t*>(vtCable.data() + VEH_TYPE_CATEGORY_OFFSET) = 6;

    std::vector<BYTE> btStation(0x400u, 0u);
    std::vector<BYTE> btRoadCo(0x400u, 0u);
    std::vector<BYTE> btRailCo(0x400u, 0u);
    *reinterpret_cast<int32_t*>(btStation.data() + BLD_TYPE_CAT_OFF) = 2;
    *reinterpret_cast<int32_t*>(btRoadCo.data() + BLD_TYPE_CAT_OFF) = static_cast<int32_t>(BLD_CAT_ROAD_CO);
    *reinterpret_cast<int32_t*>(btRailCo.data() + BLD_TYPE_CAT_OFF) = static_cast<int32_t>(BLD_CAT_RAIL_CO);

    std::vector<BYTE> stationBld(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> roadCoBld(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> railCoBld(BUILDING_STRUCT_BYTES, 0u);
    *reinterpret_cast<BYTE**>(stationBld.data() + BLD_TYPE_OFFSET) = btStation.data();
    *reinterpret_cast<BYTE**>(roadCoBld.data() + BLD_TYPE_OFFSET) = btRoadCo.data();
    *reinterpret_cast<BYTE**>(railCoBld.data() + BLD_TYPE_OFFSET) = btRailCo.data();

    std::vector<BYTE> westVeh(VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> cableVeh(VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> eastVeh(VEHICLE_STRUCT_BYTES, 0u);
    *reinterpret_cast<uint32_t*>(westVeh.data() + VEH_ID_OFFSET) = 7111u;
    *reinterpret_cast<float*>(westVeh.data() + VEH_POS_OFFSET) = -1200.0f;
    *reinterpret_cast<BYTE**>(westVeh.data() + VEH_TYPE_PTR_OFFSET) = vtTrain.data();
    *reinterpret_cast<uint32_t*>(cableVeh.data() + VEH_ID_OFFSET) = 7112u;
    *reinterpret_cast<float*>(cableVeh.data() + VEH_POS_OFFSET) = -1100.0f;
    *reinterpret_cast<BYTE**>(cableVeh.data() + VEH_TYPE_PTR_OFFSET) = vtCable.data();
    *reinterpret_cast<uint32_t*>(eastVeh.data() + VEH_ID_OFFSET) = 7113u;
    *reinterpret_cast<float*>(eastVeh.data() + VEH_POS_OFFSET) = 1200.0f;
    *reinterpret_cast<BYTE**>(eastVeh.data() + VEH_TYPE_PTR_OFFSET) = vtTrain.data();

    std::vector<BYTE*> vehList = { westVeh.data(), cableVeh.data(), eastVeh.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);
    Commands_SetSession(COMMANDS_HOST);

    const U64 westAddr = reinterpret_cast<U64>(westVeh.data());
    const U64 cableAddr = reinterpret_cast<U64>(cableVeh.data());
    const U64 eastAddr = reinterpret_cast<U64>(eastVeh.data());

    // 1. Free turn-around sets +0xD7F = 1 at boundary; duplicate click while +0xD7F == 1 returns false without stationError.
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest(westAddr, SPACE_SITE_VEH_REVERSE_OR_TURN, 0u));
    TEST_CHECK(!GameCalls_GetLastSpaceActionStationErrorForTest());
    TEST_CHECK(westVeh[VEH_TURN_AROUND_REQ_OFFSET] == 0u);
    Commands_Boundary(40ULL);
    TEST_CHECK(westVeh[VEH_TURN_AROUND_REQ_OFFSET] == 1u);

    TEST_CHECK(!GameCalls_CaptureSpaceActionForTest(westAddr, SPACE_SITE_VEH_REVERSE_OR_TURN, 0u));
    TEST_CHECK(!GameCalls_GetLastSpaceActionStationErrorForTest());
    TEST_CHECK(!Commands_Due(41ULL));
    westVeh[VEH_TURN_AROUND_REQ_OFFSET] = 0u;

    // 2. Station (+0x4F0 / +0x528) and Road/Rail CO workplace (+0x530) return false with stationError == true.
    *reinterpret_cast<BYTE**>(westVeh.data() + VEH_CUR_BLD_OFFSET) = stationBld.data();
    TEST_CHECK(!GameCalls_CaptureSpaceActionForTest(westAddr, SPACE_SITE_VEH_REVERSE_OR_TURN, 0u));
    TEST_CHECK(GameCalls_GetLastSpaceActionStationErrorForTest());
    *reinterpret_cast<BYTE**>(westVeh.data() + VEH_CUR_BLD_OFFSET) = nullptr;

    *reinterpret_cast<BYTE**>(westVeh.data() + VEH_BAY_TARGET_BLD_OFFSET) = stationBld.data();
    TEST_CHECK(!GameCalls_CaptureSpaceActionForTest(westAddr, SPACE_SITE_VEH_REVERSE_OR_TURN, 0u));
    TEST_CHECK(GameCalls_GetLastSpaceActionStationErrorForTest());
    *reinterpret_cast<BYTE**>(westVeh.data() + VEH_BAY_TARGET_BLD_OFFSET) = nullptr;

    *reinterpret_cast<BYTE**>(westVeh.data() + VEH_STOPPED_BLD_OFFSET) = roadCoBld.data();
    TEST_CHECK(!GameCalls_CaptureSpaceActionForTest(westAddr, SPACE_SITE_VEH_REVERSE_OR_TURN, 0u));
    TEST_CHECK(GameCalls_GetLastSpaceActionStationErrorForTest());

    *reinterpret_cast<BYTE**>(westVeh.data() + VEH_STOPPED_BLD_OFFSET) = railCoBld.data();
    TEST_CHECK(!GameCalls_CaptureSpaceActionForTest(westAddr, SPACE_SITE_VEH_REVERSE_OR_TURN, 0u));
    TEST_CHECK(GameCalls_GetLastSpaceActionStationErrorForTest());
    *reinterpret_cast<BYTE**>(westVeh.data() + VEH_STOPPED_BLD_OFFSET) = nullptr;

    // 3. Cableway (cat == 6): writes 20.0f (0x41A00000u) to +0x1A38 when free; sets stationError == true at station.
    TEST_CHECK(GameCalls_CaptureSpaceActionForTest(cableAddr, SPACE_SITE_VEH_REVERSE_OR_TURN, 0u));
    TEST_CHECK(!GameCalls_GetLastSpaceActionStationErrorForTest());
    TEST_CHECK(*reinterpret_cast<uint32_t*>(cableVeh.data() + VEH_CABLEWAY_REVERSE_TIMER_OFF) == 0u);
    Commands_Boundary(42ULL);
    TEST_CHECK(*reinterpret_cast<uint32_t*>(cableVeh.data() + VEH_CABLEWAY_REVERSE_TIMER_OFF) == 0x41A00000u);

    *reinterpret_cast<BYTE**>(cableVeh.data() + VEH_CUR_BLD_OFFSET) = stationBld.data();
    TEST_CHECK(!GameCalls_CaptureSpaceActionForTest(cableAddr, SPACE_SITE_VEH_REVERSE_OR_TURN, 0u));
    TEST_CHECK(GameCalls_GetLastSpaceActionStationErrorForTest());
    *reinterpret_cast<BYTE**>(cableVeh.data() + VEH_CUR_BLD_OFFSET) = nullptr;

    // 4. TwoStates (Mode = 1): foreign vehicle rejected before station popup check (stationError == false) and on replay.
    double initRub[2] = { 500000.0, 500000.0 };
    double initUsd[2] = { 250000.0, 250000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_OnWorldLoaded();
    TwoStates_RegisterVehicleOwner(7111, 1);
    TwoStates_RegisterVehicleOwner(7113, 2);

    *reinterpret_cast<BYTE**>(eastVeh.data() + VEH_CUR_BLD_OFFSET) = stationBld.data();
    TEST_CHECK(!GameCalls_CaptureSpaceActionForTest(eastAddr, SPACE_SITE_VEH_REVERSE_OR_TURN, 0u));
    TEST_CHECK(!GameCalls_GetLastSpaceActionStationErrorForTest());
    *reinterpret_cast<BYTE**>(eastVeh.data() + VEH_CUR_BLD_OFFSET) = nullptr;
    TEST_CHECK(!GameCalls_CaptureSpaceActionForTest(eastAddr, SPACE_SITE_TRAIN_IGNORE_RED, 0u));
    TEST_CHECK(!Commands_Due(43ULL));

    TestVehInlineActionWire foreignCmd = {};
    TEST_CHECK(Ref_Vehicle(eastAddr, foreignCmd.vehicle));
    foreignCmd.actionKind = SPACE_ACT_TRAIN_IGNORE_RED;
    foreignCmd.variant = 1u;
    TwoStates_BeginCommand(1);
    TEST_CHECK(GameCalls_ApplySpaceActionCommand(&foreignCmd, sizeof(foreignCmd)));
    foreignCmd.actionKind = SPACE_ACT_VEH_TURN_AROUND;
    TEST_CHECK(GameCalls_ApplySpaceActionCommand(&foreignCmd, sizeof(foreignCmd)));
    TwoStates_EndCommand(1);
    TEST_CHECK(eastVeh[VEH_RAIL_IGNORE_RED_SIGNAL_OFF] == 0u && eastVeh[VEH_TURN_AROUND_REQ_OFFSET] == 0u);

    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    ResetMockWorldMemory();
    return true;
}

static void InitMockInspectorWindow(std::vector<BYTE>& wnd, int32_t dlgId, int32_t kind, uintptr_t target,
                                    uintptr_t slot270 = 0u, uintptr_t cacheVal = 0u)
{
    wnd.assign(0x300u, 0u);
    *reinterpret_cast<int32_t*>(wnd.data() + WND_DIALOG_ID_OFFSET) = dlgId;
    *reinterpret_cast<int32_t*>(wnd.data() + WND_KIND_OFFSET) = kind;
    *reinterpret_cast<uintptr_t*>(wnd.data() + WND_BUILDING_PTR_OFFSET) = target;
    *reinterpret_cast<uintptr_t*>(wnd.data() + WND_FOLLOW_CAM_TARGET_OFFSET) = slot270;
    if (cacheVal != 0u) {
        *reinterpret_cast<uintptr_t*>(wnd.data() + WND_CACHE_PTR0_OFFSET) = cacheVal;
        *reinterpret_cast<uintptr_t*>(wnd.data() + WND_CACHE_PTR1_OFFSET) = cacheVal + 1u;
        *reinterpret_cast<uintptr_t*>(wnd.data() + WND_CACHE_PTR2_OFFSET) = cacheVal + 2u;
    }
}

static bool AreVehicleWindowCachesZero(const std::vector<BYTE>& wnd)
{
    return *reinterpret_cast<const uintptr_t*>(wnd.data() + WND_FOLLOW_CAM_TARGET_OFFSET) == 0u &&
           *reinterpret_cast<const uintptr_t*>(wnd.data() + WND_CACHE_PTR0_OFFSET) == 0u &&
           *reinterpret_cast<const uintptr_t*>(wnd.data() + WND_CACHE_PTR1_OFFSET) == 0u &&
           *reinterpret_cast<const uintptr_t*>(wnd.data() + WND_CACHE_PTR2_OFFSET) == 0u;
}

static bool SubTest_OpenWindowVehicleLineDestructionAndReplaySweep()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> vehSold(VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> vehDest(VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> lineDel(0x290u, 0u);
    std::vector<BYTE> lineKeep(0x290u, 0u);
    std::vector<BYTE> lineSub(0x240u, 0u);
    *reinterpret_cast<int32_t*>(vehSold.data() + VEH_ID_OFFSET) = 7201;
    *reinterpret_cast<int32_t*>(vehDest.data() + VEH_ID_OFFSET) = 7202;

    const uintptr_t soldAddr = reinterpret_cast<uintptr_t>(vehSold.data());
    const uintptr_t destAddr = reinterpret_cast<uintptr_t>(vehDest.data());
    const uintptr_t lineDelAddr = reinterpret_cast<uintptr_t>(lineDel.data());
    const uintptr_t lineKeepAddr = reinterpret_cast<uintptr_t>(lineKeep.data());
    const uintptr_t subAddr = reinterpret_cast<uintptr_t>(lineSub.data());

    std::vector<BYTE> wndSold, wndDest, wndLineDel, wndLineSubCollide;
    InitMockInspectorWindow(wndSold, 0, 1, soldAddr, soldAddr, 0xAAAA0000ULL);
    InitMockInspectorWindow(wndDest, 0, 1, destAddr, destAddr, 0xBBBB0000ULL);
    InitMockInspectorWindow(wndLineDel, 0, 8, lineDelAddr, subAddr, 0u);
    InitMockInspectorWindow(wndLineSubCollide, 0, 8, lineKeepAddr, destAddr, 0u);

    std::vector<BYTE*> wins = { wndSold.data(), wndDest.data(), wndLineDel.data(), wndLineSubCollide.data() };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA, wins);

    // 1. Remote replay scope: open-window vector hidden (end == begin), yet explicit sale/vehicle/line destroy notifications
    //    close matching windows, zero vehicle caches, and preserve kind == 8 WND_SUB_PTR_OFFSET (+0x270).
    Commands_BeginRemoteReplayScope();
    TEST_CHECK(Commands_IsApplyingRemote());
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(g_mockExeBuffer + WORLD_OPEN_WINDOWS_END_RVA) ==
               *reinterpret_cast<uintptr_t*>(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA));

    TwoStates_VehicleSaleForTest(world, vehSold.data(), 2500.0f, 2500.0f);
    TEST_CHECK(wndSold[WND_SHOULD_CLOSE_OFFSET] == 1u && AreVehicleWindowCachesZero(wndSold));

    Commands_NotifyVehicleDestroyed(destAddr);
    TEST_CHECK(wndDest[WND_SHOULD_CLOSE_OFFSET] == 1u && AreVehicleWindowCachesZero(wndDest));
    TEST_CHECK(wndLineSubCollide[WND_SHOULD_CLOSE_OFFSET] == 0u);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(wndLineSubCollide.data() + WND_SUB_PTR_OFFSET) == destAddr);

    Commands_NotifyLineDestroyed(lineDelAddr);
    TEST_CHECK(wndLineDel[WND_SHOULD_CLOSE_OFFSET] == 1u);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(wndLineDel.data() + WND_SUB_PTR_OFFSET) == subAddr);
    Commands_EndRemoteReplayScope();

    // 2. RestoreRemoteReplaySnapshot() automatic live-vector sweep WITHOUT explicit Commands_Notify* calls.
    std::vector<BYTE> otherVeh(VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> destroyedVeh(VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> otherLine(0x290u, 0u);
    std::vector<BYTE> deletedLine(0x290u, 0u);
    std::vector<BYTE*> liveVehVec = { otherVeh.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_VEHICLES_BEGIN_RVA, liveVehVec);

    std::vector<BYTE*> liveExpLines = { otherLine.data() };
    std::vector<BYTE> linesMgr(0x40u, 0u);
    WriteMockVectorHeader(linesMgr.data() + LINES_MGR_EXPLICIT_BEGIN_OFF, liveExpLines);
    *reinterpret_cast<BYTE**>(world + WORLD_LINES_OFFSET) = linesMgr.data();

    std::vector<BYTE> wndDeadVeh, wndLiveVeh, wndDeadLine, wndLiveLine;
    InitMockInspectorWindow(wndDeadVeh, 0, 1, reinterpret_cast<uintptr_t>(destroyedVeh.data()),
                            reinterpret_cast<uintptr_t>(destroyedVeh.data()), 0x55550000ULL);
    InitMockInspectorWindow(wndLiveVeh, 0, 1, reinterpret_cast<uintptr_t>(otherVeh.data()), 0u, 0x66660000ULL);
    InitMockInspectorWindow(wndDeadLine, 0, 8, reinterpret_cast<uintptr_t>(deletedLine.data()), subAddr, 0u);
    InitMockInspectorWindow(wndLiveLine, 0, 8, reinterpret_cast<uintptr_t>(otherLine.data()), subAddr, 0u);

    std::vector<BYTE*> sweepWins = { wndDeadVeh.data(), wndLiveVeh.data(), wndDeadLine.data(), wndLiveLine.data() };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA, sweepWins);

    Commands_BeginRemoteReplayScope();
    Commands_EndRemoteReplayScope();

    TEST_CHECK(wndDeadVeh[WND_SHOULD_CLOSE_OFFSET] == 1u && AreVehicleWindowCachesZero(wndDeadVeh));
    TEST_CHECK(wndDeadLine[WND_SHOULD_CLOSE_OFFSET] == 1u);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(wndDeadLine.data() + WND_SUB_PTR_OFFSET) == subAddr);
    TEST_CHECK(wndLiveVeh[WND_SHOULD_CLOSE_OFFSET] == 0u);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(wndLiveVeh.data() + WND_CACHE_PTR0_OFFSET) == 0x66660000ULL);
    TEST_CHECK(wndLiveLine[WND_SHOULD_CLOSE_OFFSET] == 0u);

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_ZombieOpenWindowSanitizer0x3383C7()
{
    ResetMockWorldMemory();
    std::vector<BYTE> liveVeh(VEHICLE_STRUCT_BYTES, 0u);
    const uintptr_t liveVehAddr = reinterpret_cast<uintptr_t>(liveVeh.data());

    std::vector<BYTE> wndZombieVeh, wndZombieLine, wndZombieBld, wndGlobalList, wndModalDlg, wndLiveVeh;
    std::vector<BYTE*> wins;
    auto populateSixWindows = [&]() {
        InitMockInspectorWindow(wndZombieVeh, 0, 1, 0u, 0x12340000ULL, 0x77770000ULL);
        InitMockInspectorWindow(wndZombieLine, 0, 8, 0u);
        InitMockInspectorWindow(wndZombieBld, 0, 0, 0u);
        InitMockInspectorWindow(wndGlobalList, 0, 6, 0u);
        InitMockInspectorWindow(wndModalDlg, 12, 0, 0u);
        InitMockInspectorWindow(wndLiveVeh, 0, 1, liveVehAddr, 0u, 0x88880000ULL);
        wins = {
            wndZombieVeh.data(), wndZombieLine.data(), wndZombieBld.data(),
            wndGlobalList.data(), wndModalDlg.data(), wndLiveVeh.data()
        };
        WriteMockVectorHeader(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA, wins);
    };

    populateSixWindows();

    // 1. Direct SimPatches_SanitizeZombieOpenWindows closes (a),(b),(c) + zeroes (a) caches, preserving (d),(e),(f).
    TEST_CHECK(SimPatches_SanitizeZombieOpenWindows(g_mockExeBuffer) == 3u);
    TEST_CHECK(wndZombieVeh[WND_SHOULD_CLOSE_OFFSET] == 1u && AreVehicleWindowCachesZero(wndZombieVeh));
    TEST_CHECK(wndZombieLine[WND_SHOULD_CLOSE_OFFSET] == 1u);
    TEST_CHECK(wndZombieBld[WND_SHOULD_CLOSE_OFFSET] == 1u);
    TEST_CHECK(wndGlobalList[WND_SHOULD_CLOSE_OFFSET] == 0u);
    TEST_CHECK(wndModalDlg[WND_SHOULD_CLOSE_OFFSET] == 0u);
    TEST_CHECK(wndLiveVeh[WND_SHOULD_CLOSE_OFFSET] == 0u);
    TEST_CHECK(*reinterpret_cast<uintptr_t*>(wndLiveVeh.data() + WND_CACHE_PTR0_OFFSET) == 0x88880000ULL);

    // 2. SimPatches_NormalizeWorldAfterLoad invokes the same zombie open-window sanitizer before first UI frame.
    populateSixWindows();
    SimPatches_NormalizeWorldAfterLoad(g_mockExeBuffer);
    TEST_CHECK(wndZombieVeh[WND_SHOULD_CLOSE_OFFSET] == 1u && AreVehicleWindowCachesZero(wndZombieVeh));
    TEST_CHECK(wndZombieLine[WND_SHOULD_CLOSE_OFFSET] == 1u);
    TEST_CHECK(wndZombieBld[WND_SHOULD_CLOSE_OFFSET] == 1u);
    TEST_CHECK(wndGlobalList[WND_SHOULD_CLOSE_OFFSET] == 0u);
    TEST_CHECK(wndModalDlg[WND_SHOULD_CLOSE_OFFSET] == 0u);
    TEST_CHECK(wndLiveVeh[WND_SHOULD_CLOSE_OFFSET] == 0u);

    ResetMockWorldMemory();
    return true;
}

} // namespace

bool Test_V1829_Mode0CitizenShiftAndBuildModeSync()
{
    printf("    [V1829-1: Mode=0 vs Mode=1 Post-Load BuildMode / AutoPopulate / AutoSearch Parity] ...\n");
    fflush(stdout);
    if (!SubTest_V1829_PostLoadClientWorldSettingsMode0VsMode1()) return false;

    printf("    [V1829-2: Citizen +0x670 Deterministic Shift Speed, VisualMesh PrivateRng & Resync Heal] ...\n");
    fflush(stdout);
    if (!SubTest_V1829_CitizenShiftMulDeterminismAndVisualIsolation()) return false;

    printf("    [V1829-3: Transient REPUBLICMP_AUTO_PACK_MODE In-Memory Override] ...\n");
    fflush(stdout);
    if (!SubTest_V1829_TransientEnvPackModeOverride()) return false;

    printf("    [V1829-4: C3D_FOREST Sim-Thread Reallocation Rebase for +0xD30/+0xD48/+0x1F8] ...\n");
    fflush(stdout);
    if (!SubTest_V1829_ForestPtrCacheRebaseOnSimThreadRealloc()) return false;

    printf("    [V1829-5: CargoSettings KIND_STOP Preserves +0x190 GoThere/Node Pointer] ...\n");
    fflush(stdout);
    if (!SubTest_V1829_CargoStopPreservesRecordNodePtr()) return false;

    printf("    [TrainSync-1: SEG_SITE_VIS_PATCH_RVA (0x1562A3) & WORLD_CONSTRUCTIONS_OFFSET Vis Reset] ...\n");
    fflush(stdout);
    if (!SubTest_SegmentSiteVisPatchAndConstructionVisNormalization()) return false;

    printf("    [TrainSync-2: Vehicle Window 3 Inline Patch Sites (0x8192CA/0x81979B/0x8197CB) & Atomic Guard] ...\n");
    fflush(stdout);
    if (!SubTest_VehicleInlinePatchSitesAndJumpTargets()) return false;

    printf("    [TrainSync-3: Train/Tram Manual Stop (+0x5DF) & Ignore Red (+0x5E0) Capture + Idempotent Replay] ...\n");
    fflush(stdout);
    if (!SubTest_TrainManualStopAndIgnoreRedCaptureReplay()) return false;

    printf("    [TrainSync-4: Reverse/Turn (+0xD7F/+0x1A38), Station/CO Error Popup & TwoStates Ownership] ...\n");
    fflush(stdout);
    if (!SubTest_VehicleReverseTurnAndTwoStatesOwnership()) return false;

    printf("    [TrainSync-5: Open-Window Vehicle/Line Destruction & RestoreRemoteReplaySnapshot Sweep] ...\n");
    fflush(stdout);
    if (!SubTest_OpenWindowVehicleLineDestructionAndReplaySweep()) return false;

    printf("    [TrainSync-6: Zombie Open-Window Sanitizer (LoadWindow 0x859D9B -> 0x3383C7 Crash Guard)] ...\n");
    fflush(stdout);
    if (!SubTest_ZombieOpenWindowSanitizer0x3383C7()) return false;

    return true;
}

bool Test_V1833_ShutdownPresentAndVehBypass()
{
    printf("    [V1833-Shutdown: WM_DESTROY PresentHook Bypass & External LdrShutdown VEH Guard] ...\n");
    fflush(stdout);

    // 1) PresentHook shutdown latch state transitions
    PresentHook_ResetShutdownForTest();
    TEST_CHECK(!PresentHook_IsProcessShuttingDown());
    PresentHook_BeginProcessShutdown();
    TEST_CHECK(PresentHook_IsProcessShuttingDown());
    PresentHook_ResetShutdownForTest();
    TEST_CHECK(!PresentHook_IsProcessShuttingDown());

    // 2) Pure predicate & self-module address classification
    TEST_CHECK(!DiagLog_ShouldIgnoreShutdownException(false, false));
    TEST_CHECK(!DiagLog_ShouldIgnoreShutdownException(false, true));
    TEST_CHECK(DiagLog_ShouldIgnoreShutdownException(true, false));
    TEST_CHECK(!DiagLog_ShouldIgnoreShutdownException(true, true));
    TEST_CHECK(DiagLog_IsAddressInSelfModule(reinterpret_cast<const void*>(&DiagLog_BeginProcessShutdown)));

    HMODULE hKernel = GetModuleHandleA("kernel32.dll");
    void* extAddr = hKernel ? reinterpret_cast<void*>(GetProcAddress(hKernel, "GetTickCount64")) : nullptr;
    TEST_CHECK(extAddr != nullptr);
    TEST_CHECK(!DiagLog_IsAddressInSelfModule(extAddr));

    // 3) After DiagLog_BeginProcessShutdown(), external module faults are ignored cleanly
    //    while self-module faults STILL log via VEH!
    std::filesystem::path root = std::filesystem::path(g_mockBaseDir) / "v1833_shutdown_guard";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    std::filesystem::path diagPath = root / "RepublicMP_Diagnostics.log";

    DiagLog_ResetCrashHandlersForTest();
    TEST_CHECK(!DiagLog_IsProcessShuttingDown());
    TEST_CHECK(DiagLog_OpenTestFileForTest(diagPath.string().c_str()));

    DiagCrashTestState st = {};
    DiagLog_SetCrashTestSinkForTest(&DiagTest_CrashSink, &st);

    DiagLog_BeginProcessShutdown();
    TEST_CHECK(DiagLog_IsProcessShuttingDown());

    EXCEPTION_RECORD recExt = {};
    CONTEXT ctxExt = {};
    EXCEPTION_POINTERS epExt = MakeSyntheticEp(recExt, ctxExt, EXCEPTION_ACCESS_VIOLATION,
                                               reinterpret_cast<uintptr_t>(extAddr));
    TEST_CHECK(DiagLog_InvokeVehForTest(&epExt) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(DiagLog_GetVehLogCountForTest() == 0);
    TEST_CHECK(st.vehLogs == 0);
    TEST_CHECK(DiagLog_GetFatalCrashLoggedForTest() == 0);

    EXCEPTION_RECORD recSelf = {};
    CONTEXT ctxSelf = {};
    EXCEPTION_POINTERS epSelf = MakeSyntheticEp(recSelf, ctxSelf, EXCEPTION_ACCESS_VIOLATION,
                                                reinterpret_cast<uintptr_t>(&DiagLog_BeginProcessShutdown));
    TEST_CHECK(DiagLog_InvokeVehForTest(&epSelf) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(DiagLog_GetVehLogCountForTest() == 1);
    TEST_CHECK(st.vehLogs == 1);

    DiagLog_CloseTestFileForTest();
    std::vector<unsigned char> tailBytes;
    DiagLog_ReadFileTail(diagPath.string().c_str(), 16384u, tailBytes);
    std::string diagText(reinterpret_cast<const char*>(tailBytes.data()), tailBytes.size());
    TEST_CHECK(diagText.find("=== RepublicMP Diagnostics Shutting Down ===") != std::string::npos);

    // 4) M-A1: ImGuiHook_RunExitTeardownForTest InitOnceExecuteOnce one-shot, Loader-Lock fast bailout,
    //    DiagLog_OnProcessDetach(true) UEF chain preservation, and LanDiscovery thread teardown safety
    volatile LONG teardownGate = 0;
    TEST_CHECK(!DiagLog_TryClaimPreExitTeardown(nullptr));
    TEST_CHECK(DiagLog_TryClaimPreExitTeardown(&teardownGate));
    TEST_CHECK(!DiagLog_TryClaimPreExitTeardown(&teardownGate));

    DiagLog_ResetCrashStateForTest();
    DiagLog_ResetCrashHandlersForTest();
    ImGuiHook_ResetExitTeardownForTest();
    TEST_CHECK(!DiagLog_IsProcessShuttingDown());
    TEST_CHECK(!DiagLog_IsLoaderLockHeldByCurrentThread());

    bool exec1 = false;
    bool exec2 = true;
    TEST_CHECK(ImGuiHook_RunExitTeardownForTest("crt_exit", &exec1));
    TEST_CHECK(exec1 && DiagLog_IsProcessShuttingDown());
    TEST_CHECK(ImGuiHook_RunExitTeardownForTest("WM_DESTROY", &exec2));
    TEST_CHECK(!exec2 && DiagLog_IsProcessShuttingDown());

    // Under simulated LdrShutdownProcess (g_inProcessDetach == 1), Loader-Lock guard fast-bails without running once-body
    DiagLog_ResetCrashStateForTest();
    ImGuiHook_ResetExitTeardownForTest();
    TEST_CHECK(!DiagLog_IsLoaderLockHeldByCurrentThread());
    DiagLog_OnProcessDetach(false);
    TEST_CHECK(DiagLog_IsProcessShuttingDown());
    TEST_CHECK(DiagLog_IsLoaderLockHeldByCurrentThread());
    bool execLocked = true;
    TEST_CHECK(!ImGuiHook_RunExitTeardownForTest("under_loader_lock", &execLocked));
    TEST_CHECK(!execLocked);

    // DiagLog_OnProcessDetach(true) clears g_inProcessDetach and preserves any later-chained UEF
    static auto DummyChainedUef = +[](PEXCEPTION_POINTERS) -> LONG { return EXCEPTION_CONTINUE_SEARCH; };
    LPTOP_LEVEL_EXCEPTION_FILTER savedSysUef = SetUnhandledExceptionFilter(DummyChainedUef);
    DiagLog_OnProcessDetach(true);
    TEST_CHECK(!DiagLog_IsLoaderLockHeldByCurrentThread());
    LPTOP_LEVEL_EXCEPTION_FILTER afterDetachUef = SetUnhandledExceptionFilter(savedSysUef);
    TEST_CHECK(afterDetachUef == DummyChainedUef);

    // LanDiscovery clean scan start/stop cycle via StopManagedThread (no deadlock on concurrent worker stop)
    LanDiscovery_SetLoopbackOnlyForTest(true);
    LanDiscovery_Init();
    LanDiscovery_StartScan();
    std::thread concurrentStopper([]() { LanDiscovery_StopScan(); });
    concurrentStopper.join();
    LanDiscovery_Shutdown();
    LanDiscovery_Init();

    DiagLog_ResetCrashStateForTest();
    DiagLog_ResetCrashHandlersForTest();
    ImGuiHook_ResetExitTeardownForTest();
    TEST_CHECK(!DiagLog_IsProcessShuttingDown());
    TEST_CHECK(!DiagLog_IsLoaderLockHeldByCurrentThread());
    std::filesystem::remove_all(root, ec);
    return true;
}

// ---------------------------------------------------------------------------
// Test V1839: Player Bugs #1-#3 & Telemetry Crash Guards (P1..P5)
// ---------------------------------------------------------------------------

static bool WriteBinaryFileBytes(const std::filesystem::path& path, const void* data, size_t size)
{
    FILE* f = nullptr;
    if (fopen_s(&f, path.string().c_str(), "wb") != 0 || !f) return false;
    const bool ok = (size == 0u) || (fwrite(data, 1u, size, f) == size);
    fclose(f);
    return ok;
}

static bool BackdateFileWriteTimeSeconds(const std::filesystem::path& path, uint64_t secondsAgo)
{
    HANDLE h = CreateFileA(path.string().c_str(), FILE_WRITE_ATTRIBUTES | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    FILETIME ft = {};
    const bool got = (GetFileTime(h, nullptr, nullptr, &ft) != FALSE);
    bool setOk = false;
    if (got) {
        ULARGE_INTEGER uli = {};
        uli.LowPart = ft.dwLowDateTime;
        uli.HighPart = ft.dwHighDateTime;
        const uint64_t delta = secondsAgo * 10000000ULL;
        uli.QuadPart = (uli.QuadPart > delta) ? (uli.QuadPart - delta) : 1ULL;
        ft.dwLowDateTime = uli.LowPart;
        ft.dwHighDateTime = uli.HighPart;
        setOk = (SetFileTime(h, nullptr, nullptr, &ft) != FALSE);
    }
    CloseHandle(h);
    return setOk;
}

static bool SubTest_V1839_Bug1_CoveredMckJointBboxAndCurrency()
{
    ResetMockWorldMemory();

    // 1. Purchase_FormatWindowCurrency: kind 1 = USD/dollars, kind 2 = RUB/rubles
    double amt = 0.0;
    TEST_CHECK(strcmp(Purchase_FormatWindowCurrency(1u, 5000.0, 1234.5, &amt), "USD") == 0);
    TEST_CHECK_NEAR(amt, 1234.5, 1e-6);
    TEST_CHECK(strcmp(Purchase_FormatWindowCurrency(2u, 9876.25, 400.0, &amt), "RUB") == 0);
    TEST_CHECK_NEAR(amt, 9876.25, 1e-6);

    // 2. Synthetic 48B clean & 49B CRLF-corrupted bbox.bin decoding
    //    Craft float[12] where joint bbox minZ = -6.2551308f, maxZ = +6.2551308f, and inject
    //    a 0x0A byte in raw48 then insert a spurious 0x0D right before it to simulate CRLF corruption.
    float rawFloats[12] = {
        -1.2f, 0.0f, -4.0f, 1.2f, 3.0f, 4.0f,
        -1.276f, -0.022f, -6.2551308f, 1.276f, 4.030f, 6.2551308f
    };
    BYTE clean48[48] = {};
    memcpy(clean48, rawFloats, sizeof(clean48));
    // Pick a byte inside float[0] (main bbox, not joint bbox) to hold 0x0A so injecting 0x0D before it shifts bytes 4..47
    clean48[2] = 0x0Au;
    BYTE crlf49[49] = {};
    crlf49[0] = clean48[0];
    crlf49[1] = clean48[1];
    crlf49[2] = 0x0Du;
    memcpy(crlf49 + 3, clean48 + 2, 46u);

    float len = 0.0f, frontZ = 0.0f, backZ = 0.0f;
    TEST_CHECK(Purchase_TryRepairJointBboxBuffer(clean48, sizeof(clean48), 2.76f, &len, &frontZ, &backZ));
    TEST_CHECK_NEAR(len, 12.5103f, 1e-3f);
    TEST_CHECK_NEAR(frontZ, 9.0151f, 1e-3f);
    TEST_CHECK_NEAR(backZ, 6.2551f, 1e-3f);

    len = frontZ = backZ = 0.0f;
    TEST_CHECK(Purchase_TryRepairJointBboxBuffer(crlf49, sizeof(crlf49), 2.76f, &len, &frontZ, &backZ));
    TEST_CHECK_NEAR(len, 12.5103f, 1e-3f);
    TEST_CHECK_NEAR(frontZ, 9.0151f, 1e-3f);
    TEST_CHECK_NEAR(backZ, 6.2551f, 1e-3f);

    // Reject wrong sizes and null pointers
    TEST_CHECK(!Purchase_TryRepairJointBboxBuffer(crlf49, 47u, 2.76f, &len, &frontZ, &backZ));
    TEST_CHECK(!Purchase_TryRepairJointBboxBuffer(crlf49, 50u, 2.76f, &len, &frontZ, &backZ));
    TEST_CHECK(!Purchase_TryRepairJointBboxBuffer(nullptr, 49u, 2.76f, &len, &frontZ, &backZ));

    // 3. Purchase_SanitizeVehicleTypeJointBboxesForDir against synthetic game dir (idempotent on 2nd call)
    std::error_code ec;
    const std::filesystem::path tmpRoot = std::filesystem::path(g_mockBaseDir) / "v39_bug1_game";
    const std::filesystem::path vehDir = tmpRoot / "media_soviet" / "vehicles" / "covered_mck";
    std::filesystem::create_directories(vehDir, ec);
    TEST_CHECK(WriteBinaryFileBytes(vehDir / "bbox.bin", crlf49, sizeof(crlf49)));

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> vtypes(WORLD_VEHICLE_TYPE_STRIDE, 0u);
    BYTE* vt = vtypes.data();
    strcpy_s(reinterpret_cast<char*>(vt + VEH_TYPE_PATH_OFFSET), 64, "vehicles/covered_mck");
    strcpy_s(reinterpret_cast<char*>(vt + VEH_TYPE_JOINT_MESH_PATH_OFFSET), 64, "vehicles/covered_mck/joint.nmf");
    *reinterpret_cast<float*>(vt + VEH_TYPE_JOINT_OFFSET_Z_OFFSET) = 2.76f;
    *reinterpret_cast<float*>(vt + VEH_TYPE_JOINT_LENGTH_OFFSET) = -3.4e38f;
    *reinterpret_cast<BYTE**>(world + WORLD_VEHICLE_TYPES_OFFSET) = vtypes.data();
    *reinterpret_cast<BYTE**>(world + WORLD_VEHICLE_TYPES_OFFSET + 8u) = vtypes.data() + vtypes.size();

    TEST_CHECK(Purchase_SanitizeVehicleTypeJointBboxesForDir(g_mockExeBuffer, tmpRoot.string().c_str()) == 1);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(vt + VEH_TYPE_JOINT_LENGTH_OFFSET), 12.5103f, 1e-3f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(vt + VEH_TYPE_JOINT_FRONT_Z_OFFSET), 9.0151f, 1e-3f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(vt + VEH_TYPE_JOINT_BACK_Z_OFFSET), 6.2551f, 1e-3f);
    // Idempotent second call repairs 0 entries
    TEST_CHECK(Purchase_SanitizeVehicleTypeJointBboxesForDir(g_mockExeBuffer, tmpRoot.string().c_str()) == 0);

    // 4. Real game file verification when Steam install is present
    const std::filesystem::path steamGameDir = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\SovietRepublic";
    const std::filesystem::path realBbox = steamGameDir / "media_soviet" / "vehicles" / "covered_mck" / "bbox.bin";
    if (std::filesystem::exists(realBbox, ec)) {
        FILE* rf = nullptr;
        TEST_CHECK(fopen_s(&rf, realBbox.string().c_str(), "rb") == 0 && rf != nullptr);
        BYTE realBytes[64] = {};
        const size_t nRead = fread(realBytes, 1u, sizeof(realBytes), rf);
        fclose(rf);
        TEST_CHECK(nRead == 49u);

        float rLen = 0.0f, rFront = 0.0f, rBack = 0.0f;
        TEST_CHECK(Purchase_TryRepairJointBboxBuffer(realBytes, nRead, 2.76f, &rLen, &rFront, &rBack));
        TEST_CHECK_NEAR(rLen, 12.5103f, 1e-3f);
        TEST_CHECK_NEAR(rFront, 9.0151f, 1e-3f);
        TEST_CHECK_NEAR(rBack, 6.2551f, 1e-3f);

        *reinterpret_cast<float*>(vt + VEH_TYPE_JOINT_LENGTH_OFFSET) = 0.0f;
        *reinterpret_cast<float*>(vt + VEH_TYPE_JOINT_FRONT_Z_OFFSET) = 0.0f;
        *reinterpret_cast<float*>(vt + VEH_TYPE_JOINT_BACK_Z_OFFSET) = 0.0f;
        TEST_CHECK(Purchase_SanitizeVehicleTypeJointBboxesForDir(g_mockExeBuffer, steamGameDir.string().c_str()) == 1);
        TEST_CHECK_NEAR(*reinterpret_cast<const float*>(vt + VEH_TYPE_JOINT_LENGTH_OFFSET), 12.5103f, 1e-3f);
        TEST_CHECK_NEAR(*reinterpret_cast<const float*>(vt + VEH_TYPE_JOINT_FRONT_Z_OFFSET), 9.0151f, 1e-3f);
        TEST_CHECK_NEAR(*reinterpret_cast<const float*>(vt + VEH_TYPE_JOINT_BACK_Z_OFFSET), 6.2551f, 1e-3f);
    }

    std::filesystem::remove_all(tmpRoot, ec);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1839_Bug2_EarlyStartYearPreMadeVsSave()
{
    ResetMockWorldMemory();
    std::error_code ec;
    const std::filesystem::path preMadeDir = std::filesystem::path(g_mockBaseDir) / "v39_premade";
    const std::filesystem::path savedDir   = std::filesystem::path(g_mockBaseDir) / "v39_saved";
    std::filesystem::create_directories(preMadeDir, ec);
    std::filesystem::create_directories(savedDir, ec);
    const BYTE dummyHdr[16] = { 1, 2, 3, 4 };
    TEST_CHECK(WriteBinaryFileBytes(preMadeDir / "headerE.bin", dummyHdr, sizeof(dummyHdr)));
    TEST_CHECK(WriteBinaryFileBytes(savedDir / "headerE.bin", dummyHdr, sizeof(dummyHdr)));
    TEST_CHECK(WriteBinaryFileBytes(savedDir / "header.bin", dummyHdr, sizeof(dummyHdr)));

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    int32_t* modePtr = reinterpret_cast<int32_t*>(world + 0xD98u);
    char* saveNameField = reinterpret_cast<char*>(world + SAVE_NAME_FIELD_OFFSET);

    const std::string preMadeStr = preMadeDir.string();
    const std::string savedStr = savedDir.string();
    TEST_CHECK(preMadeStr.size() < 120u && savedStr.size() < 120u);

    // 1. Pre-made New Game map (headerE.bin ONLY, no header.bin): preserve 3..6 & 1955!
    g_mockExeBuffer[TERRAIN_FLAG_DAT_RVA] = 0u;
    strcpy_s(saveNameField, 128, preMadeStr.c_str());
    TEST_CHECK(!ModSync_IsLoadingExistingSavedGame(g_mockExeBuffer));
    for (int32_t earlyMode : { 3, 4, 5, 6, 1955 }) {
        *modePtr = earlyMode;
        TEST_CHECK(!ModSync_SanitizeEarlyStartYearOnSaveLoad(g_mockExeBuffer));
        TEST_CHECK(*modePtr == earlyMode);
    }

    // 2. Existing saved game (header.bin present): sanitize 3..6 & 1955 -> 1!
    strcpy_s(saveNameField, 128, savedStr.c_str());
    TEST_CHECK(ModSync_IsLoadingExistingSavedGame(g_mockExeBuffer));
    for (int32_t earlyMode : { 3, 4, 5, 6, 1955 }) {
        *modePtr = earlyMode;
        TEST_CHECK(ModSync_SanitizeEarlyStartYearOnSaveLoad(g_mockExeBuffer));
        TEST_CHECK(*modePtr == 1);
        TEST_CHECK(!ModSync_SanitizeEarlyStartYearOnSaveLoad(g_mockExeBuffer));
    }

    // 3. Procedural New Game (TERRAIN_FLAG_DAT_RVA != 0): always preserve even if stale folder name has header.bin
    g_mockExeBuffer[TERRAIN_FLAG_DAT_RVA] = 1u;
    *modePtr = 6;
    TEST_CHECK(!ModSync_IsLoadingExistingSavedGame(g_mockExeBuffer));
    TEST_CHECK(!ModSync_SanitizeEarlyStartYearOnSaveLoad(g_mockExeBuffer));
    TEST_CHECK(*modePtr == 6);

    // 4. Legacy empty-folder mock behavior on g_mockExeBuffer (!IsRealProcessExeImage): returns true
    g_mockExeBuffer[TERRAIN_FLAG_DAT_RVA] = 0u;
    saveNameField[0] = '\0';
    *reinterpret_cast<char*>(g_mockExeBuffer + SAVE_NAME_DAT_RVA) = '\0';
    TEST_CHECK(ModSync_IsLoadingExistingSavedGame(g_mockExeBuffer));
    *modePtr = 4;
    TEST_CHECK(ModSync_SanitizeEarlyStartYearOnSaveLoad(g_mockExeBuffer));
    TEST_CHECK(*modePtr == 1);

    std::filesystem::remove_all(preMadeDir, ec);
    std::filesystem::remove_all(savedDir, ec);
    ResetMockWorldMemory();
    return true;
}

static struct V1839QueryFastPathSpy {
    int calls;
    __int64 lastA10;
    ptrdiff_t lastShortlistCount;
} g_v1839QuerySpy = {};

static bool MockV1839_QueryOrig(__int64 network, __int64, float, float,
                                __int64, __int64, __int64, __int64, __int64, __int64 a10,
                                __int64, __int64, __int64, __int64, __int64, __int64,
                                __int64, __int64, __int64, __int64)
{
    ++g_v1839QuerySpy.calls;
    g_v1839QuerySpy.lastA10 = a10;
    const __int64* sb = *reinterpret_cast<const __int64* const*>(network + NET_SHORTLIST_BEGIN_OFFSET);
    const __int64* se = *reinterpret_cast<const __int64* const*>(network + NET_SHORTLIST_END_OFFSET);
    g_v1839QuerySpy.lastShortlistCount = (sb && se && se >= sb) ? (se - sb) : -1;
    return true;
}

static void MockV1839_ShortlistOrig(__int64, float*, float*, float) {}

static bool SubTest_V1839_Bug3_PlacementShortlistFastPath()
{
    ResetMockWorldMemory();
    PlacementCollision_Bind(&g_mockHost);
    PlacementCollision_ResetShortlistFastPathStatsForTest();

    std::vector<BYTE> segBuf(0x340u, 0u);
    *reinterpret_cast<float*>(segBuf.data() + 0x308u) = 100.0f; // minX
    *reinterpret_cast<float*>(segBuf.data() + 0x310u) = 100.0f; // minZ
    *reinterpret_cast<float*>(segBuf.data() + 0x314u) = 120.0f; // maxX
    *reinterpret_cast<float*>(segBuf.data() + 0x31Cu) = 120.0f; // maxZ

    __int64 wholeSegs[1] = { reinterpret_cast<__int64>(segBuf.data()) };
    __int64 shortlistPool[4] = {};
    std::vector<BYTE> netBuf(0xC00u, 0u);
    const __int64 net = reinterpret_cast<__int64>(netBuf.data());
    *reinterpret_cast<__int64**>(netBuf.data() + 0x2B0u) = wholeSegs;
    *reinterpret_cast<__int64**>(netBuf.data() + 0x2B8u) = wholeSegs + 1;
    *reinterpret_cast<__int64**>(netBuf.data() + NET_SHORTLIST_BEGIN_OFFSET) = shortlistPool;
    *reinterpret_cast<__int64**>(netBuf.data() + NET_SHORTLIST_END_OFFSET)   = shortlistPool;
    *reinterpret_cast<__int64**>(netBuf.data() + NET_SHORTLIST_END_OFFSET + 8u) = shortlistPool + 4;

    PlacementCollision_BeginScope(true);

    // 1. O(1) empty shortlist skip (sb == se): query returns false without invoking orig
    float farMin[3] = { 500.0f, 0.0f, 500.0f };
    float farMax[3] = { 520.0f, 0.0f, 520.0f };
    TEST_CHECK(PlacementCollision_TestBuildShortlistWholeNetwork(net, farMin, farMax, 10.0f, &MockV1839_ShortlistOrig));
    g_v1839QuerySpy = {};
    TEST_CHECK(!PlacementCollision_TestQueryFastPath(net, 1, &MockV1839_QueryOrig));
    TEST_CHECK(g_v1839QuerySpy.calls == 0);

    // 2. O(k) shortlist reuse (se > sb): orig runs with a10 == 1 and shortlist preserved (not wiped!)
    float hitMin[3] = { 95.0f, 0.0f, 95.0f };
    float hitMax[3] = { 125.0f, 0.0f, 125.0f };
    TEST_CHECK(PlacementCollision_TestBuildShortlistWholeNetwork(net, hitMin, hitMax, 10.0f, &MockV1839_ShortlistOrig));
    g_v1839QuerySpy = {};
    TEST_CHECK(PlacementCollision_TestQueryFastPath(net, 1, &MockV1839_QueryOrig));
    TEST_CHECK(g_v1839QuerySpy.calls == 1);
    TEST_CHECK(g_v1839QuerySpy.lastA10 == 1);
    TEST_CHECK(g_v1839QuerySpy.lastShortlistCount == 1);

    // 3. Unstamped fallback after EndScope: wipes shortlist during call, passes a10 == 0, restores shortlist after
    PlacementCollision_EndScope(true);
    g_v1839QuerySpy = {};
    TEST_CHECK(PlacementCollision_TestQueryFastPath(net, 1, &MockV1839_QueryOrig));
    TEST_CHECK(g_v1839QuerySpy.calls == 1);
    TEST_CHECK(g_v1839QuerySpy.lastA10 == 0);
    TEST_CHECK(g_v1839QuerySpy.lastShortlistCount == 0);
    const __int64* postSb = *reinterpret_cast<const __int64* const*>(netBuf.data() + NET_SHORTLIST_BEGIN_OFFSET);
    const __int64* postSe = *reinterpret_cast<const __int64* const*>(netBuf.data() + NET_SHORTLIST_END_OFFSET);
    TEST_CHECK(postSe - postSb == 1);

    unsigned long long emptySkips = 0, hits = 0, fallbacks = 0;
    PlacementCollision_GetShortlistFastPathStatsForTest(&emptySkips, &hits, &fallbacks);
    TEST_CHECK(emptySkips == 1ULL && hits == 1ULL && fallbacks == 1ULL);

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1839_CrashP2_TrafficHubPhaseClamp()
{
    // Null safe
    RouteTools_ClampTrafficHubActivePhase(nullptr);

    alignas(16) BYTE hub[0x120] = {};
    alignas(16) BYTE phaseStorage[3u * TRAFFIC_HUB_PHASE_STRIDE] = {};
    *reinterpret_cast<uintptr_t*>(hub + TRAFFIC_HUB_PHASES_BEGIN_OFF) = reinterpret_cast<uintptr_t>(phaseStorage);
    *reinterpret_cast<uintptr_t*>(hub + TRAFFIC_HUB_PHASES_END_OFF) =
        reinterpret_cast<uintptr_t>(phaseStorage + sizeof(phaseStorage));

    // In-range phase index preserved (and lights active flag +0xD2 untouched)
    hub[TRAFFIC_HUB_LIGHTS_ACTIVE_OFF] = 1u;
    *reinterpret_cast<int32_t*>(hub + TRAFFIC_HUB_CUR_PHASE_IDX_OFF) = 2;
    *reinterpret_cast<float*>(hub + TRAFFIC_HUB_PHASE_TIMER_OFF) = 7.5f;
    RouteTools_ClampTrafficHubActivePhase(hub);
    TEST_CHECK(hub[TRAFFIC_HUB_LIGHTS_ACTIVE_OFF] == 1u);
    TEST_CHECK(*reinterpret_cast<const int32_t*>(hub + TRAFFIC_HUB_CUR_PHASE_IDX_OFF) == 2);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(hub + TRAFFIC_HUB_PHASE_TIMER_OFF), 7.5f, 1e-6f);

    // Out-of-range (>= phaseCount and < 0) clamped to 0, timer reset to 0.0f
    for (int32_t badIdx : { -1, 3, 42 }) {
        *reinterpret_cast<int32_t*>(hub + TRAFFIC_HUB_CUR_PHASE_IDX_OFF) = badIdx;
        *reinterpret_cast<float*>(hub + TRAFFIC_HUB_PHASE_TIMER_OFF) = 12.25f;
        RouteTools_ClampTrafficHubActivePhase(hub);
        TEST_CHECK(hub[TRAFFIC_HUB_LIGHTS_ACTIVE_OFF] == 1u);
        TEST_CHECK(*reinterpret_cast<const int32_t*>(hub + TRAFFIC_HUB_CUR_PHASE_IDX_OFF) == 0);
        TEST_CHECK_NEAR(*reinterpret_cast<const float*>(hub + TRAFFIC_HUB_PHASE_TIMER_OFF), 0.0f, 1e-6f);
    }

    // Empty phase vector safe: must also clear [hub+0xD2] lights-active flag to avoid NULL deref at 0x240CBB
    *reinterpret_cast<uintptr_t*>(hub + TRAFFIC_HUB_PHASES_END_OFF) = reinterpret_cast<uintptr_t>(phaseStorage);
    hub[TRAFFIC_HUB_LIGHTS_ACTIVE_OFF] = 1u;
    *reinterpret_cast<int32_t*>(hub + TRAFFIC_HUB_CUR_PHASE_IDX_OFF) = 1;
    *reinterpret_cast<float*>(hub + TRAFFIC_HUB_PHASE_TIMER_OFF) = 3.0f;
    RouteTools_ClampTrafficHubActivePhase(hub);
    TEST_CHECK(hub[TRAFFIC_HUB_LIGHTS_ACTIVE_OFF] == 0u);
    TEST_CHECK(*reinterpret_cast<const int32_t*>(hub + TRAFFIC_HUB_CUR_PHASE_IDX_OFF) == 0);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(hub + TRAFFIC_HUB_PHASE_TIMER_OFF), 0.0f, 1e-6f);
    return true;
}

static bool SubTest_V1839_CrashP3_LoaderPrevStaleAndAttribution()
{
    std::error_code ec;
    const std::filesystem::path root      = std::filesystem::path(g_mockBaseDir) / "v39_p3_loader";
    const std::filesystem::path gameDir   = root / "game";
    const std::filesystem::path loaderDir = root / "loader";
    std::filesystem::create_directories(gameDir, ec);
    std::filesystem::create_directories(loaderDir, ec);

    const std::filesystem::path loaderPrev = gameDir / "tesmioloader.prev.log";
    const std::filesystem::path diagPrev   = gameDir / "RepublicMP_Diagnostics.prev.log";
    const std::filesystem::path loaderCur  = gameDir / "tesmioloader.log";

    const char* crashLoaderText = "[2026-01-01 10:00:00] === CRASH: EXCEPTION_ACCESS_VIOLATION at SOVIET64.exe+0x123456 ===\n";
    TEST_CHECK(WriteBinaryFileBytes(loaderPrev, crashLoaderText, strlen(crashLoaderText)));
    TEST_CHECK(BackdateFileWriteTimeSeconds(loaderPrev, 180ULL));

    // 1. Newer clean RepublicMP_Diagnostics.prev.log suppresses stale <GameDir> fallback tesmioloader.prev.log
    const char* cleanDiagText = "=== RepublicMP Diagnostics Starting ===\n=== RepublicMP Diagnostics Shutting Down ===\n";
    TEST_CHECK(WriteBinaryFileBytes(diagPrev, cleanDiagText, strlen(cleanDiagText)));
    TEST_CHECK(DiagLog_DetectPrevCrashFlagsForDir(gameDir.string().c_str(), loaderDir.string().c_str()) == 0u);
    std::filesystem::remove(diagPrev, ec);

    // 2. Newer clean tesmioloader.log suppresses stale tesmioloader.prev.log even when baseDir == gameDir
    const char* cleanLoaderText = "--- startup ---\n--- shutdown: clean ---\n";
    TEST_CHECK(WriteBinaryFileBytes(loaderCur, cleanLoaderText, strlen(cleanLoaderText)));
    TEST_CHECK(DiagLog_DetectPrevCrashFlagsForDir(gameDir.string().c_str(), gameDir.string().c_str()) == 0u);
    std::filesystem::remove(loaderCur, ec);

    // 3. Without newer clean log, LOADER_PREV is detected, and meta MUST NOT stamp running REPUBLICMP_VERSION / dll_crc
    const unsigned int flags = DiagLog_DetectPrevCrashFlagsForDir(gameDir.string().c_str(), gameDir.string().c_str());
    TEST_CHECK(flags == DIAG_PREV_CRASH_SOURCE_LOADER_PREV);

    CrashUploadMeta meta = {};
    strncpy_s(meta.version, REPUBLICMP_VERSION, _TRUNCATE);
    meta.dllCrc = 0xDEADBEEFu;
    CrashUpload_PopulatePrevCrashMetaForDir(gameDir.string().c_str(), gameDir.string().c_str(), flags, meta);
    TEST_CHECK(strcmp(meta.version, REPUBLICMP_VERSION) != 0);
    TEST_CHECK(strcmp(meta.version, "unknown_prev_loader") == 0);
    TEST_CHECK(meta.dllCrc == 0u);

    std::filesystem::remove_all(root, ec);
    return true;
}

static void* __fastcall MockV1839_QuadtreeNullOrig(void*, int)
{
    return nullptr;
}

alignas(16) static BYTE g_v1839ValidQuadNode[C3D_QUADTREE_NODE_STRIDE] = {};

static void* __fastcall MockV1839_QuadtreeValidOrig(void*, int)
{
    return g_v1839ValidQuadNode;
}

static bool SubTest_V1839_CrashP4_QuadtreeGetNodeDummyLeaf()
{
    C3dGuards_ResetCountersForTest();

    auto verifyDummyNode = [](void* node) -> bool {
        if (!node) return false;
        const BYTE* nb = static_cast<const BYTE*>(node);
        const BYTE* leafA = *reinterpret_cast<const BYTE* const*>(nb + 0x08u);
        const BYTE* leafB = *reinterpret_cast<const BYTE* const*>(nb + 0x18u);
        if (!leafA || !leafB) return false;
        return leafA[0x25u] == 0u && leafB[0x25u] == 0u;
    };

    // 1. Null qt -> dummy node + valid leaf (+0x25 == 0)
    TEST_CHECK(verifyDummyNode(C3dGuards_InvokeQuadtreeGetNodeForTest(nullptr, 0, &MockV1839_QuadtreeValidOrig)));
    TEST_CHECK(C3dGuards_GetQuadtreeFallbackCountForTest() == 1UL);

    // 2. Null m_nodes (+0x48)
    alignas(16) BYTE qt[0x80] = {};
    *reinterpret_cast<int32_t*>(qt + C3D_QUADTREE_NUM_NODES_OFF) = 4;
    TEST_CHECK(verifyDummyNode(C3dGuards_InvokeQuadtreeGetNodeForTest(qt, 0, &MockV1839_QuadtreeValidOrig)));
    TEST_CHECK(C3dGuards_GetQuadtreeFallbackCountForTest() == 2UL);

    // 3. Negative idx and OOB idx (>= m_numNodes)
    alignas(16) BYTE nodesBuf[4u * C3D_QUADTREE_NODE_STRIDE] = {};
    *reinterpret_cast<void**>(qt + C3D_QUADTREE_NODES_PTR_OFF) = nodesBuf;
    TEST_CHECK(verifyDummyNode(C3dGuards_InvokeQuadtreeGetNodeForTest(qt, -1, &MockV1839_QuadtreeValidOrig)));
    TEST_CHECK(verifyDummyNode(C3dGuards_InvokeQuadtreeGetNodeForTest(qt, 4, &MockV1839_QuadtreeValidOrig)));
    TEST_CHECK(C3dGuards_GetQuadtreeFallbackCountForTest() == 4UL);

    // 4. Orig returning nullptr
    TEST_CHECK(verifyDummyNode(C3dGuards_InvokeQuadtreeGetNodeForTest(qt, 1, &MockV1839_QuadtreeNullOrig)));
    TEST_CHECK(C3dGuards_GetQuadtreeFallbackCountForTest() == 5UL);

    // 5. Valid qt, valid idx, valid orig -> returns exact real node without incrementing fallback count
    void* realNode = C3dGuards_InvokeQuadtreeGetNodeForTest(qt, 1, &MockV1839_QuadtreeValidOrig);
    TEST_CHECK(realNode == g_v1839ValidQuadNode);
    TEST_CHECK(C3dGuards_GetQuadtreeFallbackCountForTest() == 5UL);
    return true;
}

static struct V1839AudioSanitizeSpy {
    int freqCalls;
    float lastFreq;
    int refreshCalls;
    float v0[3];
    float v1[3];
    float v2[3];
    float v3[3];
    float scale;
} g_v1839AudioSpy = {};

static void __fastcall MockV1839_Sound2dSetFreqOrig(BYTE*, float freq)
{
    ++g_v1839AudioSpy.freqCalls;
    g_v1839AudioSpy.lastFreq = freq;
}

static void __fastcall MockV1839_Sound3dRefreshOrig(BYTE*, const float* v0, const float* v1,
                                                    const float* v2, const float* v3, float scale)
{
    ++g_v1839AudioSpy.refreshCalls;
    memcpy(g_v1839AudioSpy.v0, v0, 12u);
    memcpy(g_v1839AudioSpy.v1, v1, 12u);
    memcpy(g_v1839AudioSpy.v2, v2, 12u);
    memcpy(g_v1839AudioSpy.v3, v3, 12u);
    g_v1839AudioSpy.scale = scale;
}

static bool SubTest_V1839_CrashP5_AudioFreqAndDopplerSanitize()
{
    C3dGuards_ResetCountersForTest();
    alignas(16) BYTE vtable[0x100] = {};
    const uintptr_t validFnAddr = reinterpret_cast<uintptr_t>(&MockV1839_Sound2dSetFreqOrig);
    memcpy(vtable + C3D_XAUDIO2_VTBL_SET_FREQ_OFF, &validFnAddr, sizeof(validFnAddr));
    memcpy(vtable + C3D_XAUDIO2_VTBL_SET_FILTER_OFF, &validFnAddr, sizeof(validFnAddr));
    memcpy(vtable + C3D_XAUDIO2_VTBL_SET_MATRIX_OFF, &validFnAddr, sizeof(validFnAddr));
    alignas(16) uintptr_t voiceObj[2] = { reinterpret_cast<uintptr_t>(vtable), 0u };
    alignas(16) BYTE emitterBuf[0x80] = {};
    alignas(16) BYTE sound2d[0x40] = {};
    alignas(16) BYTE sound3d[0xD0] = {};

    const uintptr_t voiceAddr = reinterpret_cast<uintptr_t>(voiceObj);
    const uintptr_t emitterAddr = reinterpret_cast<uintptr_t>(emitterBuf);
    memcpy(sound2d + C3D_SOUND_VOICE_PTR_OFF, &voiceAddr, sizeof(voiceAddr));
    sound2d[C3D_SOUND2D_INIT_FLAG_OFF] = 1u;

    memcpy(sound3d + C3D_SOUND_VOICE_PTR_OFF, &voiceAddr, sizeof(voiceAddr));
    memcpy(sound3d + C3D_SOUND3D_EMITTER_PTR_OFF, &emitterAddr, sizeof(emitterAddr));
    sound3d[C3D_SOUND3D_INIT_FLAG_OFF] = 1u;

    const float qNan = std::numeric_limits<float>::quiet_NaN();
    const float pInf = std::numeric_limits<float>::infinity();

    // 1. GuardSound2dSetFreq sanitizes NaN / +Inf / -Inf / <= 0 -> 1.0f, clamps extremes
    for (float badFreq : { qNan, pInf, -pInf, 0.0f, -5.0f }) {
        g_v1839AudioSpy = {};
        C3dGuards_InvokeSound2dSetFreqForTest(sound2d, badFreq, &MockV1839_Sound2dSetFreqOrig);
        TEST_CHECK(g_v1839AudioSpy.freqCalls == 1);
        TEST_CHECK_NEAR(g_v1839AudioSpy.lastFreq, 1.0f, 1e-6f);
    }
    g_v1839AudioSpy = {};
    C3dGuards_InvokeSound2dSetFreqForTest(sound2d, 5000.0f, &MockV1839_Sound2dSetFreqOrig);
    TEST_CHECK_NEAR(g_v1839AudioSpy.lastFreq, 1024.0f, 1e-4f);
    C3dGuards_InvokeSound2dSetFreqForTest(sound2d, 1e-6f, &MockV1839_Sound2dSetFreqOrig);
    TEST_CHECK_NEAR(g_v1839AudioSpy.lastFreq, 1.0f / 1024.0f, 1e-6f);

    // 2. GuardSound3dRefresh: v0=Pos, v1=OrientFront, v2=OrientTop, v3=Vel, distOrScale=pitch multiplier
    //    Sanitize NaN pos, zero/NaN OrientFront -> {0,0,1}, zero OrientTop -> {0,1,0}, supersonic |vel| <= 200, scale in [1/1024, 1024]
    const float v0Nan[3] = { qNan, 10.0f, pInf };
    const float v1ZeroFront[3] = { 0.0f, qNan, 0.0f };
    const float v2ZeroTop[3] = { 0.0f, 0.0f, 0.0f };
    const float v3Supersonic[3] = { 300.0f, 400.0f, 0.0f }; // |v| = 500 > 200

    g_v1839AudioSpy = {};
    C3dGuards_InvokeSound3dRefreshForTest(sound3d, v0Nan, v1ZeroFront, v2ZeroTop, v3Supersonic,
                                          qNan, &MockV1839_Sound3dRefreshOrig);
    TEST_CHECK(g_v1839AudioSpy.refreshCalls == 1);
    TEST_CHECK_NEAR(g_v1839AudioSpy.v0[0], 0.0f, 1e-6f);
    TEST_CHECK_NEAR(g_v1839AudioSpy.v0[1], 10.0f, 1e-6f);
    TEST_CHECK_NEAR(g_v1839AudioSpy.v0[2], 0.0f, 1e-6f);
    TEST_CHECK_NEAR(g_v1839AudioSpy.v1[0], 0.0f, 1e-6f);
    TEST_CHECK_NEAR(g_v1839AudioSpy.v1[1], 0.0f, 1e-6f);
    TEST_CHECK_NEAR(g_v1839AudioSpy.v1[2], 1.0f, 1e-6f);
    TEST_CHECK_NEAR(g_v1839AudioSpy.v2[0], 0.0f, 1e-6f);
    TEST_CHECK_NEAR(g_v1839AudioSpy.v2[1], 1.0f, 1e-6f);
    TEST_CHECK_NEAR(g_v1839AudioSpy.v2[2], 0.0f, 1e-6f);
    const float clampedSpeed = sqrtf(g_v1839AudioSpy.v3[0] * g_v1839AudioSpy.v3[0] +
                                     g_v1839AudioSpy.v3[1] * g_v1839AudioSpy.v3[1] +
                                     g_v1839AudioSpy.v3[2] * g_v1839AudioSpy.v3[2]);
    TEST_CHECK(clampedSpeed <= 200.01f && clampedSpeed >= 199.99f);
    TEST_CHECK_NEAR(g_v1839AudioSpy.scale, 1.0f, 1e-6f);

    // Collinear (OrientFront == OrientTop == {0,0,1}) -> OrientTop replaced with {0,1,0}
    const float vFrontZ[3] = { 0.0f, 0.0f, 1.0f };
    const float vUpY[3]    = { 0.0f, 1.0f, 0.0f };
    C3dGuards_InvokeSound3dRefreshForTest(sound3d, vUpY, vFrontZ, vFrontZ, vUpY, 0.0f, &MockV1839_Sound3dRefreshOrig);
    TEST_CHECK_NEAR(g_v1839AudioSpy.v1[2], 1.0f, 1e-6f);
    TEST_CHECK_NEAR(g_v1839AudioSpy.v2[1], 1.0f, 1e-6f);
    TEST_CHECK_NEAR(g_v1839AudioSpy.scale, 1.0f / 1024.0f, 1e-6f);

    // Collinear vertical (OrientFront == OrientTop == {0,1,0}) -> OrientTop falls back to {0,0,1}, scale clamped to 1024.0f
    C3dGuards_InvokeSound3dRefreshForTest(sound3d, vUpY, vUpY, vUpY, vUpY, 999999.0f, &MockV1839_Sound3dRefreshOrig);
    TEST_CHECK_NEAR(g_v1839AudioSpy.v1[1], 1.0f, 1e-6f);
    TEST_CHECK_NEAR(g_v1839AudioSpy.v2[2], 1.0f, 1e-6f);
    TEST_CHECK_NEAR(g_v1839AudioSpy.scale, 1024.0f, 1e-3f);
    return true;
}

bool Test_V1839_PlayerBugsAndCrashGuards()
{
    bool allOk = true;
    printf("    [V1839-Bug1: covered_mck 49B CRLF bbox.bin Repair & USD/RUB Window Currency] ...\n");
    if (!SubTest_V1839_Bug1_CoveredMckJointBboxAndCurrency()) allOk = false;

    printf("    [V1839-Bug2: 1920-1950 Start Year Preservation on Pre-Made Maps vs Saved Games] ...\n");
    if (!SubTest_V1839_Bug2_EarlyStartYearPreMadeVsSave()) allOk = false;

    printf("    [V1839-Bug3: PlacementCollision O(1) Empty Skip & O(k) Shortlist Fast-Path] ...\n");
    if (!SubTest_V1839_Bug3_PlacementShortlistFastPath()) allOk = false;

    printf("    [V1839-P1: AdoptSenderRange 0-pt Road Split Normalization & Degenerate Reject] ...\n");
    if (!SubTest_V1839_CrashP1_AdoptSenderRangeZeroPtSplit()) allOk = false;

    printf("    [V1839-P2: RouteTools_ClampTrafficHubActivePhase Bounds & Empty Vector] ...\n");
    if (!SubTest_V1839_CrashP2_TrafficHubPhaseClamp()) allOk = false;

    printf("    [V1839-P3: LOADER_PREV Stale Suppression & Version/CRC Non-Attribution] ...\n");
    if (!SubTest_V1839_CrashP3_LoaderPrevStaleAndAttribution()) allOk = false;

    printf("    [V1839-P4: C3D_QUADTREE::GetNode Dummy Node & Writable Leaf Fallback] ...\n");
    if (!SubTest_V1839_CrashP4_QuadtreeGetNodeDummyLeaf()) allOk = false;

    printf("    [V1839-P5: XAudio2 SetFreq NaN/Inf & Sound3D Supersonic Doppler Sanitization] ...\n");
    if (!SubTest_V1839_CrashP5_AudioFreqAndDopplerSanitize()) allOk = false;

    return allOk;
}

namespace {

struct MockV1841CreateDeviceSpy {
    int calls;
    void* lastSelf;
    int lastDeviceType;
};

static MockV1841CreateDeviceSpy g_v1841CreateDevSpy = {};

static void* MockV1841_CreateDeviceOrig(void* self, int deviceType)
{
    ++g_v1841CreateDevSpy.calls;
    g_v1841CreateDevSpy.lastSelf = self;
    g_v1841CreateDevSpy.lastDeviceType = deviceType;
    return reinterpret_cast<void*>(static_cast<uintptr_t>(0x12345678ULL));
}

static bool SubTest_V1841_SteamEmulatorAndCreateDeviceDx11()
{
    TEST_CHECK(SteamP2P_TestEmulatorNoSteamClientIdempotency());

    C3dGuards_ResetCountersForTest();
    TEST_CHECK(C3dGuards_GetCreateDeviceForcedDx11CountForTest() == 0u);

    g_v1841CreateDevSpy = {};
    void* const fakeSelf = reinterpret_cast<void*>(static_cast<uintptr_t>(0x00445566ULL));
    void* const devDx9 = C3dGuards_InvokeCreateDeviceForTest(fakeSelf, 1, &MockV1841_CreateDeviceOrig);
    TEST_CHECK(devDx9 == reinterpret_cast<void*>(static_cast<uintptr_t>(0x12345678ULL)));
    TEST_CHECK(g_v1841CreateDevSpy.calls == 1);
    TEST_CHECK(g_v1841CreateDevSpy.lastSelf == fakeSelf);
    TEST_CHECK(g_v1841CreateDevSpy.lastDeviceType == 2);
    TEST_CHECK(C3dGuards_GetCreateDeviceForcedDx11CountForTest() == 1u);

    // Already DX11 (deviceType == 2): passes through without incrementing forced counter.
    void* const devDx11 = C3dGuards_InvokeCreateDeviceForTest(fakeSelf, 2, &MockV1841_CreateDeviceOrig);
    TEST_CHECK(devDx11 == reinterpret_cast<void*>(static_cast<uintptr_t>(0x12345678ULL)));
    TEST_CHECK(g_v1841CreateDevSpy.calls == 2);
    TEST_CHECK(g_v1841CreateDevSpy.lastDeviceType == 2);
    TEST_CHECK(C3dGuards_GetCreateDeviceForcedDx11CountForTest() == 1u);

    // Other non-DX11 value (0) also forces DX11 (2) and increments counter.
    void* const devZero = C3dGuards_InvokeCreateDeviceForTest(fakeSelf, 0, &MockV1841_CreateDeviceOrig);
    TEST_CHECK(devZero == reinterpret_cast<void*>(static_cast<uintptr_t>(0x12345678ULL)));
    TEST_CHECK(g_v1841CreateDevSpy.calls == 3);
    TEST_CHECK(g_v1841CreateDevSpy.lastDeviceType == 2);
    TEST_CHECK(C3dGuards_GetCreateDeviceForcedDx11CountForTest() == 2u);
    return true;
}

static bool SubTest_V1841_DoDebounceAndMultiPeerBarrier()
{
    TEST_CHECK(CargoSettings_TestDistributionOfficeDebounceSync());
    TEST_CHECK(SaveSync_TestMultiPeerBatchBarrier());
    return true;
}

static bool SubTest_V1841_SoftSyncScheduleCargoAndV39()
{
    TEST_CHECK(VehicleSoftSync_TestScheduleIdxHeal());
    TEST_CHECK(VehicleSoftSync_TestSubThresholdCargoQuantization());
    TEST_CHECK(VehicleSoftSync_TestV39ResearchCoStopsAndContainers());
    return true;
}

static bool SubTest_V1841_PlacementCameraTimerFootpathEndPortAndBrush()
{
    ResetMockWorldMemory();
    BYTE* const world = g_mockExeBuffer + WORLD_RVA;

    // 1. Active C3D_CAMERA* (+0x80..0x88) and C3D_TIMER (0xA1EEF0, 16B) save/normalize/restore
    std::vector<BYTE> camBuf(0x100u, 0u);
    const float origActiveCam[3] = { 912.5f, 44.25f, -318.75f };
    const float origStaticEye[3] = { 12.0f, 34.0f, 56.0f };
    memcpy(camBuf.data() + C3D_CAMERA_POS_OFFSET, origActiveCam, sizeof(origActiveCam));
    *reinterpret_cast<uintptr_t*>(g_mockExeBuffer + ACTIVE_C3D_CAMERA_PTR_RVA) =
        reinterpret_cast<uintptr_t>(camBuf.data());
    memcpy(g_mockExeBuffer + CAMERA_EYE_RVA, origStaticEye, sizeof(origStaticEye));

    unsigned char origTimer[16] = {};
    for (int i = 0; i < 16; ++i) origTimer[i] = static_cast<unsigned char>(0xA0 + i);
    memcpy(g_mockExeBuffer + 0xA1EEF0u, origTimer, sizeof(origTimer));

    float duringStatic[3] = {};
    float duringActive[3] = {};
    bool hadActiveCam = false;
    unsigned char duringTimer[16] = {};
    BuildSync_TestPlacementDeterminismGuard(reinterpret_cast<uintptr_t>(g_mockExeBuffer),
                                            reinterpret_cast<__int64>(world),
                                            1500.0f, 20.0f, -800.0f,
                                            duringStatic, duringActive, &hadActiveCam, duringTimer);

    unsigned char expectedTimer[16] = {};
    BrushTools_FillFixedTimer(expectedTimer, 30.0f);
    TEST_CHECK(hadActiveCam);
    TEST_CHECK_NEAR(duringStatic[0], 1500.0f, 1e-4f);
    TEST_CHECK_NEAR(duringStatic[1], 120.0f, 1e-4f);
    TEST_CHECK_NEAR(duringStatic[2], -800.0f, 1e-4f);
    TEST_CHECK_NEAR(duringActive[0], 1500.0f, 1e-4f);
    TEST_CHECK_NEAR(duringActive[1], 120.0f, 1e-4f);
    TEST_CHECK_NEAR(duringActive[2], -800.0f, 1e-4f);
    TEST_CHECK(memcmp(duringTimer, expectedTimer, sizeof(expectedTimer)) == 0);
    // All 3 regions must be restored identically after guard exit.
    TEST_CHECK(memcmp(camBuf.data() + C3D_CAMERA_POS_OFFSET, origActiveCam, sizeof(origActiveCam)) == 0);
    TEST_CHECK(memcmp(g_mockExeBuffer + CAMERA_EYE_RVA, origStaticEye, sizeof(origStaticEye)) == 0);
    TEST_CHECK(memcmp(g_mockExeBuffer + 0xA1EEF0u, origTimer, sizeof(origTimer)) == 0);

    // 2. Footpath/network manager [mgr+0x324] (float) & [mgr+0x530] (uint8_t) save/normalize/restore
    std::vector<BYTE> mgrBuf(0x800u, 0u);
    *reinterpret_cast<float*>(mgrBuf.data() + NET_MGR_PREVIEW_ACCUM_OFFSET) = 4.25f;
    mgrBuf[NET_MGR_PREVIEW_VALID_OFFSET] = 1u;
    float duringAccum = -1.0f;
    unsigned char duringValid = 99u;
    TEST_CHECK(RoadSync_TestNormalizeFootpathManagerForAutoConn(
        reinterpret_cast<__int64>(mgrBuf.data()), &duringAccum, &duringValid));
    TEST_CHECK_NEAR(duringAccum, 0.0f, 1e-6f);
    TEST_CHECK(duringValid == 0u);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(mgrBuf.data() + NET_MGR_PREVIEW_ACCUM_OFFSET), 4.25f, 1e-6f);
    TEST_CHECK(mgrBuf[NET_MGR_PREVIEW_VALID_OFFSET] == 1u);

    // 3. RC-5: FinalizeReplayEndNodeAfterFcaf0 attaches end node when seg.endPort.valid == 1,
    //    even if snapFlags == 0 && endHoverNode == 0; leaves detached when endPort.valid == 0.
    std::vector<BYTE> dragEndNode(0x40u, 0u);
    std::vector<BYTE> committedEndNode(0x40u, 0u);
    const float portPos[3] = { 410.0f, 15.0f, -220.0f };
    memcpy(committedEndNode.data() + 4u, portPos, sizeof(portPos));
    __int64 netNodes[1] = { reinterpret_cast<__int64>(committedEndNode.data()) };
    *reinterpret_cast<__int64**>(mgrBuf.data() + 0x298u) = netNodes;
    *reinterpret_cast<__int64**>(mgrBuf.data() + 0x2A0u) = netNodes + 1;
    *reinterpret_cast<__int64*>(mgrBuf.data() + 0x430u) = reinterpret_cast<__int64>(dragEndNode.data());

    std::unique_ptr<RoadSyncSegment> seg(new RoadSyncSegment());
    seg->category = ROAD_SYNC_CATEGORY_POWER_HIGH;
    memcpy(seg->endNode, portPos, sizeof(portPos));
    seg->snapFlags = 0u;
    seg->endPort.valid = 1;
    RoadSync_TestFinalizeReplayEndNodeAfterFcaf0(reinterpret_cast<__int64>(mgrBuf.data()), *seg, 0);
    TEST_CHECK(*reinterpret_cast<const __int64*>(mgrBuf.data() + 0x740u) ==
               reinterpret_cast<__int64>(committedEndNode.data()));
    TEST_CHECK(mgrBuf[0x749u] == 1u);

    seg->endPort.valid = 0;
    RoadSync_TestFinalizeReplayEndNodeAfterFcaf0(reinterpret_cast<__int64>(mgrBuf.data()), *seg, 0);
    TEST_CHECK(*reinterpret_cast<const __int64*>(mgrBuf.data() + 0x740u) == 0);
    TEST_CHECK(mgrBuf[0x749u] == 0u);

    // 4. BrushTools_QueryForcedInputForTest(0) returns false symmetrically (no sender-only modal popup).
    TEST_CHECK(!BrushTools_QueryForcedInputForTest(0));
    return true;
}

static bool SubTest_V1841_CitSoftDiffAndDesyncSamples()
{
    ResetMockWorldMemory();
    BYTE* const world = g_mockExeBuffer + WORLD_RVA;

    // 1. ComparePeerSummaryPair: pure citSoftDiff (hashCitizens diff with equal citizen count)
    //    MUST NOT emit "healing via LS_CMD_VEHICLE_SOFT_SYNC" or request immediate SoftSync.
    LockstepNet_ResetCompareForTest();
    (void)VehicleSoftSync_ConsumeImmediateRequestedForTest();

    StateSummary hostSum = {};
    hostSum.day = 10;
    hostSum.year = 1960;
    hostSum.buildings = 5;
    hostSum.vehicles = 3;
    hostSum.citizens = 60;
    hostSum.hashCitizens = 0x1111222233334444ULL;
    hostSum.hashVehicles = 0x5555666677778888ULL;
    StateSummary peerSum = hostSum;
    peerSum.hashCitizens = 0x9999AAAABBBBCCCCULL;
    peerSum.ageTotal = hostSum.ageTotal + 0.5;

    {
        ScopedCoreLogSink sink(&V1822CoreLogSink);
        LockstepNet_CompareSummariesForTest(120ULL, hostSum, peerSum);
        TEST_CHECK(g_v1822CoreLogBuf.find("healing via LS_CMD_VEHICLE_SOFT_SYNC") == std::string::npos);
        TEST_CHECK(!VehicleSoftSync_ConsumeImmediateRequestedForTest());
    }

    // Contrast: vehLogicalDiff DOES emit "healing via LS_CMD_VEHICLE_SOFT_SYNC".
    StateSummary vehPeerSum = hostSum;
    vehPeerSum.hashVehicles = 0xDDDDCCCCBBBBAAAAULL;
    {
        ScopedCoreLogSink sink(&V1822CoreLogSink);
        LockstepNet_CompareSummariesForTest(180ULL, hostSum, vehPeerSum);
        TEST_CHECK(g_v1822CoreLogBuf.find("healing via LS_CMD_VEHICLE_SOFT_SYNC") != std::string::npos);
        (void)VehicleSoftSync_ConsumeImmediateRequestedForTest();
    }

    // 2. DESYNC_DUMP[cit_sample] emits bounded head[8] (i=0..7) and mid[8] (i=26..33) alongside tail[24].
    std::vector<BYTE> homeBld(BUILDING_STRUCT_BYTES, 0u);
    *reinterpret_cast<int*>(homeBld.data()) = 42;
    std::vector<BYTE*> bldPtrs = { homeBld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldPtrs);

    static constexpr size_t kNumCits = 60u;
    std::vector<BYTE> citsRaw(kNumCits * 0x800u, 0u);
    std::vector<BYTE*> citPtrs(kNumCits, nullptr);
    for (size_t i = 0; i < kNumCits; ++i) {
        BYTE* c = citsRaw.data() + i * 0x800u;
        citPtrs[i] = c;
        *reinterpret_cast<BYTE**>(c + CIT_HOME_BUILDING_OFFSET) = homeBld.data();
        *reinterpret_cast<float*>(c + CIT_AGE_OFFSET) = 20.0f + static_cast<float>(i) * 0.25f;
    }
    WriteMockVectorHeader(world + WORLD_CITIZENS_OFFSET, citPtrs);

    {
        ScopedCoreLogSink sink(&V1822CoreLogSink);
        StateHash_LogDesyncBreakdown("cit", 900ULL);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[cit_sample] t=900 zone=head i=0 ") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[cit_sample] t=900 zone=head i=7 ") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[cit_sample] t=900 zone=mid i=26 ") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[cit_sample] t=900 zone=mid i=33 ") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[cit] t=900 i=36 ") != std::string::npos);
    }
    return true;
}

} // namespace

extern void Determinism_RecordMoneyTickForTest(unsigned long long tick, double rub, double usd,
                                               int sites, int paid, double progress);

namespace {

static bool SubTest_V1842_ExeBldPickNullTypePatch()
{
    TEST_CHECK(RVA_EXE_BLD_PICK_LOAD_TYPE == 0x2CFE00u);
    TEST_CHECK(RVA_EXE_BLD_PICK_NULL_GUARD_PATCH == 0x2CFE07u);

    static const BYTE kOrig47[47] = {
        // 0x2CFE00: 7B anchor `mov rcx, [rbx+0x318]`
        0x48, 0x8B, 0x8B, 0x18, 0x03, 0x00, 0x00,
        // 0x2CFE07..0x2CFE2E: 40B original window
        0x8B, 0x85, 0x18, 0x02, 0x00, 0x00,
        0x39, 0x81, 0x18, 0x04, 0x00, 0x00,
        0x0F, 0x85, 0xC0, 0x02, 0x00, 0x00,
        0x4C, 0x39, 0xB3, 0xD0, 0x05, 0x00, 0x00,
        0x0F, 0x85, 0xB3, 0x02, 0x00, 0x00,
        0x48, 0x85, 0xC9,
        0x0F, 0x84, 0xAA, 0x02, 0x00, 0x00
    };
    static const BYTE kExpectedPatched47[47] = {
        // 0x2CFE00: 7B anchor preserved
        0x48, 0x8B, 0x8B, 0x18, 0x03, 0x00, 0x00,
        // 0x2CFE07..0x2CFE2E: 40B patched window
        0x48, 0x85, 0xC9,
        0x0F, 0x84, 0xC9, 0x02, 0x00, 0x00,
        0x4C, 0x39, 0xB3, 0xD0, 0x05, 0x00, 0x00,
        0x0F, 0x85, 0xBC, 0x02, 0x00, 0x00,
        0x8B, 0x85, 0x18, 0x02, 0x00, 0x00,
        0x39, 0x81, 0x18, 0x04, 0x00, 0x00,
        0x0F, 0x85, 0xAA, 0x02, 0x00, 0x00
    };

    TEST_CHECK(!C3dGuards_ApplyExeNullBldTypePickPatchForTest(nullptr));
    TEST_CHECK(!C3dGuards_IsExeNullBldTypePickPatchActive(nullptr));

    // 1. Apply patch on mock SOVIET64.exe image at 0x2CFE00..0x2CFE2E & verify displacement math to 0x2D00D9
    ResetMockWorldMemory();
    BYTE* const exeSite = g_mockExeBuffer + RVA_EXE_BLD_PICK_LOAD_TYPE;
    memcpy(exeSite, kOrig47, sizeof(kOrig47));
    TEST_CHECK(!C3dGuards_IsExeNullBldTypePickPatchActive(g_mockExeBuffer));
    TEST_CHECK(C3dGuards_ApplyExeNullBldTypePickPatchForTest(exeSite));
    TEST_CHECK(memcmp(exeSite, kExpectedPatched47, sizeof(kExpectedPatched47)) == 0);
    TEST_CHECK(C3dGuards_IsExeNullBldTypePickPatchActive(g_mockExeBuffer));

    auto readBranchTarget = [&](size_t jccOffInBuf47) -> uint32_t {
        int32_t disp = 0;
        memcpy(&disp, exeSite + jccOffInBuf47 + 2u, sizeof(disp));
        const uint32_t nextRipRva = RVA_EXE_BLD_PICK_LOAD_TYPE + static_cast<uint32_t>(jccOffInBuf47) + 6u;
        return static_cast<uint32_t>(static_cast<int64_t>(nextRipRva) + disp);
    };
    // je 0x2D00D9 at 0x2CFE0A (offset 10), jne 0x2D00D9 at 0x2CFE17 (offset 23), jne 0x2D00D9 at 0x2CFE29 (offset 41)
    TEST_CHECK(exeSite[10] == 0x0Fu && exeSite[11] == 0x84u && readBranchTarget(10u) == 0x2D00D9u);
    TEST_CHECK(exeSite[23] == 0x0Fu && exeSite[24] == 0x85u && readBranchTarget(23u) == 0x2D00D9u);
    TEST_CHECK(exeSite[41] == 0x0Fu && exeSite[42] == 0x85u && readBranchTarget(41u) == 0x2D00D9u);

    // 2. Idempotency: re-applying on already-patched 47B buffer succeeds without altering a single byte
    TEST_CHECK(C3dGuards_ApplyExeNullBldTypePickPatchForTest(exeSite));
    TEST_CHECK(memcmp(exeSite, kExpectedPatched47, sizeof(kExpectedPatched47)) == 0);

    // 3. Corrupted-anchor rejection (both unpatched and already-patched bodies) & corrupted-body rejection
    for (size_t i = 0; i < 7u; ++i) {
        BYTE badAnchor[47] = {};
        memcpy(badAnchor, kOrig47, sizeof(kOrig47));
        badAnchor[i] ^= 0xFFu;
        BYTE snapshot[47] = {};
        memcpy(snapshot, badAnchor, sizeof(badAnchor));
        TEST_CHECK(!C3dGuards_ApplyExeNullBldTypePickPatchForTest(badAnchor));
        TEST_CHECK(memcmp(badAnchor, snapshot, sizeof(snapshot)) == 0);
    }
    BYTE badBody[47] = {};
    memcpy(badBody, kOrig47, sizeof(kOrig47));
    badBody[20] ^= 0x55u;
    BYTE badBodySnap[47] = {};
    memcpy(badBodySnap, badBody, sizeof(badBody));
    TEST_CHECK(!C3dGuards_ApplyExeNullBldTypePickPatchForTest(badBody));
    TEST_CHECK(memcmp(badBody, badBodySnap, sizeof(badBodySnap)) == 0);

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1842_StateHashAirborneHeliAndForeignWorkers()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* const world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> homeBld(BUILDING_STRUCT_BYTES, 0u);
    *reinterpret_cast<int*>(homeBld.data()) = 17;
    *reinterpret_cast<float*>(homeBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    std::vector<BYTE*> bldVec = { homeBld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    // (b) Airborne helicopter (+0x1A9C != 0) ignores transient schedIdx lag, but catches cargo & landed schedIdx diffs
    std::vector<BYTE> heli(VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> cargoEntry(0x10u, 0u);
    const char* gravelName = "gravel";
    *reinterpret_cast<const char**>(cargoEntry.data()) = gravelName;
    *reinterpret_cast<float*>(cargoEntry.data() + 0x08u) = 8.5f;
    *reinterpret_cast<BYTE**>(heli.data() + VEH_CARGO_OFFSET) = cargoEntry.data();
    *reinterpret_cast<BYTE**>(heli.data() + VEH_CARGO_OFFSET + 8u) = cargoEntry.data() + 0x10u;
    *reinterpret_cast<int*>(heli.data() + VEH_ID_OFFSET) = 77;
    std::vector<BYTE*> vehVec = { heli.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehVec);

    *reinterpret_cast<int32_t*>(heli.data() + VEH_HELI_FLIGHT_STATE_OFF) = 1;
    *reinterpret_cast<int*>(heli.data() + VEH_SCHED_IDX_OFFSET) = 0;
    StateSummary sAir0 = {}, sAir1 = {}, sAirCargo = {}, sLand0 = {}, sLand1 = {};
    TEST_CHECK(StateHash_Compute(&sAir0));

    *reinterpret_cast<int32_t*>(heli.data() + VEH_HELI_FLIGHT_STATE_OFF) = 2;
    *reinterpret_cast<int*>(heli.data() + VEH_SCHED_IDX_OFFSET) = 1;
    TEST_CHECK(StateHash_Compute(&sAir1));
    TEST_CHECK(sAir0.hashVehicles == sAir1.hashVehicles);
    TEST_CHECK_NEAR(sAir0.cargoTotal, 8.5, 1e-5);

    *reinterpret_cast<float*>(cargoEntry.data() + 0x08u) = 9.25f;
    TEST_CHECK(StateHash_Compute(&sAirCargo));
    TEST_CHECK(sAirCargo.hashVehicles != sAir1.hashVehicles);
    TEST_CHECK_NEAR(sAirCargo.cargoTotal, 9.25, 1e-5);

    *reinterpret_cast<int32_t*>(heli.data() + VEH_HELI_FLIGHT_STATE_OFF) = 0;
    *reinterpret_cast<int*>(heli.data() + VEH_SCHED_IDX_OFFSET) = 0;
    TEST_CHECK(StateHash_Compute(&sLand0));
    *reinterpret_cast<int*>(heli.data() + VEH_SCHED_IDX_OFFSET) = 1;
    TEST_CHECK(StateHash_Compute(&sLand1));
    TEST_CHECK(sLand0.hashVehicles != sLand1.hashVehicles);

    // (c) Foreign border workers (+0x748 > 0, home == nullptr) excluded from out->citizens & out->hashCitizens
    std::vector<BYTE> citResident(0x800u, 0u);
    std::vector<BYTE> citHomeless(0x800u, 0u);
    std::vector<BYTE> citForeignA(0x800u, 0u);
    std::vector<BYTE> citForeignB(0x800u, 0u);
    *reinterpret_cast<BYTE**>(citResident.data() + CIT_HOME_BUILDING_OFFSET) = homeBld.data();
    *reinterpret_cast<float*>(citResident.data() + CIT_AGE_OFFSET) = 30.0f;
    *reinterpret_cast<float*>(citHomeless.data() + CIT_AGE_OFFSET) = 22.5f;
    *reinterpret_cast<int32_t*>(citForeignA.data() + CIT_FOREIGN_NATION_OFFSET) = 1;
    *reinterpret_cast<float*>(citForeignA.data() + CIT_AGE_OFFSET) = 41.0f;
    *reinterpret_cast<int32_t*>(citForeignB.data() + CIT_FOREIGN_NATION_OFFSET) = 2;
    *reinterpret_cast<float*>(citForeignB.data() + CIT_AGE_OFFSET) = 53.0f;

    std::vector<BYTE*> livingOnly = { citResident.data(), citHomeless.data() };
    WriteMockVectorHeader(world + WORLD_CITIZENS_OFFSET, livingOnly);
    StateSummary sLivingBase = {};
    TEST_CHECK(StateHash_Compute(&sLivingBase));
    TEST_CHECK(sLivingBase.citizens == 2);
    TEST_CHECK_NEAR(sLivingBase.ageTotal, 52.5, 1e-5);

    std::vector<BYTE*> withForeign = { citForeignA.data(), citResident.data(), citHomeless.data(), citForeignB.data() };
    WriteMockVectorHeader(world + WORLD_CITIZENS_OFFSET, withForeign);
    StateSummary sWithForeign = {};
    TEST_CHECK(StateHash_Compute(&sWithForeign));
    TEST_CHECK(sWithForeign.citizens == 2);
    TEST_CHECK(sWithForeign.hashCitizens == sLivingBase.hashCitizens);
    TEST_CHECK_NEAR(sWithForeign.ageTotal, sLivingBase.ageTotal, 1e-5);

    {
        ScopedCoreLogSink sink(&V1822CoreLogSink);
        StateHash_LogDesyncBreakdown("cit", 950ULL);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[cit_sum] t=950 total=4 living=2 foreign=2 homeless=1 foreignWorkers=2 tourists=0 ") != std::string::npos);
    }

    // (a) Customhouse tourists (home == nullptr, +0x71C != 0, +0x748 <= 0) excluded from StateHash and counted in tourists
    std::vector<BYTE> citTourist(0x800u, 0u);
    *reinterpret_cast<int32_t*>(citTourist.data() + CIT_INFANT_FLAG_OFFSET) = 1;
    *reinterpret_cast<float*>(citTourist.data() + CIT_AGE_OFFSET) = 27.0f;
    std::vector<BYTE*> withTourist = { citForeignA.data(), citResident.data(), citHomeless.data(), citTourist.data(), citForeignB.data() };
    WriteMockVectorHeader(world + WORLD_CITIZENS_OFFSET, withTourist);
    StateSummary sWithTourist = {};
    TEST_CHECK(StateHash_Compute(&sWithTourist));
    TEST_CHECK(sWithTourist.citizens == 2);
    TEST_CHECK(sWithTourist.hashCitizens == sLivingBase.hashCitizens);
    TEST_CHECK_NEAR(sWithTourist.ageTotal, sLivingBase.ageTotal, 1e-5);
    *reinterpret_cast<float*>(citTourist.data() + CIT_AGE_OFFSET) = 34.5f;
    StateSummary sTouristAgeMut = {};
    TEST_CHECK(StateHash_Compute(&sTouristAgeMut));
    TEST_CHECK(sTouristAgeMut.citizens == 2 && sTouristAgeMut.hashCitizens == sLivingBase.hashCitizens);
    {
        ScopedCoreLogSink sink(&V1822CoreLogSink);
        StateHash_LogDesyncBreakdown("cit", 951ULL);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[cit_sum] t=951 total=5 living=2 foreign=3 homeless=1 foreignWorkers=2 tourists=1 ") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[cit_bucket] t=951 range=0..4 living=2 foreign=3 foreignWorkers=2 tourists=1 ") != std::string::npos);
    }

    // (b) Domestic infants (home != nullptr, +0x71C != 0, +0x748 <= 0) INCLUDED in StateHash and counted in living (1-to-1)
    std::vector<BYTE> citInfant(0x800u, 0u);
    *reinterpret_cast<BYTE**>(citInfant.data() + CIT_HOME_BUILDING_OFFSET) = homeBld.data();
    *reinterpret_cast<int32_t*>(citInfant.data() + CIT_INFANT_FLAG_OFFSET) = 1;
    *reinterpret_cast<float*>(citInfant.data() + CIT_AGE_OFFSET) = 0.0f;
    std::vector<BYTE*> withInfant = {
        citForeignA.data(), citResident.data(), citHomeless.data(),
        citTourist.data(), citInfant.data(), citForeignB.data()
    };
    WriteMockVectorHeader(world + WORLD_CITIZENS_OFFSET, withInfant);
    StateSummary sWithInfant0 = {};
    TEST_CHECK(StateHash_Compute(&sWithInfant0));
    TEST_CHECK(sWithInfant0.citizens == 3);
    TEST_CHECK(sWithInfant0.hashCitizens != sLivingBase.hashCitizens);
    TEST_CHECK_NEAR(sWithInfant0.ageTotal, sLivingBase.ageTotal, 1e-5);
    {
        ScopedCoreLogSink sink(&V1822CoreLogSink);
        StateHash_LogDesyncBreakdown("cit", 952ULL);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[cit_sum] t=952 total=6 living=3 foreign=3 homeless=1 foreignWorkers=2 tourists=1 ") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("DESYNC_DUMP[cit_bucket] t=952 range=0..5 living=3 foreign=3 foreignWorkers=2 tourists=1 ") != std::string::npos);
    }

    // (c) Citizen age 0.01-year quantization: -0.0f & 1e-6f float noise invariant, +0.05f drift detected
    *reinterpret_cast<float*>(citInfant.data() + CIT_AGE_OFFSET) = -0.0f;
    StateSummary sInfantNegZero = {};
    TEST_CHECK(StateHash_Compute(&sInfantNegZero));
    TEST_CHECK(sInfantNegZero.hashCitizens == sWithInfant0.hashCitizens);

    *reinterpret_cast<float*>(citInfant.data() + CIT_AGE_OFFSET) = 1.0e-6f;
    *reinterpret_cast<float*>(citResident.data() + CIT_AGE_OFFSET) = 30.0f + 1.0e-6f;
    StateSummary sAgeNoise1e6 = {};
    TEST_CHECK(StateHash_Compute(&sAgeNoise1e6));
    TEST_CHECK(sAgeNoise1e6.hashCitizens == sWithInfant0.hashCitizens);

    *reinterpret_cast<float*>(citInfant.data() + CIT_AGE_OFFSET) = 0.05f;
    StateSummary sInfantDrift05 = {};
    TEST_CHECK(StateHash_Compute(&sInfantDrift05));
    TEST_CHECK(sInfantDrift05.hashCitizens != sWithInfant0.hashCitizens);
    TEST_CHECK_NEAR(sInfantDrift05.ageTotal, sLivingBase.ageTotal + 0.05, 1e-4);

    *reinterpret_cast<float*>(citInfant.data() + CIT_AGE_OFFSET) = 0.0f;
    *reinterpret_cast<float*>(citResident.data() + CIT_AGE_OFFSET) = 30.05f;
    StateSummary sResidentDrift05 = {};
    TEST_CHECK(StateHash_Compute(&sResidentDrift05));
    TEST_CHECK(sResidentDrift05.hashCitizens != sWithInfant0.hashCitizens);

    *reinterpret_cast<float*>(citResident.data() + CIT_AGE_OFFSET) = 30.0f;
    WriteMockVectorHeader(world + WORLD_CITIZENS_OFFSET, withForeign);

    // Living resident diff and homeless resident diff MUST still be caught
    *reinterpret_cast<float*>(citResident.data() + CIT_AGE_OFFSET) = 31.0f;
    StateSummary sResMut = {};
    TEST_CHECK(StateHash_Compute(&sResMut));
    TEST_CHECK(sResMut.hashCitizens != sWithForeign.hashCitizens);

    *reinterpret_cast<float*>(citHomeless.data() + CIT_AGE_OFFSET) = 24.0f;
    StateSummary sHomelessMut = {};
    TEST_CHECK(StateHash_Compute(&sHomelessMut));
    TEST_CHECK(sHomelessMut.hashCitizens != sResMut.hashCitizens);

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1842_MoneyTraceCap24AndBufferedSummary()
{
    auto countTickLines = [](const std::string& logBuf) -> size_t {
        size_t n = 0u;
        size_t pos = 0u;
        while ((pos = logBuf.find("MONEY_TRACE: tick ", pos)) != std::string::npos) {
            ++n;
            pos += 18u;
        }
        return n;
    };

    // 1. Wrap-around > 256 entries: ring holds 256, dump caps at 24 most-recent (<= tick) with exact deltas
    Determinism_SetMoneyTrace(true);
    for (unsigned long long t = 1ULL; t <= 300ULL; ++t) {
        Determinism_RecordMoneyTickForTest(t, 10000.0 + static_cast<double>(t) * 12.5,
                                           5000.0 - static_cast<double>(t) * 2.0, 3, 2, 1.25);
    }
    {
        ScopedCoreLogSink sink(&V1822CoreLogSink);
        Determinism_DumpMoneyTrace(295ULL);
        TEST_CHECK(g_v1822CoreLogBuf.find("MONEY_TRACE: the ticks before 295 on this PC (showing 24 of 256 buffered)") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("MONEY_TRACE: tick 272 rubles 13400.000000 (+12.500000) dollars 4456.000000 (-2.000000)") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("MONEY_TRACE: tick 295 rubles 13687.500000 (+12.500000) dollars 4410.000000 (-2.000000)") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("MONEY_TRACE: tick 271 ") == std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("MONEY_TRACE: tick 296 ") == std::string::npos);
        TEST_CHECK(countTickLines(g_v1822CoreLogBuf) == 24u);
    }

    // 2. Empty after reset (count == 0): emits nothing
    Determinism_SetMoneyTrace(true);
    {
        ScopedCoreLogSink sink(&V1822CoreLogSink);
        Determinism_DumpMoneyTrace(100ULL);
        TEST_CHECK(g_v1822CoreLogBuf.empty());
    }

    // 3. Partial ring (count < 24) & eligibleCount == 0 when target tick < earliest buffered tick
    for (unsigned long long t = 10ULL; t <= 14ULL; ++t) {
        Determinism_RecordMoneyTickForTest(t, 1000.0 + static_cast<double>(t) * 5.0,
                                           500.0 + static_cast<double>(t) * 1.0, 1, 1, 0.5);
    }
    {
        ScopedCoreLogSink sink(&V1822CoreLogSink);
        Determinism_DumpMoneyTrace(14ULL);
        TEST_CHECK(g_v1822CoreLogBuf.find("MONEY_TRACE: the ticks before 14 on this PC (showing 5 of 5 buffered)") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("MONEY_TRACE: tick 10 rubles 1050.000000 (+0.000000) dollars 510.000000 (+0.000000)") != std::string::npos);
        TEST_CHECK(g_v1822CoreLogBuf.find("MONEY_TRACE: tick 14 rubles 1070.000000 (+5.000000) dollars 514.000000 (+1.000000)") != std::string::npos);
        TEST_CHECK(countTickLines(g_v1822CoreLogBuf) == 5u);
    }
    {
        ScopedCoreLogSink sink(&V1822CoreLogSink);
        Determinism_DumpMoneyTrace(5ULL);
        TEST_CHECK(g_v1822CoreLogBuf.find("MONEY_TRACE: the ticks before 5 on this PC (showing 0 of 5 buffered)") != std::string::npos);
        TEST_CHECK(countTickLines(g_v1822CoreLogBuf) == 0u);
    }

    Determinism_SetMoneyTrace(true);
    return true;
}

} // namespace

bool Test_V1841_TelemetryFixesAndGuards()
{
    bool allOk = true;
    printf("    [V1841-1: Goldberg SteamP2P Idempotency & CreateDevice DX11 Force Guard] ...\n");
    if (!SubTest_V1841_SteamEmulatorAndCreateDeviceDx11()) allOk = false;

    printf("    [V1841-2: Distribution Office +0xFC0 Debounce Sync & Multi-Peer Step 7 Barrier] ...\n");
    if (!SubTest_V1841_DoDebounceAndMultiPeerBarrier()) allOk = false;

    printf("    [V1841-3: VehicleSoftSync Road +0x798 SchedHeal, Sub-Threshold Cargo & V39 Checks] ...\n");
    if (!SubTest_V1841_SoftSyncScheduleCargoAndV39()) allOk = false;

    printf("    [V1841-4: Active Camera/Timer Guard, Footpath +0x324/+0x530, RC-5 endPort & Brush g_forced[0]] ...\n");
    if (!SubTest_V1841_PlacementCameraTimerFootpathEndPortAndBrush()) allOk = false;

    printf("    [V1841-5: ComparePeerSummaryPair citSoftDiff & DESYNC_DUMP[cit_sample] Head/Mid Zones] ...\n");
    if (!SubTest_V1841_CitSoftDiffAndDesyncSamples()) allOk = false;

    printf("    [V1842-1: SOVIET64.exe+0x2CFE07 47B NULL bldType Pick Patch, Displacements & Idempotency] ...\n");
    if (!SubTest_V1842_ExeBldPickNullTypePatch()) allOk = false;

    printf("    [V1842-2: StateHash Airborne Helicopter schedIdx & Foreign Border Worker Exclusion] ...\n");
    if (!SubTest_V1842_StateHashAirborneHeliAndForeignWorkers()) allOk = false;

    printf("    [V1842-3: Determinism_DumpMoneyTrace 24-Entry Cap & Buffered Ring Summary] ...\n");
    if (!SubTest_V1842_MoneyTraceCap24AndBufferedSummary()) allOk = false;

    return allOk;
}
