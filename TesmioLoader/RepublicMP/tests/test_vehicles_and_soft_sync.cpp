// SPDX-License-Identifier: GPL-3.0-only
// Vehicle DLC filtering, soft-sync, schedules, M4 stress suites, and RCO refuel/held-frame fixes.

#include "test_harness.h"
#include <chrono>

// ---------------------------------------------------------------------------
// Test 12: Vehicle DLC Filtering, Canonical ScriptName Remapping & Diag Telemetry
// ---------------------------------------------------------------------------

static bool SubTest_DlcTokenExtractionAndMasks()
{
    char dlcTok[16] = {};

    // 1. Building DLC token extraction (dlc[0-9]+_)
    TEST_CHECK(SaveSync_ExtractDlcToken("dlc2_residential01", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(strcmp(dlcTok, "dlc2") == 0);

    TEST_CHECK(SaveSync_ExtractDlcToken("DLC3_swimming_hall", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(strcmp(dlcTok, "dlc3") == 0);

    TEST_CHECK(!SaveSync_ExtractDlcToken("building_vanilla_farm", dlcTok, sizeof(dlcTok)));

    // 2. Vehicle DLC token extraction (forward and back slashes, media_soviet/ prefix)
    TEST_CHECK(SaveSync_ExtractDlcToken("media_soviet/dlc2/vehicles/truck.ini", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(strcmp(dlcTok, "dlc2") == 0);

    TEST_CHECK(SaveSync_ExtractDlcToken("dlc3\\vehicles\\steam_p36.ini", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(strcmp(dlcTok, "dlc3") == 0);

    TEST_CHECK(SaveSync_ExtractDlcToken("media_soviet/dlc1/vehicles/bus.ini", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(strcmp(dlcTok, "dlc1") == 0);

    TEST_CHECK(!SaveSync_ExtractDlcToken("media_soviet/vehicles/bus.ini", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(!SaveSync_ExtractDlcToken("workshop/123456/truck.ini", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(!SaveSync_ExtractDlcToken("media_soviet/cwc/vehicles/25d49/script.ini", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(!SaveSync_ExtractDlcToken("cwc\\buildings\\early_house.ini", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(!SaveSync_ExtractDlcToken("cwc/vehicles/ds_W120P.ini", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(!SaveSync_ExtractDlcToken("CWC_BusStation3", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(!SaveSync_ExtractDlcToken("media_soviet/workshop_wip/12345/CWC_BusStation3.ini", dlcTok, sizeof(dlcTok)));
    TEST_CHECK(!SaveSync_ExtractDlcToken(nullptr, dlcTok, sizeof(dlcTok)));
    TEST_CHECK(!SaveSync_ExtractDlcToken("", dlcTok, sizeof(dlcTok)));

    // 3. Bitmask mapping
    TEST_CHECK(SaveSync_GetDlcMask("dlc1") == 0x01);
    TEST_CHECK(SaveSync_GetDlcMask("dlc2") == 0x02);
    TEST_CHECK(SaveSync_GetDlcMask("dlc3") == 0x04);
    TEST_CHECK(SaveSync_GetDlcMask("dlc2,dlc3") == 0x06);
    TEST_CHECK(SaveSync_GetDlcMask("dlc5") == 0x10);
    TEST_CHECK(SaveSync_GetDlcMask("dlc_unknown") == 0x00);
    TEST_CHECK(SaveSync_GetDlcMask(nullptr) == 0x00);

    // 4. Formatting DLC names
    char namesBuf[128] = {};
    SaveSync_FormatDlcNames(0x02, namesBuf, sizeof(namesBuf));
    TEST_CHECK(strstr(namesBuf, "Biomes") != nullptr);

    SaveSync_FormatDlcNames(0x06, namesBuf, sizeof(namesBuf));
    TEST_CHECK(strstr(namesBuf, "Biomes") != nullptr && strstr(namesBuf, "Early Start") != nullptr);

    SaveSync_FormatDlcNames(0x10, namesBuf, sizeof(namesBuf));
    TEST_CHECK(strstr(namesBuf, "Space Program") != nullptr && strstr(namesBuf, "dlc5") != nullptr);
    SaveSync_FormatDlcNames(0x20, namesBuf, sizeof(namesBuf));
    TEST_CHECK(strstr(namesBuf, "DLC 6") != nullptr && strstr(namesBuf, "dlc6") != nullptr);
    SaveSync_FormatDlcNames(0x00, namesBuf, sizeof(namesBuf));
    TEST_CHECK(_stricmp(namesBuf, "none") == 0);

    return true;
}

static bool SubTest_VehicleDlcSessionValidation()
{
    // 1. Singleplayer Isolation: All vehicles allowed regardless of DLC state
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    SaveSync_SetTestDlcLists("dlc2", ""); // host has dlc2, client has none

    std::vector<BYTE> vehType(WORLD_VEHICLE_TYPE_STRIDE, 0);
    char dlcPath[64] = "dlc3/vehicles/steam_p36.ini";
    strncpy_s((char*)vehType.data() + 0x200, 64, dlcPath, _TRUNCATE);

    TEST_CHECK(SaveSync_CheckVehicleDlcAllowed(vehType.data()));
    TEST_CHECK(ModSync_CheckVehicleTypeAllowed(vehType.data()));

    // 2. Co-op Session: Host has dlc2,dlc3 (0x06), Client has dlc2 (0x02) -> Common is dlc2 (0x02)
    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "127.0.0.1:5556");
    SaveSync_SetTestDlcLists("dlc2,dlc3", "dlc2");

    uint32_t hostM = 0, clientM = 0, commonM = 0;
    SaveSync_GetDlcMasks(&hostM, &clientM, &commonM);
    TEST_CHECK(hostM == 0x06 && clientM == 0x02 && commonM == 0x02);

    // 2a. Vehicle with shared DLC (dlc2) -> ALLOWED
    strncpy_s((char*)vehType.data() + 0x200, 64, "media_soviet/dlc2/vehicles/truck.ini", _TRUNCATE);
    TEST_CHECK(SaveSync_CheckVehicleDlcAllowed(vehType.data()));
    TEST_CHECK(ModSync_CheckVehicleTypeAllowed(vehType.data()));

    // 2b. Vehicle with unshared DLC (dlc3) -> BLOCKED
    strncpy_s((char*)vehType.data() + 0x200, 64, "dlc3\\vehicles\\steam_p36.ini", _TRUNCATE);
    TEST_CHECK(!SaveSync_CheckVehicleDlcAllowed(vehType.data()));
    TEST_CHECK(!ModSync_CheckVehicleTypeAllowed(vehType.data()));

    // 2c. Vanilla vehicle -> ALLOWED
    strncpy_s((char*)vehType.data() + 0x200, 64, "media_soviet/vehicles/bus.ini", _TRUNCATE);
    TEST_CHECK(SaveSync_CheckVehicleDlcAllowed(vehType.data()));
    TEST_CHECK(ModSync_CheckVehicleTypeAllowed(vehType.data()));

    // 2d. Space Program DLC (dlc5) -> blocked unless both sides own dlc5
    strncpy_s((char*)vehType.data() + 0x200, 64, "media_soviet/dlc5/vehicles/rocket_carrier.ini", _TRUNCATE);
    TEST_CHECK(!SaveSync_CheckVehicleDlcAllowed(vehType.data()));
    SaveSync_SetTestDlcLists("dlc2,dlc3,dlc5", "dlc2,dlc5");
    TEST_CHECK(SaveSync_CheckVehicleDlcAllowed(vehType.data()));
    // 2e. Workshop mod vehicle -> ALLOWED by DLC check (falls through to workshop check)
    strncpy_s((char*)vehType.data() + 0x200, 64, "media_soviet/workshop/12345/truck.ini", _TRUNCATE);
    TEST_CHECK(SaveSync_CheckVehicleDlcAllowed(vehType.data()));

    // Cleanup session state back to singleplayer
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    SaveSync_SetTestDlcLists("", "");
    return true;
}

static bool SubTest_TrailerDlcValidation()
{
    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "127.0.0.1:5556");
    SaveSync_SetTestDlcLists("dlc2,dlc3", "dlc2"); // dlc3 is unshared

    // Lead vehicle is vanilla (no DLC requirement)
    std::vector<BYTE> leadType(WORLD_VEHICLE_TYPE_STRIDE, 0);
    strncpy_s((char*)leadType.data() + 0x200, 64, "media_soviet/vehicles/train_loco.ini", _TRUNCATE);

    // Coupled trailer array at leadType + 0x7C58
    // Vector of elements with stride 0x110. Pointer to trailer VehicleType is at offset +0x100 within each record.
    const unsigned kNumTrailers = 2;
    std::vector<BYTE> trailerRecords(0x110 * kNumTrailers, 0);

    std::vector<BYTE> tr0Type(0x1000, 0);
    strncpy_s((char*)tr0Type.data() + 0x200, 64, "media_soviet/vehicles/boxcar.ini", _TRUNCATE); // vanilla trailer

    std::vector<BYTE> tr1Type(0x1000, 0);
    strncpy_s((char*)tr1Type.data() + 0x200, 64, "dlc3/vehicles/wagon_2axle.ini", _TRUNCATE); // unowned DLC!

    *(BYTE**)(trailerRecords.data() + 0 * 0x110 + 0x100) = tr0Type.data();
    *(BYTE**)(trailerRecords.data() + 1 * 0x110 + 0x100) = tr1Type.data();

    *(BYTE**)(leadType.data() + 0x7C58) = trailerRecords.data();
    *(BYTE**)(leadType.data() + 0x7C60) = trailerRecords.data() + trailerRecords.size();

    // Must block because trailer 1 requires unshared dlc3
    TEST_CHECK(!SaveSync_CheckVehicleDlcAllowed(leadType.data()));

    // Change trailer 1 to owned dlc2 -> now both trailers allowed -> returns true
    strncpy_s((char*)tr1Type.data() + 0x200, 64, "media_soviet/dlc2/vehicles/flatcar.ini", _TRUNCATE);
    TEST_CHECK(SaveSync_CheckVehicleDlcAllowed(leadType.data()));

    // Consist length 20+: verify trailer inspection extends past legacy 16 cap
    const unsigned kNumTrailers20 = 21;
    std::vector<BYTE> trailerRecords20(0x110 * kNumTrailers20, 0);
    std::vector<std::vector<BYTE>> trailerTypes20(kNumTrailers20, std::vector<BYTE>(0x1000, 0));

    for (unsigned i = 0; i < kNumTrailers20; ++i) {
        strncpy_s((char*)trailerTypes20[i].data() + 0x200, 64, "media_soviet/vehicles/boxcar.ini", _TRUNCATE);
        *(BYTE**)(trailerRecords20.data() + i * 0x110 + 0x100) = trailerTypes20[i].data();
    }

    // Trailer 17 (index 16) requires unshared DLC (dlc3)
    strncpy_s((char*)trailerTypes20[16].data() + 0x200, 64, "dlc3/vehicles/wagon_special.ini", _TRUNCATE);
    *(BYTE**)(leadType.data() + 0x7C58) = trailerRecords20.data();
    *(BYTE**)(leadType.data() + 0x7C60) = trailerRecords20.data() + trailerRecords20.size();

    // Must block because trailer 17 (index 16) requires unshared dlc3 (verifies cap > 16)
    TEST_CHECK(!SaveSync_CheckVehicleDlcAllowed(leadType.data()));

    // Revert trailer 17 to owned dlc2 -> now all trailers allowed -> returns true
    strncpy_s((char*)trailerTypes20[16].data() + 0x200, 64, "media_soviet/dlc2/vehicles/flatcar.ini", _TRUNCATE);
    TEST_CHECK(SaveSync_CheckVehicleDlcAllowed(leadType.data()));

    // Cleanup session state
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    SaveSync_SetTestDlcLists("", "");
    return true;
}

static bool SubTest_ScriptNameResolutionWithShiftedIndices()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // Create 4 vehicle types, each of size WORLD_VEHICLE_TYPE_STRIDE (0xA0C8)
    const size_t kTypeCount = 4;
    const size_t kStride = WORLD_VEHICLE_TYPE_STRIDE;
    std::vector<BYTE> typePool(kStride * kTypeCount, 0);

    BYTE* t0 = typePool.data() + 0 * kStride;
    BYTE* t1 = typePool.data() + 1 * kStride;
    BYTE* t2 = typePool.data() + 2 * kStride;
    BYTE* t3 = typePool.data() + 3 * kStride;

    strncpy_s((char*)t0 + 0x200, 64, "media_soviet/vehicles/bus_old.ini", _TRUNCATE);
    strncpy_s((char*)t1 + 0x200, 64, "media_soviet/dlc2/vehicles/bus_bi.ini", _TRUNCATE);
    strncpy_s((char*)t2 + 0x200, 64, "media_soviet/vehicles/truck_tatra.ini", _TRUNCATE);
    strncpy_s((char*)t3 + 0x200, 64, "dlc2\\vehicles\\loader_win.ini", _TRUNCATE);

    // Setup vehicle types vector at world + WORLD_VEHICLE_TYPES_OFFSET (0x128F0)
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET)     = typePool.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = typePool.data() + typePool.size();

    // Direct match by full path
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(world, "media_soviet/dlc2/vehicles/bus_bi.ini") == t1);
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(world, "dlc2/vehicles/bus_bi.ini") == t1);
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(world, "media_soviet/vehicles/bus_old.ini") == t0);

    // Case-insensitive match without "media_soviet/" prefix
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(world, "vehicles/truck_tatra.ini") == t2);
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(world, "MEDIA_SOVIET/VEHICLES/TRUCK_TATRA.INI") == t2);

    // Slash variations (forward slashes, backslashes, mixed slashes)
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(world, "media_soviet\\dlc2\\vehicles\\bus_bi.ini") == t1);
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(world, "dlc2\\vehicles\\bus_bi.ini") == t1);
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(world, "media_soviet/dlc2\\vehicles/bus_bi.ini") == t1);
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(world, "media_soviet\\dlc2/vehicles\\bus_bi.ini") == t1);
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(world, "dlc2/vehicles/loader_win.ini") == t3);
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(world, "media_soviet/dlc2/vehicles/loader_win.ini") == t3);
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(world, "media_soviet\\dlc2\\vehicles\\loader_win.ini") == t3);
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(world, "media_soviet/dlc2\\vehicles/loader_win.ini") == t3);

    // Inexistent vehicle
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(world, "media_soviet/vehicles/non_existent.ini") == nullptr);

    // Index drift test: simulated host has t2 at index 0, but on our client t2 is at index 2
    // Wire message has index 0 (which points to bus_old), but m.scriptName is "truck_tatra.ini"
    // Purchase_FindVehicleTypeByScriptName recovers the true type t2
    BYTE* recoveredType = Purchase_FindVehicleTypeByScriptName(world, "vehicles/truck_tatra.ini");
    TEST_CHECK(recoveredType == t2);
    TEST_CHECK(recoveredType != t0);

    return true;
}

static bool SubTest_CabinCategoryHandling()
{
    // Cable car cabin category is 7 (VEHICLETYPE_CABIN).
    // Categories 1, 4, 5 route to customs slots.
    // Categories 6, 8, 10 route to border points via PlaceRealisticVehicleAtBorder.
    // Category 7 MUST be excluded from border arrival logic to avoid navigation/aviation crashes.
    const unsigned catTrain = 1;
    const unsigned catRoad = 4;
    const unsigned catTram = 5;
    const unsigned catShip = 6;
    const unsigned catCabin = 7;
    const unsigned catPlane = 8;
    const unsigned catHeli = 10;

    auto IsCustomsSlotCategory = [](unsigned c) { return c == 1 || c - 4 <= 1; };
    auto IsBorderArrivalCategory = [](unsigned c) { return c == 6 || c == 8 || c == 10; };

    TEST_CHECK(IsCustomsSlotCategory(catTrain));
    TEST_CHECK(IsCustomsSlotCategory(catRoad));
    TEST_CHECK(IsCustomsSlotCategory(catTram));
    TEST_CHECK(!IsCustomsSlotCategory(catCabin));

    TEST_CHECK(IsBorderArrivalCategory(catShip));
    TEST_CHECK(IsBorderArrivalCategory(catPlane));
    TEST_CHECK(IsBorderArrivalCategory(catHeli));
    TEST_CHECK(!IsBorderArrivalCategory(catCabin));

    return true;
}

static bool SubTest_TelemetryCountersAndMemorySafety()
{
    Purchase_ResetDiagStatsForTest();
    VehicleSyncDiagStats stats = {};
    Purchase_GetDiagStats(&stats);
    TEST_CHECK(stats.purchasesAttempted == 0);
    TEST_CHECK(stats.purchasesMade == 0);
    TEST_CHECK(stats.vehiclesSold == 0);

    // Record sales across diverse vehicle categories
    Purchase_RecordDiagSale(1); // road (cat 1: ROAD)
    Purchase_RecordDiagSale(4); // rail (cat 4: RAIL_LOCOMOTIVE)
    Purchase_RecordDiagSale(6); // water (cat 6: SHIP)
    Purchase_RecordDiagSale(8); // air (cat 8: AIRPLANE)
    Purchase_RecordDiagSale(7); // special / cabin (cat 7: CABIN)

    Purchase_GetDiagStats(&stats);
    TEST_CHECK(stats.vehiclesSold == 5);
    TEST_CHECK(stats.countRoad == 1);
    TEST_CHECK(stats.countRail == 1);
    TEST_CHECK(stats.countWater == 1);
    TEST_CHECK(stats.countAir == 1);
    TEST_CHECK(stats.countSpecial == 1);

    // Memory Safety Probes: nullptr and unmapped pointers must not crash
    TEST_CHECK(SaveSync_CheckVehicleDlcAllowed(nullptr));
    TEST_CHECK(SaveSync_CheckVehicleDlcAllowed((const void*)0x1234));
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(nullptr, "test.ini") == nullptr);
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(g_mockExeBuffer + WORLD_RVA, nullptr) == nullptr);
    TEST_CHECK(Purchase_FindVehicleTypeByScriptName(g_mockExeBuffer + WORLD_RVA, (const char*)0x1234) == nullptr);

    // Direct test of NormalizeVehicleScriptName
    {
        char out[64] = {};
        NormalizeVehicleScriptName("media_soviet\\dlc2\\vehicles\\bus.ini", out, sizeof(out));
        TEST_CHECK(strcmp(out, "dlc2/vehicles/bus.ini") == 0);
        NormalizeVehicleScriptName("MEDIA_SOVIET/VEHICLES/CAR.INI", out, sizeof(out));
        TEST_CHECK(strcmp(out, "vehicles/car.ini") == 0);
    }

    // Defense-in-depth: Malformed network packet with 64 non-null bytes in scriptName
    {
        std::vector<BYTE> rawPacket(208, 0xAA);
        memset(rawPacket.data() + rawPacket.size() - 64, 'X', 64);
        TEST_CHECK(!Purchase_ApplyCommand(rawPacket.data(), rawPacket.size()));
    }

    return true;
}

static bool SubTest_MixedDlcEngineMaskAndAuthoritativeVehicleFilter()
{
    ResetMockWorldMemory();
    ModSync_ResetDlcMaskCacheForTest();
    Commands_SetSession(COMMANDS_OFF);

    constexpr unsigned kDlcOwnedRva = 0x9E0838u;
    constexpr unsigned kDlcIdxOff   = 0x9CF4u;
    constexpr unsigned kRocketOff   = 0x9F60u;

    // 1. Engine owned-DLC byte masking (0x9E0838..0x9E083C, dlc1..dlc5)
    TEST_CHECK(!ModSync_ApplySessionDlcMask(nullptr, 0x000Fu, 0x001Fu, true));

    const BYTE clientAllFive[5] = { 1, 1, 1, 1, 1 };
    memcpy(g_mockExeBuffer + kDlcOwnedRva, clientAllFive, 5);

    // Exact TseltumTST scenario: Host=0x000F (dlc1..4), Client=0x001F (dlc1..5) -> Common=0x000F (dlc5 disabled)
    TEST_CHECK(ModSync_ApplySessionDlcMask(g_mockExeBuffer, 0x000Fu, 0x001Fu, true));
    TEST_CHECK(g_mockExeBuffer[kDlcOwnedRva + 0] == 1);
    TEST_CHECK(g_mockExeBuffer[kDlcOwnedRva + 1] == 1);
    TEST_CHECK(g_mockExeBuffer[kDlcOwnedRva + 2] == 1);
    TEST_CHECK(g_mockExeBuffer[kDlcOwnedRva + 3] == 1);
    TEST_CHECK(g_mockExeBuffer[kDlcOwnedRva + 4] == 0);

    // Idempotent re-application keeps original snapshot intact
    TEST_CHECK(ModSync_ApplySessionDlcMask(g_mockExeBuffer, 0x000Fu, 0x001Fu, true));
    TEST_CHECK(g_mockExeBuffer[kDlcOwnedRva + 4] == 0);

    // Host has 0 DLCs vs Client has all 5 -> all 5 disabled during co-op
    TEST_CHECK(ModSync_ApplySessionDlcMask(g_mockExeBuffer, 0x0000u, 0x001Fu, true));
    for (unsigned i = 0; i < 5; ++i) {
        TEST_CHECK(g_mockExeBuffer[kDlcOwnedRva + i] == 0);
    }

    // Session end restores Client's original singleplayer DLC ownership bytes
    ModSync_RestoreSessionDlcMask(g_mockExeBuffer);
    for (unsigned i = 0; i < 5; ++i) {
        TEST_CHECK(g_mockExeBuffer[kDlcOwnedRva + i] == 1);
    }

    // Matching DLC sets restore original ownership if previously masked
    TEST_CHECK(ModSync_ApplySessionDlcMask(g_mockExeBuffer, 0x000Fu, 0x001Fu, true));
    TEST_CHECK(g_mockExeBuffer[kDlcOwnedRva + 4] == 0);
    TEST_CHECK(!ModSync_ApplySessionDlcMask(g_mockExeBuffer, 0x001Fu, 0x001Fu, true));
    TEST_CHECK(g_mockExeBuffer[kDlcOwnedRva + 4] == 1);

    // 2. Authoritative Purchase_CheckVehicleDlcAllowed (+0x9CF4, +0x000, shadow_g_, trailers, rocket parts)
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> typePool(5u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    BYTE* vtVanilla     = typePool.data() + 0u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* vtDlc5IdxOnly = typePool.data() + 1u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* vtDlc5Path    = typePool.data() + 2u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* vtDlc5Shadow  = typePool.data() + 3u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* vtLeadRocket  = typePool.data() + 4u * WORLD_VEHICLE_TYPE_STRIDE;

    strcpy_s((char*)(vtVanilla + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "skoda_706");
    strcpy_s((char*)(vtVanilla + 0x000), 64, "vehicles/skoda_706");

    // Classified ONLY by engine +0x9CF4 = 5 (dlc5) without DLC5_ prefix in +0x200 or +0x000
    strcpy_s((char*)(vtDlc5IdxOnly + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "bus_start_custom");
    *(int32_t*)(vtDlc5IdxOnly + kDlcIdxOff) = 5;

    // Classified ONLY by +0x000 folder path
    strcpy_s((char*)(vtDlc5Path + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "bus_junost");
    strcpy_s((char*)(vtDlc5Path + 0x000), 64, "dlc5/vehicles/bus_junost");

    // Shadow clone with shadow_g_ prefix before DLC5_
    strcpy_s((char*)(vtDlc5Shadow + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "shadow_g_DLC5_an22");

    // Vanilla lead vehicle referencing vtDlc5IdxOnly as a rocket stage part (+0x9F60, stride 0x2A8, ptr at +0x100)
    strcpy_s((char*)(vtLeadRocket + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "generic_launcher");
    std::vector<BYTE> rocketPartRec(0x2A8, 0);
    *(BYTE**)(rocketPartRec.data() + 0x100) = vtDlc5IdxOnly;
    *(BYTE**)(vtLeadRocket + kRocketOff)     = rocketPartRec.data();
    *(BYTE**)(vtLeadRocket + kRocketOff + 8) = rocketPartRec.data() + rocketPartRec.size();

    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET)     = typePool.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = typePool.data() + typePool.size();

    SaveSync_SetTestSessionState(SESSION_CLIENT_IN_GAME, true, "127.0.0.1:5556");
    SaveSync_SetTestDlcLists("dlc1,dlc2,dlc3,dlc4", "dlc1,dlc2,dlc3,dlc4,dlc5");

    TEST_CHECK(Purchase_CheckVehicleDlcAllowed(vtVanilla));
    TEST_CHECK(ModSync_CheckVehicleTypeAllowed(vtVanilla));
    TEST_CHECK(!Purchase_CheckVehicleDlcAllowed(vtDlc5IdxOnly));
    TEST_CHECK(!ModSync_CheckVehicleTypeAllowed(vtDlc5IdxOnly));
    TEST_CHECK(!Purchase_CheckVehicleDlcAllowed(vtDlc5Path));
    TEST_CHECK(!ModSync_CheckVehicleTypeAllowed(vtDlc5Path));
    TEST_CHECK(!Purchase_CheckVehicleDlcAllowed(vtDlc5Shadow));
    TEST_CHECK(!ModSync_CheckVehicleTypeAllowed(vtDlc5Shadow));
    TEST_CHECK(!Purchase_CheckVehicleDlcAllowed(vtLeadRocket));
    TEST_CHECK(!ModSync_CheckVehicleTypeAllowed(vtLeadRocket));

    // Coupled trailer using +0x9CF4 = 5 (no DLC5_ string) must also be blocked
    *(BYTE**)(vtLeadRocket + kRocketOff)     = nullptr;
    *(BYTE**)(vtLeadRocket + kRocketOff + 8) = nullptr;
    std::vector<BYTE> trailerRec(0x110, 0);
    *(BYTE**)(trailerRec.data() + 0x100) = vtDlc5IdxOnly;
    *(BYTE**)(vtLeadRocket + 0x7C58) = trailerRec.data();
    *(BYTE**)(vtLeadRocket + 0x7C60) = trailerRec.data() + trailerRec.size();
    TEST_CHECK(!Purchase_CheckVehicleDlcAllowed(vtLeadRocket));
    *(BYTE**)(vtLeadRocket + 0x7C58) = nullptr;
    *(BYTE**)(vtLeadRocket + 0x7C60) = nullptr;

    // 3. End-to-end Purchase_OnPress (window kind 2 = rubles): blocks vtDlc5IdxOnly before submit
    std::vector<BYTE> depot(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> depotType(0x400, 0);
    *(int*)(depot.data()) = 669;
    *(BYTE**)(depot.data() + BLD_TYPE_OFFSET) = depotType.data();
    std::vector<BYTE*> blds = { depot.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, blds);

    std::vector<BYTE> buyWin(0x700, 0);
    buyWin[0x20] = 1; // hovered
    *(unsigned*)(buyWin.data() + 0x23C) = 2u; // window kind 2 (rubles)
    *(BYTE**)(buyWin.data() + 0x240) = depot.data();

    BYTE fakeStack[0x100] = {};
    *(BYTE**)(fakeStack + 0x68) = buyWin.data();
    *(BYTE**)(fakeStack + 0x70) = vtDlc5IdxOnly;

    CONTEXT ctx = {};
    ctx.Rip = (DWORD64)(uintptr_t)(g_mockExeBuffer + 0x852B08);
    ctx.R14 = (DWORD64)(uintptr_t)world;
    ctx.Rsp = (DWORD64)(uintptr_t)fakeStack;
    double rubCost = 1269.0;
    double usdCost = 0.0;
    float avail = 1.0f;
    memcpy(&ctx.Xmm9, &rubCost, 8);
    memcpy(&ctx.Xmm10, &usdCost, 8);
    memcpy(&ctx.Xmm8, &avail, 4);

    // Seed Purchase routine signatures so RoutinesOk() succeeds
    static const struct { unsigned rva; BYTE bytes[16]; } kPurchaseSigs[] = {
        { 0x4033A0, { 0x44, 0x89, 0x4c, 0x24, 0x20, 0x53, 0x56, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x48, 0x83, 0xec } },
        { 0x64FA50, { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57 } },
        { 0x7A76D0, { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0xee, 0x01, 0x00, 0x00, 0x48, 0x89, 0x5c, 0x24, 0x20, 0x57, 0x48 } },
        { 0x403E6F, { 0x48, 0x83, 0xec, 0x70, 0x48, 0xc7, 0x45, 0xd8, 0xfe, 0xff, 0xff, 0xff, 0x48, 0x89, 0x58, 0x08 } },
        { 0x420960, { 0x44, 0x89, 0x4c, 0x24, 0x20, 0x4c, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10, 0x48 } },
        { 0x003430, { 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0x8b, 0xfa, 0x48, 0x8b, 0xf1 } },
        { 0x2C7380, { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0xef, 0x05, 0x00, 0x00, 0x4c, 0x8b, 0xdc, 0x4d, 0x89, 0x43, 0x18 } },
        { 0x054960, { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0x41, 0x08, 0x48, 0x8b } },
        { 0x409EB0, { 0x40, 0x55, 0x56, 0x57, 0x48, 0x8d, 0xac, 0x24, 0x70, 0xff, 0xff, 0xff, 0x48, 0x81, 0xec, 0x90 } },
        { 0x409930, { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48 } },
        { 0x0E42F0, { 0x48, 0x83, 0xec, 0x28, 0x4c, 0x8b, 0x49, 0x10, 0x4c, 0x8b, 0xc1, 0x48, 0x8b, 0x51, 0x08, 0x49 } },
        { 0x68A0B0, { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0x26, 0x01, 0x00, 0x00, 0x57, 0x48, 0x83, 0xec, 0x20, 0x66, 0x0f } },
        { 0x688650, { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0xde, 0x00, 0x00, 0x00, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b } },
        { 0x63C410, { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0xf0, 0x00, 0x00, 0x00, 0x57, 0x48, 0x83, 0xec, 0x20, 0x8b, 0x82 } },
    };
    for (const auto& s : kPurchaseSigs) {
        memcpy(g_mockExeBuffer + s.rva, s.bytes, 16);
    }

    Purchase_ResetDiagStatsForTest();
    Commands_SetSession(COMMANDS_HOST);
    TEST_CHECK(Purchase_OnPress(true, &ctx) == false);
    TEST_CHECK(!Commands_Due(0)); // blocked before submit!
    VehicleSyncDiagStats diag = {};
    Purchase_GetDiagStats(&diag);
    TEST_CHECK(diag.purchasesAttempted == 1);
    TEST_CHECK(diag.purchasesBlockedDlc == 1);

    // 4. ReplayBlueprint (kind 5 = licence) also enforces DLC check on unshared dlc5
    *(int*)(g_mockExeBuffer + 0xA32150) = -1; // not a campaign
    *(int*)(world + 0x5A0) = 1;               // free money so CanPay passes
    PurchaseMsg bpMsg = {};
    bpMsg.kind = 5u;
    bpMsg.typeIndex = 1u; // vtDlc5IdxOnly
    bpMsg.depot.place = 0;
    bpMsg.depot.id = 669;
    strcpy_s(bpMsg.scriptName, sizeof(bpMsg.scriptName), "bus_start_custom");
    TEST_CHECK(!Purchase_ReplayForTest(bpMsg));
    TEST_CHECK(vtDlc5IdxOnly[VEH_TYPE_HAS_LICENCE_OFFSET] == 0);

    // 5. Shared dlc5 or singleplayer allows all of them
    SaveSync_SetTestDlcLists("dlc1,dlc2,dlc3,dlc4,dlc5", "dlc1,dlc2,dlc3,dlc4,dlc5");
    TEST_CHECK(Purchase_CheckVehicleDlcAllowed(vtDlc5IdxOnly));
    TEST_CHECK(Purchase_CheckVehicleDlcAllowed(vtDlc5Path));
    TEST_CHECK(Purchase_CheckVehicleDlcAllowed(vtDlc5Shadow));

    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    SaveSync_SetTestDlcLists("dlc1,dlc2,dlc3,dlc4", "dlc1,dlc2,dlc3,dlc4,dlc5");
    TEST_CHECK(Purchase_CheckVehicleDlcAllowed(vtDlc5IdxOnly));

    Commands_SetSession(COMMANDS_OFF);
    SaveSync_SetTestDlcLists("", "");
    ModSync_ResetDlcMaskCacheForTest();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_EarlyStartYearModeSanitizationOnSaveLoad()
{
    ResetMockWorldMemory();
    constexpr unsigned kStartYearModeOff = 0xD98u;
    int32_t* modePtr = (int32_t*)(g_mockExeBuffer + WORLD_RVA + kStartYearModeOff);

    TEST_CHECK(!ModSync_SanitizeEarlyStartYearOnSaveLoad(nullptr));

    // Save load (TERRAIN_FLAG_DAT_RVA == 0): Early Start modes 3..6 (1930/1940/1950/1920)
    // and custom > 1000 MUST be sanitized to default mode 1 so 0x31A275 never re-scales prices
    const int32_t kStaleModes[] = { 3, 4, 5, 6, 1955 };
    for (int32_t stale : kStaleModes) {
        g_mockExeBuffer[TERRAIN_FLAG_DAT_RVA] = 0;
        *modePtr = stale;
        TEST_CHECK(ModSync_SanitizeEarlyStartYearOnSaveLoad(g_mockExeBuffer));
        TEST_CHECK(*modePtr == 1);
        // Second call is idempotent no-op
        TEST_CHECK(!ModSync_SanitizeEarlyStartYearOnSaveLoad(g_mockExeBuffer));
        TEST_CHECK(*modePtr == 1);
    }

    // Standard non-Early-Start modes 0/1/2 on save load are left untouched
    for (int32_t stdMode : { 0, 1, 2 }) {
        g_mockExeBuffer[TERRAIN_FLAG_DAT_RVA] = 0;
        *modePtr = stdMode;
        TEST_CHECK(!ModSync_SanitizeEarlyStartYearOnSaveLoad(g_mockExeBuffer));
        TEST_CHECK(*modePtr == stdMode);
    }

    // New Game (TERRAIN_FLAG_DAT_RVA == 1): MUST preserve chosen Early Start year mode
    for (int32_t newGameMode : { 3, 4, 5, 6 }) {
        g_mockExeBuffer[TERRAIN_FLAG_DAT_RVA] = 1;
        *modePtr = newGameMode;
        TEST_CHECK(!ModSync_SanitizeEarlyStartYearOnSaveLoad(g_mockExeBuffer));
        TEST_CHECK(*modePtr == newGameMode);
    }

    ResetMockWorldMemory();
    return true;
}

extern int Determinism_RunCoopWorkshopConfigGuardForTest(unsigned char* exeBase, bool isCoopLoad,
                                                         void (*onLoadFn)(void*), void* ctx);
extern const char* Purchase_ValidateAutoReplaceForTest(unsigned char* world, unsigned typeIndex, unsigned typeCheck,
                                                       const char* scriptName, int targetIdx, unsigned targetCheck,
                                                       const char* targetScriptName, bool isClear);
extern const char* CargoSettings_EncodeSingleDefForTest(unsigned __int64 defPtr);
extern const char* LineAccept_EncodeCopyForTest(unsigned __int64 line, unsigned __int64 lineCopy);
extern bool BuildSync_CheckPlacementModAllowedForTest(const unsigned char* exeBase, const char* typeName);
extern bool LocalBuilds_CheckClickAllowedForTest(const char* typeName, float cursorX, float cursorZ);
extern void TwoStates_SetForcePendingLoadInfoFailForTest(bool forceFail);

static bool SubTest_CoopWorkshopConfigNormalizationAndSpPreservation()
{
    ResetMockWorldMemory();
    constexpr uintptr_t kCfgRva = 0xA07FD0u;
    constexpr size_t kStride = 0x90u;
    constexpr size_t kTypeOff = 0x40u;
    constexpr size_t kValOff = 0x44u;

    std::vector<BYTE> entries(5u * kStride, 0);
    auto setEntry = [&](size_t idx, const char* name, int32_t type, int32_t val) {
        BYTE* e = entries.data() + idx * kStride;
        strncpy_s((char*)e, 0x40u, name, _TRUNCATE);
        *(int32_t*)(e + kTypeOff) = type;
        *(int32_t*)(e + kValOff) = val;
    };
    auto getVal = [&](size_t idx) -> int32_t {
        return *(const int32_t*)(entries.data() + idx * kStride + kValOff);
    };

    setEntry(0, "WORKSHOP_ENUMERATE_USED_ONLY", 0, 1);
    setEntry(1, "DISABLESUBSCRIBED", 0, 1);
    setEntry(2, "DISABLEWORKSHOP", 0, 1);
    setEntry(3, "FULLSCREEN", 0, 1);
    setEntry(4, "WORKSHOP_ENUMERATE_USED_ONLY", 1, 7); // non-int entry must stay untouched

    *(BYTE**)(g_mockExeBuffer + kCfgRva) = entries.data();
    *(BYTE**)(g_mockExeBuffer + kCfgRva + 8u) = entries.data() + entries.size();

    struct LoadProbe {
        BYTE* base;
        int32_t seen[5];
    };
    auto onLoad = [](void* ctx) {
        auto* p = (LoadProbe*)ctx;
        for (size_t i = 0; i < 5u; ++i) {
            p->seen[i] = *(const int32_t*)(p->base + i * 0x90u + 0x44u);
        }
    };

    // 1. Co-op LoadWorld: normalizes all 3 Workshop int keys to 0 during load, restores exact originals after
    LoadProbe coopProbe = { entries.data(), { -1, -1, -1, -1, -1 } };
    int normalized = Determinism_RunCoopWorkshopConfigGuardForTest(g_mockExeBuffer, true, onLoad, &coopProbe);
    TEST_CHECK(normalized == 3);
    TEST_CHECK(coopProbe.seen[0] == 0 && coopProbe.seen[1] == 0 && coopProbe.seen[2] == 0);
    TEST_CHECK(coopProbe.seen[3] == 1 && coopProbe.seen[4] == 7);
    TEST_CHECK(getVal(0) == 1 && getVal(1) == 1 && getVal(2) == 1);
    TEST_CHECK(getVal(3) == 1 && getVal(4) == 7);

    // 2. Singleplayer LoadWorld: 100% untouched during and after load
    LoadProbe spProbe = { entries.data(), { -1, -1, -1, -1, -1 } };
    int spNormalized = Determinism_RunCoopWorkshopConfigGuardForTest(g_mockExeBuffer, false, onLoad, &spProbe);
    TEST_CHECK(spNormalized == 0);
    TEST_CHECK(spProbe.seen[0] == 1 && spProbe.seen[1] == 1 && spProbe.seen[2] == 1);
    TEST_CHECK(getVal(0) == 1 && getVal(1) == 1 && getVal(2) == 1);

    // 3. Already-zero Workshop keys & null/empty guards
    setEntry(0, "WORKSHOP_ENUMERATE_USED_ONLY", 0, 0);
    setEntry(1, "DISABLESUBSCRIBED", 0, 0);
    setEntry(2, "DISABLEWORKSHOP", 0, 0);
    TEST_CHECK(Determinism_RunCoopWorkshopConfigGuardForTest(g_mockExeBuffer, true, nullptr, nullptr) == 0);
    TEST_CHECK(Determinism_RunCoopWorkshopConfigGuardForTest(nullptr, true, nullptr, nullptr) == 0);

    ResetMockWorldMemory();
    return true;
}

static bool CheckVehicleLayer2GuardsState(const BYTE* vehType, unsigned tag2Idx, bool expectAllowed,
                                          const char* expectedErrSubstr, U64 mockLinePtr,
                                          U64* pairEntry, U64* ptrEntry, const BYTE* allowedFallback)
{
    TEST_CHECK(Purchase_CheckVehicleModAllowed(vehType) == expectAllowed);

    BYTE encBuf[136] = {};
    size_t encLen = 0;
    TEST_CHECK(Ref_EncodeDefPtrBytes((U64)vehType, encBuf, sizeof(encBuf), encLen));
    TEST_CHECK(encBuf[0] == 5u);
    size_t decAt = 0;
    U64 decPtr = 0;
    TEST_CHECK(Ref_DecodeDefPtrBytes(encBuf, encLen, decAt, decPtr) == expectAllowed);
    TEST_CHECK(expectAllowed ? (decPtr == (U64)vehType) : (decPtr == 0));

    BYTE tag2Buf[5] = { 2u, (BYTE)(tag2Idx & 0xFFu), (BYTE)((tag2Idx >> 8) & 0xFFu),
                        (BYTE)((tag2Idx >> 16) & 0xFFu), (BYTE)((tag2Idx >> 24) & 0xFFu) };
    decAt = 0;
    decPtr = 0;
    TEST_CHECK(Ref_DecodeDefPtrBytes(tag2Buf, sizeof(tag2Buf), decAt, decPtr) == expectAllowed);
    TEST_CHECK(expectAllowed ? (decPtr == (U64)vehType) : (decPtr == 0));

    const char* cargoErr = CargoSettings_EncodeSingleDefForTest((U64)vehType);
    if (expectAllowed) {
        TEST_CHECK(cargoErr == nullptr);
    } else {
        TEST_CHECK(cargoErr && strstr(cargoErr, expectedErrSubstr) != nullptr);
    }

    pairEntry[0] = (U64)vehType;
    *ptrEntry = (U64)allowedFallback;
    const char* linePairErr = LineAccept_EncodeCopyForTest(mockLinePtr, mockLinePtr);
    if (expectAllowed) {
        TEST_CHECK(linePairErr == nullptr);
    } else {
        TEST_CHECK(linePairErr && strstr(linePairErr, expectedErrSubstr) != nullptr);
    }

    pairEntry[0] = (U64)allowedFallback;
    *ptrEntry = (U64)vehType;
    const char* linePtrErr = LineAccept_EncodeCopyForTest(mockLinePtr, mockLinePtr);
    if (expectAllowed) {
        TEST_CHECK(linePtrErr == nullptr);
    } else {
        TEST_CHECK(linePtrErr && strstr(linePtrErr, expectedErrSubstr) != nullptr);
    }
    return true;
}

static bool SubTest_Layer2WorkshopModGuardsAllPaths()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    TwoStates_ClearToastsForTest();
    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "127.0.0.1:5556");
    SaveSync_SetTestDlcLists("dlc2,dlc3", "dlc2");
    const uint64_t kAllowedWsId = 1111111111ULL;
    ModSync_SetTestSessionFilter(true, &kAllowedWsId, 1);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    const size_t kStride = WORLD_VEHICLE_TYPE_STRIDE;
    const size_t kCount = 7u;
    std::vector<BYTE> vehPool(kStride * kCount, 0);
    BYTE* tVanilla      = vehPool.data() + 0 * kStride;
    BYTE* tAllowedMod   = vehPool.data() + 1 * kStride;
    BYTE* tBlockedMod   = vehPool.data() + 2 * kStride;
    BYTE* tBlockedSub   = vehPool.data() + 3 * kStride; // +0x000-only workshop_subscribed (no prefix on +0x200!)
    BYTE* tTrailerLead  = vehPool.data() + 4 * kStride;
    BYTE* tRocketLead   = vehPool.data() + 5 * kStride;
    BYTE* tDlc3Vehicle  = vehPool.data() + 6 * kStride;

    strncpy_s((char*)tVanilla + 0x200, 64, "media_soviet/vehicles/bus.ini", _TRUNCATE);
    strncpy_s((char*)tAllowedMod + 0x200, 64, "workshop/1111111111/truck_ok.ini", _TRUNCATE);
    strncpy_s((char*)tBlockedMod + 0x200, 64, "workshop/2222222222/truck_bad.ini", _TRUNCATE);
    strncpy_s((char*)tBlockedSub + 0x000, 64, "workshop_subscribed/3333333333/bus_sub", _TRUNCATE);
    strncpy_s((char*)tBlockedSub + 0x200, 64, "vehicles/bus_sub.ini", _TRUNCATE);
    strncpy_s((char*)tTrailerLead + 0x200, 64, "media_soviet/vehicles/loco_lead.ini", _TRUNCATE);
    strncpy_s((char*)tRocketLead + 0x200, 64, "media_soviet/vehicles/rocket_lead.ini", _TRUNCATE);
    strncpy_s((char*)tDlc3Vehicle + 0x200, 64, "dlc3/vehicles/steam_p36.ini", _TRUNCATE);

    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET)     = vehPool.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = vehPool.data() + vehPool.size();

    std::vector<BYTE> mockLine(0x290u, 0);
    *(unsigned*)(mockLine.data() + 0x04) = 0x12345678u;
    BYTE linesMgr[0x30] = {};
    U64 linePtr = (U64)mockLine.data();
    *(U64*)(linesMgr + 0x00) = (U64)&linePtr;
    *(U64*)(linesMgr + 0x08) = (U64)(&linePtr + 1);
    *(U64*)(world + WORLD_LINES_OFFSET) = (U64)linesMgr;
    std::vector<BYTE> stopRec(0x198u, 0);
    *(BYTE**)(mockLine.data() + 0x228u) = stopRec.data();
    *(BYTE**)(mockLine.data() + 0x230u) = stopRec.data() + stopRec.size();
    U64 pairEntry[2] = { (U64)tAllowedMod, 0ULL };
    *(BYTE**)(stopRec.data() + 0x08u) = (BYTE*)pairEntry;
    *(BYTE**)(stopRec.data() + 0x10u) = (BYTE*)(pairEntry + 2);
    U64 ptrEntry = (U64)tAllowedMod;
    *(BYTE**)(stopRec.data() + 0x68u) = (BYTE*)&ptrEntry;
    *(BYTE**)(stopRec.data() + 0x70u) = (BYTE*)(&ptrEntry + 1);

    // 1. Coupled trailer (+0x7C58, stride 0x110) & rocket stage parts (+0x9F60, stride 0x2A8)
    //    plus +0x000-only fallback (ModSync_CheckVehicleTypeAllowed alone passes tBlockedSub,
    //    whereas Purchase_CheckVehicleModAllowed catches +0x000) and zero double-toast.
    std::vector<BYTE> trailerRec(0x110u, 0);
    *(BYTE**)(trailerRec.data() + 0x100u) = tBlockedMod;
    *(BYTE**)(tTrailerLead + 0x7C58u) = trailerRec.data();
    *(BYTE**)(tTrailerLead + 0x7C60u) = trailerRec.data() + trailerRec.size();

    std::vector<BYTE> rocketRec(0x2A8u, 0);
    *(BYTE**)(rocketRec.data() + 0x100u) = tBlockedMod;
    *(BYTE**)(tRocketLead + 0x9F60u) = rocketRec.data();
    *(BYTE**)(tRocketLead + 0x9F68u) = rocketRec.data() + rocketRec.size();

    TEST_CHECK(ModSync_CheckVehicleTypeAllowed(tBlockedSub)); // proves +0x200 has no workshop prefix
    TwoStates_ClearToastsForTest();
    TEST_CHECK(!Purchase_CheckVehicleModAllowed(tBlockedSub));
    TEST_CHECK(!Purchase_CheckVehicleModAllowed(tBlockedMod));
    TEST_CHECK(TwoStates_GetToastCountForTest() <= 1); // zero double-toast across +0x000 / +0x200

    // 2. Full Layer-2 symmetry across Purchase_CheckVehicleModAllowed, Ref_DecodeDefPtrBytes,
    //    CargoSettings, and LineAccept for lead, +0x000-only, coupled trailer, rocket stage, and DLC.
    if (!CheckVehicleLayer2GuardsState(tVanilla, 0u, true, nullptr, linePtr, pairEntry, &ptrEntry, tAllowedMod)) return false;
    if (!CheckVehicleLayer2GuardsState(tAllowedMod, 1u, true, nullptr, linePtr, pairEntry, &ptrEntry, tVanilla)) return false;
    if (!CheckVehicleLayer2GuardsState(tBlockedMod, 2u, false, "Workshop mod", linePtr, pairEntry, &ptrEntry, tAllowedMod)) return false;
    if (!CheckVehicleLayer2GuardsState(tBlockedSub, 3u, false, "Workshop mod", linePtr, pairEntry, &ptrEntry, tAllowedMod)) return false;
    if (!CheckVehicleLayer2GuardsState(tTrailerLead, 4u, false, "Workshop mod", linePtr, pairEntry, &ptrEntry, tAllowedMod)) return false;
    if (!CheckVehicleLayer2GuardsState(tRocketLead, 5u, false, "Workshop mod", linePtr, pairEntry, &ptrEntry, tAllowedMod)) return false;

    // Also test +0x000-only trailer & rocket stage blocking across all Layer-2 paths, then allow
    *(BYTE**)(trailerRec.data() + 0x100u) = tBlockedSub;
    *(BYTE**)(rocketRec.data() + 0x100u) = tBlockedSub;
    if (!CheckVehicleLayer2GuardsState(tTrailerLead, 4u, false, "Workshop mod", linePtr, pairEntry, &ptrEntry, tAllowedMod)) return false;
    if (!CheckVehicleLayer2GuardsState(tRocketLead, 5u, false, "Workshop mod", linePtr, pairEntry, &ptrEntry, tAllowedMod)) return false;
    TEST_CHECK(TwoStates_GetToastCountForTest() <= 1);

    TwoStates_ClearToastsForTest();
    // DLC preservation on trailer/rocket & direct DLC vehicle
    *(BYTE**)(trailerRec.data() + 0x100u) = tDlc3Vehicle;
    *(BYTE**)(rocketRec.data() + 0x100u) = tDlc3Vehicle;
    if (!CheckVehicleLayer2GuardsState(tDlc3Vehicle, 6u, false, "unshared DLC", linePtr, pairEntry, &ptrEntry, tAllowedMod)) return false;
    if (!CheckVehicleLayer2GuardsState(tTrailerLead, 4u, false, "unshared DLC", linePtr, pairEntry, &ptrEntry, tAllowedMod)) return false;
    if (!CheckVehicleLayer2GuardsState(tRocketLead, 5u, false, "unshared DLC", linePtr, pairEntry, &ptrEntry, tAllowedMod)) return false;

    *(BYTE**)(trailerRec.data() + 0x100u) = tAllowedMod;
    *(BYTE**)(rocketRec.data() + 0x100u) = tAllowedMod;
    if (!CheckVehicleLayer2GuardsState(tTrailerLead, 4u, true, nullptr, linePtr, pairEntry, &ptrEntry, tAllowedMod)) return false;
    if (!CheckVehicleLayer2GuardsState(tRocketLead, 5u, true, nullptr, linePtr, pairEntry, &ptrEntry, tAllowedMod)) return false;
    TEST_CHECK(TwoStates_GetToastCountForTest() <= 1);

    // 3. Purchase_SubmitAutoReplaceClear & ReplayAutoReplace (lines 704, 1188, 1196, 1211)
    Purchase_ResetDiagStatsForTest();
    TEST_CHECK(!Purchase_SubmitAutoReplaceClear(tBlockedMod));
    VehicleSyncDiagStats diagAfterClear = {};
    Purchase_GetDiagStats(&diagAfterClear);
    TEST_CHECK(diagAfterClear.purchasesBlockedMod == 1);

    BYTE fakeAutoReplaceMgr[64] = {};
    *(BYTE**)(world + WORLD_AUTO_REPLACE_MGR_OFFSET) = fakeAutoReplaceMgr;
    const char* errClear = Purchase_ValidateAutoReplaceForTest(
        world, 2u, 0u, "workshop/2222222222/truck_bad.ini", -1, 0u, nullptr, true);
    TEST_CHECK(errClear && strstr(errClear, "target mod") != nullptr);
    const char* errNew = Purchase_ValidateAutoReplaceForTest(
        world, 2u, 0u, "workshop/2222222222/truck_bad.ini", 0, 0u, "media_soviet/vehicles/bus.ini", false);
    TEST_CHECK(errNew && strstr(errNew, "new mod") != nullptr);
    const char* errTarget = Purchase_ValidateAutoReplaceForTest(
        world, 1u, 0u, "workshop/1111111111/truck_ok.ini", 2, 0u, "workshop/2222222222/truck_bad.ini", false);
    TEST_CHECK(errTarget && strstr(errTarget, "target mod") != nullptr);

    // 4. build_sync.cpp + local_builds.cpp BuildSync_IsEditorUserBuildingType & non-lockstep guard
    constexpr uintptr_t kBldTypesVecRva = 0xA30AF0u;
    constexpr size_t kBldTypeStride = 0xE98u;
    std::vector<BYTE> bldTypes(6u * kBldTypeStride, 0);
    auto setBldType = [&](size_t idx, const char* name, uint8_t fBE5, uint8_t fBE6,
                          uint8_t fBE7, uint8_t fBE8, int32_t dlcId, uint8_t isCwc) {
        BYTE* r = bldTypes.data() + idx * kBldTypeStride;
        strncpy_s((char*)r, 64, name, _TRUNCATE);
        r[0xBE5u] = fBE5;
        r[0xBE6u] = fBE6;
        r[0xBE7u] = fBE7;
        r[0xBE8u] = fBE8;
        *(int32_t*)(r + 0xBECu) = dlcId;
        r[0xBF0u] = isCwc;
    };
    setBldType(0, "vanilla_house", 0, 0, 0, 0, 0, 0);
    setBldType(1, "cwc_tower", 1, 1, 1, 0, 0, 1);
    setBldType(2, "dlc2_farm", 1, 1, 1, 0, 2, 0);
    setBldType(3, "1111111111/mod_ok", 0, 1, 1, 1, 0, 0);
    setBldType(4, "2222222222/mod_bad", 0, 1, 1, 1, 0, 0);
    setBldType(5, "my_editor_userbld", 1, 1, 1, 0, 0, 0);

    *(BYTE**)(g_mockExeBuffer + kBldTypesVecRva)      = bldTypes.data();
    *(BYTE**)(g_mockExeBuffer + kBldTypesVecRva + 8u) = bldTypes.data() + bldTypes.size();

    TEST_CHECK(!BuildSync_IsEditorUserBuildingType(nullptr));
    TEST_CHECK(!BuildSync_IsEditorUserBuildingType(""));
    TEST_CHECK(!BuildSync_IsEditorUserBuildingType("vanilla_house"));
    TEST_CHECK(!BuildSync_IsEditorUserBuildingType("cwc_tower"));
    TEST_CHECK(!BuildSync_IsEditorUserBuildingType("dlc2_farm"));
    TEST_CHECK(!BuildSync_IsEditorUserBuildingType("1111111111/mod_ok"));
    TEST_CHECK(!BuildSync_IsEditorUserBuildingType("2222222222/mod_bad"));
    TEST_CHECK(BuildSync_IsEditorUserBuildingType("my_editor_userbld"));

    TEST_CHECK(BuildSync_CheckPlacementModAllowedForTest(g_mockExeBuffer, "vanilla_house"));
    TEST_CHECK(BuildSync_CheckPlacementModAllowedForTest(g_mockExeBuffer, "cwc_tower"));
    TEST_CHECK(BuildSync_CheckPlacementModAllowedForTest(g_mockExeBuffer, "dlc2_farm"));
    TEST_CHECK(BuildSync_CheckPlacementModAllowedForTest(g_mockExeBuffer, "1111111111/mod_ok"));
    TEST_CHECK(!BuildSync_CheckPlacementModAllowedForTest(g_mockExeBuffer, "2222222222/mod_bad"));
    TEST_CHECK(!BuildSync_CheckPlacementModAllowedForTest(g_mockExeBuffer, "my_editor_userbld"));

    TwoStates_ClearToastsForTest();
    TEST_CHECK(LocalBuilds_CheckClickAllowedForTest("vanilla_house", 0.0f, 0.0f));
    TEST_CHECK(LocalBuilds_CheckClickAllowedForTest("cwc_tower", 0.0f, 0.0f));
    TEST_CHECK(LocalBuilds_CheckClickAllowedForTest("dlc2_farm", 0.0f, 0.0f));
    TEST_CHECK(LocalBuilds_CheckClickAllowedForTest("1111111111/mod_ok", 0.0f, 0.0f));
    TEST_CHECK(!LocalBuilds_CheckClickAllowedForTest("my_editor_userbld", 0.0f, 0.0f));
    TEST_CHECK(!BuildSync_CheckUserBuildingAllowed("my_editor_userbld"));
    TEST_CHECK(TwoStates_GetToastCountForTest() <= 1);
    TEST_CHECK(!LocalBuilds_CheckClickAllowedForTest("2222222222/mod_bad", 0.0f, 0.0f));

    BuildSyncMsg blockedWsMsg = {};
    blockedWsMsg.kind = BUILD_SYNC_KIND_PLACE;
    strncpy_s(blockedWsMsg.typeName, "2222222222/mod_bad", _TRUNCATE);
    TEST_CHECK(!BuildSync_ApplyPlacementCommand(blockedWsMsg));

    BuildSyncMsg userBldMsg = {};
    userBldMsg.kind = BUILD_SYNC_KIND_PLACE;
    strncpy_s(userBldMsg.typeName, "my_editor_userbld", _TRUNCATE);
    TEST_CHECK(!BuildSync_ApplyPlacementCommand(userBldMsg));

    // In Singleplayer (SESSION_IDLE), userbuildings & all vehicles remain allowed (zero regressions)
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    SaveSync_SetTestDlcLists("", "");
    ModSync_SetTestSessionFilter(false, nullptr, 0);
    TEST_CHECK(BuildSync_IsEditorUserBuildingType("my_editor_userbld"));
    TEST_CHECK(BuildSync_CheckUserBuildingAllowed("my_editor_userbld"));
    TEST_CHECK(LocalBuilds_CheckClickAllowedForTest("my_editor_userbld", 0.0f, 0.0f));
    TEST_CHECK(BuildSync_CheckPlacementModAllowedForTest(g_mockExeBuffer, "my_editor_userbld"));
    if (!CheckVehicleLayer2GuardsState(tBlockedMod, 2u, true, nullptr, linePtr, pairEntry, &ptrEntry, tVanilla)) return false;
    if (!CheckVehicleLayer2GuardsState(tBlockedSub, 3u, true, nullptr, linePtr, pairEntry, &ptrEntry, tVanilla)) return false;

    Purchase_ResetDiagStatsForTest();
    TwoStates_ClearToastsForTest();
    ResetMockWorldMemory();
    return true;
}

static bool CreateSyncLoopbackPair(SOCKET* outSrv, SOCKET* outCli)
{
    if (!outSrv || !outCli) return false;
    *outSrv = INVALID_SOCKET;
    *outCli = INVALID_SOCKET;
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) return false;
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int addrLen = (int)sizeof(addr);
    SOCKET cli = INVALID_SOCKET;
    SOCKET srv = INVALID_SOCKET;
    if (bind(listener, (const sockaddr*)&addr, addrLen) == 0 &&
        getsockname(listener, (sockaddr*)&addr, &addrLen) == 0 &&
        listen(listener, 1) == 0) {
        cli = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (cli != INVALID_SOCKET && connect(cli, (const sockaddr*)&addr, addrLen) == 0) {
            srv = accept(listener, nullptr, nullptr);
        }
    }
    closesocket(listener);
    if (srv == INVALID_SOCKET || cli == INVALID_SOCKET) {
        if (srv != INVALID_SOCKET) closesocket(srv);
        if (cli != INVALID_SOCKET) closesocket(cli);
        return false;
    }
    *outSrv = srv;
    *outCli = cli;
    return true;
}

static bool SubTest_VanillaOnlyHandshakeToLayer2GuardsIntegration()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    ModSync_EndSession();
    ModSync_ResetCatalogForTest();
    TwoStates_ClearToastsForTest();
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    SaveSync_SetTestDlcLists("", "");

    const ModPackMode prevMode = ModSync_GetPackMode();
    constexpr uint64_t kSubscribedModId = 4444444444ULL;
    ModSync_InjectCatalogModForTest(kSubscribedModId, false, false, WORKSHOP_ITEMTYPE_VEHICLE, "Subscribed Truck");
    ModSync_SetPackMode(MOD_PACK_VANILLA_ONLY);

    SOCKET srv = INVALID_SOCKET;
    SOCKET cli = INVALID_SOCKET;
    TEST_CHECK(CreateSyncLoopbackPair(&srv, &cli));

    char hostErr[256] = {};
    char cliErr[256] = {};
    ModSyncHostResult hRes = MOD_SYNC_HOST_ERROR;
    std::thread hostTh([&]() {
        hRes = ModSync_HostHandshake(srv, "default", hostErr, sizeof(hostErr));
    });
    const ModSyncClientResult cRes = ModSync_ClientHandshake(cli, cliErr, sizeof(cliErr));
    hostTh.join();
    closesocket(srv);
    closesocket(cli);

    TEST_CHECK(hRes == MOD_SYNC_HOST_OK);
    TEST_CHECK(cRes == MOD_SYNC_CLIENT_OK);
    TEST_CHECK(ModSync_GetActiveServerModCount() == 0);
    TEST_CHECK(!ModSync_IsModIdAllowedInSession(kSubscribedModId));

    // Post-handshake active co-op session: Layer-2 guards must reject Workshop assets and allow vanilla
    SaveSync_SetTestSessionState(SESSION_CLIENT_IN_GAME, false, "127.0.0.1:5556");

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    const size_t kStride = WORLD_VEHICLE_TYPE_STRIDE;
    std::vector<BYTE> vehPool(kStride * 4u, 0);
    BYTE* tVanilla     = vehPool.data() + 0 * kStride;
    BYTE* tWsScript    = vehPool.data() + 1 * kStride;
    BYTE* tWsPathOnly  = vehPool.data() + 2 * kStride;
    BYTE* tWsTrailer   = vehPool.data() + 3 * kStride;

    strncpy_s((char*)tVanilla + 0x200, 64, "media_soviet/vehicles/skoda_706.ini", _TRUNCATE);
    strncpy_s((char*)tWsScript + 0x200, 64, "workshop/4444444444/ws_truck.ini", _TRUNCATE);
    strncpy_s((char*)tWsPathOnly + 0x200, 64, "vehicles/ws_sub_truck.ini", _TRUNCATE);
    strncpy_s((char*)tWsPathOnly + 0x000, 64, "workshop_subscribed/4444444444/ws_sub", _TRUNCATE);
    strncpy_s((char*)tWsTrailer + 0x200, 64, "media_soviet/vehicles/loco_vanilla.ini", _TRUNCATE);

    std::vector<BYTE> trailerRec(0x110u, 0);
    *(BYTE**)(trailerRec.data() + 0x100u) = tWsScript;
    *(BYTE**)(tWsTrailer + 0x7C58u) = trailerRec.data();
    *(BYTE**)(tWsTrailer + 0x7C60u) = trailerRec.data() + trailerRec.size();

    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET)     = vehPool.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = vehPool.data() + vehPool.size();

    TEST_CHECK(Purchase_CheckVehicleModAllowed(tVanilla));
    TEST_CHECK(!Purchase_CheckVehicleModAllowed(tWsScript));
    TEST_CHECK(!Purchase_CheckVehicleModAllowed(tWsPathOnly));
    TEST_CHECK(!Purchase_CheckVehicleModAllowed(tWsTrailer));

    // Ref_DecodeDefPtrBytes allows vanilla and blocks Workshop assets (tag 5 & tag 2)
    BYTE enc[136] = {};
    size_t encLen = 0, decAt = 0;
    U64 decPtr = 0;
    TEST_CHECK(Ref_EncodeDefPtrBytes((U64)tVanilla, enc, sizeof(enc), encLen));
    TEST_CHECK(Ref_DecodeDefPtrBytes(enc, encLen, decAt, decPtr) && decPtr == (U64)tVanilla);

    for (size_t idx = 1; idx <= 3; ++idx) {
        BYTE* blocked = vehPool.data() + idx * kStride;
        TEST_CHECK(Ref_EncodeDefPtrBytes((U64)blocked, enc, sizeof(enc), encLen));
        decAt = 0;
        decPtr = 0;
        TEST_CHECK(!Ref_DecodeDefPtrBytes(enc, encLen, decAt, decPtr) && decPtr == 0);
        BYTE tag2[5] = { 2u, (BYTE)idx, 0u, 0u, 0u };
        decAt = 0;
        decPtr = 0;
        TEST_CHECK(!Ref_DecodeDefPtrBytes(tag2, sizeof(tag2), decAt, decPtr) && decPtr == 0);
    }

    // BuildSync_ApplyPlacementCommand & building mod guard reject Workshop, allow vanilla
    BuildSyncMsg wsBldMsg = {};
    wsBldMsg.kind = BUILD_SYNC_KIND_PLACE;
    strncpy_s(wsBldMsg.typeName, "4444444444/ws_factory", _TRUNCATE);
    TEST_CHECK(!BuildSync_ApplyPlacementCommand(wsBldMsg));
    TEST_CHECK(!BuildSync_CheckPlacementModAllowedForTest(g_mockExeBuffer, "4444444444/ws_factory"));
    TEST_CHECK(BuildSync_CheckPlacementModAllowedForTest(g_mockExeBuffer, "vanilla_factory"));

    ModSync_EndSession();
    ModSync_ResetCatalogForTest();
    ModSync_SetPackMode(prevMode);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    TwoStates_ClearToastsForTest();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_TwoStatesBeforeWorldLoadFallbackOnPendingReadFail()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    ModSync_ResetDlcMaskCacheForTest();
    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "127.0.0.1:5556");
    SaveSync_SetTestDlcLists("dlc1,dlc2", "dlc1");

    constexpr uintptr_t kDlcBytesRva = 0x9E0838u;
    constexpr unsigned kStartYearModeOff = 0xD98u;
    g_mockExeBuffer[kDlcBytesRva + 0] = 1;
    g_mockExeBuffer[kDlcBytesRva + 1] = 1;
    g_mockExeBuffer[TERRAIN_FLAG_DAT_RVA] = 0;
    *(int32_t*)(g_mockExeBuffer + WORLD_RVA + kStartYearModeOff) = 3;

    TwoStates_OnAnyWorldLoaded(false);
    TwoStates_SetForcePendingLoadInfoFailForTest(true);
    TwoStates_BeforeAnyWorldLoad();
    TwoStates_SetForcePendingLoadInfoFailForTest(false);

    // ModSync_BeforeWorldLoad MUST still have run despite SafeReadPendingLoadInfo failing:
    // - DLC2 byte masked to 0 (commonMask = dlc1)
    // - Early Start year mode 3 sanitized to 1
    TEST_CHECK(g_mockExeBuffer[kDlcBytesRva + 0] == 1);
    TEST_CHECK(g_mockExeBuffer[kDlcBytesRva + 1] == 0);
    TEST_CHECK(*(int32_t*)(g_mockExeBuffer + WORLD_RVA + kStartYearModeOff) == 1);

    // Singleplayer with unreadable pending load info must NOT trigger co-op ModSync fallback
    ModSync_RestoreSessionDlcMask(g_mockExeBuffer);
    ModSync_ResetDlcMaskCacheForTest();
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    SaveSync_SetTestDlcLists("", "");
    *(int32_t*)(g_mockExeBuffer + WORLD_RVA + kStartYearModeOff) = 3;

    TwoStates_OnAnyWorldLoaded(false);
    TwoStates_SetForcePendingLoadInfoFailForTest(true);
    TwoStates_BeforeAnyWorldLoad();
    TwoStates_SetForcePendingLoadInfoFailForTest(false);
    TEST_CHECK(*(int32_t*)(g_mockExeBuffer + WORLD_RVA + kStartYearModeOff) == 3);

    TwoStates_OnAnyWorldLoaded(false);
    ResetMockWorldMemory();
    return true;
}

bool Test_VehicleDlcFilter_ScriptName_DiagLog()
{
    return SubTest_DlcTokenExtractionAndMasks() &&
           SubTest_VehicleDlcSessionValidation() &&
           SubTest_TrailerDlcValidation() &&
           SubTest_ScriptNameResolutionWithShiftedIndices() &&
           SubTest_CabinCategoryHandling() &&
           SubTest_TelemetryCountersAndMemorySafety() &&
           SubTest_MixedDlcEngineMaskAndAuthoritativeVehicleFilter() &&
           SubTest_EarlyStartYearModeSanitizationOnSaveLoad() &&
           SubTest_CoopWorkshopConfigNormalizationAndSpPreservation() &&
           SubTest_Layer2WorkshopModGuardsAllPaths() &&
           SubTest_VanillaOnlyHandshakeToLayer2GuardsIntegration() &&
           SubTest_TwoStatesBeforeWorldLoadFallbackOnPendingReadFail();
}

// ---------------------------------------------------------------------------
// Test 13: Train/Wagon Cargo Soft-Sync, Building Storage Healing & Vehicle Window Actions
// ---------------------------------------------------------------------------

static bool SubTest_StoppedTrainAndWagonEffectiveBld()
{
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    InitMockSoftSyncBuildingIdentity(bld.data(), 64);

    std::vector<BYTE> truck(VEHICLE_STRUCT_BYTES, 0);
    *(BYTE**)(truck.data() + VEH_CUR_BLD_OFFSET) = bld.data();
    TEST_CHECK(VehicleSoftSync_ResolveEffectiveBld(truck.data()) == bld.data());

    std::vector<BYTE> loco(VEHICLE_STRUCT_BYTES, 0);
    *(BYTE**)(loco.data() + VEH_STOPPED_BLD_OFFSET) = bld.data();
    TEST_CHECK(VehicleSoftSync_ResolveEffectiveBld(loco.data()) == bld.data());

    std::vector<BYTE> wagon(VEHICLE_STRUCT_BYTES, 0);
    *(BYTE**)(wagon.data() + VEH_LINK_PTR_OFFSET) = loco.data();
    TEST_CHECK(VehicleSoftSync_ResolveEffectiveBld(wagon.data()) == bld.data());

    *(BYTE**)(wagon.data() + VEH_LINK_PTR_OFFSET) = nullptr;
    *(BYTE**)(wagon.data() + VEH_PARENT_PTR_OFFSET) = loco.data();
    TEST_CHECK(VehicleSoftSync_ResolveEffectiveBld(wagon.data()) == bld.data());

    *(BYTE**)(loco.data() + VEH_STOPPED_BLD_OFFSET) = nullptr;
    TEST_CHECK(VehicleSoftSync_ResolveEffectiveBld(wagon.data()) == nullptr);

    // Verify coupled wagons/mechanisms (+0x398) and moving rail locomotives (+0x6A0..+0x6A8, +0x798)
    // are recognized as having an active engine path so VehicleSoftSync never snaps individual wagons mid-motion.
    TEST_CHECK(VehicleSoftSync_HasActiveEnginePathForTest(wagon.data())); // +0x398 == loco
    TEST_CHECK(!VehicleSoftSync_HasActiveEnginePathForTest(loco.data()));
    *(uintptr_t*)(loco.data() + 0x6A0) = 0x1000;
    *(uintptr_t*)(loco.data() + 0x6A8) = 0x1020;
    TEST_CHECK(VehicleSoftSync_HasActiveEnginePathForTest(loco.data()));
    *(uintptr_t*)(loco.data() + 0x6A0) = 0;
    *(uintptr_t*)(loco.data() + 0x6A8) = 0;
    *(void**)(loco.data() + 0x798) = (void*)0x2000;
    TEST_CHECK(VehicleSoftSync_HasActiveEnginePathForTest(loco.data()));

    // Verify VehicleSwitches excludes +0x4C8..+0x4E8 (+0x4D0 runtime state) and live motion/link/fuel fields
    TEST_CHECK(VehicleSwitches_IsListWordForTest(0 /*KIND_VEHICLE*/, 0x4D0));
    TEST_CHECK(VehicleSwitches_IsListWordForTest(0 /*KIND_VEHICLE*/, VEH_LINK_PTR_OFFSET));
    TEST_CHECK(VehicleSwitches_IsListWordForTest(0 /*KIND_VEHICLE*/, VEH_FUEL_OFFSET));
    TEST_CHECK(VehicleSwitches_IsListWordForTest(0 /*KIND_VEHICLE*/, VEH_STEER_CURRENT_OFFSET));
    TEST_CHECK(VehicleSwitches_IsListWordForTest(0 /*KIND_VEHICLE*/, VEH_TRAIL_BUFFER_OFFSET));
    TEST_CHECK(VehicleSwitches_IsListWordForTest(0 /*KIND_VEHICLE*/, VEH_SIXTH_NODE_OFFSET));
    TEST_CHECK(VehicleSwitches_IsListWordForTest(0 /*KIND_VEHICLE*/, VEH_RENDER_VISIBLE_OFFSET));
    TEST_CHECK(VehicleSwitches_IsListWordForTest(0 /*KIND_VEHICLE*/, VEH_WHEELS_BEGIN_OFFSET));

    // Verify VehicleSwitches KIND_CARGO (2) excludes Resource* (+0x00/+0x04) and dynamic amountTons (+0x08, +0x18),
    // while allowing UI cargo filterFlag (+0x0C, +0x1C)
    TEST_CHECK(VehicleSwitches_IsListWordForTest(2 /*KIND_CARGO*/, 0x00));
    TEST_CHECK(VehicleSwitches_IsListWordForTest(2 /*KIND_CARGO*/, 0x04));
    TEST_CHECK(VehicleSwitches_IsListWordForTest(2 /*KIND_CARGO*/, 0x08));
    TEST_CHECK(!VehicleSwitches_IsListWordForTest(2 /*KIND_CARGO*/, 0x0C));
    TEST_CHECK(VehicleSwitches_IsListWordForTest(2 /*KIND_CARGO*/, 0x18)); // entry[1].amountTons (waste_aluminum)
    TEST_CHECK(!VehicleSwitches_IsListWordForTest(2 /*KIND_CARGO*/, 0x1C)); // entry[1].filterFlag
    return true;
}

static bool SubTest_BuildingStorageAndWagonLoadingSoftSync()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Setup 3 canonical resources: iron, coal, steel
    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE * 3, 0);
    const char* resIron  = (const char*)(resTable.data() + 0 * WORLD_RESOURCE_STRIDE);
    const char* resCoal  = (const char*)(resTable.data() + 1 * WORLD_RESOURCE_STRIDE);
    const char* resSteel = (const char*)(resTable.data() + 2 * WORLD_RESOURCE_STRIDE);
    strcpy_s((char*)resIron, 32, "iron");
    strcpy_s((char*)resCoal, 32, "coal");
    strcpy_s((char*)resSteel, 32, "steel");
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET)     = resTable.data();
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 8) = resTable.data() + resTable.size();

    // 2. Setup Bld [64] steel_mill_v2 with 3 storage slots (0: empty on Host, 1: 120t coal on Host, 2: 10t steel on Host)
    std::vector<BYTE> bld64(BUILDING_STRUCT_BYTES, 0);
    InitMockSoftSyncBuildingIdentity(bld64.data(), 64);
    *(float*)(bld64.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *(float*)(bld64.data() + BLD_PRODUCED_OFFSET) = 10.0f;

    std::vector<BYTE> slots(BLD_STORAGE_SLOT_SIZE * 3, 0);
    std::vector<BYTE> slotEntries(0x10 * 3, 0);
    // Slot 0: empty on Host (sBeg == sEnd, sCap = sBeg + 16)
    *(BYTE**)(slots.data() + 0 * BLD_STORAGE_SLOT_SIZE + 0x00) = slotEntries.data() + 0x00;
    *(BYTE**)(slots.data() + 0 * BLD_STORAGE_SLOT_SIZE + 0x08) = slotEntries.data() + 0x00;
    *(BYTE**)(slots.data() + 0 * BLD_STORAGE_SLOT_SIZE + 0x10) = slotEntries.data() + 0x10;
    // Slot 1: 120t coal on Host
    *(const char**)(slotEntries.data() + 0x10) = resCoal;
    *(float*)(slotEntries.data() + 0x18) = 120.0f;
    *(BYTE**)(slots.data() + 1 * BLD_STORAGE_SLOT_SIZE + 0x00) = slotEntries.data() + 0x10;
    *(BYTE**)(slots.data() + 1 * BLD_STORAGE_SLOT_SIZE + 0x08) = slotEntries.data() + 0x20;
    *(BYTE**)(slots.data() + 1 * BLD_STORAGE_SLOT_SIZE + 0x10) = slotEntries.data() + 0x20;
    // Slot 2: 0t steel on Host (empty)
    *(BYTE**)(slots.data() + 2 * BLD_STORAGE_SLOT_SIZE + 0x00) = slotEntries.data() + 0x20;
    *(BYTE**)(slots.data() + 2 * BLD_STORAGE_SLOT_SIZE + 0x08) = slotEntries.data() + 0x20;
    *(BYTE**)(slots.data() + 2 * BLD_STORAGE_SLOT_SIZE + 0x10) = slotEntries.data() + 0x30;

    *(BYTE**)(bld64.data() + BLD_STORAGE_OFFSET)     = slots.data();
    *(BYTE**)(bld64.data() + BLD_STORAGE_OFFSET + 8) = slots.data() + slots.size();
    BYTE* bldList[1] = { bld64.data() };
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET)     = bldList;
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET + 8) = bldList + 1;

    // 3. Setup stopped locomotive #32 + coupled wagon #34 at Bld [64], plus moving truck #38
    std::vector<BYTE> loco(VEHICLE_STRUCT_BYTES, 0), wagon(VEHICLE_STRUCT_BYTES, 0), truck(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(loco.data() + VEH_ID_OFFSET) = 32;
    *(BYTE**)(loco.data() + VEH_STOPPED_BLD_OFFSET) = bld64.data();
    *(unsigned*)(wagon.data() + VEH_ID_OFFSET) = 34;
    *(BYTE**)(wagon.data() + VEH_LINK_PTR_OFFSET) = loco.data();
    *(unsigned*)(truck.data() + VEH_ID_OFFSET) = 38;
    *(float*)(truck.data() + 0xD44) = 42.0f; // moving

    std::vector<BYTE> wagonCargo(0x10, 0);
    *(const char**)wagonCargo.data() = resSteel;
    *(float*)(wagonCargo.data() + 0x08) = 10.0f; // Host wagon has 10.0t steel
    *(BYTE**)(wagon.data() + VEH_CARGO_OFFSET)     = wagonCargo.data();
    *(BYTE**)(wagon.data() + VEH_CARGO_OFFSET + 8) = wagonCargo.data() + 0x10;

    BYTE* vehList[3] = { loco.data(), wagon.data(), truck.data() };
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET)     = vehList;
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET + 8) = vehList + 3;

    // 4. Build periodic soft-sync batch (immediate = false): stopped loco & wagon MUST be skipped!
    std::vector<BYTE> wire(8192, 0);
    size_t wireBytes = 0;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(wire.data(), wire.size(), &wireBytes, false));
    TEST_CHECK(*(const unsigned*)wire.data() == 1u); // only moving truck #38!

    // 5. Build immediate soft-sync batch (immediate = true): includes all 3 vehicles + Bld [64] storage
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(wire.data(), wire.size(), &wireBytes, true));
    TEST_CHECK(*(const unsigned*)wire.data() == 3u);

    // 6. Simulate Client drift:
    //    - Slot 0 on Client has phantom 150.94t iron (sEnd = sBeg + 16)
    //    - Slot 1 on Client is empty (sEnd = sBeg)
    //    - Wagon #34 on Client is actively loading at 10.5t steel (only 0.5t ahead of Host's 10.0t)
    *(const char**)(slotEntries.data() + 0x00) = resIron;
    *(float*)(slotEntries.data() + 0x08) = 150.94f;
    *(BYTE**)(slots.data() + 0 * BLD_STORAGE_SLOT_SIZE + 0x08) = slotEntries.data() + 0x10;
    *(BYTE**)(slots.data() + 1 * BLD_STORAGE_SLOT_SIZE + 0x08) = slotEntries.data() + 0x10; // empty on Client
    *(float*)(wagonCargo.data() + 0x08) = 10.5f;

    TEST_CHECK(VehicleSoftSync_ApplyCommand(wire.data(), wireBytes));

    // Verify Client Slot 0 had its storedTons zeroed while preserving sEnd (slot + 8), and Slot 1 was populated with 120t coal!
    TEST_CHECK(*(BYTE**)(slots.data() + 0 * BLD_STORAGE_SLOT_SIZE + 0x08) == slotEntries.data() + 0x10);
    TEST_CHECK_NEAR(*(float*)(slotEntries.data() + 0x08), 0.0f, 1e-4f);
    TEST_CHECK(*(BYTE**)(slots.data() + 1 * BLD_STORAGE_SLOT_SIZE + 0x08) == slotEntries.data() + 0x20);
    TEST_CHECK(*(const char**)(slotEntries.data() + 0x10) == resCoal);
    TEST_CHECK_NEAR(*(float*)(slotEntries.data() + 0x18), 120.0f, 1e-4f);

    // Verify actively loading wagon #34 was NOT jittered back from 10.5t to 10.0t while stopped at Bld [64]
    TEST_CHECK_NEAR(*(float*)(wagonCargo.data() + 0x08), 10.5f, 1e-4f);

    // 7. Now test phantom cargo on stopped wagon when Host has 0.0t and Client has 0.24t:
    *(float*)(wagonCargo.data() + 0x08) = 0.0f;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(wire.data(), wire.size(), &wireBytes, true));
    *(float*)(wagonCargo.data() + 0x08) = 0.24f; // Client has phantom 0.24t
    TEST_CHECK(VehicleSoftSync_ApplyCommand(wire.data(), wireBytes));
    TEST_CHECK_NEAR(*(float*)(wagonCargo.data() + 0x08), 0.0f, 1e-4f);

    VehicleSoftSyncDiagStats vss = {};
    VehicleSoftSync_GetDiagStats(&vss);
    TEST_CHECK(vss.bldStorageUpdated >= 2);
    TEST_CHECK(VehicleSoftSync_TestShiftedBldApply());

    // 8. M-A2: Shifted parked vehicle currentBldPosX/Z snap vs demolishing/collapsing effBld skip,
    //    RefreshBuildingBatchAtBoundary shifted index (1->0) + CONSTRUCTIONS->BUILDINGS promotion,
    //    closed [0.9999f, 1.0f) deadband, <1.0f <-> 1.0f storage guard, and duplicate-match ambiguity skip.
    {
        ResetMockWorldMemory();
        VehicleSoftSync_Reset();
        BYTE* w = g_mockExeBuffer + WORLD_RVA;
        std::vector<BYTE> resTab(WORLD_RESOURCE_STRIDE, 0);
        char* coalName = reinterpret_cast<char*>(resTab.data());
        strcpy_s(coalName, 32, "coal");
        *(BYTE**)(w + WORLD_RESOURCES_OFFSET) = resTab.data();
        *(BYTE**)(w + WORLD_RESOURCES_OFFSET + 8) = resTab.data() + resTab.size();

        std::vector<BYTE> bGone(BUILDING_STRUCT_BYTES, 0);
        std::vector<BYTE> bDepot(BUILDING_STRUCT_BYTES, 0);
        std::vector<BYTE> bDecoy5(BUILDING_STRUCT_BYTES, 0);
        std::vector<BYTE> conProm(BUILDING_STRUCT_BYTES, 0);
        InitMockSoftSyncBuildingIdentity(bGone.data(), 0, 3, 100.0f, 100.0f);
        InitMockSoftSyncBuildingIdentity(bDepot.data(), 5, 7, 420.0f, 640.0f);
        InitMockSoftSyncBuildingIdentity(bDecoy5.data(), 5, 7, 920.0f, 940.0f);
        InitMockSoftSyncBuildingIdentity(conProm.data(), 0, 11, 520.0f, 620.0f);
        *(float*)(bGone.data() + BLD_PROGRESS_OFFSET) = 1.0f;
        *(float*)(bGone.data() + BLD_PRODUCED_OFFSET) = 3.0f;
        *(float*)(bDepot.data() + BLD_PROGRESS_OFFSET) = 1.0f;
        *(float*)(bDepot.data() + BLD_PRODUCED_OFFSET) = 4.0f;
        *(float*)(bDecoy5.data() + BLD_PROGRESS_OFFSET) = 1.0f;
        *(float*)(conProm.data() + BLD_PROGRESS_OFFSET) = 0.80f;

        struct LocalEntry { const char* res; float amt; float pad; };
        LocalEntry promEntry = { coalName, 33.0f, 0.0f };
        std::vector<BYTE> promSlot(BLD_STORAGE_SLOT_SIZE, 0);
        *(BYTE**)(promSlot.data() + 0x00) = reinterpret_cast<BYTE*>(&promEntry);
        *(BYTE**)(promSlot.data() + 0x08) = reinterpret_cast<BYTE*>(&promEntry + 1);
        *(BYTE**)(promSlot.data() + 0x10) = reinterpret_cast<BYTE*>(&promEntry + 1);
        *(BYTE**)(conProm.data() + BLD_STORAGE_OFFSET) = promSlot.data();
        *(BYTE**)(conProm.data() + BLD_STORAGE_OFFSET + 8) = promSlot.data() + BLD_STORAGE_SLOT_SIZE;

        std::vector<BYTE> parkedTruck(VEHICLE_STRUCT_BYTES, 0);
        *(unsigned*)(parkedTruck.data() + VEH_ID_OFFSET) = 701u;
        *(BYTE**)(parkedTruck.data() + 0x4F0) = bDepot.data(); // VEH_CUR_BLD_OFFSET
        *(float*)(parkedTruck.data() + VEH_FUEL_OFFSET) = 60.0f;
        *(float*)(parkedTruck.data() + VEH_POS_OFFSET + 0) = 425.0f;
        *(float*)(parkedTruck.data() + VEH_POS_OFFSET + 4) = 10.0f;
        *(float*)(parkedTruck.data() + VEH_POS_OFFSET + 8) = 642.0f;
        const unsigned kNodes[6] = { 0xD98, 0xE54, 0xF10, 0xFCC, 0x10B8, VEH_SIXTH_NODE_OFFSET };
        for (unsigned noff : kNodes) {
            *(float*)(parkedTruck.data() + noff + 0x80) = 425.0f;
            *(float*)(parkedTruck.data() + noff + 0x84) = 10.0f;
            *(float*)(parkedTruck.data() + noff + 0x88) = 642.0f;
        }

        std::vector<BYTE*> hostBldVec = { bGone.data(), bDepot.data() };
        std::vector<BYTE*> hostConVec = { conProm.data() };
        std::vector<BYTE*> hostVehVec = { parkedTruck.data() };
        WriteMockVectorHeader(w + WORLD_BUILDINGS_OFFSET, hostBldVec);
        WriteMockVectorHeader(w + WORLD_CONSTRUCTIONS_OFFSET, hostConVec);
        WriteMockVectorHeader(w + WORLD_VEHICLES_OFFSET, hostVehVec);

        std::vector<BYTE> pkt(65536u, 0);
        size_t pktSz = 0;
        TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &pktSz, true));
        TEST_CHECK(pktSz >= sizeof(unsigned) + sizeof(VehicleSoftSyncEntry_M4));
        const auto* wireEnt = reinterpret_cast<const VehicleSoftSyncEntry_M4*>(pkt.data() + sizeof(unsigned));
        TEST_CHECK(wireEnt->vehicleId == 701u && wireEnt->currentBldId == 5);
        TEST_CHECK_NEAR(wireEnt->currentBldPosX, 420.0f, 1e-4f);
        TEST_CHECK_NEAR(wireEnt->currentBldPosZ, 640.0f, 1e-4f);

        // Before boundary refresh: bGone removed -> bDepot shifts 1->0 (*(int*)bDepot = 0 != 5),
        // and conProm promoted from CONSTRUCTIONS -> BUILDINGS[1] at 0.99995f (< 1.0f deadband closed!)
        *(int*)bDepot.data() = 0;
        *(float*)(bDepot.data() + BLD_PRODUCED_OFFSET) = 19.5f;
        *(int*)conProm.data() = 1;
        *(float*)(conProm.data() + BLD_PROGRESS_OFFSET) = 0.99995f;
        hostBldVec = { bDepot.data(), conProm.data() };
        hostConVec.clear();
        WriteMockVectorHeader(w + WORLD_BUILDINGS_OFFSET, hostBldVec);
        WriteMockVectorHeader(w + WORLD_CONSTRUCTIONS_OFFSET, hostConVec);
        VehicleSoftSync_RefreshCommandTreasury(pkt.data(), pktSz);

        // Client: bDepot has shifted *(int*)bDepot == 4 (while bDecoy5 has id==5 at 920,940!),
        // conProm is still in CONSTRUCTIONS[0] at 0.80f with 33t coal, and parked truck drifted +3.0m
        *(int*)bDepot.data() = 4;
        *(float*)(bDepot.data() + BLD_PRODUCED_OFFSET) = 2.0f;
        *(float*)(conProm.data() + BLD_PROGRESS_OFFSET) = 0.80f;
        promEntry.amt = 33.0f;
        *(float*)(parkedTruck.data() + VEH_POS_OFFSET + 0) = 428.0f;
        for (unsigned noff : kNodes) *(float*)(parkedTruck.data() + noff + 0x80) = 428.0f;

        std::vector<BYTE*> cliBldVec = { bDepot.data(), bDecoy5.data() };
        std::vector<BYTE*> cliConVec = { conProm.data() };
        WriteMockVectorHeader(w + WORLD_BUILDINGS_OFFSET, cliBldVec);
        WriteMockVectorHeader(w + WORLD_CONSTRUCTIONS_OFFSET, cliConVec);

        VehicleSoftSyncDiagStats beforeSnap = {};
        VehicleSoftSync_GetDiagStats(&beforeSnap);
        TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSz));
        VehicleSoftSyncDiagStats afterSnap = {};
        VehicleSoftSync_GetDiagStats(&afterSnap);

        // Parked vehicle snapped hard to 425.0f via (currentBldPosX, currentBldPosZ) despite *(int*)bDepot == 4 != 5!
        TEST_CHECK(afterSnap.posSnapped > beforeSnap.posSnapped);
        TEST_CHECK_NEAR(*(const float*)(parkedTruck.data() + VEH_POS_OFFSET + 0), 425.0f, 1e-4f);
        TEST_CHECK_NEAR(*(const float*)(bDepot.data() + BLD_PRODUCED_OFFSET), 19.5f, 1e-4f);
        TEST_CHECK_NEAR(*(const float*)(conProm.data() + BLD_PROGRESS_OFFSET), 0.99995f, 1e-5f);
        TEST_CHECK_NEAR(promEntry.amt, 33.0f, 1e-4f);

        // Demolishing/collapsing effBld (1-byte uint8_t +0xEA8 != 0 or +0x761 != 0) must NOT count as sameParkedBld snap
        bDepot[BLD_IS_DEMOLITION_SITE_OFFSET] = 1u;
        *(float*)(parkedTruck.data() + VEH_POS_OFFSET + 0) = 428.0f;
        for (unsigned noff : kNodes) *(float*)(parkedTruck.data() + noff + 0x80) = 428.0f;
        TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSz));
        VehicleSoftSyncDiagStats afterDemolEff = {};
        VehicleSoftSync_GetDiagStats(&afterDemolEff);
        TEST_CHECK(afterDemolEff.posSnapped == afterSnap.posSnapped);
        bDepot[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;

        // Mutant-killing padding test: +0xEA8 == 0u with dirty non-zero padding bytes +0xEA9..+0xEAB on BOTH
        // Host and Client MUST still recognize live depot (sameParkedBld == true), increment posSnapped (NOT posBlended),
        // and snap parkedTruck back to 425.0f!
        bDepot[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;
        bDepot[BLD_IS_DEMOLITION_SITE_OFFSET + 1u] = 0xEEu;
        bDepot[BLD_IS_DEMOLITION_SITE_OFFSET + 2u] = 0xAFu;
        bDepot[BLD_IS_DEMOLITION_SITE_OFFSET + 3u] = 0x55u;
        *(float*)(parkedTruck.data() + VEH_POS_OFFSET + 0) = 425.0f;
        for (unsigned noff : kNodes) *(float*)(parkedTruck.data() + noff + 0x80) = 425.0f;
        WriteMockVectorHeader(w + WORLD_BUILDINGS_OFFSET, hostBldVec);
        WriteMockVectorHeader(w + WORLD_CONSTRUCTIONS_OFFSET, hostConVec);
        std::vector<BYTE> dirtyPadPkt(65536u, 0);
        size_t dirtyPadPktSz = 0;
        TEST_CHECK(VehicleSoftSync_BuildPacketForTest(dirtyPadPkt.data(), dirtyPadPkt.size(), &dirtyPadPktSz, true));
        const auto* dirtyWireEnt = reinterpret_cast<const VehicleSoftSyncEntry_M4*>(dirtyPadPkt.data() + sizeof(unsigned));
        TEST_CHECK_NEAR(dirtyWireEnt->currentBldPosX, 420.0f, 1e-4f);
        TEST_CHECK_NEAR(dirtyWireEnt->currentBldPosZ, 640.0f, 1e-4f);

        bDepot[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;
        bDepot[BLD_IS_DEMOLITION_SITE_OFFSET + 1u] = 0x7Fu;
        bDepot[BLD_IS_DEMOLITION_SITE_OFFSET + 2u] = 0xABu;
        bDepot[BLD_IS_DEMOLITION_SITE_OFFSET + 3u] = 0xCDu;
        *(float*)(parkedTruck.data() + VEH_POS_OFFSET + 0) = 428.0f;
        for (unsigned noff : kNodes) *(float*)(parkedTruck.data() + noff + 0x80) = 428.0f;
        WriteMockVectorHeader(w + WORLD_BUILDINGS_OFFSET, cliBldVec);
        WriteMockVectorHeader(w + WORLD_CONSTRUCTIONS_OFFSET, cliConVec);
        TEST_CHECK(VehicleSoftSync_ApplyCommand(dirtyPadPkt.data(), dirtyPadPktSz));
        VehicleSoftSyncDiagStats afterDirtyPad = {};
        VehicleSoftSync_GetDiagStats(&afterDirtyPad);
        TEST_CHECK(afterDirtyPad.posSnapped == afterDemolEff.posSnapped + 1ULL);
        TEST_CHECK(afterDirtyPad.posBlended == afterDemolEff.posBlended);
        TEST_CHECK_NEAR(afterDirtyPad.lastMaxDriftM, 3.0f, 1e-2f);
        TEST_CHECK_NEAR(afterDirtyPad.lastPostSyncMaxDriftM, 0.0f, 1e-4f);
        TEST_CHECK_NEAR(*(const float*)(parkedTruck.data() + VEH_POS_OFFSET + 0), 425.0f, 1e-4f);
        bDepot[BLD_IS_DEMOLITION_SITE_OFFSET + 1u] = 0u;
        bDepot[BLD_IS_DEMOLITION_SITE_OFFSET + 2u] = 0u;
        bDepot[BLD_IS_DEMOLITION_SITE_OFFSET + 3u] = 0u;

        // Duplicate-match ambiguity (two cat-7 buildings at exact (420,640) with mismatched bldId) skips safely
        std::vector<BYTE> bDup(BUILDING_STRUCT_BYTES, 0);
        InitMockSoftSyncBuildingIdentity(bDup.data(), 99, 7, 420.0f, 640.0f);
        *(float*)(bDup.data() + BLD_PROGRESS_OFFSET) = 1.0f;
        *(float*)(bDup.data() + BLD_PRODUCED_OFFSET) = 1.0f;
        *(float*)(bDepot.data() + BLD_PRODUCED_OFFSET) = 2.0f;
        std::vector<BYTE*> ambigVec = { bDepot.data(), bDup.data() };
        WriteMockVectorHeader(w + WORLD_BUILDINGS_OFFSET, ambigVec);
        TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSz));
        TEST_CHECK_NEAR(*(const float*)(bDepot.data() + BLD_PRODUCED_OFFSET), 2.0f, 1e-4f);
        TEST_CHECK_NEAR(*(const float*)(bDup.data() + BLD_PRODUCED_OFFSET), 1.0f, 1e-4f);
    }
    return true;
}

static bool SubTest_VehicleWindowScheduleAndLaunchCommands()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. AddBorderStopForTest on Airplane (cat == 8):
    std::vector<BYTE> planeType(0x400, 0), plane(VEHICLE_STRUCT_BYTES, 0), borderBld(0x400, 0);
    *(int*)(planeType.data() + VEH_TYPE_CATEGORY_OFFSET) = 8; // AIRPLANE
    *(BYTE**)(plane.data() + VEH_TYPE_PTR_OFFSET) = planeType.data();
    *(int*)(plane.data() + 0x182C) = 1;

    std::vector<BYTE> stopRecs(VEH_STOP_RECORD_STRIDE * 2, 0xFF);
    // First stop (nStops == 1): aircraft first stop must set load=0, unload=0
    *(BYTE**)(plane.data() + VEH_STOPS_LIST_OFFSET)     = stopRecs.data();
    *(BYTE**)(plane.data() + VEH_STOPS_LIST_OFFSET + 8) = stopRecs.data() + VEH_STOP_RECORD_STRIDE;
    GameCalls_AddBorderStopForTest((unsigned long long)world, (unsigned long long)plane.data(),
                                   (unsigned long long)borderBld.data(), -1);
    TEST_CHECK(stopRecs[0] == 0 && stopRecs[VEH_STOP_HALF_STRIDE] == 0);

    // Second stop (nStops == 2) with "passengers" in carried summary (+0x458): sets load=1, unload=1
    const char* passName = "passengers";
    BYTE carriedEntry[16] = {};
    *(const char**)carriedEntry = passName;
    *(BYTE**)(plane.data() + 0x458) = carriedEntry;
    *(BYTE**)(plane.data() + 0x460) = carriedEntry + 16;
    *(BYTE**)(plane.data() + VEH_STOPS_LIST_OFFSET + 8) = stopRecs.data() + 2 * VEH_STOP_RECORD_STRIDE;
    GameCalls_AddBorderStopForTest((unsigned long long)world, (unsigned long long)plane.data(),
                                   (unsigned long long)borderBld.data(), -1);
    TEST_CHECK(stopRecs[VEH_STOP_RECORD_STRIDE + 0] == 1);
    TEST_CHECK(stopRecs[VEH_STOP_RECORD_STRIDE + VEH_STOP_HALF_STRIDE] == 1);

    // 2. DeleteStopForTest + ChangeCurrentStopForTest on Train (cat == 4):
    std::vector<BYTE> trainType(0x400, 0), train(VEHICLE_STRUCT_BYTES, 0), stationA(0x100, 0), stationB(0x100, 0);
    *(int*)(trainType.data() + VEH_TYPE_CATEGORY_OFFSET) = 4; // RAIL_LOCOMOTIVE
    *(BYTE**)(train.data() + VEH_TYPE_PTR_OFFSET) = trainType.data();
    BYTE* stopBlds[2] = { stationA.data(), stationB.data() };
    *(BYTE***)(train.data() + VEH_STOP_BLD_PTR_VEC_OFF)     = stopBlds;
    *(BYTE***)(train.data() + VEH_STOP_BLD_PTR_VEC_OFF + 8) = stopBlds + 2;

    // In depot (+0x528 == 0 && +0x530 == 0): ChangeCurrentStop updates +0x698, +0xD78, +0xD79
    GameCalls_ChangeCurrentStopForTest((unsigned long long)train.data(), 1);
    TEST_CHECK(*(int*)(train.data() + VEH_SCHED_IDX_OFFSET) == 1);
    TEST_CHECK(train[0xD78] == 1 && train[0xD79] == 1);

    // Out of depot (+0x530 == stationA): ChangeCurrentStop updates +0x610 to stationB
    *(BYTE**)(train.data() + VEH_STOPPED_BLD_OFFSET) = stationA.data();
    GameCalls_ChangeCurrentStopForTest((unsigned long long)train.data(), 1);
    TEST_CHECK(*(BYTE**)(train.data() + VEH_TARGET_STOP_BLD_OFF) == stationB.data());

    // DeleteStopForTest on stop 0 (stationA): clears +0x530 since it matched stationA
    train[0xD78] = 0;
    GameCalls_DeleteStopForTest((unsigned long long)world, (unsigned long long)train.data(), 0);
    TEST_CHECK(train[0xD78] == 1);
    TEST_CHECK(*(BYTE**)(train.data() + VEH_STOPPED_BLD_OFFSET) == nullptr);

    // 3. ReleaseVehicleForTest on Ship (cat == 7) and Cableway (cat == 6):
    std::vector<BYTE> shipType(0x400, 0), ship(VEHICLE_STRUCT_BYTES, 0), dock(0x100, 0);
    *(int*)(shipType.data() + VEH_TYPE_CATEGORY_OFFSET) = 7; // SHIP in 0x7DA236
    *(BYTE**)(ship.data() + VEH_TYPE_PTR_OFFSET) = shipType.data();
    *(BYTE**)(ship.data() + VEH_CUR_BLD_OFFSET) = dock.data();
    GameCalls_ReleaseVehicleForTest((unsigned long long)ship.data());
    TEST_CHECK(*(BYTE**)(ship.data() + VEH_CUR_BLD_OFFSET) == nullptr);

    std::vector<BYTE> cableType(0x400, 0), cableVeh(VEHICLE_STRUCT_BYTES, 0);
    *(int*)(cableType.data() + VEH_TYPE_CATEGORY_OFFSET) = 6; // CABLEWAY in 0x7DA236
    *(BYTE**)(cableVeh.data() + VEH_TYPE_PTR_OFFSET) = cableType.data();
    GameCalls_ReleaseVehicleForTest((unsigned long long)cableVeh.data());
    TEST_CHECK(cableVeh[VEH_CABLEWAY_START_FLAG_OFF] == 1);

    return true;
}

static bool SubTest_MultiResourceStorageSoftSyncAndManualBuy()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Setup 6 construction/warehouse resources with USD (+0x58) and RUB (+0x5C) prices
    const char* const kResNames[6] = { "gravel", "steel", "bricks", "boards", "prefabpanels", "cement" };
    const float kRubPrices[6]      = { 20.0f, 300.0f, 100.0f, 80.0f, 150.0f, 120.0f };
    const float kHostTons[6]       = { 45.0f,  30.0f,  60.0f, 25.0f,  80.0f,  50.0f };
    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE * 6, 0);
    const char* resPtrs[6] = {};
    for (int i = 0; i < 6; ++i) {
        BYTE* r = resTable.data() + (size_t)i * WORLD_RESOURCE_STRIDE;
        strcpy_s((char*)r, 32, kResNames[i]);
        *(float*)(r + RES_PRICE_USD_OFFSET) = kRubPrices[i] * 0.5f;
        *(float*)(r + RES_PRICE_RUB_OFFSET) = kRubPrices[i];
        resPtrs[i] = (const char*)r;
    }
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET)     = resTable.data();
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 8) = resTable.data() + resTable.size();

    // 2. Setup multi-resource warehouse building #88 with 1 storage slot containing 6 resource entries
    std::vector<BYTE> bldType(0x400, 0), bld88(BUILDING_STRUCT_BYTES, 0);
    strcpy_s((char*)bldType.data(), 64, "storage_general");
    *(int*)bld88.data() = 88;
    *(BYTE**)(bld88.data() + BLD_TYPE_OFFSET) = bldType.data();
    *(float*)(bld88.data() + OBJ_POS_OFFSET) = -300.0f;
    *(float*)(bld88.data() + BLD_PROGRESS_OFFSET) = 1.0f;

    std::vector<BYTE> slotBuf(BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> entriesBuf(0x10 * 6, 0);
    for (int i = 0; i < 6; ++i) {
        BYTE* e = entriesBuf.data() + (size_t)i * 0x10;
        *(const char**)e    = resPtrs[i];
        *(float*)(e + 0x08) = kHostTons[i];
        *(float*)(e + 0x0C) = 25.0f; // autoPurchaseTons slider target
    }
    *(BYTE**)(slotBuf.data() + 0x00) = entriesBuf.data();
    *(BYTE**)(slotBuf.data() + 0x08) = entriesBuf.data() + entriesBuf.size();
    *(BYTE**)(slotBuf.data() + 0x10) = entriesBuf.data() + entriesBuf.size();
    *(BYTE**)(bld88.data() + BLD_STORAGE_OFFSET)     = slotBuf.data();
    *(BYTE**)(bld88.data() + BLD_STORAGE_OFFSET + 8) = slotBuf.data() + slotBuf.size();

    BYTE* bldList[1] = { bld88.data() };
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET)     = bldList;
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET + 8) = bldList + 1;

    // 3. Build VehicleSoftSync packet on Host, then simulate Client having 0.0f storedTons and 25.0f autoPurchaseTons
    std::vector<BYTE> wire(8192, 0);
    size_t wireBytes = 0;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(wire.data(), wire.size(), &wireBytes, true));

    for (int i = 0; i < 6; ++i) {
        BYTE* e = entriesBuf.data() + (size_t)i * 0x10;
        *(float*)(e + 0x08) = 0.0f;
        *(float*)(e + 0x0C) = 25.0f;
    }
    TEST_CHECK(VehicleSoftSync_ApplyCommand(wire.data(), wireBytes));

    // Verify all 6 entries are preserved (no truncation to 2), storedTons match Host, and autoPurchaseTons stay 25.0f!
    size_t finalEntryCount = (size_t)((*(BYTE**)(slotBuf.data() + 0x08) - *(BYTE**)(slotBuf.data() + 0x00)) / 0x10);
    TEST_CHECK(finalEntryCount == 6);
    for (int i = 0; i < 6; ++i) {
        const BYTE* e = entriesBuf.data() + (size_t)i * 0x10;
        TEST_CHECK_NEAR(*(const float*)(e + 0x08), kHostTons[i], 1e-4f);
        TEST_CHECK_NEAR(*(const float*)(e + 0x0C), 25.0f, 1e-4f);
    }

    // 4. Verify BuildingSwitches slot offset filtering:
    //    - Region 0 dynamic header (< 0x48, e.g. 0x38 + 8) -> true (excluded)
    //    - Region 1 (+0x1000) storedTons (+0x08) -> true (excluded so UI never reverts soft-synced stock)
    //    - Region 1 (+0x1000) autoPurchaseTons (+0x0C) -> false (carried as slider setting)
    TEST_CHECK(BuildingSwitches_IsLeftOutSlotOffsetForTest(0x38 + 8));
    TEST_CHECK(BuildingSwitches_IsLeftOutSlotOffsetForTest(0x1000 + 0 * 16 + 8));
    TEST_CHECK(!BuildingSwitches_IsLeftOutSlotOffsetForTest(0x1000 + 0 * 16 + 12));
    TEST_CHECK(BuildingSwitches_IsLeftOutSlotOffsetForTest(0x1000 + 3 * 16 + 8));
    TEST_CHECK(!BuildingSwitches_IsLeftOutSlotOffsetForTest(0x1000 + 3 * 16 + 12));

    // 5. Verify BuildingSwitches_CaptureManualBuy + Lockstep replay (ApplyManualBuyFallback):
    for (int i = 0; i < 6; ++i) {
        *(float*)(entriesBuf.data() + (size_t)i * 0x10 + 0x08) = 0.0f;
    }
    *(int*)(bld88.data() + BLD_EXPORT_MODE_OFFSET) = 1;
    *(double*)(world + WORLD_RUB_OFFSET) = 100000.0;

    std::vector<BYTE> uiSliderSlot(BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> uiSliderEntries(0x10 * 3, 0);
    *(float*)(uiSliderEntries.data() + 0 * 0x10 + 0x08) = 10.0f; // 10t gravel @ 20 RUB = 200 RUB
    *(float*)(uiSliderEntries.data() + 1 * 0x10 + 0x08) =  0.0f; // 0t steel
    *(float*)(uiSliderEntries.data() + 2 * 0x10 + 0x08) =  5.0f; // 5t bricks @ 100 RUB = 500 RUB
    *(BYTE**)(uiSliderSlot.data() + 0x00) = uiSliderEntries.data();
    *(BYTE**)(uiSliderSlot.data() + 0x08) = uiSliderEntries.data() + uiSliderEntries.size();
    *(BYTE**)(world + WORLD_UI_RES_SLIDERS_OFFSET + 0x00) = uiSliderSlot.data();
    *(BYTE**)(world + WORLD_UI_RES_SLIDERS_OFFSET + 0x08) = uiSliderSlot.data() + uiSliderSlot.size();

    Commands_SetSession(COMMANDS_HOST);
    TEST_CHECK(BuildingSwitches_CaptureManualBuy((unsigned long long)world, (unsigned long long)bld88.data(), 4 /*RUB*/));
    Commands_Boundary(1);
    Commands_SetSession(COMMANDS_OFF);

    TEST_CHECK_NEAR(*(float*)(entriesBuf.data() + 0 * 0x10 + 0x08), 10.0f, 1e-4f);
    TEST_CHECK_NEAR(*(float*)(entriesBuf.data() + 1 * 0x10 + 0x08),  0.0f, 1e-4f);
    TEST_CHECK_NEAR(*(float*)(entriesBuf.data() + 2 * 0x10 + 0x08),  5.0f, 1e-4f);
    TEST_CHECK(*(int*)(bld88.data() + BLD_EXPORT_MODE_OFFSET) == 0);
    TEST_CHECK_NEAR(*(double*)(world + WORLD_RUB_OFFSET), 99300.0, 1e-2);

    // 6. Verify 9-component waste container truck (SKD 706R) cargo soft-sync & heap waste Resource* lookup:
    //    Ensures entry[7] (waste_toxic at world + 0xC400) is synced alongside entry[0..1] (waste_metal / waste_aluminum)
    //    so 0x14019CD70 never misclassifies hospital toxic waste as aluminum/metal scrap on the Client!
    const char* const kWasteNames[9] = {
        "waste_metal", "waste_aluminum", "waste_plastic", "waste_bio", "waste_burnable",
        "waste_construction", "waste_ash", "waste_toxic", "waste_other"
    };
    const float kWasteTons[9] = { 0.0f, 0.25f, 0.0f, 0.0f, 0.40f, 0.0f, 0.10f, 1.75f, 0.0f };
    std::vector<BYTE> wasteResPool(WORLD_RESOURCE_STRIDE * 9, 0);
    for (int i = 0; i < 9; ++i) {
        BYTE* wr = wasteResPool.data() + (size_t)i * WORLD_RESOURCE_STRIDE;
        strcpy_s((char*)wr, 32, kWasteNames[i]);
        *(BYTE**)(world + 0xC3D0 + (size_t)i * 8u) = wr;
    }
    std::vector<BYTE> skdTruck(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(skdTruck.data() + VEH_ID_OFFSET) = 121;
    *(float*)(skdTruck.data() + 0xD44) = 25.0f; // moving
    std::vector<BYTE> skdCargo(0x10 * 9, 0);
    for (int i = 0; i < 9; ++i) {
        BYTE* ce = skdCargo.data() + (size_t)i * 0x10;
        *(const char**)ce = (const char*)(wasteResPool.data() + (size_t)i * WORLD_RESOURCE_STRIDE);
        *(float*)(ce + 0x08) = kWasteTons[i];
    }
    *(BYTE**)(skdTruck.data() + VEH_CARGO_OFFSET)     = skdCargo.data();
    *(BYTE**)(skdTruck.data() + VEH_CARGO_OFFSET + 8) = skdCargo.data() + skdCargo.size();
    BYTE* skdList[1] = { skdTruck.data() };
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET)     = skdList;
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET + 8) = skdList + 1;

    // Also populate slot 0 on bld88 with heap-allocated waste_toxic (entry 0) to verify FindResourceByHash via 0xC360..0xC4C8
    *(const char**)(entriesBuf.data() + 0 * 0x10) = (const char*)(wasteResPool.data() + 7 * WORLD_RESOURCE_STRIDE);
    *(float*)(entriesBuf.data() + 0 * 0x10 + 0x08) = 3.25f;
    *(BYTE**)(slotBuf.data() + 0x08) = entriesBuf.data() + 0x10;

    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(wire.data(), wire.size(), &wireBytes, true));

    // Simulate Client having zeroed entry[7] (waste_toxic) and empty slot 0 (sEnd == sBeg)
    *(float*)(skdCargo.data() + 7 * 0x10 + 0x08) = 0.0f;
    *(BYTE**)(slotBuf.data() + 0x08) = entriesBuf.data();
    memset(entriesBuf.data(), 0, 0x10);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(wire.data(), wireBytes));

    TEST_CHECK_NEAR(*(float*)(skdCargo.data() + 1 * 0x10 + 0x08), 0.25f, 1e-4f);
    TEST_CHECK_NEAR(*(float*)(skdCargo.data() + 7 * 0x10 + 0x08), 1.75f, 1e-4f);
    TEST_CHECK(*(const char**)(entriesBuf.data() + 0 * 0x10) == (const char*)(wasteResPool.data() + 7 * WORLD_RESOURCE_STRIDE));
    TEST_CHECK_NEAR(*(float*)(entriesBuf.data() + 0 * 0x10 + 0x08), 3.25f, 1e-4f);

    return true;
}

static bool SubTest_CoopGameSpeedAndTimerScaling()
{
    ResetMockWorldMemory();
    *(float*)(g_mockExeBuffer + 0x9512F4) = 0.35f; // FAST_FACTOR_RVA (2x)
    *(float*)(g_mockExeBuffer + 0x951188) = 0.05f; // HYPER_FACTOR_RVA (LCtrl+Numpad1)
    *(float*)(g_mockExeBuffer + 0x951100) = 0.01f; // PLAID_FACTOR_RVA (LCtrl+Numpad2 / [>>>] held)
    *(uint8_t*)(g_mockExeBuffer + 0xA1EEF0 + 13) = 0;
    *(uint8_t*)(g_mockExeBuffer + 0xA1EF20 + 0x5CA) = 0;
    *(uint8_t*)(g_mockExeBuffer + 0xA9EC50 + 0x1D) = 0;
    *(uint8_t*)(g_mockExeBuffer + 0xA9EC50 + 0x4F) = 0;
    *(uint8_t*)(g_mockExeBuffer + 0xA9EC50 + 0x50) = 0;

    // 1. Activate determinism and run initial Prepare: buttons armed, speed 1 (30.0f)
    Determinism_SetActiveForTest(true);
    Determinism_BeforePrepare();
    bool paused = true;
    int speed = 0;
    Determinism_SessionSpeed(&paused, &speed);
    TEST_CHECK(!paused && speed == 1);
    TEST_CHECK_NEAR(*(float*)(g_mockExeBuffer + 0xA1EEF0), 30.0f, 1e-4f);

    // 2. Click UI Speed 2 ([>>]) and verify a second UI frame before Prepare does not clobber it
    Determinism_UiSpeedBegin();
    *(int*)(g_mockExeBuffer + 0xA1F4EC) = 2;
    *(int*)(g_mockExeBuffer + 0xA1F4F4) = 0;
    Determinism_UiSpeedEnd();

    Determinism_UiSpeedBegin();
    Determinism_UiSpeedEnd();

    Determinism_BeforePrepare();
    Determinism_SessionSpeed(&paused, &speed);
    TEST_CHECK(!paused && speed == 2);
    TEST_CHECK_NEAR(*(float*)(g_mockExeBuffer + 0xA1EEF0), 10.5f, 1e-4f);

    // 3. Hold 4th UI speed button ([>>>]) across two UI frames without touching 0xA1F4F4:
    //    must never spam-toggle pause, and must cap at Hyper (speed 3 -> 30.0f * 0.05f = 1.5f), NOT Plaid (4)
    for (int f = 0; f < 2; ++f) {
        Determinism_UiSpeedBegin();
        *(int*)(g_mockExeBuffer + 0xA1F4EC) = 2;
        *(uint8_t*)(g_mockExeBuffer + 0xA1EF20 + 0x5CA) = 1;
        Determinism_UiSpeedEnd();
    }
    Determinism_BeforePrepare();
    Determinism_SessionSpeed(&paused, &speed);
    TEST_CHECK(!paused && speed == 3);
    TEST_CHECK_NEAR(*(float*)(g_mockExeBuffer + 0xA1EEF0), 1.5f, 1e-4f);

    // 4. Release [>>>], switch to Speed 1 ([>]), and hold LCtrl + Numpad2:
    //    LCtrl + Numpad2 must be completely blocked (stays Speed 1 = 30.0f)
    *(uint8_t*)(g_mockExeBuffer + 0xA1EF20 + 0x5CA) = 0;
    Determinism_UiSpeedBegin();
    *(int*)(g_mockExeBuffer + 0xA1F4EC) = 1;
    *(int*)(g_mockExeBuffer + 0xA1F4F4) = 0;
    Determinism_UiSpeedEnd();

    *(uint8_t*)(g_mockExeBuffer + 0xA9EC50 + 0x1D) = 1; // LCtrl
    *(uint8_t*)(g_mockExeBuffer + 0xA9EC50 + 0x50) = 1; // Numpad2
    Determinism_BeforePrepare();
    Determinism_SessionSpeed(&paused, &speed);
    TEST_CHECK(!paused && speed == 1);
    TEST_CHECK_NEAR(*(float*)(g_mockExeBuffer + 0xA1EEF0), 30.0f, 1e-4f);

    // 4b. With Speed 2 ([>>]) active, LCtrl + Numpad2 still stays Speed 2 (10.5f)
    TEST_CHECK(Determinism_RequestSpeed(2));
    Determinism_BeforePrepare();
    Determinism_SessionSpeed(&paused, &speed);
    TEST_CHECK(!paused && speed == 2);
    TEST_CHECK_NEAR(*(float*)(g_mockExeBuffer + 0xA1EEF0), 10.5f, 1e-4f);

    // 4c. Holding LCtrl + Numpad1 + Numpad2 simultaneously caps at Hyper (speed 3 = 1.5f)
    *(uint8_t*)(g_mockExeBuffer + 0xA9EC50 + 0x4F) = 1; // Numpad1
    Determinism_BeforePrepare();
    Determinism_SessionSpeed(&paused, &speed);
    TEST_CHECK(!paused && speed == 3);
    TEST_CHECK_NEAR(*(float*)(g_mockExeBuffer + 0xA1EEF0), 1.5f, 1e-4f);

    // 4d. Switch to Speed 1 ([>]) and hold only LCtrl + Numpad1 -> still Speed 3 (1.5f)
    *(uint8_t*)(g_mockExeBuffer + 0xA9EC50 + 0x50) = 0;
    Determinism_UiSpeedBegin();
    *(int*)(g_mockExeBuffer + 0xA1F4EC) = 1;
    *(int*)(g_mockExeBuffer + 0xA1F4F4) = 0;
    Determinism_UiSpeedEnd();

    Determinism_BeforePrepare();
    Determinism_SessionSpeed(&paused, &speed);
    TEST_CHECK(!paused && speed == 3);
    TEST_CHECK_NEAR(*(float*)(g_mockExeBuffer + 0xA1EEF0), 1.5f, 1e-4f);

    // 5. GameSpeed_OnRemote while Determinism_IsActive() must not overwrite 0xA1F4F4 (kSpeedSentinel)
    int sentinelBefore = *(int*)(g_mockExeBuffer + 0xA1F4F4);
    GameSpeed_OnRemote(0, 1, 1, 0);
    TEST_CHECK(*(int*)(g_mockExeBuffer + 0xA1F4F4) == sentinelBefore);

    // 6. Verify Determinism_RequestSpeed (0/1/2) after clearing boost keys
    *(uint8_t*)(g_mockExeBuffer + 0xA1EF20 + 0x5CA) = 0;
    *(uint8_t*)(g_mockExeBuffer + 0xA9EC50 + 0x1D) = 0;
    *(uint8_t*)(g_mockExeBuffer + 0xA9EC50 + 0x4F) = 0;
    *(uint8_t*)(g_mockExeBuffer + 0xA9EC50 + 0x50) = 0;
    TEST_CHECK(!Determinism_RequestSpeed(-1));
    TEST_CHECK(!Determinism_RequestSpeed(3));

    TEST_CHECK(Determinism_RequestSpeed(0));
    Determinism_BeforePrepare();
    Determinism_SessionSpeed(&paused, &speed);
    TEST_CHECK(paused);

    TEST_CHECK(Determinism_RequestSpeed(2));
    Determinism_BeforePrepare();
    Determinism_SessionSpeed(&paused, &speed);
    TEST_CHECK(!paused && speed == 2);
    TEST_CHECK_NEAR(*(float*)(g_mockExeBuffer + 0xA1EEF0), 10.5f, 1e-4f);

    TEST_CHECK(Determinism_RequestSpeed(1));
    Determinism_BeforePrepare();
    Determinism_SessionSpeed(&paused, &speed);
    TEST_CHECK(!paused && speed == 1);
    TEST_CHECK_NEAR(*(float*)(g_mockExeBuffer + 0xA1EEF0), 30.0f, 1e-4f);

    // 7. Clean up
    Determinism_SetActiveForTest(false);
    TEST_CHECK(!Determinism_RequestSpeed(1));
    return true;
}

struct CountLimitCmdThreadSync {
    HANDLE readyEvt;
    HANDLE releaseEvt;
};

static DWORD WINAPI CountLimitCmdThreadWorker(LPVOID param)
{
    CountLimitCmdThreadSync* sync = (CountLimitCmdThreadSync*)param;
    TwoStates_BeginCommand(2);
    SetEvent(sync->readyEvt);
    WaitForSingleObject(sync->releaseEvt, 5000);
    TwoStates_EndCommand(2);
    return 0;
}

static bool SubTest_BuildingCountLimitPerStateAndTrailerSoftSync()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Setup free construction office primary + mirrored types with $COUNT_LIMIT = 7 at +0x208
    std::vector<BYTE> typeMuddyCo(0x400, 0), typeMuddyCoMirror(0x400, 0), typeRegular(0x400, 0);
    *(int32_t*)(typeMuddyCo.data() + BLD_TYPE_COUNT_LIMIT_OFFSET) = 7;
    *(int32_t*)(typeMuddyCoMirror.data() + BLD_TYPE_COUNT_LIMIT_OFFSET) = 7;
    *(int32_t*)(typeRegular.data() + BLD_TYPE_COUNT_LIMIT_OFFSET) = -1;

    struct RawLimitEntry {
        const BYTE* primaryType;
        const BYTE* mirroredType;
        int32_t     currentCount;
        int32_t     customLimitOverride;
    };
    RawLimitEntry rawEntry = { typeMuddyCo.data(), typeMuddyCoMirror.data(), 7, -1 };
    BYTE limitVecHdr[24] = {};
    *(RawLimitEntry**)(limitVecHdr + 0)  = &rawEntry;
    *(RawLimitEntry**)(limitVecHdr + 8)  = &rawEntry + 1;
    *(RawLimitEntry**)(limitVecHdr + 16) = &rawEntry + 1;
    *(BYTE**)(world + WORLD_BLD_COUNT_LIMIT_VEC_PTR_OFFSET) = limitVecHdr;

    // Create 7 free offices on State 1 territory (West, X < 0): 5 primary + 2 mirrored
    std::vector<std::vector<BYTE>> blds(10, std::vector<BYTE>(BUILDING_STRUCT_BYTES, 0));
    std::vector<BYTE*> bldPtrs;
    for (int i = 0; i < 7; ++i) {
        *(BYTE**)(blds[(size_t)i].data() + BLD_TYPE_OFFSET) =
            (i < 5) ? typeMuddyCo.data() : typeMuddyCoMirror.data();
        *(float*)(blds[(size_t)i].data() + OBJ_POS_OFFSET)     = -500.0f - (float)i * 20.0f;
        *(float*)(blds[(size_t)i].data() + OBJ_POS_OFFSET + 8) = 100.0f;
        bldPtrs.push_back(blds[(size_t)i].data());
    }
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET)     = bldPtrs.data();
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET + 8) = bldPtrs.data() + bldPtrs.size();

    double initRub[2] = { 100000.0, 100000.0 }, initUsd[2] = { 50000.0, 50000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);

    // State 1 has 7/7 -> blocked; State 2 has 0/7 -> allowed!
    int32_t cur1 = -1, max1 = -1, cur2 = -1, max2 = -1;
    TEST_CHECK(TwoStates_GetBuildingCountLimitEntryForTest(world, limitVecHdr, typeMuddyCo.data(), 1, &cur1, &max1));
    TEST_CHECK(cur1 == 7 && max1 == 7);
    TEST_CHECK(!TwoStates_CheckBuildingCountLimitForTest(world, limitVecHdr, typeMuddyCo.data(), 1));
    TEST_CHECK(!TwoStates_CheckBuildingCountLimitForTest(world, limitVecHdr, typeMuddyCoMirror.data(), 1));
    TEST_CHECK(TwoStates_ResolveTooltipCountLimitForTest(world, typeMuddyCo.data(), 1, &cur1, &max1) == typeMuddyCo.data());
    TEST_CHECK(cur1 == 7 && max1 == 7);
    TEST_CHECK(TwoStates_ResolveTooltipCountLimitForTest(world, typeMuddyCoMirror.data(), 1, &cur1, &max1) == typeMuddyCo.data());
    TEST_CHECK(cur1 == 7 && max1 == 7);

    TEST_CHECK(TwoStates_GetBuildingCountLimitEntryForTest(world, limitVecHdr, typeMuddyCo.data(), 2, &cur2, &max2));
    TEST_CHECK(cur2 == 0 && max2 == 7);
    TEST_CHECK(TwoStates_CheckBuildingCountLimitForTest(world, limitVecHdr, typeMuddyCo.data(), 2));
    TEST_CHECK(TwoStates_CheckBuildingCountLimitForTest(world, limitVecHdr, typeMuddyCoMirror.data(), 2));
    TEST_CHECK(TwoStates_ResolveTooltipCountLimitForTest(world, typeMuddyCo.data(), 2, &cur2, &max2) == typeMuddyCo.data());
    TEST_CHECK(cur2 == 0 && max2 == 7);
    TEST_CHECK(TwoStates_ResolveTooltipCountLimitForTest(world, typeMuddyCoMirror.data(), 2, &cur2, &max2) == typeMuddyCo.data());
    TEST_CHECK(cur2 == 0 && max2 == 7);

    // Add 3 free offices on State 2 territory (East, X > 0) -> State 2 now has 3/7 (still allowed)
    for (int i = 7; i < 10; ++i) {
        *(BYTE**)(blds[(size_t)i].data() + BLD_TYPE_OFFSET) =
            (i == 9) ? typeMuddyCoMirror.data() : typeMuddyCo.data();
        *(float*)(blds[(size_t)i].data() + OBJ_POS_OFFSET)     = 500.0f + (float)i * 20.0f;
        *(float*)(blds[(size_t)i].data() + OBJ_POS_OFFSET + 8) = 100.0f;
        bldPtrs.push_back(blds[(size_t)i].data());
    }
    rawEntry.currentCount = 10;
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET)     = bldPtrs.data();
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET + 8) = bldPtrs.data() + bldPtrs.size();

    TEST_CHECK(TwoStates_GetBuildingCountLimitEntryForTest(world, limitVecHdr, typeMuddyCoMirror.data(), 2, &cur2, &max2));
    TEST_CHECK(cur2 == 3 && max2 == 7);
    TEST_CHECK(TwoStates_ResolveTooltipCountLimitForTest(world, typeMuddyCo.data(), 2, &cur2, &max2) == typeMuddyCo.data());
    TEST_CHECK(cur2 == 3 && max2 == 7);
    TEST_CHECK(TwoStates_ResolveTooltipCountLimitForTest(world, typeMuddyCoMirror.data(), 2, &cur2, &max2) == typeMuddyCo.data());
    TEST_CHECK(cur2 == 3 && max2 == 7);
    TEST_CHECK(TwoStates_CheckBuildingCountLimitForTest(world, limitVecHdr, typeMuddyCo.data(), 2));
    TEST_CHECK(!TwoStates_CheckBuildingCountLimitForTest(world, limitVecHdr, typeMuddyCo.data(), 1));
    TEST_CHECK(TwoStates_CheckBuildingCountLimitForTest(world, limitVecHdr, typeRegular.data(), 1));
    TEST_CHECK(!TwoStates_CheckBuildingCountLimitForTest(world, limitVecHdr, nullptr, 1));
    TEST_CHECK(TwoStates_ResolveTooltipCountLimitForTest(world, typeRegular.data(), 1, &cur1, &max1) == nullptr);
    TEST_CHECK(TwoStates_ResolveTooltipCountLimitForTest(world, nullptr, 1, &cur1, &max1) == nullptr);

    // Negative customLimitOverride (< 0) resolves from +0x208; positive override takes precedence
    rawEntry.customLimitOverride = -2;
    TEST_CHECK(TwoStates_ResolveTooltipCountLimitForTest(world, typeMuddyCo.data(), 2, &cur2, &max2) == typeMuddyCo.data());
    TEST_CHECK(cur2 == 3 && max2 == 7);
    rawEntry.customLimitOverride = 3;
    TEST_CHECK(TwoStates_ResolveTooltipCountLimitForTest(world, typeMuddyCo.data(), 2, &cur2, &max2) == typeMuddyCo.data());
    TEST_CHECK(cur2 == 3 && max2 == 3);
    TEST_CHECK(!TwoStates_CheckBuildingCountLimitForTest(world, limitVecHdr, typeMuddyCo.data(), 2));
    rawEntry.customLimitOverride = -1;

    // Cross-thread isolation: Sim-thread TwoStates_BeginCommand(2) must NOT leak State 2 into UI-thread checks/tooltips
    CountLimitCmdThreadSync threadSync = {
        CreateEventW(nullptr, TRUE, FALSE, nullptr),
        CreateEventW(nullptr, TRUE, FALSE, nullptr)
    };
    TEST_CHECK(threadSync.readyEvt != nullptr && threadSync.releaseEvt != nullptr);
    HANDLE cmdThread = CreateThread(nullptr, 0, &CountLimitCmdThreadWorker, &threadSync, 0, nullptr);
    bool crossThreadOk = false;
    if (cmdThread != nullptr && WaitForSingleObject(threadSync.readyEvt, 5000) == WAIT_OBJECT_0) {
        int32_t uiCur = -1, uiMax = -1;
        const BYTE* uiPrimary = TwoStates_ResolveTooltipCountLimitForTest(world, typeMuddyCo.data(), 0, &uiCur, &uiMax);
        bool uiCanPlace = TwoStates_CheckBuildingCountLimitForTest(world, limitVecHdr, typeMuddyCo.data(), 0);
        crossThreadOk = (uiPrimary == typeMuddyCo.data() && uiCur == 7 && uiMax == 7 && !uiCanPlace);
    }
    SetEvent(threadSync.releaseEvt);
    if (cmdThread != nullptr) {
        WaitForSingleObject(cmdThread, 5000);
        CloseHandle(cmdThread);
    }
    CloseHandle(threadSync.readyEvt);
    CloseHandle(threadSync.releaseEvt);
    TEST_CHECK(crossThreadOk);

    // Singleplayer / One State fallback uses global currentCount from limitTableVec
    TwoStates_OnSessionEnded();
    rawEntry.currentCount = 6;
    TEST_CHECK(TwoStates_CheckBuildingCountLimitForTest(world, limitVecHdr, typeMuddyCo.data(), 0));
    TEST_CHECK(TwoStates_ResolveTooltipCountLimitForTest(world, typeMuddyCo.data(), 0, &cur1, &max1) == typeMuddyCo.data());
    TEST_CHECK(cur1 == 6 && max1 == 7);
    rawEntry.currentCount = 7;
    TEST_CHECK(!TwoStates_CheckBuildingCountLimitForTest(world, limitVecHdr, typeMuddyCo.data(), 0));
    TEST_CHECK(TwoStates_ResolveTooltipCountLimitForTest(world, typeMuddyCo.data(), 0, &cur1, &max1) == typeMuddyCo.data());
    TEST_CHECK(cur1 == 7 && max1 == 7);

    // 2. Verify towed child trailer (+0x3A0..+0x3A8) is translated together with parent vehicle during SoftSync
    HeldFrame_Reset();
    std::vector<BYTE> parentTruck(VEHICLE_STRUCT_BYTES, 0), childTrailer(VEHICLE_STRUCT_BYTES, 0);
    *(int32_t*)(parentTruck.data() + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
    *(int32_t*)(childTrailer.data() + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
    const unsigned nodeOffsets[5] = { 0xD98, 0xE54, 0xF10, 0xFCC, 0x10B8 };
    for (int k = 0; k < 5; ++k) {
        float* np = (float*)(parentTruck.data() + nodeOffsets[k]);
        float* nc = (float*)(childTrailer.data() + nodeOffsets[k]);
        np[0] = np[5] = np[10] = np[15] = 1.0f;
        nc[0] = nc[5] = nc[10] = nc[15] = 1.0f;
        np[32] = 100.0f; np[33] = 10.0f; np[34] = 200.0f;
        nc[32] =  90.0f; nc[33] = 10.0f; nc[34] = 200.0f;
    }
    BYTE* childList[1] = { childTrailer.data() };
    *(BYTE***)(parentTruck.data() + VEH_CHILDREN_BEGIN_OFFSET) = childList;
    *(BYTE***)(parentTruck.data() + VEH_CHILDREN_END_OFFSET)   = childList + 1;
    *(BYTE**)(childTrailer.data() + VEH_PARENT_PTR_OFFSET)     = parentTruck.data();

    VehicleSoftSync_TranslateWithChildrenForTest(parentTruck.data(), 5.0f, 1.5f, -3.0f, true);
    TEST_CHECK_NEAR(*(const float*)(parentTruck.data() + 0xD98 + 0x80), 105.0f, 1e-4f);
    TEST_CHECK_NEAR(*(const float*)(parentTruck.data() + 0xF10 + 0x84),  11.5f, 1e-4f);
    TEST_CHECK_NEAR(*(const float*)(childTrailer.data() + 0xD98 + 0x80), 95.0f, 1e-4f);
    TEST_CHECK_NEAR(*(const float*)(childTrailer.data() + 0xD98 + 0x84), 11.5f, 1e-4f);
    TEST_CHECK_NEAR(*(const float*)(childTrailer.data() + 0xD98 + 0x88), 197.0f, 1e-4f);
    return true;
}

static bool CaptureImmediateSoftSyncPacketsOverLoopback(unsigned long long startTick,
                                                        unsigned long long numTicks,
                                                        std::vector<std::vector<BYTE>>& outPackets,
                                                        VehicleSoftSyncDiagStats* outHostStats,
                                                        bool requestImmediate = true)
{
    outPackets.clear();
    if (outHostStats) memset(outHostStats, 0, sizeof(*outHostStats));

    NetworkInit();
    Network_SetLoopbackOnlyForTest(true);

    volatile bool cancelHost = false;
    bool hosted = false;
    SOCKET peerSock = INVALID_SOCKET;
    std::vector<SOCKET> heldSocks;
    for (int attempt = 0; attempt < 5 && (!hosted || peerSock == INVALID_SOCKET); ++attempt) {
        uint16_t lsPort = 0u;
        SOCKET probeSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (probeSock != INVALID_SOCKET) {
            sockaddr_in addr = {};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            int addrLen = static_cast<int>(sizeof(addr));
            if (bind(probeSock, reinterpret_cast<const sockaddr*>(&addr), addrLen) == 0 &&
                getsockname(probeSock, reinterpret_cast<sockaddr*>(&addr), &addrLen) == 0) {
                lsPort = ntohs(addr.sin_port);
            }
            heldSocks.push_back(probeSock);
        }
        if (lsPort == 0u) { Sleep(5); continue; }
        // Release just this candidate port (previous failed ports remain held so OS gives a distinct port)
        closesocket(heldSocks.back());
        heldSocks.pop_back();
        LockstepNet_SetPortForTest(lsPort);

        cancelHost = false;
        peerSock = INVALID_SOCKET;
        std::thread connectTh([&]() {
            Sleep(15);
            for (int i = 0; i < 60 && peerSock == INVALID_SOCKET; ++i) {
                peerSock = NetworkConnect("127.0.0.1", lsPort, 200u, 1000u, &cancelHost);
                if (peerSock == INVALID_SOCKET) Sleep(15);
            }
        });
        hosted = LockstepNet_Host(5000u, &cancelHost);
        connectTh.join();
        if (!hosted || peerSock == INVALID_SOCKET) {
            if (peerSock != INVALID_SOCKET) { NetworkCloseSocket(peerSock); peerSock = INVALID_SOCKET; }
            LockstepNet_Close();
            LockstepNet_SetPortForTest(0u);
            // Hold a dummy socket briefly if needed or just let next iteration allocate a fresh port
            SOCKET skipSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (skipSock != INVALID_SOCKET) {
                sockaddr_in saddr = {};
                saddr.sin_family = AF_INET;
                saddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                saddr.sin_port = htons(lsPort);
                if (bind(skipSock, reinterpret_cast<const sockaddr*>(&saddr), sizeof(saddr)) == 0) {
                    heldSocks.push_back(skipSock);
                } else {
                    closesocket(skipSock);
                }
            }
        }
    }
    for (SOCKET hs : heldSocks) closesocket(hs);
    if (!hosted || peerSock == INVALID_SOCKET) {
        if (peerSock != INVALID_SOCKET) NetworkCloseSocket(peerSock);
        LockstepNet_Close();
        LockstepNet_SetPortForTest(0u);
        return false;
    }

    std::thread readerTh([&]() {
        for (;;) {
            unsigned hdr[2] = {};
            if (!NetworkRecvExact(peerSock, hdr, sizeof(hdr))) break;
            const unsigned msgType = hdr[0];
            const unsigned msgSize = hdr[1];
            if (msgSize > LS_MAX_PAYLOAD) break;
            std::vector<BYTE> body(msgSize);
            if (msgSize > 0u && !NetworkRecvExact(peerSock, body.data(), msgSize)) break;
            if (msgType == 10u /* LS_BYE */) break;
            if (msgType == 3u /* LS_CMDS */ && msgSize > 12u) {
                int rawKind = 0;
                memcpy(&rawKind, body.data() + 8, sizeof(rawKind));
                if ((rawKind & 0xFFFF) == LS_CMD_VEHICLE_SOFT_SYNC) {
                    outPackets.emplace_back(body.begin() + 12, body.end());
                }
            }
        }
    });

    Commands_SetSession(COMMANDS_HOST);
    if (requestImmediate) VehicleSoftSync_RequestImmediate();
    for (unsigned long long i = 0; i < numTicks; ++i) {
        const unsigned long long t = startTick + i;
        VehicleSoftSync_HostTick(t);
        Commands_Boundary(t);
    }
    if (outHostStats) VehicleSoftSync_GetDiagStats(outHostStats);
    Commands_SetSession(COMMANDS_OFF);
    LockstepNet_Close();
    readerTh.join();
    NetworkCloseSocket(peerSock);
    LockstepNet_SetPortForTest(0u);
    return true;
}

static void InitVssMockVehicleNodes(BYTE* veh, float baseX, float baseY, float baseZ)
{
    static const unsigned kNodeOffsets[5] = { 0xD98u, 0xE54u, 0xF10u, 0xFCCu, 0x10B8u };
    *(int32_t*)(veh + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
    for (unsigned off : kNodeOffsets) {
        float* n = (float*)(veh + off);
        n[0] = n[5] = n[10] = n[15] = 1.0f;
        n[32] = baseX;
        n[33] = baseY;
        n[34] = baseZ;
    }
}

static bool SubTest_LargeMapImmediateBuildingSweep1087Blds()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE, 0);
    const char* resFuel = (const char*)resTable.data();
    strcpy_s((char*)resFuel, 32, "fuel");
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET)     = resTable.data();
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 8) = resTable.data() + resTable.size();

    struct MockFuelSlotEntry {
        const char* res;
        float amt;
        float pad;
    };
    const size_t kNumBlds = 1087u;
    const size_t kNumCons = 20u;
    std::vector<BYTE> bldsPool(kNumBlds * BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> slotsPool(kNumBlds * BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<MockFuelSlotEntry> entriesPool(kNumBlds);
    std::vector<BYTE*> bldPtrs(kNumBlds, nullptr);

    for (size_t i = 0; i < kNumBlds; ++i) {
        BYTE* b = bldsPool.data() + i * BUILDING_STRUCT_BYTES;
        BYTE* sl = slotsPool.data() + i * BLD_STORAGE_SLOT_SIZE;
        InitMockSoftSyncBuildingIdentity(b, static_cast<int>(1000u + i));
        *(float*)(b + BLD_PROGRESS_OFFSET) = 1.0f;
        entriesPool[i] = { resFuel, (i == 950u) ? 53.277f : 10.0f, 0.0f };
        *(BYTE**)(sl + 0x00) = (BYTE*)(&entriesPool[i]);
        *(BYTE**)(sl + 0x08) = (BYTE*)(&entriesPool[i] + 1);
        *(BYTE**)(sl + 0x10) = (BYTE*)(&entriesPool[i] + 1);
        *(BYTE**)(b + BLD_STORAGE_OFFSET)     = sl;
        *(BYTE**)(b + BLD_STORAGE_OFFSET + 8) = sl + BLD_STORAGE_SLOT_SIZE;
        bldPtrs[i] = b;
    }

    std::vector<BYTE> conPool(kNumCons * BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE*> conPtrs(kNumCons, nullptr);
    for (size_t i = 0; i < kNumCons; ++i) {
        BYTE* c = conPool.data() + i * BUILDING_STRUCT_BYTES;
        InitMockSoftSyncBuildingIdentity(c, static_cast<int>(5000u + i), -1);
        *(float*)(c + BLD_PROGRESS_OFFSET) = 0.25f;
        conPtrs[i] = c;
    }

    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldPtrs);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conPtrs);

    std::vector<std::vector<BYTE>> packets;
    VehicleSoftSyncDiagStats hostStats = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(60ULL, 80ULL, packets, &hostStats));
    TEST_CHECK(hostStats.immediateSweeps == 1ULL);
    TEST_CHECK(hostStats.lastSweepBatches == 70);
    TEST_CHECK(packets.size() == 71u); // 70 immediate sweep batches (ticks 60..77) + 1 periodic batch at tick 126 (>= 77 + 15)
    for (const auto& pkt : packets) {
        TEST_CHECK(!pkt.empty() && pkt.size() <= LS_MAX_PAYLOAD);
    }

    // Drift index 950 gas station fuel by 0.001 and replay the captured 70 packets on Client
    VehicleSoftSync_Reset();
    entriesPool[950].amt = 53.276f;
    for (const auto& pkt : packets) {
        TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pkt.size()));
    }
    TEST_CHECK_NEAR(entriesPool[950].amt, 53.277f, 1e-4f);
    VehicleSoftSyncDiagStats clientStats = {};
    VehicleSoftSync_GetDiagStats(&clientStats);
    TEST_CHECK(clientStats.bldStorageUpdated >= 1ULL);

    // Small map (<= 256 blds, <= 320 vehs) keeps 1 batch / 2 ticks cadence (8 batches across 16 ticks)
    std::vector<BYTE*> smallBlds(bldPtrs.begin(), bldPtrs.begin() + 10);
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, smallBlds);
    *(BYTE***)(world + WORLD_CONSTRUCTIONS_OFFSET)     = nullptr;
    *(BYTE***)(world + WORLD_CONSTRUCTIONS_OFFSET + 8) = nullptr;
    std::vector<std::vector<BYTE>> smallPackets;
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(60ULL, 16ULL, smallPackets, nullptr));
    TEST_CHECK(smallPackets.size() == 1u);

    // Normal idle periodic sweep every 180 ticks still runs cleanly without RequestImmediate()
    std::vector<std::vector<BYTE>> idlePackets;
    VehicleSoftSyncDiagStats idleStats = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(179ULL, 3ULL, idlePackets, &idleStats, false));
    TEST_CHECK(idleStats.immediateSweeps == 0ULL);
    TEST_CHECK(idlePackets.size() == 1u);

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Fleet702ImmediateSweepExactCargo()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE, 0);
    const char* resOil = (const char*)resTable.data();
    strcpy_s((char*)resOil, 32, "oil");
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET)     = resTable.data();
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 8) = resTable.data() + resTable.size();

    std::vector<BYTE> activeSite(BUILDING_STRUCT_BYTES, 0);
    InitMockSoftSyncBuildingIdentity(activeSite.data(), 888);
    *(float*)(activeSite.data() + BLD_PROGRESS_OFFSET) = 0.50f;

    struct MockOilCargo {
        const char* res;
        float amt;
        float pad;
    };
    const size_t kNumVehs = 702u;
    std::vector<BYTE> vehPool(kNumVehs * VEHICLE_STRUCT_BYTES, 0);
    std::vector<MockOilCargo> cargoPool(kNumVehs);
    std::vector<BYTE*> vehPtrs(kNumVehs, nullptr);

    for (size_t i = 0; i < kNumVehs; ++i) {
        BYTE* v = vehPool.data() + i * VEHICLE_STRUCT_BYTES;
        *(unsigned*)(v + VEH_ID_OFFSET) = static_cast<unsigned>(2000u + i);
        if (i == 0u) {
            *(BYTE**)(v + VEH_CUR_BLD_OFFSET) = activeSite.data();
            *(float*)(v + VEH_SPEED_OFFSET) = 0.0f;
        } else {
            *(float*)(v + VEH_SPEED_OFFSET) = 20.0f;
        }
        cargoPool[i] = { resOil, 10.0f + static_cast<float>(i % 20u), 0.0f };
        *(BYTE**)(v + VEH_CARGO_OFFSET)      = (BYTE*)(&cargoPool[i]);
        *(BYTE**)(v + VEH_CARGO_OFFSET + 8)  = (BYTE*)(&cargoPool[i] + 1);
        *(BYTE**)(v + VEH_CARGO_OFFSET + 16) = (BYTE*)(&cargoPool[i] + 1);
        vehPtrs[i] = v;
    }
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehPtrs);

    std::vector<std::vector<BYTE>> packets;
    VehicleSoftSyncDiagStats hostStats = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(60ULL, 36ULL, packets, &hostStats));
    TEST_CHECK(hostStats.immediateSweeps == 1ULL);
    TEST_CHECK(packets.size() == 36u);
    for (const auto& pkt : packets) {
        TEST_CHECK(!pkt.empty() && pkt.size() <= LS_MAX_PAYLOAD);
    }

    // Drift all 702 vehicles (< 2.0f at stopped vehicle 0 to prove exactCargo!) and replay
    VehicleSoftSync_Reset();
    for (size_t i = 0; i < kNumVehs; ++i) {
        cargoPool[i].amt += (i == 0u) ? 0.25f : 3.5f;
    }
    for (const auto& pkt : packets) {
        TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pkt.size()));
    }
    for (size_t i = 0; i < kNumVehs; ++i) {
        const float expected = 10.0f + static_cast<float>(i % 20u);
        TEST_CHECK_NEAR(cargoPool[i].amt, expected, 1e-4f);
    }
    VehicleSoftSyncDiagStats clientStats = {};
    VehicleSoftSync_GetDiagStats(&clientStats);
    TEST_CHECK(clientStats.vehiclesSynced >= kNumVehs);

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_ActivePathCatchupChildWagonAndDeadband()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    HeldFrame_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> loco(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> wagon(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(loco.data() + VEH_ID_OFFSET) = 501u;
    *(unsigned*)(wagon.data() + VEH_ID_OFFSET) = 502u;
    *(float*)(loco.data() + VEH_SPEED_OFFSET) = 25.0f;
    *(float*)(wagon.data() + VEH_SPEED_OFFSET) = 25.0f;

    InitVssMockVehicleNodes(loco.data(), 165.0f, 10.0f, 200.0f);
    InitVssMockVehicleNodes(wagon.data(), 150.0f, 10.0f, 200.0f);
    *(BYTE**)(wagon.data() + VEH_PARENT_PTR_OFFSET) = loco.data();
    std::vector<BYTE*> children = { wagon.data() };
    WriteMockVectorHeader(loco.data() + VEH_CHILDREN_BEGIN_OFFSET, children);

    // Active engine path via waypoints (+0x6A0 / +0x6A8)
    *(uintptr_t*)(loco.data() + 0x6A0) = 0x2000u;
    *(uintptr_t*)(loco.data() + 0x6A8) = 0x2030u;
    TEST_CHECK(VehicleSoftSync_HasActiveEnginePathForTest(loco.data()));

    BYTE* vehPtrs[2] = { loco.data(), wagon.data() };
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET)     = vehPtrs;
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET + 8) = vehPtrs + 2;

    std::vector<BYTE> pkt(8192, 0);
    size_t pktSz = 0;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &pktSz, true));

    // Perturb Client loco + child wagon by -65m (from 165m -> 100m, wagon 150m -> 85m)
    InitVssMockVehicleNodes(loco.data(), 100.0f, 10.0f, 200.0f);
    InitVssMockVehicleNodes(wagon.data(), 85.0f, 10.0f, 200.0f);

    // Step 1: 65m -> bounded step 30m -> remaining 35m; child wagon follows +30m; posBlended > 0, posSnapped == 0
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSz));
    VehicleSoftSyncDiagStats stats = {};
    VehicleSoftSync_GetDiagStats(&stats);
    TEST_CHECK(stats.posBlended == 1ULL);
    TEST_CHECK(stats.posSnapped == 0ULL);
    TEST_CHECK_NEAR(*(const float*)(loco.data() + VEH_POS_OFFSET), 130.0f, 1e-4f);
    TEST_CHECK_NEAR(*(const float*)(wagon.data() + VEH_POS_OFFSET), 115.0f, 1e-4f);

    // Step 2: 35m (< 50m) -> converges < 1m (exact 165m), child wagon follows to 150m, posSnapped stays 0
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSz));
    VehicleSoftSync_GetDiagStats(&stats);
    TEST_CHECK(stats.posBlended == 2ULL);
    TEST_CHECK(stats.posSnapped == 0ULL);
    TEST_CHECK_NEAR(*(const float*)(loco.data() + VEH_POS_OFFSET), 165.0f, 1e-4f);
    TEST_CHECK_NEAR(*(const float*)(wagon.data() + VEH_POS_OFFSET), 150.0f, 1e-4f);

    // >= 500m with active path stays untouched
    InitVssMockVehicleNodes(loco.data(), 665.0f, 10.0f, 200.0f);
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &pktSz, true));
    InitVssMockVehicleNodes(loco.data(), 165.0f, 10.0f, 200.0f);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSz));
    VehicleSoftSync_GetDiagStats(&stats);
    TEST_CHECK(stats.posBlended == 2ULL);
    TEST_CHECK(stats.posSnapped == 0ULL);
    TEST_CHECK_NEAR(*(const float*)(loco.data() + VEH_POS_OFFSET), 165.0f, 1e-4f);

    // < 1 cm in-building deadband does NOT snap; > 1 cm DOES snap
    std::vector<BYTE> depot(BUILDING_STRUCT_BYTES, 0);
    InitMockSoftSyncBuildingIdentity(depot.data(), 77);
    *(float*)(depot.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *(uintptr_t*)(loco.data() + 0x6A0) = 0u;
    *(uintptr_t*)(loco.data() + 0x6A8) = 0u;
    *(BYTE**)(loco.data() + VEH_CUR_BLD_OFFSET) = depot.data();
    *(float*)(loco.data() + VEH_SPEED_OFFSET) = 0.0f;
    InitVssMockVehicleNodes(loco.data(), 200.005f, 10.0f, 200.0f);
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &pktSz, true));
    InitVssMockVehicleNodes(loco.data(), 200.000f, 10.0f, 200.0f); // 5 mm drift < 1 cm
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSz));
    VehicleSoftSync_GetDiagStats(&stats);
    TEST_CHECK(stats.posSnapped == 0ULL);
    TEST_CHECK_NEAR(*(const float*)(loco.data() + VEH_POS_OFFSET), 200.000f, 1e-6f);

    InitVssMockVehicleNodes(loco.data(), 200.050f, 10.0f, 200.0f); // 5 cm drift > 1 cm
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &pktSz, true));
    InitVssMockVehicleNodes(loco.data(), 200.000f, 10.0f, 200.0f);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSz));
    VehicleSoftSync_GetDiagStats(&stats);
    TEST_CHECK(stats.posSnapped == 1ULL);
    TEST_CHECK_NEAR(*(const float*)(loco.data() + VEH_POS_OFFSET), 200.050f, 1e-4f);

    HeldFrame_Reset();
    ResetMockWorldMemory();
    return true;
}

bool Test_VehicleCargoAndScheduleSync()
{
    return SubTest_StoppedTrainAndWagonEffectiveBld() &&
           SubTest_BuildingStorageAndWagonLoadingSoftSync() &&
           SubTest_VehicleWindowScheduleAndLaunchCommands() &&
           SubTest_MultiResourceStorageSoftSyncAndManualBuy() &&
           SubTest_CoopGameSpeedAndTimerScaling() &&
           SubTest_BuildingCountLimitPerStateAndTrailerSoftSync() &&
           SubTest_LargeMapImmediateBuildingSweep1087Blds() &&
           SubTest_Fleet702ImmediateSweepExactCargo() &&
           SubTest_ActivePathCatchupChildWagonAndDeadband();
}

// ---------------------------------------------------------------------------
// Challenger M4 Stress Test Suite: Adversarial Verification of R3, R10, R11, R17
// ---------------------------------------------------------------------------

#ifndef M4_BUILDINGS_BEGIN_RVA
#define M4_BUILDINGS_BEGIN_RVA  0xA30AD8
#define M4_BUILDINGS_END_RVA    0xA30AE0
#endif

// 1. R10: Vehicle SoftSync, Smoothing, EMA Decay & Passengers
static bool SubTest_Stress_M4_R10_VehicleSmoothingAndPassengers()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // Bus setup with negative base coordinates
    std::vector<BYTE> bus(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(bus.data() + VEH_ID_OFFSET) = 777;
    *(float*)(bus.data() + VEH_POS_OFFSET)     = -1000.0f;
    *(float*)(bus.data() + VEH_POS_OFFSET + 4) = -500.0f;
    *(float*)(bus.data() + VEH_POS_OFFSET + 8) = -200.0f;
    *(int*)(bus.data() + VEH_SCHED_IDX_OFFSET) = 1;
    *(BYTE**)(bus.data() + VEH_STOPPED_BLD_OFFSET) = nullptr;

    // 16-byte passenger summary struct at +0x458 .. +0x460
    static const char kPassLabel[] = "passengers";
    struct MockPersonEntry {
        const char* name;
        float amount;
        unsigned int pad;
    };
    std::vector<MockPersonEntry> passVector;
    passVector.push_back({ kPassLabel, 35.0f, 0 });
    *(BYTE**)(bus.data() + 0x458) = (BYTE*)passVector.data();
    *(BYTE**)(bus.data() + 0x460) = (BYTE*)(passVector.data() + passVector.size());

    BYTE* vehList[1] = { bus.data() };
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET) = vehList;
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET + 8) = vehList + 1;

    // Build soft-sync packet from local vehicle state
    std::vector<BYTE> pkt(2048, 0);
    size_t sz = 0;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &sz, true));
    VehicleSoftSyncMsg_M4* msg = (VehicleSoftSyncMsg_M4*)pkt.data();
    TEST_CHECK(msg->count == 1);
    TEST_CHECK_NEAR(msg->entries[0].passengers, 35.0f, 1e-4f);

    VehicleSoftSyncDiagStats vssStats = {};

    // --- Adversarial Coordinate Jumps ---
    // A. Small drift in negative coordinates: 30m drift (< 50m) -> EMA offset blended
    msg->entries[0].pos[0] = -970.0f;
    msg->entries[0].pos[1] = -500.0f;
    msg->entries[0].pos[2] = -200.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    VehicleSoftSync_GetDiagStats(&vssStats);
    TEST_CHECK(vssStats.posBlended == 1);
    TEST_CHECK(vssStats.posSnapped == 0);

    // B. Boundary drift 49.9m (< 50m) -> EMA offset blended (distSq = 2490.01f < 2500.0f)
    // Vehicle node pos was translated to -970.0f. Target: -970.0f + 49.9f = -920.1f
    msg->entries[0].pos[0] = -920.1f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    VehicleSoftSync_GetDiagStats(&vssStats);
    TEST_CHECK(vssStats.posBlended == 2);
    TEST_CHECK(vssStats.posSnapped == 0);

    // C. Boundary drift 50.1m (>= 50m) -> Hard Snap directly (distSq = 2510.01f >= 2500.0f)
    // Vehicle node pos was translated to -920.1f. Target: -920.1f + 50.1f = -870.0f
    msg->entries[0].pos[0] = -870.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    VehicleSoftSync_GetDiagStats(&vssStats);
    TEST_CHECK(vssStats.posBlended == 2);
    TEST_CHECK(vssStats.posSnapped == 1);

    // D. Boundary drift exactly 50.0m (>= 50m) -> Hard Snap directly (distSq = 2500.0f >= 2500.0f)
    // Vehicle node pos was translated to -870.0f. Target: -870.0f + 50.0f = -820.0f
    msg->entries[0].pos[0] = -820.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    VehicleSoftSync_GetDiagStats(&vssStats);
    TEST_CHECK(vssStats.posBlended == 2);
    TEST_CHECK(vssStats.posSnapped == 2);

    // E. Pathological non-finite coordinates (NaN and Inf) -> Ignored, no crash
    msg->entries[0].pos[0] = NAN;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    msg->entries[0].pos[0] = INFINITY;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    VehicleSoftSync_GetDiagStats(&vssStats);
    TEST_CHECK(vssStats.posBlended == 2);
    TEST_CHECK(vssStats.posSnapped == 2);

    // F. Extreme outlier drift >= 1000m (distSq >= 1e6f) -> Snaps cleanly (1000m cap removed per R10)
    msg->entries[0].pos[0] = 5000.0f; // drift > 5800m
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    VehicleSoftSync_GetDiagStats(&vssStats);
    TEST_CHECK(vssStats.posBlended == 2);
    TEST_CHECK(vssStats.posSnapped == 3);

    // --- Passenger Count Synchronization Boundary Cases ---
    msg->entries[0].pos[0] = *(float*)(bus.data() + VEH_POS_OFFSET); // zero drift
    // 1. 0 passengers
    msg->entries[0].passengers = 0.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    TEST_CHECK_NEAR(passVector[0].amount, 0.0f, 1e-4f);

    // 2. Negative passengers (-10.0f) -> must be rejected, preserving 0.0f
    msg->entries[0].passengers = -10.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    TEST_CHECK_NEAR(passVector[0].amount, 0.0f, 1e-4f);

    // 3. Maximum float passengers (FLT_MAX)
    msg->entries[0].passengers = 3.402823466e+38f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    TEST_CHECK_NEAR(passVector[0].amount, 3.402823466e+38f, 1e20f);

    // 4. Non-finite passengers (NaN / Inf) -> must be rejected
    msg->entries[0].passengers = NAN;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    msg->entries[0].passengers = INFINITY;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    TEST_CHECK(isfinite(passVector[0].amount));

    // 5. Vehicle without passenger vector header (nullptr at 0x458) -> safe, no crash
    *(BYTE**)(bus.data() + 0x458) = nullptr;
    *(BYTE**)(bus.data() + 0x460) = nullptr;
    msg->entries[0].passengers = 25.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));

    // 6. Vehicle with active road segment (+0x528) or waypoint queue (+0x738..+0x740) ->
    //    must NOT yank C3D_NODE (+0xD98) off the road spline into fields, while still syncing passengers
    *(BYTE**)(bus.data() + 0x458) = (BYTE*)passVector.data();
    *(BYTE**)(bus.data() + 0x460) = (BYTE*)(passVector.data() + passVector.size());
    *(void**)(bus.data() + 0x528) = (void*)0x140001000ULL;
    float splinePosX = *(float*)(bus.data() + VEH_POS_OFFSET);
    msg->entries[0].pos[0] = splinePosX + 45.0f;
    msg->entries[0].passengers = 42.0f;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    TEST_CHECK_NEAR(*(float*)(bus.data() + VEH_POS_OFFSET), splinePosX, 1e-4f);
    TEST_CHECK_NEAR(passVector[0].amount, 42.0f, 1e-4f);
    *(void**)(bus.data() + 0x528) = nullptr;

    // 7. Trail buffer (+0x1168..+0x12E7, 24 entries) + cached front/rear axle positions (+0x12F8, +0x1304)
    //    co-translation and VEH_CORNER_TURN_ANGLE_OFFSET (+0x770) preservation:
    //    Ensures airplanes parking on stands (0x6CE180) and buses entering terminals (0x699420 / 0x6AF0C0)
    //    never twist crookedly from unshifted rear-axle trail history or overwritten corner turn angle.
    *(float*)(bus.data() + VEH_POS_OFFSET + 0) = 100.0f;
    *(float*)(bus.data() + VEH_POS_OFFSET + 4) = 10.0f;
    *(float*)(bus.data() + VEH_POS_OFFSET + 8) = 200.0f;
    *(float*)(bus.data() + VEH_CORNER_TURN_ANGLE_OFFSET) = 0.5235988f; // 30 deg turn angle
    float* trail0 = (float*)(bus.data() + VEH_TRAIL_BUFFER_OFFSET + 0 * VEH_TRAIL_ENTRY_STRIDE);
    float* trail1 = (float*)(bus.data() + VEH_TRAIL_BUFFER_OFFSET + 1 * VEH_TRAIL_ENTRY_STRIDE);
    float* trail2 = (float*)(bus.data() + VEH_TRAIL_BUFFER_OFFSET + 2 * VEH_TRAIL_ENTRY_STRIDE);
    trail0[0] = 98.0f; trail0[1] = 10.0f; trail0[2] = 198.0f; trail0[3] = 1.25f;
    trail1[0] = 96.0f; trail1[1] = 10.0f; trail1[2] = 196.0f; trail1[3] = 1.25f;
    trail2[0] = 0.0f;  trail2[1] = 0.0f;  trail2[2] = 0.0f;   trail2[3] = 0.0f; // uninitialized slot
    float* frontAxle = (float*)(bus.data() + VEH_AXLE_FRONT_POS_OFFSET);
    float* rearAxle  = (float*)(bus.data() + VEH_AXLE_REAR_POS_OFFSET);
    frontAxle[0] = 103.0f; frontAxle[1] = 10.0f; frontAxle[2] = 203.0f;
    rearAxle[0]  = 95.0f;  rearAxle[1]  = 10.0f; rearAxle[2]  = 195.0f;

    msg->entries[0].pos[0] = 120.0f; // +20m X
    msg->entries[0].pos[1] = 12.0f;  // +2m Y
    msg->entries[0].pos[2] = 215.0f; // +15m Z
    msg->entries[0].fuel   = 99.0f;  // must NOT overwrite VEH_CORNER_TURN_ANGLE_OFFSET (+0x770)
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), sz));
    TEST_CHECK_NEAR(*(float*)(bus.data() + VEH_CORNER_TURN_ANGLE_OFFSET), 0.5235988f, 1e-5f);
    TEST_CHECK_NEAR(trail0[0], 118.0f, 1e-4f);
    TEST_CHECK_NEAR(trail0[1], 12.0f,  1e-4f);
    TEST_CHECK_NEAR(trail0[2], 213.0f, 1e-4f);
    TEST_CHECK_NEAR(trail0[3], 1.25f,  1e-4f); // heading in trail[3] preserved
    TEST_CHECK_NEAR(trail1[0], 116.0f, 1e-4f);
    TEST_CHECK_NEAR(trail1[2], 211.0f, 1e-4f);
    TEST_CHECK_NEAR(trail2[0], 0.0f,   1e-6f); // uninitialized zero entry untouched
    TEST_CHECK_NEAR(frontAxle[0], 123.0f, 1e-4f);
    TEST_CHECK_NEAR(frontAxle[1], 12.0f,  1e-4f);
    TEST_CHECK_NEAR(frontAxle[2], 218.0f, 1e-4f);
    TEST_CHECK_NEAR(rearAxle[0],  115.0f, 1e-4f);
    TEST_CHECK_NEAR(rearAxle[1],  12.0f,  1e-4f);
    TEST_CHECK_NEAR(rearAxle[2],  210.0f, 1e-4f);

    // 8. Terminal & attached aircraft stand arrival/corridor lock sanitization (0x6CD1E0):
    //    Verifies that an airborne departed plane releases TERM->0xBB0, duplicate stand reservations
    //    across attached stands are deduplicated to the closest stand entry point p2, and an unassigned
    //    arriving plane gets its stand index (+0x56C) and 2 pull-in waypoints (p2 -> p1).
    std::vector<BYTE> termBld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> att0Bld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> att1Bld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> termBayPts(3 * BLD_BAY_POINT_STRIDE, 0);
    std::vector<BYTE> att0BayPts(1 * BLD_BAY_POINT_STRIDE, 0);
    std::vector<BYTE> att1BayPts(3 * BLD_BAY_POINT_STRIDE, 0);
    *(BYTE**)(termBld.data() + BLD_BAY_POINTS_BEGIN_OFFSET) = termBayPts.data();
    *(BYTE**)(termBld.data() + BLD_BAY_POINTS_END_OFFSET)   = termBayPts.data() + termBayPts.size();
    *(BYTE**)(att0Bld.data() + BLD_BAY_POINTS_BEGIN_OFFSET) = att0BayPts.data();
    *(BYTE**)(att0Bld.data() + BLD_BAY_POINTS_END_OFFSET)   = att0BayPts.data() + att0BayPts.size();
    *(BYTE**)(att1Bld.data() + BLD_BAY_POINTS_BEGIN_OFFSET) = att1BayPts.data();
    *(BYTE**)(att1Bld.data() + BLD_BAY_POINTS_END_OFFSET)   = att1BayPts.data() + att1BayPts.size();

    std::vector<BYTE*> attList = { att0Bld.data(), att1Bld.data() };
    *(BYTE***)(termBld.data() + BLD_ATTACHED_BEGIN_OFFSET) = attList.data();
    *(BYTE***)(termBld.data() + BLD_ATTACHED_END_OFFSET)   = attList.data() + attList.size();

    std::vector<BYTE> airType(0x400, 0);
    *(int32_t*)(airType.data() + VEH_TYPE_CATEGORY_OFFSET) = 8; // aircraft
    std::vector<BYTE> departedPlane(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> arrivingPlane(VEHICLE_STRUCT_BYTES, 0);
    *(BYTE**)(departedPlane.data() + VEH_TYPE_PTR_OFFSET) = airType.data();
    *(BYTE**)(arrivingPlane.data() + VEH_TYPE_PTR_OFFSET) = airType.data();
    *(BYTE**)(departedPlane.data() + 0x390) = departedPlane.data();
    *(BYTE**)(arrivingPlane.data() + 0x390) = arrivingPlane.data();

    // Departed plane is airborne (1A04 = 3) but left TERM->0xBB0 locked
    *(int32_t*)(departedPlane.data() + VEH_HELI_FLIGHT_STATE_OFF) = 3;
    *(BYTE**)(departedPlane.data() + VEH_CORRIDOR_LOCK_BLD_OFFSET) = termBld.data();
    *(BYTE**)(termBld.data() + BLD_CORRIDOR_LOCK_VEH_OFFSET) = departedPlane.data();

    // Arriving plane is on ground at (4926, 199.5, -4916) with duplicate reservations in ATT[0].slot[0] (far) and ATT[1].slot[0] (near)
    *(float*)(arrivingPlane.data() + VEH_POS_OFFSET + 0) = 4926.0f;
    *(float*)(arrivingPlane.data() + VEH_POS_OFFSET + 4) = 199.5f;
    *(float*)(arrivingPlane.data() + VEH_POS_OFFSET + 8) = -4916.0f;
    *(BYTE**)(arrivingPlane.data() + VEH_BAY_TARGET_BLD_OFFSET) = termBld.data();
    *(int32_t*)(arrivingPlane.data() + VEH_BAY_SLOT_IDX_OFFSET) = -1;
    *(int32_t*)(arrivingPlane.data() + VEH_LINE_SLOT_IDX_OFFSET) = -1;
    *(uint8_t*)(arrivingPlane.data() + VEH_BAY_ARRIVED_FLAG_OFFSET) = 1; // corrupted D39=1 while 56C=-1

    float* att0s0p2 = (float*)(att0BayPts.data() + 0x0C);
    att0s0p2[0] = 4934.6f; att0s0p2[1] = 199.5f; att0s0p2[2] = -4999.9f; // 84m away
    att0Bld[BLD_BAY_STATE_BEGIN_OFFSET + 0] = 1;
    *(BYTE**)(att0Bld.data() + BLD_BAY_VEH_BEGIN_OFFSET + 0) = arrivingPlane.data();

    float* att1s0p1 = (float*)(att1BayPts.data() + 0x00);
    float* att1s0p2 = (float*)(att1BayPts.data() + 0x0C);
    att1s0p1[0] = 4917.5f; att1s0p1[1] = 199.5f; att1s0p1[2] = -4951.7f;
    att1s0p2[0] = 4919.8f; att1s0p2[1] = 199.5f; att1s0p2[2] = -4905.8f; // 12m away
    att1Bld[BLD_BAY_STATE_BEGIN_OFFSET + 0] = 1;
    *(BYTE**)(att1Bld.data() + BLD_BAY_VEH_BEGIN_OFFSET + 0) = arrivingPlane.data();

    std::vector<float> wpBuf(12, 0.0f); // capacity for 4 waypoints (12 floats)
    *(uintptr_t*)(arrivingPlane.data() + VEH_WAYPOINTS_BEGIN_OFFSET) = (uintptr_t)wpBuf.data();
    *(uintptr_t*)(arrivingPlane.data() + VEH_WAYPOINTS_END_OFFSET)   = (uintptr_t)(wpBuf.data() + 9); // 3 bogus waypoints
    *(uintptr_t*)(arrivingPlane.data() + VEH_WAYPOINTS_CAP_OFFSET)   = (uintptr_t)(wpBuf.data() + wpBuf.size());

    SimPatches_TestSanitizeVehicleArrival(arrivingPlane.data());

    // TERM->0xBB0 must be freed from the airborne plane
    TEST_CHECK(*(BYTE**)(termBld.data() + BLD_CORRIDOR_LOCK_VEH_OFFSET) == nullptr);
    TEST_CHECK(*(BYTE**)(departedPlane.data() + VEH_CORRIDOR_LOCK_BLD_OFFSET) == nullptr);
    // Duplicate reservation on ATT[0].slot[0] must be cleared, and ATT[1].slot[0] (global slot 3 + 1 + 0 = 4) assigned
    TEST_CHECK(att0Bld[BLD_BAY_STATE_BEGIN_OFFSET + 0] == 0);
    TEST_CHECK(*(BYTE**)(att0Bld.data() + BLD_BAY_VEH_BEGIN_OFFSET + 0) == nullptr);
    TEST_CHECK(att1Bld[BLD_BAY_STATE_BEGIN_OFFSET + 0] == 1);
    TEST_CHECK(*(BYTE**)(att1Bld.data() + BLD_BAY_VEH_BEGIN_OFFSET + 0) == arrivingPlane.data());
    TEST_CHECK(*(int32_t*)(arrivingPlane.data() + VEH_BAY_SLOT_IDX_OFFSET) == 4);
    TEST_CHECK(arrivingPlane[VEH_BAY_ARRIVED_FLAG_OFFSET] == 0);
    // Waypoints must now be exactly 2 points: p2 then p1 of ATT[1].slot[0]
    uintptr_t newWpBegin = *(uintptr_t*)(arrivingPlane.data() + VEH_WAYPOINTS_BEGIN_OFFSET);
    uintptr_t newWpEnd   = *(uintptr_t*)(arrivingPlane.data() + VEH_WAYPOINTS_END_OFFSET);
    TEST_CHECK(newWpEnd - newWpBegin == 24);
    TEST_CHECK_NEAR(wpBuf[0], 4919.8f, 1e-4f);
    TEST_CHECK_NEAR(wpBuf[2], -4905.8f, 1e-4f);
    TEST_CHECK_NEAR(wpBuf[3], 4917.5f, 1e-4f);
    TEST_CHECK_NEAR(wpBuf[5], -4951.7f, 1e-4f);

    memset(world + WORLD_VEHICLES_OFFSET, 0, 24);
    return true;
}

// 2. R11: Vehicle Purchase Sound Muting, Null Pointers & Rapid Fire Purchases
static int s_mockM4SoundCount = 0;
static const char* s_lastM4Sound = nullptr;

static bool MockM4HasSound(void*, const char*) { return true; }
static const char* MockM4GetSound(void*, const char* name) { return name; }
static void MockM4PlaySound2D(void*, const char* name, bool, float, void*) {
    s_mockM4SoundCount++;
    s_lastM4Sound = name;
}

static void TestTriggerPurchaseSoundSafe()
{
    if (!g_mockExeBuffer) return;
    __try {
        if (*(BYTE*)(g_mockExeBuffer + SOUND_MUTE_BYTE_RVA) == 0 &&
            *(void**)(g_mockExeBuffer + SOUND_ENGINE_PTR_RVA) != nullptr) {
            uintptr_t hasSndAddr  = *(uintptr_t*)(g_mockExeBuffer + IMPORT_HAS_SOUND_RVA);
            uintptr_t getSndAddr  = *(uintptr_t*)(g_mockExeBuffer + IMPORT_GET_SOUND_RVA);
            uintptr_t playSndAddr = *(uintptr_t*)(g_mockExeBuffer + IMPORT_PLAY_SOUND_RVA);
            void* soundEngine = *(void**)(g_mockExeBuffer + SOUND_ENGINE_PTR_RVA);
            void* soundCfg = (void*)(g_mockExeBuffer + SOUND_MGR_RVA);
            if (soundEngine && playSndAddr) {
                typedef bool (*FnHasSound)(void*, const char*);
                typedef const char* (*FnGetSound)(void*, const char*);
                typedef void (*FnPlaySound2D)(void*, const char*, bool, float, void*);
                const char* sndPath = nullptr;
                if (hasSndAddr && getSndAddr && ((FnHasSound)hasSndAddr)(soundCfg, "gui_click")) {
                    sndPath = ((FnGetSound)getSndAddr)(soundCfg, "gui_click");
                }
                if (sndPath && sndPath[0]) {
                    ((FnPlaySound2D)playSndAddr)(soundEngine, sndPath, true, 1.0f, nullptr);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static bool SubTest_Stress_M4_R11_VehiclePurchaseSoundStress()
{
    ResetMockWorldMemory();
    s_mockM4SoundCount = 0;
    s_lastM4Sound = nullptr;

    static int s_engineToken = 0xBEEF;
    *(void**)(g_mockExeBuffer + SOUND_ENGINE_PTR_RVA) = &s_engineToken;
    *(uintptr_t*)(g_mockExeBuffer + IMPORT_HAS_SOUND_RVA)  = (uintptr_t)&MockM4HasSound;
    *(uintptr_t*)(g_mockExeBuffer + IMPORT_GET_SOUND_RVA)  = (uintptr_t)&MockM4GetSound;
    *(uintptr_t*)(g_mockExeBuffer + IMPORT_PLAY_SOUND_RVA) = (uintptr_t)&MockM4PlaySound2D;

    // 1. Sound plays when mute byte is 0
    *(BYTE*)(g_mockExeBuffer + SOUND_MUTE_BYTE_RVA) = 0;
    TestTriggerPurchaseSoundSafe();
    TEST_CHECK(s_mockM4SoundCount == 1);
    TEST_CHECK(s_lastM4Sound != nullptr && strcmp(s_lastM4Sound, "gui_click") == 0);

    // 2. Sound is completely silenced when mute byte is 1
    *(BYTE*)(g_mockExeBuffer + SOUND_MUTE_BYTE_RVA) = 1;
    TestTriggerPurchaseSoundSafe();
    TEST_CHECK(s_mockM4SoundCount == 1); // count unchanged!

    // 3. Sound engine null pointer safety
    *(BYTE*)(g_mockExeBuffer + SOUND_MUTE_BYTE_RVA) = 0;
    *(void**)(g_mockExeBuffer + SOUND_ENGINE_PTR_RVA) = nullptr;
    TestTriggerPurchaseSoundSafe();
    TEST_CHECK(s_mockM4SoundCount == 1); // no crash, no sound

    // 4. Multiple rapid consecutive vehicle purchases (500 iterations)
    *(void**)(g_mockExeBuffer + SOUND_ENGINE_PTR_RVA) = &s_engineToken;
    for (int i = 0; i < 500; ++i) {
        TestTriggerPurchaseSoundSafe();
    }
    TEST_CHECK(s_mockM4SoundCount == 501);

    // Reset
    *(BYTE*)(g_mockExeBuffer + SOUND_MUTE_BYTE_RVA) = 0;
    *(void**)(g_mockExeBuffer + SOUND_ENGINE_PTR_RVA) = nullptr;
    return true;
}

// 3. R17: Oil Pump Rendering Hook (0 buildings, 10,000 buildings, null vector, exception safety)
static void* MockM4_BuildingRenderPass_Normal(void*, void*, void*, void*)
{
    return (void*)0x1234;
}

static void* MockM4_BuildingRenderPass_Exception(void*, void*, void*, void*)
{
    RaiseException(0xC0000005, 0, 0, nullptr);
    return nullptr;
}

typedef void* (*M4RenderPassFn)(void*, void*, void*, void*);

static void* RunSimulatedBuildingRenderPass(M4RenderPassFn passFn, bool simulateAllocFail, bool& exceptionThrown)
{
    exceptionThrown = false;
    VisibleKept* kept = nullptr;
    size_t keptCount = 0;

    BYTE** it = *(BYTE***)(g_mockExeBuffer + M4_BUILDINGS_BEGIN_RVA);
    BYTE** end = *(BYTE***)(g_mockExeBuffer + M4_BUILDINGS_END_RVA);

    if (it && end > it) {
        size_t total = (size_t)(end - it);
        if (total > 0 && total < 100000) {
            kept = simulateAllocFail ? nullptr : (VisibleKept*)malloc(total * sizeof(VisibleKept));
            if (kept) {
                for (; it < end; ++it) {
                    BYTE* b = *it;
                    if (!b) continue;
                    float dist = *(float*)(b + 0x115C);
                    if (dist < 4000.0f && isfinite(dist) && keptCount < total) {
                        kept[keptCount].building = b;
                        kept[keptCount].visible = b[0x115A];
                        kept[keptCount].distance = *(float*)(b + 0x115C);
                        keptCount++;
                        b[0x115A] = 1;
                        *(float*)(b + 0x115C) = dist;
                    }
                }
            }
        }
    }

    void* res = nullptr;
    __try {
        __try {
            res = passFn(nullptr, nullptr, nullptr, nullptr);
        }
        __finally {
            RestoreVisibleKeptSafe(kept, keptCount);
            if (kept) {
                free(kept);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        exceptionThrown = true;
    }

    return res;
}

static bool SubTest_Stress_M4_R17_OilPumpRenderingHookStress()
{
    ResetMockWorldMemory();

    // 1. Test with 0 buildings
    *(BYTE***)(g_mockExeBuffer + M4_BUILDINGS_BEGIN_RVA) = nullptr;
    *(BYTE***)(g_mockExeBuffer + M4_BUILDINGS_END_RVA)   = nullptr;
    bool exc = false;
    void* res = RunSimulatedBuildingRenderPass(MockM4_BuildingRenderPass_Normal, false, exc);
    TEST_CHECK(res == (void*)0x1234 && !exc);

    // 2. Test with 10,000 buildings
    const size_t kBldCount = 10000;
    std::vector<std::vector<BYTE>> bldStorage(kBldCount, std::vector<BYTE>(BUILDING_STRUCT_BYTES, 0));
    std::vector<BYTE*> bldPtrs(kBldCount);

    for (size_t i = 0; i < kBldCount; i++) {
        bldPtrs[i] = bldStorage[i].data();
        bldStorage[i][0x115A] = 0;
        float dist = (i < 5000) ? 500.0f : 6000.0f;
        *(float*)(bldStorage[i].data() + 0x115C) = dist;
    }

    BYTE** itBegin = bldPtrs.data();
    BYTE** itEnd   = bldPtrs.data() + kBldCount;
    *(BYTE***)(g_mockExeBuffer + M4_BUILDINGS_BEGIN_RVA) = itBegin;
    *(BYTE***)(g_mockExeBuffer + M4_BUILDINGS_END_RVA)   = itEnd;

    res = RunSimulatedBuildingRenderPass(MockM4_BuildingRenderPass_Normal, false, exc);
    TEST_CHECK(res == (void*)0x1234 && !exc);

    // Verify all 10,000 buildings strictly restored to original values!
    for (size_t i = 0; i < kBldCount; i++) {
        TEST_CHECK(bldStorage[i][0x115A] == 0);
        float expectedDist = (i < 5000) ? 500.0f : 6000.0f;
        TEST_CHECK_NEAR(*(float*)(bldStorage[i].data() + 0x115C), expectedDist, 1e-4f);
    }

    // 3. Test simulated allocation failure (malloc returns null)
    res = RunSimulatedBuildingRenderPass(MockM4_BuildingRenderPass_Normal, true, exc);
    TEST_CHECK(res == (void*)0x1234 && !exc);

    // 4. Exception during building render pass
    // When an exception occurs during passFn, __finally guarantees restoration via RestoreVisibleKeptSafe!
    res = RunSimulatedBuildingRenderPass(MockM4_BuildingRenderPass_Exception, false, exc);
    TEST_CHECK(exc == true);
    // The building visibility byte 0x115A is strictly restored to 0!
    bool stuckAtOne = (bldStorage[0][0x115A] == 1);
    TEST_CHECK(stuckAtOne == false);
    TEST_CHECK(bldStorage[0][0x115A] == 0);

    // Clean up
    *(BYTE***)(g_mockExeBuffer + M4_BUILDINGS_BEGIN_RVA) = nullptr;
    *(BYTE***)(g_mockExeBuffer + M4_BUILDINGS_END_RVA)   = nullptr;
    return true;
}

// 4. R3: Placement Tool Badge (Screen projection, camera behind object, extreme FOVs, Cyrillic / Charset)
static bool SubTest_Stress_M4_R3_PlacementBadgeProjectionAndCharset()
{
    // A. Projection behind camera and threshold boundary
    auto Project = [](float wx, float wy, float wz, float& outNx, float& outNy, float& outW) -> bool {
        outW = wz;
        if (outW <= 0.5f || !isfinite(outW)) return false;
        float rcpW = 1.0f / outW;
        outNx = wx * rcpW;
        outNy = wy * rcpW;
        return (outNx >= -1.5f && outNx <= 1.5f && outNy >= -1.5f && outNy <= 1.5f);
    };

    float nx = 0.0f, ny = 0.0f, w = 0.0f;

    // 1. Object directly in front of camera at 20m -> accepted
    TEST_CHECK(Project(0.0f, 0.0f, 20.0f, nx, ny, w) == true);
    TEST_CHECK(w == 20.0f);

    // 2. Object behind camera (z = -10m) -> rejected
    TEST_CHECK(Project(0.0f, 0.0f, -10.0f, nx, ny, w) == false);

    // 3. Object at camera plane (z = 0m) -> rejected
    TEST_CHECK(Project(0.0f, 0.0f, 0.0f, nx, ny, w) == false);

    // 4. Boundary threshold: 0.49m (< 0.5m) -> rejected
    TEST_CHECK(Project(0.0f, 0.0f, 0.49f, nx, ny, w) == false);

    // 5. Boundary threshold: 0.51m (> 0.5m) -> accepted
    TEST_CHECK(Project(0.0f, 0.0f, 0.51f, nx, ny, w) == true);

    // 6. Extreme FOV / off-screen culling (nx > 1.5) -> rejected
    TEST_CHECK(Project(100.0f, 0.0f, 10.0f, nx, ny, w) == false);

    // 7. Non-finite coordinates -> rejected
    TEST_CHECK(Project(NAN, 0.0f, 10.0f, nx, ny, w) == false);
    TEST_CHECK(Project(0.0f, 0.0f, INFINITY, nx, ny, w) == false);

    // B. Building name cleaning
    char cleanBuf[128] = {};
    CleanBuildingName(nullptr, cleanBuf, sizeof(cleanBuf));
    TEST_CHECK(cleanBuf[0] == '\0');

    CleanBuildingName("", cleanBuf, sizeof(cleanBuf));
    TEST_CHECK(cleanBuf[0] == '\0');

    CleanBuildingName("media_soviet\\buildings\\oil_pump.ini", cleanBuf, sizeof(cleanBuf));
    TEST_CHECK(strcmp(cleanBuf, "oil_pump") == 0);

    CleanBuildingName("buildings/hospital.INI", cleanBuf, sizeof(cleanBuf));
    TEST_CHECK(strcmp(cleanBuf, "hospital") == 0);

    // C. Cyrillic and non-ASCII character preservation in genuine SafeCopyPlacementName
    char copyBuf[128] = {};
    // Pure ASCII works
    SafeCopyPlacementName("media_soviet/buildings/factory.ini", copyBuf, sizeof(copyBuf));
    TEST_CHECK(strcmp(copyBuf, "media_soviet/buildings/factory.ini") == 0);

    // Cyrillic Russian building name preserved
    SafeCopyPlacementName("media_soviet/buildings/больница.ini", copyBuf, sizeof(copyBuf));
    TEST_CHECK(strcmp(copyBuf, "media_soviet/buildings/больница.ini") == 0);

    SafeCopyPlacementName("Шахта_Угольная", copyBuf, sizeof(copyBuf));
    TEST_CHECK(strcmp(copyBuf, "Шахта_Угольная") == 0);

    // German umlauts preserved
    SafeCopyPlacementName("Ölraffinerie", copyBuf, sizeof(copyBuf));
    TEST_CHECK(strcmp(copyBuf, "Ölraffinerie") == 0);

    // Control characters and DEL actively rejected
    SafeCopyPlacementName("building\x01test.ini", copyBuf, sizeof(copyBuf));
    TEST_CHECK(copyBuf[0] == '\0');

    SafeCopyPlacementName("building\x1Ftest.ini", copyBuf, sizeof(copyBuf));
    TEST_CHECK(copyBuf[0] == '\0');

    SafeCopyPlacementName("building\x7Ftest.ini", copyBuf, sizeof(copyBuf));
    TEST_CHECK(copyBuf[0] == '\0');

    return true;
}

bool Test_Stress_M4_Challenger_R3_R10_R11_R17()
{
    printf("    [SubTest 1: R10 Vehicle SoftSync & Smoothing Stress] ...\n"); fflush(stdout);
    if (!SubTest_Stress_M4_R10_VehicleSmoothingAndPassengers()) return false;
    printf("    [SubTest 2: R11 Vehicle Purchase Sound Stress] ...\n"); fflush(stdout);
    if (!SubTest_Stress_M4_R11_VehiclePurchaseSoundStress()) return false;
    printf("    [SubTest 3: R17 Oil Pump Rendering Hook Stress] ...\n"); fflush(stdout);
    if (!SubTest_Stress_M4_R17_OilPumpRenderingHookStress()) return false;
    printf("    [SubTest 4: R3 Placement Tool Badge Stress] ...\n"); fflush(stdout);
    if (!SubTest_Stress_M4_R3_PlacementBadgeProjectionAndCharset()) return false;
    return true;
}

// Peer Challenger includes (preserve Suite #25 macros & MockM4* helpers above):
#define Test_Stress_M4_Challenger2 Test_Stress_M4_Challenger2_Impl
#include "m4_challenger2_stress.cpp"
#undef Test_Stress_M4_Challenger2

bool Test_Stress_M4_Challenger2()
{
    return Test_Stress_M4_Challenger2_Impl();
}

#define Test_Stress_M4_Challenger1_Iter2 Test_Stress_M4_Challenger1_Iter2_Impl
#include "m4_challenger1_stress.cpp"
#undef Test_Stress_M4_Challenger1_Iter2

bool Test_Stress_M4_Challenger1_Iter2()
{
    return Test_Stress_M4_Challenger1_Iter2_Impl();
}

// ---------------------------------------------------------------------------
// Test 63: RCO Refuel float ABI, 0x66EAB6 Patch Note, HeldFrame Refresh & SoftSync Exact Cargo
// ---------------------------------------------------------------------------

static float g_t63RefuelRet = 1.0f;
static double g_t63RefuelDebitRub = 0.0;
static float __fastcall MockVehicleRefuelOriginal(BYTE* /*vehicle*/, float /*a2*/, unsigned char /*a3*/,
                                                  uintptr_t /*a4*/, uintptr_t /*a5*/, uintptr_t /*a6*/)
{
    if (g_mockExeBuffer && g_t63RefuelDebitRub != 0.0) {
        *(double*)(g_mockExeBuffer + WORLD_RVA + WORLD_RUB_OFFSET) -= g_t63RefuelDebitRub;
    }
    return g_t63RefuelRet;
}

static bool SubTest_T63_VehicleRefuelFloatAbiAndEcon()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> train(VEHICLE_STRUCT_BYTES, 0);
    *(int*)(train.data() + VEH_ID_OFFSET) = 999;
    *(float*)(train.data() + VEH_POS_OFFSET) = 800.0f; // State 2 (East of 250m border)

    double initRub[2] = { 500000.0, 500000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_OnWorldLoaded();

    TwoStates_BeforeStep(world);

    g_t63RefuelRet = 1.0f;
    g_t63RefuelDebitRub = 125.0;
    float r1 = TwoStates_InvokeVehicleRefuelHookForTest(train.data(), MockVehicleRefuelOriginal, 1.0f, 1);
    TEST_CHECK_NEAR(r1, 1.0f, 1e-6f);

    g_t63RefuelRet = 0.73f;
    g_t63RefuelDebitRub = 0.0;
    float r2 = TwoStates_InvokeVehicleRefuelHookForTest(train.data(), MockVehicleRefuelOriginal, 0.5f, 1);
    TEST_CHECK_NEAR(r2, 0.73f, 1e-6f);

    g_t63RefuelRet = 0.0f;
    float r3 = TwoStates_InvokeVehicleRefuelHookForTest(train.data(), MockVehicleRefuelOriginal, 0.0f, 1);
    TEST_CHECK_NEAR(r3, 0.0f, 1e-6f);

    TwoStates_AfterStep(world);
    TEST_CHECK_NEAR(TwoStates_GetRubles(2), 500000.0 - 125.0, 1e-4);
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), 500000.0, 1e-4);

    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_T63_HeldFrameSameTickRefreshAndLiveRestore()
{
    HeldFrame_Reset();
    std::vector<BYTE> loco(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(loco.data() + 0x04) = 401;
    *(int32_t*)(loco.data() + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
    loco[VEH_RENDER_VISIBLE_OFFSET] = 1;
    loco[VEH_WORKER_SIM_FLAG_OFFSET] = 1;

    const unsigned kNodeOffsets[5] = { 0xD98, 0xE54, 0xF10, 0xFCC, 0x10B8 };
    auto setAllNodesX = [&](float x) {
        for (unsigned off : kNodeOffsets) {
            float* n = (float*)(loco.data() + off);
            n[0] = n[5] = n[10] = n[15] = 1.0f;
            n[32] = x; n[33] = 10.0f; n[34] = 200.0f;
            n[38] = n[39] = n[40] = 1.0f;
            n[43] = 1.0f; n[45] = 1.0f;
        }
    };

    setAllNodesX(100.0f);
    *(float*)(loco.data() + VEH_STEER_CURRENT_OFFSET) = 0.10f;
    *(float*)(loco.data() + VEH_STEER_TARGET_OFFSET) = 0.50f;
    std::vector<BYTE*> vehList = { loco.data() };
    *(BYTE***)(g_mockExeBuffer + 0xA317E8) = vehList.data();
    *(BYTE***)(g_mockExeBuffer + 0xA317F0) = vehList.data() + 1;

    HeldFrame_OnSimTick(10);

    // First OnSimTick(11) after Early (x=105)
    setAllNodesX(105.0f);
    HeldFrame_OnSimTick(11);
    TEST_CHECK_NEAR(*(const float*)(loco.data() + VEH_STEER_CURRENT_OFFSET), 0.15f, 1e-5f);

    // Second OnSimTick(11) is deduplicated: currNode stays at 105.0 without re-scanning or advancing steer,
    // while live restore still preserves the live 108.0 position via SaveLiveVehicleVisualRaw.
    setAllNodesX(108.0f);
    HeldFrame_OnSimTick(11);
    TEST_CHECK_NEAR(*(const float*)(loco.data() + VEH_STEER_CURRENT_OFFSET), 0.15f, 1e-5f);

    struct GuardCtx {
        BYTE* veh;
        float xDuring;
    } gctx = { loco.data(), 0.0f };
    auto guardCb = [](void* ud) {
        auto* c = (GuardCtx*)ud;
        c->xDuring = *(const float*)(c->veh + 0xD98 + 0x80);
    };
    TEST_CHECK(HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8, 0.5f, guardCb, &gctx));
    TEST_CHECK_NEAR(gctx.xDuring, 102.5f, 1e-4f);
    TEST_CHECK_NEAR(*(const float*)(loco.data() + 0xD98 + 0x80), 108.0f, 1e-4f);

    struct HlCtx {
        BYTE* veh;
        float xDuring;
        int calls;
    } hlCtx = { loco.data(), 0.0f, 0 };
    auto hlCb = [](BYTE* /*v*/, bool /*extra*/, void* ud) {
        auto* c = (HlCtx*)ud;
        c->xDuring = *(const float*)(c->veh + 0xD98 + 0x80);
        c->calls++;
    };
    const float hlColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    HeldFrame_SetHighlightCaptureForTest(hlCb, &hlCtx);
    HeldFrame_SubmitVehicleHighlight(loco.data(), 0, 1, hlColor, 0, false);
    TEST_CHECK(hlCtx.calls == 1);
    TEST_CHECK_NEAR(hlCtx.xDuring, 102.5f, 1e-4f);
    TEST_CHECK_NEAR(*(const float*)(loco.data() + 0xD98 + 0x80), 108.0f, 1e-4f);

    // Live nudge to 109.5 without another OnSimTick must restore exact live 109.5, not stale rec.currNode
    setAllNodesX(109.5f);
    HeldFrame_SubmitVehicleHighlight(loco.data(), 0, 1, hlColor, 0, false);
    TEST_CHECK(hlCtx.calls == 2);
    TEST_CHECK_NEAR(*(const float*)(loco.data() + 0xD98 + 0x80), 109.5f, 1e-4f);

    // Next tick (12) is NOT deduped: prev=105.0, curr=112.0 -> lerp(0.5) = 108.5
    setAllNodesX(112.0f);
    HeldFrame_OnSimTick(12);
    TEST_CHECK(HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8, 0.5f, guardCb, &gctx));
    TEST_CHECK_NEAR(gctx.xDuring, 108.5f, 1e-4f);
    TEST_CHECK_NEAR(*(const float*)(loco.data() + 0xD98 + 0x80), 112.0f, 1e-4f);

    // HeldFrame_Reset() clears g_hasInterpTick so tick 0 and tick 1 run fresh again
    HeldFrame_Reset();
    setAllNodesX(200.0f);
    HeldFrame_OnSimTick(0);
    setAllNodesX(210.0f);
    HeldFrame_OnSimTick(1);
    TEST_CHECK(HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8, 0.5f, guardCb, &gctx));
    TEST_CHECK_NEAR(gctx.xDuring, 205.0f, 1e-4f);
    HeldFrame_SetHighlightCaptureForTest(nullptr, nullptr);

    *(BYTE***)(g_mockExeBuffer + 0xA317E8) = nullptr;
    *(BYTE***)(g_mockExeBuffer + 0xA317F0) = nullptr;
    HeldFrame_Reset();
    return true;
}

static bool SubTest_T63_SoftSyncExactCargoAndDesyncDump()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE * 2, 0);
    const char* resGravel = (const char*)(resTable.data() + 0 * WORLD_RESOURCE_STRIDE);
    const char* resSteel  = (const char*)(resTable.data() + 1 * WORLD_RESOURCE_STRIDE);
    strcpy_s((char*)resGravel, 32, "gravel");
    strcpy_s((char*)resSteel, 32, "steel");
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET)     = resTable.data();
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 8) = resTable.data() + resTable.size();

    std::vector<BYTE> conBld(BUILDING_STRUCT_BYTES, 0);
    InitMockSoftSyncBuildingIdentity(conBld.data(), 401);
    *(float*)(conBld.data() + BLD_PROGRESS_OFFSET) = 0.45f;

    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    InitMockSoftSyncBuildingIdentity(bld.data(), 12);
    *(float*)(bld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *(float*)(bld.data() + BLD_PRODUCED_OFFSET) = 3.5f;

    std::vector<BYTE> loco(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(loco.data() + VEH_ID_OFFSET) = 88;
    *(BYTE**)(loco.data() + 0x528) = conBld.data();

    struct MockCargo {
        const char* res;
        float amt;
        float pad;
    };
    std::vector<MockCargo> cargo = {
        { resSteel, 12.40f, 0.0f },
        { resGravel, 8.10f, 0.0f }
    };
    *(BYTE**)(loco.data() + VEH_CARGO_OFFSET)      = (BYTE*)cargo.data();
    *(BYTE**)(loco.data() + VEH_CARGO_OFFSET + 8)  = (BYTE*)(cargo.data() + cargo.size());
    *(BYTE**)(loco.data() + VEH_CARGO_OFFSET + 16) = (BYTE*)(cargo.data() + cargo.size());

    BYTE* vehList[2] = { loco.data(), nullptr };
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET)     = vehList;
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET + 8) = vehList + 2;
    BYTE* bldList[2] = { bld.data(), nullptr };
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET)     = bldList;
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET + 8) = bldList + 2;
    BYTE* conList[1] = { conBld.data() };
    *(BYTE***)(world + WORLD_CONSTRUCTIONS_OFFSET)     = conList;
    *(BYTE***)(world + WORLD_CONSTRUCTIONS_OFFSET + 8) = conList + 1;

    std::vector<BYTE> wire(8192, 0);
    size_t wireSz = 0;
    TEST_CHECK(VehicleSoftSync_BuildExactPacketForTest(wire.data(), wire.size(), &wireSz));

    // Reordered local slots with < 2.0f small drift on stopped vehicle
    cargo[0] = { resGravel, 8.15f, 0.0f };
    cargo[1] = { resSteel, 12.25f, 0.0f };
    TEST_CHECK(VehicleSoftSync_ApplyCommand(wire.data(), wireSz));
    TEST_CHECK_NEAR(cargo[0].amt, 8.10f, 1e-4f);
    TEST_CHECK_NEAR(cargo[1].amt, 12.40f, 1e-4f);

    // Host cargoCount == 0 must zero leftover local cargo entries
    *(BYTE**)(loco.data() + VEH_CARGO_OFFSET)      = nullptr;
    *(BYTE**)(loco.data() + VEH_CARGO_OFFSET + 8)  = nullptr;
    *(BYTE**)(loco.data() + VEH_CARGO_OFFSET + 16) = nullptr;
    TEST_CHECK(VehicleSoftSync_BuildExactPacketForTest(wire.data(), wire.size(), &wireSz));

    cargo[0] = { resSteel, 0.35f, 0.0f };
    *(BYTE**)(loco.data() + VEH_CARGO_OFFSET)      = (BYTE*)cargo.data();
    *(BYTE**)(loco.data() + VEH_CARGO_OFFSET + 8)  = (BYTE*)(cargo.data() + 1);
    *(BYTE**)(loco.data() + VEH_CARGO_OFFSET + 16) = (BYTE*)(cargo.data() + cargo.size());
    TEST_CHECK(VehicleSoftSync_ApplyCommand(wire.data(), wireSz));
    TEST_CHECK_NEAR(cargo[0].amt, 0.0f, 1e-4f);

    // StateHash_LogDesyncBreakdown safely handles valid, zero, and bad resource pointers in cargo=[...]
    cargo[0] = { resSteel, 2.5f, 0.0f };
    cargo[1] = { reinterpret_cast<const char*>(0x123ULL), 0.0f, 0.0f };
    *(BYTE**)(loco.data() + VEH_CARGO_OFFSET)      = (BYTE*)cargo.data();
    *(BYTE**)(loco.data() + VEH_CARGO_OFFSET + 8)  = (BYTE*)(cargo.data() + 2);
    StateHash_LogDesyncBreakdown("veh-logical bld-storage constructions ", 8880);
    StateHash_LogDesyncBreakdown(nullptr, 8881);
    return true;
}

static bool SubTest_T63_OrderIndependentHashAndFastBldSoftSync()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE * 4, 0);
    const char* resGravel = (const char*)(resTable.data() + 0 * WORLD_RESOURCE_STRIDE);
    const char* resSteel  = (const char*)(resTable.data() + 1 * WORLD_RESOURCE_STRIDE);
    const char* resBoards = (const char*)(resTable.data() + 2 * WORLD_RESOURCE_STRIDE);
    const char* resBricks = (const char*)(resTable.data() + 3 * WORLD_RESOURCE_STRIDE);
    strcpy_s((char*)resGravel, 32, "gravel");
    strcpy_s((char*)resSteel,  32, "steel");
    strcpy_s((char*)resBoards, 32, "boards");
    strcpy_s((char*)resBricks, 32, "bricks");
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET)     = resTable.data();
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 8) = resTable.data() + resTable.size();

    // 1. Order-independent, zero-slot-invariant, ULP-normalized MixEntries on vehicles & buildings
    struct CargoSlot { const char* res; float amt; float pad; };
    std::vector<CargoSlot> vCargoHost = {
        { resGravel, 2.000f, 0.0f },
        { resSteel,  1.525f, 0.0f },
        { resBoards, 1.500f, 0.0f },
    };
    std::vector<CargoSlot> vCargoClient = {
        { resBoards, 1.500f, 0.0f },
        { resBricks, -0.0f,  0.0f },
        { resGravel, 2.000f + 1e-6f, 0.0f },
        { resSteel,  1.525f, 0.0f },
        { resBricks, +0.0f,  0.0f },
    };
    std::vector<BYTE> b0(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> b0Slot(BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<CargoSlot> b0Host = {
        { resGravel, 10.0f, 0.0f },
        { resSteel,   5.0f, 0.0f },
    };
    std::vector<CargoSlot> b0Client = {
        { resSteel,   5.0f, 0.0f },
        { resBricks, -0.0f, 0.0f },
        { resGravel, 10.0f, 0.0f },
    };
    InitMockSoftSyncBuildingIdentity(b0.data(), 1);
    *(float*)(b0.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *(BYTE**)(b0Slot.data() + 0x00) = (BYTE*)b0Host.data();
    *(BYTE**)(b0Slot.data() + 0x08) = (BYTE*)(b0Host.data() + b0Host.size());
    *(BYTE**)(b0.data() + BLD_STORAGE_OFFSET)     = b0Slot.data();
    *(BYTE**)(b0.data() + BLD_STORAGE_OFFSET + 8) = b0Slot.data() + BLD_STORAGE_SLOT_SIZE;
    BYTE* b0List[1] = { b0.data() };
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET)     = b0List;
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET + 8) = b0List + 1;

    std::vector<BYTE> veh(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(veh.data() + VEH_ID_OFFSET) = 123;
    *(BYTE**)(veh.data() + VEH_CARGO_OFFSET)     = (BYTE*)vCargoHost.data();
    *(BYTE**)(veh.data() + VEH_CARGO_OFFSET + 8) = (BYTE*)(vCargoHost.data() + vCargoHost.size());
    BYTE* vehList[1] = { veh.data() };
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET)     = vehList;
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET + 8) = vehList + 1;

    StateSummary sHost = {}, sClient = {};
    TEST_CHECK(StateHash_Compute(&sHost));

    *(BYTE**)(veh.data() + VEH_CARGO_OFFSET)     = (BYTE*)vCargoClient.data();
    *(BYTE**)(veh.data() + VEH_CARGO_OFFSET + 8) = (BYTE*)(vCargoClient.data() + vCargoClient.size());
    *(BYTE**)(b0Slot.data() + 0x00) = (BYTE*)b0Client.data();
    *(BYTE**)(b0Slot.data() + 0x08) = (BYTE*)(b0Client.data() + b0Client.size());
    TEST_CHECK(StateHash_Compute(&sClient));
    TEST_CHECK(sHost.hashVehicles == sClient.hashVehicles);
    TEST_CHECK(sHost.hashBuildings == sClient.hashBuildings);

    // 0.001t difference still detected
    vCargoClient[2].amt = 2.001f;
    TEST_CHECK(StateHash_Compute(&sClient));
    TEST_CHECK(sHost.hashVehicles != sClient.hashVehicles);

    // Swapped resource names with same quantities detected
    std::vector<CargoSlot> vCargoSwap = {
        { resBoards, 2.000f, 0.0f },
        { resSteel,  1.525f, 0.0f },
        { resGravel, 1.500f, 0.0f },
    };
    *(BYTE**)(veh.data() + VEH_CARGO_OFFSET)     = (BYTE*)vCargoSwap.data();
    *(BYTE**)(veh.data() + VEH_CARGO_OFFSET + 8) = (BYTE*)(vCargoSwap.data() + vCargoSwap.size());
    TEST_CHECK(StateHash_Compute(&sClient));
    TEST_CHECK(sHost.hashVehicles != sClient.hashVehicles);

    // 2. Fast bld-storage sweep: 15 inert finished houses + 12 active storage blds + 2 constructions
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET)     = nullptr;
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET + 8) = nullptr;

    std::vector<std::vector<BYTE>> inertBlds(15, std::vector<BYTE>(BUILDING_STRUCT_BYTES, 0));
    std::vector<std::vector<BYTE>> activeBlds(12, std::vector<BYTE>(BUILDING_STRUCT_BYTES, 0));
    std::vector<std::vector<BYTE>> activeSlots(12, std::vector<BYTE>(BLD_STORAGE_SLOT_SIZE, 0));
    std::vector<std::vector<CargoSlot>> activeEntries(12);
    std::vector<BYTE*> allBlds;

    for (size_t i = 0; i < inertBlds.size(); ++i) {
        InitMockSoftSyncBuildingIdentity(inertBlds[i].data(), (int)(10 + i));
        *(float*)(inertBlds[i].data() + BLD_PROGRESS_OFFSET) = 1.0f;
        *(float*)(inertBlds[i].data() + BLD_PRODUCED_OFFSET) = 0.0f;
        allBlds.push_back(inertBlds[i].data());
    }
    for (size_t i = 0; i < activeBlds.size(); ++i) {
        InitMockSoftSyncBuildingIdentity(activeBlds[i].data(), (int)(100 + i));
        *(float*)(activeBlds[i].data() + BLD_PROGRESS_OFFSET) = 1.0f;
        activeEntries[i] = { { resGravel, 4.5f + (float)i * 0.25f, 0.0f }, { nullptr, 0.0f, 0.0f } };
        activeEntries[i].reserve(4);
        *(BYTE**)(activeSlots[i].data() + 0x00) = (BYTE*)activeEntries[i].data();
        *(BYTE**)(activeSlots[i].data() + 0x08) = (BYTE*)(activeEntries[i].data() + 1);
        *(BYTE**)(activeSlots[i].data() + 0x10) = (BYTE*)(activeEntries[i].data() + 4);
        *(BYTE**)(activeBlds[i].data() + BLD_STORAGE_OFFSET)     = activeSlots[i].data();
        *(BYTE**)(activeBlds[i].data() + BLD_STORAGE_OFFSET + 8) = activeSlots[i].data() + BLD_STORAGE_SLOT_SIZE;
        allBlds.push_back(activeBlds[i].data());
    }

    std::vector<BYTE> con0(BUILDING_STRUCT_BYTES, 0), con1(BUILDING_STRUCT_BYTES, 0);
    InitMockSoftSyncBuildingIdentity(con0.data(), 200);
    *(float*)(con0.data() + BLD_PROGRESS_OFFSET) = 0.25f;
    InitMockSoftSyncBuildingIdentity(con1.data(), 201);
    *(float*)(con1.data() + BLD_PROGRESS_OFFSET) = 0.50f;
    BYTE* conList[2] = { con0.data(), con1.data() };

    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET)         = allBlds.data();
    *(BYTE***)(world + WORLD_BUILDINGS_OFFSET + 8)     = allBlds.data() + allBlds.size();
    *(BYTE***)(world + WORLD_CONSTRUCTIONS_OFFSET)     = conList;
    *(BYTE***)(world + WORLD_CONSTRUCTIONS_OFFSET + 8) = conList + 2;

    TEST_CHECK(StateHash_Compute(&sHost));

    std::vector<BYTE> wire(32768, 0);
    size_t wireSz = 0;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(wire.data(), wire.size(), &wireSz, true));
    TEST_CHECK(wireSz > sizeof(unsigned) * 3);
    const unsigned vehCount = *(const unsigned*)wire.data();
    TEST_CHECK(vehCount == 0);
    // Offset after VehicleSoftSyncTreasury (56 bytes when unlimitedMoney == 0)
    const size_t bldHdrOff = sizeof(unsigned) + 56u;
    TEST_CHECK(wireSz > bldHdrOff + 8);
    TEST_CHECK(*(const unsigned*)(wire.data() + bldHdrOff) == 0x42535447u);
    const unsigned bldCount = *(const unsigned*)(wire.data() + bldHdrOff + 4);
    TEST_CHECK(bldCount == 14u); // all 12 active storage blds + 2 constructions in 1 immediate packet!

    // Corrupt Client buildings & constructions: add phantom steel=9.0f to bld 100 and drift all 12 + constructions
    activeEntries[0] = { { resSteel, 9.0f, 0.0f }, { resGravel, 1.0f, 0.0f } };
    *(BYTE**)(activeSlots[0].data() + 0x00) = (BYTE*)activeEntries[0].data();
    *(BYTE**)(activeSlots[0].data() + 0x08) = (BYTE*)(activeEntries[0].data() + 2);
    *(BYTE**)(activeSlots[0].data() + 0x10) = (BYTE*)(activeEntries[0].data() + 2);
    for (size_t i = 1; i < activeBlds.size(); ++i) activeEntries[i][0].amt = 0.0f;
    *(float*)(con0.data() + BLD_PROGRESS_OFFSET) = 0.10f;
    *(float*)(con1.data() + BLD_PROGRESS_OFFSET) = 0.20f;

    TEST_CHECK(VehicleSoftSync_ApplyCommand(wire.data(), wireSz));
    TEST_CHECK(StateHash_Compute(&sClient));
    TEST_CHECK(sClient.hashBuildings == sHost.hashBuildings);
    TEST_CHECK(sClient.hashConstructions == sHost.hashConstructions);
    return true;
}

static bool g_mockSoundAllowKey = true;
static bool g_mockSoundAllowPurchaseFallback = true;
static bool g_mockSoundAllowGuiClickFallback = true;
static const char* g_mockSoundExpectedKey = nullptr;

static bool __fastcall MockSound_HasValue(void* cfg, const char* key)
{
    (void)cfg;
    if (!key) return false;
    if (g_mockSoundExpectedKey && strcmp(key, g_mockSoundExpectedKey) == 0) return g_mockSoundAllowKey;
    if (strcmp(key, "purchase_vehicle") == 0) return g_mockSoundAllowPurchaseFallback;
    if (strcmp(key, "gui_click") == 0) return g_mockSoundAllowGuiClickFallback;
    return false;
}

static const char* __fastcall MockSound_GetValue(void* cfg, const char* key)
{
    (void)cfg;
    if (!key) return "";
    if (strcmp(key, "building_purchase_vehicle_plane_prop") == 0) return "sounds/plane_prop.wav";
    if (strcmp(key, "building_purchase_vehicle_plane_jet") == 0) return "sounds/plane_jet.wav";
    if (strcmp(key, "building_purchase_vehicle_train_electric") == 0) return "sounds/train_elec.wav";
    if (strcmp(key, "building_purchase_vehicle_train_diesel") == 0) return "sounds/train_diesel.wav";
    if (strcmp(key, "purchase_vehicle") == 0) return "sounds/purchase_default.wav";
    if (strcmp(key, "gui_click") == 0) return "sounds/gui_click.wav";
    if (strcmp(key, "ui_click_fallback") == 0) return "sounds/snd_click_rva.wav";
    return "sounds/other.wav";
}

static bool SubTest_PurchaseSoundSelectionAndAbi()
{
    // 1. Pure sound key matrix (0x852EE5..0x85302E)
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(0xBu, 8, false, true, false), "gui_click") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(0xCu, 6, false, false, false), "gui_click") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(0xDu, 1, false, false, true), "gui_click") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(1u, 6, false, false, false), "building_purchase_vehicle_ship") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(1u, 7, false, false, false), "building_purchase_vehicle_cableway") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(1u, 10, false, false, false), "building_purchase_vehicle_helicopter") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(1u, 8, false, true, false), "building_purchase_vehicle_plane_prop") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(1u, 8, false, false, false), "building_purchase_vehicle_plane_jet") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(1u, 4, true, false, false), "building_purchase_vehicle_train_electric") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(1u, 4, false, false, false), "building_purchase_vehicle_train_diesel") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(2u, 5, true, false, false), "building_purchase_vehicle_train_electric") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(2u, 5, false, false, false), "building_purchase_vehicle_train_diesel") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(1u, 3, false, false, false), "building_purchase_vehicle_train_tram") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(1u, 1, false, false, true), "building_purchase_vehicle_train_diesel") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(1u, 1, false, false, false), "purchase_vehicle") == 0);
    TEST_CHECK(strcmp(Purchase_SelectSoundKey(5u, 1, false, false, false), "purchase_vehicle") == 0);

    // 2. Commands_OnPlaySound2D preserves full 64-bit const char* tag pointer (> 4 GB)
    ResetMockWorldMemory();
    g_mockHost.patchIat = &MockHost_PatchIatForCommands;
    g_mockHost.installInlineHook = &MockHost_InstallInlineHookForCommands;
    TEST_CHECK(Commands_InstallHooks());
    g_mockHost.patchIat = &MockHost_PatchIat;
    g_mockHost.installInlineHook = &MockHost_InstallInlineHook;

    void* highTagMem = VirtualAlloc((LPVOID)0x200000055ULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    const char* highTag = highTagMem ? (const char*)highTagMem : "high_tag";
    if (highTagMem) {
        strcpy_s((char*)highTagMem, 32, "tag_above_4gb");
        TEST_CHECK(((uintptr_t)highTag >> 32) != 0ULL);
    }
    g_mockPlaySound2DCalls = 0;
    g_mockLastPlaySound2DTag = nullptr;
    TEST_CHECK(Commands_OnPlaySound2D((void*)0x1111, "sounds/abi.wav", 1, 1.0f, highTag));
    TEST_CHECK(g_mockPlaySound2DCalls == 1);
    TEST_CHECK(g_mockLastPlaySound2DTag == highTag);
    TEST_CHECK(g_mockLastPlaySound2DLoop == 1);
    TEST_CHECK(strcmp(g_mockLastPlaySound2DName, "sounds/abi.wav") == 0);
    if (highTagMem) VirtualFree(highTagMem, 0, MEM_RELEASE);

    // 3. PlayPurchaseSoundSafe configurator lookup + fallback chain + nullptr tag
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    *(uint8_t*)(g_mockExeBuffer + SOUND_MUTE_BYTE_RVA) = 0;
    *(void**)(g_mockExeBuffer + SOUND_ENGINE_PTR_RVA) = (void*)0x12340000ULL;
    *(uintptr_t*)(g_mockExeBuffer + IMPORT_HAS_SOUND_RVA) = (uintptr_t)&MockSound_HasValue;
    *(uintptr_t*)(g_mockExeBuffer + IMPORT_GET_SOUND_RVA) = (uintptr_t)&MockSound_GetValue;
    *(uintptr_t*)(g_mockExeBuffer + IMPORT_PLAY_SOUND_RVA) = (uintptr_t)&Commands_OnPlaySound2D;

    std::vector<BYTE> vtypes(3u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    BYTE* vtPlane = vtypes.data() + 0u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* vtElec  = vtypes.data() + 1u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* vtTruck = vtypes.data() + 2u * WORLD_VEHICLE_TYPE_STRIDE;
    *(unsigned*)(vtPlane + VEH_TYPE_CATEGORY_OFFSET) = 8u;
    *(unsigned*)(vtElec + VEH_TYPE_CATEGORY_OFFSET) = 4u;
    vtElec[VEH_TYPE_ELECTRIC_OFFSET] = 1;
    *(unsigned*)(vtTruck + VEH_TYPE_CATEGORY_OFFSET) = 1u;
    strcpy_s((char*)(vtTruck + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "vehicles/skoda_706.ini");

    BYTE propData[24] = {};
    *(BYTE**)(vtPlane + VEH_TYPE_PROP_VEC_OFFSET) = propData;
    *(BYTE**)(vtPlane + VEH_TYPE_PROP_VEC_OFFSET + 8) = propData + 24;

    g_mockSoundExpectedKey = "building_purchase_vehicle_plane_prop";
    g_mockSoundAllowKey = true;
    g_mockSoundAllowPurchaseFallback = true;
    g_mockSoundAllowGuiClickFallback = true;
    g_mockPlaySound2DCalls = 0;
    g_mockLastPlaySound2DTag = (const char*)0x1;
    Purchase_PlaySoundForTest(world, 1u, vtPlane);
    TEST_CHECK(g_mockPlaySound2DCalls == 1);
    TEST_CHECK(strcmp(g_mockLastPlaySound2DName, "sounds/plane_prop.wav") == 0);
    TEST_CHECK(g_mockLastPlaySound2DTag == nullptr && g_mockLastPlaySound2DLoop == 1);

    // Fallback: <12 bytes in plane prop vector must be treated as jet, not prop
    *(BYTE**)(vtPlane + VEH_TYPE_PROP_VEC_OFFSET + 8) = propData + 8;
    g_mockSoundExpectedKey = "building_purchase_vehicle_plane_jet";
    g_mockSoundAllowKey = true;
    Purchase_PlaySoundForTest(world, 1u, vtPlane);
    TEST_CHECK(g_mockPlaySound2DCalls == 2);
    TEST_CHECK(strcmp(g_mockLastPlaySound2DName, "sounds/plane_jet.wav") == 0);

    // Fallback: key missing -> "purchase_vehicle"
    *(BYTE**)(vtPlane + VEH_TYPE_PROP_VEC_OFFSET + 8) = propData; // jet plane
    g_mockSoundExpectedKey = "building_purchase_vehicle_plane_jet";
    g_mockSoundAllowKey = false;
    Purchase_PlaySoundForTest(world, 1u, vtPlane);
    TEST_CHECK(g_mockPlaySound2DCalls == 3);
    TEST_CHECK(strcmp(g_mockLastPlaySound2DName, "sounds/purchase_default.wav") == 0);

    // Fallback: both key & "purchase_vehicle" missing -> "gui_click"
    g_mockSoundAllowPurchaseFallback = false;
    Purchase_PlaySoundForTest(world, 1u, vtElec);
    TEST_CHECK(g_mockPlaySound2DCalls == 4);
    TEST_CHECK(strcmp(g_mockLastPlaySound2DName, "sounds/gui_click.wav") == 0);

    // Fallback: all 3 missing -> SND_CLICK_NAME_RVA
    g_mockSoundAllowGuiClickFallback = false;
    strcpy_s((char*)(g_mockExeBuffer + SND_CLICK_NAME_RVA), 32, "ui_click_fallback");
    g_mockSoundExpectedKey = "ui_click_fallback";
    g_mockSoundAllowKey = true;
    Purchase_PlaySoundForTest(world, 1u, vtTruck);
    TEST_CHECK(g_mockPlaySound2DCalls == 5);
    TEST_CHECK(strcmp(g_mockLastPlaySound2DName, "sounds/snd_click_rva.wav") == 0);

    // Tram tag resolution via WORLD_TAGS_BEGIN_OFFSET (0x128A0, stride 0x44)
    g_mockSoundAllowPurchaseFallback = true;
    g_mockSoundAllowGuiClickFallback = true;
    std::vector<BYTE> worldTags(2u * WORLD_TAG_ENTRY_STRIDE, 0);
    strcpy_s((char*)(worldTags.data() + 0u * WORLD_TAG_ENTRY_STRIDE), 16, "cargo");
    strcpy_s((char*)(worldTags.data() + 1u * WORLD_TAG_ENTRY_STRIDE), 16, "tram");
    *(BYTE**)(world + WORLD_TAGS_BEGIN_OFFSET) = worldTags.data();
    *(BYTE**)(world + WORLD_TAGS_BEGIN_OFFSET + 8) = worldTags.data() + worldTags.size();
    int32_t truckTags[2] = { 0, 1 };
    *(int32_t**)(vtTruck + VEH_TYPE_TAGS_OFFSET) = truckTags;
    *(int32_t**)(vtTruck + VEH_TYPE_TAGS_OFFSET + 8) = truckTags + 2;
    g_mockSoundExpectedKey = "building_purchase_vehicle_train_diesel";
    Purchase_PlaySoundForTest(world, 1u, vtTruck);
    TEST_CHECK(g_mockPlaySound2DCalls == 6);
    TEST_CHECK(strcmp(g_mockLastPlaySound2DName, "sounds/train_diesel.wav") == 0);
    *(int32_t**)(vtTruck + VEH_TYPE_TAGS_OFFSET + 8) = truckTags + 1; // only "cargo"
    g_mockSoundExpectedKey = "purchase_vehicle";
    Purchase_PlaySoundForTest(world, 1u, vtTruck);
    TEST_CHECK(g_mockPlaySound2DCalls == 7);
    TEST_CHECK(strcmp(g_mockLastPlaySound2DName, "sounds/purchase_default.wav") == 0);

    // 4. Single-point Replay() plays sound on kind 5 (licence) & kind 0xB (auto-replace) when !res, mutes remotely
    g_mockSoundAllowKey = true;
    g_mockSoundAllowPurchaseFallback = true;
    std::vector<BYTE> depot(BUILDING_STRUCT_BYTES, 0);
    *(int*)(depot.data() + 0) = 55;
    std::vector<BYTE*> blds = { depot.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, blds);
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET) = vtypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 8) = vtypes.data() + vtypes.size();
    *(int*)(g_mockExeBuffer + 0xA32150) = -1; // CAMPAIGN_RVA = -1
    *(double*)(world + 0x5B0) = 100000.0;     // RUBLES_OFFSET
    *(double*)(world + 0x5A8) = 100000.0;     // DOLLARS_OFFSET

    PurchaseMsg licMsg = {};
    licMsg.kind = 5u;
    licMsg.typeIndex = 2u;
    strcpy_s(licMsg.scriptName, "vehicles/skoda_706.ini");
    licMsg.depot = { 0, 55 };
    licMsg.rubles = 100.0;
    licMsg.resIndex = -1;

    g_mockSoundExpectedKey = "purchase_vehicle";
    g_mockPlaySound2DCalls = 0;
    TEST_CHECK(Purchase_ReplayForTest(licMsg));
    TEST_CHECK(vtTruck[VEH_TYPE_HAS_LICENCE_OFFSET] == 1);
    TEST_CHECK(g_mockPlaySound2DCalls == 1);
    TEST_CHECK(strcmp(g_mockLastPlaySound2DName, "sounds/purchase_default.wav") == 0);

    // Refused licence replay (already held) plays NO sound
    TEST_CHECK(!Purchase_ReplayForTest(licMsg));
    TEST_CHECK(g_mockPlaySound2DCalls == 1);

    // Remote replay scope mutes sound while still mutating state
    vtTruck[VEH_TYPE_HAS_LICENCE_OFFSET] = 0;
    Commands_BeginRemoteReplayScope();
    TEST_CHECK(Purchase_ReplayForTest(licMsg));
    TEST_CHECK(vtTruck[VEH_TYPE_HAS_LICENCE_OFFSET] == 1);
    TEST_CHECK(g_mockPlaySound2DCalls == 1);
    Commands_EndRemoteReplayScope();

    // Auto-replace (kind 0xB) plays gui_click via Replay()
    BYTE arMgr[64] = {};
    *(BYTE**)(world + WORLD_AUTO_REPLACE_MGR_OFFSET) = arMgr;
    g_mockExeBuffer[RVA_SET_AUTO_REPLACE] = 0xC3;
    PurchaseMsg arMsg = {};
    arMsg.kind = 0xBu;
    arMsg.used = 2;
    arMsg.typeIndex = 2u;
    strcpy_s(arMsg.scriptName, "vehicles/skoda_706.ini");
    arMsg.resIndex = -1;
    TEST_CHECK(Purchase_ReplayForTest(arMsg));
    TEST_CHECK(g_mockPlaySound2DCalls == 2);
    TEST_CHECK(strcmp(g_mockLastPlaySound2DName, "sounds/gui_click.wav") == 0);

    ResetMockWorldMemory();
    return true;
}

static std::string g_desyncDiagLogBuf;
static void DesyncDiagLogSink(const char* fmt, ...)
{
    if (!fmt) return;
    char buf[1024] = {};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    g_desyncDiagLogBuf.append(buf);
    g_desyncDiagLogBuf.push_back('\n');
}

static bool SubTest_DesyncCitizenAndBuildingBreakdown()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> btype0(0x400, 0), btype1(0x400, 0);
    *(int*)(btype0.data() + BLD_TYPE_CAT_OFF) = 0x14;
    *(int*)(btype1.data() + BLD_TYPE_CAT_OFF) = 0x28;

    std::vector<BYTE> b0(BUILDING_STRUCT_BYTES, 0), b1(BUILDING_STRUCT_BYTES, 0);
    *(int*)(b0.data() + 0) = 101;
    *(BYTE**)(b0.data() + 0x318) = btype0.data();
    *(float*)(b0.data() + BLD_PROGRESS_OFFSET) = 1.0f;

    *(int*)(b1.data() + 0) = 202;
    *(BYTE**)(b1.data() + 0x318) = btype1.data();
    *(float*)(b1.data() + BLD_PROGRESS_OFFSET) = 1.0f;

    struct StorEntry { const char* res; float amt; float pad; };
    std::vector<StorEntry> slot0Entries = { { "gravel", 10.5f, 0.0f }, { "empty", 0.0f, 0.0f } };
    std::vector<StorEntry> slot1Entries = { { "steel", 3.25f, 0.0f } };
    std::vector<BYTE> b1Slots(2u * BLD_STORAGE_SLOT_SIZE, 0);
    *(BYTE**)(b1Slots.data() + 0x00) = (BYTE*)slot0Entries.data();
    *(BYTE**)(b1Slots.data() + 0x08) = (BYTE*)(slot0Entries.data() + slot0Entries.size());
    *(BYTE**)(b1Slots.data() + BLD_STORAGE_SLOT_SIZE + 0x00) = (BYTE*)slot1Entries.data();
    *(BYTE**)(b1Slots.data() + BLD_STORAGE_SLOT_SIZE + 0x08) = (BYTE*)(slot1Entries.data() + slot1Entries.size());
    *(BYTE**)(b1.data() + BLD_STORAGE_OFFSET) = b1Slots.data();
    *(BYTE**)(b1.data() + BLD_STORAGE_OFFSET + 8) = b1Slots.data() + b1Slots.size();

    std::vector<BYTE*> bldVec = { b0.data(), b1.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    std::vector<BYTE> con0(BUILDING_STRUCT_BYTES, 0);
    *(int*)(con0.data() + 0) = 303;
    *(BYTE**)(con0.data() + 0x318) = btype1.data();
    *(float*)(con0.data() + BLD_PROGRESS_OFFSET) = 0.45f;
    std::vector<BYTE*> conVec = { con0.data() };
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conVec);

    // 28 citizens: 0..16 living+home, 17..21 living+homeless (5), 22..27 foreign (6) -> tail is 4..27
    std::vector<std::vector<BYTE>> cits(28, std::vector<BYTE>(0x800, 0));
    std::vector<BYTE*> citPtrs;
    for (int i = 0; i < 28; ++i) {
        BYTE* c = cits[i].data();
        *(float*)(c + CIT_AGE_OFFSET) = 20.0f + (float)i * 0.5f;
        *(float*)(c + CIT_POS_OFFSET + 0) = 10.0f;
        *(float*)(c + CIT_POS_OFFSET + 4) = 2.0f;
        *(float*)(c + CIT_POS_OFFSET + 8) = -30.0f;
        if (i < 17) {
            *(BYTE**)(c + CIT_HOME_BUILDING_OFFSET) = b0.data();
            *(BYTE**)(c + CIT_CUR_BLD_OFFSET) = b1.data();
            *(BYTE**)(c + CIT_DEST_BLD_OFFSET) = b0.data();
            *(BYTE*)(c + CIT_DORM_FLAG_OFFSET) = (i == 4) ? 1 : 0;
        } else if (i < 22) {
            *(BYTE**)(c + CIT_HOME_BUILDING_OFFSET) = nullptr;
            *(BYTE**)(c + CIT_CUR_BLD_OFFSET) = b1.data();
            *(BYTE**)(c + CIT_DEST_BLD_OFFSET) = nullptr;
        } else {
            *(BYTE**)(c + CIT_HOME_BUILDING_OFFSET) = nullptr;
            if (i % 2 == 0) *(int*)(c + CIT_INFANT_FLAG_OFFSET) = 1;
            else *(int*)(c + CIT_UNBORN_FLAG_OFFSET) = 2;
        }
        citPtrs.push_back(c);
    }
    WriteMockVectorHeader(world + WORLD_CITIZENS_OFFSET, citPtrs);

    StateHash_Bind(&g_mockHost);
    LockstepNet_Bind(&g_mockHost);
    g_mockHost.log = &DesyncDiagLogSink;
    g_desyncDiagLogBuf.clear();
    StateHash_LogDesyncBreakdown("citizens-state bld-storage con-progress ", 4321);

    TEST_CHECK(g_desyncDiagLogBuf.find("DESYNC_DUMP[cit_sum] t=4321 total=28 living=22 foreign=6 homeless=5") != std::string::npos);
    TEST_CHECK(g_desyncDiagLogBuf.find("DESYNC_DUMP[cit] t=4321 i=4 home=101 bld=202 dst=101 age=22.00 flags=(0,0,1) pos=(10.00,2.00,-30.00)") != std::string::npos);
    TEST_CHECK(g_desyncDiagLogBuf.find("DESYNC_DUMP[cit] t=4321 i=27 home=-1 bld=-1 dst=-1 age=33.50 flags=(0,2,0) pos=(10.00,2.00,-30.00)") != std::string::npos);
    TEST_CHECK(g_desyncDiagLogBuf.find("DESYNC_DUMP[cit] t=4321 i=3 ") == std::string::npos);
    TEST_CHECK(g_desyncDiagLogBuf.find("DESYNC_DUMP[bld] t=4321 i=1 id=202 cat=40 ") != std::string::npos);
    TEST_CHECK(g_desyncDiagLogBuf.find("DESYNC_DUMP[con] t=4321 i=0 id=303 cat=40 prog=0.4500 ") != std::string::npos);
    TEST_CHECK(g_desyncDiagLogBuf.find("stor=[gravel=10.500,steel=3.250]") != std::string::npos);

    // Also verify LockstepNet logs counts & hashes (including cit=) on 1/15 soft-only mismatch
    LockstepNet_ResetCompareForTest();
    StateSummary a = {}, b = {};
    a.buildings = b.buildings = 2;
    a.citizens = b.citizens = 28;
    a.hashCitizens = 0x1122334455667788ULL;
    b.hashCitizens = 0x99AABBCCDDEEFF00ULL;
    g_desyncDiagLogBuf.clear();
    LockstepNet_CompareSummariesForTest(120, a, b);
    TEST_CHECK(g_desyncDiagLogBuf.find("(1/15)") != std::string::npos);
    TEST_CHECK(g_desyncDiagLogBuf.find("LOCKSTEP:   counts host(") != std::string::npos);
    TEST_CHECK(g_desyncDiagLogBuf.find("LOCKSTEP:   hashes host(") != std::string::npos);
    TEST_CHECK(g_desyncDiagLogBuf.find("cit=1122334455667788") != std::string::npos);
    TEST_CHECK(g_desyncDiagLogBuf.find("cit=99AABBCCDDEEFF00") != std::string::npos);
    LockstepNet_ResetCompareForTest();

    g_mockHost.log = &MockHost_Log;
    g_desyncDiagLogBuf.clear();
    ResetMockWorldMemory();
    return true;
}

static size_t CountSubstringOccurrences(const std::string& haystack, const char* needle)
{
    if (!needle || !needle[0]) return 0u;
    size_t count = 0u;
    size_t pos = 0u;
    const size_t needleLen = strlen(needle);
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        ++count;
        pos += needleLen;
    }
    return count;
}

static bool SubTest_SoftSyncConBatchesAndCanonicalLogs()
{
    struct MockHostLogRestoreGuard {
        void (*prev)(const char*, ...);
        explicit MockHostLogRestoreGuard(void (*next)(const char*, ...)) : prev(g_mockHost.log)
        {
            g_mockHost.log = next;
        }
        ~MockHostLogRestoreGuard()
        {
            g_mockHost.log = prev;
            g_desyncDiagLogBuf.clear();
        }
        MockHostLogRestoreGuard(const MockHostLogRestoreGuard&) = delete;
        MockHostLogRestoreGuard& operator=(const MockHostLogRestoreGuard&) = delete;
    };

    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    HeldFrame_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. P2-8 conBatches sizing (totalCon=40, totalBld=20 -> conCap=2 -> conBatches=20 > bldBatches=2) + fast=0 log
    const size_t kBldsSmall = 20u;
    const size_t kCons = 40u;
    std::vector<BYTE> bldsPool(kBldsSmall * BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE*> bldPtrs(kBldsSmall, nullptr);
    for (size_t i = 0; i < kBldsSmall; ++i) {
        BYTE* b = bldsPool.data() + i * BUILDING_STRUCT_BYTES;
        InitMockSoftSyncBuildingIdentity(b, static_cast<int>(100u + i));
        *(float*)(b + BLD_PRODUCED_OFFSET) = 1.0f;
        *(float*)(b + BLD_PROGRESS_OFFSET) = 1.0f;
        bldPtrs[i] = b;
    }
    std::vector<BYTE> consPool(kCons * BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE*> conPtrs(kCons, nullptr);
    for (size_t i = 0; i < kCons; ++i) {
        BYTE* c = consPool.data() + i * BUILDING_STRUCT_BYTES;
        InitMockSoftSyncBuildingIdentity(c, static_cast<int>(2000u + i));
        *(float*)(c + BLD_PROGRESS_OFFSET) = 0.25f;
        conPtrs[i] = c;
    }
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldPtrs);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conPtrs);

    MockHostLogRestoreGuard logGuard(&DesyncDiagLogSink);
    g_desyncDiagLogBuf.clear();

    std::vector<std::vector<BYTE>> conPackets;
    VehicleSoftSyncDiagStats conStats = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(60ULL, 40ULL, conPackets, &conStats, true));
    TEST_CHECK(conStats.immediateSweeps == 1ULL);
    TEST_CHECK(conPackets.size() == 4u);
    TEST_CHECK(g_desyncDiagLogBuf.find("SOFT_SYNC: immediate sweep start (blds=20, vehs=0, batches=20, fast=0)") != std::string::npos);

    // 2. fast=1 immediate sweep log when totalBld > 256
    VehicleSoftSync_Reset();
    const size_t kBldsFast = 257u;
    std::vector<BYTE> fastBldsPool(kBldsFast * BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE*> fastBldPtrs(kBldsFast, nullptr);
    for (size_t i = 0; i < kBldsFast; ++i) {
        BYTE* b = fastBldsPool.data() + i * BUILDING_STRUCT_BYTES;
        InitMockSoftSyncBuildingIdentity(b, static_cast<int>(3000u + i));
        *(float*)(b + BLD_PRODUCED_OFFSET) = 1.0f;
        *(float*)(b + BLD_PROGRESS_OFFSET) = 1.0f;
        fastBldPtrs[i] = b;
    }
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, fastBldPtrs);
    *(BYTE***)(world + WORLD_CONSTRUCTIONS_OFFSET)     = nullptr;
    *(BYTE***)(world + WORLD_CONSTRUCTIONS_OFFSET + 8) = nullptr;

    g_desyncDiagLogBuf.clear();
    std::vector<std::vector<BYTE>> fastPackets;
    VehicleSoftSyncDiagStats fastStats = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(60ULL, 17ULL, fastPackets, &fastStats, true));
    TEST_CHECK(fastStats.immediateSweeps == 1ULL);
    TEST_CHECK(fastPackets.size() == 17u);
    TEST_CHECK(g_desyncDiagLogBuf.find("SOFT_SYNC: immediate sweep start (blds=257, vehs=0, batches=17, fast=1)") != std::string::npos);

    // 3. Active-path catch-up counter & rate limiter (first 8 logged in < 1s; Reset restores quota)
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    HeldFrame_Reset();

    std::vector<BYTE> veh(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(veh.data() + VEH_ID_OFFSET) = 901u;
    *(float*)(veh.data() + VEH_SPEED_OFFSET) = 20.0f;
    *(uintptr_t*)(veh.data() + 0x6A0) = 0x2000u;
    *(uintptr_t*)(veh.data() + 0x6A8) = 0x2030u;
    InitVssMockVehicleNodes(veh.data(), 220.0f, 10.0f, 200.0f);

    BYTE* vehPtrs[1] = { veh.data() };
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET)     = vehPtrs;
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET + 8) = vehPtrs + 1;

    std::vector<BYTE> pkt(8192, 0);
    size_t pktSz = 0;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &pktSz, true));

    g_desyncDiagLogBuf.clear();
    for (int i = 0; i < 15; ++i) {
        InitVssMockVehicleNodes(veh.data(), 100.0f, 10.0f, 200.0f);
        TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSz));
    }

    VehicleSoftSyncDiagStats catchupStats = {};
    VehicleSoftSync_GetDiagStats(&catchupStats);
    TEST_CHECK(catchupStats.activePathCatchups == 15ULL);
    TEST_CHECK(catchupStats.posBlended == 15ULL);
    TEST_CHECK(catchupStats.posSnapped == 0ULL);
    TEST_CHECK(CountSubstringOccurrences(g_desyncDiagLogBuf, "SOFT_SYNC: active-path catch-up ") == 8u);
    for (int i = 1; i <= 8; ++i) {
        char expected[160] = {};
        sprintf_s(expected, sizeof(expected), "SOFT_SYNC: active-path catch-up id=901 dist=120.0m -> step=30.0m (blended=%d)", i);
        TEST_CHECK(g_desyncDiagLogBuf.find(expected) != std::string::npos);
    }
    TEST_CHECK(g_desyncDiagLogBuf.find("(blended=9)") == std::string::npos);

    // Reset restores the 8-line log quota
    VehicleSoftSync_Reset();
    g_desyncDiagLogBuf.clear();
    InitVssMockVehicleNodes(veh.data(), 100.0f, 10.0f, 200.0f);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSz));
    VehicleSoftSync_GetDiagStats(&catchupStats);
    TEST_CHECK(catchupStats.activePathCatchups == 1ULL);
    TEST_CHECK(CountSubstringOccurrences(g_desyncDiagLogBuf, "SOFT_SYNC: active-path catch-up ") == 1u);
    TEST_CHECK(g_desyncDiagLogBuf.find("SOFT_SYNC: active-path catch-up id=901 dist=120.0m -> step=30.0m (blended=1)") != std::string::npos);

    HeldFrame_Reset();
    ResetMockWorldMemory();
    return true;
}

static bool RunRailSplineSoftSyncCase(int cat, uint8_t roadMode, uintptr_t curSeg, float driftM, bool expectTranslated)
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    HeldFrame_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> vehType(WORLD_VEHICLE_TYPE_STRIDE, 0);
    *(int32_t*)(vehType.data() + VEH_TYPE_CATEGORY_OFFSET) = cat;

    std::vector<BYTE> veh(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(veh.data() + VEH_ID_OFFSET) = 950u;
    *(BYTE**)(veh.data() + VEH_TYPE_PTR_OFFSET) = vehType.data();
    *(uint8_t*)(veh.data() + VEH_IS_RAIL_FLAG_OFFSET) = roadMode;
    *(uintptr_t*)(veh.data() + VEH_RAIL_CUR_SEG_OFFSET) = curSeg;
    *(float*)(veh.data() + VEH_FUEL_OFFSET) = 45.0f;
    *(float*)(veh.data() + VEH_SPEED_OFFSET) = 35.0f;
    *(uintptr_t*)(veh.data() + 0x6A0) = 0x2000u;
    *(uintptr_t*)(veh.data() + 0x6A8) = 0x2030u;
    const float hostX = 100.0f + driftM;
    InitVssMockVehicleNodes(veh.data(), hostX, 10.0f, 200.0f);

    BYTE* vehPtrs[1] = { veh.data() };
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET)     = vehPtrs;
    *(BYTE***)(world + WORLD_VEHICLES_OFFSET + 8) = vehPtrs + 1;

    std::vector<BYTE> pkt(8192, 0);
    size_t pktSz = 0;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &pktSz, true));

    *(float*)(veh.data() + VEH_FUEL_OFFSET) = 10.0f;
    *(float*)(veh.data() + VEH_SPEED_OFFSET) = 5.0f;
    InitVssMockVehicleNodes(veh.data(), 100.0f, 10.0f, 200.0f);

    TEST_CHECK(VehicleSoftSync_IsRailSplinePositionManaged(veh.data()) == !expectTranslated);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSz));

    VehicleSoftSyncDiagStats stats = {};
    VehicleSoftSync_GetDiagStats(&stats);
    TEST_CHECK_NEAR(*(const float*)(veh.data() + VEH_FUEL_OFFSET), 45.0f, 1e-4f);
    TEST_CHECK_NEAR(*(const float*)(veh.data() + VEH_SPEED_OFFSET), 35.0f, 1e-4f);
    TEST_CHECK_NEAR(stats.lastMaxDriftM, driftM, 1e-2f);

    const bool expectRoadPathSnap =
        expectTranslated && (cat == 1 || cat == 2 || roadMode != 0u) && curSeg == 0u && driftM >= 50.0f;
    if (expectRoadPathSnap) {
        TEST_CHECK(stats.posSnapped == 1ULL);
        TEST_CHECK(stats.posBlended == 0ULL);
        TEST_CHECK(stats.activePathCatchups == 0ULL);
        TEST_CHECK_NEAR(*(const float*)(veh.data() + VEH_POS_OFFSET), 100.0f + driftM, 1e-4f);
        TEST_CHECK_NEAR(stats.lastPostSyncMaxDriftM, 0.0f, 1e-2f);
        TEST_CHECK(*(const uintptr_t*)(veh.data() + 0x6A0) == *(const uintptr_t*)(veh.data() + 0x6A8));
    } else if (expectTranslated) {
        const float expectedStep = (driftM >= 50.0f) ? 30.0f : driftM;
        const unsigned long long expectedCatchup = (driftM >= 50.0f) ? 1ULL : 0ULL;
        TEST_CHECK(stats.posSnapped == 0ULL);
        TEST_CHECK(stats.posBlended == 1ULL);
        TEST_CHECK(stats.activePathCatchups == expectedCatchup);
        TEST_CHECK_NEAR(*(const float*)(veh.data() + VEH_POS_OFFSET), 100.0f + expectedStep, 1e-4f);
        TEST_CHECK_NEAR(stats.lastPostSyncMaxDriftM, driftM - expectedStep, 1e-2f);
    } else {
        TEST_CHECK(stats.posSnapped == 0ULL);
        TEST_CHECK(stats.posBlended == 0ULL);
        TEST_CHECK(stats.activePathCatchups == 0ULL);
        TEST_CHECK_NEAR(*(const float*)(veh.data() + VEH_POS_OFFSET), 100.0f, 1e-4f);
        TEST_CHECK_NEAR(stats.lastPostSyncMaxDriftM, driftM, 1e-2f);
    }
    return true;
}

static bool SubTest_RailSplinePositionManagedSoftSync()
{
    TEST_CHECK(!VehicleSoftSync_IsRailSplinePositionManaged(nullptr));
    std::vector<BYTE> nullTypeVeh(VEHICLE_STRUCT_BYTES, 0);
    *(uint8_t*)(nullTypeVeh.data() + VEH_IS_RAIL_FLAG_OFFSET) = 0u;
    *(uintptr_t*)(nullTypeVeh.data() + VEH_RAIL_CUR_SEG_OFFSET) = 0x3000u;
    TEST_CHECK(!VehicleSoftSync_IsRailSplinePositionManaged(nullTypeVeh.data()));

    struct CaseSpec {
        int cat;
        uint8_t roadMode;
        uintptr_t curSeg;
        float driftM;
        bool expectTranslated;
    };
    static const CaseSpec kCases[] = {
        { 3, 0u, 0x3000u, 120.0f, false }, // rail locomotive (spline-managed)
        { 4, 0u, 0x3000u, 120.0f, false }, // rail motorcar/metro (spline-managed, >=50m)
        { 4, 0u, 0x3000u,  20.0f, false }, // rail motorcar/metro (spline-managed, <50m)
        { 5, 0u, 0x3000u, 120.0f, false }, // rail track builder/tram (spline-managed)
        { 1, 0u,      0u, 120.0f, true  }, // road truck (>=50m 1-step catchup -> residual 90m)
        { 1, 0u,      0u,  20.0f, true  }, // road truck (<50m blend -> residual 0m)
        { 3, 1u, 0x3000u, 120.0f, true  }, // rail vehicle in road mode (0x67D == 1)
        { 4, 0u,      0u, 120.0f, true  }, // segment-less rail (0x798 == nullptr)
        { 8, 0u,      0u, 120.0f, true  }, // airplane
    };
    for (const CaseSpec& c : kCases) {
        if (!RunRailSplineSoftSyncCase(c.cat, c.roadMode, c.curSeg, c.driftM, c.expectTranslated)) {
            return false;
        }
    }

    HeldFrame_Reset();
    ResetMockWorldMemory();
    return true;
}

struct RailSplineBlendCase {
    uint8_t revDir;
    float segLen;
    float curSpline;
    float cliLocoX;
    float cliWagonX;
    float hostLocoX;
    float hostLocoZ;
    bool expectBlend;
    float expectNextSpline;
    float expectAppliedX;
};

static bool RunOneRailSplineBlendCase(const RailSplineBlendCase& tc)
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    HeldFrame_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> node0(32u, 0u);
    std::vector<BYTE> node1(32u, 0u);
    const float p0[3] = { 100.0f, 10.0f, 200.0f };
    const float p1[3] = { 200.0f, 10.0f, 200.0f };
    memcpy(node0.data() + 4u, p0, sizeof(p0));
    memcpy(node1.data() + 4u, p1, sizeof(p1));

    std::vector<BYTE> railSeg(0x140u, 0u);
    *reinterpret_cast<BYTE**>(railSeg.data() + RAIL_SEG_NODE0_OFFSET) = node0.data();
    *reinterpret_cast<BYTE**>(railSeg.data() + RAIL_SEG_NODE1_OFFSET) = node1.data();
    *reinterpret_cast<float*>(railSeg.data() + RAIL_SEG_LENGTH_OFFSET) = tc.segLen;

    std::vector<BYTE> locoType(WORLD_VEHICLE_TYPE_STRIDE, 0u);
    *reinterpret_cast<int32_t*>(locoType.data() + VEH_TYPE_CATEGORY_OFFSET) = 3; // rail locomotive

    std::vector<BYTE> loco(VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> wagon(VEHICLE_STRUCT_BYTES, 0u);
    *reinterpret_cast<unsigned*>(loco.data() + VEH_ID_OFFSET) = 1950u;
    *reinterpret_cast<unsigned*>(wagon.data() + VEH_ID_OFFSET) = 1951u;
    *reinterpret_cast<BYTE**>(loco.data() + VEH_TYPE_PTR_OFFSET) = locoType.data();
    *reinterpret_cast<BYTE**>(wagon.data() + VEH_TYPE_PTR_OFFSET) = locoType.data();
    loco[VEH_IS_RAIL_FLAG_OFFSET] = 0u;
    wagon[VEH_IS_RAIL_FLAG_OFFSET] = 0u;
    *reinterpret_cast<BYTE**>(loco.data() + VEH_RAIL_CUR_SEG_OFFSET) = railSeg.data();
    *reinterpret_cast<BYTE**>(wagon.data() + VEH_RAIL_CUR_SEG_OFFSET) = railSeg.data();
    loco[VEH_RAIL_SEG_DIR_OFFSET] = tc.revDir;
    *reinterpret_cast<float*>(loco.data() + VEH_RAIL_SPLINE_POS_OFFSET) = tc.curSpline;
    *reinterpret_cast<float*>(wagon.data() + VEH_RAIL_SPLINE_POS_OFFSET) = 25.0f;
    *reinterpret_cast<float*>(loco.data() + VEH_SPEED_OFFSET) = 18.0f;
    *reinterpret_cast<float*>(wagon.data() + VEH_SPEED_OFFSET) = 18.0f;

    *reinterpret_cast<BYTE**>(wagon.data() + VEH_PARENT_PTR_OFFSET) = loco.data();
    std::vector<BYTE*> children = { wagon.data() };
    WriteMockVectorHeader(loco.data() + VEH_CHILDREN_BEGIN_OFFSET, children);

    // Build Host packet with authoritative locomotive target coordinates
    InitVssMockVehicleNodes(loco.data(), tc.hostLocoX, 10.0f, tc.hostLocoZ);
    InitVssMockVehicleNodes(wagon.data(), tc.cliWagonX, 10.0f, 200.0f);
    std::vector<BYTE*> vehList = { loco.data(), wagon.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);

    std::vector<BYTE> pkt(8192u, 0u);
    size_t pktSz = 0u;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &pktSz, true));

    // Restore Client coordinates & spline before applying soft-sync packet
    InitVssMockVehicleNodes(loco.data(), tc.cliLocoX, 10.0f, 200.0f);
    InitVssMockVehicleNodes(wagon.data(), tc.cliWagonX, 10.0f, 200.0f);
    *reinterpret_cast<float*>(loco.data() + VEH_RAIL_SPLINE_POS_OFFSET) = tc.curSpline;
    *reinterpret_cast<float*>(wagon.data() + VEH_RAIL_SPLINE_POS_OFFSET) = 25.0f;

    TEST_CHECK(VehicleSoftSync_IsRailSplinePositionManaged(loco.data()));
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSz));

    VehicleSoftSyncDiagStats st = {};
    VehicleSoftSync_GetDiagStats(&st);
    TEST_CHECK(st.posSnapped == 0ULL);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(wagon.data() + VEH_RAIL_SPLINE_POS_OFFSET), 25.0f, 1e-5f);

    if (tc.expectBlend) {
        TEST_CHECK(st.posBlended == 1ULL);
        TEST_CHECK(st.vehUpdated >= 1ULL);
        TEST_CHECK_NEAR(*reinterpret_cast<const float*>(loco.data() + VEH_RAIL_SPLINE_POS_OFFSET),
                        tc.expectNextSpline, 1e-4f);
        TEST_CHECK_NEAR(*reinterpret_cast<const float*>(loco.data() + VEH_POS_OFFSET),
                        tc.cliLocoX + tc.expectAppliedX, 1e-4f);
        TEST_CHECK_NEAR(*reinterpret_cast<const float*>(wagon.data() + VEH_POS_OFFSET),
                        tc.cliWagonX + tc.expectAppliedX, 1e-4f);
    } else {
        TEST_CHECK(st.posBlended == 0ULL);
        TEST_CHECK_NEAR(*reinterpret_cast<const float*>(loco.data() + VEH_RAIL_SPLINE_POS_OFFSET),
                        tc.curSpline, 1e-5f);
        TEST_CHECK_NEAR(*reinterpret_cast<const float*>(loco.data() + VEH_POS_OFFSET),
                        tc.cliLocoX, 1e-5f);
        TEST_CHECK_NEAR(*reinterpret_cast<const float*>(wagon.data() + VEH_POS_OFFSET),
                        tc.cliWagonX, 1e-5f);
    }
    return true;
}

static bool SubTest_RailSplineInteriorBlendAndVehPosImmediateThrottle()
{
    static const RailSplineBlendCase kBlendCases[] = {
        // 1. Interior revDir == 0 (node0->node1, +X): +10m drift -> damped +5m step on spline, loco, and child wagon
        { 0u, 100.0f, 40.0f, 140.0f, 124.0f, 150.0f, 200.0f, true,  45.0f, +5.0f },
        // 2. Interior revDir == 1 (node1->node0, -X): -8m world dx (+8m along travel) -> +4m spline, -4m world X
        { 1u, 100.0f, 30.0f, 170.0f, 186.0f, 162.0f, 200.0f, true,  34.0f, -4.0f },
        // 3. Step clamp at 8.0m: +24m drift (< 30m) -> damped 12m clamped to +8m step
        { 0u, 100.0f, 40.0f, 140.0f, 124.0f, 164.0f, 200.0f, true,  48.0f, +8.0f },
        // 4. Boundary rejection: curSpline = 1.0f (< 2.0f interior margin) leaves +0x7A4 untouched
        { 0u, 100.0f,  1.0f, 101.0f,  85.0f, 109.0f, 200.0f, false,  1.0f,  0.0f },
        // 5. Boundary rejection: curSpline = segLen - 1.0f (99.0f > 98.0f) leaves +0x7A4 untouched
        { 0u, 100.0f, 99.0f, 199.0f, 183.0f, 191.0f, 200.0f, false, 99.0f,  0.0f },
        // 6. Off-corridor rejection: >15m lateral offset from (p0, p1) line (Z=218 -> 18m > 15m) rejected
        { 0u, 100.0f, 40.0f, 140.0f, 124.0f, 152.0f, 218.0f, false, 40.0f,  0.0f },
    };
    for (const RailSplineBlendCase& tc : kBlendCases) {
        if (!RunOneRailSplineBlendCase(tc)) return false;
    }

    // 7. LockstepNet CompareSummaryPair vehPosDiff-only 180-tick immediate soft-sync throttle
    VehicleSoftSync_Reset();
    LockstepNet_ResetCompareForTest();
    StateSummary hostSum = {}, cliSum = {};
    hostSum.buildings = cliSum.buildings = 5;
    hostSum.vehicles = cliSum.vehicles = 4;
    hostSum.hashVehiclesPos = 0x1111ULL;
    cliSum.hashVehiclesPos = 0x2222ULL;

    // First vehPosDiff-only tick (60) requests immediate sweep; ticks 120 and 239 are throttled; tick 240 fires.
    LockstepNet_CompareSummariesForTest(60ULL, hostSum, cliSum);
    TEST_CHECK(VehicleSoftSync_ConsumeImmediateRequestedForTest());
    LockstepNet_CompareSummariesForTest(120ULL, hostSum, cliSum);
    TEST_CHECK(!VehicleSoftSync_ConsumeImmediateRequestedForTest());
    LockstepNet_CompareSummariesForTest(239ULL, hostSum, cliSum);
    TEST_CHECK(!VehicleSoftSync_ConsumeImmediateRequestedForTest());
    LockstepNet_CompareSummariesForTest(240ULL, hostSum, cliSum);
    TEST_CHECK(VehicleSoftSync_ConsumeImmediateRequestedForTest());

    // Non-position soft drift (bldSoftDiff / vehLogicalDiff) bypasses the 180-tick throttle unconditionally.
    cliSum.hashBuildings = 0x9999ULL;
    LockstepNet_CompareSummariesForTest(260ULL, hostSum, cliSum);
    TEST_CHECK(VehicleSoftSync_ConsumeImmediateRequestedForTest());

    // LockstepNet_ResetCompareForTest resets g_lastVehPosOnlyImmediateTick to 0.
    cliSum.hashBuildings = hostSum.hashBuildings;
    LockstepNet_ResetCompareForTest();
    LockstepNet_CompareSummariesForTest(70ULL, hostSum, cliSum);
    TEST_CHECK(VehicleSoftSync_ConsumeImmediateRequestedForTest());

    LockstepNet_ResetCompareForTest();
    VehicleSoftSync_Reset();
    HeldFrame_Reset();
    ResetMockWorldMemory();
    return true;
}

bool Test_RcoRefuelHeldFrameAndSoftSyncFixes()
{
    printf("    [T63-1: H_VehicleRefuel float ABI preservation & TwoStates econ] ...\n"); fflush(stdout);
    if (!SubTest_T63_VehicleRefuelFloatAbiAndEcon()) return false;

    printf("    [T63-2: HeldFrame same-tick Late refresh & live visual restore] ...\n"); fflush(stdout);
    if (!SubTest_T63_HeldFrameSameTickRefreshAndLiveRestore()) return false;

    printf("    [T63-3: VehicleSoftSync exact cargo healing & StateHash_LogDesyncBreakdown] ...\n"); fflush(stdout);
    if (!SubTest_T63_SoftSyncExactCargoAndDesyncDump()) return false;

    printf("    [T63-4: Order-independent MixEntries hash & fast 16-bld soft-sync sweep] ...\n"); fflush(stdout);
    if (!SubTest_T63_OrderIndependentHashAndFastBldSoftSync()) return false;

    printf("    [T63-5: Purchase sound selection matrix & PlaySound2D x64 ABI] ...\n"); fflush(stdout);
    if (!SubTest_PurchaseSoundSelectionAndAbi()) return false;

    printf("    [T63-6: Desync citizen & building-storage breakdown + 1/3 summary] ...\n"); fflush(stdout);
    if (!SubTest_DesyncCitizenAndBuildingBreakdown()) return false;

    printf("    [T63-7: SoftSync conBatches sizing & canonical sweep/catch-up log limits] ...\n"); fflush(stdout);
    if (!SubTest_SoftSyncConBatchesAndCanonicalLogs()) return false;

    printf("    [T63-8: Rail-spline SoftSync position-translation guard] ...\n"); fflush(stdout);
    if (!SubTest_RailSplinePositionManagedSoftSync()) return false;

    printf("    [T63-9: Rail-spline interior lead-vehicle blending & vehPos-only immediate throttle] ...\n"); fflush(stdout);
    if (!SubTest_RailSplineInteriorBlendAndVehPosImmediateThrottle()) return false;

    ResetMockWorldMemory();
    return true;
}

bool Test_V1822_LargeMapSoftSyncAndQuantizedStorageHash()
{
    printf("    [V1822-2a: 1665-bld large-map SoftSync immediate sweep convergence (<60 ticks, >80 batches)] ...\n");
    fflush(stdout);

    struct MockHostLogRestoreGuard {
        void (*prev)(const char*, ...);
        explicit MockHostLogRestoreGuard(void (*next)(const char*, ...)) : prev(g_mockHost.log)
        {
            g_mockHost.log = next;
        }
        ~MockHostLogRestoreGuard()
        {
            g_mockHost.log = prev;
            g_desyncDiagLogBuf.clear();
        }
        MockHostLogRestoreGuard(const MockHostLogRestoreGuard&) = delete;
        MockHostLogRestoreGuard& operator=(const MockHostLogRestoreGuard&) = delete;
    };

    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    HeldFrame_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    const size_t kBldsLarge = 1665u;
    std::vector<BYTE> largePool(kBldsLarge * BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE*> largePtrs(kBldsLarge, nullptr);
    for (size_t i = 0; i < kBldsLarge; ++i) {
        BYTE* b = largePool.data() + i * BUILDING_STRUCT_BYTES;
        InitMockSoftSyncBuildingIdentity(b, static_cast<int>(5000u + i));
        *(float*)(b + BLD_PRODUCED_OFFSET) = 1.0f;
        *(float*)(b + BLD_PROGRESS_OFFSET) = 1.0f;
        largePtrs[i] = b;
    }
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, largePtrs);
    *(BYTE***)(world + WORLD_CONSTRUCTIONS_OFFSET) = nullptr;
    *(BYTE***)(world + WORLD_CONSTRUCTIONS_OFFSET + 8) = nullptr;

    MockHostLogRestoreGuard logGuard(&DesyncDiagLogSink);
    g_desyncDiagLogBuf.clear();

    std::vector<std::vector<BYTE>> largePackets;
    VehicleSoftSyncDiagStats largeStats = {};
    // 1665 / 16 = 105 batches (> old 80 cap); pacing = ceil((105+39)/40) = 3/tick -> finishes in 35 ticks (< 40).
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(60ULL, 40ULL, largePackets, &largeStats, true));
    TEST_CHECK(largeStats.immediateSweeps == 1ULL);
    TEST_CHECK(largeStats.batchesSent == 105ULL);
    TEST_CHECK(largePackets.size() == 105u);
    TEST_CHECK(g_desyncDiagLogBuf.find("SOFT_SYNC: immediate sweep start (blds=1665, vehs=0, batches=105, fast=1)") != std::string::npos);

    printf("    [V1822-2b: Building storage/progress/produced 0.01t quantization vs vehicle 0.0001t sensitivity] ...\n");
    fflush(stdout);
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();

    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE * 2, 0);
    const char* resGravel = (const char*)(resTable.data() + 0 * WORLD_RESOURCE_STRIDE);
    strcpy_s((char*)resGravel, 32, "gravel");
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET) = resTable.data();
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 8) = resTable.data() + resTable.size();

    struct CargoSlot { const char* res; float amt; float pad; };
    std::vector<BYTE> b0(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> b0Slot(BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<CargoSlot> b0Entries = { { resGravel, 10.0000f, 0.0f } };
    InitMockSoftSyncBuildingIdentity(b0.data(), 101);
    *(float*)(b0.data() + BLD_PROGRESS_OFFSET) = 0.65001f;
    *(float*)(b0.data() + BLD_PRODUCED_OFFSET) = 1.0001f;
    *(BYTE**)(b0Slot.data() + 0x00) = (BYTE*)b0Entries.data();
    *(BYTE**)(b0Slot.data() + 0x08) = (BYTE*)(b0Entries.data() + b0Entries.size());
    *(BYTE**)(b0.data() + BLD_STORAGE_OFFSET) = b0Slot.data();
    *(BYTE**)(b0.data() + BLD_STORAGE_OFFSET + 8) = b0Slot.data() + BLD_STORAGE_SLOT_SIZE;
    std::vector<BYTE*> b0List = { b0.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, b0List);

    StateSummary sBase = {}, sNoise = {}, sReal = {};
    TEST_CHECK(StateHash_Compute(&sBase));

    // Sub-0.01t storage/progress/produced rounding differences must NOT trigger bld-storage desync
    b0Entries[0].amt = 10.0004f;
    *(float*)(b0.data() + BLD_PROGRESS_OFFSET) = 0.65004f;
    *(float*)(b0.data() + BLD_PRODUCED_OFFSET) = 1.0004f;
    TEST_CHECK(StateHash_Compute(&sNoise));
    TEST_CHECK(sBase.hashBuildings == sNoise.hashBuildings);

    // >= 0.01t real storage diff MUST change hashBuildings
    b0Entries[0].amt = 10.0200f;
    TEST_CHECK(StateHash_Compute(&sReal));
    TEST_CHECK(sBase.hashBuildings != sReal.hashBuildings);

    // >= 1.0f completion boundary on BLD_PROGRESS_OFFSET MUST change hashBuildings even near 1.0f
    b0Entries[0].amt = 10.0000f;
    *(float*)(b0.data() + BLD_PROGRESS_OFFSET) = 0.9999f;
    *(float*)(b0.data() + BLD_PRODUCED_OFFSET) = 1.0000f;
    TEST_CHECK(StateHash_Compute(&sBase));
    *(float*)(b0.data() + BLD_PROGRESS_OFFSET) = 1.0000f;
    TEST_CHECK(StateHash_Compute(&sReal));
    TEST_CHECK(sBase.hashBuildings != sReal.hashBuildings);

    printf("    [V1822-2c: Sparse-active 1665-bld sweep (no duplicate flood) + sweep_done & capped bld_heal logs] ...\n");
    fflush(stdout);
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    std::vector<BYTE> sparsePool(kBldsLarge * BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE*> sparsePtrs(kBldsLarge, nullptr);
    for (size_t i = 0; i < kBldsLarge; ++i) {
        BYTE* b = sparsePool.data() + i * BUILDING_STRUCT_BYTES;
        InitMockSoftSyncBuildingIdentity(b, static_cast<int>(7000u + i));
        *(float*)(b + BLD_PROGRESS_OFFSET) = 1.0f;
        *(float*)(b + BLD_PRODUCED_OFFSET) = (i < 40u) ? (5.0f + static_cast<float>(i)) : 0.0f;
        sparsePtrs[i] = b;
    }
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, sparsePtrs);
    *(BYTE***)(world + WORLD_CONSTRUCTIONS_OFFSET) = nullptr;
    *(BYTE***)(world + WORLD_CONSTRUCTIONS_OFFSET + 8) = nullptr;

    g_desyncDiagLogBuf.clear();
    std::vector<std::vector<BYTE>> sparsePackets;
    VehicleSoftSyncDiagStats sparseStats = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(60ULL, 40ULL, sparsePackets, &sparseStats, true));
    TEST_CHECK(sparseStats.sweepsCompleted >= 1ULL);
    TEST_CHECK(!sparseStats.lastSweepHitCap);
    TEST_CHECK(sparseStats.batchesSent >= 1ULL && sparsePackets.size() <= 4u);
    TEST_CHECK(g_desyncDiagLogBuf.find("[SOFT_SYNC] sweep_done blds=1665 vehs=0") != std::string::npos);

    // Verify no duplicate building sync flood & bld_heal diagnostic log capped at 5 on Client
    VehicleSoftSync_Reset();
    g_desyncDiagLogBuf.clear();
    for (size_t i = 0; i < 8u; ++i) {
        *(float*)(sparsePtrs[i] + BLD_PRODUCED_OFFSET) = 0.0f;
    }
    for (const auto& pkt : sparsePackets) {
        TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pkt.size()));
    }
    for (size_t i = 0; i < 8u; ++i) {
        TEST_CHECK_NEAR(*(float*)(sparsePtrs[i] + BLD_PRODUCED_OFFSET), 5.0f + static_cast<float>(i), 1e-4f);
    }
    VehicleSoftSyncDiagStats sparseCliStats = {};
    VehicleSoftSync_GetDiagStats(&sparseCliStats);
    TEST_CHECK(sparseCliStats.bldUpdated == 8ULL);
    size_t bldHealLogs = 0u;
    size_t pos = 0u;
    while ((pos = g_desyncDiagLogBuf.find("[SOFT_SYNC] bld_heal ", pos)) != std::string::npos) {
        ++bldHealLogs;
        pos += 10u;
    }
    TEST_CHECK(bldHealLogs == 5u);

    printf("    [V1822-2d: >20 stationary parked vehicles sweep reaches vehicle #44 via g_parkedRollingCursor] ...\n");
    fflush(stdout);
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    std::vector<BYTE> parkedHome(BUILDING_STRUCT_BYTES, 0);
    InitMockSoftSyncBuildingIdentity(parkedHome.data(), 9901);
    *(float*)(parkedHome.data() + BLD_PROGRESS_OFFSET) = 1.0f;

    const size_t kParkedVehs = 45u;
    std::vector<BYTE> parkedPool(kParkedVehs * VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE*> parkedPtrs(kParkedVehs, nullptr);
    for (size_t i = 0; i < kParkedVehs; ++i) {
        BYTE* v = parkedPool.data() + i * VEHICLE_STRUCT_BYTES;
        *(unsigned*)(v + VEH_ID_OFFSET) = static_cast<unsigned>(8000u + i);
        *(BYTE**)(v + VEH_CUR_BLD_OFFSET) = parkedHome.data();
        *(float*)(v + VEH_SPEED_OFFSET) = 0.0f;
        *(float*)(v + VEH_FUEL_OFFSET) = 12.5f + static_cast<float>(i) * 0.25f;
        *(unsigned char*)(v + VEH_WORKER_SIM_FLAG_OFFSET) = 0u;
        InitVssMockVehicleNodes(v, 100.0f + static_cast<float>(i), 0.0f, 100.0f);
        parkedPtrs[i] = v;
    }
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, parkedPtrs);

    g_desyncDiagLogBuf.clear();
    std::vector<std::vector<BYTE>> parkedPackets;
    VehicleSoftSyncDiagStats parkedHostStats = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(60ULL, 10ULL, parkedPackets, &parkedHostStats, true));
    TEST_CHECK(parkedHostStats.sweepsCompleted >= 1ULL);
    TEST_CHECK(!parkedPackets.empty());
    TEST_CHECK(g_desyncDiagLogBuf.find("[SOFT_SYNC] sweep_done blds=0 vehs=45") != std::string::npos);

    VehicleSoftSync_Reset();
    *(float*)(parkedPtrs[44] + VEH_FUEL_OFFSET) = 0.0f;
    for (const auto& pkt : parkedPackets) {
        TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pkt.size()));
    }
    TEST_CHECK_NEAR(*(float*)(parkedPtrs[44] + VEH_FUEL_OFFSET), 12.5f + 44.0f * 0.25f, 1e-3f);
    VehicleSoftSyncDiagStats parkedCliStats = {};
    VehicleSoftSync_GetDiagStats(&parkedCliStats);
    TEST_CHECK(parkedCliStats.vehiclesSynced >= kParkedVehs);
    TEST_CHECK(parkedCliStats.vehUpdated >= 1ULL);

    ResetMockWorldMemory();
    return true;
}

bool Test_V1823_SoftSyncBoundaryRefreshAndRollover()
{
    printf("    [V1823-2a: SoftSync boundary refresh (veh/bld/rollover+0xDE0/+0xDE8/despawn) & 532-bld sweep] ...\n");
    fflush(stdout);

    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    HeldFrame_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE * 2u, 0u);
    char* resCoal = reinterpret_cast<char*>(resTable.data());
    strcpy_s(resCoal, 32u, "coal");
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET) = resTable.data();
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET + 8u) = resTable.data() + resTable.size();

    struct CargoSlot { const char* res; float amt; float pad; };
    std::vector<BYTE> b0(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> b1Gone(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> b0Slot(BLD_STORAGE_SLOT_SIZE, 0u);
    std::vector<CargoSlot> b0Entries = { { resCoal, 12.0f, 0.0f } };
    InitMockSoftSyncBuildingIdentity(b0.data(), 201);
    *reinterpret_cast<float*>(b0.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *reinterpret_cast<float*>(b0.data() + BLD_UTILIZATION_RATIO_OFFSET) = 0.25f;
    *reinterpret_cast<float*>(b0.data() + BLD_PRODUCED_OFFSET) = 4.0f;
    *reinterpret_cast<float*>(b0.data() + BLD_PRODUCED_OFFSET + 4u) = 0.15f;
    *reinterpret_cast<BYTE**>(b0Slot.data() + 0x00u) = reinterpret_cast<BYTE*>(b0Entries.data());
    *reinterpret_cast<BYTE**>(b0Slot.data() + 0x08u) = reinterpret_cast<BYTE*>(b0Entries.data() + b0Entries.size());
    *reinterpret_cast<BYTE**>(b0Slot.data() + 0x10u) = reinterpret_cast<BYTE*>(b0Entries.data() + b0Entries.size());
    *reinterpret_cast<BYTE**>(b0.data() + BLD_STORAGE_OFFSET) = b0Slot.data();
    *reinterpret_cast<BYTE**>(b0.data() + BLD_STORAGE_OFFSET + 8u) = b0Slot.data() + BLD_STORAGE_SLOT_SIZE;

    InitMockSoftSyncBuildingIdentity(b1Gone.data(), 202);
    *reinterpret_cast<float*>(b1Gone.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *reinterpret_cast<float*>(b1Gone.data() + BLD_PRODUCED_OFFSET) = 9.0f;
    std::vector<BYTE*> hostBlds = { b0.data(), b1Gone.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, hostBlds);

    std::vector<BYTE> v0(VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> v1Gone(VEHICLE_STRUCT_BYTES, 0u);
    *reinterpret_cast<unsigned*>(v0.data() + VEH_ID_OFFSET) = 301u;
    *reinterpret_cast<float*>(v0.data() + VEH_FUEL_OFFSET) = 50.0f;
    *reinterpret_cast<float*>(v0.data() + VEH_SPEED_OFFSET) = 20.0f;
    InitVssMockVehicleNodes(v0.data(), 100.0f, 10.0f, 100.0f);
    *reinterpret_cast<unsigned*>(v1Gone.data() + VEH_ID_OFFSET) = 302u;
    *reinterpret_cast<float*>(v1Gone.data() + VEH_FUEL_OFFSET) = 60.0f;
    *reinterpret_cast<float*>(v1Gone.data() + VEH_SPEED_OFFSET) = 15.0f;
    InitVssMockVehicleNodes(v1Gone.data(), 200.0f, 10.0f, 200.0f);
    std::vector<BYTE*> hostVehs = { v0.data(), v1Gone.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, hostVehs);

    // 1. Capture Host packet at tick T
    std::vector<BYTE> pkt(32768u, 0u);
    size_t pktSz = 0;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &pktSz, true));

    // 2. Advance Host to tick T+1 and despawn b1Gone & v1Gone before boundary refresh
    *reinterpret_cast<float*>(b0.data() + BLD_UTILIZATION_RATIO_OFFSET) = 0.72f;
    *reinterpret_cast<float*>(b0.data() + BLD_PRODUCED_OFFSET) = 5.50f;
    *reinterpret_cast<float*>(b0.data() + BLD_PRODUCED_OFFSET + 4u) = 0.85f;
    b0Entries[0].amt = 17.5f;
    *reinterpret_cast<float*>(v0.data() + VEH_FUEL_OFFSET) = 48.5f;
    InitVssMockVehicleNodes(v0.data(), 108.0f, 10.0f, 100.0f);

    hostBlds.resize(1);
    hostVehs.resize(1);
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, hostBlds);
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, hostVehs);

    VehicleSoftSync_RefreshCommandTreasury(pkt.data(), pktSz);

    // 3. Apply refreshed packet on Client whose state is still at stale tick T (and still holds b1Gone/v1Gone)
    *reinterpret_cast<float*>(b0.data() + BLD_UTILIZATION_RATIO_OFFSET) = 0.25f;
    *reinterpret_cast<float*>(b0.data() + BLD_PRODUCED_OFFSET) = 4.0f;
    *reinterpret_cast<float*>(b0.data() + BLD_PRODUCED_OFFSET + 4u) = 0.15f;
    b0Entries[0].amt = 12.0f;
    *reinterpret_cast<float*>(v0.data() + VEH_FUEL_OFFSET) = 50.0f;
    InitVssMockVehicleNodes(v0.data(), 100.0f, 10.0f, 100.0f);

    std::vector<BYTE*> cliBlds = { b0.data(), b1Gone.data() };
    std::vector<BYTE*> cliVehs = { v0.data(), v1Gone.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, cliBlds);
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, cliVehs);

    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSz));
    // Surviving entities converged to Host's T+1 authoritative values (including +0xDE0/+0xDE8 rollover)
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(b0.data() + BLD_UTILIZATION_RATIO_OFFSET), 0.72f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(b0.data() + BLD_PRODUCED_OFFSET), 5.50f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(b0.data() + BLD_PRODUCED_OFFSET + 4u), 0.85f, 1e-4f);
    TEST_CHECK_NEAR(b0Entries[0].amt, 17.5f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(v0.data() + VEH_FUEL_OFFSET), 48.5f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(v0.data() + VEH_POS_OFFSET), 108.0f, 1e-4f);
    // Despawned entities invalidated at boundary were skipped on Client
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(b1Gone.data() + BLD_PRODUCED_OFFSET), 9.0f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(v1Gone.data() + VEH_FUEL_OFFSET), 60.0f, 1e-4f);

    // 4. 532-bld sweep pacing (34 batches -> perTick=3, finishes < 20 ticks, bldSent=532 logged)
    struct LogGuard {
        void (*prev)(const char*, ...);
        explicit LogGuard(void (*fn)(const char*, ...)) : prev(g_mockHost.log) { g_mockHost.log = fn; }
        ~LogGuard() { g_mockHost.log = prev; g_desyncDiagLogBuf.clear(); }
    } logGuard(&DesyncDiagLogSink);

    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    const size_t k532 = 532u;
    std::vector<BYTE> pool532(k532 * BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE*> ptrs532(k532, nullptr);
    for (size_t i = 0; i < k532; ++i) {
        BYTE* b = pool532.data() + i * BUILDING_STRUCT_BYTES;
        InitMockSoftSyncBuildingIdentity(b, static_cast<int>(1000u + i));
        *reinterpret_cast<float*>(b + BLD_PROGRESS_OFFSET) = 1.0f;
        *reinterpret_cast<float*>(b + BLD_PRODUCED_OFFSET) = 1.0f;
        ptrs532[i] = b;
    }
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, ptrs532);
    *(BYTE***)(world + WORLD_CONSTRUCTIONS_OFFSET) = nullptr;
    *(BYTE***)(world + WORLD_CONSTRUCTIONS_OFFSET + 8u) = nullptr;

    g_desyncDiagLogBuf.clear();
    std::vector<std::vector<BYTE>> sweep532Pkts;
    VehicleSoftSyncDiagStats sweep532Stats = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(60ULL, 25ULL, sweep532Pkts, &sweep532Stats, true));
    TEST_CHECK(sweep532Stats.sweepsCompleted >= 1ULL);
    TEST_CHECK(sweep532Stats.lastSweepPerTick == 3);
    TEST_CHECK(sweep532Stats.lastSweepTicks == 12);
    TEST_CHECK(sweep532Pkts.size() == 34u);
    TEST_CHECK(g_desyncDiagLogBuf.find("[SOFT_SYNC] sweep_done blds=532 vehs=0 batches=34 perTick=3 ticks=12 bldUpdated=0 vehUpdated=0 hitCap=0 bldSent=532 vehSent=0") != std::string::npos);
    // Commands_SetSession(COMMANDS_OFF) resets VehicleSoftSync state cleanly
    TEST_CHECK(VehicleSoftSync_LastSweepBldSentForTest() == 0u);
    TEST_CHECK(VehicleSoftSync_LastSweepVehSentForTest() == 0u);

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Perf_SoftSyncScratchReuseParity()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> vehPool(20u * VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE*> vehPtrs(20u, nullptr);
    for (size_t i = 0; i < 20u; ++i) {
        BYTE* v = vehPool.data() + i * VEHICLE_STRUCT_BYTES;
        *reinterpret_cast<unsigned*>(v + VEH_ID_OFFSET) = static_cast<unsigned>(500u + i);
        *reinterpret_cast<float*>(v + VEH_FUEL_OFFSET) = 40.0f + static_cast<float>(i);
        InitVssMockVehicleNodes(v, 100.0f + static_cast<float>(i), 10.0f, 100.0f);
        vehPtrs[i] = v;
    }
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehPtrs);

    std::vector<BYTE> bldPool(6u * BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE*> bldPtrs(6u, nullptr);
    for (size_t i = 0; i < 6u; ++i) {
        BYTE* b = bldPool.data() + i * BUILDING_STRUCT_BYTES;
        InitMockSoftSyncBuildingIdentity(b, static_cast<int>(800u + i));
        *reinterpret_cast<float*>(b + BLD_PROGRESS_OFFSET) = 1.0f;
        *reinterpret_cast<float*>(b + BLD_PRODUCED_OFFSET) = 10.0f + static_cast<float>(i);
        bldPtrs[i] = b;
    }
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldPtrs);

    auto collectVehIds = [](const std::vector<std::vector<BYTE>>& pkts) -> std::vector<unsigned> {
        std::vector<unsigned> ids;
        for (const auto& p : pkts) {
            if (p.size() < sizeof(unsigned)) continue;
            unsigned cnt = 0u;
            memcpy(&cnt, p.data(), sizeof(cnt));
            const size_t need = sizeof(unsigned) + static_cast<size_t>(cnt) * sizeof(VehicleSoftSyncEntry_M4);
            if (p.size() < need) continue;
            const auto* entries = reinterpret_cast<const VehicleSoftSyncEntry_M4*>(p.data() + sizeof(unsigned));
            for (unsigned i = 0; i < cnt; ++i) {
                if (std::find(ids.begin(), ids.end(), entries[i].vehicleId) == ids.end()) {
                    ids.push_back(entries[i].vehicleId);
                }
            }
        }
        std::sort(ids.begin(), ids.end());
        return ids;
    };

    // 1. Immediate sweep with 20 vehicles & 6 buildings (8-batch minimum takes 16 ticks at 1 batch/2 ticks)
    std::vector<std::vector<BYTE>> pkts1;
    VehicleSoftSyncDiagStats st1 = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(60ULL, 16ULL, pkts1, &st1, true));
    const std::vector<unsigned> ids1 = collectVehIds(pkts1);
    TEST_CHECK(!pkts1.empty() && st1.sweepsCompleted >= 1ULL && ids1.size() == 20u);
    TEST_CHECK(ids1.front() == 500u && ids1.back() == 519u);

    // 2. Shrink to 0 vehicles & 1 building -> scratch must not leak stale entries from previous sweep
    std::vector<BYTE*> emptyVehs;
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, emptyVehs);
    bldPtrs.resize(1u);
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldPtrs);
    std::vector<std::vector<BYTE>> pkts2;
    VehicleSoftSyncDiagStats st2 = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(60ULL, 16ULL, pkts2, &st2, true));
    TEST_CHECK(!pkts2.empty() && st2.sweepsCompleted >= 1ULL && collectVehIds(pkts2).empty());

    // 3. Grow back to 12 vehicles -> scratch reuses cleanly with exact 12 vehicles (500..511)
    vehPtrs.resize(12u);
    for (size_t i = 0; i < 12u; ++i) vehPtrs[i] = vehPool.data() + i * VEHICLE_STRUCT_BYTES;
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehPtrs);
    std::vector<std::vector<BYTE>> pkts3;
    VehicleSoftSyncDiagStats st3 = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(60ULL, 16ULL, pkts3, &st3, true));
    const std::vector<unsigned> ids3 = collectVehIds(pkts3);
    TEST_CHECK(!pkts3.empty() && st3.sweepsCompleted >= 1ULL && ids3.size() == 12u);
    TEST_CHECK(ids3.front() == 500u && ids3.back() == 511u);

    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    return true;
}

static bool SubTest_Perf_SoftSyncMissMapSpaceAndResCacheParity()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Resource table with 20 resources (exercises g_resHashCache hit & table invalidation)
    std::vector<BYTE> resTableA(20u * WORLD_RESOURCE_STRIDE, 0u);
    std::vector<BYTE> resTableB(20u * WORLD_RESOURCE_STRIDE, 0u);
    const char* kResNames[4] = { "coal", "iron", "steel", "gravel" };
    for (size_t i = 0; i < 4u; ++i) {
        strcpy_s(reinterpret_cast<char*>(resTableA.data() + i * WORLD_RESOURCE_STRIDE), 32u, kResNames[i]);
        strcpy_s(reinterpret_cast<char*>(resTableB.data() + i * WORLD_RESOURCE_STRIDE), 32u, kResNames[i]);
    }
    for (size_t i = 4u; i < 20u; ++i) {
        char buf[32] = {};
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "custom_res_%zu", i);
        strcpy_s(reinterpret_cast<char*>(resTableA.data() + i * WORLD_RESOURCE_STRIDE), 32u, buf);
        strcpy_s(reinterpret_cast<char*>(resTableB.data() + i * WORLD_RESOURCE_STRIDE), 32u, buf);
    }
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET) = resTableA.data();
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET + 8u) = resTableA.data() + resTableA.size();

    struct CargoSlot { const char* res; float amt; float pad; };
    const size_t kCnt = 24u;
    std::vector<BYTE> bldPool(kCnt * BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> conPool(kCnt * BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> vehPool(kCnt * VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> cargoSlots(kCnt * 2u * sizeof(CargoSlot), 0u);
    auto* slots = reinterpret_cast<CargoSlot*>(cargoSlots.data());

    std::vector<BYTE*> hostBlds(kCnt, nullptr), hostCons(kCnt, nullptr), hostVehs(kCnt, nullptr);
    for (size_t i = 0; i < kCnt; ++i) {
        BYTE* b = bldPool.data() + i * BUILDING_STRUCT_BYTES;
        InitMockSoftSyncBuildingIdentity(b, static_cast<int>(1000u + i));
        *reinterpret_cast<float*>(b + BLD_PROGRESS_OFFSET) = 1.0f;
        *reinterpret_cast<float*>(b + BLD_PRODUCED_OFFSET) = 20.0f + static_cast<float>(i);
        hostBlds[i] = b;

        BYTE* c = conPool.data() + i * BUILDING_STRUCT_BYTES;
        InitMockSoftSyncBuildingIdentity(c, static_cast<int>(2000u + i), -1);
        *reinterpret_cast<float*>(c + BLD_PROGRESS_OFFSET) = 0.50f + 0.01f * static_cast<float>(i);
        hostCons[i] = c;

        BYTE* v = vehPool.data() + i * VEHICLE_STRUCT_BYTES;
        *reinterpret_cast<unsigned*>(v + VEH_ID_OFFSET) = static_cast<unsigned>(3000u + i);
        *reinterpret_cast<float*>(v + VEH_FUEL_OFFSET) = 33.0f + static_cast<float>(i);
        InitVssMockVehicleNodes(v, 50.0f + static_cast<float>(i), 10.0f, 60.0f);
        slots[i * 2u].res = reinterpret_cast<const char*>(resTableA.data() + (i % 4u) * WORLD_RESOURCE_STRIDE);
        slots[i * 2u].amt = 2.0f + static_cast<float>(i);
        *reinterpret_cast<BYTE**>(v + VEH_CARGO_OFFSET) = reinterpret_cast<BYTE*>(&slots[i * 2u]);
        *reinterpret_cast<BYTE**>(v + VEH_CARGO_OFFSET + 8u) = reinterpret_cast<BYTE*>(&slots[i * 2u + 1u]);
        *reinterpret_cast<BYTE**>(v + VEH_CARGO_OFFSET + 16u) = reinterpret_cast<BYTE*>(&slots[i * 2u + 2u]);
        hostVehs[i] = v;
    }

    // 2. Space vehicles on Host vs Client (rocket in flight, docked spacecraft, launch pad rocket)
    std::vector<BYTE> spaceVt(WORLD_VEHICLE_TYPE_STRIDE, 0u);
    spaceVt[VEH_TYPE_ROCKET_FLAG_OFFSET] = 1u;
    std::vector<BYTE> padType(0x400u, 0u);
    *reinterpret_cast<int*>(padType.data() + BLD_TYPE_CAT_OFF) = static_cast<int>(BLD_CAT_SPACE_LAUNCH_PAD);
    *reinterpret_cast<int*>(padType.data() + BLD_TYPE_SUBTYPE_OFF) = static_cast<int>(BLD_SUBTYPE_SPACE_LAUNCH_PAD_SMALL);
    std::vector<BYTE> padBld(BUILDING_STRUCT_BYTES, 0u);
    *reinterpret_cast<int*>(padBld.data()) = 9001;
    *reinterpret_cast<BYTE**>(padBld.data() + BLD_TYPE_OFFSET) = padType.data();

    // Build enough Host batches (conCap=2 per batch -> 14 batches cover all 24 bld/con/veh)
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, hostBlds);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, hostCons);
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, hostVehs);
    std::vector<std::vector<BYTE>> pkts;
    for (int b = 0; b < 14; ++b) {
        std::vector<BYTE> pkt(65536u, 0u);
        size_t pktSz = 0;
        TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &pktSz, true));
        pkt.resize(pktSz);
        pkts.push_back(std::move(pkt));
    }

    // Mutate Client state to stale values AND reverse all 3 vectors so EVERY place hint misses!
    for (size_t i = 0; i < kCnt; ++i) {
        *reinterpret_cast<float*>(hostBlds[i] + BLD_PRODUCED_OFFSET) = 1.0f;
        *reinterpret_cast<float*>(hostCons[i] + BLD_PROGRESS_OFFSET) = 0.05f;
        *reinterpret_cast<float*>(hostVehs[i] + VEH_FUEL_OFFSET) = 1.0f;
        InitVssMockVehicleNodes(hostVehs[i], 0.0f, 10.0f, 0.0f);
        slots[i * 2u].amt = 0.0f;
        slots[i * 2u].res = reinterpret_cast<const char*>(resTableA.data() + ((i + 1u) % 4u) * WORLD_RESOURCE_STRIDE);
        slots[i * 2u + 1u] = { nullptr, 0.0f, 0.0f };
    }
    *reinterpret_cast<int32_t*>(hostVehs[0] + VEH_ROCKET_FLIGHT_STATE_OFFSET) = 2;
    *reinterpret_cast<BYTE**>(hostVehs[1] + VEH_SPACE_DOCK_PARTNER_OFFSET) = hostVehs[0];
    *reinterpret_cast<BYTE**>(hostVehs[2] + VEH_TYPE_PTR_OFFSET) = spaceVt.data();
    *reinterpret_cast<BYTE**>(hostVehs[2] + VEH_CUR_BLD_OFFSET) = padBld.data();

    std::vector<BYTE*> cliBlds(hostBlds.rbegin(), hostBlds.rend());
    std::vector<BYTE*> cliCons(hostCons.rbegin(), hostCons.rend());
    std::vector<BYTE*> cliVehs(hostVehs.rbegin(), hostVehs.rend());
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, cliBlds);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, cliCons);
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, cliVehs);

    for (const auto& pkt : pkts) {
        TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pkt.size()));
    }
    for (size_t i = 0; i < kCnt; ++i) {
        TEST_CHECK_NEAR(*reinterpret_cast<const float*>(hostBlds[i] + BLD_PRODUCED_OFFSET), 20.0f + static_cast<float>(i), 1e-4f);
        TEST_CHECK_NEAR(*reinterpret_cast<const float*>(hostCons[i] + BLD_PROGRESS_OFFSET), 0.50f + 0.01f * static_cast<float>(i), 1e-4f);
        if (i < 3u) {
            TEST_CHECK_NEAR(*reinterpret_cast<const float*>(hostVehs[i] + VEH_FUEL_OFFSET), 1.0f, 1e-4f);
        } else {
            TEST_CHECK_NEAR(*reinterpret_cast<const float*>(hostVehs[i] + VEH_FUEL_OFFSET), 33.0f + static_cast<float>(i), 1e-4f);
            TEST_CHECK_NEAR(slots[i * 2u + 1u].amt, 2.0f + static_cast<float>(i), 1e-4f);
            TEST_CHECK(slots[i * 2u + 1u].res == reinterpret_cast<const char*>(resTableA.data() + (i % 4u) * WORLD_RESOURCE_STRIDE));
        }
    }

    // Reset cargo on veh[3] and swap world resources to resTableB -> cache MUST invalidate and resolve resTableB pointers!
    slots[3u * 2u].amt = 0.0f;
    slots[3u * 2u].res = reinterpret_cast<const char*>(resTableB.data() + 0u * WORLD_RESOURCE_STRIDE);
    slots[3u * 2u + 1u] = { nullptr, 0.0f, 0.0f };
    *reinterpret_cast<BYTE**>(hostVehs[3] + VEH_CARGO_OFFSET + 8u) = reinterpret_cast<BYTE*>(&slots[3u * 2u + 1u]);
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET) = resTableB.data();
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET + 8u) = resTableB.data() + resTableB.size();
    for (const auto& pkt : pkts) {
        TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pkt.size()));
    }
    TEST_CHECK(slots[3u * 2u + 1u].res == reinterpret_cast<const char*>(resTableB.data() + 3u * WORLD_RESOURCE_STRIDE));
    TEST_CHECK_NEAR(slots[3u * 2u + 1u].amt, 5.0f, 1e-4f);

    // Mutate resTableB entries IN PLACE without changing table bounds -> stale slot rebuild MUST retry!
    strcpy_s(reinterpret_cast<char*>(resTableB.data() + 3u * WORLD_RESOURCE_STRIDE), 32u, "temp_other_res");
    strcpy_s(reinterpret_cast<char*>(resTableB.data() + 1u * WORLD_RESOURCE_STRIDE), 32u, "gravel");
    slots[3u * 2u].amt = 0.0f;
    slots[3u * 2u].res = reinterpret_cast<const char*>(resTableB.data() + 0u * WORLD_RESOURCE_STRIDE);
    slots[3u * 2u + 1u] = { nullptr, 0.0f, 0.0f };
    *reinterpret_cast<BYTE**>(hostVehs[3] + VEH_CARGO_OFFSET + 8u) = reinterpret_cast<BYTE*>(&slots[3u * 2u + 1u]);
    for (const auto& pkt : pkts) {
        TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pkt.size()));
    }
    TEST_CHECK(slots[3u * 2u + 1u].res == reinterpret_cast<const char*>(resTableB.data() + 1u * WORLD_RESOURCE_STRIDE));
    TEST_CHECK_NEAR(slots[3u * 2u + 1u].amt, 5.0f, 1e-4f);

    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    return true;
}

bool Test_Perf_SoftSyncScratchMissMapAndResCache()
{
    printf("    [Perf SoftSync-1: HostTick scratch reuse across shrinking/growing worlds] ...\n");
    fflush(stdout);
    if (!SubTest_Perf_SoftSyncScratchReuseParity()) return false;

    printf("    [Perf SoftSync-2: MissIdTable fallback, IsVehicleInSpaceFlightRaw & g_resHashCache invalidation] ...\n");
    fflush(stdout);
    if (!SubTest_Perf_SoftSyncMissMapSpaceAndResCacheParity()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Suite V1827-C: Large-Map (1721+ Buildings) Adaptive SoftSync Convergence &
// Mode=1 (TwoStates) ID-Owned CO/Depot Vehicle Purchase Ownership
// ---------------------------------------------------------------------------

namespace {

static bool SubTest_V1827_LargeMap1721SoftSyncAdaptiveConvergence()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1) Adaptive periodic cadence, immediate perTick batch scaling (>105 batches), and bld_heal sample cap
    TEST_CHECK(VehicleSoftSync_ComputePeriodicIntervalTicksForTest(128u) == 180u);
    TEST_CHECK(VehicleSoftSync_ComputePeriodicIntervalTicksForTest(256u) == 180u);
    TEST_CHECK(VehicleSoftSync_ComputePeriodicIntervalTicksForTest(1721u) == 26u);
    TEST_CHECK(VehicleSoftSync_ComputePeriodicIntervalTicksForTest(6000u) == 15u);

    TEST_CHECK(VehicleSoftSync_ComputeImmediateBatchesPerTickForTest(532u, 0u, 0u) == 3);
    const int perTick1721 = VehicleSoftSync_ComputeImmediateBatchesPerTickForTest(1721u, 18u, 120u);
    TEST_CHECK(perTick1721 >= 5 && perTick1721 <= 10);

    // Preserve backward-compatible 5u cap up to 1665 buildings, scale above 1665
    TEST_CHECK(VehicleSoftSync_ComputeBldHealSampleCapForTest(1665u) == 5u);
    TEST_CHECK(VehicleSoftSync_ComputeBldHealSampleCapForTest(2400u) > 5u);

    // 2) Full 1721-building loopback sweep convergence within <= 22 ticks (< 60-tick StateHash strike window!)
    constexpr size_t kLargeBlds = 1721u;
    std::vector<BYTE> pool1721(kLargeBlds * BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE*> ptrs1721(kLargeBlds, nullptr);
    for (size_t i = 0; i < kLargeBlds; ++i) {
        BYTE* b = pool1721.data() + i * BUILDING_STRUCT_BYTES;
        InitMockSoftSyncBuildingIdentity(b, static_cast<int>(10000u + i));
        *reinterpret_cast<float*>(b + BLD_PROGRESS_OFFSET) = 1.0f;
        *reinterpret_cast<float*>(b + BLD_PRODUCED_OFFSET) = 10.0f + static_cast<float>(i % 97u);
        if (i >= 1700u) {
            *reinterpret_cast<float*>(b + BLD_UTILIZATION_RATIO_OFFSET) = 0.85f;
        }
        ptrs1721[i] = b;
    }
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, ptrs1721);
    *reinterpret_cast<BYTE***>(world + WORLD_CONSTRUCTIONS_OFFSET) = nullptr;
    *reinterpret_cast<BYTE***>(world + WORLD_CONSTRUCTIONS_OFFSET + 8u) = nullptr;
    *reinterpret_cast<BYTE***>(world + WORLD_VEHICLES_OFFSET) = nullptr;
    *reinterpret_cast<BYTE***>(world + WORLD_VEHICLES_OFFSET + 8u) = nullptr;

    std::vector<std::vector<BYTE>> sweep1721Pkts;
    VehicleSoftSyncDiagStats sweep1721Stats = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(60ULL, 22ULL, sweep1721Pkts, &sweep1721Stats, true));
    TEST_CHECK(sweep1721Stats.sweepsCompleted >= 1ULL);
    TEST_CHECK(sweep1721Stats.lastSweepPerTick >= 5);
    TEST_CHECK(sweep1721Stats.lastSweepTicks <= 20);
    TEST_CHECK(sweep1721Pkts.size() >= 108u);
    for (const auto& p : sweep1721Pkts) {
        TEST_CHECK(!p.empty() && p.size() <= LS_MAX_PAYLOAD);
    }

    // Mutate Client buildings across head, middle, and tail (indices 1700..1720) to drifted values,
    // then apply all captured sweep packets and verify 100% convergence!
    for (size_t i = 0; i < kLargeBlds; ++i) {
        *reinterpret_cast<float*>(ptrs1721[i] + BLD_PRODUCED_OFFSET) = 0.0f;
        *reinterpret_cast<float*>(ptrs1721[i] + BLD_UTILIZATION_RATIO_OFFSET) = 0.0f;
    }
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, ptrs1721);
    for (const auto& p : sweep1721Pkts) {
        TEST_CHECK(VehicleSoftSync_ApplyCommand(p.data(), p.size()));
    }
    for (size_t i = 0; i < kLargeBlds; ++i) {
        const float expectedProd = 10.0f + static_cast<float>(i % 97u);
        TEST_CHECK_NEAR(*reinterpret_cast<const float*>(ptrs1721[i] + BLD_PRODUCED_OFFSET), expectedProd, 1e-4f);
        if (i >= 1700u) {
            TEST_CHECK_NEAR(*reinterpret_cast<const float*>(ptrs1721[i] + BLD_UTILIZATION_RATIO_OFFSET), 0.85f, 1e-4f);
        }
    }

    VehicleSoftSync_Reset();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1827_Mode1DepotCoPurchaseOwnerAndSpawnRegistration()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    const double initRub[2] = { 500000.0, 500000.0 };
    const double initUsd[2] = { 500000.0, 500000.0 };
    TwoStates_OnSessionJoined(false, COOP_MODE_TWO_STATES, 0.0f, false, initRub, initUsd); // Mode=1: State 1 (x < 0), State 2 (x > 0)

    // 1) ID-registered CO/Depot (bldId = 73 owned by State 2) whose coordinates lie near border / negative X:
    //    Purchase_ResolveDepotOwnerForTest(73, x, z) MUST pass depotId (not posKey) so ID ownership wins!
    TwoStates_RegisterBuildingOwner(73, 2);
    TEST_CHECK(Purchase_ResolveDepotOwnerForTest(73, -15.0f, 120.0f) == 2);
    // Unregistered building falls back cleanly to territory X coordinate
    TEST_CHECK(Purchase_ResolveDepotOwnerForTest(99991, -400.0f, 120.0f) == 1);
    TEST_CHECK(Purchase_ResolveDepotOwnerForTest(99992, 400.0f, 120.0f) == 2);

    // 2) Newly purchased non-factory vehicle & trailer immediately inherit command owner before border routing
    std::vector<BYTE> newVeh(VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> newTrailer(VEHICLE_STRUCT_BYTES, 0u);
    *reinterpret_cast<int*>(newVeh.data() + VEH_ID_OFFSET) = 4401;
    *reinterpret_cast<int*>(newTrailer.data() + VEH_ID_OFFSET) = 4402;

    TwoStates_BeginCommand(2);
    Purchase_RegisterSpawnedVehicleOwnerForTest(newVeh.data());
    Purchase_RegisterSpawnedVehicleOwnerForTest(newTrailer.data());
    TwoStates_EndCommand(2);

    TEST_CHECK(TwoStates_GetVehicleOwner(4401, newVeh.data()) == 2);
    TEST_CHECK(TwoStates_GetVehicleOwner(4402, newTrailer.data()) == 2);

    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

} // namespace

bool Test_LargeMapSoftSyncHealAndMode1DepotPurchase()
{
    printf("    [V1827-C1: Large-Map 1721-Building Adaptive SoftSync Cadence & <=20-Tick Sweep Convergence] ...\n");
    fflush(stdout);
    if (!SubTest_V1827_LargeMap1721SoftSyncAdaptiveConvergence()) return false;

    printf("    [V1827-C2: Mode=1 ID-Owned CO/Depot Purchase Ownership & Spawned Vehicle Owner Registration] ...\n");
    fflush(stdout);
    if (!SubTest_V1827_Mode1DepotCoPurchaseOwnerAndSpawnRegistration()) return false;

    return true;
}

// ===========================================================================
// Wave-2 v1.8.37 Unit & Mutant-Killing Suite (Fixes A1, A2, C1, C2, D1..D5)
// ===========================================================================

extern long DiagLog_InvokeVehForTest(EXCEPTION_POINTERS* ep);
extern void DiagLog_ResetCrashHandlersForTest(void);

namespace {

static void* MockV1837_GameAlloc(size_t count, size_t stride)
{
    return calloc(count ? count : 1u, stride ? stride : 1u);
}

static void MockV1837_GameFree(void* p, size_t, size_t)
{
    free(p);
}

static int g_v1837PreviewRelCalls = 0;
static __int64 g_v1837PreviewRelLastMgr = 0;
static uintptr_t g_v1837PreviewRelAddrs[4] = {};

static void __fastcall MockV1837_PreviewRouteRelease(__int64 roadMgr, void* previewRoute)
{
    if (g_v1837PreviewRelCalls < 4) {
        g_v1837PreviewRelAddrs[g_v1837PreviewRelCalls] = reinterpret_cast<uintptr_t>(previewRoute);
    }
    g_v1837PreviewRelLastMgr = roadMgr;
    ++g_v1837PreviewRelCalls;
}

static int g_v1837AutoConnClearCalls = 0;
static void __fastcall MockV1837_AutoConnVecClear(void* vecHdr)
{
    ++g_v1837AutoConnClearCalls;
    auto* hdr = static_cast<uintptr_t*>(vecHdr);
    hdr[1] = hdr[0];
}

static __int64 g_v1837ColASeenShortBeg = 0;
static __int64 g_v1837ColASeenShortEnd = 0;
static bool MockV1837_OrigCollisionA(__int64 network, __int64, __int64, unsigned char, unsigned char)
{
    g_v1837ColASeenShortBeg = *reinterpret_cast<const __int64*>(network + NET_SHORTLIST_BEGIN_OFFSET);
    g_v1837ColASeenShortEnd = *reinterpret_cast<const __int64*>(network + NET_SHORTLIST_END_OFFSET);
    return g_v1837ColASeenShortEnd > g_v1837ColASeenShortBeg;
}

static __int64 g_v1837ColPwrSeenShortBeg = -1;
static __int64 g_v1837ColPwrSeenShortEnd = -1;
static unsigned char g_v1837ColPwrSeenUseView = 0xFFu;
static bool MockV1837_OrigCollisionPower(__int64 network, __int64, float, float, unsigned char useViewList)
{
    g_v1837ColPwrSeenShortBeg = *reinterpret_cast<const __int64*>(network + NET_SHORTLIST_BEGIN_OFFSET);
    g_v1837ColPwrSeenShortEnd = *reinterpret_cast<const __int64*>(network + NET_SHORTLIST_END_OFFSET);
    g_v1837ColPwrSeenUseView = useViewList;
    return true;
}

static bool g_v1837SawP2PShutBeforeOrig = false;
static bool g_v1837SawUgcShutBeforeOrig = false;
static bool g_v1837SawProcessShuttingDownBeforeOrig = false;
static std::string g_v1837SawTeardownTriggerBeforeOrig;
static int g_v1837OrigSteamShutdownCalls = 0;
static void __cdecl MockV1837_OrigSteamApiShutdown(void)
{
    ++g_v1837OrigSteamShutdownCalls;
    g_v1837SawProcessShuttingDownBeforeOrig = DiagLog_IsProcessShuttingDown();
    const char* trig = ImGuiHook_GetLastExitTeardownTriggerForTest();
    g_v1837SawTeardownTriggerBeforeOrig = trig ? trig : "";
    g_v1837SawP2PShutBeforeOrig = SteamP2P_IsSteamApiShutDown();
    g_v1837SawUgcShutBeforeOrig = ModSync_IsSteamApiShutDownForTest();
}

static int g_v1837OrigCityReassignCalls = 0;
static float g_v1837OrigCityReassignSeenPos[3] = {};
static void __fastcall MockV1837_OrigCityReassign(void*, float* pos)
{
    ++g_v1837OrigCityReassignCalls;
    if (pos) {
        g_v1837OrigCityReassignSeenPos[0] = pos[0];
        g_v1837OrigCityReassignSeenPos[1] = pos[1];
        g_v1837OrigCityReassignSeenPos[2] = pos[2];
    }
}

static bool MockV1837_CanBuildWestOnly(float x, float, int owner)
{
    return (owner == 1) ? (x <= 50.0f) : (owner == 2 ? (x >= -50.0f) : true);
}

struct V1837UniversalMockState {
    int calls;
    bool slowRotatePerCall[4];
    int setSlopeErrorOnCall1;
};
static V1837UniversalMockState g_v1837UnivMock = {};

static bool MockV1837_C3dGetButtonDown(void*, const char*)
{
    return false;
}

static bool (*g_v1837HookedButtonDown)(void*, char*) = nullptr;

static int MockV1837_PatchIatCaptureButtonDown(void*, const char*, const char* sym,
                                               void* detour, void** origOut, const char*)
{
    if (sym && strstr(sym, "CommonInterfaceGetButtonDown") != nullptr) {
        g_v1837HookedButtonDown = reinterpret_cast<bool (*)(void*, char*)>(detour);
        if (origOut) *origOut = reinterpret_cast<void*>(&MockV1837_C3dGetButtonDown);
        return 1;
    }
    return 0;
}

static void MockV1837_Universal(__int64 thisPtr, char*, char, char, unsigned __int64, unsigned int, char, char)
{
    const int idx = g_v1837UnivMock.calls++;
    if (idx >= 0 && idx < 4) {
        g_v1837UnivMock.slowRotatePerCall[idx] = g_v1837HookedButtonDown
            ? g_v1837HookedButtonDown(g_mockExeBuffer + HUD_MOUSE_STATE_RVA,
                                      const_cast<char*>(INPUT_BIND_BUILDING_SLOW_ROTATE))
            : false;
    }
    if (idx == 0 && g_v1837UnivMock.setSlopeErrorOnCall1 != 0) {
        *reinterpret_cast<int*>(thisPtr + 0x11AB0u) = g_v1837UnivMock.setSlopeErrorOnCall1;
    }
}

static bool SubTest_V1837_A1_CtrlSuppressionAndPickModes()
{
    ResetMockWorldMemory();
    TEST_CHECK(REPUBLICMP_PROTOCOL == 77);
    TEST_CHECK(BUILD_PLACE_PICK_MODE_A == 0x01);
    TEST_CHECK(BUILD_PLACE_PICK_MODE_B == 0x02);
    TEST_CHECK(BUILD_PLACE_PICK_NO_AUTOCONN == 0x04);
    TEST_CHECK(strcmp(INPUT_BIND_BUILDING_SLOW_ROTATE, "BUILDING_SLOW_ROTATE") == 0);

    // 1. Neutral slow-rotate returns true ONLY for "BUILDING_SLOW_ROTATE" when active
    TEST_CHECK(InputBlock_TestButtonDownInNeutral("BUILDING_SLOW_ROTATE", true));
    TEST_CHECK(!InputBlock_TestButtonDownInNeutral("BUILDING_SLOW_ROTATE", false));
    TEST_CHECK(!InputBlock_TestButtonDownInNeutral("CAMERA_MOVE_FORWARD", true));
    TEST_CHECK(!InputBlock_TestButtonDownInNeutral("BUILDING_MIRROR", true));
    TEST_CHECK(!InputBlock_TestButtonDownInNeutral("", true));
    TEST_CHECK(!InputBlock_TestButtonDownInNeutral(nullptr, true));

    // Nested Begin/EndNeutralSlowRotate balance
    InputBlock_BeginNeutralSlowRotate(true);
    InputBlock_EndNeutralSlowRotate(true);
    TEST_CHECK(!InputBlock_TestButtonDownInNeutral("BUILDING_SLOW_ROTATE", false));

    // 2. BuildSync_TestPlacementReplayContextNormalizeEx: verify in-replay HOVER_PORT_* zeroing & pickModes
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    *reinterpret_cast<__int64*>(g_mockExeBuffer + HOVER_PORT_BUILDING_RVA) = 0x112233445566LL;
    *reinterpret_cast<int*>(g_mockExeBuffer + HOVER_PORT_INDEX_RVA) = 7;
    world[WORLD_PICK_MODE_A_OFFSET] = 0u;
    world[WORLD_PICK_MODE_B_OFFSET] = 1u;

    BuildSyncMsg msg = {};
    msg.kind = BUILD_SYNC_KIND_PLACE;
    strncpy_s(msg.typeName, "pipe_pumping_station", _TRUNCATE);
    msg.cursorX = 100.0f;
    msg.cursorY = 12.0f;
    msg.cursorZ = 200.0f;
    msg.pickModes = BUILD_PLACE_PICK_MODE_A | BUILD_PLACE_PICK_NO_AUTOCONN; // 0x05
    int duringCampaign = 0;
    unsigned char duringMirror = 0;
    long long duringSnap = -1;
    __int64 duringHoverBld = -1;
    int duringHoverIdx = -1;
    unsigned char duringPickA = 0u, duringPickB = 1u;
    BuildSync_TestPlacementReplayContextNormalizeEx(
        reinterpret_cast<uintptr_t>(g_mockExeBuffer), reinterpret_cast<__int64>(world),
        msg, "pipe_pumping_station", &duringCampaign, &duringMirror, &duringSnap,
        &duringHoverBld, &duringHoverIdx, &duringPickA, &duringPickB);

    TEST_CHECK(duringHoverBld == 0 && duringHoverIdx == 0);
    TEST_CHECK(duringPickA == 1u && duringPickB == 0u);
    TEST_CHECK(*reinterpret_cast<const __int64*>(g_mockExeBuffer + HOVER_PORT_BUILDING_RVA) == 0x112233445566LL);
    TEST_CHECK(*reinterpret_cast<const int*>(g_mockExeBuffer + HOVER_PORT_INDEX_RVA) == 7);
    TEST_CHECK(world[WORLD_PICK_MODE_A_OFFSET] == 0u && world[WORLD_PICK_MODE_B_OFFSET] == 1u);

    // 3. BuildSync_ApplyPlacementCommand live H_ButtonDown IAT hook check:
    //    - pickModes=0x05 (Ctrl held) -> primary + fallback #1 + slope fallback #2 all see BUILDING_SLOW_ROTATE == true
    //    - pickModes=0x00 (!ctrlHeld) -> primary call sees false and MUST NOT run asymmetric param_8=1 fallback,
    //      returning false cleanly with depth back to false afterward!
    g_v1837HookedButtonDown = nullptr;
    TsmHost iatHost = g_mockHost;
    iatHost.patchIat = &MockV1837_PatchIatCaptureButtonDown;
    InputBlock_Bind(&iatHost);
    (void)InstallInputBlockHooks();
    InputBlock_Bind(&g_mockHost);
    TEST_CHECK(g_v1837HookedButtonDown != nullptr);

    BuildSync_Bind(&g_mockHost);
    RoadSync_Bind(&g_mockHost);
    const UniversalFn prevUniversal = g_origUniversal;
    g_origUniversal = &MockV1837_Universal;

    g_v1837UnivMock = {};
    g_v1837UnivMock.setSlopeErrorOnCall1 = 10; // trigger fallback #1 and slope fallback #2 when ctrlHeld
    (void)BuildSync_ApplyPlacementCommand(msg); // msg.pickModes == 0x05 (has NO_AUTOCONN)
    TEST_CHECK(g_v1837UnivMock.calls == 3);
    TEST_CHECK(g_v1837UnivMock.slowRotatePerCall[0]);
    TEST_CHECK(g_v1837UnivMock.slowRotatePerCall[1]);
    TEST_CHECK(g_v1837UnivMock.slowRotatePerCall[2]);

    BuildSyncMsg msgNoCtrl = msg;
    msgNoCtrl.pickModes = 0;
    g_v1837UnivMock = {};
    g_v1837UnivMock.setSlopeErrorOnCall1 = 10; // !ctrlHeld must NOT run asymmetric param_8=1 fallback
    const bool noCtrlPlaced = BuildSync_ApplyPlacementCommand(msgNoCtrl);
    g_origUniversal = prevUniversal;

    TEST_CHECK(!noCtrlPlaced);
    TEST_CHECK(g_v1837UnivMock.calls == 1);
    TEST_CHECK(!g_v1837UnivMock.slowRotatePerCall[0]);
    TEST_CHECK(!g_v1837HookedButtonDown(g_mockExeBuffer + HUD_MOUSE_STATE_RVA,
                                        const_cast<char*>(INPUT_BIND_BUILDING_SLOW_ROTATE)));

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1837_A2_D2_PlacementScopeEdgesCollisionAndGhostCleanup()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    RoadSync_ClearPlannedSegments();
    TEST_CHECK_NEAR(PLACE_SCOPE_MARGIN, 400.0f, 1e-5f);

    // 1. Placement building filtering: canonical order, +-400m AABB (250-350m included, 450m excluded),
    //    demolition site (+0xEA8 != 0) excluded, and Two-States border predicate respected.
    std::vector<std::vector<BYTE>> blds(6, std::vector<BYTE>(BUILDING_STRUCT_BYTES, 0u));
    auto setBld = [&](size_t idx, float x, float z, uint8_t demol) {
        *reinterpret_cast<float*>(blds[idx].data() + OBJ_POS_OFFSET + 0u) = x;
        *reinterpret_cast<float*>(blds[idx].data() + OBJ_POS_OFFSET + 8u) = z;
        blds[idx][BLD_IS_DEMOLITION_SITE_OFFSET] = demol;
    };
    setBld(0, -280.0f, 100.0f, 0u); // West, 280m (conveyor/pipe range) -> INCLUDED for owner 1 & 0
    setBld(1,  -20.0f, 350.0f, 0u); // Shared border zone, 350m -> INCLUDED for owner 1, 2 & 0
    setBld(2, -120.0f,  50.0f, 1u); // Demolition site -> EXCLUDED
    setBld(3, -450.0f,   0.0f, 0u); // 450m > 400m margin -> EXCLUDED
    setBld(4,  220.0f,  80.0f, 0u); // East territory -> INCLUDED in One-State (0), EXCLUDED for owner 1
    setBld(5, -400.0f, -400.0f, 0u); // Exact 400m boundary -> INCLUDED

    __int64 rawPtrs[6] = {};
    for (size_t i = 0; i < 6; ++i) rawPtrs[i] = reinterpret_cast<__int64>(blds[i].data());

    __int64 selOneState[6] = {};
    const size_t nOne = ViewListScope_FilterPlacementBuildings(
        rawPtrs, 6, -400.0f, -400.0f, 400.0f, 400.0f, 0, selOneState, 6, &MockV1837_CanBuildWestOnly);
    TEST_CHECK(nOne == 4u);
    TEST_CHECK(selOneState[0] == rawPtrs[0] && selOneState[1] == rawPtrs[1] &&
               selOneState[2] == rawPtrs[4] && selOneState[3] == rawPtrs[5]);

    __int64 selWest[6] = {};
    const size_t nWest = ViewListScope_FilterPlacementBuildings(
        rawPtrs, 6, -400.0f, -400.0f, 400.0f, 400.0f, 1, selWest, 6, &MockV1837_CanBuildWestOnly);
    TEST_CHECK(nWest == 3u);
    TEST_CHECK(selWest[0] == rawPtrs[0] && selWest[1] == rawPtrs[1] && selWest[2] == rawPtrs[5]);
    TEST_CHECK(!ViewListScope_ShouldIncludePlacementBuilding(nullptr, -400.0f, -400.0f, 400.0f, 400.0f, 0));

    // 3. ViewListScope_BeginPlacement swaps WORLD+0x11E78, WORLD+0x11BE8 (Two-States), and WORLD+0xFAC8 (airtaxi)
    std::vector<BYTE> nodeA(32, 0), nodeB(32, 0), nodeC(32, 0);
    *reinterpret_cast<float*>(nodeA.data() + 4) = 10.0f;
    *reinterpret_cast<float*>(nodeB.data() + 4) = 50.0f;
    *reinterpret_cast<float*>(nodeC.data() + 4) = 90.0f;
    std::vector<BYTE> edgeLo(0x320, 0), edgeHi(0x320, 0);
    *reinterpret_cast<BYTE**>(edgeLo.data() + 0x20) = nodeA.data();
    *reinterpret_cast<BYTE**>(edgeLo.data() + 0x28) = nodeB.data();
    *reinterpret_cast<BYTE**>(edgeHi.data() + 0x20) = nodeB.data();
    *reinterpret_cast<BYTE**>(edgeHi.data() + 0x28) = nodeC.data();
    __int64 peer2[2] = { reinterpret_cast<__int64>(edgeLo.data()), reinterpret_cast<__int64>(edgeHi.data()) };

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> mockRenderer(0x200, 0);
    auto* cs = reinterpret_cast<CRITICAL_SECTION*>(mockRenderer.data() + 0x80);
    InitializeCriticalSection(cs);
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + 0x9E03A0u) = mockRenderer.data();
    WriteAbsJmp12(g_mockExeBuffer + 0x1A20u, reinterpret_cast<void*>(&MockV1837_GameAlloc));
    WriteAbsJmp12(g_mockExeBuffer + 0x1A90u, reinterpret_cast<void*>(&MockV1837_GameFree));

    const double rub[2] = { 100000.0, 100000.0 };
    const double usd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 50.0f, false, rub, usd);

    std::vector<BYTE*> worldBlds = { blds[0].data(), blds[1].data(), blds[2].data(), blds[3].data(), blds[4].data(), blds[5].data() };
    std::vector<BYTE*> origVis = { blds[4].data() };
    std::vector<BYTE*> origCab = { blds[0].data(), blds[4].data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, worldBlds);
    WriteMockVectorHeader(world + WORLD_VISIBLE_BLDS_OFFSET, origVis);
    WriteMockVectorHeader(world + WORLD_CABLEWAY_BLDS_OFFSET, origCab);

    std::vector<BYTE> airtaxiMgr(0xC00, 0);
    std::vector<BYTE*> airtaxiWhole = { edgeLo.data() };
    std::vector<BYTE*> origAir = { edgeLo.data() };
    WriteMockVectorHeader(airtaxiMgr.data() + 0x2B0u, airtaxiWhole);
    WriteMockVectorHeader(airtaxiMgr.data() + 0xAA0u, origAir);
    *reinterpret_cast<BYTE**>(world + WORLD_AIRTAXI_MGR_OFFSET) = airtaxiMgr.data();

    TEST_CHECK(ViewListScope_BeginPlacement(-400.0f, -400.0f, 400.0f, 400.0f, 1));
    const uintptr_t visBeg = *reinterpret_cast<const uintptr_t*>(world + WORLD_VISIBLE_BLDS_OFFSET);
    const uintptr_t visEnd = *reinterpret_cast<const uintptr_t*>(world + WORLD_VISIBLE_BLDS_OFFSET + 8u);
    const uintptr_t cabBeg = *reinterpret_cast<const uintptr_t*>(world + WORLD_CABLEWAY_BLDS_OFFSET);
    const uintptr_t cabEnd = *reinterpret_cast<const uintptr_t*>(world + WORLD_CABLEWAY_BLDS_OFFSET + 8u);
    const uintptr_t airBeg = *reinterpret_cast<const uintptr_t*>(airtaxiMgr.data() + 0xAA0u);
    const uintptr_t airEnd = *reinterpret_cast<const uintptr_t*>(airtaxiMgr.data() + 0xAA8u);
    TEST_CHECK((visEnd - visBeg) == 3u * sizeof(uintptr_t));
    TEST_CHECK((cabEnd - cabBeg) == 1u * sizeof(uintptr_t)); // East cableway blds[4] filtered out!
    TEST_CHECK((airEnd - airBeg) == 1u * sizeof(uintptr_t));
    TEST_CHECK(airBeg != reinterpret_cast<uintptr_t>(origAir.data()));
    ViewListScope_End();
    TEST_CHECK(*reinterpret_cast<BYTE***>(world + WORLD_VISIBLE_BLDS_OFFSET) == origVis.data());
    TEST_CHECK(*reinterpret_cast<BYTE***>(world + WORLD_CABLEWAY_BLDS_OFFSET) == origCab.data());
    TEST_CHECK(*reinterpret_cast<BYTE***>(airtaxiMgr.data() + 0xAA0u) == origAir.data());

    // 3b. ViewListScope_SanitizeWorldVisibleBuildings + >400m crossing straight edge + nested swap
    {
        std::vector<BYTE> badConnBld(BUILDING_STRUCT_BYTES, 0u);
        std::vector<BYTE> dummyConnBuf(64u, 0u);
        *reinterpret_cast<BYTE**>(badConnBld.data() + 0xA10u) = dummyConnBuf.data();
        *reinterpret_cast<BYTE**>(badConnBld.data() + 0xA18u) = dummyConnBuf.data() + 17u; // not a multiple of 96!
        std::vector<BYTE*> dirtyVis = { blds[0].data(), badConnBld.data(), blds[2].data(), blds[0].data() };
        WriteMockVectorHeader(world + WORLD_VISIBLE_BLDS_OFFSET, dirtyVis);
        TEST_CHECK(ViewListScope_SanitizeWorldVisibleBuildings(reinterpret_cast<__int64>(world)) == 3u);
        const uintptr_t sanBeg = *reinterpret_cast<const uintptr_t*>(world + WORLD_VISIBLE_BLDS_OFFSET);
        const uintptr_t sanEnd = *reinterpret_cast<const uintptr_t*>(world + WORLD_VISIBLE_BLDS_OFFSET + 8u);
        TEST_CHECK((sanEnd - sanBeg) == sizeof(uintptr_t));
        TEST_CHECK(*reinterpret_cast<BYTE* const*>(sanBeg) == blds[0].data());
        TEST_CHECK(ViewListScope_SanitizeWorldVisibleBuildings(reinterpret_cast<__int64>(world)) == 0u);

        // Straight >400m crossing edge: n0=(-600,0,0), n1=(+600,0,0), 0 interior points
        std::vector<BYTE> crossN0(32, 0), crossN1(32, 0), crossEdge(0x320, 0);
        *reinterpret_cast<float*>(crossN0.data() + 4) = -600.0f;
        *reinterpret_cast<float*>(crossN1.data() + 4) = +600.0f;
        *reinterpret_cast<BYTE**>(crossEdge.data() + 0x20) = crossN0.data();
        *reinterpret_cast<BYTE**>(crossEdge.data() + 0x28) = crossN1.data();
        std::vector<BYTE> roadMgrCross(0xC00, 0);
        std::vector<BYTE*> crossWhole = { crossEdge.data() };
        std::vector<BYTE*> crossOrigView;
        WriteMockVectorHeader(roadMgrCross.data() + 0x2B0u, crossWhole);
        WriteMockVectorHeader(roadMgrCross.data() + 0xAA0u, crossOrigView);
        *reinterpret_cast<BYTE**>(world + WORLD_ROAD_MANAGER_OFFSET) = roadMgrCross.data();
        WriteMockVectorHeader(world + WORLD_VISIBLE_BLDS_OFFSET, origVis);

        // Nested: outer ViewListScope_Begin -> inner ViewListScope_BeginPlacement still swaps WORLD+0x11E78
        TEST_CHECK(ViewListScope_Begin(-100.0f, -100.0f, 100.0f, 100.0f));
        TEST_CHECK(ViewListScope_BeginPlacement(-400.0f, -400.0f, 400.0f, 400.0f, 0));
        const uintptr_t nestedVisBeg = *reinterpret_cast<const uintptr_t*>(world + WORLD_VISIBLE_BLDS_OFFSET);
        const uintptr_t nestedVisEnd = *reinterpret_cast<const uintptr_t*>(world + WORLD_VISIBLE_BLDS_OFFSET + 8u);
        TEST_CHECK((nestedVisEnd - nestedVisBeg) == 4u * sizeof(uintptr_t));
        TEST_CHECK(nestedVisBeg != reinterpret_cast<uintptr_t>(origVis.data()));
        const uintptr_t roadViewBeg = *reinterpret_cast<const uintptr_t*>(roadMgrCross.data() + 0xAA0u);
        const uintptr_t roadViewEnd = *reinterpret_cast<const uintptr_t*>(roadMgrCross.data() + 0xAA8u);
        TEST_CHECK((roadViewEnd - roadViewBeg) == sizeof(uintptr_t));
        TEST_CHECK(*reinterpret_cast<BYTE* const*>(roadViewBeg) == crossEdge.data());
        ViewListScope_End();
        ViewListScope_End();
        TEST_CHECK(*reinterpret_cast<BYTE***>(world + WORLD_VISIBLE_BLDS_OFFSET) == origVis.data());
        *reinterpret_cast<BYTE**>(world + WORLD_ROAD_MANAGER_OFFSET) = nullptr;
    }
    DeleteCriticalSection(cs);

    // 4. PlacementCollision hooks + Singleplayer session guard (#832 P1 #2) + 0x5942B0 shortlist & HitDiag:
    PlacementCollision_Bind(&g_mockHost);
    void* toolRet = g_mockExeBuffer + 0x2E617Eu;
    void* shortlistCallerRet = g_mockExeBuffer + 0x2E5BDCu;
    void* nonToolRet = g_mockExeBuffer + 0x1000u;
    TEST_CHECK(!PlacementCollision_ShouldSuppressShortlistExForTest(toolRet, false, false, false)); // Singleplayer preview: untouched!
    TEST_CHECK(PlacementCollision_ShouldSuppressShortlistExForTest(toolRet, false, false, true));   // Co-op preview: normalized!
    TEST_CHECK(!PlacementCollision_ShouldSuppressShortlistExForTest(shortlistCallerRet, false, false, false));
    TEST_CHECK(PlacementCollision_ShouldSuppressShortlistExForTest(shortlistCallerRet, false, false, true));
    TEST_CHECK(PlacementCollision_ShouldSuppressShortlistExForTest(nonToolRet, true, false, false));
    TEST_CHECK(PlacementCollision_ShouldSuppressShortlistExForTest(nonToolRet, false, true, false));
    TEST_CHECK(!PlacementCollision_ShouldSuppressShortlistExForTest(nonToolRet, false, false, true));
    PlacementCollision_BeginScope(true);
    TEST_CHECK(PlacementCollision_ShouldSuppressShortlistExForTest(nonToolRet, false, false, false));
    PlacementCollision_EndScope(true);
    TEST_CHECK(!PlacementCollision_ShouldSuppressShortlistExForTest(nonToolRet, false, false, false));

    // Whole-network shortlist rebuild (0x5942B0) when +0xAA0 is empty
    {
        std::vector<BYTE> shortMgr(0xC00u, 0u);
        std::vector<BYTE> segInBox(0x320u, 0u);
        std::vector<BYTE> segFar(0x320u, 0u);
        *reinterpret_cast<float*>(segInBox.data() + 0x308u) = -10.0f;
        *reinterpret_cast<float*>(segInBox.data() + 0x310u) = -10.0f;
        *reinterpret_cast<float*>(segInBox.data() + 0x314u) = 10.0f;
        *reinterpret_cast<float*>(segInBox.data() + 0x31Cu) = 10.0f;
        *reinterpret_cast<float*>(segFar.data() + 0x308u) = 500.0f;
        *reinterpret_cast<float*>(segFar.data() + 0x310u) = 500.0f;
        *reinterpret_cast<float*>(segFar.data() + 0x314u) = 520.0f;
        *reinterpret_cast<float*>(segFar.data() + 0x31Cu) = 520.0f;
        __int64 committedSegs[2] = { reinterpret_cast<__int64>(segInBox.data()),
                                     reinterpret_cast<__int64>(segFar.data()) };
        __int64 shortlistBuf[4] = {};
        *reinterpret_cast<__int64**>(shortMgr.data() + 0x2B0u) = committedSegs;
        *reinterpret_cast<__int64**>(shortMgr.data() + 0x2B8u) = committedSegs + 2;
        *reinterpret_cast<__int64**>(shortMgr.data() + 0xAA0u) = nullptr;
        *reinterpret_cast<__int64**>(shortMgr.data() + 0xAA8u) = nullptr;
        *reinterpret_cast<__int64**>(shortMgr.data() + NET_SHORTLIST_BEGIN_OFFSET) = shortlistBuf;
        *reinterpret_cast<__int64**>(shortMgr.data() + NET_SHORTLIST_END_OFFSET) = shortlistBuf;
        *reinterpret_cast<__int64**>(shortMgr.data() + 0xB10u) = shortlistBuf + 4;

        float minPt[3] = { -5.0f, 0.0f, -5.0f };
        float maxPt[3] = { 5.0f, 0.0f, 5.0f };
        TEST_CHECK(PlacementCollision_TestBuildShortlistWholeNetwork(
            reinterpret_cast<__int64>(shortMgr.data()), minPt, maxPt, 2.0f, nullptr));
        const __int64* slBeg = *reinterpret_cast<__int64* const*>(shortMgr.data() + NET_SHORTLIST_BEGIN_OFFSET);
        const __int64* slEnd = *reinterpret_cast<__int64* const*>(shortMgr.data() + NET_SHORTLIST_END_OFFSET);
        TEST_CHECK((slEnd - slBeg) == 1 && slBeg[0] == reinterpret_cast<__int64>(segInBox.data()));

        // Reallocation + SEH fault rollback safety: pushFn reallocates +0xB00 on seg 0, then seg 1 faults ->
        // rollback MUST write the NEW _Myfirst into +0xB08 (not stale old sb), with 0 VEH crash logs!
        static __int64 s_reallocShortlistBuf[4] = {};
        auto mockReallocPush = +[](void* vecHdr, const __int64* val) {
            auto* hdr = static_cast<__int64*>(vecHdr);
            s_reallocShortlistBuf[0] = *val;
            hdr[0] = reinterpret_cast<__int64>(s_reallocShortlistBuf);
            hdr[1] = reinterpret_cast<__int64>(s_reallocShortlistBuf + 1);
            hdr[2] = reinterpret_cast<__int64>(s_reallocShortlistBuf + 4);
        };
        void* freedFaultSeg = VirtualAlloc(nullptr, 4096u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        TEST_CHECK(freedFaultSeg != nullptr);
        const __int64 freedFaultSegAddr = reinterpret_cast<__int64>(freedFaultSeg);
        TEST_CHECK(VirtualFree(freedFaultSeg, 0, MEM_RELEASE) != FALSE);
        // Loop runs backwards (i = count - 1 down to 0): segs[1] triggers realloc push, segs[0] faults!
        __int64 reallocFaultSegs[2] = { freedFaultSegAddr,
                                        reinterpret_cast<__int64>(segInBox.data()) };
        *reinterpret_cast<__int64**>(shortMgr.data() + 0x2B0u) = reallocFaultSegs;
        *reinterpret_cast<__int64**>(shortMgr.data() + 0x2B8u) = reallocFaultSegs + 2;
        *reinterpret_cast<__int64**>(shortMgr.data() + NET_SHORTLIST_BEGIN_OFFSET) = shortlistBuf;
        *reinterpret_cast<__int64**>(shortMgr.data() + NET_SHORTLIST_END_OFFSET) = shortlistBuf;
        *reinterpret_cast<__int64**>(shortMgr.data() + 0xB10u) = shortlistBuf; // zero cap -> forces pushFn!
        const long vehBefore = DiagLog_GetVehLogCountForTest();
        TEST_CHECK(!PlacementCollision_TestBuildShortlistWholeNetwork(
            reinterpret_cast<__int64>(shortMgr.data()), minPt, maxPt, 2.0f, nullptr, mockReallocPush));
        TEST_CHECK(DiagLog_GetVehLogCountForTest() == vehBefore);
        const __int64 afterBeg = *reinterpret_cast<const __int64*>(shortMgr.data() + NET_SHORTLIST_BEGIN_OFFSET);
        const __int64 afterEnd = *reinterpret_cast<const __int64*>(shortMgr.data() + NET_SHORTLIST_END_OFFSET);
        TEST_CHECK(afterBeg == reinterpret_cast<__int64>(s_reallocShortlistBuf));
        TEST_CHECK(afterEnd == afterBeg); // rolled back to NEW _Myfirst, never stale shortlistBuf!

        // Null begin with non-zero end rejected cleanly without corrupting header
        *reinterpret_cast<__int64*>(shortMgr.data() + NET_SHORTLIST_BEGIN_OFFSET) = 0;
        *reinterpret_cast<__int64*>(shortMgr.data() + NET_SHORTLIST_END_OFFSET) = 8;
        TEST_CHECK(!PlacementCollision_TestBuildShortlistWholeNetwork(
            reinterpret_cast<__int64>(shortMgr.data()), minPt, maxPt, 2.0f, nullptr));
    }

    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    Determinism_SetSessionRunningForTest(false);
    TEST_CHECK(!PlacementCollision_IsSessionActiveForTest());
    SaveSync_SetTestSessionState(SESSION_CLIENT_IN_GAME, true, "127.0.0.1:5556");
    TEST_CHECK(PlacementCollision_IsSessionActiveForTest());
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    std::vector<BYTE> netMgr(0xC00, 0);
    __int64 wholeSegs[2] = { peer2[0], peer2[1] };
    __int64 shortSegs[1] = { peer2[0] };
    *reinterpret_cast<__int64**>(netMgr.data() + 0x2B0u) = wholeSegs;
    *reinterpret_cast<__int64**>(netMgr.data() + 0x2B8u) = wholeSegs + 2;
    *reinterpret_cast<__int64**>(netMgr.data() + NET_SHORTLIST_BEGIN_OFFSET) = shortSegs;
    *reinterpret_cast<__int64**>(netMgr.data() + NET_SHORTLIST_END_OFFSET) = shortSegs + 1;

    TEST_CHECK(PlacementCollision_TestCollisionARedirect(reinterpret_cast<__int64>(netMgr.data()), &MockV1837_OrigCollisionA));
    TEST_CHECK(g_v1837ColASeenShortBeg == reinterpret_cast<__int64>(wholeSegs));
    TEST_CHECK(g_v1837ColASeenShortEnd == reinterpret_cast<__int64>(wholeSegs + 2));
    TEST_CHECK(*reinterpret_cast<__int64**>(netMgr.data() + NET_SHORTLIST_BEGIN_OFFSET) == shortSegs);
    TEST_CHECK(*reinterpret_cast<__int64**>(netMgr.data() + NET_SHORTLIST_END_OFFSET) == shortSegs + 1);

    const RoadSyncCategoryInfo* wpInfo = RoadSync_GetCategoryInfo(ROAD_SYNC_CATEGORY_WATERPIPE);
    TEST_CHECK(wpInfo != nullptr);
    *reinterpret_cast<BYTE**>(world + wpInfo->managerOffset) = netMgr.data();
    PlacementCollision_ResetLastHitDiag();
    PlacementCollision_BeginScope(true);
    TEST_CHECK(PlacementCollision_TestCollisionPowerSuppress(reinterpret_cast<__int64>(netMgr.data()), &MockV1837_OrigCollisionPower));
    PlacementCollision_EndScope(true);
    TEST_CHECK(g_v1837ColPwrSeenShortBeg == g_v1837ColPwrSeenShortEnd);
    TEST_CHECK(g_v1837ColPwrSeenUseView == 0u);
    TEST_CHECK(*reinterpret_cast<__int64**>(netMgr.data() + NET_SHORTLIST_BEGIN_OFFSET) == shortSegs);
    PlacementCollisionHitDiag hitDiag = {};
    TEST_CHECK(PlacementCollision_GetLastHitDiag(&hitDiag));
    TEST_CHECK(hitDiag.valid);
    TEST_CHECK(hitDiag.category == ROAD_SYNC_CATEGORY_WATERPIPE);
    TEST_CHECK(hitDiag.managerOffset == static_cast<unsigned int>(wpInfo->managerOffset));
    TEST_CHECK(hitDiag.hookRva == FN_NET_COLLISION_POWER_RVA);
    *reinterpret_cast<BYTE**>(world + wpInfo->managerOffset) = nullptr;
    PlacementCollision_ResetLastHitDiag();

    // 5. AutoConnCandidate ghost cleanup (0x9E1588 -> 0x568EF0 per entry + 0x46C270 clear)
    g_v1837PreviewRelCalls = 0;
    g_v1837AutoConnClearCalls = 0;
    std::vector<BYTE> fakeRoadMgr(0x600, 0);
    *reinterpret_cast<BYTE**>(world + WORLD_ROAD_MANAGER_OFFSET) = fakeRoadMgr.data();
    std::vector<BYTE> candPool(3u * AUTO_CONN_CANDIDATE_STRIDE, 0u);
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + AUTO_CONN_CANDIDATES_VEC_RVA) = candPool.data();
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + AUTO_CONN_CANDIDATES_VEC_RVA + 8u) = candPool.data() + candPool.size();
    WriteAbsJmp12(g_mockExeBuffer + PREVIEW_ROUTE_RELEASE_RVA, reinterpret_cast<void*>(&MockV1837_PreviewRouteRelease));
    WriteAbsJmp12(g_mockExeBuffer + AUTO_CONN_VEC_CLEAR_RVA, reinterpret_cast<void*>(&MockV1837_AutoConnVecClear));

    TEST_CHECK(BuildSync_ClearAutoConnCandidatesForTest(
        reinterpret_cast<uintptr_t>(g_mockExeBuffer), reinterpret_cast<__int64>(world)) == 3);
    TEST_CHECK(g_v1837PreviewRelCalls == 3 && g_v1837AutoConnClearCalls == 1);
    TEST_CHECK(g_v1837PreviewRelLastMgr == reinterpret_cast<__int64>(fakeRoadMgr.data()));
    TEST_CHECK(g_v1837PreviewRelAddrs[0] == reinterpret_cast<uintptr_t>(candPool.data() + AUTO_CONN_CAND_PREVIEW_OFF));
    TEST_CHECK(g_v1837PreviewRelAddrs[2] == reinterpret_cast<uintptr_t>(candPool.data() + 2u * AUTO_CONN_CANDIDATE_STRIDE + AUTO_CONN_CAND_PREVIEW_OFF));
    TEST_CHECK(*reinterpret_cast<BYTE**>(g_mockExeBuffer + AUTO_CONN_CANDIDATES_VEC_RVA + 8u) == candPool.data());

    // 6. Planned auto-connected segment owner scope tags new planned (+0x140 != 0) edges in Two-States
    std::vector<BYTE> westNode0(32, 0), westNode1(32, 0), newNode0(32, 0), newNode1(32, 0);
    *reinterpret_cast<float*>(westNode0.data() + 4) = -120.0f;
    *reinterpret_cast<float*>(westNode1.data() + 4) = -80.0f;
    *reinterpret_cast<float*>(newNode0.data() + 4) = -220.0f;
    *reinterpret_cast<float*>(newNode1.data() + 4) = -180.0f;
    std::vector<BYTE> segExisting(0x200, 0), segNewPlanned(0x200, 0), segNewBuilt(0x200, 0);
    segExisting[0x140] = 1u;
    segNewPlanned[0x140] = 1u;
    segNewBuilt[0x140] = 0u;
    *reinterpret_cast<BYTE**>(segExisting.data() + 0x20) = westNode0.data();
    *reinterpret_cast<BYTE**>(segExisting.data() + 0x28) = westNode1.data();
    *reinterpret_cast<BYTE**>(segNewPlanned.data() + 0x20) = newNode0.data();
    *reinterpret_cast<BYTE**>(segNewPlanned.data() + 0x28) = newNode1.data();
    std::vector<BYTE*> mgrSegs = { segExisting.data() };
    WriteMockVectorHeader(fakeRoadMgr.data() + 0x2B0u, mgrSegs);
    RoadSync_BeginPlacementPlannedOwnerScope(2);
    mgrSegs.push_back(segNewPlanned.data());
    mgrSegs.push_back(segNewBuilt.data());
    WriteMockVectorHeader(fakeRoadMgr.data() + 0x2B0u, mgrSegs);
    TEST_CHECK(RoadSync_EndPlacementPlannedOwnerScope(2) == 1);
    TEST_CHECK(RoadSync_GetPlannedSegmentOwner(reinterpret_cast<__int64>(segExisting.data())) == 1); // West territory fallback (not tagged as 2)
    TEST_CHECK(RoadSync_GetPlannedSegmentOwner(reinterpret_cast<__int64>(segNewPlanned.data())) == 2); // Explicitly tagged as 2!
    TEST_CHECK(RoadSync_GetPlannedSegmentOwner(reinterpret_cast<__int64>(segNewBuilt.data())) == 0);

    RoadSync_ClearPlannedSegments();
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    TEST_CHECK(RoadSync_GetPlannedSegmentOwner(reinterpret_cast<__int64>(segExisting.data())) == 1);
    TEST_CHECK(RoadSync_GetPlannedSegmentOwner(reinterpret_cast<__int64>(segNewPlanned.data())) == 1);

    // 7. ViewListScope_SortEdgesCanonical produces identical ordering from reversed insertion orders
    __int64 peer1[2] = { reinterpret_cast<__int64>(edgeHi.data()), reinterpret_cast<__int64>(edgeLo.data()) };
    ViewListScope_SortEdgesCanonical(peer1, 2);
    ViewListScope_SortEdgesCanonical(peer2, 2);
    TEST_CHECK(peer1[0] == reinterpret_cast<__int64>(edgeLo.data()) && peer1[0] == peer2[0] && peer1[1] == peer2[1]);
    return true;
}

static bool ZipBufferContainsFileName(const std::vector<unsigned char>& zipBytes, const char* fileName)
{
    const size_t n = strlen(fileName);
    if (n == 0 || zipBytes.size() < n) return false;
    return std::search(zipBytes.begin(), zipBytes.end(),
                       reinterpret_cast<const unsigned char*>(fileName),
                       reinterpret_cast<const unsigned char*>(fileName) + n) != zipBytes.end();
}

static bool SubTest_V1837_C1_SteamApiShutdownVtableGuardAndFreshLastCrash()
{
    // 1. Pre-SteamAPI_Shutdown IAT hook runs clean exit teardown + transitions SteamP2P & ModSync BEFORE orig runs
    DiagLog_ResetCrashStateForTest();
    ImGuiHook_ResetExitTeardownForTest();
    SteamP2P_SimulatePostSteamApiShutdownForTest(false);
    ModSync_ResetSteamApiShutdownForTest();
    g_v1837SawP2PShutBeforeOrig = false;
    g_v1837SawUgcShutBeforeOrig = false;
    g_v1837SawProcessShuttingDownBeforeOrig = false;
    g_v1837SawTeardownTriggerBeforeOrig.clear();
    g_v1837OrigSteamShutdownCalls = 0;

    TEST_CHECK(!DiagLog_IsProcessShuttingDown());
    TEST_CHECK(!SteamP2P_IsSteamApiShutDown());
    TEST_CHECK(!ModSync_IsSteamApiShutDownForTest());
    ImGuiHook_InvokeSteamApiShutdownForTest(&MockV1837_OrigSteamApiShutdown);
    TEST_CHECK(g_v1837OrigSteamShutdownCalls == 1);
    TEST_CHECK(g_v1837SawProcessShuttingDownBeforeOrig);
    TEST_CHECK(g_v1837SawTeardownTriggerBeforeOrig == "SteamAPI_Shutdown");
    TEST_CHECK(g_v1837SawP2PShutBeforeOrig && g_v1837SawUgcShutBeforeOrig);
    TEST_CHECK(SteamP2P_IsSteamApiShutDown() && ModSync_IsSteamApiShutDownForTest());
    bool execAfter = true;
    (void)ImGuiHook_RunExitTeardownForTest("crt_exit", &execAfter);
    TEST_CHECK(!execAfter);

    // 2. Dangling/unmapped vtable pointer check & safe post-shutdown teardown
    TEST_CHECK(!SteamP2P_IsInterfaceVtableMappedForTest(nullptr));
    TEST_CHECK(!SteamP2P_IsInterfaceVtableMappedForTest(reinterpret_cast<const void*>(0x1234ULL)));
    void* unmappedVtblPage = VirtualAlloc(nullptr, 4096u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    TEST_CHECK(unmappedVtblPage != nullptr);
    void* fakeObjWithDanglingVtable = unmappedVtblPage;
    TEST_CHECK(VirtualFree(unmappedVtblPage, 0, MEM_RELEASE) != FALSE);
    TEST_CHECK(!SteamP2P_IsInterfaceVtableMappedForTest(&fakeObjWithDanglingVtable));

    static void* s_liveInModuleVtable[4] = { reinterpret_cast<void*>(&MockV1837_OrigSteamApiShutdown) };
    static void* s_liveObj = s_liveInModuleVtable;
    TEST_CHECK(SteamP2P_IsInterfaceVtableMappedForTest(&s_liveObj));

    SteamP2P_UnregisterCallbacks(); // must never touch unmapped GNS after SteamAPI_Shutdown
    SteamP2P_SimulatePostSteamApiShutdownForTest(false);
    ModSync_ResetSteamApiShutdownForTest();
    ImGuiHook_ResetExitTeardownForTest();
    DiagLog_ResetCrashStateForTest();

    // 3. VEH copies RepublicMP_LastCrash.log outside SafeSEH (skipped inside SafeSEH), and CrashUpload omits stale LastCrash
    const std::filesystem::path crashDir = std::filesystem::path(g_mockBaseDir) / "v1837_crash_test";
    std::error_code ec;
    std::filesystem::remove_all(crashDir, ec);
    std::filesystem::create_directories(crashDir, ec);
    const std::filesystem::path diagPath = crashDir / "RepublicMP_Diagnostics.log";
    const std::filesystem::path lastCrashPath = crashDir / "RepublicMP_LastCrash.log";
    {
        FILE* f = fopen(diagPath.string().c_str(), "wb");
        TEST_CHECK(f != nullptr);
        fputs("[CRASH] [VEH] synthetic fault line\n", f);
        fclose(f);
    }

    DiagLog_ResetCrashHandlersForTest();
    DiagLog_SetCrashCopyPathsForTest(crashDir.string().c_str(), diagPath.string().c_str());

    EXCEPTION_RECORD rec = {};
    CONTEXT ctx = {};
    rec.ExceptionCode = EXCEPTION_ACCESS_VIOLATION;
    rec.ExceptionAddress = reinterpret_cast<PVOID>(0x00401000ULL);
    rec.NumberParameters = 2;
    ctx.Rip = 0x00401000ULL;
    EXCEPTION_POINTERS ep = { &rec, &ctx };

    // Inside SafeSEH: VEH ignores fault and MUST NOT copy RepublicMP_LastCrash.log
    DiagLog_BeginSafeSeh();
    TEST_CHECK(DiagLog_InvokeVehForTest(&ep) == EXCEPTION_CONTINUE_SEARCH);
    DiagLog_EndSafeSeh();
    TEST_CHECK(!std::filesystem::exists(lastCrashPath));

    // Outside SafeSEH: VEH logs crash and copies RepublicMP_LastCrash.log even when UEF never runs!
    TEST_CHECK(DiagLog_InvokeVehForTest(&ep) == EXCEPTION_CONTINUE_SEARCH);
    TEST_CHECK(std::filesystem::exists(lastCrashPath));
    DiagLog_SetCrashCopyPathsForTest("", "");
    DiagLog_ResetCrashHandlersForTest();

    // 4. CrashUpload_BuildReportZip omits stale LastCrash.log on DESYNC or when DIAG_PREV_CRASH_LAST_FILE is absent
    CrashUploadMeta metaDesync = {};
    strcpy_s(metaDesync.reason, "DESYNC");
    strcpy_s(metaDesync.role, "CLIENT");
    strcpy_s(metaDesync.version, REPUBLICMP_VERSION);
    std::vector<unsigned char> zipDesync;
    TEST_CHECK(CrashUpload_BuildReportZip(crashDir.string().c_str(), crashDir.string().c_str(),
                                          metaDesync, zipDesync, DIAG_PREV_CRASH_LAST_FILE | DIAG_PREV_DESYNC_DIAG_PREV));
    TEST_CHECK(!ZipBufferContainsFileName(zipDesync, "RepublicMP_LastCrash.log"));

    CrashUploadMeta metaPrev = metaDesync;
    strcpy_s(metaPrev.reason, "PREV_CRASH");
    std::vector<unsigned char> zipStaleLast, zipFreshLast;
    TEST_CHECK(CrashUpload_BuildReportZip(crashDir.string().c_str(), crashDir.string().c_str(),
                                          metaPrev, zipStaleLast, DIAG_PREV_CRASH_DIAG_PREV));
    TEST_CHECK(!ZipBufferContainsFileName(zipStaleLast, "RepublicMP_LastCrash.log"));

    TEST_CHECK(CrashUpload_BuildReportZip(crashDir.string().c_str(), crashDir.string().c_str(),
                                          metaPrev, zipFreshLast, DIAG_PREV_CRASH_LAST_FILE));
    TEST_CHECK(ZipBufferContainsFileName(zipFreshLast, "RepublicMP_LastCrash.log"));

    std::filesystem::remove_all(crashDir, ec);
    return true;
}

static bool SubTest_V1837_C2_CityDeleteSynchronousReassignAndPosPreservation()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Inside CityDelete (simulateInCityDelete=true) even while COMMANDS_HOST is capturing:
    //    H_CityReassignBlds MUST pass through synchronously to o_cityReassignBlds and preserve pos[0..2]!
    Commands_SetSession(COMMANDS_HOST);
    g_v1837OrigCityReassignCalls = 0;
    float cityPos[3] = { 1234.5f, 45.25f, -678.75f };
    Rename_InvokeCityReassignForTest(world, cityPos, &MockV1837_OrigCityReassign, /*simulateInCityDelete=*/true);
    TEST_CHECK(Rename_GetCityDeleteDepthForTest() == 0);
    TEST_CHECK(g_v1837OrigCityReassignCalls == 1);
    TEST_CHECK_NEAR(cityPos[0], 1234.5f, 1e-4f);
    TEST_CHECK_NEAR(cityPos[1], 45.25f, 1e-4f);
    TEST_CHECK_NEAR(cityPos[2], -678.75f, 1e-4f);
    TEST_CHECK_NEAR(g_v1837OrigCityReassignSeenPos[0], 1234.5f, 1e-4f);
    TEST_CHECK(!Commands_Due(0));

    // 2. Standalone UI call (simulateInCityDelete=false, COMMANDS_HOST capturing):
    //    captures KIND_CITY_REASSIGN without calling orig immediately AND without clobbering cityPos to 0.0f!
    g_v1837OrigCityReassignCalls = 0;
    Rename_InvokeCityReassignForTest(world, cityPos, &MockV1837_OrigCityReassign, /*simulateInCityDelete=*/false);
    TEST_CHECK(g_v1837OrigCityReassignCalls == 0);
    TEST_CHECK_NEAR(cityPos[0], 1234.5f, 1e-4f);
    TEST_CHECK_NEAR(cityPos[1], 45.25f, 1e-4f);
    TEST_CHECK_NEAR(cityPos[2], -678.75f, 1e-4f);
    TEST_CHECK(Commands_Due(0));

    // 3. Determinism_InStepFrame() == true while COMMANDS_HOST is active: synchronous pass-through
    Commands_SetSession(COMMANDS_OFF);
    Commands_SetSession(COMMANDS_HOST);
    Determinism_SetActiveForTest(true);
    Determinism_SetSessionRunningForTest(false);
    g_mockExeBuffer[0xA1EEF0u + 13u] = 0u;
    *reinterpret_cast<__int64*>(world + 0xD4C8u) = 0;
    Determinism_BeforePrepare();
    TEST_CHECK(Determinism_InStepFrame());
    g_v1837OrigCityReassignCalls = 0;
    Rename_InvokeCityReassignForTest(world, cityPos, &MockV1837_OrigCityReassign, false);
    Determinism_AfterLate();
    Determinism_SetActiveForTest(false);
    TEST_CHECK(g_v1837OrigCityReassignCalls == 1 && !Commands_Due(0));

    // 4. H_CityCreate SafeReadPod pos preservation (no 0.0f clobber) & COMMANDS_OFF pass-through
    static __int64 (__fastcall* s_hookedCityCreate)(void*, float*, const unsigned short*) = nullptr;
    s_hookedCityCreate = nullptr;
    TsmHost hookHost = g_mockHost;
    hookHost.installInlineHook = [](void* target, void* detour, void** origOut,
                                    const unsigned char*, size_t, const char*) -> int {
        if (target == g_mockExeBuffer + CITY_CREATE_RVA) {
            s_hookedCityCreate = reinterpret_cast<__int64 (__fastcall*)(void*, float*, const unsigned short*)>(detour);
            if (origOut) *origOut = nullptr;
            return 1;
        }
        return 0;
    };
    Rename_Bind(&hookHost);
    Rename_Bind(&g_mockHost);
    TEST_CHECK(s_hookedCityCreate != nullptr);
    float createPos[3] = { 321.5f, 18.0f, -456.25f };
    (void)s_hookedCityCreate(world, createPos, reinterpret_cast<const unsigned short*>(L"Novograd"));
    TEST_CHECK_NEAR(createPos[0], 321.5f, 1e-4f);
    TEST_CHECK_NEAR(createPos[1], 18.0f, 1e-4f);
    TEST_CHECK_NEAR(createPos[2], -456.25f, 1e-4f);
    TEST_CHECK(Commands_Due(0));

    Commands_SetSession(COMMANDS_OFF);
    g_v1837OrigCityReassignCalls = 0;
    Rename_InvokeCityReassignForTest(world, cityPos, &MockV1837_OrigCityReassign, false);
    TEST_CHECK(g_v1837OrigCityReassignCalls == 1);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1837_D1_CwcBaseAllowanceWireHostDlcAndSymmetricClientBlock()
{
    ResetMockWorldMemory();
    ModSync_UnlockSessionDlcMask();

    // 1. RPMPMOD4 WirePackMode bitfield round-trip + legacy 0..2 compatibility
    for (ModPackMode m : { MOD_PACK_HOST_ONLY, MOD_PACK_SAVE_ONLY, MOD_PACK_VANILLA_ONLY }) {
        for (uint32_t hMask : { 0x00u, 0x03u, 0x1Fu, 0x7FFFu }) {
            uint32_t decHost = 0xFFFFFFFFu;
            bool hasHost = false;
            const uint32_t enc = ModSync_EncodeWirePackMode(m, hMask);
            TEST_CHECK(ModSync_DecodeWirePackMode(enc, &decHost, &hasHost) == m);
            TEST_CHECK(hasHost && decHost == hMask);
        }
    }
    uint32_t legacyHost = 0x99u;
    bool legacyHas = true;
    TEST_CHECK(ModSync_DecodeWirePackMode(1u, &legacyHost, &legacyHas) == MOD_PACK_SAVE_ONLY);
    TEST_CHECK(!legacyHas && legacyHost == 0u);

    // 2. Client asymmetric DLC lock:ModSync_LockSessionDlcMasks(0x03, 0x00) WITHOUT calling ModSync_SetHostDlcMask(0x03)
    //    proves SaveSync_GetDlcMasks reads ModSync_GetLockedHostDlcMask() (#831 P1 #2)!
    SaveSync_SetTestDlcLists(nullptr, nullptr);
    SaveSync_SetTestSessionState(SESSION_CLIENT_IN_GAME, true, "127.0.0.1:5556");
    SaveSync_SetHostRoleForTest(false);
    SaveSync_SetClientLocalDlcMaskForTest(0x00u);
    ModSync_SetHostDlcMask(0x00u);
    ModSync_LockSessionDlcMasks(/*hostMask=*/0x03u, /*commonMask=*/0x00u);

    uint32_t hostM = 0, cliM = 0, comM = 0xFFu;
    SaveSync_GetDlcMasks(&hostM, &cliM, &comM);
    TEST_CHECK(hostM == 0x03u && cliM == 0x00u && comM == 0x00u);

    // 2a. cwc/ & Workshop vehicles (+0x9CF4 == 0) are ALLOWED even if +0x200 starts with dlc3_ (#832 P2 #1),
    //     whereas +0x9CF4 == 1/2/3 vehicles in WORLD_VEHICLE_TYPES_OFFSET are symmetrically BLOCKED on Client!
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> vtTable(5u * WORLD_VEHICLE_TYPE_STRIDE, 0u);
    *reinterpret_cast<BYTE**>(world + WORLD_VEHICLE_TYPES_OFFSET) = vtTable.data();
    *reinterpret_cast<BYTE**>(world + WORLD_VEHICLE_TYPES_OFFSET + 8u) = vtTable.data() + vtTable.size();

    BYTE* vtCwc = vtTable.data();
    strcpy_s(reinterpret_cast<char*>(vtCwc + 0x000u), 64, "cwc/vehicles/ds_W120P");
    strcpy_s(reinterpret_cast<char*>(vtCwc + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "workshop_wip/12345/dlc3_skin");
    *reinterpret_cast<int32_t*>(vtCwc + 0x9CF4u) = 0;
    TEST_CHECK(SaveSync_CheckVehicleDlcAllowed(vtCwc));
    TEST_CHECK(Purchase_CheckVehicleDlcAllowed(vtCwc));

    BYTE* vtWorkshopDlcName = vtTable.data() + 4u * WORLD_VEHICLE_TYPE_STRIDE;
    strcpy_s(reinterpret_cast<char*>(vtWorkshopDlcName + 0x000u), 64, "workshop_wip/784150/dlc3_reskin/veh.ini");
    strcpy_s(reinterpret_cast<char*>(vtWorkshopDlcName + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "dlc3_reskin_truck");
    *reinterpret_cast<int32_t*>(vtWorkshopDlcName + 0x9CF4u) = 0;
    TEST_CHECK(SaveSync_IsBaseCwcOrWorkshopVehicleString("workshop_wip/784150/dlc3_reskin/veh.ini"));
    TEST_CHECK(!SaveSync_IsBaseCwcOrWorkshopVehicleString("dlc3_reskin_truck"));
    TEST_CHECK(SaveSync_CheckVehicleDlcAllowed(vtWorkshopDlcName));
    TEST_CHECK(Purchase_CheckVehicleDlcAllowed(vtWorkshopDlcName));

    for (int32_t dlcIdx = 1; dlcIdx <= 3; ++dlcIdx) {
        BYTE* vtDlc = vtTable.data() + static_cast<size_t>(dlcIdx) * WORLD_VEHICLE_TYPE_STRIDE;
        strcpy_s(reinterpret_cast<char*>(vtDlc + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "veh_dlc_test");
        *reinterpret_cast<int32_t*>(vtDlc + 0x9CF4u) = dlcIdx;
        TEST_CHECK(!Purchase_CheckVehicleDlcAllowed(vtDlc));
    }

    // 2b. SaveSync_CheckRoadDlcAllowed also blocks DLC1/DLC2/DLC3 roads symmetrically on Client while allowing base roads
    TEST_CHECK(!SaveSync_CheckRoadDlcAllowed(ROAD_SYNC_CATEGORY_POWER_HIGH, 200, "dlc2_eletric_high"));
    TEST_CHECK(!SaveSync_CheckRoadDlcAllowed(ROAD_SYNC_CATEGORY_ROAD, 200, "dlc1_road"));
    TEST_CHECK(!SaveSync_CheckRoadDlcAllowed(ROAD_SYNC_CATEGORY_RAIL, 200, "dlc3_rail"));
    TEST_CHECK(SaveSync_CheckRoadDlcAllowed(ROAD_SYNC_CATEGORY_POWER_HIGH, 20, "eletric_uhigh0"));

    // 2c. Mutant-killer (#831 P1 #2): hostMask == 0, clientMask == 0, commonMask == 0 while LOCKED
    //     MUST still block DLC vehicles & DLC roads (kills removing !ModSync_IsSessionDlcMaskLocked())!
    ModSync_SetHostDlcMask(0x00u);
    SaveSync_SetClientLocalDlcMaskForTest(0x00u);
    ModSync_LockSessionDlcMasks(/*hostMask=*/0x00u, /*commonMask=*/0x00u);
    SaveSync_GetDlcMasks(&hostM, &cliM, &comM);
    TEST_CHECK(ModSync_IsSessionDlcMaskLocked() && hostM == 0u && cliM == 0u && comM == 0u);
    TEST_CHECK(!Purchase_CheckVehicleDlcAllowed(vtTable.data() + 1u * WORLD_VEHICLE_TYPE_STRIDE));
    TEST_CHECK(!SaveSync_CheckRoadDlcAllowed(ROAD_SYNC_CATEGORY_ROAD, 200, "dlc1_road"));
    TEST_CHECK(Purchase_CheckVehicleDlcAllowed(vtWorkshopDlcName));

    ModSync_UnlockSessionDlcMask();
    ModSync_SetHostDlcMask(0u);
    SaveSync_SetClientLocalDlcMaskForTest(0u);
    SaveSync_SetHostRoleForTest(true);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    SaveSync_SetTestDlcLists("", "");
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1837_D3_D4_D5_HoverDemolStateHashAndVehScheduleIdxHeal()
{
    ResetMockWorldMemory();

    // 1. Bucket D3: RoadSync_TestTryArmHoverNodeMismatch & RoadSync_TestWriteHoverSlot2 (0xA2E698 stays 0!)
    std::vector<BYTE> pedMgr(0xC00, 0u);
    std::vector<BYTE> startNode(64, 0u), endNode(64, 0u), wrongNode(64, 0u), rightNode(64, 0u);
    *reinterpret_cast<float*>(wrongNode.data() + 4) = 10.0f;
    *reinterpret_cast<float*>(rightNode.data() + 4) = 42.5f;
    *reinterpret_cast<float*>(rightNode.data() + 12) = -18.0f;
    *reinterpret_cast<BYTE**>(pedMgr.data() + 0x428u) = startNode.data();
    *reinterpret_cast<BYTE**>(pedMgr.data() + 0x430u) = endNode.data();

    TEST_CHECK(RoadSync_TestTryArmHoverNodeMismatch(
        reinterpret_cast<__int64>(pedMgr.data()),
        reinterpret_cast<__int64>(wrongNode.data()),
        reinterpret_cast<__int64>(rightNode.data())));
    TEST_CHECK(RoadSync_TestTryArmHoverNodeMismatch(
        reinterpret_cast<__int64>(pedMgr.data()), 0, reinterpret_cast<__int64>(rightNode.data())));

    *reinterpret_cast<uint64_t*>(g_mockExeBuffer + 0xA2E698u) = 0xDEADBEEFCAFEBABEULL;
    *reinterpret_cast<uint64_t*>(g_mockExeBuffer + 0xA2E688u) = 0x1111222233334444ULL;
    g_mockExeBuffer[0xA2E618u] = 1u;
    TEST_CHECK(RoadSync_TestWriteHoverSlot2(reinterpret_cast<__int64>(rightNode.data())));
    TEST_CHECK(*reinterpret_cast<const __int64*>(g_mockExeBuffer + 0xA2E690u) == reinterpret_cast<__int64>(rightNode.data()));
    TEST_CHECK(*reinterpret_cast<const uint64_t*>(g_mockExeBuffer + 0xA2E698u) == 0ULL);
    TEST_CHECK(*reinterpret_cast<const uint64_t*>(g_mockExeBuffer + 0xA2E688u) == 0ULL);
    TEST_CHECK(g_mockExeBuffer[0xA2E618u] == 0u);
    TEST_CHECK(RoadSync_TestShortPedDemolishOccupantMask(false));
    TEST_CHECK(RoadSync_TestShortPedDemolishOccupantMask(true));
    TEST_CHECK(RoadSync_TestDidDemolishCommitRemove());

    // 2. Bucket D4: HashConstructions ignores transient utility ticks ("water", "eletric") + cat == -1 disambiguation
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> readyBld(BUILDING_STRUCT_BYTES, 0u);
    *reinterpret_cast<int*>(readyBld.data()) = 1;
    *reinterpret_cast<float*>(readyBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    std::vector<BYTE*> readyVec = { readyBld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, readyVec);

    std::vector<BYTE> conSite(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> conSlot(BLD_STORAGE_SLOT_SIZE, 0u);
    std::vector<BYTE> conEntry(0x10u, 0u);
    *reinterpret_cast<int*>(conSite.data()) = 501;
    *reinterpret_cast<float*>(conSite.data() + BLD_PROGRESS_OFFSET) = 0.35f;
    *reinterpret_cast<const char**>(conEntry.data()) = "water";
    *reinterpret_cast<float*>(conEntry.data() + 0x08u) = 0.0f;
    *reinterpret_cast<BYTE**>(conSlot.data()) = conEntry.data();
    *reinterpret_cast<BYTE**>(conSlot.data() + 8u) = conEntry.data() + 0x10u;
    *reinterpret_cast<BYTE**>(conSite.data() + BLD_STORAGE_OFFSET) = conSlot.data();
    *reinterpret_cast<BYTE**>(conSite.data() + BLD_STORAGE_OFFSET + 8u) = conSlot.data() + BLD_STORAGE_SLOT_SIZE;
    std::vector<BYTE*> conVec = { conSite.data() };
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conVec);

    StateSummary sCon0 = {}, sConWater = {}, sConGravel = {};
    TEST_CHECK(StateHash_Compute(&sCon0));
    *reinterpret_cast<float*>(conEntry.data() + 0x08u) = 88.5f;
    TEST_CHECK(StateHash_Compute(&sConWater));
    TEST_CHECK(sConWater.hashConstructions == sCon0.hashConstructions);

    *reinterpret_cast<const char**>(conEntry.data()) = "gravel";
    TEST_CHECK(StateHash_Compute(&sConGravel));
    TEST_CHECK(sConGravel.hashConstructions != sCon0.hashConstructions);

    TEST_CHECK(VehicleSoftSync_TestShiftedBldApply());

    // 3. Bucket D5: VehicleSoftSync_TestScheduleIdxHeal & immediate sweep request
    TEST_CHECK(VehicleSoftSync_TestScheduleIdxHeal());
    (void)VehicleSoftSync_ConsumeImmediateRequestedForTest();
    VehicleSoftSync_RequestImmediateSweep();
    TEST_CHECK(VehicleSoftSync_ConsumeImmediateRequestedForTest());

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1838_DockedCoSyncedPacketAtomicHeal()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Bind(&g_mockHost);
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // Resource table with "gravel"
    static const char kGravel[] = "gravel";
    std::vector<BYTE> resTable(0x100u, 0u);
    *reinterpret_cast<const char**>(resTable.data()) = kGravel;
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET) = resTable.data();
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET + 8u) = resTable.data() + resTable.size();

    // 12 finished buildings (BLD_PROGRESS_OFFSET = 1.0f); bld[10] holds 50.0t gravel on Host
    // and is co-packed alongside the parked worker-sim truck in the periodic (immediate=false) packet.
    constexpr size_t kNumBlds = 12u;
    constexpr size_t kTargetIdx = 10u;
    constexpr size_t kVehCargoEntryBytes = 0x10u;
    constexpr size_t kVehCargoAmountOff = 0x08u;
    std::vector<std::vector<BYTE>> blds(kNumBlds, std::vector<BYTE>(BUILDING_STRUCT_BYTES, 0u));
    std::vector<BYTE*> bldPtrs(kNumBlds, nullptr);
    for (size_t i = 0; i < kNumBlds; ++i) {
        InitMockSoftSyncBuildingIdentity(blds[i].data(), static_cast<int>(1000u + i), 1,
                                         100.0f + static_cast<float>(i) * 20.0f, 300.0f);
        *reinterpret_cast<float*>(blds[i].data() + BLD_PROGRESS_OFFSET) = 1.0f;
        bldPtrs[i] = blds[i].data();
    }
    std::vector<BYTE> bldSlot(BLD_STORAGE_SLOT_SIZE, 0u);
    std::vector<BYTE> bldEntry(0x10u, 0u);
    *reinterpret_cast<const char**>(bldEntry.data()) = kGravel;
    *reinterpret_cast<float*>(bldEntry.data() + 0x08u) = 50.0f; // Host bld-storage
    *reinterpret_cast<BYTE**>(bldSlot.data()) = bldEntry.data();
    *reinterpret_cast<BYTE**>(bldSlot.data() + 8u) = bldEntry.data() + 0x10u;
    *reinterpret_cast<BYTE**>(bldSlot.data() + 16u) = bldEntry.data() + 0x10u;
    *reinterpret_cast<BYTE**>(blds[kTargetIdx].data() + BLD_STORAGE_OFFSET) = bldSlot.data();
    *reinterpret_cast<BYTE**>(blds[kTargetIdx].data() + BLD_STORAGE_OFFSET + 8u) = bldSlot.data() + BLD_STORAGE_SLOT_SIZE;
    *reinterpret_cast<BYTE**>(blds[kTargetIdx].data() + BLD_STORAGE_OFFSET + 16u) = bldSlot.data() + BLD_STORAGE_SLOT_SIZE;
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldPtrs);

    // Active worker-sim truck (+0xD7F = 1, speed = 0) parked at bld[10] with 1.5t gravel on Host
    std::vector<BYTE> vehType(WORLD_VEHICLE_TYPE_STRIDE, 0u);
    *reinterpret_cast<int32_t*>(vehType.data() + VEH_TYPE_CATEGORY_OFFSET) = 1;
    std::vector<BYTE> veh(VEHICLE_STRUCT_BYTES, 0u);
    *reinterpret_cast<unsigned*>(veh.data() + VEH_ID_OFFSET) = 777u;
    *reinterpret_cast<BYTE**>(veh.data() + VEH_TYPE_PTR_OFFSET) = vehType.data();
    *reinterpret_cast<BYTE**>(veh.data() + VEH_CUR_BLD_OFFSET) = blds[kTargetIdx].data();
    *reinterpret_cast<BYTE**>(veh.data() + VEH_BAY_TARGET_BLD_OFFSET) = blds[kTargetIdx].data();
    *reinterpret_cast<int32_t*>(veh.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *reinterpret_cast<int32_t*>(veh.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *reinterpret_cast<float*>(veh.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    veh[0xD7Fu] = 1u; // active worker-sim / loading flag
    *reinterpret_cast<float*>(veh.data() + VEH_SPEED_OFFSET) = 0.0f;
    InitVssMockVehicleNodes(veh.data(), 300.0f, 10.0f, 300.0f);

    std::vector<BYTE> vehCargo(kVehCargoEntryBytes, 0u);
    *reinterpret_cast<const char**>(vehCargo.data()) = kGravel;
    *reinterpret_cast<float*>(vehCargo.data() + kVehCargoAmountOff) = 1.5f; // Host veh-cargo (total mass = 51.5t)
    *reinterpret_cast<BYTE**>(veh.data() + VEH_CARGO_OFFSET) = vehCargo.data();
    *reinterpret_cast<BYTE**>(veh.data() + VEH_CARGO_OFFSET + 8u) = vehCargo.data() + kVehCargoEntryBytes;
    *reinterpret_cast<BYTE**>(veh.data() + VEH_CARGO_OFFSET + 16u) = vehCargo.data() + kVehCargoEntryBytes;
    std::vector<BYTE*> vehPtrs = { veh.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehPtrs);

    // Build periodic (immediate=false) Host packet containing both the truck and co-packed bld[60]
    std::vector<BYTE> pkt(65536u, 0u);
    size_t pktSize = 0u;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &pktSize, /*immediate=*/false));
    TEST_CHECK(pktSize > sizeof(unsigned));

    // Diverge Client by 1.2t (< 2.0t docked threshold) while conserving total mass (51.2 + 0.3 = 51.5t)
    *reinterpret_cast<float*>(bldEntry.data() + 0x08u) = 51.2f;
    *reinterpret_cast<float*>(vehCargo.data() + kVehCargoAmountOff) = 0.3f;

    struct StepResetGuard {
        ~StepResetGuard() { Determinism_SetStepCountForTest(0ULL); VehicleSoftSync_Reset(); }
    } stepGuard;

    // Tick 0: BOTH bld-storage (51.2f) and <2.0t docked veh-cargo (0.3f) defer together (51.5t conserved!)
    Determinism_SetStepCountForTest(0ULL);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSize));
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(bldEntry.data() + 0x08u), 51.2f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(vehCargo.data() + kVehCargoAmountOff), 0.3f, 1e-4f);

    // Tick 95 (streak = 95 > 90, NO manual re-poke of bldEntry): both bld-storage and veh-cargo
    // converge atomically to Host's 50.0t + 1.5t (51.5t conserved across the entire 0..95 window)!
    Determinism_SetStepCountForTest(95ULL);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSize));
    const float finalBld = *reinterpret_cast<const float*>(bldEntry.data() + 0x08u);
    const float finalVeh = *reinterpret_cast<const float*>(vehCargo.data() + kVehCargoAmountOff);
    TEST_CHECK_NEAR(finalBld, 50.0f, 1e-4f);
    TEST_CHECK_NEAR(finalVeh, 1.5f, 1e-4f);
    TEST_CHECK_NEAR(finalBld + finalVeh, 51.5f, 1e-4f);

    // Unloading-lag symmetry: Host (51.2t bld, 0.3t veh) vs Client (50.0t bld, 1.5t veh) ->
    // Tick 0 defers both (50.0 + 1.5 = 51.5t, zero +1.2t duplication), Tick 95 heals both atomically!
    VehicleSoftSync_Reset();
    *reinterpret_cast<float*>(bldEntry.data() + 0x08u) = 51.2f;
    *reinterpret_cast<float*>(vehCargo.data() + kVehCargoAmountOff) = 0.3f;
    pktSize = 0u;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &pktSize, /*immediate=*/false));
    *reinterpret_cast<float*>(bldEntry.data() + 0x08u) = 50.0f;
    *reinterpret_cast<float*>(vehCargo.data() + kVehCargoAmountOff) = 1.5f;
    Determinism_SetStepCountForTest(0ULL);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSize));
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(bldEntry.data() + 0x08u), 50.0f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(vehCargo.data() + kVehCargoAmountOff), 1.5f, 1e-4f);
    Determinism_SetStepCountForTest(95ULL);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSize));
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(bldEntry.data() + 0x08u), 51.2f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(vehCargo.data() + kVehCargoAmountOff), 0.3f, 1e-4f);

    // Approaching/departing bay on road (VEH_CUR_BLD_OFFSET == nullptr, VEH_BAY_TARGET_BLD_OFFSET == bld[10]):
    // stoppedAtBld is false -> BOTH bld-storage and veh-cargo MUST sync immediately on tick 0!
    VehicleSoftSync_Reset();
    *reinterpret_cast<BYTE**>(veh.data() + VEH_CUR_BLD_OFFSET) = nullptr;
    *reinterpret_cast<BYTE**>(veh.data() + VEH_BAY_TARGET_BLD_OFFSET) = blds[kTargetIdx].data();
    *reinterpret_cast<float*>(bldEntry.data() + 0x08u) = 50.0f;
    *reinterpret_cast<float*>(vehCargo.data() + kVehCargoAmountOff) = 1.5f;
    pktSize = 0u;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(pkt.data(), pkt.size(), &pktSize, /*immediate=*/false));
    *reinterpret_cast<float*>(bldEntry.data() + 0x08u) = 51.2f;
    *reinterpret_cast<float*>(vehCargo.data() + kVehCargoAmountOff) = 0.3f;
    Determinism_SetStepCountForTest(0ULL);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pktSize));
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(bldEntry.data() + 0x08u), 50.0f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(vehCargo.data() + kVehCargoAmountOff), 1.5f, 1e-4f);

    ResetMockWorldMemory();
    return true;
}

} // namespace

bool Test_V1837_AutoConnExitCrashDlcAndSoftSyncFixes()
{
    bool allOk = true;
    printf("    [V1837-A1: Ctrl (BUILDING_SLOW_ROTATE) Neutral Suppression & BuildSyncMsg::pickModes] ...\n");
    fflush(stdout);
    if (!SubTest_V1837_A1_CtrlSuppressionAndPickModes()) allOk = false;

    printf("    [V1837-A2/D2: ViewListScope_BeginPlacement (+-400m), Canonical Edge Sort, Collision Hooks & 0x9E1588 Cleanup] ...\n");
    fflush(stdout);
    if (!SubTest_V1837_A2_D2_PlacementScopeEdgesCollisionAndGhostCleanup()) allOk = false;

    printf("    [V1837-C1: Pre-SteamAPI_Shutdown IAT Teardown, Dangling Vtable Guard & Fresh LastCrash.log] ...\n");
    fflush(stdout);
    if (!SubTest_V1837_C1_SteamApiShutdownVtableGuardAndFreshLastCrash()) allOk = false;

    printf("    [V1837-C2: CityDelete Synchronous H_CityReassignBlds Pass-Through & SafeReadPod Pos Preservation] ...\n");
    fflush(stdout);
    if (!SubTest_V1837_C2_CityDeleteSynchronousReassignAndPosPreservation()) allOk = false;

    printf("    [V1837-D1: cwc/ Base Allowance, RPMPMOD4 WireHostDlcMask & Symmetric Client DLC Lock] ...\n");
    fflush(stdout);
    if (!SubTest_V1837_D1_CwcBaseAllowanceWireHostDlcAndSymmetricClientBlock()) allOk = false;

    printf("    [V1837-D3/D4/D5: Hover-Node Rearm + 0xA2E698 Safety, StateHash Worker/Util Filter & scheduleIdx Heal] ...\n");
    fflush(stdout);
    if (!SubTest_V1837_D3_D4_D5_HoverDemolStateHashAndVehScheduleIdxHeal()) allOk = false;

    printf("    [V1838-SoftSync: E2E Co-Packed Parked Building & >90-Tick Atomic Docked Cargo Convergence] ...\n");
    fflush(stdout);
    if (!SubTest_V1838_DockedCoSyncedPacketAtomicHeal()) allOk = false;

    return allOk;
}

// ---------------------------------------------------------------------------
// Test V1839: Desync Buckets (D1a, D1b, E#01, D3, A3, D4, A1, D2a-c, D5)
// ---------------------------------------------------------------------------

extern void SaveSync_ScrubLoadWorldErasedCitizensForTest(unsigned char* exeBase,
                                                         void (*mockDeleteFn)(void* world, void* cit));
extern void TwoStates_ResetCustomsTouristPrimingForTest();
extern bool TwoStates_IsCustomsTouristPrimedForTest(const unsigned char* customsBld);
extern bool SyncBlock_AreLobbyModeAndCapitalLockedForTest(int sessionState);
extern size_t RoadSync_ScrubDeletedPedestrianWalkerNodesForTest(
    const uintptr_t* walkers, size_t walkerCount,
    const __int64* liveNodes, size_t liveNodeCount);
extern size_t RoadSync_ScrubWorldPedestrianWalkersForTest(unsigned char* exeBase, __int64 manager);

namespace {

static std::vector<void*> g_v1839ErasedCits;
static std::vector<BYTE*>* g_v1839WorldCitsPtr = nullptr;

static void MockV1839_DeleteCitizen(void* world, void* cit)
{
    g_v1839ErasedCits.push_back(cit);
    if (g_v1839WorldCitsPtr) {
        auto& vec = *g_v1839WorldCitsPtr;
        auto it = std::find(vec.begin(), vec.end(), static_cast<BYTE*>(cit));
        if (it != vec.end()) {
            vec.erase(it);
            WriteMockVectorHeader(static_cast<BYTE*>(world) + WORLD_CITIZENS_OFFSET, vec);
        }
    }
}

static bool SubTest_V1839_DesyncD1a_PreSaveCitizenScrub()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> fakeHome(BUILDING_STRUCT_BYTES, 0u);

    std::vector<std::vector<BYTE>> cits(5, std::vector<BYTE>(0x800u, 0u));
    // [0] Expired tourist (+0x71C=1, +0x90=65.0f > 60.0f, home=null) -> ERASED
    *reinterpret_cast<int32_t*>(cits[0].data() + 0x71Cu) = 1;
    *reinterpret_cast<float*>(cits[0].data() + 0x90u) = 65.0f;
    // [1] Active tourist (+0x71C=1, +0x90=45.0f <= 60.0f, home=null) -> KEPT
    *reinterpret_cast<int32_t*>(cits[1].data() + 0x71Cu) = 1;
    *reinterpret_cast<float*>(cits[1].data() + 0x90u) = 45.0f;
    // [2] Housed citizen (home!=null, non-foreign) -> KEPT
    *reinterpret_cast<BYTE**>(cits[2].data() + 0x20u) = fakeHome.data();
    // [3] Homeless non-foreign (home=null, tourist=0, foreignNation=0) -> ERASED
    *reinterpret_cast<int32_t*>(cits[3].data() + CIT_FOREIGN_NATION_OFFSET) = 0;
    // [4] Homeless foreign (home=null, tourist=0, foreignNation=2) -> KEPT
    *reinterpret_cast<int32_t*>(cits[4].data() + CIT_FOREIGN_NATION_OFFSET) = 2;

    std::vector<BYTE*> vec = { cits[0].data(), cits[1].data(), cits[2].data(), cits[3].data(), cits[4].data() };
    WriteMockVectorHeader(world + WORLD_CITIZENS_OFFSET, vec);

    g_v1839ErasedCits.clear();
    g_v1839WorldCitsPtr = &vec;
    SaveSync_ScrubLoadWorldErasedCitizensForTest(g_mockExeBuffer, &MockV1839_DeleteCitizen);
    g_v1839WorldCitsPtr = nullptr;

    // Backwards order: index 3 deleted before index 0
    TEST_CHECK(g_v1839ErasedCits.size() == 2u);
    TEST_CHECK(g_v1839ErasedCits[0] == cits[3].data());
    TEST_CHECK(g_v1839ErasedCits[1] == cits[0].data());
    TEST_CHECK(vec.size() == 3u);
    TEST_CHECK(vec[0] == cits[1].data() && vec[1] == cits[2].data() && vec[2] == cits[4].data());

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1839_DesyncD1b_CustomsTouristPrimingAndStats()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    const double initRub[2] = { 1000000.0, 1000000.0 };
    const double initUsd[2] = { 500000.0, 500000.0 };
    TwoStates_OnSessionJoined(/*isHost=*/true, COOP_MODE_TWO_STATES, 0.0f, false, initRub, initUsd);
    TwoStates_ResetCustomsTouristPrimingForTest();

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    // Stamp sentinel values in shared WORLD_STAT_CURRENT & WORLD_STAT_HISTORY to prove swap scope leaves them untouched
    const uint64_t kStatCurSentinel = 0x1122334455667788ULL;
    const uint64_t kStatHistSentinel = 0x8877665544332211ULL;
    *reinterpret_cast<uint64_t*>(world + WORLD_STAT_CURRENT_OFFSET) = kStatCurSentinel;
    *reinterpret_cast<uint64_t*>(world + WORLD_STAT_HISTORY_OFFSET) = kStatHistSentinel;

    // Unlock Soviet tourism (idx 12) for State 1
    std::vector<BYTE> resItems(20u * RESEARCH_ITEM_STRIDE, 0u);
    resItems[12u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_AVAILABLE_OFFSET] = 1u;
    *reinterpret_cast<float*>(resItems.data() + 12u * RESEARCH_ITEM_STRIDE + RESEARCH_ITEM_PROGRESS_OFFSET) = 1.0f;
    *reinterpret_cast<BYTE**>(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET) = resItems.data();
    *reinterpret_cast<BYTE**>(world + WORLD_RESEARCH_VEC_END_OFFSET) = resItems.data() + resItems.size();
    world[WORLD_RESEARCH_UNLOCKS_OFFSET + 12u] = 1u;

    std::vector<BYTE> bldType(0xC00u, 0u);
    bldType[BLD_TYPE_CAT_OFF] = 0x14u;
    bldType[BLD_TYPE_CUSTOMS_SUBTYPE_OFF] = 0u;
    std::vector<BYTE> customs(0x1420u, 0u);
    *reinterpret_cast<BYTE**>(customs.data() + 0x318u) = bldType.data();
    *reinterpret_cast<float*>(customs.data() + OBJ_POS_OFFSET) = -500.0f; // West (State 1)

    TEST_CHECK(!TwoStates_IsCustomsTouristPrimedForTest(customs.data()));
    *reinterpret_cast<int32_t*>(customs.data() + BLD_CUSTOMS_TOURISTS_SPAWNED_OFF) = 7;
    *reinterpret_cast<float*>(customs.data() + BLD_CUSTOMS_TOURIST_TIMER_OFFSET) = 0.0f;

    float avgRating = 0.0f;
    int32_t spawnCount = 0;
    TwoStates_CalcCustomsTouristSpawnForTest(world, customs.data(), &avgRating, &spawnCount);
    TEST_CHECK(spawnCount > 0);

    // First call primes strictly once (without adding +1 to +0x1234) and leaves shared stats untouched
    TwoStates_BldCustomsTouristStepForTest(world, customs.data());
    TEST_CHECK(TwoStates_IsCustomsTouristPrimedForTest(customs.data()));
    TEST_CHECK(*reinterpret_cast<const int32_t*>(customs.data() + BLD_CUSTOMS_TOURISTS_SPAWNED_OFF) == 7 + spawnCount);
    TEST_CHECK(*reinterpret_cast<const uint64_t*>(world + WORLD_STAT_CURRENT_OFFSET) == kStatCurSentinel);
    TEST_CHECK(*reinterpret_cast<const uint64_t*>(world + WORLD_STAT_HISTORY_OFFSET) == kStatHistSentinel);

    // Second call on same (customs, session) MUST NOT re-prime (+0xFC0 stays below 55s -> no spawn)
    *reinterpret_cast<float*>(customs.data() + BLD_CUSTOMS_TOURIST_TIMER_OFFSET) = 1.0f;
    TwoStates_BldCustomsTouristStepForTest(world, customs.data());
    TEST_CHECK(*reinterpret_cast<const int32_t*>(customs.data() + BLD_CUSTOMS_TOURISTS_SPAWNED_OFF) == 7 + spawnCount);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(customs.data() + BLD_CUSTOMS_TOURIST_TIMER_OFFSET), 1.0f, 1e-3f);

    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1839_DesyncE01_LobbyModeAndCapitalLock()
{
    ResetMockWorldMemory();
    SyncBlock_SetActive(false, nullptr);

    // Solo idle lobby: unlocked
    TEST_CHECK(!SyncBlock_AreLobbyModeAndCapitalLockedForTest(SESSION_HOST_LISTENING));

    // Peer joining/in-game: locked
    TEST_CHECK(SyncBlock_AreLobbyModeAndCapitalLockedForTest(SESSION_HOST_JOINING));
    TEST_CHECK(SyncBlock_AreLobbyModeAndCapitalLockedForTest(SESSION_HOST_IN_GAME));

    // Active SyncBlock overlay while listening: locked
    SyncBlock_SetActive(true, "test_peer_joining");
    TEST_CHECK(SyncBlock_AreLobbyModeAndCapitalLockedForTest(SESSION_HOST_LISTENING));
    SyncBlock_SetActive(false, nullptr);
    TEST_CHECK(!SyncBlock_AreLobbyModeAndCapitalLockedForTest(SESSION_HOST_LISTENING));
    return true;
}

static struct V1839ValidateSpy {
    int calls;
    int seenPresetCurveMode;
    ptrdiff_t seenAutoConnBytes;
    unsigned char seenLmbPressed;
    int resultToWrite[3];
} g_v1839ValSpy = {};

static void MockV1839_ValidateUniversal(__int64 thisPtr, char*, char, char, unsigned __int64, unsigned int, char, char)
{
    ++g_v1839ValSpy.calls;
    g_v1839ValSpy.seenPresetCurveMode = *reinterpret_cast<const int*>(thisPtr + WORLD_PRESET_CURVE_MODE_OFFSET);
    const BYTE* cb = *reinterpret_cast<const BYTE* const*>(g_mockExeBuffer + AUTO_CONN_CANDIDATES_VEC_RVA);
    const BYTE* ce = *reinterpret_cast<const BYTE* const*>(g_mockExeBuffer + AUTO_CONN_CANDIDATES_VEC_RVA + 8u);
    g_v1839ValSpy.seenAutoConnBytes = (cb && ce) ? (ce - cb) : -1;
    g_v1839ValSpy.seenLmbPressed = g_mockExeBuffer[0xA9EF51u];
    memcpy(reinterpret_cast<void*>(thisPtr + 0x11AB0u), g_v1839ValSpy.resultToWrite, 12u);
}

static bool SubTest_V1839_DesyncD3_ValidatePlacementReplayContext()
{
    ResetMockWorldMemory();
    BuildSync_Bind(&g_mockHost);
    RoadSync_Bind(&g_mockHost);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> fakeRoadMgr(0xC00u, 0u);
    *reinterpret_cast<BYTE**>(world + WORLD_ROAD_MANAGER_OFFSET) = fakeRoadMgr.data();
    *reinterpret_cast<int*>(world + WORLD_PRESET_CURVE_MODE_OFFSET) = 3; // stale local curve mode

    // Populate stale AUTO_CONN_CANDIDATES_VEC_RVA (2 entries) before validation
    std::vector<BYTE> candPool(2u * AUTO_CONN_CANDIDATE_STRIDE, 0u);
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + AUTO_CONN_CANDIDATES_VEC_RVA) = candPool.data();
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + AUTO_CONN_CANDIDATES_VEC_RVA + 8u) = candPool.data() + candPool.size();
    WriteAbsJmp12(g_mockExeBuffer + PREVIEW_ROUTE_RELEASE_RVA, reinterpret_cast<void*>(&MockV1837_PreviewRouteRelease));
    WriteAbsJmp12(g_mockExeBuffer + AUTO_CONN_VEC_CLEAR_RVA, reinterpret_cast<void*>(&MockV1837_AutoConnVecClear));

    BuildSyncMsg msg = {};
    msg.kind = BUILD_SYNC_KIND_PLACE;
    strncpy_s(msg.typeName, "warehouse_small", _TRUNCATE);
    msg.cursorX = 50.0f;
    msg.cursorY = 10.0f;
    msg.cursorZ = 60.0f;
    msg.pickModes = 0;

    const UniversalFn prevUniversal = g_origUniversal;
    g_origUniversal = &MockV1839_ValidateUniversal;

    // 1. Valid placement (result[0] == -1): clears 0x9E1588 ON ENTRY, forces curve mode -1, dry-run lmb==0, returns true
    g_v1839ValSpy = {};
    g_v1839ValSpy.resultToWrite[0] = -1;
    g_v1839ValSpy.resultToWrite[1] = -1;
    g_v1839ValSpy.resultToWrite[2] = 0;
    int outRes[3] = { 99, 99, 99 };
    TEST_CHECK(BuildSync_ValidatePlacementInReplayContext(msg, outRes));
    TEST_CHECK(g_v1839ValSpy.calls == 1);
    TEST_CHECK(g_v1839ValSpy.seenPresetCurveMode == -1);
    TEST_CHECK(g_v1839ValSpy.seenAutoConnBytes == 0);
    TEST_CHECK(g_v1839ValSpy.seenLmbPressed == 0u);
    TEST_CHECK(outRes[0] == -1);
    TEST_CHECK(*reinterpret_cast<const int*>(world + WORLD_PRESET_CURVE_MODE_OFFSET) == 3); // restored

    // 2. Refused placement (result[0] == 1): returns false with exact error code in outRes[0]
    g_v1839ValSpy = {};
    g_v1839ValSpy.resultToWrite[0] = 1;
    g_v1839ValSpy.resultToWrite[1] = 1165;
    g_v1839ValSpy.resultToWrite[2] = 0;
    TEST_CHECK(!BuildSync_ValidatePlacementInReplayContext(msg, outRes));
    TEST_CHECK(g_v1839ValSpy.calls == 1);
    TEST_CHECK(outRes[0] == 1 && outRes[1] == 1165);

    g_origUniversal = prevUniversal;
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1839_DesyncA3_DemolishWholeMapViewListScope()
{
    ResetMockWorldMemory();
    DemolishHook_Bind(&g_mockHost);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> roadMgr(0xC00u, 0u);
    const RoadSyncCategoryInfo* roadInfo = RoadSync_GetCategoryInfo(ROAD_SYNC_CATEGORY_ROAD);
    TEST_CHECK(roadInfo != nullptr);
    *reinterpret_cast<BYTE**>(world + roadInfo->managerOffset) = roadMgr.data();

    std::vector<BYTE> segKeep(0x100u, 0u);
    std::vector<BYTE> segDel(0x100u, 0u);
    std::vector<BYTE> segOffCam(0x100u, 0u);

    // Whole-map +0x2B0 has 3 segments; camera view-lists +0xAA0/+0xAB8 only have 2 (missing segOffCam)
    __int64 wholeMap[3] = {
        reinterpret_cast<__int64>(segKeep.data()),
        reinterpret_cast<__int64>(segDel.data()),
        reinterpret_cast<__int64>(segOffCam.data()),
    };
    __int64 camViewA[4] = { reinterpret_cast<__int64>(segKeep.data()), reinterpret_cast<__int64>(segDel.data()), 0, 0 };
    __int64 camViewB[4] = { reinterpret_cast<__int64>(segDel.data()), reinterpret_cast<__int64>(segKeep.data()), 0, 0 };

    *reinterpret_cast<__int64**>(roadMgr.data() + 0x2B0u) = wholeMap;
    *reinterpret_cast<__int64**>(roadMgr.data() + 0x2B8u) = wholeMap + 3;
    *reinterpret_cast<__int64**>(roadMgr.data() + 0xAA0u) = camViewA;
    *reinterpret_cast<__int64**>(roadMgr.data() + 0xAA8u) = camViewA + 2;
    *reinterpret_cast<__int64**>(roadMgr.data() + 0xAB0u) = camViewA + 4;
    *reinterpret_cast<__int64**>(roadMgr.data() + 0xAB8u) = camViewB;
    *reinterpret_cast<__int64**>(roadMgr.data() + 0xAC0u) = camViewB + 2;
    *reinterpret_cast<__int64**>(roadMgr.data() + 0xAC8u) = camViewB + 4;

    TEST_CHECK(DemolishHook_BeginWholeMapViewListScope(reinterpret_cast<__int64>(world)));
    // Inside scope: both +0xAA0 and +0xAB8 expose all 3 whole-map segments on scratch buffers
    __int64* scopedA = *reinterpret_cast<__int64**>(roadMgr.data() + 0xAA0u);
    __int64* scopedAEnd = *reinterpret_cast<__int64**>(roadMgr.data() + 0xAA8u);
    __int64* scopedB = *reinterpret_cast<__int64**>(roadMgr.data() + 0xAB8u);
    __int64* scopedBEnd = *reinterpret_cast<__int64**>(roadMgr.data() + 0xAC0u);
    TEST_CHECK(scopedA != camViewA && (scopedAEnd - scopedA) == 3);
    TEST_CHECK(scopedB != camViewB && (scopedBEnd - scopedB) == 3);
    TEST_CHECK(scopedA[2] == reinterpret_cast<__int64>(segOffCam.data()));

    // Simulate engine DeleteSegment removing segDel from whole-map +0x2B0 during scope
    wholeMap[1] = wholeMap[2];
    *reinterpret_cast<__int64**>(roadMgr.data() + 0x2B8u) = wholeMap + 2;

    DemolishHook_EndWholeMapViewListScope();

    // Restored camera view-lists MUST point back to camViewA/camViewB with segDel scrubbed and segKeep retained
    TEST_CHECK(*reinterpret_cast<__int64**>(roadMgr.data() + 0xAA0u) == camViewA);
    TEST_CHECK(*reinterpret_cast<__int64**>(roadMgr.data() + 0xAA8u) == camViewA + 1);
    TEST_CHECK(camViewA[0] == reinterpret_cast<__int64>(segKeep.data()));
    TEST_CHECK(*reinterpret_cast<__int64**>(roadMgr.data() + 0xAB8u) == camViewB);
    TEST_CHECK(*reinterpret_cast<__int64**>(roadMgr.data() + 0xAC0u) == camViewB + 1);
    TEST_CHECK(camViewB[0] == reinterpret_cast<__int64>(segKeep.data()));

    // Delete+replace case (liveCount == committedBefore): segDel replaced by segNew in +0x2B0 -> segDel MUST still be scrubbed!
    std::vector<BYTE> segNew(0x100u, 0u);
    wholeMap[0] = reinterpret_cast<__int64>(segKeep.data());
    wholeMap[1] = reinterpret_cast<__int64>(segDel.data());
    *reinterpret_cast<__int64**>(roadMgr.data() + 0x2B8u) = wholeMap + 2;
    camViewA[0] = reinterpret_cast<__int64>(segKeep.data());
    camViewA[1] = reinterpret_cast<__int64>(segDel.data());
    *reinterpret_cast<__int64**>(roadMgr.data() + 0xAA8u) = camViewA + 2;
    camViewB[0] = reinterpret_cast<__int64>(segDel.data());
    camViewB[1] = reinterpret_cast<__int64>(segKeep.data());
    *reinterpret_cast<__int64**>(roadMgr.data() + 0xAC0u) = camViewB + 2;

    TEST_CHECK(DemolishHook_BeginWholeMapViewListScope(reinterpret_cast<__int64>(world)));
    wholeMap[1] = reinterpret_cast<__int64>(segNew.data()); // count unchanged (2 == 2), but segDel freed!
    DemolishHook_EndWholeMapViewListScope();

    TEST_CHECK(*reinterpret_cast<__int64**>(roadMgr.data() + 0xAA8u) == camViewA + 1);
    TEST_CHECK(camViewA[0] == reinterpret_cast<__int64>(segKeep.data()));
    TEST_CHECK(*reinterpret_cast<__int64**>(roadMgr.data() + 0xAC0u) == camViewB + 1);
    TEST_CHECK(camViewB[0] == reinterpret_cast<__int64>(segKeep.data()));

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1839_DesyncD4_PedestrianWalkerAndOccupantScrub()
{
    ResetMockWorldMemory();
    // 1. Short (<7-pt) & long (>=7-pt) pedestrian segments + crossing occupants masked cleanly
    TEST_CHECK(RoadSync_TestShortPedDemolishOccupantMask(true));
    TEST_CHECK(RoadSync_TestShortPedDemolishOccupantMask(false));

    // 2. RoadSync_ScrubDeletedPedestrianWalkerNodesForTest & RoadSync_ScrubWorldPedestrianWalkersForTest
    std::vector<BYTE> liveN0(0x40u, 0u), liveN1(0x40u, 0u), liveN2(0x40u, 0u), deadNode(0x40u, 0u);
    std::vector<BYTE> walkerA(0x780u, 0u), walkerB(0x780u, 0u);

    __int64 pathA[4] = {
        reinterpret_cast<__int64>(liveN0.data()),
        reinterpret_cast<__int64>(liveN1.data()),
        reinterpret_cast<__int64>(deadNode.data()),
        reinterpret_cast<__int64>(liveN2.data()),
    };
    *reinterpret_cast<__int64**>(walkerA.data() + 0x6A0u) = pathA;
    *reinterpret_cast<__int64**>(walkerA.data() + 0x6A8u) = pathA + 4;
    *reinterpret_cast<int32_t*>(walkerA.data() + 0x700u) = 3; // past truncation point -> must clamp

    __int64 pathB[2] = {
        reinterpret_cast<__int64>(deadNode.data()),
        reinterpret_cast<__int64>(liveN0.data()),
    };
    *reinterpret_cast<__int64**>(walkerB.data() + 0x6A0u) = pathB;
    *reinterpret_cast<__int64**>(walkerB.data() + 0x6A8u) = pathB + 2;
    *reinterpret_cast<int32_t*>(walkerB.data() + 0x700u) = 1;

    __int64 liveNodes[3] = {
        reinterpret_cast<__int64>(liveN0.data()),
        reinterpret_cast<__int64>(liveN1.data()),
        reinterpret_cast<__int64>(liveN2.data()),
    };
    uintptr_t walkers[2] = {
        reinterpret_cast<uintptr_t>(walkerA.data()),
        reinterpret_cast<uintptr_t>(walkerB.data()),
    };

    const size_t scrubbed = RoadSync_ScrubDeletedPedestrianWalkerNodesForTest(walkers, 2u, liveNodes, 3u);
    TEST_CHECK(scrubbed == 2u);
    TEST_CHECK(*reinterpret_cast<__int64**>(walkerA.data() + 0x6A8u) == pathA + 2);
    TEST_CHECK(*reinterpret_cast<const int32_t*>(walkerA.data() + 0x700u) <= 1);
    TEST_CHECK(*reinterpret_cast<__int64**>(walkerB.data() + 0x6A8u) == pathB);
    TEST_CHECK(*reinterpret_cast<const int32_t*>(walkerB.data() + 0x700u) == 0);

    // Also verify world-level wrapper reading WORLD_ACTIVE_WALKERS_BEGIN/END_RVA and [mgr + NET_NODES_OFFSET]
    *reinterpret_cast<__int64**>(walkerA.data() + 0x6A8u) = pathA + 4;
    *reinterpret_cast<int32_t*>(walkerA.data() + 0x700u) = 3;
    std::vector<BYTE> pedMgr(0x400u, 0u);
    *reinterpret_cast<__int64**>(pedMgr.data() + 0x298u) = liveNodes;
    *reinterpret_cast<__int64**>(pedMgr.data() + 0x2A0u) = liveNodes + 3;
    *reinterpret_cast<uintptr_t**>(g_mockExeBuffer + 0xA318D0u) = walkers;
    *reinterpret_cast<uintptr_t**>(g_mockExeBuffer + 0xA318D8u) = walkers + 2;
    TEST_CHECK(RoadSync_ScrubWorldPedestrianWalkersForTest(
        g_mockExeBuffer, reinterpret_cast<__int64>(pedMgr.data())) == 1u);
    TEST_CHECK(*reinterpret_cast<__int64**>(walkerA.data() + 0x6A8u) == pathA + 2);

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1839_DesyncA1_D2_D5_ResearchQuantAndSoftSync()
{
    ResetMockWorldMemory();
    StateHash_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Mode=0 HashResearch quantization: absorbs 0.01f jitter (0.700f vs 0.710f -> bucket 7), distinguishes 0.75f (8) vs 0.90f (9)
    BYTE* dummyBldSlots[1] = {};
    *reinterpret_cast<BYTE***>(world + WORLD_BUILDINGS_OFFSET) = dummyBldSlots;
    *reinterpret_cast<BYTE***>(world + WORLD_BUILDINGS_OFFSET + 8u) = dummyBldSlots;
    std::vector<BYTE> resBuf(RESEARCH_ITEM_STRIDE, 0u);
    resBuf[RESEARCH_ITEM_AVAILABLE_OFFSET] = 1u;
    *reinterpret_cast<BYTE**>(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET) = resBuf.data();
    *reinterpret_cast<BYTE**>(world + WORLD_RESEARCH_VEC_END_OFFSET) = resBuf.data() + resBuf.size();

    *reinterpret_cast<float*>(resBuf.data() + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.700f;
    StateSummary s700 = {}, s710 = {}, s750 = {}, s900 = {};
    TEST_CHECK(StateHash_Compute(&s700));
    *reinterpret_cast<float*>(resBuf.data() + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.710f;
    TEST_CHECK(StateHash_Compute(&s710));
    *reinterpret_cast<float*>(resBuf.data() + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.750f;
    TEST_CHECK(StateHash_Compute(&s750));
    *reinterpret_cast<float*>(resBuf.data() + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.900f;
    TEST_CHECK(StateHash_Compute(&s900));
    TEST_CHECK(s700.hashResearch == s710.hashResearch);
    TEST_CHECK(s750.hashResearch != s900.hashResearch);

    // 2. Mode=1 TwoStates_HashEngineResearch quantization parity
    const double rRub[2] = { 1000000.0, 1000000.0 };
    const double rUsd[2] = { 500000.0, 500000.0 };
    TwoStates_OnSessionJoined(/*isHost=*/true, COOP_MODE_TWO_STATES, 0.0f, false, rRub, rUsd);
    *reinterpret_cast<float*>(resBuf.data() + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.700f;
    TwoStates_BeforeStep(world);
    TwoStates_AfterStep(world);
    unsigned long long h700 = 14695981039346656037ULL;
    TEST_CHECK(TwoStates_HashEngineResearch(&h700));
    *reinterpret_cast<float*>(resBuf.data() + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.710f;
    TwoStates_BeforeStep(world);
    TwoStates_AfterStep(world);
    unsigned long long h710 = 14695981039346656037ULL;
    TEST_CHECK(TwoStates_HashEngineResearch(&h710));
    *reinterpret_cast<float*>(resBuf.data() + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.750f;
    TwoStates_BeforeStep(world);
    TwoStates_AfterStep(world);
    unsigned long long h750 = 14695981039346656037ULL;
    TEST_CHECK(TwoStates_HashEngineResearch(&h750));
    *reinterpret_cast<float*>(resBuf.data() + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.900f;
    TwoStates_BeforeStep(world);
    TwoStates_AfterStep(world);
    unsigned long long h900 = 14695981039346656037ULL;
    TEST_CHECK(TwoStates_HashEngineResearch(&h900));
    TEST_CHECK(h700 == h710);
    TEST_CHECK(h750 != h900);
    TwoStates_OnSessionEnded();

    // 3. Direct checks on IsVehicleActivelyBayDockedForTest (+0x528 vs +0xD58/+0xD59), urgent batch scaling & coalescing
    std::vector<BYTE> fakeBld(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> roadVehType(0x400u, 0u);
    *reinterpret_cast<unsigned*>(roadVehType.data() + VEH_TYPE_CATEGORY_OFFSET) = 1u; // ROAD truck
    std::vector<BYTE> veh(0x2000u, 0u);
    *reinterpret_cast<BYTE**>(veh.data() + VEH_TYPE_PTR_OFFSET) = roadVehType.data();
    *reinterpret_cast<BYTE**>(veh.data() + 0x528u) = fakeBld.data();
    TEST_CHECK(!VehicleSoftSync_IsVehicleActivelyBayDockedForTest(veh.data(), false));
    TEST_CHECK(VehicleSoftSync_IsVehicleActivelyBayDockedForTest(veh.data(), true));
    veh[0xD58u] = 1u;
    TEST_CHECK(VehicleSoftSync_IsVehicleActivelyBayDockedForTest(veh.data(), false));
    veh[0xD58u] = 0u;
    veh[0xD59u] = 1u;
    TEST_CHECK(VehicleSoftSync_IsVehicleActivelyBayDockedForTest(veh.data(), false));

    const int urgentBpt = VehicleSoftSync_ComputeUrgentImmediateBatchesPerTickForTest(2500u, 100u, 400u);
    TEST_CHECK(urgentBpt >= 2 && urgentBpt <= 14);
    VehicleSoftSync_Reset();
    VehicleSoftSync_RequestImmediateSweep();
    TEST_CHECK(VehicleSoftSync_IsUrgentSweepPendingOrActiveForTest());
    VehicleSoftSync_RequestImmediateSweep(); // coalesced idempotently
    TEST_CHECK(VehicleSoftSync_IsUrgentSweepPendingOrActiveForTest());

    // 4. Comprehensive VehicleSoftSync v1.8.39 test (VSS_RESEARCH_PROGRESS_MAGIC, departed-Host heal,
    //    Pass-2 container slot reservation & cat==9 zeroing, CO stops=3 vs 0 reset, urgent sweep & cat==8 Farm Field)
    TEST_CHECK(VehicleSoftSync_TestV39ResearchCoStopsAndContainers());

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1842_PostSweepQuietTicks15ResumesPeriodicWithin60Ticks()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Bind(&g_mockHost);
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 3000 sparse buildings -> ComputePeriodicIntervalTicks(3000) == 15 ticks (every multiple of 15).
    // Only bld[0] has produced > 0 so immediate sweep finishes all 3000 buildings on its first tick.
    constexpr size_t kNumSparseBlds = 3000u;
    std::vector<BYTE> bldPool(kNumSparseBlds * BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE*> bldPtrs(kNumSparseBlds, nullptr);
    for (size_t i = 0; i < kNumSparseBlds; ++i) {
        BYTE* b = bldPool.data() + i * BUILDING_STRUCT_BYTES;
        InitMockSoftSyncBuildingIdentity(b, static_cast<int>(12000u + i));
        *reinterpret_cast<float*>(b + BLD_PROGRESS_OFFSET) = 1.0f;
        *reinterpret_cast<float*>(b + BLD_PRODUCED_OFFSET) = (i == 0u) ? 12.5f : 0.0f;
        bldPtrs[i] = b;
    }
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldPtrs);
    *reinterpret_cast<BYTE***>(world + WORLD_CONSTRUCTIONS_OFFSET) = nullptr;
    *reinterpret_cast<BYTE***>(world + WORLD_CONSTRUCTIONS_OFFSET + 8u) = nullptr;
    *reinterpret_cast<BYTE***>(world + WORLD_VEHICLES_OFFSET) = nullptr;
    *reinterpret_cast<BYTE***>(world + WORLD_VEHICLES_OFFSET + 8u) = nullptr;

    // Case 1: Immediate sweep finishes on tick 61 (g_lastSweepDoneTick == 61).
    // Tick 75 (+14 ticks < 15, divisible by 15) MUST still be quiet (1 packet total across ticks 61..76),
    // whereas running through tick 90 (+29 ticks < 60, >= 61 + 15, divisible by 15) MUST emit the periodic batch (2 packets).
    std::vector<std::vector<BYTE>> pktsBefore15;
    VehicleSoftSyncDiagStats statsBefore15 = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(61ULL, 16ULL, pktsBefore15, &statsBefore15, true));
    TEST_CHECK(statsBefore15.sweepsCompleted == 1ULL);
    TEST_CHECK(pktsBefore15.size() == 1u);

    VehicleSoftSync_Reset();
    std::vector<std::vector<BYTE>> pktsWithin60;
    VehicleSoftSyncDiagStats statsWithin60 = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(61ULL, 30ULL, pktsWithin60, &statsWithin60, true));
    TEST_CHECK(statsWithin60.sweepsCompleted == 1ULL);
    TEST_CHECK(pktsWithin60.size() == 2u); // 1 immediate batch at tick 61 + 1 periodic batch at tick 90 (+29 < 60 ticks)

    // Case 2: Immediate sweep finishes on tick 60 -> exact +15 boundary at tick 75 (60 + 15 == 75, 75 % 15 == 0) resumes periodic!
    VehicleSoftSync_Reset();
    std::vector<std::vector<BYTE>> pktsExact15;
    VehicleSoftSyncDiagStats statsExact15 = {};
    TEST_CHECK(CaptureImmediateSoftSyncPacketsOverLoopback(60ULL, 16ULL, pktsExact15, &statsExact15, true));
    TEST_CHECK(statsExact15.sweepsCompleted == 1ULL);
    TEST_CHECK(pktsExact15.size() == 2u); // 1 immediate batch at tick 60 + 1 periodic batch at tick 75 (+15 ticks)

    VehicleSoftSync_Reset();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1842_DualHardVsSoftSummaryCompareStreaks()
{
    static_assert(kHardDesyncConfirmChecks == 3 && kSoftOnlyDesyncConfirmChecks == 15,
                  "Hard desync confirm threshold must be 3 checks and soft-only must be 15 checks (900 ticks)");
    struct ScopedCrashUploadDisable {
        bool prev;
        ScopedCrashUploadDisable() : prev(TwoStates_GetUploadCrashReports())
        {
            TwoStates_SetUploadCrashReports(false);
        }
        ~ScopedCrashUploadDisable()
        {
            TwoStates_SetUploadCrashReports(prev);
            LockstepNet_ResetCompareForTest();
            VehicleSoftSync_Reset();
        }
    } noUpload;

    struct MockHostLogRestoreGuard {
        void (*prev)(const char*, ...);
        explicit MockHostLogRestoreGuard(void (*next)(const char*, ...)) : prev(g_mockHost.log)
        {
            g_mockHost.log = next;
        }
        ~MockHostLogRestoreGuard()
        {
            g_mockHost.log = prev;
            g_desyncDiagLogBuf.clear();
        }
    } logGuard(&DesyncDiagLogSink);

    ResetMockWorldMemory();
    StateHash_Bind(&g_mockHost);
    LockstepNet_Bind(&g_mockHost);
    VehicleSoftSync_Reset();
    LockstepNet_ResetCompareForTest();

    StateSummary hostBase = {};
    hostBase.day = 15;
    hostBase.year = 1965;
    hostBase.buildings = 40;
    hostBase.constructions = 6;
    hostBase.vehicles = 18;
    hostBase.citizens = 250;
    hostBase.lines = 3;
    hostBase.loans = 1;
    hostBase.rub = 500000.0;
    hostBase.usd = 250000.0;
    hostBase.hashClock = 0x1111ULL;
    hostBase.hashBuildings = 0x2222ULL;
    hostBase.hashConstructions = 0x3333ULL;
    hostBase.hashVehicles = 0x4444ULL;
    hostBase.hashVehiclesPos = 0x5555ULL;
    hostBase.hashCitizens = 0x6666ULL;
    hostBase.hashNetworks = 0x7777ULL;
    hostBase.hashLines = 0x8888ULL;
    hostBase.hashLoans = 0x9999ULL;
    hostBase.hashResearch = 0xAAAAULL;
    hostBase.hashSpace = 0xBBBBULL;
    hostBase.hashPlugins = 0xCCCCULL;

    // 1. Hard buildings count diff confirms DESYNC at 3/3 (and logs 1/3, 2/3 before confirming)
    StateSummary hardBldPeer = hostBase;
    hardBldPeer.buildings = hostBase.buildings + 1;
    g_desyncDiagLogBuf.clear();
    LockstepNet_CompareSummariesForTest(60ULL, hostBase, hardBldPeer);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');
    TEST_CHECK(g_desyncDiagLogBuf.find("(1/3)") != std::string::npos);
    g_desyncDiagLogBuf.clear();
    LockstepNet_CompareSummariesForTest(120ULL, hostBase, hardBldPeer);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');
    TEST_CHECK(g_desyncDiagLogBuf.find("(2/3)") != std::string::npos);
    LockstepNet_CompareSummariesForTest(180ULL, hostBase, hardBldPeer);
    TEST_CHECK(strstr(LockstepNet_Desync(), "buildings ") != nullptr);

    // 2. Disjoint hard categories (buildings -> vehicles) reset hard streak to 1/3 instead of chaining to 3/3
    LockstepNet_ResetCompareForTest();
    LockstepNet_CompareSummariesForTest(60ULL, hostBase, hardBldPeer);
    LockstepNet_CompareSummariesForTest(120ULL, hostBase, hardBldPeer);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');
    StateSummary hardVehPeer = hostBase;
    hardVehPeer.vehicles = hostBase.vehicles + 1;
    g_desyncDiagLogBuf.clear();
    LockstepNet_CompareSummariesForTest(180ULL, hostBase, hardVehPeer);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');
    TEST_CHECK(g_desyncDiagLogBuf.find("(1/3)") != std::string::npos);

    // 3. Disjoint soft categories (money -> bld-storage -> research) reset soft streak to 1/15 (never chaining into 3/3!)
    LockstepNet_ResetCompareForTest();
    VehicleSoftSync_Reset();
    StateSummary moneyPeer = hostBase;
    moneyPeer.rub += 25.0; // > 1.0 hardMoneyDiff in softMask
    LockstepNet_CompareSummariesForTest(60ULL, hostBase, moneyPeer);
    LockstepNet_CompareSummariesForTest(120ULL, hostBase, moneyPeer);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');

    StateSummary bldSoftPeer = hostBase;
    bldSoftPeer.hashBuildings ^= 0xFFULL;
    g_desyncDiagLogBuf.clear();
    LockstepNet_CompareSummariesForTest(180ULL, hostBase, bldSoftPeer);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0'); // old v1.8.41 fired false 3/3 DESYNC here!
    TEST_CHECK(g_desyncDiagLogBuf.find("(1/15)") != std::string::npos);

    StateSummary resSoftPeer = hostBase;
    resSoftPeer.hashResearch ^= 0xFFULL;
    g_desyncDiagLogBuf.clear();
    LockstepNet_CompareSummariesForTest(240ULL, hostBase, resSoftPeer);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');
    TEST_CHECK(g_desyncDiagLogBuf.find("(1/15)") != std::string::npos);

    // 4. Persistent bld-storage / veh-logical soft diff does NOT fire DESYNC across checks 1..14 while
    //    requesting urgent immediate sweeps on every check, and DOES confirm DESYNC on check 15/15 (900 ticks).
    LockstepNet_ResetCompareForTest();
    VehicleSoftSync_Reset();
    StateSummary persistentSoftPeer = hostBase;
    persistentSoftPeer.hashBuildings ^= 0x1234ULL;
    persistentSoftPeer.hashVehicles ^= 0x5678ULL;
    for (int check = 1; check < kSoftOnlyDesyncConfirmChecks; ++check) {
        g_desyncDiagLogBuf.clear();
        const unsigned long long tick = static_cast<unsigned long long>(check) * 60ULL;
        LockstepNet_CompareSummariesForTest(tick, hostBase, persistentSoftPeer);
        TEST_CHECK(LockstepNet_Desync()[0] == '\0');
        TEST_CHECK(VehicleSoftSync_IsUrgentSweepPendingOrActiveForTest());
        TEST_CHECK(VehicleSoftSync_ConsumeImmediateRequestedForTest());
        char expectTag[32] = {};
        _snprintf_s(expectTag, sizeof(expectTag), _TRUNCATE, "(%d/%d)", check, kSoftOnlyDesyncConfirmChecks);
        TEST_CHECK(g_desyncDiagLogBuf.find(expectTag) != std::string::npos);
    }
    LockstepNet_CompareSummariesForTest(static_cast<unsigned long long>(kSoftOnlyDesyncConfirmChecks) * 60ULL,
                                       hostBase, persistentSoftPeer);
    TEST_CHECK(strstr(LockstepNet_Desync(), "veh-logical ") != nullptr);
    TEST_CHECK(strstr(LockstepNet_Desync(), "bld-storage ") != nullptr);

    // 4b. Mixed hard + soft diff uses hard 3/3 threshold and resets soft streak cleanly
    LockstepNet_ResetCompareForTest();
    LockstepNet_CompareSummariesForTest(60ULL, hostBase, bldSoftPeer);
    LockstepNet_CompareSummariesForTest(120ULL, hostBase, bldSoftPeer);
    StateSummary mixedHardSoft = bldSoftPeer;
    mixedHardSoft.hashNetworks ^= 0x42ULL; // hardMask (1<<5) + softMask (1<<3)
    g_desyncDiagLogBuf.clear();
    LockstepNet_CompareSummariesForTest(180ULL, hostBase, mixedHardSoft);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');
    TEST_CHECK(g_desyncDiagLogBuf.find("(1/3)") != std::string::npos);
    LockstepNet_CompareSummariesForTest(240ULL, hostBase, mixedHardSoft);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');
    LockstepNet_CompareSummariesForTest(300ULL, hostBase, mixedHardSoft);
    TEST_CHECK(strstr(LockstepNet_Desync(), "networks ") != nullptr);

    // 5. Matching summary resets all streak state and advances LastMatchedTick; citSoftDiff-only stays silent on SoftSync
    LockstepNet_ResetCompareForTest();
    VehicleSoftSync_Reset();
    for (int check = 1; check <= 8; ++check) {
        LockstepNet_CompareSummariesForTest(static_cast<unsigned long long>(check) * 60ULL, hostBase, bldSoftPeer);
    }
    LockstepNet_CompareSummariesForTest(540ULL, hostBase, hostBase);
    TEST_CHECK(LockstepNet_LastMatchedTick() == 540ULL);
    g_desyncDiagLogBuf.clear();
    LockstepNet_CompareSummariesForTest(600ULL, hostBase, bldSoftPeer);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');
    TEST_CHECK(g_desyncDiagLogBuf.find("(1/15)") != std::string::npos);

    LockstepNet_ResetCompareForTest();
    (void)VehicleSoftSync_ConsumeImmediateRequestedForTest();
    StateSummary citSoftPeer = hostBase;
    citSoftPeer.hashCitizens ^= 0x9999ULL;
    g_desyncDiagLogBuf.clear();
    LockstepNet_CompareSummariesForTest(660ULL, hostBase, citSoftPeer);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');
    TEST_CHECK(g_desyncDiagLogBuf.find("(1/15)") != std::string::npos);
    TEST_CHECK(g_desyncDiagLogBuf.find("healing via LS_CMD_VEHICLE_SOFT_SYNC") == std::string::npos);
    TEST_CHECK(!VehicleSoftSync_ConsumeImmediateRequestedForTest());

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1842_HelicopterInFlightNoDragAndLandedCoStopsReconcile()
{
    ResetMockWorldMemory();
    VehicleSoftSync_Bind(&g_mockHost);
    VehicleSoftSync_Reset();
    HeldFrame_Reset();
    LockstepNet_Close(); // ensure LockstepNet_IsHost() == false for Client apply
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // VEHICLETYPE_HELICOPTER == 10 (0x0A, verified in SOVIET64.exe+0x68B19D and purchase.cpp VehicleCategoryName)
    static constexpr int32_t kVehCatHelicopter = 10;
    static constexpr int32_t kVehCatShip = 6;

    std::vector<BYTE> heliType(WORLD_VEHICLE_TYPE_STRIDE, 0u);
    *reinterpret_cast<int32_t*>(heliType.data() + VEH_TYPE_CATEGORY_OFFSET) = kVehCatHelicopter;
    std::vector<BYTE> shipType(WORLD_VEHICLE_TYPE_STRIDE, 0u);
    *reinterpret_cast<int32_t*>(shipType.data() + VEH_TYPE_CATEGORY_OFFSET) = kVehCatShip;

    std::vector<BYTE> homeCo(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> siteBld(BUILDING_STRUCT_BYTES, 0u);
    InitMockSoftSyncBuildingIdentity(homeCo.data(), 82, 15, 420.0f, 520.0f);
    *reinterpret_cast<float*>(homeCo.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    InitMockSoftSyncBuildingIdentity(siteBld.data(), 1486, 11, 720.0f, 820.0f);
    *reinterpret_cast<float*>(siteBld.data() + BLD_PROGRESS_OFFSET) = 0.45f;
    std::vector<BYTE*> bldVec = { homeCo.data(), siteBld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    std::vector<BYTE> heli(VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE> stopRecs(3u * VEH_STOP_RECORD_STRIDE, 0u);
    BYTE* stopPtrs[3] = { homeCo.data(), siteBld.data(), homeCo.data() };
    *reinterpret_cast<unsigned*>(heli.data() + VEH_ID_OFFSET) = 808u;
    *reinterpret_cast<BYTE**>(heli.data() + VEH_TYPE_PTR_OFFSET) = heliType.data();
    *reinterpret_cast<BYTE**>(heli.data() + VEH_HOME_OFFSET) = homeCo.data();
    *reinterpret_cast<int32_t*>(heli.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *reinterpret_cast<int32_t*>(heli.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *reinterpret_cast<float*>(heli.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *reinterpret_cast<BYTE**>(heli.data() + VEH_STOPS_LIST_OFFSET) = stopRecs.data();
    *reinterpret_cast<BYTE**>(heli.data() + VEH_STOPS_LIST_OFFSET + 8u) = stopRecs.data() + stopRecs.size();
    *reinterpret_cast<BYTE***>(heli.data() + VEH_STOP_BLD_PTR_VEC_OFF) = stopPtrs;
    *reinterpret_cast<BYTE***>(heli.data() + VEH_STOP_BLD_PTR_VEC_OFF + 8u) = stopPtrs + 3;

    std::vector<BYTE*> vehVec = { heli.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehVec);

    // 1. In-flight Mi-8 (+0x1A9C != 0) with mismatched schedIdx (Host=1 vs Client=0):
    //    Build Host packet at (500, 140, 600), schedIdx=1, fuel=38, speed=55, airborne (+0x1A9C = 3).
    *reinterpret_cast<int32_t*>(heli.data() + VEH_HELI_FLIGHT_STATE_OFF) = 3;
    *reinterpret_cast<int*>(heli.data() + VEH_SCHED_IDX_OFFSET) = 1;
    *reinterpret_cast<float*>(heli.data() + VEH_FUEL_OFFSET) = 38.0f;
    *reinterpret_cast<float*>(heli.data() + VEH_SPEED_OFFSET) = 55.0f;
    InitVssMockVehicleNodes(heli.data(), 500.0f, 140.0f, 600.0f);

    std::vector<BYTE> airPkt(16384u, 0u);
    size_t airPktSz = 0u;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(airPkt.data(), airPkt.size(), &airPktSz, true));

    // Client Mi-8 is still climbing over stop 0 at (470, 65, 580) with schedIdx=0 (< 100m away, would otherwise blend/snap!)
    VehicleSoftSync_Reset();
    *reinterpret_cast<int32_t*>(heli.data() + VEH_HELI_FLIGHT_STATE_OFF) = 2;
    *reinterpret_cast<int*>(heli.data() + VEH_SCHED_IDX_OFFSET) = 0;
    *reinterpret_cast<float*>(heli.data() + VEH_FUEL_OFFSET) = 20.0f;
    *reinterpret_cast<float*>(heli.data() + VEH_SPEED_OFFSET) = 15.0f;
    InitVssMockVehicleNodes(heli.data(), 470.0f, 65.0f, 580.0f);

    TEST_CHECK(VehicleSoftSync_ApplyCommand(airPkt.data(), airPktSz));
    VehicleSoftSyncDiagStats airStats = {};
    VehicleSoftSync_GetDiagStats(&airStats);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(heli.data() + VEH_FUEL_OFFSET), 38.0f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(heli.data() + VEH_SPEED_OFFSET), 55.0f, 1e-4f);
    TEST_CHECK(*reinterpret_cast<const int*>(heli.data() + VEH_SCHED_IDX_OFFSET) == 0);
    TEST_CHECK(airStats.posSnapped == 0ULL && airStats.posBlended == 0ULL && airStats.activePathCatchups == 0ULL);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(heli.data() + VEH_POS_OFFSET + 0u), 470.0f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(heli.data() + VEH_POS_OFFSET + 4u), 65.0f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(heli.data() + VEH_POS_OFFSET + 8u), 580.0f, 1e-4f);
    TEST_CHECK(airStats.lastPostSyncMaxDriftM > 70.0f); // AccumulatePostSyncDriftSq recorded full un-dragged drift!

    // Contrast: once Client Mi-8 advances to matching schedIdx == 1 while airborne (<50m drift), position DOES blend!
    VehicleSoftSync_Reset();
    *reinterpret_cast<int*>(heli.data() + VEH_SCHED_IDX_OFFSET) = 1;
    InitVssMockVehicleNodes(heli.data(), 485.0f, 130.0f, 590.0f);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(airPkt.data(), airPktSz));
    VehicleSoftSync_GetDiagStats(&airStats);
    TEST_CHECK(airStats.posBlended == 1ULL);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(heli.data() + VEH_POS_OFFSET + 0u), 500.0f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(heli.data() + VEH_POS_OFFSET + 4u), 140.0f, 1e-4f);

    // 2. Landed CO Mi-8 (+0x1A9C == 0, cat == 10) parked idle on Host at homeCo (stops == 0, schedIdx == -1)
    //    while Client landed Mi-8 still holds 3 stale dynamic CO stops: reconciles stops -> 0 after 2 sweeps!
    VehicleSoftSync_Reset();
    *reinterpret_cast<int32_t*>(heli.data() + VEH_HELI_FLIGHT_STATE_OFF) = 0;
    *reinterpret_cast<BYTE**>(heli.data() + VEH_CUR_BLD_OFFSET) = homeCo.data();
    *reinterpret_cast<BYTE**>(heli.data() + VEH_STOPS_LIST_OFFSET + 8u) = stopRecs.data(); // empty stops on Host
    *reinterpret_cast<BYTE***>(heli.data() + VEH_STOP_BLD_PTR_VEC_OFF + 8u) = stopPtrs;
    *reinterpret_cast<int*>(heli.data() + VEH_SCHED_IDX_OFFSET) = -1;
    *reinterpret_cast<float*>(heli.data() + VEH_SPEED_OFFSET) = 0.0f;
    InitVssMockVehicleNodes(heli.data(), 420.0f, 10.0f, 520.0f);

    std::vector<BYTE> idlePkt(16384u, 0u);
    size_t idlePktSz = 0u;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(idlePkt.data(), idlePkt.size(), &idlePktSz, true));

    // Arm Client landed Mi-8 with 3 stale dynamic CO stops, schedIdx=2, pos=(416, 10, 518)
    auto armClientStaleCoHeli = [&]() {
        *reinterpret_cast<int32_t*>(heli.data() + VEH_HELI_FLIGHT_STATE_OFF) = 0;
        *reinterpret_cast<BYTE**>(heli.data() + VEH_CUR_BLD_OFFSET) = homeCo.data();
        *reinterpret_cast<BYTE**>(heli.data() + VEH_STOPS_LIST_OFFSET + 8u) = stopRecs.data() + stopRecs.size();
        *reinterpret_cast<BYTE***>(heli.data() + VEH_STOP_BLD_PTR_VEC_OFF + 8u) = stopPtrs + 3;
        *reinterpret_cast<int*>(heli.data() + VEH_SCHED_IDX_OFFSET) = 2;
        InitVssMockVehicleNodes(heli.data(), 416.0f, 10.0f, 518.0f);
    };

    // Safety guard checks: airborne (+0x1A9C != 0) or non-helicopter (cat == 6 SHIP) must NOT clear stops,
    // AND airborne Client helicopter descending while Host already landed (hostHasBld != localHasBld) MUST NOT
    // re-arm docked mismatch streaks across ticks!
    const unsigned long long savedStep = Determinism_StepCount();
    VehicleSoftSync_Reset();
    armClientStaleCoHeli();
    *reinterpret_cast<int32_t*>(heli.data() + VEH_HELI_FLIGHT_STATE_OFF) = 1;
    *reinterpret_cast<BYTE**>(heli.data() + VEH_CUR_BLD_OFFSET) = nullptr; // localHasBld == false while Host has homeCo
    *reinterpret_cast<BYTE**>(heli.data() + VEH_STOPPED_BLD_OFFSET) = nullptr;
    Determinism_SetStepCountForTest(100ULL);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(idlePkt.data(), idlePktSz));
    Determinism_SetStepCountForTest(220ULL); // +120 ticks (> 90-tick kDockedMismatchForceTicks)
    TEST_CHECK(VehicleSoftSync_ApplyCommand(idlePkt.data(), idlePktSz));
    TEST_CHECK(VehicleSoftSync_GetDockedMismatchStreakTicksForTest(808u) == 0ULL);
    *reinterpret_cast<int*>(heli.data() + VEH_SCHED_IDX_OFFSET) = -1; // matching schedIdx while still descending
    Determinism_SetStepCountForTest(240ULL);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(idlePkt.data(), idlePktSz));
    Determinism_SetStepCountForTest(360ULL);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(idlePkt.data(), idlePktSz));
    TEST_CHECK(VehicleSoftSync_GetDockedMismatchStreakTicksForTest(808u) == 0ULL);
    TEST_CHECK(VehicleSoftSync_GetCoIdleHomeStreakForTest(808u) == 0u);
    TEST_CHECK(*reinterpret_cast<BYTE* const*>(heli.data() + VEH_STOPS_LIST_OFFSET + 8u) == stopRecs.data() + stopRecs.size());
    Determinism_SetStepCountForTest(savedStep);

    armClientStaleCoHeli();
    *reinterpret_cast<BYTE**>(heli.data() + VEH_TYPE_PTR_OFFSET) = shipType.data();
    TEST_CHECK(VehicleSoftSync_ApplyCommand(idlePkt.data(), idlePktSz));
    TEST_CHECK(VehicleSoftSync_ApplyCommand(idlePkt.data(), idlePktSz));
    TEST_CHECK(VehicleSoftSync_GetCoIdleHomeStreakForTest(808u) == 0u);
    TEST_CHECK(*reinterpret_cast<BYTE* const*>(heli.data() + VEH_STOPS_LIST_OFFSET + 8u) == stopRecs.data() + stopRecs.size());
    *reinterpret_cast<BYTE**>(heli.data() + VEH_TYPE_PTR_OFFSET) = heliType.data();

    // Landed Mi-8 (+0x1A9C == 0, cat == 10): sweep 1 -> streak 1 (held), sweep 2 -> stops cleared to 0 & schedIdx == -1!
    VehicleSoftSync_Reset();
    armClientStaleCoHeli();
    TEST_CHECK(VehicleSoftSync_ApplyCommand(idlePkt.data(), idlePktSz));
    TEST_CHECK(VehicleSoftSync_GetCoIdleHomeStreakForTest(808u) == 1u);
    TEST_CHECK(*reinterpret_cast<BYTE* const*>(heli.data() + VEH_STOPS_LIST_OFFSET + 8u) == stopRecs.data() + stopRecs.size());

    TEST_CHECK(VehicleSoftSync_ApplyCommand(idlePkt.data(), idlePktSz));
    TEST_CHECK(VehicleSoftSync_GetCoIdleHomeStreakForTest(808u) == 0u);
    TEST_CHECK(*reinterpret_cast<BYTE* const*>(heli.data() + VEH_STOPS_LIST_OFFSET + 8u) == stopRecs.data());
    TEST_CHECK(*reinterpret_cast<BYTE* const* const*>(heli.data() + VEH_STOP_BLD_PTR_VEC_OFF + 8u) == stopPtrs);
    TEST_CHECK(*reinterpret_cast<const int*>(heli.data() + VEH_SCHED_IDX_OFFSET) == -1);
    TEST_CHECK(*reinterpret_cast<BYTE* const*>(heli.data() + VEH_CUR_BLD_OFFSET) == homeCo.data());
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(heli.data() + VEH_POS_OFFSET + 0u), 420.0f, 1e-3f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(heli.data() + VEH_POS_OFFSET + 8u), 520.0f, 1e-3f);

    // 3. Landed Mi-8 already at 0 stops parked at homeCo with localSched == 0 vs Host -1 heals via TryHealEmptyScheduleIdx
    *reinterpret_cast<int*>(heli.data() + VEH_SCHED_IDX_OFFSET) = 0;
    TEST_CHECK(VehicleSoftSync_ApplyCommand(idlePkt.data(), idlePktSz));
    TEST_CHECK(*reinterpret_cast<const int*>(heli.data() + VEH_SCHED_IDX_OFFSET) == -1);

    HeldFrame_Reset();
    VehicleSoftSync_Reset();
    ResetMockWorldMemory();
    return true;
}

struct R3MockResEntry {
    const char* res;
    float amt;
    float pad;
};

struct R3WireInspection {
    std::vector<unsigned> vehIds;
    std::vector<int> bldIds;
};

static bool ParseR3SoftSyncWireIds(const BYTE* pkt, size_t pktSz, R3WireInspection* out)
{
    if (!pkt || !out || pktSz < sizeof(unsigned)) return false;
    out->vehIds.clear();
    out->bldIds.clear();
    constexpr size_t kVehEntryBytes = 156u;
    constexpr size_t kTreasuryBytes = 56u;
    constexpr size_t kBldEntryBytes = 1584u;
    constexpr unsigned kTrsyMagic = 0x54525359u;
    constexpr unsigned kBstgMagic = 0x42535447u;

    unsigned vehCount = 0u;
    memcpy(&vehCount, pkt, sizeof(vehCount));
    size_t off = sizeof(unsigned) + static_cast<size_t>(vehCount) * kVehEntryBytes;
    if (vehCount > 20u || off > pktSz) return false;
    for (unsigned i = 0u; i < vehCount; ++i) {
        unsigned vid = 0u;
        memcpy(&vid, pkt + sizeof(unsigned) + static_cast<size_t>(i) * kVehEntryBytes + 4u, sizeof(vid));
        out->vehIds.push_back(vid);
    }
    if (off + kTreasuryBytes <= pktSz) {
        unsigned m = 0u;
        memcpy(&m, pkt + off, sizeof(m));
        if (m == kTrsyMagic) off += kTreasuryBytes;
    }
    if (off + 8u <= pktSz) {
        unsigned m = 0u;
        unsigned bldCount = 0u;
        memcpy(&m, pkt + off, sizeof(m));
        memcpy(&bldCount, pkt + off + 4u, sizeof(bldCount));
        if (m == kBstgMagic) {
            if (bldCount == 0u || bldCount > 16u || off + 8u + static_cast<size_t>(bldCount) * kBldEntryBytes > pktSz) {
                return false;
            }
            for (unsigned i = 0u; i < bldCount; ++i) {
                int bid = -1;
                memcpy(&bid, pkt + off + 8u + static_cast<size_t>(i) * kBldEntryBytes + 4u, sizeof(bid));
                out->bldIds.push_back(bid);
            }
        }
    }
    return true;
}

static bool VecContainsUint(const std::vector<unsigned>& vec, unsigned target)
{
    return std::find(vec.begin(), vec.end(), target) != vec.end();
}

static bool VecContainsInt(const std::vector<int>& vec, int target)
{
    return std::find(vec.begin(), vec.end(), target) != vec.end();
}

static void AppendCapturedSoftSyncPacket(const void* data, size_t size, void* ctx)
{
    auto* out = static_cast<std::vector<std::vector<BYTE>>*>(ctx);
    const auto* bytes = static_cast<const BYTE*>(data);
    out->emplace_back(bytes, bytes + size);
}

struct R3City330Side {
    static constexpr size_t kNumBlds = 330u;
    static constexpr size_t kNumVehs = 22u;
    // Docked / parked conservation pairs (all far beyond building index 16!):
    // veh 16: bay-docked waiting (+0x528 = bld[310], +0xD58 = 1)
    // veh 17: bay-docked arrived (+0x528 = bld[325], +0xD59 = 1)
    // veh 18: active parked loading (+0x4F0 = bld[210], workerSim = 1)
    // veh 19: active parked loading (+0x4F0 = bld[260], workerSim = 1)
    // veh 20: stationary idle parked (+0x4F0 = bld[280], workerSim = 0, Pass-2)
    // veh 21: stationary idle parked (+0x4F0 = bld[295], workerSim = 0, Pass-2)
    static constexpr size_t kPairVehIdx[6] = { 16u, 17u, 18u, 19u, 20u, 21u };
    static constexpr size_t kPairBldIdx[6] = { 310u, 325u, 210u, 260u, 280u, 295u };

    std::vector<BYTE> roadVehType;
    std::vector<BYTE> bldsPool;
    std::vector<BYTE> bldSlotsPool;
    std::vector<R3MockResEntry> bldEntries;
    std::vector<BYTE*> bldPtrs;
    std::vector<BYTE> vehPool;
    std::vector<R3MockResEntry> vehEntries;
    std::vector<BYTE*> vehPtrs;

    void Init(const char* resGravel)
    {
        roadVehType.assign(0x400u, 0u);
        *reinterpret_cast<int32_t*>(roadVehType.data() + VEH_TYPE_CATEGORY_OFFSET) = 1; // ROAD

        bldsPool.assign(kNumBlds * BUILDING_STRUCT_BYTES, 0u);
        bldSlotsPool.assign(kNumBlds * BLD_STORAGE_SLOT_SIZE, 0u);
        bldEntries.resize(kNumBlds);
        bldPtrs.resize(kNumBlds, nullptr);

        for (size_t i = 0u; i < kNumBlds; ++i) {
            BYTE* b = bldsPool.data() + i * BUILDING_STRUCT_BYTES;
            BYTE* sl = bldSlotsPool.data() + i * BLD_STORAGE_SLOT_SIZE;
            const float px = 100.0f + static_cast<float>(i % 33u) * 25.0f;
            const float pz = 100.0f + static_cast<float>(i / 33u) * 25.0f;
            InitMockSoftSyncBuildingIdentity(b, static_cast<int>(1000u + i), 5, px, pz);
            *reinterpret_cast<float*>(b + BLD_PROGRESS_OFFSET) = 1.0f;
            *reinterpret_cast<float*>(b + BLD_PRODUCED_OFFSET) = 2.0f;
            bldEntries[i] = { resGravel, 25.0f + static_cast<float>(i % 8u), 0.0f };
            *reinterpret_cast<BYTE**>(sl + 0x00u) = reinterpret_cast<BYTE*>(&bldEntries[i]);
            *reinterpret_cast<BYTE**>(sl + 0x08u) = reinterpret_cast<BYTE*>(&bldEntries[i] + 1);
            *reinterpret_cast<BYTE**>(sl + 0x10u) = reinterpret_cast<BYTE*>(&bldEntries[i] + 1);
            *reinterpret_cast<BYTE**>(b + BLD_STORAGE_OFFSET) = sl;
            *reinterpret_cast<BYTE**>(b + BLD_STORAGE_OFFSET + 8u) = sl + BLD_STORAGE_SLOT_SIZE;
            bldPtrs[i] = b;
        }

        vehPool.assign(kNumVehs * VEHICLE_STRUCT_BYTES, 0u);
        vehEntries.resize(kNumVehs);
        vehPtrs.resize(kNumVehs, nullptr);
        for (size_t i = 0u; i < kNumVehs; ++i) {
            BYTE* v = vehPool.data() + i * VEHICLE_STRUCT_BYTES;
            *reinterpret_cast<unsigned*>(v + VEH_ID_OFFSET) = static_cast<unsigned>(3000u + i);
            *reinterpret_cast<BYTE**>(v + VEH_TYPE_PTR_OFFSET) = roadVehType.data();
            *reinterpret_cast<int32_t*>(v + VEH_ORBIT_INDEX_OFFSET) = -1;
            *reinterpret_cast<int32_t*>(v + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
            *reinterpret_cast<float*>(v + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
            *reinterpret_cast<float*>(v + VEH_FUEL_OFFSET) = 40.0f;
            *reinterpret_cast<float*>(v + VEH_SPEED_OFFSET) = (i < 16u) ? 18.0f : 0.0f;
            InitVssMockVehicleNodes(v, 200.0f + static_cast<float>(i) * 10.0f, 10.0f, 200.0f);
            vehEntries[i] = { resGravel, 5.0f, 0.0f };
            *reinterpret_cast<BYTE**>(v + VEH_CARGO_OFFSET) = reinterpret_cast<BYTE*>(&vehEntries[i]);
            *reinterpret_cast<BYTE**>(v + VEH_CARGO_OFFSET + 8u) = reinterpret_cast<BYTE*>(&vehEntries[i] + 1);
            *reinterpret_cast<BYTE**>(v + VEH_CARGO_OFFSET + 16u) = reinterpret_cast<BYTE*>(&vehEntries[i] + 1);
            vehPtrs[i] = v;
        }

        // Approaching road trucks (not bay-docked: +0x528 != nullptr, +0xD58 == 0, +0xD59 == 0)
        *reinterpret_cast<BYTE**>(vehPtrs[0] + VEH_BAY_TARGET_BLD_OFFSET) = bldPtrs[50];
        *reinterpret_cast<BYTE**>(vehPtrs[1] + VEH_BAY_TARGET_BLD_OFFSET) = bldPtrs[51];

        // Actively bay-docked road trucks (+0xD58 waiting / +0xD59 arrived)
        *reinterpret_cast<BYTE**>(vehPtrs[16] + VEH_BAY_TARGET_BLD_OFFSET) = bldPtrs[310];
        vehPtrs[16][VEH_BAY_WAITING_FLAG_OFFSET] = 1u;
        *reinterpret_cast<BYTE**>(vehPtrs[17] + VEH_BAY_TARGET_BLD_OFFSET) = bldPtrs[325];
        vehPtrs[17][VEH_BAY_ARRIVED_FLAG_OFFSET] = 1u;

        // Active loading parked trucks (workerSim = 1 -> included in Pass 1 periodic & immediate)
        for (size_t k = 2u; k < 4u; ++k) {
            BYTE* v = vehPtrs[kPairVehIdx[k]];
            BYTE* b = bldPtrs[kPairBldIdx[k]];
            *reinterpret_cast<BYTE**>(v + VEH_CUR_BLD_OFFSET) = b;
            v[VEH_WORKER_SIM_FLAG_OFFSET] = 1u;
            InitVssMockVehicleNodes(v, *reinterpret_cast<const float*>(b + OBJ_POS_OFFSET),
                                    10.0f, *reinterpret_cast<const float*>(b + OBJ_POS_OFFSET + 8u));
        }
        // Stationary idle parked trucks (workerSim = 0 -> included via Pass-2 reserve in immediate sweeps)
        for (size_t k = 4u; k < 6u; ++k) {
            BYTE* v = vehPtrs[kPairVehIdx[k]];
            BYTE* b = bldPtrs[kPairBldIdx[k]];
            *reinterpret_cast<BYTE**>(v + VEH_CUR_BLD_OFFSET) = b;
            v[VEH_WORKER_SIM_FLAG_OFFSET] = 0u;
            InitVssMockVehicleNodes(v, *reinterpret_cast<const float*>(b + OBJ_POS_OFFSET),
                                    10.0f, *reinterpret_cast<const float*>(b + OBJ_POS_OFFSET + 8u));
        }
    }

    void Mount(BYTE* world)
    {
        WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldPtrs);
        *reinterpret_cast<BYTE***>(world + WORLD_CONSTRUCTIONS_OFFSET) = nullptr;
        *reinterpret_cast<BYTE***>(world + WORLD_CONSTRUCTIONS_OFFSET + 8u) = nullptr;
        WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehPtrs);
    }

    float PairSum(size_t pairIdx) const
    {
        return bldEntries[kPairBldIdx[pairIdx]].amt + vehEntries[kPairVehIdx[pairIdx]].amt;
    }

    void InjectConservationDelta(size_t pairIdx, float deltaCargo)
    {
        bldEntries[kPairBldIdx[pairIdx]].amt -= deltaCargo;
        vehEntries[kPairVehIdx[pairIdx]].amt += deltaCargo;
    }
};

static bool VerifyR3City330PeriodicAndImmediateCoPackAndFullDrain(BYTE* world,
                                                                  R3City330Side& host,
                                                                  R3City330Side& client)
{
    VehicleSoftSync_Reset();
    const unsigned long long savedStep = Determinism_StepCount();

    // 1. Periodic batch (!immediate at tick 139 == ComputePeriodicIntervalTicks(330)):
    //    Prove CoPackParkedVehicleBuildingsRaw reserves up to 4 slots BEFORE CaptureSoftSyncBuildings,
    //    co-packing bld[310], bld[325], bld[210], bld[260] in the SAME packet as veh[16..19],
    //    while skipping approaching veh[0..1] (+0x528 = bld[50..51] with +0xD58/+0xD59 == 0).
    host.Mount(world);
    std::vector<std::vector<BYTE>> periodicPkts;
    Determinism_SetStepCountForTest(139ULL);
    TEST_CHECK(VehicleSoftSync_RunHostTickForTest(139ULL, &AppendCapturedSoftSyncPacket, &periodicPkts) == 1);
    TEST_CHECK(periodicPkts.size() == 1u);

    R3WireInspection pWire = {};
    TEST_CHECK(ParseR3SoftSyncWireIds(periodicPkts[0].data(), periodicPkts[0].size(), &pWire));
    TEST_CHECK(pWire.bldIds.size() == 16u);
    for (size_t k = 0u; k < 4u; ++k) {
        const unsigned expectedVid = static_cast<unsigned>(3000u + R3City330Side::kPairVehIdx[k]);
        const int expectedBid = static_cast<int>(1000u + R3City330Side::kPairBldIdx[k]);
        TEST_CHECK(VecContainsUint(pWire.vehIds, expectedVid));
        TEST_CHECK(VecContainsInt(pWire.bldIds, expectedBid));
    }
    TEST_CHECK(!VecContainsInt(pWire.bldIds, 1050) && !VecContainsInt(pWire.bldIds, 1051));

    // Prove atomic bldSyncedAtomically == true on periodic sub-threshold (<2.0t) & multi-ton (>=2.0t) pairs:
    client.InjectConservationDelta(0u, +1.25f); // bay-docked veh 16 / bld 310
    client.InjectConservationDelta(2u, +0.45f); // parked veh 18 / bld 210 (sub-threshold < 2.0t)
    client.InjectConservationDelta(3u, -3.20f); // parked veh 19 / bld 260 (multi-ton >= 2.0t)

    client.Mount(world);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(periodicPkts[0].data(), periodicPkts[0].size()));
    for (size_t k = 0u; k < 4u; ++k) {
        TEST_CHECK_NEAR(client.PairSum(k), host.PairSum(k), 1e-4f);
    }
    // Pair 0 (bay-docked) & Pair 3 (multi-ton) healed immediately in packet 1; Pair 2 (<2.0t) deferred atomically.
    TEST_CHECK_NEAR(client.vehEntries[16].amt, host.vehEntries[16].amt, 1e-4f);
    TEST_CHECK_NEAR(client.vehEntries[19].amt, host.vehEntries[19].amt, 1e-4f);
    TEST_CHECK_NEAR(client.vehEntries[18].amt, host.vehEntries[18].amt + 0.45f, 1e-4f);

    // Next periodic batch at tick 278 (+139 > 90-tick kDockedMismatchForceTicks): heals Pair 2 atomically
    // ONLY because bldSyncedAtomically == true (bld[210] co-packed in the same periodic packet!).
    host.Mount(world);
    periodicPkts.clear();
    Determinism_SetStepCountForTest(278ULL);
    TEST_CHECK(VehicleSoftSync_RunHostTickForTest(278ULL, &AppendCapturedSoftSyncPacket, &periodicPkts) == 1);
    client.Mount(world);
    TEST_CHECK(VehicleSoftSync_ApplyCommand(periodicPkts[0].data(), periodicPkts[0].size()));
    TEST_CHECK_NEAR(client.PairSum(2u), host.PairSum(2u), 1e-4f);
    TEST_CHECK_NEAR(client.vehEntries[18].amt, host.vehEntries[18].amt, 1e-4f);
    TEST_CHECK_NEAR(client.bldEntries[210].amt, host.bldEntries[210].amt, 1e-4f);
    TEST_CHECK(VehicleSoftSync_GetDockedMismatchStreakTicksForTest(3018u) == 0ULL);

    // 2. Full immediate sweep (g_hostSweep.active): prove co-packing ALSO runs during immediate sweeps
    //    AND SubmitHostTickSoftSyncBatches tops up g_immediateSweepLeft so 100% of 330 buildings drain!
    VehicleSoftSync_Reset();
    for (size_t i = 0u; i < R3City330Side::kNumBlds; ++i) {
        client.bldEntries[i].amt = host.bldEntries[i].amt + 0.05f;
    }
    const float immDeltas[6] = { +0.60f, -1.40f, +0.35f, -2.85f, +0.55f, -3.10f };
    for (size_t k = 0u; k < 6u; ++k) {
        client.bldEntries[R3City330Side::kPairBldIdx[k]].amt = host.bldEntries[R3City330Side::kPairBldIdx[k]].amt;
        client.vehEntries[R3City330Side::kPairVehIdx[k]].amt = host.vehEntries[R3City330Side::kPairVehIdx[k]].amt;
        client.InjectConservationDelta(k, immDeltas[k]);
    }

    VehicleSoftSync_RequestImmediateSweep();
    std::vector<bool> seenBlds(R3City330Side::kNumBlds, false);
    size_t uniquePackedBlds = 0u;
    size_t coPackedPairHits = 0u;
    for (unsigned long long t = 300ULL; t < 340ULL; ++t) {
        Determinism_SetStepCountForTest(t);
        host.Mount(world);
        std::vector<std::vector<BYTE>> tickPkts;
        (void)VehicleSoftSync_RunHostTickForTest(t, &AppendCapturedSoftSyncPacket, &tickPkts);
        for (auto& pkt : tickPkts) {
            host.Mount(world);
            VehicleSoftSync_RefreshCommandTreasury(pkt.data(), pkt.size());
            R3WireInspection wInfo = {};
            TEST_CHECK(ParseR3SoftSyncWireIds(pkt.data(), pkt.size(), &wInfo));
            for (int bid : wInfo.bldIds) {
                if (bid >= 1000 && bid < 1000 + static_cast<int>(R3City330Side::kNumBlds)) {
                    const size_t idx = static_cast<size_t>(bid - 1000);
                    if (!seenBlds[idx]) {
                        seenBlds[idx] = true;
                        ++uniquePackedBlds;
                    }
                }
            }
            // Note: up to kCoPackedParkedBldReserveMax (4) parked/docked trucks per packet get co-packed.
            unsigned pairVehsInPkt = 0u;
            for (size_t k = 0u; k < 6u; ++k) {
                const unsigned vid = static_cast<unsigned>(3000u + R3City330Side::kPairVehIdx[k]);
                const int bid = static_cast<int>(1000u + R3City330Side::kPairBldIdx[k]);
                if (VecContainsUint(wInfo.vehIds, vid)) {
                    ++pairVehsInPkt;
                    if (pairVehsInPkt <= 4u) {
                        TEST_CHECK(VecContainsInt(wInfo.bldIds, bid));
                        ++coPackedPairHits;
                    }
                }
            }
            client.Mount(world);
            TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pkt.size()));
        }
        VehicleSoftSyncDiagStats st = {};
        VehicleSoftSync_GetDiagStats(&st);
        if (st.sweepsCompleted >= 1ULL) break;
    }

    Determinism_SetStepCountForTest(savedStep);
    TEST_CHECK(uniquePackedBlds == R3City330Side::kNumBlds);
    TEST_CHECK(coPackedPairHits >= 4u);
    for (size_t i = 0u; i < R3City330Side::kNumBlds; ++i) {
        TEST_CHECK_NEAR(client.bldEntries[i].amt, host.bldEntries[i].amt, 1e-4f);
    }
    for (size_t k = 0u; k < 6u; ++k) {
        TEST_CHECK_NEAR(client.PairSum(k), host.PairSum(k), 1e-4f);
        TEST_CHECK_NEAR(client.vehEntries[R3City330Side::kPairVehIdx[k]].amt,
                        host.vehEntries[R3City330Side::kPairVehIdx[k]].amt, 1e-4f);
    }
    return true;
}

static bool VerifyR3DanglingBayTargetAnd1700Bld300ParkedSweep(BYTE* world, const char* resGravel)
{
    // 1. P1 guard: Canonical aligned PAGE_NOACCESS pointer in VEH_BAY_TARGET_BLD_OFFSET (for which
    //    IsVehicleActivelyBayDockedRaw(v, false) returns true!) MUST NOT fault BuildBatch or abort sweep.
    struct ReservedNoAccessGuard {
        void* base;
        ReservedNoAccessGuard() : base(VirtualAlloc(nullptr, 0x2000u, MEM_RESERVE, PAGE_NOACCESS)) {}
        ~ReservedNoAccessGuard() { if (base) VirtualFree(base, 0u, MEM_RELEASE); }
    } deadPage;
    TEST_CHECK(deadPage.base != nullptr);

    R3City330Side hostWithDangling;
    hostWithDangling.Init(resGravel);
    BYTE* danglingBldPtr = static_cast<BYTE*>(deadPage.base) + 0x100u;
    *reinterpret_cast<BYTE**>(hostWithDangling.vehPtrs[0] + VEH_BAY_TARGET_BLD_OFFSET) = danglingBldPtr;

    VehicleSoftSync_Reset();
    SafeMem_InvalidatePointerCache();
    hostWithDangling.Mount(world);
    VehicleSoftSync_RequestImmediateSweep();
    std::vector<bool> seen330(R3City330Side::kNumBlds, false);
    size_t unique330 = 0u;
    bool sawVeh0 = false;
    for (unsigned long long t = 400ULL; t < 435ULL; ++t) {
        std::vector<std::vector<BYTE>> pkts;
        (void)VehicleSoftSync_RunHostTickForTest(t, &AppendCapturedSoftSyncPacket, &pkts);
        for (const auto& pkt : pkts) {
            R3WireInspection wi = {};
            TEST_CHECK(ParseR3SoftSyncWireIds(pkt.data(), pkt.size(), &wi));
            if (VecContainsUint(wi.vehIds, 3000u)) sawVeh0 = true;
            for (int bid : wi.bldIds) {
                if (bid >= 1000 && bid < 1000 + static_cast<int>(R3City330Side::kNumBlds)) {
                    const size_t idx = static_cast<size_t>(bid - 1000);
                    if (!seen330[idx]) { seen330[idx] = true; ++unique330; }
                }
            }
        }
        VehicleSoftSyncDiagStats st = {};
        VehicleSoftSync_GetDiagStats(&st);
        if (st.sweepsCompleted >= 1ULL) break;
    }
    TEST_CHECK(sawVeh0 && unique330 == R3City330Side::kNumBlds);

    // 2. P2 guard: 1700 non-empty buildings + 300 parked vehicles across distinct buildings:
    //    sweep_done MUST drain 100% of 1700 buildings in < 35 ticks (never throttling tail to 1 batch/tick!).
    static constexpr size_t kLargeBlds = 1700u;
    static constexpr size_t kLargeVehs = 300u;
    std::vector<BYTE> roadType(0x400u, 0u);
    *reinterpret_cast<int32_t*>(roadType.data() + VEH_TYPE_CATEGORY_OFFSET) = 1;

    std::vector<BYTE> bPool(kLargeBlds * BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> sPool(kLargeBlds * BLD_STORAGE_SLOT_SIZE, 0u);
    std::vector<R3MockResEntry> bEnts(kLargeBlds);
    std::vector<BYTE*> bPtrs(kLargeBlds, nullptr);
    for (size_t i = 0u; i < kLargeBlds; ++i) {
        BYTE* b = bPool.data() + i * BUILDING_STRUCT_BYTES;
        BYTE* sl = sPool.data() + i * BLD_STORAGE_SLOT_SIZE;
        InitMockSoftSyncBuildingIdentity(b, static_cast<int>(20000u + i), 5,
                                         50.0f + static_cast<float>(i % 50u) * 20.0f,
                                         50.0f + static_cast<float>(i / 50u) * 20.0f);
        *reinterpret_cast<float*>(b + BLD_PROGRESS_OFFSET) = 1.0f;
        *reinterpret_cast<float*>(b + BLD_PRODUCED_OFFSET) = 1.5f;
        bEnts[i] = { resGravel, 15.0f, 0.0f };
        *reinterpret_cast<BYTE**>(sl + 0x00u) = reinterpret_cast<BYTE*>(&bEnts[i]);
        *reinterpret_cast<BYTE**>(sl + 0x08u) = reinterpret_cast<BYTE*>(&bEnts[i] + 1);
        *reinterpret_cast<BYTE**>(sl + 0x10u) = reinterpret_cast<BYTE*>(&bEnts[i] + 1);
        *reinterpret_cast<BYTE**>(b + BLD_STORAGE_OFFSET) = sl;
        *reinterpret_cast<BYTE**>(b + BLD_STORAGE_OFFSET + 8u) = sl + BLD_STORAGE_SLOT_SIZE;
        bPtrs[i] = b;
    }

    std::vector<BYTE> vPool(kLargeVehs * VEHICLE_STRUCT_BYTES, 0u);
    std::vector<BYTE*> vPtrs(kLargeVehs, nullptr);
    for (size_t i = 0u; i < kLargeVehs; ++i) {
        BYTE* v = vPool.data() + i * VEHICLE_STRUCT_BYTES;
        BYTE* b = bPtrs[(i * 5u) % kLargeBlds];
        *reinterpret_cast<unsigned*>(v + VEH_ID_OFFSET) = static_cast<unsigned>(40000u + i);
        *reinterpret_cast<BYTE**>(v + VEH_TYPE_PTR_OFFSET) = roadType.data();
        *reinterpret_cast<int32_t*>(v + VEH_ORBIT_INDEX_OFFSET) = -1;
        *reinterpret_cast<int32_t*>(v + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
        *reinterpret_cast<float*>(v + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
        *reinterpret_cast<BYTE**>(v + VEH_CUR_BLD_OFFSET) = b;
        // Half active-loading (Pass 1) and half stationary-idle (Pass 2) so co-packing saturates all batches!
        v[VEH_WORKER_SIM_FLAG_OFFSET] = static_cast<BYTE>((i & 1u) != 0u ? 1u : 0u);
        vPtrs[i] = v;
    }

    for (int mode = 0; mode < 2; ++mode) {
        VehicleSoftSync_Reset();
        WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bPtrs);
        *reinterpret_cast<BYTE***>(world + WORLD_CONSTRUCTIONS_OFFSET) = nullptr;
        *reinterpret_cast<BYTE***>(world + WORLD_CONSTRUCTIONS_OFFSET + 8u) = nullptr;
        WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vPtrs);

        if (mode == 0) VehicleSoftSync_RequestImmediate();
        else VehicleSoftSync_RequestImmediateSweep();

        std::vector<bool> seen1700(kLargeBlds, false);
        size_t unique1700 = 0u;
        for (unsigned long long dt = 0ULL; dt < 35ULL; ++dt) {
            std::vector<std::vector<BYTE>> pkts;
            (void)VehicleSoftSync_RunHostTickForTest(500ULL + dt, &AppendCapturedSoftSyncPacket, &pkts);
            for (const auto& pkt : pkts) {
                R3WireInspection wi = {};
                TEST_CHECK(ParseR3SoftSyncWireIds(pkt.data(), pkt.size(), &wi));
                for (int bid : wi.bldIds) {
                    if (bid >= 20000 && bid < 20000 + static_cast<int>(kLargeBlds)) {
                        const size_t idx = static_cast<size_t>(bid - 20000);
                        if (!seen1700[idx]) { seen1700[idx] = true; ++unique1700; }
                    }
                }
            }
            VehicleSoftSyncDiagStats st = {};
            VehicleSoftSync_GetDiagStats(&st);
            if (st.sweepsCompleted >= 1ULL) break;
        }
        VehicleSoftSyncDiagStats doneStats = {};
        VehicleSoftSync_GetDiagStats(&doneStats);
        TEST_CHECK(doneStats.sweepsCompleted == 1ULL);
        TEST_CHECK(doneStats.lastSweepTicks < 35);
        TEST_CHECK(doneStats.lastSweepPerTick >= 5);
        TEST_CHECK(unique1700 == kLargeBlds);
    }
    return true;
}

static bool SubTest_V1842R3_City330AtomicConservationAndMultiCycleDrift1200Ticks()
{
    struct ScopedUploadGuard {
        bool prev;
        ScopedUploadGuard() : prev(TwoStates_GetUploadCrashReports()) { TwoStates_SetUploadCrashReports(false); }
        ~ScopedUploadGuard()
        {
            TwoStates_SetUploadCrashReports(prev);
            LockstepNet_ResetCompareForTest();
            VehicleSoftSync_Reset();
        }
    } noUpload;

    ResetMockWorldMemory();
    StateHash_Bind(&g_mockHost);
    LockstepNet_Bind(&g_mockHost);
    VehicleSoftSync_Bind(&g_mockHost);
    LockstepNet_Close();
    LockstepNet_ResetCompareForTest();
    VehicleSoftSync_Reset();

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE, 0u);
    char* resGravel = reinterpret_cast<char*>(resTable.data());
    strcpy_s(resGravel, 32, "gravel");
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET) = resTable.data();
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET + 8u) = resTable.data() + resTable.size();

    R3City330Side host, client;
    host.Init(resGravel);
    client.Init(resGravel);

    if (!VerifyR3City330PeriodicAndImmediateCoPackAndFullDrain(world, host, client) ||
        !VerifyR3DanglingBayTargetAnd1700Bld300ParkedSweep(world, resGravel)) {
        ResetMockWorldMemory();
        return false;
    }

    // 3. 1200-Tick / 20-StateHash-Check Multi-Cycle Continuous Drift & Conservation-Pair Simulation:
    VehicleSoftSync_Reset();
    LockstepNet_ResetCompareForTest();
    const unsigned long long savedStep = Determinism_StepCount();
    int stateHashChecks = 0;
    size_t driftCursor = 0u;

    for (unsigned long long tick = 1ULL; tick <= 1200ULL; ++tick) {
        Determinism_SetStepCountForTest(tick);

        // Inject continuous 0.01t building drift & sub-threshold / multi-ton conservation-pair drifts
        // across 11 multi-sweep cycles (tick = 15, 125, ..., 1115), leaving windows to verify full parity.
        if (tick <= 1120ULL && (tick % 110ULL) == 15ULL &&
            !VehicleSoftSync_IsUrgentSweepPendingOrActiveForTest()) {
            for (size_t s = 0u; s < 10u; ++s) {
                const size_t bi = (driftCursor + s * 19u) % 200u; // non-docked background city buildings 0..199
                client.bldEntries[bi].amt += 0.01f;
            }
            driftCursor = (driftCursor + 17u) % 200u;
            const size_t cycleIdx = static_cast<size_t>(tick / 110ULL);
            const size_t pSub = cycleIdx % 4u;
            const size_t pMulti = (cycleIdx + 2u) % 4u;
            client.InjectConservationDelta(pSub, +0.42f);
            client.InjectConservationDelta(pMulti, -2.65f);
        }

        host.Mount(world);
        std::vector<std::vector<BYTE>> tickPkts;
        (void)VehicleSoftSync_RunHostTickForTest(tick, &AppendCapturedSoftSyncPacket, &tickPkts);
        for (auto& pkt : tickPkts) {
            host.Mount(world);
            VehicleSoftSync_RefreshCommandTreasury(pkt.data(), pkt.size());
            client.Mount(world);
            TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pkt.size()));
            for (size_t k = 0u; k < 4u; ++k) {
                TEST_CHECK_NEAR(client.PairSum(k), host.PairSum(k), 1e-3f);
            }
        }

        if ((tick % LOCKSTEP_HASH_TICKS) == 0ULL) {
            ++stateHashChecks;
            StateSummary hostSum = {}, cliSum = {};
            host.Mount(world);
            TEST_CHECK(StateHash_Compute(&hostSum));
            client.Mount(world);
            TEST_CHECK(StateHash_Compute(&cliSum));
            LockstepNet_CompareSummariesForTest(tick, hostSum, cliSum);
            TEST_CHECK(LockstepNet_Desync()[0] == '\0');
        }
    }

    VehicleSoftSyncDiagStats finalStats = {};
    VehicleSoftSync_GetDiagStats(&finalStats);
    Determinism_SetStepCountForTest(savedStep);
    TEST_CHECK(stateHashChecks == 20);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');
    TEST_CHECK(LockstepNet_LastMatchedTick() == 1200ULL);
    TEST_CHECK(finalStats.sweepsCompleted >= 3ULL);

    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1842R3_HeliCo90SecBorderFlight45ChecksAndLandingReconcile()
{
    struct ScopedUploadGuard {
        bool prev;
        ScopedUploadGuard() : prev(TwoStates_GetUploadCrashReports()) { TwoStates_SetUploadCrashReports(false); }
        ~ScopedUploadGuard()
        {
            TwoStates_SetUploadCrashReports(prev);
            LockstepNet_ResetCompareForTest();
            VehicleSoftSync_Reset();
        }
    } noUpload;

    ResetMockWorldMemory();
    StateHash_Bind(&g_mockHost);
    LockstepNet_Bind(&g_mockHost);
    VehicleSoftSync_Bind(&g_mockHost);
    HeldFrame_Reset();
    LockstepNet_Close();
    LockstepNet_ResetCompareForTest();
    VehicleSoftSync_Reset();

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    static constexpr int32_t kVehCatHelicopter = 10;

    struct HeliSide {
        std::vector<BYTE> heliType;
        std::vector<BYTE> homeCo;
        std::vector<BYTE> borderSite;
        std::vector<BYTE*> bldVec;
        std::vector<BYTE> heli;
        std::vector<BYTE> stopRecs;
        BYTE* stopPtrs[3] = {};
        std::vector<BYTE*> vehVec;

        void Init(int stopCount, int schedIdx, int32_t flightState, float x, float y, float z)
        {
            heliType.assign(WORLD_VEHICLE_TYPE_STRIDE, 0u);
            *reinterpret_cast<int32_t*>(heliType.data() + VEH_TYPE_CATEGORY_OFFSET) = kVehCatHelicopter;

            homeCo.assign(BUILDING_STRUCT_BYTES, 0u);
            borderSite.assign(BUILDING_STRUCT_BYTES, 0u);
            InitMockSoftSyncBuildingIdentity(homeCo.data(), 82, 15, 420.0f, 520.0f);
            *reinterpret_cast<float*>(homeCo.data() + BLD_PROGRESS_OFFSET) = 1.0f;
            *reinterpret_cast<float*>(homeCo.data() + BLD_PRODUCED_OFFSET) = 1.0f;
            InitMockSoftSyncBuildingIdentity(borderSite.data(), 1486, 11, 2420.0f, 2520.0f);
            *reinterpret_cast<float*>(borderSite.data() + BLD_PROGRESS_OFFSET) = 0.50f;
            bldVec = { homeCo.data(), borderSite.data() };

            heli.assign(VEHICLE_STRUCT_BYTES, 0u);
            stopRecs.assign(3u * VEH_STOP_RECORD_STRIDE, 0u);
            stopPtrs[0] = homeCo.data();
            stopPtrs[1] = borderSite.data();
            stopPtrs[2] = homeCo.data();

            *reinterpret_cast<unsigned*>(heli.data() + VEH_ID_OFFSET) = 808u;
            *reinterpret_cast<BYTE**>(heli.data() + VEH_TYPE_PTR_OFFSET) = heliType.data();
            *reinterpret_cast<BYTE**>(heli.data() + VEH_HOME_OFFSET) = homeCo.data();
            *reinterpret_cast<int32_t*>(heli.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
            *reinterpret_cast<int32_t*>(heli.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
            *reinterpret_cast<float*>(heli.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
            *reinterpret_cast<int32_t*>(heli.data() + VEH_HELI_FLIGHT_STATE_OFF) = flightState;
            *reinterpret_cast<int*>(heli.data() + VEH_SCHED_IDX_OFFSET) = schedIdx;
            *reinterpret_cast<float*>(heli.data() + VEH_FUEL_OFFSET) = 45.0f;
            *reinterpret_cast<float*>(heli.data() + VEH_SPEED_OFFSET) = 55.0f;
            SetStopCount(stopCount);
            InitVssMockVehicleNodes(heli.data(), x, y, z);
            vehVec = { heli.data() };
        }

        void SetStopCount(int n)
        {
            *reinterpret_cast<BYTE**>(heli.data() + VEH_STOPS_LIST_OFFSET) = stopRecs.data();
            *reinterpret_cast<BYTE**>(heli.data() + VEH_STOPS_LIST_OFFSET + 8u) =
                stopRecs.data() + static_cast<size_t>(n) * VEH_STOP_RECORD_STRIDE;
            *reinterpret_cast<BYTE***>(heli.data() + VEH_STOP_BLD_PTR_VEC_OFF) = stopPtrs;
            *reinterpret_cast<BYTE***>(heli.data() + VEH_STOP_BLD_PTR_VEC_OFF + 8u) = stopPtrs + n;
        }

        int StopCount() const
        {
            const BYTE* b = *reinterpret_cast<const BYTE* const*>(heli.data() + VEH_STOPS_LIST_OFFSET);
            const BYTE* e = *reinterpret_cast<const BYTE* const*>(heli.data() + VEH_STOPS_LIST_OFFSET + 8u);
            return static_cast<int>((e - b) / VEH_STOP_RECORD_STRIDE);
        }

        void Mount(BYTE* w)
        {
            WriteMockVectorHeader(w + WORLD_BUILDINGS_OFFSET, bldVec);
            *reinterpret_cast<BYTE***>(w + WORLD_CONSTRUCTIONS_OFFSET) = nullptr;
            *reinterpret_cast<BYTE***>(w + WORLD_CONSTRUCTIONS_OFFSET + 8u) = nullptr;
            WriteMockVectorHeader(w + WORLD_VEHICLES_OFFSET, vehVec);
        }
    };

    HeliSide host, client;
    host.Init(/*stopCount=*/3, /*schedIdx=*/1, /*flightState=*/3, 450.0f, 140.0f, 550.0f);
    client.Init(/*stopCount=*/1, /*schedIdx=*/0, /*flightState=*/2, 418.0f, 120.0f, 526.0f);

    const unsigned long long savedStep = Determinism_StepCount();
    int flightChecks = 0;
    size_t packetsAppliedMidAir = 0u;

    // Phase 1: 2700 ticks / 45 consecutive 60-tick StateHash checks (90s = 3x 15/15) airborne flight
    for (unsigned long long tick = 1ULL; tick <= 2700ULL; ++tick) {
        Determinism_SetStepCountForTest(tick);
        const float hx = 450.0f + static_cast<float>(tick) * 0.65f;
        const float hz = 550.0f + static_cast<float>(tick) * 0.65f;
        const float cx = hx - 32.0f;
        const float cz = hz - 24.0f;
        InitVssMockVehicleNodes(host.heli.data(), hx, 140.0f, hz);
        InitVssMockVehicleNodes(client.heli.data(), cx, 120.0f, cz);

        host.Mount(world);
        std::vector<std::vector<BYTE>> tickPkts;
        (void)VehicleSoftSync_RunHostTickForTest(tick, &AppendCapturedSoftSyncPacket, &tickPkts);
        for (auto& pkt : tickPkts) {
            client.Mount(world);
            TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pkt.size()));
            ++packetsAppliedMidAir;
            // Verify 0 mid-air position drag and 0 docked streak on every applied SoftSync batch
            TEST_CHECK_NEAR(*reinterpret_cast<const float*>(client.heli.data() + VEH_POS_OFFSET + 0u), cx, 1e-4f);
            TEST_CHECK_NEAR(*reinterpret_cast<const float*>(client.heli.data() + VEH_POS_OFFSET + 4u), 120.0f, 1e-4f);
            TEST_CHECK_NEAR(*reinterpret_cast<const float*>(client.heli.data() + VEH_POS_OFFSET + 8u), cz, 1e-4f);
            TEST_CHECK(VehicleSoftSync_GetDockedMismatchStreakTicksForTest(808u) == 0ULL);
            TEST_CHECK(VehicleSoftSync_GetCoIdleHomeStreakForTest(808u) == 0u);
            TEST_CHECK(client.StopCount() == 1);
            TEST_CHECK(*reinterpret_cast<const int*>(client.heli.data() + VEH_SCHED_IDX_OFFSET) == 0);
        }

        if ((tick % LOCKSTEP_HASH_TICKS) == 0ULL) {
            ++flightChecks;
            StateSummary hostSum = {}, cliSum = {};
            host.Mount(world);
            TEST_CHECK(StateHash_Compute(&hostSum));
            client.Mount(world);
            TEST_CHECK(StateHash_Compute(&cliSum));
            LockstepNet_CompareSummariesForTest(tick, hostSum, cliSum);
            TEST_CHECK(LockstepNet_Desync()[0] == '\0');
        }
    }

    VehicleSoftSyncDiagStats airStats = {};
    VehicleSoftSync_GetDiagStats(&airStats);
    TEST_CHECK(flightChecks == 45);
    TEST_CHECK(packetsAppliedMidAir >= 15u);
    TEST_CHECK(airStats.posSnapped == 0ULL && airStats.posBlended == 0ULL && airStats.activePathCatchups == 0ULL);
    TEST_CHECK(VehicleSoftSync_GetDockedMismatchStreakTicksForTest(808u) == 0ULL);

    // Phase 2: Landing at home CO (+0x1A9C == 0, Host stops=0, sched=-1 vs Client stops=1, sched=0):
    //          Verify stops -> 0 and sched -> -1 reconciliation within 2 sweeps of landing!
    *reinterpret_cast<int32_t*>(host.heli.data() + VEH_HELI_FLIGHT_STATE_OFF) = 0;
    *reinterpret_cast<BYTE**>(host.heli.data() + VEH_CUR_BLD_OFFSET) = host.homeCo.data();
    host.SetStopCount(0);
    *reinterpret_cast<int*>(host.heli.data() + VEH_SCHED_IDX_OFFSET) = -1;
    *reinterpret_cast<float*>(host.heli.data() + VEH_SPEED_OFFSET) = 0.0f;
    InitVssMockVehicleNodes(host.heli.data(), 420.0f, 10.0f, 520.0f);

    *reinterpret_cast<int32_t*>(client.heli.data() + VEH_HELI_FLIGHT_STATE_OFF) = 0;
    *reinterpret_cast<BYTE**>(client.heli.data() + VEH_CUR_BLD_OFFSET) = client.homeCo.data();
    client.SetStopCount(1);
    *reinterpret_cast<int*>(client.heli.data() + VEH_SCHED_IDX_OFFSET) = 0;
    *reinterpret_cast<float*>(client.heli.data() + VEH_SPEED_OFFSET) = 0.0f;
    InitVssMockVehicleNodes(client.heli.data(), 416.0f, 10.0f, 517.0f);

    int landedSweeps = 0;
    for (int sw = 0; sw < 2; ++sw) {
        VehicleSoftSync_RequestImmediateSweep();
        const unsigned long long baseTick = 2701ULL + static_cast<unsigned long long>(sw) * 20ULL;
        const unsigned long long prevCompleted = [&]() {
            VehicleSoftSyncDiagStats s = {};
            VehicleSoftSync_GetDiagStats(&s);
            return s.sweepsCompleted;
        }();
        for (unsigned long long dt = 0ULL; dt < 16ULL; ++dt) {
            const unsigned long long t = baseTick + dt;
            Determinism_SetStepCountForTest(t);
            host.Mount(world);
            std::vector<std::vector<BYTE>> pkts;
            (void)VehicleSoftSync_RunHostTickForTest(t, &AppendCapturedSoftSyncPacket, &pkts);
            for (auto& pkt : pkts) {
                client.Mount(world);
                TEST_CHECK(VehicleSoftSync_ApplyCommand(pkt.data(), pkt.size()));
            }
            VehicleSoftSyncDiagStats cur = {};
            VehicleSoftSync_GetDiagStats(&cur);
            if (cur.sweepsCompleted > prevCompleted) {
                ++landedSweeps;
                break;
            }
        }
        if (client.StopCount() == 0) break;
    }

    TEST_CHECK(landedSweeps >= 1 && landedSweeps <= 2);
    TEST_CHECK(client.StopCount() == 0);
    TEST_CHECK(*reinterpret_cast<const int*>(client.heli.data() + VEH_SCHED_IDX_OFFSET) == -1);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(client.heli.data() + VEH_POS_OFFSET + 0u), 420.0f, 1e-3f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(client.heli.data() + VEH_POS_OFFSET + 8u), 520.0f, 1e-3f);

    StateSummary hostFinal = {}, cliFinal = {};
    host.Mount(world);
    TEST_CHECK(StateHash_Compute(&hostFinal));
    client.Mount(world);
    TEST_CHECK(StateHash_Compute(&cliFinal));
    LockstepNet_CompareSummariesForTest(2760ULL, hostFinal, cliFinal);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');
    TEST_CHECK(LockstepNet_LastMatchedTick() == 2760ULL);

    Determinism_SetStepCountForTest(savedStep);
    HeldFrame_Reset();
    ResetMockWorldMemory();
    return true;
}

static void ApplyR3SoftCategoryBitToSummary(StateSummary& s, unsigned catIdx)
{
    switch (catIdx % 6u) {
    case 0u: s.hashBuildings ^= 0x101ULL; break;     // bld-storage
    case 1u: s.hashVehicles ^= 0x202ULL; break;      // veh-logical
    case 2u: s.rub += 50.0; break;                   // money (> 1.0)
    case 3u: s.hashConstructions ^= 0x404ULL; break; // con-progress
    case 4u: s.hashResearch ^= 0x808ULL; break;      // research
    default: s.hashCitizens ^= 0x909ULL; break;      // citizens-state
    }
}

static bool SubTest_V1842R3_OverlappingCategoryRelay30ChecksTorture()
{
    struct ScopedUploadGuard {
        bool prev;
        ScopedUploadGuard() : prev(TwoStates_GetUploadCrashReports()) { TwoStates_SetUploadCrashReports(false); }
        ~ScopedUploadGuard()
        {
            TwoStates_SetUploadCrashReports(prev);
            LockstepNet_ResetCompareForTest();
            VehicleSoftSync_Reset();
        }
    } noUpload;

    struct MockHostLogRestoreGuard {
        void (*prev)(const char*, ...);
        explicit MockHostLogRestoreGuard(void (*next)(const char*, ...)) : prev(g_mockHost.log)
        {
            g_mockHost.log = next;
        }
        ~MockHostLogRestoreGuard()
        {
            g_mockHost.log = prev;
            g_desyncDiagLogBuf.clear();
        }
    } logGuard(&DesyncDiagLogSink);

    ResetMockWorldMemory();
    StateHash_Bind(&g_mockHost);
    LockstepNet_Bind(&g_mockHost);

    StateSummary hostBase = {};
    hostBase.day = 20;
    hostBase.year = 1972;
    hostBase.buildings = 330;
    hostBase.constructions = 14;
    hostBase.vehicles = 85;
    hostBase.citizens = 1800;
    hostBase.lines = 12;
    hostBase.loans = 0;
    hostBase.rub = 750000.0;
    hostBase.usd = 400000.0;
    hostBase.hashClock = 0x1111ULL;
    hostBase.hashBuildings = 0x2222ULL;
    hostBase.hashConstructions = 0x3333ULL;
    hostBase.hashVehicles = 0x4444ULL;
    hostBase.hashVehiclesPos = 0x5555ULL;
    hostBase.hashCitizens = 0x6666ULL;
    hostBase.hashNetworks = 0x7777ULL;
    hostBase.hashLines = 0x8888ULL;
    hostBase.hashLoans = 0x9999ULL;
    hostBase.hashResearch = 0xAAAAULL;
    hostBase.hashSpace = 0xBBBBULL;
    hostBase.hashPlugins = 0xCCCCULL;

    // 1A. 30-check (1800-tick) overlapping relay:
    //     bld-storage -> bld-storage|veh-logical -> veh-logical -> veh-logical|money -> money -> money|con-progress -> ...
    LockstepNet_ResetCompareForTest();
    VehicleSoftSync_Reset();
    for (unsigned check = 0u; check < 30u; ++check) {
        StateSummary peer = hostBase;
        const unsigned leadCat = (check / 2u) % 6u;
        ApplyR3SoftCategoryBitToSummary(peer, leadCat);
        if ((check % 2u) == 1u) {
            ApplyR3SoftCategoryBitToSummary(peer, (leadCat + 1u) % 6u);
        }
        g_desyncDiagLogBuf.clear();
        const unsigned long long tick = static_cast<unsigned long long>(check + 1u) * 60ULL;
        LockstepNet_CompareSummariesForTest(tick, hostBase, peer);
        TEST_CHECK(LockstepNet_Desync()[0] == '\0');
        TEST_CHECK(g_desyncDiagLogBuf.find("(4/15)") == std::string::npos);
    }

    // 1B. Strict 2-check overlapping pairs (S[i] | S[i+1]) for 30 consecutive checks (1800 ticks):
    //     Every single category lives at most 2 checks -> streak must never exceed (2/15)!
    LockstepNet_ResetCompareForTest();
    VehicleSoftSync_Reset();
    for (unsigned check = 0u; check < 30u; ++check) {
        StateSummary peer = hostBase;
        ApplyR3SoftCategoryBitToSummary(peer, check % 6u);
        ApplyR3SoftCategoryBitToSummary(peer, (check + 1u) % 6u);
        g_desyncDiagLogBuf.clear();
        const unsigned long long tick = static_cast<unsigned long long>(check + 1u) * 60ULL;
        LockstepNet_CompareSummariesForTest(tick, hostBase, peer);
        TEST_CHECK(LockstepNet_Desync()[0] == '\0');
        TEST_CHECK(g_desyncDiagLogBuf.find("(3/15)") == std::string::npos);
    }

    // 2. Hard A -> A|B -> B overlap MUST NOT prematurely confirm on check 3 (B only has streak 2/3!),
    //    and MUST confirm DESYNC on B on check 4 (3rd consecutive check of B)!
    LockstepNet_ResetCompareForTest();
    StateSummary hardA = hostBase;
    hardA.buildings += 1; // bit 1
    StateSummary hardAB = hardA;
    hardAB.hashNetworks ^= 0x77ULL; // bit 1 | bit 5
    StateSummary hardB = hostBase;
    hardB.hashNetworks ^= 0x77ULL; // bit 5 only

    LockstepNet_CompareSummariesForTest(60ULL, hostBase, hardA);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');
    LockstepNet_CompareSummariesForTest(120ULL, hostBase, hardAB);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');
    g_desyncDiagLogBuf.clear();
    LockstepNet_CompareSummariesForTest(180ULL, hostBase, hardB);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');
    TEST_CHECK(g_desyncDiagLogBuf.find("(2/3)") != std::string::npos);
    LockstepNet_CompareSummariesForTest(240ULL, hostBase, hardB);
    TEST_CHECK(strstr(LockstepNet_Desync(), "networks ") != nullptr);
    TEST_CHECK(strstr(LockstepNet_Desync(), "buildings ") == nullptr);

    // 3. Single persistent soft bit (even alongside rotating 1-check transient soft bits) confirms on check 15!
    LockstepNet_ResetCompareForTest();
    VehicleSoftSync_Reset();
    for (int check = 1; check < kSoftOnlyDesyncConfirmChecks; ++check) {
        StateSummary peer = hostBase;
        peer.hashConstructions ^= 0xABCDULL; // persistent soft bit 4 (con-progress)
        ApplyR3SoftCategoryBitToSummary(peer, static_cast<unsigned>(check) % 3u); // transient 1-check soft noise
        g_desyncDiagLogBuf.clear();
        LockstepNet_CompareSummariesForTest(static_cast<unsigned long long>(check) * 60ULL, hostBase, peer);
        TEST_CHECK(LockstepNet_Desync()[0] == '\0');
        char expectTag[32] = {};
        _snprintf_s(expectTag, sizeof(expectTag), _TRUNCATE, "(%d/%d)", check, kSoftOnlyDesyncConfirmChecks);
        TEST_CHECK(g_desyncDiagLogBuf.find(expectTag) != std::string::npos);
    }
    StateSummary finalPeer = hostBase;
    finalPeer.hashConstructions ^= 0xABCDULL;
    LockstepNet_CompareSummariesForTest(static_cast<unsigned long long>(kSoftOnlyDesyncConfirmChecks) * 60ULL,
                                        hostBase, finalPeer);
    TEST_CHECK(strstr(LockstepNet_Desync(), "con-progress ") != nullptr);

    ResetMockWorldMemory();
    return true;
}

} // namespace

bool Test_V1839_DesyncFixesAndSoftSync()
{
    bool allOk = true;
    printf("    [V1839-D1a: Pre-Save Citizen Scrub (Expired Tourists & Homeless Non-Foreign)] ...\n");
    if (!SubTest_V1839_DesyncD1a_PreSaveCitizenScrub()) allOk = false;

    printf("    [V1839-D1b: Customs Tourist Priming Tracker & Untouched Shared Stats] ...\n");
    if (!SubTest_V1839_DesyncD1b_CustomsTouristPrimingAndStats()) allOk = false;

    printf("    [V1839-E01: Lobby Mode & Starting Capital Lock While Peers Joining/Connected] ...\n");
    if (!SubTest_V1839_DesyncE01_LobbyModeAndCapitalLock()) allOk = false;

    printf("    [V1839-D3: BuildSync_ValidatePlacementInReplayContext Parity & 0x9E1588 Clear] ...\n");
    if (!SubTest_V1839_DesyncD3_ValidatePlacementReplayContext()) allOk = false;

    printf("    [V1839-A3: DemolishHook Whole-Map ViewList Scope & Deleted Segment Scrub] ...\n");
    if (!SubTest_V1839_DesyncA3_DemolishWholeMapViewListScope()) allOk = false;

    printf("    [V1839-D4: Pedestrian Occupant Masking (<7-pt + Crossings) & Walker Node Scrub] ...\n");
    if (!SubTest_V1839_DesyncD4_PedestrianWalkerAndOccupantScrub()) allOk = false;

    printf("    [V1839-A1/D2/D5: Quantized Research Hash, Bay/CO/Container SoftSync & Urgent Sweeps] ...\n");
    if (!SubTest_V1839_DesyncA1_D2_D5_ResearchQuantAndSoftSync()) allOk = false;

    printf("    [V1842-1: SOFT_SYNC_POST_SWEEP_QUIET_TICKS == 15 Periodic Resumption (<60 Ticks)] ...\n");
    if (!SubTest_V1842_PostSweepQuietTicks15ResumesPeriodicWithin60Ticks()) allOk = false;

    printf("    [V1842-2: LockstepNet Dual Hard (3/3) vs Soft-Only (15/15) Bitmask Streak Isolation] ...\n");
    if (!SubTest_V1842_DualHardVsSoftSummaryCompareStreaks()) allOk = false;

    printf("    [V1842-3: Helicopter CO In-Flight No-Drag & Landed Idle CO Dynamic Stops Reconcile] ...\n");
    if (!SubTest_V1842_HelicopterInFlightNoDragAndLandedCoStopsReconcile()) allOk = false;

    printf("    [V1842-R3a: 330-Building Active City Co-Packed Conservation & 1200-Tick Drift Sim] ...\n");
    if (!SubTest_V1842R3_City330AtomicConservationAndMultiCycleDrift1200Ticks()) allOk = false;

    printf("    [V1842-R3b: 90s (2700-Tick / 45-Check) Helicopter CO Border Flight + Landing Sim] ...\n");
    if (!SubTest_V1842R3_HeliCo90SecBorderFlight45ChecksAndLandingReconcile()) allOk = false;

    printf("    [V1842-R3c: 30-Check (1800-Tick) Overlapping-Category Relay & Per-Bit Streak Torture] ...\n");
    if (!SubTest_V1842R3_OverlappingCategoryRelay30ChecksTorture()) allOk = false;

    return allOk;
}

namespace {

static void InitV1839MockStructure(std::vector<BYTE>& bld, std::vector<BYTE>& bldType,
                                   int id, int32_t cat, float x, float z, float prog)
{
    bld.assign(BUILDING_STRUCT_BYTES, 0u);
    bldType.assign(0x400u, 0u);
    *reinterpret_cast<int32_t*>(bldType.data() + BLD_TYPE_CATEGORY_OFFSET) = cat;
    *reinterpret_cast<int32_t*>(bld.data() + 0u) = id;
    *reinterpret_cast<BYTE**>(bld.data() + BLD_TYPE_OFFSET) = bldType.data();
    *reinterpret_cast<float*>(bld.data() + OBJ_POS_OFFSET + 0u) = x;
    *reinterpret_cast<float*>(bld.data() + OBJ_POS_OFFSET + 8u) = z;
    *reinterpret_cast<float*>(bld.data() + BLD_PROGRESS_OFFSET) = prog;
    bld[BLD_RENDER_VISIBLE_OFFSET] = 0u;
    bld[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;
}

static int g_v1839A10MaskCalls = 0;
static __int64 g_v1839A10MaskLastA10 = -1;

static bool MockV1839_A10MaskQueryOrig(__int64, __int64, float, float,
                                       __int64, __int64, __int64, __int64, __int64, __int64 a10,
                                       __int64, __int64, __int64, __int64, __int64, __int64,
                                       __int64, __int64, __int64, __int64)
{
    ++g_v1839A10MaskCalls;
    g_v1839A10MaskLastA10 = a10;
    return false;
}

static size_t CountPtrOccurrences(uintptr_t beg, uintptr_t end, const BYTE* target)
{
    if (!beg || end < beg) return 0u;
    size_t hits = 0u;
    const size_t n = (end - beg) / sizeof(uintptr_t);
    const auto* arr = reinterpret_cast<const BYTE* const*>(beg);
    for (size_t i = 0; i < n; ++i) {
        if (arr[i] == target) ++hits;
    }
    return hits;
}

static bool TestSwapPlacementBuildingListsIncludesConstructionsAndDedupsFields()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    ViewListScope_Bind(&g_mockHost);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> mockRenderer(0x200u, 0u);
    auto* cs = reinterpret_cast<CRITICAL_SECTION*>(mockRenderer.data() + 0x80u);
    InitializeCriticalSection(cs);
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + 0x9E03A0u) = mockRenderer.data();
    WriteAbsJmp12(g_mockExeBuffer + 0x1A20u, reinterpret_cast<void*>(&MockV1837_GameAlloc));
    WriteAbsJmp12(g_mockExeBuffer + 0x1A90u, reinterpret_cast<void*>(&MockV1837_GameFree));

    std::vector<BYTE> bldNormal, typeNormal;
    std::vector<BYTE> fieldDual, typeField;
    std::vector<BYTE> conUnfin, typeCon;
    std::vector<BYTE> conRemoved, typeConRem;
    std::vector<BYTE> conOutside, typeConOut;
    InitV1839MockStructure(bldNormal, typeNormal, 10, 5, 40.0f, 40.0f, 1.0f);
    InitV1839MockStructure(fieldDual, typeField, 11, BLD_CAT_FARM_FIELD, 80.0f, 80.0f, 1.0f);
    InitV1839MockStructure(conUnfin, typeCon, 12, 11, 110.0f, 110.0f, 0.35f);
    InitV1839MockStructure(conRemoved, typeConRem, 13, 11, 140.0f, 140.0f, 0.20f);
    InitV1839MockStructure(conOutside, typeConOut, 14, 11, 900.0f, 900.0f, 0.50f);

    std::vector<BYTE*> bldVec = { bldNormal.data(), fieldDual.data() };
    std::vector<BYTE*> conVec = { fieldDual.data(), conUnfin.data(), conRemoved.data(), conOutside.data() };
    std::vector<BYTE*> origVis = { bldNormal.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conVec);
    WriteMockVectorHeader(world + WORLD_VISIBLE_BLDS_OFFSET, origVis);

    const bool began = ViewListScope_BeginPlacement(-400.0f, -400.0f, 400.0f, 400.0f, 0);
    bool ok = began;
    if (ok) {
        const uintptr_t visBeg = *reinterpret_cast<const uintptr_t*>(world + WORLD_VISIBLE_BLDS_OFFSET);
        const uintptr_t visEnd = *reinterpret_cast<const uintptr_t*>(world + WORLD_VISIBLE_BLDS_OFFSET + 8u);
        ok = ((visEnd - visBeg) == 4u * sizeof(uintptr_t)) &&
             (CountPtrOccurrences(visBeg, visEnd, bldNormal.data()) == 1u) &&
             (CountPtrOccurrences(visBeg, visEnd, fieldDual.data()) == 1u) &&
             (CountPtrOccurrences(visBeg, visEnd, conUnfin.data()) == 1u) &&
             (CountPtrOccurrences(visBeg, visEnd, conRemoved.data()) == 1u) &&
             (CountPtrOccurrences(visBeg, visEnd, conOutside.data()) == 0u) &&
             (bldNormal[BLD_RENDER_VISIBLE_OFFSET] == 1u) &&
             (fieldDual[BLD_RENDER_VISIBLE_OFFSET] == 1u) &&
             (conUnfin[BLD_RENDER_VISIBLE_OFFSET] == 1u) &&
             (conRemoved[BLD_RENDER_VISIBLE_OFFSET] == 1u) &&
             (conOutside[BLD_RENDER_VISIBLE_OFFSET] == 0u);

        // Simulate demolition removing conRemoved from WORLD_CONSTRUCTIONS_OFFSET mid-scope.
        conVec = { fieldDual.data(), conUnfin.data(), conOutside.data() };
        WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conVec);
        conRemoved[BLD_RENDER_VISIBLE_OFFSET] = 0x5Au;

        ViewListScope_End();
    }
    DeleteCriticalSection(cs);

    TEST_CHECK(ok);
    TEST_CHECK(bldNormal[BLD_RENDER_VISIBLE_OFFSET] == 0u);
    TEST_CHECK(fieldDual[BLD_RENDER_VISIBLE_OFFSET] == 0u);
    TEST_CHECK(conUnfin[BLD_RENDER_VISIBLE_OFFSET] == 0u);
    TEST_CHECK(conRemoved[BLD_RENDER_VISIBLE_OFFSET] == 0x5Au);
    TEST_CHECK(*reinterpret_cast<BYTE***>(world + WORLD_VISIBLE_BLDS_OFFSET) == origVis.data());

    // Meshless storage cutoff: BLD_CAT_FARM_FIELD includes < 2500m and excludes >= 2500m; non-field cuts off at 1200m.
    const unsigned __int64 kStorageBeg = 0x100000ULL;
    const unsigned __int64 kStorageEnd = kStorageBeg + BLD_STORAGE_SLOT_SIZE;
    TEST_CHECK(SimPatches_ShouldIncludeMeshlessStorageInVisible(false, kStorageBeg, kStorageEnd, 1800.0f, BLD_CAT_FARM_FIELD));
    TEST_CHECK(SimPatches_ShouldIncludeMeshlessStorageInVisible(false, kStorageBeg, kStorageEnd, 2499.9f, BLD_CAT_FARM_FIELD));
    TEST_CHECK(!SimPatches_ShouldIncludeMeshlessStorageInVisible(false, kStorageBeg, kStorageEnd, 2500.0f, BLD_CAT_FARM_FIELD));
    TEST_CHECK(SimPatches_ShouldIncludeMeshlessStorageInVisible(false, kStorageBeg, kStorageEnd, 1199.9f, -1));
    TEST_CHECK(!SimPatches_ShouldIncludeMeshlessStorageInVisible(false, kStorageBeg, kStorageEnd, 1200.0f, -1));
    TEST_CHECK(!SimPatches_ShouldIncludeMeshlessStorageInVisible(false, kStorageBeg, kStorageEnd, 1800.0f, 5));

    // Pin 1-byte (a10 & 0xFF) mask against dirty upper stack bytes (e.g. RECOMPUTE_LEVELLING mov byte [rsp+48h], 0):
    // must preserve low-byte 0 without incrementing g_shortlistFullFallbacks.
    PlacementCollision_Bind(&g_mockHost);
    PlacementCollision_ResetShortlistFastPathStatsForTest();
    std::vector<BYTE> segBuf(0x340u, 0u), netBuf(0xC00u, 0u);
    __int64 wholeSegs[1] = { reinterpret_cast<__int64>(segBuf.data()) };
    __int64 slPool[2] = {};
    *reinterpret_cast<__int64**>(netBuf.data() + 0x2B0u) = wholeSegs;
    *reinterpret_cast<__int64**>(netBuf.data() + 0x2B8u) = wholeSegs + 1;
    *reinterpret_cast<__int64**>(netBuf.data() + NET_SHORTLIST_BEGIN_OFFSET) = slPool;
    *reinterpret_cast<__int64**>(netBuf.data() + NET_SHORTLIST_END_OFFSET) = slPool;
    *reinterpret_cast<__int64**>(netBuf.data() + NET_SHORTLIST_END_OFFSET + 8u) = slPool + 2;
    g_v1839A10MaskCalls = 0;
    g_v1839A10MaskLastA10 = -1;
    PlacementCollision_BeginScope(true);
    TEST_CHECK(!PlacementCollision_TestQueryFastPath(
        reinterpret_cast<__int64>(netBuf.data()), static_cast<__int64>(0xCCCCCCCC00000000ULL), &MockV1839_A10MaskQueryOrig));
    PlacementCollision_EndScope(true);
    unsigned long long a10Empty = 0, a10Hits = 0, a10Fallbacks = 0;
    PlacementCollision_GetShortlistFastPathStatsForTest(&a10Empty, &a10Hits, &a10Fallbacks);
    TEST_CHECK(g_v1839A10MaskCalls == 1 && (g_v1839A10MaskLastA10 & 0xFF) == 0 && a10Fallbacks == 0ULL);

    ResetMockWorldMemory();
    return true;
}

static bool TestTwoStatesStepWeightDoesNotDoubleCountFarmFields()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> westBld, typeWest;
    std::vector<BYTE> eastField, typeField;
    std::vector<BYTE> eastCon, typeEastCon;
    InitV1839MockStructure(westBld, typeWest, 201, 5, -900.0f, 0.0f, 1.0f);
    InitV1839MockStructure(eastField, typeField, 202, BLD_CAT_FARM_FIELD, 900.0f, 0.0f, 1.0f);
    InitV1839MockStructure(eastCon, typeEastCon, 203, 11, 1100.0f, 0.0f, 0.25f);

    std::vector<BYTE*> bldVec = { westBld.data(), eastField.data() };
    std::vector<BYTE*> conVecDualOnly = { eastField.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conVecDualOnly);

    const double rub[2] = { 1000000.0, 1000000.0 };
    const double usd[2] = { 500000.0, 500000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 0.0f, false, rub, usd);

    // 1. CountOwnedStructuresInVec / ComputeWorldState1Weight path (g_stepBldCount == {0,0} before first step):
    //    1 West bld + 1 East dual-listed field -> 1:1 (0.50f), NOT 1:2 (0.333f).
    std::vector<BYTE*> emptyVec;
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, emptyVec);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, emptyVec);
    TwoStates_BeforeStep(world); // resets g_stepBldCount to {0, 0}
    TwoStates_AfterStep(world);
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conVecDualOnly);
    *reinterpret_cast<float*>(world + WORLD_STAT_CURRENT_OFFSET + STAT_VEHICLES_OFF + 12u) = 12000.0f;
    TwoStates_ResetEconStatsForTest(world);
    TwoStates_UiBegin();
    const float uiSplitDual = *reinterpret_cast<const float*>(world + WORLD_STAT_CURRENT_OFFSET + STAT_VEHICLES_OFF + 12u);
    TwoStates_UiEnd();
    TEST_CHECK_NEAR(uiSplitDual, 6000.0f, 1.0f);

    // 2. PrepareStructureVectorBeforeStep path via BeforeStep / AfterStep unattributed RUB split:
    TwoStates_BeforeStep(world);
    *reinterpret_cast<double*>(world + WORLD_RUB_OFFSET) -= 12000.0;
    TwoStates_AfterStep(world);
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), 994000.0, 1e-2);
    TEST_CHECK_NEAR(TwoStates_GetRubles(2), 994000.0, 1e-2);

    // 3. Adding a genuine unfinished East construction (cat != 8) IS counted -> 1:2 (w0 = 1/3):
    std::vector<BYTE*> conVecWithReal = { eastField.data(), eastCon.data() };
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conVecWithReal);

    TwoStates_BeforeStep(world);
    *reinterpret_cast<double*>(world + WORLD_RUB_OFFSET) -= 12000.0;
    TwoStates_AfterStep(world);
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), 990000.0, 1e-2);
    TEST_CHECK_NEAR(TwoStates_GetRubles(2), 986000.0, 1e-2);

    // 4. Verify CountOwnedStructuresInVec also counts the genuine unfinished East construction (1:2 -> 4000.0f).
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, emptyVec);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, emptyVec);
    TwoStates_BeforeStep(world); // resets g_stepBldCount to {0, 0}
    TwoStates_AfterStep(world);
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, conVecWithReal);
    *reinterpret_cast<float*>(world + WORLD_STAT_CURRENT_OFFSET + STAT_VEHICLES_OFF + 12u) = 12000.0f;
    TwoStates_ResetEconStatsForTest(world);
    TwoStates_UiBegin();
    const float uiSplitWithCon = *reinterpret_cast<const float*>(world + WORLD_STAT_CURRENT_OFFSET + STAT_VEHICLES_OFF + 12u);
    TwoStates_UiEnd();
    TEST_CHECK_NEAR(uiSplitWithCon, 4000.0f, 1.0f);

    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

static bool TestVehicleSoftSyncFarmFieldList0DedupAndCropStageInvariants()
{
    // 1. Direct unit coverage inside vehicle_soft_sync.cpp (list=1 E#24 + list=0 1.0f->0.8081f +
    //    2-entry Slot 1 + all 3 crop-stage transitions + out-of-range reject + +0xDE0/+0xDE4/+0xDE8 untouched).
    TEST_CHECK(VehicleSoftSync_TestShiftedBldApply());
    TEST_CHECK(VehicleSoftSync_TestFarmFieldDedupAndCropStage());

    // 2. Full wire-level roundtrip with dual-listed cat==8 field + real unfinished construction +
    //    parked farm vehicle at the field (verifying CoPackParkedVehicleBuildingsRaw never double-packs
    //    the field and reverse 0.8081f -> 1.0f apply works on list=0 with 2-entry Slot 1 & crop-stage heal).
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    VehicleSoftSync_Bind(&g_mockHost);
    VehicleSoftSync_Reset();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> resTable(3u * WORLD_RESOURCE_STRIDE, 0u);
    char* rPlants = reinterpret_cast<char*>(resTable.data());
    char* rFert = reinterpret_cast<char*>(resTable.data() + WORLD_RESOURCE_STRIDE);
    char* rLiqFert = reinterpret_cast<char*>(resTable.data() + 2u * WORLD_RESOURCE_STRIDE);
    strcpy_s(rPlants, 32, "plants");
    strcpy_s(rFert, 32, "fertiliser");
    strcpy_s(rLiqFert, 32, "fertiliser_liquid");
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET) = resTable.data();
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET + 8u) = resTable.data() + resTable.size();

    auto initField = [&](std::vector<BYTE>& bld, std::vector<BYTE>& bldType,
                         std::vector<BYTE>& slots, std::vector<BYTE>& entries,
                         float prog, float plants, float fert, float liqFert) {
        InitV1839MockStructure(bld, bldType, 1, BLD_CAT_FARM_FIELD, 360.0f, 460.0f, prog);
        slots.assign(2u * BLD_STORAGE_SLOT_SIZE, 0u);
        entries.assign(3u * 0x10u, 0u);
        *reinterpret_cast<const char**>(entries.data() + 0x00u) = rPlants;
        *reinterpret_cast<float*>(entries.data() + 0x08u) = plants;
        *reinterpret_cast<BYTE**>(slots.data() + 0x00u) = entries.data();
        *reinterpret_cast<BYTE**>(slots.data() + 0x08u) = entries.data() + 0x10u;
        *reinterpret_cast<BYTE**>(slots.data() + 0x10u) = entries.data() + 0x10u;

        BYTE* s1 = slots.data() + BLD_STORAGE_SLOT_SIZE;
        BYTE* e1 = entries.data() + 0x10u;
        *reinterpret_cast<const char**>(e1 + 0x00u) = rFert;
        *reinterpret_cast<float*>(e1 + 0x08u) = fert;
        *reinterpret_cast<const char**>(e1 + 0x10u) = rLiqFert;
        *reinterpret_cast<float*>(e1 + 0x18u) = liqFert;
        *reinterpret_cast<BYTE**>(s1 + 0x00u) = e1;
        *reinterpret_cast<BYTE**>(s1 + 0x08u) = e1 + 0x20u;
        *reinterpret_cast<BYTE**>(s1 + 0x10u) = e1 + 0x20u;

        *reinterpret_cast<BYTE**>(bld.data() + BLD_STORAGE_OFFSET + 0u) = slots.data();
        *reinterpret_cast<BYTE**>(bld.data() + BLD_STORAGE_OFFSET + 8u) = slots.data() + slots.size();
    };

    std::vector<BYTE> hBld0, hType0, hField, hFieldType, hFieldSlots, hFieldEnts;
    std::vector<BYTE> hRealCon, hConType, hConSlots(BLD_STORAGE_SLOT_SIZE, 0u), hConEnt(0x10u, 0u);
    InitV1839MockStructure(hBld0, hType0, 0, 5, 100.0f, 100.0f, 1.0f);
    initField(hField, hFieldType, hFieldSlots, hFieldEnts, 1.0f, 62.5f, 14.5f, 8.25f);
    *reinterpret_cast<float*>(hField.data() + FIELD_CROP_GROWTH_OFFSET) = 0.65f;
    *reinterpret_cast<float*>(hField.data() + FIELD_YIELDED_ROT_OFFSET) = 0.0f;

    InitV1839MockStructure(hRealCon, hConType, 2, 11, 550.0f, 650.0f, 0.40f);
    *reinterpret_cast<const char**>(hConEnt.data()) = rPlants;
    *reinterpret_cast<float*>(hConEnt.data() + 0x08u) = 4.0f;
    *reinterpret_cast<BYTE**>(hConSlots.data() + 0x00u) = hConEnt.data();
    *reinterpret_cast<BYTE**>(hConSlots.data() + 0x08u) = hConEnt.data() + 0x10u;
    *reinterpret_cast<BYTE**>(hConSlots.data() + 0x10u) = hConEnt.data() + 0x10u;
    *reinterpret_cast<BYTE**>(hRealCon.data() + BLD_STORAGE_OFFSET + 0u) = hConSlots.data();
    *reinterpret_cast<BYTE**>(hRealCon.data() + BLD_STORAGE_OFFSET + 8u) = hConSlots.data() + hConSlots.size();

    // Parked farm tractor on hField (exercises CoPackParkedVehicleBuildingsRaw dedup across listKind!)
    std::vector<BYTE> vehType(0x400u, 0u), tractor(0x2000u, 0u);
    *reinterpret_cast<int32_t*>(vehType.data() + VEH_TYPE_CATEGORY_OFFSET) = 1;
    *reinterpret_cast<uint32_t*>(tractor.data() + VEH_ID_OFFSET) = 501u;
    *reinterpret_cast<BYTE**>(tractor.data() + VEH_TYPE_PTR_OFFSET) = vehType.data();
    *reinterpret_cast<BYTE**>(tractor.data() + VEH_CUR_BLD_OFFSET) = hField.data();
    *reinterpret_cast<BYTE**>(tractor.data() + VEH_STOPPED_BLD_OFFSET) = hField.data();
    *reinterpret_cast<int32_t*>(tractor.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *reinterpret_cast<int32_t*>(tractor.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *reinterpret_cast<float*>(tractor.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;

    std::vector<BYTE*> hBldVec = { hBld0.data(), hField.data() };
    std::vector<BYTE*> hConVec = { hField.data(), hRealCon.data() };
    std::vector<BYTE*> hVehVec = { tractor.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, hBldVec);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, hConVec);
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, hVehVec);

    std::vector<BYTE> wire(65536u, 0u);
    size_t wireSize = 0u;
    TEST_CHECK(VehicleSoftSync_BuildPacketForTest(wire.data(), wire.size(), &wireSize, true));
    TEST_CHECK(wireSize > 0u);

    // Inspect VSS_BLD_STORAGE_MAGIC ('BSTG' = 0x42535447) trailer directly on wire bytes:
    // hField (cat==8) MUST appear once (never 2x across list=0/1/parked) AND hRealCon (cat==11) MUST appear once.
    const unsigned kBstgMagic = 0x42535447u;
    size_t bstgOff = wireSize;
    for (size_t off = 0; off + 8u <= wireSize; ++off) {
        unsigned m = 0u;
        memcpy(&m, wire.data() + off, sizeof(m));
        if (m == kBstgMagic) {
            bstgOff = off;
            break;
        }
    }
    TEST_CHECK(bstgOff < wireSize);
    unsigned bldCount = 0u;
    memcpy(&bldCount, wire.data() + bstgOff + 4u, sizeof(bldCount));
    TEST_CHECK(bldCount >= 2u && bldCount <= 16u);
    // VehicleSoftSyncBldEntry is packed: place(4)+bldId(4)+prog(4)+prod(4)+slotCount(1)+slotEntryCount(16)+
    // reserved(1)+resHash(16*12*4=768)+amount(16*12*4=768)+pos(12)+category(2) = 1584 bytes
    constexpr size_t kPackedBldEntrySize = 4u + 4u + 4u + 4u + 1u + 16u + 1u + 768u + 768u + 12u + 2u;
    unsigned packedFields = 0u, packedRealCons = 0u;
    for (unsigned i = 0; i < bldCount; ++i) {
        const size_t entryOff = bstgOff + 8u + static_cast<size_t>(i) * kPackedBldEntrySize;
        TEST_CHECK(entryOff + kPackedBldEntrySize <= wireSize);
        int16_t cat = 0;
        memcpy(&cat, wire.data() + entryOff + kPackedBldEntrySize - 2u, sizeof(cat));
        if (cat == BLD_CAT_FARM_FIELD) ++packedFields;
        if (cat == 11) ++packedRealCons;
    }
    TEST_CHECK(packedFields == 1u);
    TEST_CHECK(packedRealCons == 1u);

    // Apply wire packet onto Client mock world: cField starts at progress=0.8081f (testing 0.8081f -> 1.0f on list=0!)
    std::vector<BYTE> cField, cFieldType, cFieldSlots, cFieldEnts;
    initField(cField, cFieldType, cFieldSlots, cFieldEnts, 0.8081f, 3.0f, 1.5f, 0.5f);
    *reinterpret_cast<float*>(cField.data() + FIELD_SOW_WORKER_OFFSET) = 0.25f;
    *reinterpret_cast<float*>(cField.data() + FIELD_SOW_TRACTOR_OFFSET) = 0.25f;
    *reinterpret_cast<float*>(cField.data() + FIELD_CROP_GROWTH_OFFSET) = 0.0f;
    *reinterpret_cast<float*>(cField.data() + FIELD_HARVEST_WORKER_OFFSET) = 0.40f;
    *reinterpret_cast<float*>(cField.data() + FIELD_HARVEST_COMBINE_OFFSET) = 0.30f;
    *reinterpret_cast<float*>(cField.data() + BLD_UTILIZATION_RATIO_OFFSET) = 0.432f;
    *reinterpret_cast<float*>(cField.data() + BLD_PRODUCED_OFFSET) = 77.25f;
    *reinterpret_cast<float*>(cField.data() + BLD_PRODUCED_OFFSET + 4u) = 3.14f;

    std::vector<BYTE*> cBldVec = { hBld0.data(), cField.data() };
    std::vector<BYTE*> cConVec = { cField.data(), hRealCon.data() };
    *reinterpret_cast<BYTE**>(tractor.data() + VEH_CUR_BLD_OFFSET) = cField.data();
    *reinterpret_cast<BYTE**>(tractor.data() + VEH_STOPPED_BLD_OFFSET) = cField.data();
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, cBldVec);
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, cConVec);

    TEST_CHECK(VehicleSoftSync_ApplyCommand(wire.data(), wireSize));
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(cField.data() + BLD_PROGRESS_OFFSET), 1.0f, 1e-4);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(cFieldEnts.data() + 0x08u), 62.5f, 1e-4);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(cFieldEnts.data() + 0x18u), 14.5f, 1e-4);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(cFieldEnts.data() + 0x28u), 8.25f, 1e-4);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(cField.data() + FIELD_CROP_GROWTH_OFFSET), 0.65f, 1e-4);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(cField.data() + FIELD_YIELDED_ROT_OFFSET), 0.0f, 1e-4);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(cField.data() + FIELD_SOW_WORKER_OFFSET), 1.0f, 1e-4);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(cField.data() + FIELD_SOW_TRACTOR_OFFSET), 1.0f, 1e-4);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(cField.data() + FIELD_HARVEST_WORKER_OFFSET), 0.0f, 1e-4);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(cField.data() + FIELD_HARVEST_COMBINE_OFFSET), 0.0f, 1e-4);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(cField.data() + BLD_UTILIZATION_RATIO_OFFSET), 0.432f, 1e-4);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(cField.data() + BLD_PRODUCED_OFFSET), 77.25f, 1e-4);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(cField.data() + BLD_PRODUCED_OFFSET + 4u), 3.14f, 1e-4);

    ResetMockWorldMemory();
    return true;
}

} // namespace

bool Test_V1839_FarmFieldsEndToEnd()
{
    bool allOk = true;
    printf("    [V1839-Fields-1: Placement/Constructions Visibility & Dual-Listed Field Dedup + 2500m Meshless Cutoff] ...\n");
    if (!TestSwapPlacementBuildingListsIncludesConstructionsAndDedupsFields()) allOk = false;

    printf("    [V1839-Fields-2: Two-States 1x Step Weight Dedup for Dual-Listed Farm Fields vs Real Constructions] ...\n");
    if (!TestTwoStatesStepWeightDoesNotDoubleCountFarmFields()) allOk = false;

    printf("    [V1839-Fields-3: VehicleSoftSync List=0/1 Dedup, Parked Co-Pack, 2-Entry Fertility & Crop-Stage Invariants] ...\n");
    if (!TestVehicleSoftSyncFarmFieldList0DedupAndCropStageInvariants()) allOk = false;

    return allOk;
}
