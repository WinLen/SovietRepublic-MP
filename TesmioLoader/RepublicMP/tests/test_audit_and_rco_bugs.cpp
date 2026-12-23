// SPDX-License-Identifier: GPL-3.0-only
// Regression test suites #51-#55, #60, #61:
//   - R2/R3/R1-second-pass sync bugs (#51-#53)
//   - M1 hook fixes & Run/kSites audit regressions (#54)
//   - Audit-7 sync fixes (#55)
//   - Hotfix v1.7.1 (#60) and RCO Rail Construction fixes (#61)

#include "test_harness.h"
#include "../lockstep/hover_tools.h"
#include "../session/smoke_chaos_poison.h"
#include "../world_sync/view_list_scope.h"
#include "imgui.h"
#include "imgui_internal.h"
#include <cmath>
#include <limits>
#include <mutex>

// ---------------------------------------------------------------------------
// Test 51: Milestone M1 — R2 Critical & High Sync Bugs (#1–#4)
// ---------------------------------------------------------------------------

static int g_m1DenomMockCalls = 0;
static BYTE* g_m1DenomLastWorld = nullptr;
static void __fastcall MockCurrencyDenomination(BYTE* world)
{
    ++g_m1DenomMockCalls;
    g_m1DenomLastWorld = world;
}

static int g_m1AutoRepMockCalls = 0;
static BYTE* g_m1AutoRepLastMgr = nullptr;
static BYTE* g_m1AutoRepLastTarget = nullptr;
static BYTE* g_m1AutoRepLastNew = nullptr;
static void __fastcall MockSetAutoReplace(BYTE* mgr, BYTE* targetType, BYTE* newType)
{
    ++g_m1AutoRepMockCalls;
    g_m1AutoRepLastMgr = mgr;
    g_m1AutoRepLastTarget = targetType;
    g_m1AutoRepLastNew = newType;
}

static int g_m1LinesAssignMockCalls = 0;
static BYTE* g_m1LinesAssignLastMgr = nullptr;
static BYTE* g_m1LinesAssignLastLine = nullptr;
static BYTE* g_m1LinesAssignLastVeh = nullptr;
static unsigned char g_m1LinesAssignLastFlag = 0;
static BYTE* g_m1LinesAssignLastZero = (BYTE*)0xDEAD;
static void __fastcall MockLinesAssignVehicle(BYTE* mgr, BYTE* line, BYTE* veh, unsigned char flag, BYTE* zero)
{
    ++g_m1LinesAssignMockCalls;
    g_m1LinesAssignLastMgr = mgr;
    g_m1LinesAssignLastLine = line;
    g_m1LinesAssignLastVeh = veh;
    g_m1LinesAssignLastFlag = flag;
    g_m1LinesAssignLastZero = zero;
}

static bool SubTest_M1_Bug1_CurrencyDenomination()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    GameCalls_ResetSessionState();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    BYTE* curStat = world + WORLD_STAT_CURRENT_OFFSET;

    TEST_CHECK(SITE_DENOMINATION_RVA == 0x83D090u);
    TEST_CHECK(FN_CURRENCY_DENOMINATION_RVA == 0x318460u);
    TEST_CHECK(WINDOW_POPUP_TYPE_OFFSET == 0x34u);
    TEST_CHECK(WINDOW_POPUP_TYPE_DENOMINATION == 0x13);
    TEST_CHECK(CURRENCY_DENOMINATION_DIVISOR == 100.0);
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_DENOMINATION_RVA, FN_CURRENCY_DENOMINATION_RVA));
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_DENOMINATION_RVA), "W") == 0);

    // Null-pointer safety
    TwoStates_CloseDenominationPopups(nullptr);
    TwoStates_ApplyDenomination(nullptr);

    // Resource table & history buffer
    std::vector<BYTE> resTable(4 * WORLD_RESOURCE_STRIDE, 0);
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 0x00) = resTable.data();
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 0x08) = resTable.data() + resTable.size();
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 0x10) = resTable.data() + resTable.size();
    const uintptr_t resSteel = (uintptr_t)(resTable.data() + 0 * WORLD_RESOURCE_STRIDE);
    const uintptr_t resCoal  = (uintptr_t)(resTable.data() + 1 * WORLD_RESOURCE_STRIDE);

    double initRub[2] = { 500000.0, 200000.0 };
    double initUsd[2] = { 100000.0,  50000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_ResetEconStatsForTest(world);

    // Period 1 -> push into history (resVecs[0] must divide moneyValue only, resVecs[8] must stay untouched)
    TwoStates_BeginCommand(1);
    {
        SovietStatResEntry row0 = { resSteel, 40.0f, 8000.0f };
        SovietStatResEntry row8 = { resCoal,  25.0f, 5000.0f };
        TwoStates_LedgerAddForTest(world, &row0, curStat + STAT_RES_VEC_BASE_OFF + 0 * STAT_RES_VEC_STRIDE, 1.0f);
        TwoStates_LedgerAddForTest(world, &row8, curStat + STAT_RES_VEC_BASE_OFF + 8 * STAT_RES_VEC_STRIDE, 1.0f);
        *(float*)(curStat + STAT_VEHICLES_OFF + 4) += 15000.0f;
        *(float*)(curStat + STAT_TOURISM_OFF + 4 * sizeof(float)) += 4200.0f;
        *(double*)(world + WORLD_RUB_OFFSET) -= 15000.0; // seeds g_netTradeRub[0]
        *(double*)(world + WORLD_USD_OFFSET) -= 2000.0;  // seeds g_netTradeUsd[0]
    }
    TwoStates_EndCommand(1);

    std::vector<BYTE> histBuf(STAT_RECORD_SIZE, 0);
    memcpy(histBuf.data(), curStat, STAT_RECORD_SIZE);
    *(int32_t*)(histBuf.data() + 0) = 31;
    *(int32_t*)(histBuf.data() + 4) = 1965;
    *(BYTE**)(world + WORLD_STAT_HISTORY_OFFSET + 0x00) = histBuf.data();
    *(BYTE**)(world + WORLD_STAT_HISTORY_OFFSET + 0x08) = histBuf.data() + STAT_RECORD_SIZE;
    *(BYTE**)(world + WORLD_STAT_HISTORY_OFFSET + 0x10) = histBuf.data() + histBuf.size();
    TwoStates_StatRecordClearForTest(nullptr, curStat);
    TEST_CHECK(TwoStates_GetStateEconHistoryCount(1) == 1);

    // Period 2 current econ activity + integer extraCount invariant check
    TwoStates_BeginCommand(2);
    {
        SovietStatResEntry row0 = { resSteel, 12.5f, 3500.0f };
        SovietStatResEntry row8 = { resCoal,  18.0f, 2200.0f };
        TwoStates_LedgerAddForTest(world, &row0, curStat + STAT_RES_VEC_BASE_OFF + 0 * STAT_RES_VEC_STRIDE, 1.0f);
        TwoStates_LedgerAddForTest(world, &row8, curStat + STAT_RES_VEC_BASE_OFF + 8 * STAT_RES_VEC_STRIDE, 1.0f);
        *(float*)(curStat + STAT_LOANS_OFF + 8) += 9000.0f;
    }
    TwoStates_EndCommand(2);
    TwoStates_SetStateEconExtraCountForTest(1, 0, 77);

    // Open windows: one 0x13 denomination popup and one 0x05 non-denomination popup
    std::vector<BYTE> winDenom(0x40, 0);
    std::vector<BYTE> winOther(0x40, 0);
    *(int32_t*)(winDenom.data() + WINDOW_POPUP_TYPE_OFFSET) = WINDOW_POPUP_TYPE_DENOMINATION;
    *(int32_t*)(winOther.data() + WINDOW_POPUP_TYPE_OFFSET) = 0x05;
    std::vector<BYTE*> openWins = { winDenom.data(), winOther.data() };
    WriteMockVectorHeader(world + WORLD_OPEN_WINDOWS_BEGIN_OFFSET, openWins);

    const double rub1Before = TwoStates_GetRubles(1);
    const double rub2Before = TwoStates_GetRubles(2);
    const double usd1Before = TwoStates_GetDollars(1);
    const double usd2Before = TwoStates_GetDollars(2);
    double netRub1Before = 0.0, netUsd1Before = 0.0;
    TwoStates_GetNetTradeForTest(1, &netRub1Before, &netUsd1Before);

    TwoStates_ApplyDenomination(world);

    // Treasuries & world money divided by 100.0
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), rub1Before / 100.0, 1e-4);
    TEST_CHECK_NEAR(TwoStates_GetRubles(2), rub2Before / 100.0, 1e-4);
    TEST_CHECK_NEAR(TwoStates_GetDollars(1), usd1Before / 100.0, 1e-4);
    TEST_CHECK_NEAR(TwoStates_GetDollars(2), usd2Before / 100.0, 1e-4);
    TEST_CHECK_NEAR(*(double*)(world + WORLD_RUB_OFFSET), (rub1Before + rub2Before) / 100.0, 1e-4);
    TEST_CHECK_NEAR(*(double*)(world + WORLD_USD_OFFSET), (usd1Before + usd2Before) / 100.0, 1e-4);

    double netRub1After = 0.0, netUsd1After = 0.0;
    TwoStates_GetNetTradeForTest(1, &netRub1After, &netUsd1After);
    TEST_CHECK_NEAR(netRub1After, netRub1Before / 100.0, 1e-4);
    TEST_CHECK_NEAR(netUsd1After, netUsd1Before / 100.0, 1e-4);

    // Current econ: resVecs[0] moneyValue / 100 (amountTons unchanged), resVecs[8] untouched, loans / 100, extraCount unchanged
    float tons = 0.0f, val = 0.0f;
    TEST_CHECK(TwoStates_GetStateEconResEntry(2, 0, resSteel, &tons, &val));
    TEST_CHECK_NEAR(tons, 12.5f, 1e-3f);
    TEST_CHECK_NEAR(val, 35.0f, 1e-2f);
    TEST_CHECK(TwoStates_GetStateEconResEntry(2, 8, resCoal, &tons, &val));
    TEST_CHECK_NEAR(tons, 18.0f, 1e-3f);
    TEST_CHECK_NEAR(val, 2200.0f, 1e-2f);

    float loans2[4] = {};
    TwoStates_GetStateEconFloat4ForTest(2, true, loans2);
    TEST_CHECK_NEAR(loans2[2], 90.0f, 1e-2f);
    TEST_CHECK(TwoStates_GetStateEconExtraCountForTest(1, 0) == 77);

    // Historical econ via TwoStates_UiBegin: resVecs[0] moneyValue / 100, resVecs[8] untouched
    TwoStates_UiBegin();
    {
        SovietStatResEntry* h0b = *(SovietStatResEntry**)(histBuf.data() + STAT_RES_VEC_BASE_OFF + 0 * STAT_RES_VEC_STRIDE + 0x00);
        SovietStatResEntry* h0e = *(SovietStatResEntry**)(histBuf.data() + STAT_RES_VEC_BASE_OFF + 0 * STAT_RES_VEC_STRIDE + 0x08);
        SovietStatResEntry* h8b = *(SovietStatResEntry**)(histBuf.data() + STAT_RES_VEC_BASE_OFF + 8 * STAT_RES_VEC_STRIDE + 0x00);
        SovietStatResEntry* h8e = *(SovietStatResEntry**)(histBuf.data() + STAT_RES_VEC_BASE_OFF + 8 * STAT_RES_VEC_STRIDE + 0x08);
        TEST_CHECK(h0b && h0e == h0b + 1);
        TEST_CHECK_NEAR(h0b[0].amountTons, 40.0f, 1e-3f);
        TEST_CHECK_NEAR(h0b[0].moneyValue, 80.0f, 1e-2f);
        TEST_CHECK(h8b && h8e == h8b + 1);
        TEST_CHECK_NEAR(h8b[0].amountTons, 25.0f, 1e-3f);
        TEST_CHECK_NEAR(h8b[0].moneyValue, 5000.0f, 1e-2f);
    }
    TwoStates_UiEnd();

    // Only 0x13 popup closed; 0x05 untouched
    TEST_CHECK(winDenom[0] == 1);
    TEST_CHECK(winOther[0] == 0);

    // GameCalls_IsDenominationCommand + 150-tick cooldown dedup via GameCalls_ApplyCommand
    g_m1DenomMockCalls = 0;
    g_m1DenomLastWorld = nullptr;
    WriteAbsJmp12(g_mockExeBuffer + FN_CURRENCY_DENOMINATION_RVA, (void*)&MockCurrencyDenomination);

    Commands_SetSession(COMMANDS_HOST);
    std::vector<BYTE> msgBuf(256, 0);
    size_t msgSize = 0;
    const unsigned long long denomArgs[7] = { (unsigned long long)(uintptr_t)world, 0, 0, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_CaptureMsgForTest(SITE_DENOMINATION_RVA, denomArgs, msgBuf.data(), msgBuf.size(), &msgSize));
    TEST_CHECK(GameCalls_IsDenominationCommand(msgBuf.data(), msgSize));
    TEST_CHECK(!GameCalls_IsDenominationCommand(msgBuf.data(), msgSize - 1));
    TEST_CHECK(!GameCalls_IsDenominationCommand(nullptr, msgSize));

    std::vector<BYTE> otherMsgBuf(256, 0);
    size_t otherMsgSize = 0;
    std::vector<BYTE> bldDummy(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE*> bldPtrs = { bldDummy.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldPtrs);
    const unsigned long long factoryArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)bldDummy.data(), 1, 1, 0, 0, 0 };
    TEST_CHECK(GameCalls_CaptureMsgForTest(SITE_FACTORY_REPLACE_MACHINES_2_RVA, factoryArgs, otherMsgBuf.data(), otherMsgBuf.size(), &otherMsgSize));
    TEST_CHECK(!GameCalls_IsDenominationCommand(otherMsgBuf.data(), otherMsgSize));

    const double rub1CmdBefore = TwoStates_GetRubles(1);
    TEST_CHECK(GameCalls_ApplyCommand(msgBuf.data(), msgSize));
    TEST_CHECK(g_m1DenomMockCalls == 1);
    TEST_CHECK(g_m1DenomLastWorld == world);
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), rub1CmdBefore / 100.0, 1e-6);

    // Second simultaneous click on same tick: skipped within 150-tick cooldown, still closes open 0x13 popup
    winDenom[0] = 0;
    TEST_CHECK(GameCalls_ApplyCommand(msgBuf.data(), msgSize));
    TEST_CHECK(g_m1DenomMockCalls == 1);
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), rub1CmdBefore / 100.0, 1e-6);
    TEST_CHECK(winDenom[0] == 1);

    // Singleplayer isolation (!Commands_TakeUi()): calls 0x2F9E50 directly without TwoStates
    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    unsigned long long ret = 99;
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_DENOMINATION_RVA, denomArgs, &ret));
    TEST_CHECK(g_m1DenomMockCalls == 2);
    TEST_CHECK(!TwoStates_IsActive());

    return true;
}

static bool SubTest_M1_Bug2_FactoryReplaceMachines()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    TEST_CHECK(SITE_FACTORY_REPLACE_MACHINES_1_RVA == 0x7B36C4u);
    TEST_CHECK(SITE_FACTORY_REPLACE_MACHINES_2_RVA == 0x7B3937u);
    TEST_CHECK(RVA_START_PLANNED_CONSTRUCTION == 0x1C1A50u);

    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_FACTORY_REPLACE_MACHINES_1_RVA, RVA_START_PLANNED_CONSTRUCTION));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_FACTORY_REPLACE_MACHINES_2_RVA, RVA_START_PLANNED_CONSTRUCTION));
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_FACTORY_REPLACE_MACHINES_1_RVA), "WObb") == 0);
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_FACTORY_REPLACE_MACHINES_2_RVA), "WObb") == 0);

    std::vector<BYTE> factoryWest(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> factoryEast(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> officeWest(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> officeEast(BUILDING_STRUCT_BYTES, 0);
    *(int*)factoryWest.data() = 101;
    *(float*)(factoryWest.data() + OBJ_POS_OFFSET) = -500.0f;
    *(int*)factoryEast.data() = 102;
    *(float*)(factoryEast.data() + OBJ_POS_OFFSET) = 500.0f;
    *(int*)officeWest.data() = 103;
    *(float*)(officeWest.data() + OBJ_POS_OFFSET) = -450.0f;
    *(int*)officeEast.data() = 104;
    *(float*)(officeEast.data() + OBJ_POS_OFFSET) = 450.0f;

    std::vector<BYTE*> blds = { factoryWest.data(), factoryEast.data(), officeWest.data(), officeEast.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, blds);

    // Roundtrip "WObb" preserves r8d (0/1) AND r9b (1)
    const unsigned long long inArgs1[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)factoryWest.data(), 0, 1, 0, 0, 0 };
    unsigned long long outArgs1[7] = {};
    TEST_CHECK(GameCalls_CaptureAndRebuildForTest(SITE_FACTORY_REPLACE_MACHINES_1_RVA, inArgs1, outArgs1));
    TEST_CHECK(outArgs1[0] == (unsigned long long)(uintptr_t)world);
    TEST_CHECK(outArgs1[1] == (unsigned long long)(uintptr_t)factoryWest.data());
    TEST_CHECK(outArgs1[2] == 0);
    TEST_CHECK(outArgs1[3] == 1);

    const unsigned long long inArgs2[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)factoryWest.data(), 1, 1, 0, 0, 0 };
    unsigned long long outArgs2[7] = {};
    TEST_CHECK(GameCalls_CaptureAndRebuildForTest(SITE_FACTORY_REPLACE_MACHINES_2_RVA, inArgs2, outArgs2));
    TEST_CHECK(outArgs2[2] == 1);
    TEST_CHECK(outArgs2[3] == 1);

    // Critical TwoStates collision check:
    // factory ReplaceMachines (0x7762E4 / 0x776557) must check args[1] (the factory), NOT world+0xD330 (activeOffice)!
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);

    *(BYTE**)(world + WORLD_ACTIVE_WINDOW_BLD_OFF) = officeEast.data();
    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_FACTORY_REPLACE_MACHINES_1_RVA, inArgs1));
    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_FACTORY_REPLACE_MACHINES_2_RVA, inArgs2));

    *(BYTE**)(world + WORLD_ACTIVE_WINDOW_BLD_OFF) = officeWest.data();
    const unsigned long long eastFactoryArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)factoryEast.data(), 1, 1, 0, 0, 0 };
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_FACTORY_REPLACE_MACHINES_1_RVA, eastFactoryArgs));
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_FACTORY_REPLACE_MACHINES_2_RVA, eastFactoryArgs));

    // Meanwhile SITE_CONSTRUCT_TOOL_START_PLAN_RVA (0x1F4A2D) still checks activeOffice (officeWest allows building on east site)
    const unsigned long long planArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)factoryEast.data(), 0, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_CONSTRUCT_TOOL_START_PLAN_RVA, planArgs));

    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_M1_Bug3_AutoReplaceClear()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    TEST_CHECK(SITE_AUTO_REPLACE_CLEAR_RVA == 0x84FE9Fu);
    TEST_CHECK(RVA_SET_AUTO_REPLACE == 0x63C410u);
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_AUTO_REPLACE_CLEAR_RVA, RVA_SET_AUTO_REPLACE));
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_AUTO_REPLACE_CLEAR_RVA), "Mxx") == 0);

    std::vector<BYTE> vTypes(2 * WORLD_VEHICLE_TYPE_STRIDE, 0);
    BYTE* typeA = vTypes.data();
    BYTE* typeB = vTypes.data() + WORLD_VEHICLE_TYPE_STRIDE;
    snprintf((char*)(typeA + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "vehicles/truck_a.ini");
    snprintf((char*)(typeB + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "media_soviet/vehicles/truck_b.ini");
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 0x00) = vTypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 0x08) = vTypes.data() + vTypes.size();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 0x10) = vTypes.data() + vTypes.size();

    std::vector<BYTE> dummyMgr(64, 0);
    *(BYTE**)(world + WORLD_AUTO_REPLACE_MGR_OFFSET) = dummyMgr.data();

    g_m1AutoRepMockCalls = 0;
    g_m1AutoRepLastMgr = nullptr;
    g_m1AutoRepLastTarget = nullptr;
    g_m1AutoRepLastNew = (BYTE*)0xDEAD;
    WriteAbsJmp12(g_mockExeBuffer + RVA_SET_AUTO_REPLACE, (void*)&MockSetAutoReplace);

    // Positive: ReplayAutoReplace clear (kind=0xB, used=2) resolves targetType by scriptName even when typeIndex differs
    PurchaseMsg clearMsg = {};
    clearMsg.kind = 0xB;
    clearMsg.used = 2;
    clearMsg.typeIndex = 99;
    clearMsg.typeCheck = 0x12345679u;
    clearMsg.resIndex = -1;
    snprintf(clearMsg.scriptName, sizeof(clearMsg.scriptName), "vehicles/truck_b.ini");
    TEST_CHECK(Purchase_ApplyAutoReplaceForTest(clearMsg));
    TEST_CHECK(g_m1AutoRepMockCalls == 1);
    TEST_CHECK(g_m1AutoRepLastMgr == dummyMgr.data());
    TEST_CHECK(g_m1AutoRepLastTarget == typeB);
    TEST_CHECK(g_m1AutoRepLastNew == nullptr);

    // Negative checks: invalid used, invalid kind, unknown scriptName, null manager
    PurchaseMsg badUsed = clearMsg;
    badUsed.used = 1;
    TEST_CHECK(!Purchase_ApplyAutoReplaceForTest(badUsed));

    PurchaseMsg badKind = clearMsg;
    badKind.kind = 1;
    TEST_CHECK(!Purchase_ApplyAutoReplaceForTest(badKind));

    PurchaseMsg unknownType = clearMsg;
    snprintf(unknownType.scriptName, sizeof(unknownType.scriptName), "vehicles/nonexistent.ini");
    TEST_CHECK(!Purchase_ApplyAutoReplaceForTest(unknownType));

    *(BYTE**)(world + WORLD_AUTO_REPLACE_MGR_OFFSET) = nullptr;
    TEST_CHECK(!Purchase_ApplyAutoReplaceForTest(clearMsg));
    *(BYTE**)(world + WORLD_AUTO_REPLACE_MGR_OFFSET) = dummyMgr.data();
    TEST_CHECK(g_m1AutoRepMockCalls == 1);

    // Submit validation (null / out-of-range / unaligned rejected, valid accepted)
    TEST_CHECK(!Purchase_SubmitAutoReplaceClear(nullptr));
    TEST_CHECK(!Purchase_SubmitAutoReplaceClear(typeB + 16));
    TEST_CHECK(!Purchase_SubmitAutoReplaceClear(dummyMgr.data()));
    Commands_SetSession(COMMANDS_HOST);
    TEST_CHECK(Purchase_SubmitAutoReplaceClear(typeB));

    // MP capture via GameCalls_RunSiteForTest: submits command without mutating autoReplaceMgr locally
    const unsigned long long clearArgs[7] = { (unsigned long long)(uintptr_t)dummyMgr.data(), (unsigned long long)(uintptr_t)typeB, 0, 0, 0, 0, 0 };
    unsigned long long ret = 99;
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_AUTO_REPLACE_CLEAR_RVA, clearArgs, &ret));
    TEST_CHECK(g_m1AutoRepMockCalls == 1);

    // SP isolation (!Commands_TakeUi()): invokes 0x63C140(mgr, typeB, nullptr) directly
    Commands_SetSession(COMMANDS_OFF);
    g_m1AutoRepLastTarget = nullptr;
    g_m1AutoRepLastNew = (BYTE*)0xDEAD;
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_AUTO_REPLACE_CLEAR_RVA, clearArgs, &ret));
    TEST_CHECK(g_m1AutoRepMockCalls == 2);
    TEST_CHECK(g_m1AutoRepLastMgr == dummyMgr.data());
    TEST_CHECK(g_m1AutoRepLastTarget == typeB);
    TEST_CHECK(g_m1AutoRepLastNew == nullptr);

    return true;
}

static bool SubTest_M1_Bug4_LineAssignFromLinesList()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    TEST_CHECK(SITE_LINES_LIST_ASSIGN_VEHICLE_RVA == 0x379610u);
    TEST_CHECK(RVA_LINES_ASSIGN_VEHICLE == 0x4BDF90u);
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_LINES_LIST_ASSIGN_VEHICLE_RVA, RVA_LINES_ASSIGN_VEHICLE));
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_LINES_LIST_ASSIGN_VEHICLE_RVA), "MLVbo") == 0);

    std::vector<BYTE> lineMgr(0x40, 0);
    std::vector<BYTE> lineObj(0x90, 0);
    *(int*)(lineObj.data() + 0x04) = 0x11223344;
    *(int*)(lineObj.data() + 0x08) = 0x55667788;
    std::vector<BYTE*> linesVec = { lineObj.data() };
    WriteMockVectorHeader(lineMgr.data() + 0x00, linesVec);
    WriteMockVectorHeader(lineMgr.data() + 0x18, linesVec);
    *(BYTE**)(world + WORLD_LINES_OFFSET) = lineMgr.data();

    std::vector<BYTE> vehWest(0x1800, 0);
    std::vector<BYTE> vehEast(0x1800, 0);
    *(int*)(vehWest.data() + VEH_ID_OFFSET) = 401;
    *(int*)(vehEast.data() + VEH_ID_OFFSET) = 402;
    std::vector<BYTE*> vehVec = { vehWest.data(), vehEast.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehVec);

    const unsigned long long inArgs[7] = {
        (unsigned long long)(uintptr_t)lineMgr.data(),
        (unsigned long long)(uintptr_t)lineObj.data(),
        (unsigned long long)(uintptr_t)vehWest.data(),
        1, 0, 0, 0
    };
    unsigned long long outArgs[7] = {};
    TEST_CHECK(GameCalls_CaptureAndRebuildForTest(SITE_LINES_LIST_ASSIGN_VEHICLE_RVA, inArgs, outArgs));
    TEST_CHECK(outArgs[0] == (unsigned long long)(uintptr_t)lineMgr.data());
    TEST_CHECK(outArgs[1] == (unsigned long long)(uintptr_t)lineObj.data());
    TEST_CHECK(outArgs[2] == (unsigned long long)(uintptr_t)vehWest.data());
    TEST_CHECK(outArgs[3] == 1);
    TEST_CHECK(outArgs[4] == 0);

    // TwoStates vehicle ownership check ('V')
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_RegisterVehicleOwner(401, 1);
    TwoStates_RegisterVehicleOwner(402, 2);

    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_LINES_LIST_ASSIGN_VEHICLE_RVA, inArgs));
    const unsigned long long eastArgs[7] = {
        (unsigned long long)(uintptr_t)lineMgr.data(),
        (unsigned long long)(uintptr_t)lineObj.data(),
        (unsigned long long)(uintptr_t)vehEast.data(),
        1, 0, 0, 0
    };
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_LINES_LIST_ASSIGN_VEHICLE_RVA, eastArgs));
    TwoStates_OnSessionEnded();

    // SP isolation (!Commands_TakeUi()): passes through directly to 0x497AA0(linesMgr, line, veh, 1, 0)
    g_m1LinesAssignMockCalls = 0;
    WriteAbsJmp12(g_mockExeBuffer + RVA_LINES_ASSIGN_VEHICLE, (void*)&MockLinesAssignVehicle);
    unsigned long long ret = 0;
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_LINES_LIST_ASSIGN_VEHICLE_RVA, inArgs, &ret));
    TEST_CHECK(g_m1LinesAssignMockCalls == 1);
    TEST_CHECK(g_m1LinesAssignLastMgr == lineMgr.data());
    TEST_CHECK(g_m1LinesAssignLastLine == lineObj.data());
    TEST_CHECK(g_m1LinesAssignLastVeh == vehWest.data());
    TEST_CHECK(g_m1LinesAssignLastFlag == 1);
    TEST_CHECK(g_m1LinesAssignLastZero == nullptr);

    return true;
}

bool Test_R2Bugs_DenomReplaceAutoReplaceLineSet()
{
    printf("    [Bug #1: Currency Denomination (0x7FC870 -> 0x2F9E50, /100.0, TwoStates & Popups)] ...\n"); fflush(stdout);
    if (!SubTest_M1_Bug1_CurrencyDenomination()) return false;

    printf("    [Bug #2: Factory ReplaceMachines (0x7762E4 & 0x776557 WObb, TwoStates Collision)] ...\n"); fflush(stdout);
    if (!SubTest_M1_Bug2_FactoryReplaceMachines()) return false;

    printf("    [Bug #3: Auto-Replace Rule Clear (0x80F4FE -> 0x63C410, kind=0xB used=2)] ...\n"); fflush(stdout);
    if (!SubTest_M1_Bug3_AutoReplaceClear()) return false;

    printf("    [Bug #4: Line Assignment from Lines List (0x35A870 -> 0x497AA0, MLVbo)] ...\n"); fflush(stdout);
    if (!SubTest_M1_Bug4_LineAssignFromLinesList()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Test 52: Milestone M2 — R3 Medium Sync Bugs (#5–#7)
// ---------------------------------------------------------------------------

static int g_m2DetachMockCalls = 0;
static BYTE* g_m2DetachLastWorld = nullptr;
static BYTE* g_m2DetachLastCitizen = nullptr;
static void __fastcall MockDetachPersonalCar(BYTE* world, BYTE* citizen)
{
    ++g_m2DetachMockCalls;
    g_m2DetachLastWorld = world;
    g_m2DetachLastCitizen = citizen;
    if (!citizen) return;
    BYTE* veh = *(BYTE**)(citizen + CIT_PERSONAL_CAR_OFFSET);
    *(BYTE**)(citizen + CIT_PERSONAL_CAR_OFFSET) = nullptr;
    if (veh) {
        *(BYTE**)(veh + VEH_OWNER_CITIZEN_OFFSET) = nullptr;
    }
}

static int g_m2DepotMockCalls = 0;
static BYTE* g_m2DepotLastWorld = nullptr;
static BYTE* g_m2DepotLastVeh = nullptr;
static unsigned char g_m2DepotLastArgs[4] = {};
static void __fastcall MockSendToDepot(BYTE* world, BYTE* veh, unsigned char a3, unsigned char a4, unsigned char a5, unsigned char a6)
{
    ++g_m2DepotMockCalls;
    g_m2DepotLastWorld = world;
    g_m2DepotLastVeh = veh;
    g_m2DepotLastArgs[0] = a3;
    g_m2DepotLastArgs[1] = a4;
    g_m2DepotLastArgs[2] = a5;
    g_m2DepotLastArgs[3] = a6;
}

static int g_m2InitSlidersMockCalls = 0;
static unsigned char g_m2InitSlidersLastFlag = 0xFF;
static void __fastcall MockInitResSliders(BYTE* /*world*/, BYTE* /*bld*/, unsigned char zeroThresholds)
{
    ++g_m2InitSlidersMockCalls;
    g_m2InitSlidersLastFlag = zeroThresholds;
}

static int g_m2FactoryQueueMockCalls = 0;
static BYTE* g_m2FactoryQueueLastBld = nullptr;
static void __fastcall MockRecomputeFactoryQueueLimit(BYTE* /*unused*/, BYTE* bld)
{
    ++g_m2FactoryQueueMockCalls;
    g_m2FactoryQueueLastBld = bld;
    if (!bld) return;
    BYTE* qBeg = *(BYTE**)(bld + BLD_FACTORY_QUEUE_BEGIN_OFFSET);
    BYTE* qEnd = *(BYTE**)(bld + BLD_FACTORY_QUEUE_END_OFFSET);
    if (!qBeg || qEnd <= qBeg) return;
    const size_t count = (size_t)(qEnd - qBeg) / FACTORY_QUEUE_ENTRY_STRIDE;
    const int maxWorkers = *(const int*)(bld + BLD_FACTORY_MAX_WORKERS_OFFSET);
    for (size_t i = 0; i < count; ++i) {
        BYTE* entry = qBeg + i * FACTORY_QUEUE_ENTRY_STRIDE;
        const BYTE* tmplVeh = *(const BYTE* const*)(entry + 0x20);
        int limit = tmplVeh ? *(const int*)tmplVeh : 0;
        if (maxWorkers > 0 && limit > maxWorkers) limit = maxWorkers;
        if (limit < 1) limit = 1;
        *(int*)(entry + 0x0C) = limit;
    }
}

static bool SubTest_M2_Bug5_RecallPersonalCars()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    TEST_CHECK(RVA_DETACH_PERSONAL_CAR == 0x873370u);
    TEST_CHECK(SITE_RECALL_DETACH_PERSONAL_CAR_RVA == 0x7DF968u);
    TEST_CHECK(SITE_RECALL_SEND_TO_DEPOT_RVA == 0x7DF98Bu);
    TEST_CHECK(VEH_OWNER_CITIZEN_OFFSET == 0x04E8u);
    TEST_CHECK(CIT_PERSONAL_CAR_OFFSET == 0x0688u);

    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_RECALL_DETACH_PERSONAL_CAR_RVA, RVA_DETACH_PERSONAL_CAR));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_RECALL_SEND_TO_DEPOT_RVA, 0x41F0F0u));
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_RECALL_DETACH_PERSONAL_CAR_RVA), "WV") == 0);
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_RECALL_SEND_TO_DEPOT_RVA), "WVbbbb") == 0);

    g_m2DetachMockCalls = 0;
    g_m2DetachLastWorld = nullptr;
    g_m2DetachLastCitizen = nullptr;
    g_m2DepotMockCalls = 0;
    g_m2DepotLastWorld = nullptr;
    g_m2DepotLastVeh = nullptr;
    memset(g_m2DepotLastArgs, 0, sizeof(g_m2DepotLastArgs));
    WriteAbsJmp12(g_mockExeBuffer + RVA_DETACH_PERSONAL_CAR, (void*)&MockDetachPersonalCar);
    WriteAbsJmp12(g_mockExeBuffer + 0x41F0F0u, (void*)&MockSendToDepot);

    std::vector<BYTE> bldWest(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> bldEast(BUILDING_STRUCT_BYTES, 0);
    *(int*)bldWest.data() = 201;
    *(float*)(bldWest.data() + OBJ_POS_OFFSET) = -400.0f;
    *(int*)bldEast.data() = 202;
    *(float*)(bldEast.data() + OBJ_POS_OFFSET) = 400.0f;
    std::vector<BYTE*> blds = { bldWest.data(), bldEast.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, blds);

    std::vector<BYTE> vehWest(0x1800, 0);
    std::vector<BYTE> vehEast(0x1800, 0);
    std::vector<BYTE> citWest(0x800, 0);
    std::vector<BYTE> citEast(0x800, 0);
    *(int*)(vehWest.data() + VEH_ID_OFFSET) = 501;
    *(BYTE**)(vehWest.data() + VEH_HOME_OFFSET) = bldWest.data();
    *(BYTE**)(vehWest.data() + VEH_OWNER_CITIZEN_OFFSET) = citWest.data();
    *(BYTE**)(citWest.data() + CIT_PERSONAL_CAR_OFFSET) = vehWest.data();

    *(int*)(vehEast.data() + VEH_ID_OFFSET) = 502;
    *(BYTE**)(vehEast.data() + VEH_HOME_OFFSET) = bldEast.data();
    *(BYTE**)(vehEast.data() + VEH_OWNER_CITIZEN_OFFSET) = citEast.data();
    *(BYTE**)(citEast.data() + CIT_PERSONAL_CAR_OFFSET) = vehEast.data();

    std::vector<BYTE*> vehs = { vehWest.data(), vehEast.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehs);

    // Capture converts citizen -> vehWest, rebuild restores vehWest
    const unsigned long long detachInArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)citWest.data(), 0, 0, 0, 0, 0 };
    unsigned long long detachOutArgs[7] = {};
    TEST_CHECK(GameCalls_CaptureAndRebuildForTest(SITE_RECALL_DETACH_PERSONAL_CAR_RVA, detachInArgs, detachOutArgs));
    TEST_CHECK(detachOutArgs[0] == (unsigned long long)(uintptr_t)world);
    TEST_CHECK(detachOutArgs[1] == (unsigned long long)(uintptr_t)vehWest.data());

    // TwoStates ownership check on converted personal car
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_RECALL_DETACH_PERSONAL_CAR_RVA, detachInArgs));
    const unsigned long long eastDetachArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)citEast.data(), 0, 0, 0, 0, 0 };
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_RECALL_DETACH_PERSONAL_CAR_RVA, eastDetachArgs));

    // Capture message before running site (for idempotent replay check later)
    std::vector<BYTE> detachMsg(256, 0);
    size_t detachMsgSize = 0;
    TEST_CHECK(GameCalls_CaptureMsgForTest(SITE_RECALL_DETACH_PERSONAL_CAR_RVA, detachInArgs, detachMsg.data(), detachMsg.size(), &detachMsgSize));

    // MP capture (COMMANDS_HOST): queues both calls without mutating citizen/vehicle locally
    Commands_SetSession(COMMANDS_HOST);
    const unsigned long long depotArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)vehWest.data(), 0, 0, 1, 1, 0 };
    unsigned long long ret = 99;
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_RECALL_DETACH_PERSONAL_CAR_RVA, detachInArgs, &ret));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_RECALL_SEND_TO_DEPOT_RVA, depotArgs, &ret));
    TEST_CHECK(g_m2DetachMockCalls == 0);
    TEST_CHECK(g_m2DepotMockCalls == 0);
    TEST_CHECK(*(BYTE**)(vehWest.data() + VEH_OWNER_CITIZEN_OFFSET) == citWest.data());
    TEST_CHECK(*(BYTE**)(citWest.data() + CIT_PERSONAL_CAR_OFFSET) == vehWest.data());

    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_m2DetachMockCalls == 1);
    TEST_CHECK(g_m2DetachLastWorld == world);
    TEST_CHECK(g_m2DetachLastCitizen == citWest.data());
    TEST_CHECK(*(BYTE**)(vehWest.data() + VEH_OWNER_CITIZEN_OFFSET) == nullptr);
    TEST_CHECK(*(BYTE**)(citWest.data() + CIT_PERSONAL_CAR_OFFSET) == nullptr);
    TEST_CHECK(g_m2DepotMockCalls == 1);
    TEST_CHECK(g_m2DepotLastWorld == world);
    TEST_CHECK(g_m2DepotLastVeh == vehWest.data());
    TEST_CHECK(g_m2DepotLastArgs[0] == 0 && g_m2DepotLastArgs[1] == 0 &&
               g_m2DepotLastArgs[2] == 1 && g_m2DepotLastArgs[3] == 1);

    // Idempotent second replay after already detached: cleanly skips without calling 0x831DF0
    TEST_CHECK(GameCalls_ApplyCommand(detachMsg.data(), detachMsgSize));
    TEST_CHECK(g_m2DetachMockCalls == 1);

    // Singleplayer isolation (!Commands_TakeUi()): passes straight through to 0x831DF0 and 0x3FBD00
    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    *(BYTE**)(vehWest.data() + VEH_OWNER_CITIZEN_OFFSET) = citWest.data();
    *(BYTE**)(citWest.data() + CIT_PERSONAL_CAR_OFFSET) = vehWest.data();
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_RECALL_DETACH_PERSONAL_CAR_RVA, detachInArgs, &ret));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_RECALL_SEND_TO_DEPOT_RVA, depotArgs, &ret));
    TEST_CHECK(g_m2DetachMockCalls == 2);
    TEST_CHECK(g_m2DepotMockCalls == 2);
    TEST_CHECK(*(BYTE**)(citWest.data() + CIT_PERSONAL_CAR_OFFSET) == nullptr);

    return true;
}

static bool SubTest_M2_Bug6_AutoBuyExportSliders()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BuildingSwitches_Reset();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    TEST_CHECK(SITE_BLD_INIT_SLIDERS_DISABLE_RVA == 0x747D7Bu);
    TEST_CHECK(SITE_BLD_AUTO_BUY_DISABLE_RVA == 0x747D8Du);
    TEST_CHECK(SITE_AUTO_BUY_DISABLE_AFTER_RVA == 0x747D92u);
    TEST_CHECK(SITE_AUTO_BUY_DISABLE_SKIP_RVA == 0x747D99u);
    TEST_CHECK(SITE_BLD_INIT_SLIDERS_CANCEL_RVA == 0x747E10u);
    TEST_CHECK(SITE_MANUAL_BUY_AFTER_RVA == 0x747EA0u);
    TEST_CHECK(SITE_MANUAL_BUY_SKIP_RVA == 0x747EA7u);
    TEST_CHECK(SITE_BLD_AUTO_BUY_APPLY_RVA == 0x747F22u);
    TEST_CHECK(SITE_AUTO_BUY_APPLY_AFTER_RVA == 0x747F27u);
    TEST_CHECK(SITE_AUTO_BUY_APPLY_SKIP_RVA == 0x747F2Eu);

    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_BLD_INIT_SLIDERS_DISABLE_RVA, BLD_INIT_RES_SLIDERS_RVA));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_BLD_INIT_SLIDERS_CANCEL_RVA, BLD_INIT_RES_SLIDERS_RVA));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_BLD_AUTO_BUY_DISABLE_RVA, BLD_APPLY_AUTO_BUY_RVA));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_BLD_AUTO_BUY_APPLY_RVA, BLD_APPLY_AUTO_BUY_RVA));
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_BLD_INIT_SLIDERS_DISABLE_RVA), "WBb") == 0);
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_BLD_INIT_SLIDERS_CANCEL_RVA), "WBb") == 0);
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_BLD_AUTO_BUY_DISABLE_RVA), "WBI") == 0);
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_BLD_AUTO_BUY_APPLY_RVA), "WBI") == 0);

    g_m2InitSlidersMockCalls = 0;
    g_m2InitSlidersLastFlag = 0xFF;
    WriteAbsJmp12(g_mockExeBuffer + BLD_INIT_RES_SLIDERS_RVA, (void*)&MockInitResSliders);

    std::vector<BYTE> bldWest(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> bldEast(BUILDING_STRUCT_BYTES, 0);
    *(int*)bldWest.data() = 301;
    *(float*)(bldWest.data() + OBJ_POS_OFFSET) = -350.0f;
    *(int*)bldEast.data() = 302;
    *(float*)(bldEast.data() + OBJ_POS_OFFSET) = 350.0f;
    std::vector<BYTE*> blds = { bldWest.data(), bldEast.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, blds);

    // Setup 1 storage slot with 3 entries on bldWest (non-zero initial +0x0C thresholds)
    std::vector<BYTE> slotBuf(BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> bldEntries(3 * 0x10, 0);
    *(float*)(bldEntries.data() + 0 * 0x10 + 0x0C) = 99.0f;
    *(float*)(bldEntries.data() + 1 * 0x10 + 0x0C) = 50.0f;
    *(float*)(bldEntries.data() + 2 * 0x10 + 0x0C) = 25.0f;
    *(BYTE**)(slotBuf.data() + 0x00) = bldEntries.data();
    *(BYTE**)(slotBuf.data() + 0x08) = bldEntries.data() + bldEntries.size();
    *(BYTE**)(slotBuf.data() + 0x10) = bldEntries.data() + bldEntries.size();
    *(BYTE**)(bldWest.data() + BLD_STORAGE_OFFSET + 0x00) = slotBuf.data();
    *(BYTE**)(bldWest.data() + BLD_STORAGE_OFFSET + 0x08) = slotBuf.data() + slotBuf.size();
    *(BYTE**)(bldWest.data() + BLD_STORAGE_OFFSET + 0x10) = slotBuf.data() + slotBuf.size();
    *(int*)(bldWest.data() + BLD_EXPORT_MODE_OFFSET) = 1;

    // Setup UI slider vector at world + WORLD_UI_RES_SLIDERS_OFFSET
    std::vector<BYTE> uiSlot(BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> uiEntries(3 * 0x10, 0);
    *(float*)(uiEntries.data() + 0 * 0x10 + 0x0C) = 12.0f;
    *(float*)(uiEntries.data() + 1 * 0x10 + 0x0C) = 0.0f;
    *(float*)(uiEntries.data() + 2 * 0x10 + 0x0C) = 3.5f;
    *(BYTE**)(uiSlot.data() + 0x00) = uiEntries.data();
    *(BYTE**)(uiSlot.data() + 0x08) = uiEntries.data() + uiEntries.size();
    *(BYTE**)(world + WORLD_UI_RES_SLIDERS_OFFSET + 0x00) = uiSlot.data();
    *(BYTE**)(world + WORLD_UI_RES_SLIDERS_OFFSET + 0x08) = uiSlot.data() + uiSlot.size();

    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    Commands_SetSession(COMMANDS_HOST);

    // 1. CALL_LOCAL slider init sites execute immediately in MP without submitting commands
    const unsigned long long initDisableArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)bldWest.data(), 1, 0, 0, 0, 0 };
    const unsigned long long initCancelArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)bldWest.data(), 0, 0, 0, 0, 0 };
    unsigned long long ret = 99;
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_BLD_INIT_SLIDERS_DISABLE_RVA, initDisableArgs, &ret));
    TEST_CHECK(g_m2InitSlidersMockCalls == 1 && g_m2InitSlidersLastFlag == 1);
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_BLD_INIT_SLIDERS_CANCEL_RVA, initCancelArgs, &ret));
    TEST_CHECK(g_m2InitSlidersMockCalls == 2 && g_m2InitSlidersLastFlag == 0);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    // 2. Apply Auto-Buy (0x711C72, RUB=4): skips +7 retAddr, does not mutate locally, then applies at boundary
    const unsigned long long applyRubArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)bldWest.data(), 4, 0, 0, 0, 0 };
    unsigned long long retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_APPLY_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_BLD_AUTO_BUY_APPLY_RVA, applyRubArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_APPLY_SKIP_RVA));
    TEST_CHECK(*(float*)(bldEntries.data() + 0 * 0x10 + 0x0C) == 99.0f);
    TEST_CHECK(*(int*)(bldWest.data() + BLD_EXPORT_MODE_OFFSET) == 1);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));

    // Reset BLD_INIT_RES_SLIDERS_RVA byte to 0 so ApplyAutoBuy exercises ApplyAutoBuyFallback directly
    g_mockExeBuffer[BLD_INIT_RES_SLIDERS_RVA] = 0;
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK_NEAR(*(float*)(bldEntries.data() + 0 * 0x10 + 0x0C), 12.0f, 1e-4f);
    TEST_CHECK_NEAR(*(float*)(bldEntries.data() + 1 * 0x10 + 0x0C), 0.0f, 1e-4f);
    TEST_CHECK_NEAR(*(float*)(bldEntries.data() + 2 * 0x10 + 0x0C), 3.5f, 1e-4f);
    TEST_CHECK(*(int*)(bldWest.data() + BLD_AUTO_BUY_MODE_OFFSET) == 4);
    TEST_CHECK(*(int*)(bldWest.data() + BLD_EXPORT_MODE_OFFSET) == 0);

    // 3. Apply Auto-Buy with empty UI slider vector (m.count == 0, USD=3): clears all +0x0C and sets +0x9E8 = 3
    memset(world + WORLD_UI_RES_SLIDERS_OFFSET, 0, 24);
    *(int*)(bldWest.data() + BLD_EXPORT_MODE_OFFSET) = 1;
    const unsigned long long applyUsdArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)bldWest.data(), 3, 0, 0, 0, 0 };
    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_APPLY_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_BLD_AUTO_BUY_APPLY_RVA, applyUsdArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_APPLY_SKIP_RVA));
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK_NEAR(*(float*)(bldEntries.data() + 0 * 0x10 + 0x0C), 0.0f, 1e-4f);
    TEST_CHECK_NEAR(*(float*)(bldEntries.data() + 2 * 0x10 + 0x0C), 0.0f, 1e-4f);
    TEST_CHECK(*(int*)(bldWest.data() + BLD_AUTO_BUY_MODE_OFFSET) == 3);
    TEST_CHECK(*(int*)(bldWest.data() + BLD_EXPORT_MODE_OFFSET) == 0);

    // 4. Disable Auto-Buy (0x711ADD): skips +7 retAddr, clears +0x9E8 = 0 and zeroes +0x0C
    *(float*)(bldEntries.data() + 0 * 0x10 + 0x0C) = 7.0f;
    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_DISABLE_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_BLD_AUTO_BUY_DISABLE_RVA, applyUsdArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_DISABLE_SKIP_RVA));
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(*(int*)(bldWest.data() + BLD_AUTO_BUY_MODE_OFFSET) == 0);
    TEST_CHECK_NEAR(*(float*)(bldEntries.data() + 0 * 0x10 + 0x0C), 0.0f, 1e-4f);

    // 5. Manual-Buy (0x711BEB) also skips +7 retAddr (0x711BF0 -> 0x711BF7), and TwoStates refuses East building while still advancing retAddr
    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_MANUAL_BUY_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_BLD_MANUAL_BUY_RES_RVA, applyUsdArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_MANUAL_BUY_SKIP_RVA));

    const unsigned long long eastArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)bldEast.data(), 3, 0, 0, 0, 0 };
    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_APPLY_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_BLD_AUTO_BUY_APPLY_RVA, eastArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_APPLY_SKIP_RVA));
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    // 6. Waiting Lobby blocks capture AND advances +7 retAddr for all three sites
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    TEST_CHECK(SaveSync_IsWaitingLobbyActive());

    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_DISABLE_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_BLD_AUTO_BUY_DISABLE_RVA, applyUsdArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_DISABLE_SKIP_RVA));

    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_MANUAL_BUY_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_BLD_MANUAL_BUY_RES_RVA, applyUsdArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_MANUAL_BUY_SKIP_RVA));

    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_APPLY_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_BLD_AUTO_BUY_APPLY_RVA, applyUsdArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_APPLY_SKIP_RVA));
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");

    // 7. Singleplayer isolation (!Commands_TakeUi()): retAddr left untouched (0x711AE2/0x711BF0/0x711C77)
    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    g_mockExeBuffer[BLD_APPLY_AUTO_BUY_RVA] = 0xC3;
    g_mockExeBuffer[BLD_MANUAL_BUY_RES_RVA] = 0xC3;

    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_DISABLE_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_BLD_AUTO_BUY_DISABLE_RVA, applyUsdArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_DISABLE_AFTER_RVA));

    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_MANUAL_BUY_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_BLD_MANUAL_BUY_RES_RVA, applyUsdArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_MANUAL_BUY_AFTER_RVA));

    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_APPLY_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_BLD_AUTO_BUY_APPLY_RVA, applyUsdArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_AUTO_BUY_APPLY_AFTER_RVA));
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    return true;
}

static bool SubTest_M2_Bug7_FactoryQueueWorkerLimit()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    SettingsSync_LockstepReset();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    TEST_CHECK(RVA_RECOMPUTE_FACTORY_QUEUE_LIMIT == 0x1C53E0u);
    TEST_CHECK(SITE_FACTORY_QUEUE_LIMIT_DEC_RVA == 0x78A026u);
    TEST_CHECK(SITE_FACTORY_QUEUE_LIMIT_INC_RVA == 0x78A56Bu);
    TEST_CHECK(BLD_FACTORY_MAX_WORKERS_OFFSET == 0x0DF0u);
    TEST_CHECK(BLD_FACTORY_QUEUE_BEGIN_OFFSET == 0x0FF0u);
    TEST_CHECK(BLD_FACTORY_QUEUE_END_OFFSET == 0x0FF8u);
    TEST_CHECK(FACTORY_QUEUE_ENTRY_STRIDE == 0x48u);

    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_FACTORY_QUEUE_LIMIT_DEC_RVA, RVA_RECOMPUTE_FACTORY_QUEUE_LIMIT));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_FACTORY_QUEUE_LIMIT_INC_RVA, RVA_RECOMPUTE_FACTORY_QUEUE_LIMIT));
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_FACTORY_QUEUE_LIMIT_DEC_RVA), "xB") == 0);
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_FACTORY_QUEUE_LIMIT_INC_RVA), "xB") == 0);

    g_m2FactoryQueueMockCalls = 0;
    g_m2FactoryQueueLastBld = nullptr;
    WriteAbsJmp12(g_mockExeBuffer + RVA_RECOMPUTE_FACTORY_QUEUE_LIMIT, (void*)&MockRecomputeFactoryQueueLimit);

    std::vector<BYTE> bldType(0x400, 0);
    *(int*)(bldType.data() + BLD_TYPE_CAT_OFF) = 0x15;
    std::vector<BYTE> factoryWest(BUILDING_STRUCT_BYTES, 0);
    *(int*)factoryWest.data() = 401;
    *(BYTE**)(factoryWest.data() + 0x318) = bldType.data();
    *(float*)(factoryWest.data() + OBJ_POS_OFFSET + 0) = -200.0f;
    *(float*)(factoryWest.data() + OBJ_POS_OFFSET + 8) = -150.0f;
    TEST_CHECK(SettingsSync_OwnsBuildingWord(factoryWest.data(), BLD_FACTORY_MAX_WORKERS_OFFSET));

    std::vector<BYTE> nonFactoryBld(BUILDING_STRUCT_BYTES, 0);
    *(int*)nonFactoryBld.data() = 402;
    *(BYTE**)(nonFactoryBld.data() + 0x318) = bldType.data();
    *(float*)(nonFactoryBld.data() + OBJ_POS_OFFSET + 0) = -260.0f;
    *(float*)(nonFactoryBld.data() + OBJ_POS_OFFSET + 8) = -150.0f;

    std::vector<BYTE> tmplVehA(16, 0);
    std::vector<BYTE> tmplVehB(16, 0);
    *(int*)tmplVehA.data() = 10;
    *(int*)tmplVehB.data() = 30;
    std::vector<BYTE> queueBuf(2 * FACTORY_QUEUE_ENTRY_STRIDE, 0);
    *(BYTE**)(queueBuf.data() + 0 * FACTORY_QUEUE_ENTRY_STRIDE + 0x20) = tmplVehA.data();
    *(int*)(queueBuf.data() + 0 * FACTORY_QUEUE_ENTRY_STRIDE + 0x0C) = 10;
    *(BYTE**)(queueBuf.data() + 1 * FACTORY_QUEUE_ENTRY_STRIDE + 0x20) = tmplVehB.data();
    *(int*)(queueBuf.data() + 1 * FACTORY_QUEUE_ENTRY_STRIDE + 0x0C) = 20;

    *(int*)(factoryWest.data() + BLD_FACTORY_MAX_WORKERS_OFFSET) = 20;
    *(BYTE**)(factoryWest.data() + BLD_FACTORY_QUEUE_BEGIN_OFFSET) = queueBuf.data();
    *(BYTE**)(factoryWest.data() + BLD_FACTORY_QUEUE_END_OFFSET) = queueBuf.data() + queueBuf.size();
    *(BYTE**)(factoryWest.data() + BLD_FACTORY_QUEUE_END_OFFSET + 8) = queueBuf.data() + queueBuf.size();

    std::vector<BYTE*> blds = { factoryWest.data(), nonFactoryBld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, blds);

    // 1. SettingsSync FOLLOW_FACTORY_QUEUE updates entry+0x0C when bld+0xDF0 changes on active queue
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    Commands_SetSession(COMMANDS_HOST);
    SettingsSync_LockstepBaseline();

    *(int*)(factoryWest.data() + BLD_FACTORY_MAX_WORKERS_OFFSET) = 12;
    SettingsSync_LockstepDetect();
    TEST_CHECK(*(int*)(factoryWest.data() + BLD_FACTORY_MAX_WORKERS_OFFSET) == 20);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(*(int*)(factoryWest.data() + BLD_FACTORY_MAX_WORKERS_OFFSET) == 12);
    TEST_CHECK(g_m2FactoryQueueMockCalls == 1);
    TEST_CHECK(g_m2FactoryQueueLastBld == factoryWest.data());
    TEST_CHECK(*(int*)(queueBuf.data() + 0 * FACTORY_QUEUE_ENTRY_STRIDE + 0x0C) == 10);
    TEST_CHECK(*(int*)(queueBuf.data() + 1 * FACTORY_QUEUE_ENTRY_STRIDE + 0x0C) == 12);

    // Clamp to >= 1 when maxWorkers == 1 and blueprint == 0
    SettingsSync_LockstepBaseline();
    *(int*)tmplVehA.data() = 0;
    *(int*)(factoryWest.data() + BLD_FACTORY_MAX_WORKERS_OFFSET) = 1;
    SettingsSync_LockstepDetect();
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_m2FactoryQueueMockCalls == 2);
    TEST_CHECK(*(int*)(queueBuf.data() + 0 * FACTORY_QUEUE_ENTRY_STRIDE + 0x0C) == 1);
    TEST_CHECK(*(int*)(queueBuf.data() + 1 * FACTORY_QUEUE_ENTRY_STRIDE + 0x0C) == 1);

    // 2. Empty queue (bld+0xFF0 == bld+0xFF8) must NOT invoke 0x1AC720
    SettingsSync_LockstepBaseline();
    *(int*)(nonFactoryBld.data() + BLD_FACTORY_MAX_WORKERS_OFFSET) = 8;
    SettingsSync_LockstepDetect();
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(*(int*)(nonFactoryBld.data() + BLD_FACTORY_MAX_WORKERS_OFFSET) == 8);
    TEST_CHECK(g_m2FactoryQueueMockCalls == 2);

    // 3. CALL_PRESENTATION sites (0x7522CE / 0x75281B, "xB"): suppressed in MP, direct in SP
    const unsigned long long siteArgs[7] = { 0, (unsigned long long)(uintptr_t)factoryWest.data(), 0, 0, 0, 0, 0 };
    unsigned long long ret = 99;
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_FACTORY_QUEUE_LIMIT_DEC_RVA, siteArgs, &ret));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_FACTORY_QUEUE_LIMIT_INC_RVA, siteArgs, &ret));
    TEST_CHECK(g_m2FactoryQueueMockCalls == 2);

    SettingsSync_LockstepReset();
    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();

    TEST_CHECK(GameCalls_RunSiteForTest(SITE_FACTORY_QUEUE_LIMIT_DEC_RVA, siteArgs, &ret));
    TEST_CHECK(g_m2FactoryQueueMockCalls == 3);
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_FACTORY_QUEUE_LIMIT_INC_RVA, siteArgs, &ret));
    TEST_CHECK(g_m2FactoryQueueMockCalls == 4);
    (void)world;

    return true;
}

bool Test_R3Bugs_PersonalCarAutoBuyFactoryQueue()
{
    printf("    [Bug #5: Recall Personal Cars (0x7A1C28 -> 0x831DF0, 0x7A1C4B -> 0x3FBD00)] ...\n"); fflush(stdout);
    if (!SubTest_M2_Bug5_RecallPersonalCars()) return false;

    printf("    [Bug #6: Auto-Buy/Export Sliders (0x711ACB/0x711B60/0x711ADD/0x711C72, +7 Skip, KIND_AUTO_BUY)] ...\n"); fflush(stdout);
    if (!SubTest_M2_Bug6_AutoBuyExportSliders()) return false;

    printf("    [Bug #7: Factory Queue Worker Limit (0x7522CE/0x75281B, FOLLOW_FACTORY_QUEUE -> 0x1AC720)] ...\n"); fflush(stdout);
    if (!SubTest_M2_Bug7_FactoryQueueWorkerLimit()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Test 53: Milestone M3 — R1 Second-Pass Audit Fixes (BioWaste / SetForBio / 0x30D120)
// ---------------------------------------------------------------------------

static int g_m3WasteSplitCalls = 0;
static BYTE* g_m3WasteSplitLastBld = nullptr;
static BYTE* g_m3WasteSplitLastSlot = nullptr;
static unsigned char __fastcall MockWasteContainerSplit(BYTE* /*unused*/, BYTE* bld, BYTE* srcSlot)
{
    ++g_m3WasteSplitCalls;
    g_m3WasteSplitLastBld = bld;
    g_m3WasteSplitLastSlot = srcSlot;
    return 1;
}

static int g_m3WasteMergeCalls = 0;
static BYTE* g_m3WasteMergeLastWorld = nullptr;
static BYTE* g_m3WasteMergeLastBld = nullptr;
static BYTE* g_m3WasteMergeLastSlot = nullptr;
static unsigned char __fastcall MockWasteContainerMerge(BYTE* world, BYTE* bld, BYTE* dstSlot)
{
    ++g_m3WasteMergeCalls;
    g_m3WasteMergeLastWorld = world;
    g_m3WasteMergeLastBld = bld;
    g_m3WasteMergeLastSlot = dstSlot;
    return 1;
}

static int g_m3SetForBioCalls = 0;
static BYTE* g_m3SetForBioLastSrc = nullptr;
static BYTE* g_m3SetForBioLastDst = nullptr;
static float g_m3SetForBioLastMaxReq = 0.0f;
static float g_m3SetForBioCap = 100.0f;
static float __fastcall MockSetForBio(BYTE* /*unused*/, BYTE* srcSlot, BYTE* dstSlot, float maxReq)
{
    ++g_m3SetForBioCalls;
    g_m3SetForBioLastSrc = srcSlot;
    g_m3SetForBioLastDst = dstSlot;
    g_m3SetForBioLastMaxReq = maxReq;
    if (!isfinite(maxReq) || maxReq <= 0.0f) return 0.0f;
    return (maxReq < g_m3SetForBioCap) ? maxReq : g_m3SetForBioCap;
}

static int g_m3CrossroadAddToolCalls = 0;
static unsigned long long __fastcall MockCrossroadAddTool(unsigned long long /*world*/)
{
    ++g_m3CrossroadAddToolCalls;
    return 1;
}

static void __fastcall MockHubRemoveNode(unsigned long long node, unsigned long long vecAddr)
{
    unsigned long long beg = *(unsigned long long*)vecAddr;
    unsigned long long end = *(unsigned long long*)(vecAddr + 8);
    if (!beg || end <= beg) return;
    unsigned long long writePtr = beg;
    for (unsigned long long p = beg; p < end; p += 8) {
        if (*(unsigned long long*)p != node) {
            *(unsigned long long*)writePtr = *(unsigned long long*)p;
            writePtr += 8;
        }
    }
    *(unsigned long long*)(vecAddr + 8) = writePtr;
}

static unsigned char __fastcall MockHubUpdateArms(unsigned long long /*hub*/, unsigned long long /*zero*/)
{
    return 1;
}

static unsigned char __fastcall MockHubCanJoin(unsigned long long /*hub*/, unsigned long long /*node*/)
{
    return 1;
}

static float __fastcall MockHubDistance(unsigned long long /*hub*/, unsigned long long /*node*/)
{
    return 12.0f;
}

static void __fastcall MockHubAddNode(unsigned long long hub, unsigned long long node, unsigned char setOwner)
{
    const unsigned long long vecAddr = hub + 0x88;
    unsigned long long beg = *(unsigned long long*)vecAddr;
    unsigned long long end = *(unsigned long long*)(vecAddr + 8);
    const unsigned long long cap = *(unsigned long long*)(vecAddr + 16);
    for (unsigned long long p = beg; p && p < end; p += 8) {
        if (*(unsigned long long*)p == node) {
            if (setOwner != 0) *(unsigned long long*)(node + 0xC0) = hub;
            return;
        }
    }
    if (beg && end + 8 <= cap) {
        *(unsigned long long*)end = node;
        *(unsigned long long*)(vecAddr + 8) = end + 8;
    }
    if (setOwner != 0) *(unsigned long long*)(node + 0xC0) = hub;
}

static void SeedRouteToolsRoutinesForTest()
{
    static const TsmRoutineSig kRouteSigs[] = {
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
    for (const auto& s : kRouteSigs) {
        const size_t len = s.size ? s.size : 16u;
        memcpy(g_mockExeBuffer + s.rva, s.entry, len);
    }
    RouteTools_ResetReadyForTest();
}

static bool SubTest_M3_R1_1A_WasteContainerSplitMerge()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    TEST_CHECK(SITE_WASTE_CONTAINER_SPLIT_RVA == 0x7CBF7Au);
    TEST_CHECK(FN_WASTE_CONTAINER_SPLIT_RVA == 0x1B6570u);
    TEST_CHECK(SITE_WASTE_CONTAINER_MERGE_RVA == 0x7CC1ABu);
    TEST_CHECK(FN_WASTE_CONTAINER_MERGE_RVA == 0x1B6070u);

    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_WASTE_CONTAINER_SPLIT_RVA, FN_WASTE_CONTAINER_SPLIT_RVA));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_WASTE_CONTAINER_MERGE_RVA, FN_WASTE_CONTAINER_MERGE_RVA));
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_WASTE_CONTAINER_SPLIT_RVA), "xBI") == 0);
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_WASTE_CONTAINER_MERGE_RVA), "WBI") == 0);

    g_m3WasteSplitCalls = 0;
    g_m3WasteSplitLastBld = nullptr;
    g_m3WasteSplitLastSlot = nullptr;
    g_m3WasteMergeCalls = 0;
    g_m3WasteMergeLastWorld = nullptr;
    g_m3WasteMergeLastBld = nullptr;
    g_m3WasteMergeLastSlot = nullptr;
    WriteAbsJmp12(g_mockExeBuffer + FN_WASTE_CONTAINER_SPLIT_RVA, (void*)&MockWasteContainerSplit);
    WriteAbsJmp12(g_mockExeBuffer + FN_WASTE_CONTAINER_MERGE_RVA, (void*)&MockWasteContainerMerge);

    std::vector<BYTE> bldWest(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> bldEast(BUILDING_STRUCT_BYTES, 0);
    *(int*)bldWest.data() = 601;
    *(float*)(bldWest.data() + OBJ_POS_OFFSET) = -300.0f;
    *(int*)bldEast.data() = 602;
    *(float*)(bldEast.data() + OBJ_POS_OFFSET) = 300.0f;

    std::vector<BYTE> westSlots(3 * BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> eastSlots(2 * BLD_STORAGE_SLOT_SIZE, 0);
    *(BYTE**)(bldWest.data() + BLD_STORAGE_OFFSET + 0x00) = westSlots.data();
    *(BYTE**)(bldWest.data() + BLD_STORAGE_OFFSET + 0x08) = westSlots.data() + westSlots.size();
    *(BYTE**)(bldEast.data() + BLD_STORAGE_OFFSET + 0x00) = eastSlots.data();
    *(BYTE**)(bldEast.data() + BLD_STORAGE_OFFSET + 0x08) = eastSlots.data() + eastSlots.size();

    std::vector<BYTE*> blds = { bldWest.data(), bldEast.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, blds);

    BYTE* westSlot1 = westSlots.data() + 1 * BLD_STORAGE_SLOT_SIZE;
    BYTE* westSlot2 = westSlots.data() + 2 * BLD_STORAGE_SLOT_SIZE;
    BYTE* eastSlot0 = eastSlots.data();

    // Capture converts slotPtr -> slotIndex, rebuild restores slotIndex
    const unsigned long long splitIn[7] = { 0, (unsigned long long)(uintptr_t)bldWest.data(), (unsigned long long)(uintptr_t)westSlot1, 0, 0, 0, 0 };
    unsigned long long splitOut[7] = {};
    TEST_CHECK(GameCalls_CaptureAndRebuildForTest(SITE_WASTE_CONTAINER_SPLIT_RVA, splitIn, splitOut));
    TEST_CHECK(splitOut[1] == (unsigned long long)(uintptr_t)bldWest.data());
    TEST_CHECK(splitOut[2] == 1ULL);

    // Reject foreign slot pointer (eastSlot0 not owned by bldWest)
    const unsigned long long badSlotIn[7] = { 0, (unsigned long long)(uintptr_t)bldWest.data(), (unsigned long long)(uintptr_t)eastSlot0, 0, 0, 0, 0 };
    TEST_CHECK(!GameCalls_CaptureAndRebuildForTest(SITE_WASTE_CONTAINER_SPLIT_RVA, badSlotIn, splitOut));

    // TwoStates blocks East building split/merge
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_WASTE_CONTAINER_SPLIT_RVA, splitIn));
    const unsigned long long eastMergeIn[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)bldEast.data(), (unsigned long long)(uintptr_t)eastSlot0, 0, 0, 0, 0 };
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_WASTE_CONTAINER_MERGE_RVA, eastMergeIn));

    // MP capture (COMMANDS_HOST): queues split + merge without immediate execution
    Commands_SetSession(COMMANDS_HOST);
    const unsigned long long mergeIn[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)bldWest.data(), (unsigned long long)(uintptr_t)westSlot2, 0, 0, 0, 0 };
    unsigned long long ret = 99;
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_WASTE_CONTAINER_SPLIT_RVA, splitIn, &ret));
    TEST_CHECK(ret == 0);
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_WASTE_CONTAINER_MERGE_RVA, mergeIn, &ret));
    TEST_CHECK(ret == 0);
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_WASTE_CONTAINER_MERGE_RVA, eastMergeIn, &ret));
    TEST_CHECK(g_m3WasteSplitCalls == 0);
    TEST_CHECK(g_m3WasteMergeCalls == 0);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));

    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_m3WasteSplitCalls == 1);
    TEST_CHECK(g_m3WasteSplitLastBld == bldWest.data());
    TEST_CHECK(g_m3WasteSplitLastSlot == westSlot1);
    TEST_CHECK(g_m3WasteMergeCalls == 1);
    TEST_CHECK(g_m3WasteMergeLastWorld == world);
    TEST_CHECK(g_m3WasteMergeLastBld == bldWest.data());
    TEST_CHECK(g_m3WasteMergeLastSlot == westSlot2);

    // Waiting Lobby blocks capture
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_WASTE_CONTAINER_SPLIT_RVA, splitIn, &ret));
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    TEST_CHECK(g_m3WasteSplitCalls == 1);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");

    // Singleplayer isolation (!Commands_TakeUi()): passes straight through
    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_WASTE_CONTAINER_SPLIT_RVA, splitIn, &ret));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_WASTE_CONTAINER_MERGE_RVA, mergeIn, &ret));
    TEST_CHECK(g_m3WasteSplitCalls == 2);
    TEST_CHECK(g_m3WasteMergeCalls == 2);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    return true;
}

static bool SubTest_M3_R1_1B_SetForBioAndExclusion()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BuildingSwitches_Reset();
    Commands_SetSession(COMMANDS_OFF);

    TEST_CHECK(SITE_SET_FOR_BIO_WASTE_WIN_RVA == 0x73ED98u);
    TEST_CHECK(SITE_SET_FOR_BIO_RES_WIN_RVA == 0x72E400u);
    TEST_CHECK(FN_SET_FOR_BIO_RVA == 0x1A3540u);
    TEST_CHECK(BLD_BIO_TRANSFER_LOG0_OFFSET == 0x1308u);
    TEST_CHECK(BLD_BIO_TRANSFER_LOG1_OFFSET == 0x130Cu);
    TEST_CHECK(FLT_BIO_SCALE_130C_RVA == 0x952064u);

    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_SET_FOR_BIO_WASTE_WIN_RVA, FN_SET_FOR_BIO_RVA));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_SET_FOR_BIO_RES_WIN_RVA, FN_SET_FOR_BIO_RVA));
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_SET_FOR_BIO_WASTE_WIN_RVA), "BIIF") == 0);
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_SET_FOR_BIO_RES_WIN_RVA), "BIIF") == 0);
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(BLD_BIO_TRANSFER_LOG0_OFFSET));
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(BLD_BIO_TRANSFER_LOG1_OFFSET));

    *(float*)(g_mockExeBuffer + FLT_BIO_SCALE_130C_RVA) = 60.0f;
    g_m3SetForBioCalls = 0;
    g_m3SetForBioLastSrc = nullptr;
    g_m3SetForBioLastDst = nullptr;
    g_m3SetForBioLastMaxReq = 0.0f;
    g_m3SetForBioCap = 100.0f;
    WriteAbsJmp12(g_mockExeBuffer + FN_SET_FOR_BIO_RVA, (void*)&MockSetForBio);

    std::vector<BYTE> bldWest(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> bldEast(BUILDING_STRUCT_BYTES, 0);
    *(int*)bldWest.data() = 611;
    *(float*)(bldWest.data() + OBJ_POS_OFFSET) = -300.0f;
    *(float*)(bldWest.data() + BLD_BIO_TRANSFER_LOG0_OFFSET) = 10.0f;
    *(float*)(bldWest.data() + BLD_BIO_TRANSFER_LOG1_OFFSET) = 600.0f;

    *(int*)bldEast.data() = 612;
    *(float*)(bldEast.data() + OBJ_POS_OFFSET) = 300.0f;

    std::vector<BYTE> westSlots(3 * BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> eastSlots(2 * BLD_STORAGE_SLOT_SIZE, 0);
    *(BYTE**)(bldWest.data() + BLD_STORAGE_OFFSET + 0x00) = westSlots.data();
    *(BYTE**)(bldWest.data() + BLD_STORAGE_OFFSET + 0x08) = westSlots.data() + westSlots.size();
    *(BYTE**)(bldEast.data() + BLD_STORAGE_OFFSET + 0x00) = eastSlots.data();
    *(BYTE**)(bldEast.data() + BLD_STORAGE_OFFSET + 0x08) = eastSlots.data() + eastSlots.size();
    std::vector<BYTE*> blds = { bldWest.data(), bldEast.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, blds);

    BYTE* slot0 = westSlots.data() + 0 * BLD_STORAGE_SLOT_SIZE;
    BYTE* slot1 = westSlots.data() + 1 * BLD_STORAGE_SLOT_SIZE;
    BYTE* slot2 = westSlots.data() + 2 * BLD_STORAGE_SLOT_SIZE;
    BYTE* eastSlot0 = eastSlots.data();

    auto floatBits = [](float f) -> unsigned long long {
        unsigned u = 0;
        memcpy(&u, &f, 4);
        return (unsigned long long)u;
    };

    // Boundary validation checks
    unsigned long long outArgs[7] = {};
    const unsigned long long zeroReq[7] = { 0, (unsigned long long)(uintptr_t)slot0, (unsigned long long)(uintptr_t)slot2, floatBits(0.0f), 0, 0, 0 };
    const unsigned long long negReq[7] = { 0, (unsigned long long)(uintptr_t)slot0, (unsigned long long)(uintptr_t)slot2, floatBits(-5.0f), 0, 0, 0 };
    const unsigned long long hugeReq[7] = { 0, (unsigned long long)(uintptr_t)slot0, (unsigned long long)(uintptr_t)slot2, floatBits(1.0e7f), 0, 0, 0 };
    const unsigned long long nanReq[7] = { 0, (unsigned long long)(uintptr_t)slot0, (unsigned long long)(uintptr_t)slot2, 0x7FC00000ULL, 0, 0, 0 };
    const unsigned long long sameSlot[7] = { 0, (unsigned long long)(uintptr_t)slot0, (unsigned long long)(uintptr_t)slot0, floatBits(5.0f), 0, 0, 0 };
    const unsigned long long crossBld[7] = { 0, (unsigned long long)(uintptr_t)slot0, (unsigned long long)(uintptr_t)eastSlot0, floatBits(5.0f), 0, 0, 0 };
    TEST_CHECK(!GameCalls_CaptureAndRebuildForTest(SITE_SET_FOR_BIO_RES_WIN_RVA, zeroReq, outArgs));
    TEST_CHECK(!GameCalls_CaptureAndRebuildForTest(SITE_SET_FOR_BIO_RES_WIN_RVA, negReq, outArgs));
    TEST_CHECK(!GameCalls_CaptureAndRebuildForTest(SITE_SET_FOR_BIO_RES_WIN_RVA, hugeReq, outArgs));
    TEST_CHECK(!GameCalls_CaptureAndRebuildForTest(SITE_SET_FOR_BIO_RES_WIN_RVA, nanReq, outArgs));
    TEST_CHECK(!GameCalls_CaptureAndRebuildForTest(SITE_SET_FOR_BIO_RES_WIN_RVA, sameSlot, outArgs));
    TEST_CHECK(!GameCalls_CaptureAndRebuildForTest(SITE_SET_FOR_BIO_RES_WIN_RVA, crossBld, outArgs));

    // Valid capture & rebuild resolves (bldWest, 0, 2, 12.5f)
    const unsigned long long resWinArgs[7] = { 0, (unsigned long long)(uintptr_t)slot0, (unsigned long long)(uintptr_t)slot2, floatBits(12.5f), 0, 0, 0 };
    TEST_CHECK(GameCalls_CaptureAndRebuildForTest(SITE_SET_FOR_BIO_RES_WIN_RVA, resWinArgs, outArgs));
    TEST_CHECK(outArgs[0] == (unsigned long long)(uintptr_t)bldWest.data());
    TEST_CHECK(outArgs[1] == 0ULL && outArgs[2] == 2ULL && outArgs[3] == floatBits(12.5f));

    // TwoStates blocks East building
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_SET_FOR_BIO_RES_WIN_RVA, resWinArgs));
    const unsigned long long eastWinArgs[7] = { 0, (unsigned long long)(uintptr_t)eastSlots.data(), (unsigned long long)(uintptr_t)(eastSlots.data() + BLD_STORAGE_SLOT_SIZE), floatBits(5.0f), 0, 0, 0 };
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_SET_FOR_BIO_RES_WIN_RVA, eastWinArgs));

    // MP capture (0x6F8480): returns 0.0f bits locally, updates +0x1308 / +0x130C on boundary replay
    Commands_SetSession(COMMANDS_HOST);
    unsigned long long retBits = 99;
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_SET_FOR_BIO_RES_WIN_RVA, resWinArgs, &retBits));
    TEST_CHECK(retBits == 0ULL);
    TEST_CHECK(g_m3SetForBioCalls == 0);
    TEST_CHECK_NEAR(*(float*)(bldWest.data() + BLD_BIO_TRANSFER_LOG0_OFFSET), 10.0f, 1e-4f);
    TEST_CHECK_NEAR(*(float*)(bldWest.data() + BLD_BIO_TRANSFER_LOG1_OFFSET), 600.0f, 1e-4f);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));

    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_m3SetForBioCalls == 1);
    TEST_CHECK(g_m3SetForBioLastSrc == slot0);
    TEST_CHECK(g_m3SetForBioLastDst == slot2);
    TEST_CHECK_NEAR(g_m3SetForBioLastMaxReq, 12.5f, 1e-4f);
    TEST_CHECK_NEAR(*(float*)(bldWest.data() + BLD_BIO_TRANSFER_LOG0_OFFSET), 22.5f, 1e-4f);
    TEST_CHECK_NEAR(*(float*)(bldWest.data() + BLD_BIO_TRANSFER_LOG1_OFFSET), 1350.0f, 1e-4f);

    // MP capture (0x708D78): replays 0x18A8B0 WITHOUT modifying bld+0x1308 / +0x130C
    const unsigned long long wasteWinArgs[7] = { 0, (unsigned long long)(uintptr_t)slot1, (unsigned long long)(uintptr_t)slot2, floatBits(5.0f), 0, 0, 0 };
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_SET_FOR_BIO_WASTE_WIN_RVA, wasteWinArgs, &retBits));
    TEST_CHECK(retBits == 0ULL);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_m3SetForBioCalls == 2);
    TEST_CHECK(g_m3SetForBioLastSrc == slot1);
    TEST_CHECK(g_m3SetForBioLastDst == slot2);
    TEST_CHECK_NEAR(*(float*)(bldWest.data() + BLD_BIO_TRANSFER_LOG0_OFFSET), 22.5f, 1e-4f);
    TEST_CHECK_NEAR(*(float*)(bldWest.data() + BLD_BIO_TRANSFER_LOG1_OFFSET), 1350.0f, 1e-4f);

    // Waiting Lobby: returns 0.0f bits and does not queue
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    retBits = 99;
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_SET_FOR_BIO_RES_WIN_RVA, resWinArgs, &retBits));
    TEST_CHECK(retBits == 0ULL);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");

    // Singleplayer isolation (!Commands_TakeUi()): passes straight through and returns exact xmm0 float bits
    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    const unsigned long long spArgs[7] = { 0, (unsigned long long)(uintptr_t)slot0, (unsigned long long)(uintptr_t)slot1, floatBits(7.25f), 0, 0, 0 };
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_SET_FOR_BIO_RES_WIN_RVA, spArgs, &retBits));
    TEST_CHECK(g_m3SetForBioCalls == 3);
    TEST_CHECK(retBits == floatBits(7.25f));
    TEST_CHECK_NEAR(*(float*)(bldWest.data() + BLD_BIO_TRANSFER_LOG0_OFFSET), 22.5f, 1e-4f);

    return true;
}

static bool SubTest_M3_R1_2A_CrossroadAddCopyAndMultiHubGuard()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    SeedRouteToolsRoutinesForTest();
    TEST_CHECK(RouteTools_Ready());

    *(float*)(g_mockExeBuffer + 0x951FDC) = 1000.0f;
    g_m3CrossroadAddToolCalls = 0;
    WriteAbsJmp12(g_mockExeBuffer + 0x2CDDD0, (void*)&MockCrossroadAddTool);
    WriteAbsJmp12(g_mockExeBuffer + 0x111350, (void*)&MockHubRemoveNode);
    WriteAbsJmp12(g_mockExeBuffer + 0x23DBB0, (void*)&MockHubUpdateArms);
    WriteAbsJmp12(g_mockExeBuffer + 0x23E400, (void*)&MockHubAddNode);
    WriteAbsJmp12(g_mockExeBuffer + 0x240230, (void*)&MockHubCanJoin);
    WriteAbsJmp12(g_mockExeBuffer + 0x240590, (void*)&MockHubDistance);

    std::vector<BYTE> net(0x300, 0);
    std::vector<BYTE> firstNode(0x100, 0), stopNode(0x100, 0), otherNode(0x100, 0);
    *(float*)(firstNode.data() + 0x04) = 100.0f;
    *(float*)(firstNode.data() + 0x0C) = 200.0f;
    *(float*)(stopNode.data() + 0x04) = 110.0f;
    *(float*)(stopNode.data() + 0x0C) = 205.0f;
    *(float*)(otherNode.data() + 0x04) = 120.0f;
    *(float*)(otherNode.data() + 0x0C) = 210.0f;

    std::vector<BYTE*> netNodes = { firstNode.data(), stopNode.data(), otherNode.data() };
    WriteMockVectorHeader(net.data() + 0x298, netNodes);
    *(BYTE**)(world + 0xF840) = net.data();
    *(int*)(world + 0x140EC) = 1;
    *(BYTE**)(world + 0x140F0) = net.data();

    std::vector<BYTE> liveHub(0x148, 0), winCopy(0x148, 0), otherHub(0x148, 0), winObj(0x300, 0);
    std::vector<BYTE*> liveNodes(8, nullptr);
    liveNodes[0] = firstNode.data();
    *(BYTE**)(liveHub.data() + 0x88) = (BYTE*)liveNodes.data();
    *(BYTE**)(liveHub.data() + 0x90) = (BYTE*)(liveNodes.data() + 1);
    *(BYTE**)(liveHub.data() + 0x98) = (BYTE*)(liveNodes.data() + liveNodes.size());

    std::vector<BYTE*> copyNodes(8, nullptr);
    copyNodes[0] = firstNode.data();
    *(BYTE**)(winCopy.data() + 0x88) = (BYTE*)copyNodes.data();
    *(BYTE**)(winCopy.data() + 0x90) = (BYTE*)(copyNodes.data() + 1);
    *(BYTE**)(winCopy.data() + 0x98) = (BYTE*)(copyNodes.data() + copyNodes.size());

    std::vector<BYTE*> otherNodes = { stopNode.data(), otherNode.data() };
    WriteMockVectorHeader(otherHub.data() + 0x88, otherNodes);

    *(BYTE**)(firstNode.data() + 0xC0) = liveHub.data();
    *(BYTE**)(stopNode.data() + 0xC0) = otherHub.data();
    *(BYTE**)(otherNode.data() + 0xC0) = otherHub.data();

    *(BYTE**)(winObj.data() + 0x240) = liveHub.data();
    *(BYTE**)(winObj.data() + 0x270) = winCopy.data();
    *(int*)(winObj.data() + 0x264) = 1;

    *(BYTE**)(world + 0xD338) = winCopy.data();
    *(BYTE**)(world + 0xD340) = winObj.data();
    *(BYTE**)(world + 0xF6F0) = stopNode.data();

    Commands_SetSession(COMMANDS_HOST);
    BYTE* press = g_mockExeBuffer + 0xA9EF51;
    *press = 1;

    // 1. 0xFA9 multi-hub conflict guard: refuse both on tool capture and direct replay when otherHub has > 1 node
    RouteTools_JoinHubStopTool((unsigned long long)(uintptr_t)world);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    // Verify direct replay also refuses 0xFA9 multi-hub conflict
    *(BYTE**)(stopNode.data() + 0xC0) = nullptr;
    RouteTools_JoinHubStopTool((unsigned long long)(uintptr_t)world);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    *(BYTE**)(stopNode.data() + 0xC0) = otherHub.data();
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK((*(BYTE**)(liveHub.data() + 0x90) - *(BYTE**)(liveHub.data() + 0x88)) == 8);
    TEST_CHECK((*(BYTE**)(winCopy.data() + 0x90) - *(BYTE**)(winCopy.data() + 0x88)) == 8);

    // 2. 1-node otherHub IS allowed: updates BOTH liveHub and winCopy, cleans old 1-node hub, restores stopNode->0xC0 = liveHub
    *(BYTE**)(otherHub.data() + 0x90) = (BYTE*)(otherNodes.data() + 1);
    RouteTools_JoinHubStopTool((unsigned long long)(uintptr_t)world);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());

    TEST_CHECK((*(BYTE**)(liveHub.data() + 0x90) - *(BYTE**)(liveHub.data() + 0x88)) == 16);
    TEST_CHECK(((BYTE**)(*(BYTE**)(liveHub.data() + 0x88)))[1] == stopNode.data());
    TEST_CHECK((*(BYTE**)(winCopy.data() + 0x90) - *(BYTE**)(winCopy.data() + 0x88)) == 16);
    TEST_CHECK(((BYTE**)(*(BYTE**)(winCopy.data() + 0x88)))[1] == stopNode.data());
    TEST_CHECK(*(BYTE**)(otherHub.data() + 0x90) == *(BYTE**)(otherHub.data() + 0x88));
    TEST_CHECK(*(BYTE**)(stopNode.data() + 0xC0) == liveHub.data());
    TEST_CHECK(*(int*)(winObj.data() + 0x264) == 0);

    // JunctionAccept_Capture sees both nodes in winCopy (does not revert crossroad_add)
    JunctionAccept_Capture((unsigned long long)(uintptr_t)liveHub.data(), (unsigned long long)(uintptr_t)winCopy.data());
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_SetSession(COMMANDS_OFF);
    Commands_SetSession(COMMANDS_HOST);

    // 3. Toggle again (inHub == true): removes stopNode from BOTH liveHub and winCopy, clears stopNode->0xC0
    RouteTools_JoinHubStopTool((unsigned long long)(uintptr_t)world);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());

    TEST_CHECK((*(BYTE**)(liveHub.data() + 0x90) - *(BYTE**)(liveHub.data() + 0x88)) == 8);
    TEST_CHECK((*(BYTE**)(winCopy.data() + 0x90) - *(BYTE**)(winCopy.data() + 0x88)) == 8);
    TEST_CHECK(*(BYTE**)(stopNode.data() + 0xC0) == nullptr);

    // 3b. Unrelated window at world+0xD340 MUST NOT be corrupted on add or remove when m.origin == g_origin
    std::vector<BYTE> diffHub(0x148, 0), diffCopy(0x148, 0), diffWin(0x300, 0);
    std::vector<BYTE*> diffNodes(8, nullptr);
    diffNodes[0] = otherNode.data();
    *(BYTE**)(diffHub.data() + 0x88) = (BYTE*)diffNodes.data();
    *(BYTE**)(diffHub.data() + 0x90) = (BYTE*)(diffNodes.data() + 1);
    *(BYTE**)(diffHub.data() + 0x98) = (BYTE*)(diffNodes.data() + diffNodes.size());
    std::vector<BYTE*> diffCopyNodes(8, nullptr);
    diffCopyNodes[0] = otherNode.data();
    *(BYTE**)(diffCopy.data() + 0x88) = (BYTE*)diffCopyNodes.data();
    *(BYTE**)(diffCopy.data() + 0x90) = (BYTE*)(diffCopyNodes.data() + 1);
    *(BYTE**)(diffCopy.data() + 0x98) = (BYTE*)(diffCopyNodes.data() + diffCopyNodes.size());
    *(BYTE**)(diffWin.data() + 0x240) = diffHub.data();
    *(BYTE**)(diffWin.data() + 0x270) = diffCopy.data();

    // Add with unrelated window open before boundary
    *(int*)(diffWin.data() + 0x264) = 42;
    *(BYTE**)(world + 0xD338) = winCopy.data();
    *(BYTE**)(world + 0xD340) = winObj.data();
    RouteTools_JoinHubStopTool((unsigned long long)(uintptr_t)world);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    *(BYTE**)(world + 0xD338) = diffCopy.data();
    *(BYTE**)(world + 0xD340) = diffWin.data();
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK((*(BYTE**)(liveHub.data() + 0x90) - *(BYTE**)(liveHub.data() + 0x88)) == 16);
    TEST_CHECK(*(BYTE**)(stopNode.data() + 0xC0) == liveHub.data());
    TEST_CHECK(*(int*)(diffWin.data() + 0x264) == 42);
    TEST_CHECK((*(BYTE**)(diffCopy.data() + 0x90) - *(BYTE**)(diffCopy.data() + 0x88)) == 8);
    TEST_CHECK(((BYTE**)(*(BYTE**)(diffCopy.data() + 0x88)))[0] == otherNode.data());

    // Remove with unrelated window open before boundary
    *(int*)(diffWin.data() + 0x264) = 9;
    *(BYTE**)(world + 0xD338) = liveHub.data();
    *(BYTE**)(world + 0xD340) = winObj.data();
    RouteTools_JoinHubStopTool((unsigned long long)(uintptr_t)world);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    *(BYTE**)(world + 0xD338) = diffCopy.data();
    *(BYTE**)(world + 0xD340) = diffWin.data();
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK((*(BYTE**)(liveHub.data() + 0x90) - *(BYTE**)(liveHub.data() + 0x88)) == 8);
    TEST_CHECK(*(BYTE**)(stopNode.data() + 0xC0) == nullptr);
    TEST_CHECK(*(int*)(diffWin.data() + 0x264) == 9);
    TEST_CHECK((*(BYTE**)(diffCopy.data() + 0x90) - *(BYTE**)(diffCopy.data() + 0x88)) == 8);
    TEST_CHECK(((BYTE**)(*(BYTE**)(diffCopy.data() + 0x88)))[0] == otherNode.data());

    // Mismatched TARGET_OFFSET == liveHub with unrelated WINDOW_OFFSET == diffWin also preserves diffWin+0x264,
    // while matching direct-hub window (TARGET_OFFSET == liveHub && directWin+0x240 == liveHub) updates +0x264.
    *(int*)(diffWin.data() + 0x264) = 77;
    *(BYTE**)(world + 0xD338) = liveHub.data();
    *(BYTE**)(world + 0xD340) = diffWin.data();
    RouteTools_JoinHubStopTool((unsigned long long)(uintptr_t)world);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(*(int*)(diffWin.data() + 0x264) == 77);

    std::vector<BYTE> directWin(0x300, 0);
    *(BYTE**)(directWin.data() + 0x240) = liveHub.data();
    *(int*)(directWin.data() + 0x264) = 1;
    *(BYTE**)(world + 0xD338) = liveHub.data();
    *(BYTE**)(world + 0xD340) = directWin.data();
    RouteTools_JoinHubStopTool((unsigned long long)(uintptr_t)world);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(*(int*)(directWin.data() + 0x264) == 0);
    TEST_CHECK(*(BYTE**)(stopNode.data() + 0xC0) == nullptr);

    *(BYTE**)(world + 0xD338) = winCopy.data();
    *(BYTE**)(world + 0xD340) = winObj.data();

    // 4. Singleplayer isolation (!Commands_TakeLocal()): calls 0x2CDDD0 directly without submitting command
    Commands_SetSession(COMMANDS_OFF);
    TEST_CHECK(g_m3CrossroadAddToolCalls == 8);
    *press = 1;
    RouteTools_JoinHubStopTool((unsigned long long)(uintptr_t)world);
    TEST_CHECK(g_m3CrossroadAddToolCalls == 9);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    return true;
}

static bool SubTest_M3_R1_2B_EditorModeOffsetAndBrushes()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    TEST_CHECK(WORLD_MAP_EDITOR_MODE_OFFSET == 0x10438u);

    // 1. Commands_SanitizeCheatState clears world[0x10430] and is idempotent
    world[WORLD_MAP_EDITOR_MODE_OFFSET] = 1;
    TEST_CHECK(Commands_SanitizeCheatState(world));
    TEST_CHECK(world[WORLD_MAP_EDITOR_MODE_OFFSET] == 0);
    TEST_CHECK(!Commands_SanitizeCheatState(world));

    // 2. Editor brush classifier & live-tool exclusions
    const char* kBlockedBrushes[] = {
        "paint_coal", "paint_trees", "erase_coal", "erase_trees",
        "terrain_raise_editor", "terrain_smooth_editor", "terrain_fromcenter_editor",
        "building_near_road", "random_selected_building"
    };
    for (const char* toolName : kBlockedBrushes) {
        TEST_CHECK(Commands_IsEditorBrushToolBlockedForTest(toolName));
    }
    const char* kAllowedTools[] = {
        "erase_airroad", "erase_cableway", "terrain_raise",
        "terrain_restore_topsoil", "terrain_go_there", "road_asphalt", "building_distribution"
    };
    for (const char* toolName : kAllowedTools) {
        TEST_CHECK(!Commands_IsEditorBrushToolBlockedForTest(toolName));
    }

    // 3. PutAwayUncarriedTool under COMMANDS_HOST puts away editor brushes but preserves erase_airroad / erase_cableway / join_hub_stop
    SeedRouteToolsRoutinesForTest();
    Commands_SetSession(COMMANDS_HOST);
    for (const char* toolName : kBlockedBrushes) {
        *(const char**)(world + WORLD_SELECTED_TOOL_PTR_OFF) = toolName;
        Commands_PutAwayUncarriedToolForTest();
        TEST_CHECK(*(const char**)(world + WORLD_SELECTED_TOOL_PTR_OFF) == nullptr);
    }
    const char* kPreservedInMp[] = { "erase_airroad", "erase_cableway", "join_hub_stop" };
    for (const char* toolName : kPreservedInMp) {
        *(const char**)(world + WORLD_SELECTED_TOOL_PTR_OFF) = toolName;
        Commands_PutAwayUncarriedToolForTest();
        TEST_CHECK(*(const char**)(world + WORLD_SELECTED_TOOL_PTR_OFF) == toolName);
    }

    // 4. Singleplayer isolation (COMMANDS_OFF): world+0x10430 and selected editor brush remain untouched by Commands_Collect / PutAwayUncarriedTool
    Commands_SetSession(COMMANDS_OFF);
    world[WORLD_MAP_EDITOR_MODE_OFFSET] = 1;
    *(const char**)(world + WORLD_SELECTED_TOOL_PTR_OFF) = "paint_coal";
    Commands_Collect();
    Commands_PutAwayUncarriedToolForTest();
    TEST_CHECK(world[WORLD_MAP_EDITOR_MODE_OFFSET] == 1);
    TEST_CHECK(strcmp(*(const char**)(world + WORLD_SELECTED_TOOL_PTR_OFF), "paint_coal") == 0);

    return true;
}

bool Test_R1SecondPass_WasteSetForBioCrossroadEditor()
{
    printf("    [R1-1A: Waste Container Split/Merge (0x78EB6A -> 0x19D8D0, 0x78ED9B -> 0x19D3D0)] ...\n"); fflush(stdout);
    if (!SubTest_M3_R1_1A_WasteContainerSplitMerge()) return false;

    printf("    [R1-1B: SetForBio (0x708D78 / 0x6F8480 -> 0x18A8B0, bld+0x1308/+0x130C, kViewWords)] ...\n"); fflush(stdout);
    if (!SubTest_M3_R1_1B_SetForBioAndExclusion()) return false;

    printf("    [R1-2A: crossroad_add (0xFA9 Multi-Hub Guard, world+0xD330 Copy Sync, +0xC0)] ...\n"); fflush(stdout);
    if (!SubTest_M3_R1_2A_CrossroadAddCopyAndMultiHubGuard()) return false;

    printf("    [R1-2B: Map Editor Mode (world+0x10430) & Editor Brushes (0x32C0C0)] ...\n"); fflush(stdout);
    if (!SubTest_M3_R1_2B_EditorModeOffsetAndBrushes()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Test 54: M1 Hook Fixes (9 Removed, FireDispatch, AssignCo) & Run/kSites Bug Regressions
// ---------------------------------------------------------------------------

static int g_m1FireDispatchCalls = 0;
static BYTE* g_m1FireLastObj = nullptr;
static BYTE* g_m1FireLastVeh = nullptr;
static void __fastcall MockFireDispatch(BYTE* /*unusedRcx*/, BYTE* fireObj, BYTE* veh)
{
    ++g_m1FireDispatchCalls;
    g_m1FireLastObj = fireObj;
    g_m1FireLastVeh = veh;
}

static int g_m1AssignStartCalls = 0;
static BYTE* g_m1AssignStartLastBld = nullptr;
static void __fastcall MockAssignStartPlanned(BYTE* /*world*/, BYTE* bld, unsigned char /*flag*/, unsigned char /*zero*/)
{
    ++g_m1AssignStartCalls;
    g_m1AssignStartLastBld = bld;
}

static int g_m1AssignOfficeCalls = 0;
static BYTE* g_m1AssignOfficeLastCo = nullptr;
static BYTE* g_m1AssignOfficeLastTarget = nullptr;
static void __fastcall MockAssignOffice(BYTE* /*world*/, BYTE* co, BYTE* target, float /*dist*/, unsigned char /*a5*/, unsigned char /*a6*/)
{
    ++g_m1AssignOfficeCalls;
    g_m1AssignOfficeLastCo = co;
    g_m1AssignOfficeLastTarget = target;
}

static int g_m1UnassignOfficeCalls = 0;
static BYTE* g_m1UnassignOfficeLastCo = nullptr;
static BYTE* g_m1UnassignOfficeLastTarget = nullptr;
static void __fastcall MockUnassignOffice(BYTE* /*world*/, BYTE* co, BYTE* target)
{
    ++g_m1UnassignOfficeCalls;
    g_m1UnassignOfficeLastCo = co;
    g_m1UnassignOfficeLastTarget = target;
}

static void __fastcall MockPlaySoundNoop(BYTE* /*world*/, const char* /*path*/, unsigned char /*flag*/)
{
}

static bool SubTest_M1_RemovedAndAddedCallSites()
{
    const unsigned kRemoved[9][2] = {
        { 0x31484Du, 0x5EED80u },
        { 0x3142D6u, 0x1D4820u },
        { 0x3142F6u, 0x1DB130u },
        { 0x314356u, 0x1D7140u },
        { 0x314893u, 0x5F7860u },
        { 0x3135F9u, 0x418210u },
        { 0x1A131Eu, 0x1A0510u },
        { 0x1A1343u, 0x1A0510u },
        { 0x1A15A8u, 0x1BC010u },
    };
    for (size_t i = 0; i < sizeof(kRemoved) / sizeof(kRemoved[0]); ++i) {
        TEST_CHECK(!GameCalls_HasCallSiteForTest(kRemoved[i][0], kRemoved[i][1]));
        TEST_CHECK(GameCalls_GetSiteSchemaForTest(kRemoved[i][0]) == nullptr);
    }

    // Kept factory site
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_FACTORY_REPLACE_MACHINES_2_RVA, RVA_START_PLANNED_CONSTRUCTION));

    struct ExpectedSite {
        unsigned site;
        unsigned target;
        const char* schema;
    };
    const ExpectedSite kAdded[12] = {
        { SITE_FIRESTATION_DISPATCH_ROAD_RVA,     FN_FIRE_DISPATCH_RVA,          "xBV" },
        { SITE_FIRESTATION_DISPATCH_HELI_RVA,     FN_FIRE_DISPATCH_RVA,          "xBV" },
        { SITE_ASSIGN_CO_SINGLE_START_RVA,        RVA_START_PLANNED_CONSTRUCTION,"WObx" },
        { SITE_ASSIGN_CO_SINGLE_ASSIGN_RVA,       RVA_ASSIGN_CONSTRUCTION_OFFICE,"WOOFbb" },
        { SITE_ASSIGN_CO_SINGLE_RAIL_START_RVA,   RVA_START_PLANNED_CONSTRUCTION,"WObx" },
        { SITE_ASSIGN_CO_SINGLE_RAIL_ASSIGN_RVA,  RVA_ASSIGN_CONSTRUCTION_OFFICE,"WOOFbb" },
        { SITE_ASSIGN_CO_RECT_START_RVA,          RVA_START_PLANNED_CONSTRUCTION,"WObx" },
        { SITE_ASSIGN_CO_RECT_ASSIGN_RVA,         RVA_ASSIGN_CONSTRUCTION_OFFICE,"WOOFbb" },
        { SITE_ASSIGN_CO_RECT_RAIL_START_RVA,     RVA_START_PLANNED_CONSTRUCTION,"WObx" },
        { SITE_ASSIGN_CO_RECT_RAIL_ASSIGN_RVA,    RVA_ASSIGN_CONSTRUCTION_OFFICE,"WOOFbb" },
        { SITE_ASSIGN_CO_SINGLE_UNASSIGN_RVA,     RVA_UNASSIGN_CONSTRUCTION_OFFICE,"WOO" },
        { SITE_ASSIGN_CO_RECT_UNASSIGN_RVA,       RVA_UNASSIGN_CONSTRUCTION_OFFICE,"WOO" },
    };
    for (size_t i = 0; i < sizeof(kAdded) / sizeof(kAdded[0]); ++i) {
        TEST_CHECK(GameCalls_HasCallSiteForTest(kAdded[i].site, kAdded[i].target));
        const char* schema = GameCalls_GetSiteSchemaForTest(kAdded[i].site);
        TEST_CHECK(schema != nullptr && strcmp(schema, kAdded[i].schema) == 0);
    }
    return true;
}

static bool SubTest_M1_FireDispatchBehaviorAndSkip()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    g_m1FireDispatchCalls = 0;
    g_m1FireLastObj = nullptr;
    g_m1FireLastVeh = nullptr;
    WriteAbsJmp12(g_mockExeBuffer + FN_FIRE_DISPATCH_RVA, (void*)&MockFireDispatch);

    std::vector<BYTE> fireObjWest(0x60, 0), fireObjEast(0x60, 0);
    std::vector<BYTE> bldWest(BUILDING_STRUCT_BYTES, 0), bldEast(BUILDING_STRUCT_BYTES, 0);
    *(int*)bldWest.data() = 801;
    *(float*)(bldWest.data() + OBJ_POS_OFFSET) = -400.0f;
    *(BYTE**)(bldWest.data() + BLD_FIRE_OBJ_OFFSET) = fireObjWest.data();

    *(int*)bldEast.data() = 802;
    *(float*)(bldEast.data() + OBJ_POS_OFFSET) = 400.0f;
    *(BYTE**)(bldEast.data() + BLD_FIRE_OBJ_OFFSET) = fireObjEast.data();

    std::vector<BYTE*> blds = { bldWest.data(), bldEast.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, blds);

    std::vector<BYTE> vehRoadWest(VEHICLE_STRUCT_BYTES, 0), vehHeliWest(VEHICLE_STRUCT_BYTES, 0), vehHeliEast(VEHICLE_STRUCT_BYTES, 0);
    *(int*)(vehRoadWest.data() + VEH_ID_OFFSET) = 901;
    *(float*)(vehRoadWest.data() + VEH_POS_OFFSET) = -390.0f;
    *(BYTE*)(vehRoadWest.data() + VEH_BAY_ARRIVED_FLAG_OFFSET) = 1;

    *(int*)(vehHeliWest.data() + VEH_ID_OFFSET) = 902;
    *(float*)(vehHeliWest.data() + VEH_POS_OFFSET) = -380.0f;
    *(BYTE*)(vehHeliWest.data() + VEH_BAY_ARRIVED_FLAG_OFFSET) = 1;

    *(int*)(vehHeliEast.data() + VEH_ID_OFFSET) = 903;
    *(float*)(vehHeliEast.data() + VEH_POS_OFFSET) = 380.0f;
    *(BYTE*)(vehHeliEast.data() + VEH_BAY_ARRIVED_FLAG_OFFSET) = 1;

    std::vector<BYTE*> vehs = { vehRoadWest.data(), vehHeliWest.data(), vehHeliEast.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehs);

    // 1. Capture & Rebuild converts FireObj* -> BUILDING* -> BUILDING*
    const unsigned long long roadArgs[7] = { 0, (unsigned long long)(uintptr_t)fireObjWest.data(), (unsigned long long)(uintptr_t)vehRoadWest.data(), 0, 0, 0, 0 };
    const unsigned long long heliArgs[7] = { 0, (unsigned long long)(uintptr_t)fireObjWest.data(), (unsigned long long)(uintptr_t)vehHeliWest.data(), 0, 0, 0, 0 };
    unsigned long long outArgs[7] = {};
    TEST_CHECK(GameCalls_CaptureAndRebuildForTest(SITE_FIRESTATION_DISPATCH_ROAD_RVA, roadArgs, outArgs));
    TEST_CHECK(outArgs[1] == (unsigned long long)(uintptr_t)bldWest.data());
    TEST_CHECK(outArgs[2] == (unsigned long long)(uintptr_t)vehRoadWest.data());
    TEST_CHECK(GameCalls_CaptureAndRebuildForTest(SITE_FIRESTATION_DISPATCH_HELI_RVA, heliArgs, outArgs));
    TEST_CHECK(outArgs[1] == (unsigned long long)(uintptr_t)bldWest.data());
    TEST_CHECK(outArgs[2] == (unsigned long long)(uintptr_t)vehHeliWest.data());

    // Invalid FireObj* rejected cleanly
    std::vector<BYTE> orphanFireObj(0x60, 0);
    const unsigned long long badArgs[7] = { 0, (unsigned long long)(uintptr_t)orphanFireObj.data(), (unsigned long long)(uintptr_t)vehRoadWest.data(), 0, 0, 0, 0 };
    TEST_CHECK(!GameCalls_CaptureAndRebuildForTest(SITE_FIRESTATION_DISPATCH_ROAD_RVA, badArgs, outArgs));

    // 2. TwoStates checks both burning building and fire vehicle
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_RegisterVehicleOwner(901, 1);
    TwoStates_RegisterVehicleOwner(902, 1);
    TwoStates_RegisterVehicleOwner(903, 2);

    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_FIRESTATION_DISPATCH_HELI_RVA, heliArgs));
    const unsigned long long eastBldArgs[7] = { 0, (unsigned long long)(uintptr_t)fireObjEast.data(), (unsigned long long)(uintptr_t)vehHeliWest.data(), 0, 0, 0, 0 };
    const unsigned long long eastVehArgs[7] = { 0, (unsigned long long)(uintptr_t)fireObjWest.data(), (unsigned long long)(uintptr_t)vehHeliEast.data(), 0, 0, 0, 0 };
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_FIRESTATION_DISPATCH_HELI_RVA, eastBldArgs));
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_FIRESTATION_DISPATCH_HELI_RVA, eastVehArgs));

    // 3. MP capture on heli (0x1D4FC8) skips 0x1D4FCD -> 0x1D4FD4, suppresses local call, and clears +0xD39 on replay
    Commands_SetSession(COMMANDS_HOST);
    unsigned long long ret = 99;
    unsigned long long retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_FIRESTATION_DISPATCH_HELI_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_FIRESTATION_DISPATCH_HELI_RVA, heliArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_FIRESTATION_DISPATCH_HELI_SKIP_RVA));
    TEST_CHECK(g_m1FireDispatchCalls == 0);
    TEST_CHECK(*(BYTE*)(vehHeliWest.data() + VEH_BAY_ARRIVED_FLAG_OFFSET) == 1);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));

    // Road capture + replay
    unsigned long long roadRetAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_FIRESTATION_DISPATCH_ROAD_RVA + 5u);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_FIRESTATION_DISPATCH_ROAD_RVA, roadArgs, &ret, &roadRetAddr));
    TEST_CHECK(roadRetAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_FIRESTATION_DISPATCH_ROAD_RVA + 5u));

    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_m1FireDispatchCalls == 2);
    TEST_CHECK(g_m1FireLastObj == fireObjWest.data());
    TEST_CHECK(g_m1FireLastVeh == vehRoadWest.data());
    TEST_CHECK(*(BYTE*)(vehHeliWest.data() + VEH_BAY_ARRIVED_FLAG_OFFSET) == 0);
    TEST_CHECK(*(BYTE*)(vehRoadWest.data() + VEH_BAY_ARRIVED_FLAG_OFFSET) == 1);

    // 4. Waiting lobby blocks heli dispatch and still skips 0x1D4FCD -> 0x1D4FD4
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_FIRESTATION_DISPATCH_HELI_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_FIRESTATION_DISPATCH_HELI_RVA, heliArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_FIRESTATION_DISPATCH_HELI_SKIP_RVA));
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");

    // 5. Singleplayer isolation (!Commands_TakeUi()): passes through without skipping retAddr
    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_FIRESTATION_DISPATCH_HELI_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_FIRESTATION_DISPATCH_HELI_RVA, heliArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_FIRESTATION_DISPATCH_HELI_AFTER_RVA));
    TEST_CHECK(g_m1FireDispatchCalls == 3);
    TEST_CHECK(g_m1FireLastObj == fireObjWest.data());
    TEST_CHECK(g_m1FireLastVeh == vehHeliWest.data());

    return true;
}

static bool SubTest_M1_AssignCoClickMutatorsAndTwoStates()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    g_m1AssignStartCalls = 0;
    g_m1AssignOfficeCalls = 0;
    g_m1UnassignOfficeCalls = 0;
    WriteAbsJmp12(g_mockExeBuffer + RVA_START_PLANNED_CONSTRUCTION, (void*)&MockAssignStartPlanned);
    WriteAbsJmp12(g_mockExeBuffer + RVA_ASSIGN_CONSTRUCTION_OFFICE, (void*)&MockAssignOffice);
    WriteAbsJmp12(g_mockExeBuffer + RVA_UNASSIGN_CONSTRUCTION_OFFICE, (void*)&MockUnassignOffice);

    std::vector<BYTE> officeWest(BUILDING_STRUCT_BYTES, 0), officeEast(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> siteWest(BUILDING_STRUCT_BYTES, 0), siteEast(BUILDING_STRUCT_BYTES, 0);
    *(int*)officeWest.data() = 811;
    *(float*)(officeWest.data() + OBJ_POS_OFFSET) = -500.0f;
    *(int*)officeEast.data() = 812;
    *(float*)(officeEast.data() + OBJ_POS_OFFSET) = 500.0f;
    *(int*)siteWest.data() = 813;
    *(float*)(siteWest.data() + OBJ_POS_OFFSET) = -450.0f;
    *(int*)siteEast.data() = 814;
    *(float*)(siteEast.data() + OBJ_POS_OFFSET) = 450.0f;

    std::vector<BYTE*> blds = { officeWest.data(), officeEast.data(), siteWest.data(), siteEast.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, blds);

    // 1. Capture & Rebuild roundtrip across WObx, WOOFbb, WOO sites
    const unsigned long long startArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)siteEast.data(), 1, 0, 0, 0, 0 };
    const unsigned long long assignArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)officeWest.data(), (unsigned long long)(uintptr_t)siteEast.data(), 0, 0, 0, 0 };
    const unsigned long long unassignArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)officeWest.data(), (unsigned long long)(uintptr_t)siteEast.data(), 0, 0, 0, 0 };
    unsigned long long outArgs[7] = {};

    TEST_CHECK(GameCalls_CaptureAndRebuildForTest(SITE_ASSIGN_CO_SINGLE_START_RVA, startArgs, outArgs));
    TEST_CHECK(outArgs[1] == (unsigned long long)(uintptr_t)siteEast.data() && outArgs[2] == 1);
    TEST_CHECK(GameCalls_CaptureAndRebuildForTest(SITE_ASSIGN_CO_RECT_RAIL_ASSIGN_RVA, assignArgs, outArgs));
    TEST_CHECK(outArgs[1] == (unsigned long long)(uintptr_t)officeWest.data() &&
               outArgs[2] == (unsigned long long)(uintptr_t)siteEast.data());
    TEST_CHECK(GameCalls_CaptureAndRebuildForTest(SITE_ASSIGN_CO_RECT_UNASSIGN_RVA, unassignArgs, outArgs));
    TEST_CHECK(outArgs[1] == (unsigned long long)(uintptr_t)officeWest.data() &&
               outArgs[2] == (unsigned long long)(uintptr_t)siteEast.data());

    // 2. TwoStates policy consistency: AssignCoTool holding officeWest allows BOTH 0x1A8D90 and 0x161CB0 on siteEast,
    //    while AssignCoTool holding only officeEast blocks BOTH on siteWest & siteEast.
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);

    std::vector<BYTE> assignCoTool(0x200, 0);
    std::vector<BYTE*> toolOffices = { officeWest.data() };
    WriteMockVectorHeader(assignCoTool.data() + ASSIGN_CO_TOOL_OFFICES_OFF, toolOffices);
    *(BYTE**)(world + WORLD_ASSIGN_CO_TOOL_OFFSET) = assignCoTool.data();

    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_ASSIGN_CO_SINGLE_START_RVA, startArgs));
    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_ASSIGN_CO_RECT_START_RVA, startArgs));
    TEST_CHECK(GameCalls_CheckTwoStatesArgsForTest(SITE_ASSIGN_CO_SINGLE_ASSIGN_RVA, assignArgs));

    toolOffices[0] = officeEast.data();
    WriteMockVectorHeader(assignCoTool.data() + ASSIGN_CO_TOOL_OFFICES_OFF, toolOffices);
    const unsigned long long startWestArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)siteWest.data(), 0, 0, 0, 0, 0 };
    const unsigned long long assignForeignCoArgs[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)officeEast.data(), (unsigned long long)(uintptr_t)siteWest.data(), 0, 0, 0, 0 };
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_ASSIGN_CO_SINGLE_START_RVA, startArgs));
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_ASSIGN_CO_SINGLE_START_RVA, startWestArgs));
    TEST_CHECK(!GameCalls_CheckTwoStatesArgsForTest(SITE_ASSIGN_CO_SINGLE_ASSIGN_RVA, assignForeignCoArgs));

    // Restore West office in AssignCoTool & execute MP roundtrip
    toolOffices[0] = officeWest.data();
    WriteMockVectorHeader(assignCoTool.data() + ASSIGN_CO_TOOL_OFFICES_OFF, toolOffices);
    Commands_SetSession(COMMANDS_HOST);
    unsigned long long ret = 0;
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_ASSIGN_CO_RECT_START_RVA, startArgs, &ret));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_ASSIGN_CO_RECT_ASSIGN_RVA, assignArgs, &ret));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_ASSIGN_CO_SINGLE_UNASSIGN_RVA, unassignArgs, &ret));
    TEST_CHECK(g_m1AssignStartCalls == 0 && g_m1AssignOfficeCalls == 0 && g_m1UnassignOfficeCalls == 0);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));

    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_m1AssignStartCalls == 1 && g_m1AssignStartLastBld == siteEast.data());
    TEST_CHECK(g_m1AssignOfficeCalls == 1 && g_m1AssignOfficeLastCo == officeWest.data() &&
               g_m1AssignOfficeLastTarget == siteEast.data());
    TEST_CHECK(g_m1UnassignOfficeCalls == 1 && g_m1UnassignOfficeLastCo == officeWest.data() &&
               g_m1UnassignOfficeLastTarget == siteEast.data());

    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_M1_RunAuditBugRegressions()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    GameCalls_ResetSessionState();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Survey 2 Bug #1: TwoStates refusal on 0x7DA491 (CALL_RELEASE_VEHICLE, category == 6 cableway)
    //    must NOT clear veh+VEH_CABLEWAY_START_FLAG_OFF (0x198C) locally.
    std::vector<BYTE> vTypeCable(0x300, 0);
    *(int*)(vTypeCable.data() + VEH_TYPE_CATEGORY_OFFSET) = 6;
    std::vector<BYTE> vehWest(VEHICLE_STRUCT_BYTES, 0), vehEast(VEHICLE_STRUCT_BYTES, 0);
    *(int*)(vehWest.data() + VEH_ID_OFFSET) = 951;
    *(float*)(vehWest.data() + VEH_POS_OFFSET) = -300.0f;
    *(BYTE**)(vehWest.data() + VEH_TYPE_PTR_OFFSET) = vTypeCable.data();
    *(BYTE*)(vehWest.data() + VEH_CABLEWAY_START_FLAG_OFF) = 1;

    *(int*)(vehEast.data() + VEH_ID_OFFSET) = 952;
    *(float*)(vehEast.data() + VEH_POS_OFFSET) = 300.0f;
    *(BYTE**)(vehEast.data() + VEH_TYPE_PTR_OFFSET) = vTypeCable.data();
    *(BYTE*)(vehEast.data() + VEH_CABLEWAY_START_FLAG_OFF) = 1;

    std::vector<BYTE*> vehs = { vehWest.data(), vehEast.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehs);

    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_RegisterVehicleOwner(951, 1);
    TwoStates_RegisterVehicleOwner(952, 2);
    Commands_SetSession(COMMANDS_HOST);

    unsigned long long ret = 0;
    const unsigned long long relEastArgs[7] = { (unsigned long long)(uintptr_t)vehEast.data(), 0, 0, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_RunSiteForTest(0x8190EEu, relEastArgs, &ret));
    TEST_CHECK(*(BYTE*)(vehEast.data() + VEH_CABLEWAY_START_FLAG_OFF) == 1);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    const unsigned long long relWestArgs[7] = { (unsigned long long)(uintptr_t)vehWest.data(), 0, 0, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_RunSiteForTest(0x8190EEu, relWestArgs, &ret));
    TEST_CHECK(*(BYTE*)(vehWest.data() + VEH_CABLEWAY_START_FLAG_OFF) == 0);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();

    // 2. Survey 2 Bug #3: GameCalls_ResetSessionState() and HandleWaitingLobbyBlock() clear stale g_skipDepotRowCouple.
    Commands_SetSession(COMMANDS_HOST);
    const unsigned long long selfDropUncouple[7] = {
        (unsigned long long)(uintptr_t)world,
        (unsigned long long)(uintptr_t)vehWest.data(),
        (unsigned long long)(uintptr_t)vehWest.data(),
        0, 0, 0, 0
    };
    TEST_CHECK(GameCalls_RunSiteForTest(0x8064D7u, selfDropUncouple, &ret));
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    // Reset session state and verify subsequent non-self couple at 0x8060F8 is NOT suppressed
    GameCalls_ResetSessionState();
    const unsigned long long validCouple[7] = {
        (unsigned long long)(uintptr_t)world,
        (unsigned long long)(uintptr_t)vehWest.data(),
        (unsigned long long)(uintptr_t)vehEast.data(),
        0, 1, 0, 0
    };
    TEST_CHECK(GameCalls_RunSiteForTest(0x806528u, validCouple, &ret));
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));

    // Repeat self-drop, trigger waiting lobby block, and verify g_skipDepotRowCouple was cleared
    Commands_SetSession(COMMANDS_OFF);
    Commands_SetSession(COMMANDS_HOST);
    TEST_CHECK(GameCalls_RunSiteForTest(0x8064D7u, selfDropUncouple, &ret));
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    const unsigned long long dummySkin[7] = { (unsigned long long)(uintptr_t)vehWest.data(), 0, 0, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_RunSiteForTest(0x81964Bu, dummySkin, &ret));
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    TEST_CHECK(GameCalls_RunSiteForTest(0x806528u, validCouple, &ret));
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));

    // 3. Survey 2 Bug #2: SafeReadPod / SEH protection on HandleInviteCitizensUi and ExecuteNonCaptureCall
    Commands_SetSession(COMMANDS_OFF);
    WriteAbsJmp12(g_mockExeBuffer + 0x422E60u, (void*)&MockPlaySoundNoop);
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    const unsigned long long badInviteArgs[7] = { (unsigned long long)(uintptr_t)world, 0, 0, 0x12345678ULL, 0, 0, 0 };
    TEST_CHECK(GameCalls_RunSiteForTest(0x734FDEu, badInviteArgs, &ret));
    const unsigned long long badReleaseArgs[7] = { 0x12345678ULL, 0, 0, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_RunSiteForTest(0x8190EEu, badReleaseArgs, &ret));
    TwoStates_OnSessionEnded();

    return true;
}

bool Test_HookFixesAndRunAudit_M1()
{
    printf("    [M1-1: 9 Removed Broken Sites & 12 Verified Click Mutators] ...\n"); fflush(stdout);
    if (!SubTest_M1_RemovedAndAddedCallSites()) return false;

    printf("    [M1-2: CALL_FIRE_DISPATCH Behavior, Skip & Replay] ...\n"); fflush(stdout);
    if (!SubTest_M1_FireDispatchBehaviorAndSkip()) return false;

    printf("    [M1-3: assign_co Click Mutators & TwoStates Policy] ...\n"); fflush(stdout);
    if (!SubTest_M1_AssignCoClickMutatorsAndTwoStates()) return false;

    printf("    [M1-4: Run/kSites Audit Regressions (Pre-Check Mutation, Depot Couple, SEH)] ...\n"); fflush(stdout);
    if (!SubTest_M1_RunAuditBugRegressions()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Audit-7 Sync Fixes Test Suite (Bugs #1-#7)
// ---------------------------------------------------------------------------

static int g_a7DiscardCargoCalls = 0;
static BYTE* g_a7DiscardLastVeh = nullptr;
static unsigned char g_a7DiscardLastFlag = 0xFFu;
static void __fastcall MockA7DiscardVehCargo(BYTE* veh, unsigned char flag)
{
    ++g_a7DiscardCargoCalls;
    g_a7DiscardLastVeh = veh;
    g_a7DiscardLastFlag = flag;
}

static int g_a7DiscardCarriedCalls = 0;
static BYTE* g_a7CarriedWorld = nullptr;
static BYTE* g_a7CarriedVeh = nullptr;
static unsigned long long g_a7CarriedArgs[5] = {};
static void __fastcall MockA7DiscardCarriedVeh(BYTE* world, BYTE* veh, unsigned char a3, unsigned char a4,
                                               unsigned char a5, unsigned char a6, unsigned a7)
{
    ++g_a7DiscardCarriedCalls;
    g_a7CarriedWorld = world;
    g_a7CarriedVeh = veh;
    g_a7CarriedArgs[0] = a3;
    g_a7CarriedArgs[1] = a4;
    g_a7CarriedArgs[2] = a5;
    g_a7CarriedArgs[3] = a6;
    g_a7CarriedArgs[4] = a7;
}

static int g_a7CanDiscardStorageCalls = 0;
static unsigned char g_a7CanDiscardStorageRet = 1;
static unsigned char __fastcall MockA7CanDiscardStorage(BYTE* /*slot*/)
{
    ++g_a7CanDiscardStorageCalls;
    return g_a7CanDiscardStorageRet;
}

static int g_a7RepairCancelCalls = 0;
static BYTE* g_a7RepairLastWorld = nullptr;
static BYTE* g_a7RepairLastBld = nullptr;
static int g_a7RepairLastIdx = -1;
static unsigned g_a7RepairLastFlag = 0xFFu;
static void __fastcall MockA7RepairCancelQueue(BYTE* world, BYTE* bld, int idx, unsigned flag)
{
    ++g_a7RepairCancelCalls;
    g_a7RepairLastWorld = world;
    g_a7RepairLastBld = bld;
    g_a7RepairLastIdx = idx;
    g_a7RepairLastFlag = flag;
}

static int g_a7PlaySoundCalls = 0;
static unsigned char g_a7PlaySoundLastR8 = 0xFFu;
static void __fastcall MockA7PlaySound(BYTE* /*world*/, const char* /*path*/, unsigned char flag)
{
    ++g_a7PlaySoundCalls;
    g_a7PlaySoundLastR8 = flag;
}

static int g_a7CrimeExpireCalls = 0;
static BYTE* g_a7CrimeExpireLastCase = nullptr;
static float g_a7CrimeExpireLastArg = -1.0f;
static void __fastcall MockA7CrimeExpireCase(BYTE* /*world*/, BYTE* caseObj, float a3)
{
    ++g_a7CrimeExpireCalls;
    g_a7CrimeExpireLastCase = caseObj;
    g_a7CrimeExpireLastArg = a3;
}

static int g_a7CrimeDeleteCalls = 0;
static BYTE* g_a7CrimeDeleteLastCase = nullptr;
static void __fastcall MockA7CrimeDeleteCase(BYTE* /*world*/, BYTE* caseObj)
{
    ++g_a7CrimeDeleteCalls;
    g_a7CrimeDeleteLastCase = caseObj;
    if (caseObj) memset(caseObj, 0xDD, 0x78u); // simulate heap free / clobber
}

static int g_a7PfCtorCalls = 0;
static int g_a7PfDtorCalls = 0;
static int g_a7DoRemoveLinkCalls = 0;
static BYTE* g_a7DoRemoveLastDo = nullptr;
static BYTE* g_a7DoRemoveLastTarget = nullptr;
static int g_a7PfAddStartCalls = 0;
static unsigned long long g_a7PfAddLastNode = 0;
static float g_a7PfAddLastArg5 = 0.0f;
static int g_a7PfRunCalls = 0;
static int32_t g_a7PfSeenB4 = 0;
static int32_t g_a7PfSeenB0 = 0;
static float g_a7PfSeen2C = 0.0f;

static std::vector<BYTE*>* g_a7PfMockResultsPtr = nullptr;
static std::vector<BYTE*>* g_a7DoVecStoragePtr = nullptr;
static std::vector<std::vector<BYTE>>* g_a7OpNewArenaPtr = nullptr;
static void* __fastcall MockA7OpNew(size_t bytes)
{
    if (!g_a7OpNewArenaPtr) return nullptr;
    g_a7OpNewArenaPtr->emplace_back(bytes, (BYTE)0);
    return g_a7OpNewArenaPtr->back().data();
}
static void* __fastcall MockA7CfgCtor(void* cfg)
{
    if (cfg) {
        *(uint64_t*)((BYTE*)cfg + 0x08) = 0x11112222ULL;
        *(uint64_t*)((BYTE*)cfg + 0xD0) = 0x33334444ULL;
    }
    return cfg;
}
static void __fastcall MockA7VecPush(void* vec, void** elem)
{
    if (!vec || !elem || !g_a7DoVecStoragePtr) return;
    g_a7DoVecStoragePtr->push_back((BYTE*)*elem);
    BYTE** beg = g_a7DoVecStoragePtr->data();
    BYTE** end = beg + g_a7DoVecStoragePtr->size();
    *(BYTE***)((BYTE*)vec + 0) = beg;
    *(BYTE***)((BYTE*)vec + 8) = end;
    *(BYTE***)((BYTE*)vec + 16) = end;
}

static void* __fastcall MockA7PfCtor(void* pf)
{
    ++g_a7PfCtorCalls;
    if (pf) memset(pf, 0, 0x400u);
    return pf;
}

static void __fastcall MockA7PfDtor(void* /*pf*/)
{
    ++g_a7PfDtorCalls;
}

static void __fastcall MockA7DoRemoveLink(unsigned long long /*unused*/, BYTE* doBld, BYTE* targetBld)
{
    ++g_a7DoRemoveLinkCalls;
    g_a7DoRemoveLastDo = doBld;
    g_a7DoRemoveLastTarget = targetBld;
}

static void __fastcall MockA7PfAddStart(void* pf, unsigned long long nodePtr, float /*f3*/, int /*i4*/, float f5)
{
    ++g_a7PfAddStartCalls;
    g_a7PfAddLastNode = nodePtr;
    g_a7PfAddLastArg5 = f5;
    if (pf) {
        g_a7PfSeenB4 = *(const int32_t*)((const BYTE*)pf + 0xB4);
        g_a7PfSeenB0 = *(const int32_t*)((const BYTE*)pf + 0xB0);
        g_a7PfSeen2C = *(const float*)((const BYTE*)pf + 0x2C);
    }
}

static void __fastcall MockA7PfRun(void* pf)
{
    ++g_a7PfRunCalls;
    if (pf && g_a7PfMockResultsPtr && !g_a7PfMockResultsPtr->empty()) {
        BYTE** beg = g_a7PfMockResultsPtr->data();
        BYTE** end = beg + g_a7PfMockResultsPtr->size();
        *(BYTE***)((BYTE*)pf + 0x1B0) = beg;
        *(BYTE***)((BYTE*)pf + 0x1B8) = end;
    }
}

static int g_a7CopyToolCalls = 0;
static BYTE* g_a7CopyHoverDst = nullptr;
static unsigned long long MockA7CopyWeightsTool(unsigned long long world, unsigned long long /*a2*/)
{
    ++g_a7CopyToolCalls;
    if (!world) return 0;
    *(BYTE**)(world + WORLD_HOVERED_BLD_OFF) = g_a7CopyHoverDst;
    if (g_mockExeBuffer && g_mockExeBuffer[0xA9EF51] != 0 && g_a7CopyHoverDst) {
        BYTE* srcBld = *(BYTE**)(world + WORLD_COPY_TOOL_SRC_BLD_OFF);
        if (srcBld && srcBld != g_a7CopyHoverDst) {
            memcpy(g_a7CopyHoverDst + BLD_COPY_WEIGHTS_BEGIN_OFFSET,
                   srcBld + BLD_COPY_WEIGHTS_BEGIN_OFFSET,
                   BLD_COPY_WEIGHTS_END_OFFSET - BLD_COPY_WEIGHTS_BEGIN_OFFSET);
        }
    }
    return 1;
}

static int g_a7RebuildStoragesCalls = 0;
static std::vector<BYTE*> g_a7RebuildStoragesSeenBlds;
static void MockA7RebuildBldStorages(BYTE* /*world*/, BYTE* bld)
{
    ++g_a7RebuildStoragesCalls;
    g_a7RebuildStoragesSeenBlds.push_back(bld);
}

static bool SubTest_A7_Bug1_ResearchRecomputeAndSpIsolation()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Verify exact 16-byte SOVIET64.exe v1.2.0.9 RVA_RESEARCH_RECOMPUTE prologue match & stale rejection
    const BYTE validPrologue[16] = {
        0x40, 0x57, 0x48, 0x83, 0xEC, 0x60, 0x48, 0x8D,
        0x15, 0xF3, 0xE4, 0x5D, 0x00, 0xC7, 0x81, 0xFC
    };
    const BYTE stalePrologue[16] = {
        0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C,
        0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x57
    };
    TEST_CHECK(TwoStates_MatchesResearchRecomputePrologueForTest(validPrologue, sizeof(validPrologue)));
    TEST_CHECK(!TwoStates_MatchesResearchRecomputePrologueForTest(stalePrologue, sizeof(stalePrologue)));
    TEST_CHECK(!TwoStates_MatchesResearchRecomputePrologueForTest(validPrologue, 15));

    // 2. Fallback clears stale unlocks[] rather than preserving unlocks copied from another state/save
    std::vector<BYTE> resBuf(8 * RESEARCH_ITEM_STRIDE, 0);
    BYTE* t0 = resBuf.data() + 0 * RESEARCH_ITEM_STRIDE;
    BYTE* t2 = resBuf.data() + 2 * RESEARCH_ITEM_STRIDE;
    BYTE* t5 = resBuf.data() + 5 * RESEARCH_ITEM_STRIDE;
    t0[RESEARCH_ITEM_INITIAL_OFFSET] = 1;
    t2[RESEARCH_ITEM_PROGRESS_OFFSET] = 0; // set float 1.0f below
    *(float*)(t2 + RESEARCH_ITEM_PROGRESS_OFFSET) = 1.0f;
    t2[RESEARCH_ITEM_AVAILABLE_OFFSET] = 1;
    *(float*)(t5 + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.0f;
    *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET) = resBuf.data();
    *(BYTE**)(world + WORLD_RESEARCH_VEC_END_OFFSET)   = resBuf.data() + resBuf.size();

    memset(world + WORLD_RESEARCH_UNLOCKS_OFFSET, 0, WORLD_RESEARCH_UNLOCKS_BYTES);
    world[WORLD_RESEARCH_UNLOCKS_OFFSET + 5] = 1; // stale unlock on incomplete tech 5
    g_mockExeBuffer[RVA_RESEARCH_RECOMPUTE] = 0xCC; // force fallback path
    TwoStates_RecomputeEngineResearchForTest(world);
    TEST_CHECK(world[WORLD_RESEARCH_UNLOCKS_OFFSET + 5] == 0);
    TEST_CHECK(world[WORLD_RESEARCH_UNLOCKS_OFFSET + 2] == 1);
    TEST_CHECK(t2[RESEARCH_ITEM_AVAILABLE_OFFSET] == 0);
    TEST_CHECK(t0[RESEARCH_ITEM_AVAILABLE_OFFSET] == 1);

    // 3. Singleplayer H_UnivResearchPanel isolation: never auto-completes near-complete orphaned tech in SP
    std::vector<BYTE> univSp(BUILDING_STRUCT_BYTES, 0);
    *(int*)univSp.data() = 510;
    *(float*)(univSp.data() + OBJ_POS_OFFSET) = -400.0f;
    *(float*)(t5 + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.9999f;
    *(BYTE**)(t5 + RESEARCH_ITEM_BLD_PTR_OFFSET) = nullptr;
    world[WORLD_RESEARCH_UNLOCKS_OFFSET + 5] = 0;
    TwoStates_UnivResearchPanelForTest(world, univSp.data(), -1, 0.5f);
    TEST_CHECK(*(float*)(t5 + RESEARCH_ITEM_PROGRESS_OFFSET) < 1.0f);
    TEST_CHECK(world[WORLD_RESEARCH_UNLOCKS_OFFSET + 5] == 0);
    return true;
}

static bool SubTest_A7_Bug2_DiscardAndEmptySites()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    GameCalls_ResetSessionState();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    g_a7DiscardCargoCalls = 0;
    g_a7DiscardCarriedCalls = 0;
    g_a7CanDiscardStorageCalls = 0;
    g_a7CanDiscardStorageRet = 1;
    WriteAbsJmp12(g_mockExeBuffer + FN_DISCARD_VEH_CARGO_RVA, (void*)&MockA7DiscardVehCargo);
    WriteAbsJmp12(g_mockExeBuffer + FN_DISCARD_CARRIED_VEH_RVA, (void*)&MockA7DiscardCarriedVeh);
    WriteAbsJmp12(g_mockExeBuffer + FN_CAN_DISCARD_STORAGE_RVA, (void*)&MockA7CanDiscardStorage);

    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_DISCARD_VEH_CARGO_RVA, FN_DISCARD_VEH_CARGO_RVA));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_DISCARD_CARRIED_VEH_RVA, FN_DISCARD_CARRIED_VEH_RVA));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_EMPTY_STORAGE_RVA, FN_CAN_DISCARD_STORAGE_RVA));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_EMPTY_BLD_VEH_CARGO_POPUP_RVA, FN_DISCARD_VEH_CARGO_RVA));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_EMPTY_BLD_VEH_CARGO_CONFIRM_RVA, FN_DISCARD_VEH_CARGO_RVA));
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_DISCARD_VEH_CARGO_RVA), "Vb") == 0);
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_DISCARD_CARRIED_VEH_RVA), "WVbbbbI") == 0);
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_EMPTY_STORAGE_RVA), "BI") == 0);

    // Build West/East vehicles + wagon for unloading counter reset
    std::vector<BYTE> vehWest(VEHICLE_STRUCT_BYTES, 0), vehWagon(VEHICLE_STRUCT_BYTES, 0), vehEast(VEHICLE_STRUCT_BYTES, 0);
    *(int*)(vehWest.data() + VEH_ID_OFFSET) = 101;
    *(float*)(vehWest.data() + VEH_POS_OFFSET) = -500.0f;
    *(int*)(vehWagon.data() + VEH_ID_OFFSET) = 102;
    *(float*)(vehWagon.data() + VEH_POS_OFFSET) = -500.0f;
    *(int*)(vehEast.data() + VEH_ID_OFFSET) = 103;
    *(float*)(vehEast.data() + VEH_POS_OFFSET) = 500.0f;
    std::vector<BYTE*> wagons = { vehWagon.data() };
    WriteMockVectorHeader(vehWest.data() + VEH_ATTACHED_WAGONS_BEGIN_OFF, wagons);
    std::vector<BYTE*> vehs = { vehWest.data(), vehWagon.data(), vehEast.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehs);

    // Build West/East buildings + storage slots
    std::vector<BYTE> bldWest(BUILDING_STRUCT_BYTES, 0), bldEast(BUILDING_STRUCT_BYTES, 0);
    *(int*)bldWest.data() = 201;
    *(float*)(bldWest.data() + OBJ_POS_OFFSET) = -500.0f;
    *(int*)bldEast.data() = 202;
    *(float*)(bldEast.data() + OBJ_POS_OFFSET) = 500.0f;
    *(BYTE**)(vehWest.data() + VEH_BAY_TARGET_BLD_OFFSET) = bldWest.data();

    auto setUnloadBusy = [](BYTE* v) {
        *(uint64_t*)(v + VEH_LOAD_TIMER_55C_OFF) = 42ULL;
        *(uint64_t*)(v + VEH_LOAD_TIMER_594_OFF) = 99ULL;
        *(float*)(v + VEH_LOAD_RATE_568_OFF) = 7.5f;
        *(uint32_t*)(v + VEH_LOAD_STATE_179C_OFF) = 3u;
        *(uint32_t*)(v + VEH_LOAD_STATE_564_OFF) = 4u;
        *(uint32_t*)(v + VEH_LOAD_STATE_1310_OFF) = 5u;
        v[VEH_LOAD_FLAG_59C_OFF] = 1;
    };
    setUnloadBusy(vehWest.data());
    setUnloadBusy(vehWagon.data());

    std::vector<BYTE> slotSubWest(2 * 0x10u, 0), slotSubEast(0x10u, 0);
    *(float*)(slotSubWest.data() + 0 * 0x10u + 8u) = 12.5f;
    *(float*)(slotSubWest.data() + 1 * 0x10u + 8u) = 7.0f;
    *(float*)(slotSubEast.data() + 0 * 0x10u + 8u) = 9.0f;
    std::vector<BYTE> slotsWest(BLD_STORAGE_SLOT_SIZE, 0), slotsEast(BLD_STORAGE_SLOT_SIZE, 0);
    *(BYTE**)(slotsWest.data() + 0) = slotSubWest.data();
    *(BYTE**)(slotsWest.data() + 8) = slotSubWest.data() + slotSubWest.size();
    *(BYTE**)(slotsEast.data() + 0) = slotSubEast.data();
    *(BYTE**)(slotsEast.data() + 8) = slotSubEast.data() + slotSubEast.size();
    *(BYTE**)(bldWest.data() + BLD_STORAGE_OFFSET + 0) = slotsWest.data();
    *(BYTE**)(bldWest.data() + BLD_STORAGE_OFFSET + 8) = slotsWest.data() + slotsWest.size();
    *(BYTE**)(bldEast.data() + BLD_STORAGE_OFFSET + 0) = slotsEast.data();
    *(BYTE**)(bldEast.data() + BLD_STORAGE_OFFSET + 8) = slotsEast.data() + slotsEast.size();

    std::vector<BYTE*> blds = { bldWest.data(), bldEast.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, blds);

    // 1. SP pass-through on SITE_EMPTY_STORAGE_RVA returns native CanDiscardStorage result (1)
    unsigned long long ret = 99;
    const unsigned long long slotWestArgs[7] = { (unsigned long long)(uintptr_t)slotsWest.data(), 0, 0, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_EMPTY_STORAGE_RVA, slotWestArgs, &ret));
    TEST_CHECK(ret == 1 && g_a7CanDiscardStorageCalls == 1);

    // 2. TwoStates + Lockstep Capture
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_RegisterVehicleOwner(101, 1);
    TwoStates_RegisterVehicleOwner(102, 1);
    TwoStates_RegisterVehicleOwner(103, 2);
    Commands_SetSession(COMMANDS_HOST);

    // Foreign refusals
    const unsigned long long discardEast[7] = { (unsigned long long)(uintptr_t)vehEast.data(), 1, 0, 0, 0, 0, 0 };
    const unsigned long long carriedEast[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)vehEast.data(), 1, 0, 0, 0, 0x3F800000u };
    const unsigned long long slotEastArgs[7] = { (unsigned long long)(uintptr_t)slotsEast.data(), 0, 0, 0, 0, 0, 0 };
    unsigned long long retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_DISCARD_VEH_CARGO_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_DISCARD_VEH_CARGO_RVA, discardEast, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_DISCARD_VEH_CARGO_SKIP_RVA));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_DISCARD_CARRIED_VEH_RVA, carriedEast, &ret));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_EMPTY_STORAGE_RVA, slotEastArgs, &ret) && ret == 0);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    // Waiting Lobby block on SITE_EMPTY_STORAGE_RVA
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_EMPTY_STORAGE_RVA, slotWestArgs, &ret) && ret == 0);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 0;

    // Own West actions: capture, skip retAddr, zero local mutation before boundary
    const unsigned long long discardWest[7] = { (unsigned long long)(uintptr_t)vehWest.data(), 1, 0, 0, 0, 0, 0 };
    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_DISCARD_VEH_CARGO_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_DISCARD_VEH_CARGO_RVA, discardWest, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_DISCARD_VEH_CARGO_SKIP_RVA));
    TEST_CHECK(*(uint64_t*)(vehWest.data() + VEH_LOAD_TIMER_55C_OFF) == 42ULL);

    const unsigned long long carriedWest[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)vehWest.data(), 1, 0, 0, 0, 0x3F800000u };
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_DISCARD_CARRIED_VEH_RVA, carriedWest, &ret));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_EMPTY_STORAGE_RVA, slotWestArgs, &ret) && ret == 0);
    TEST_CHECK(*(float*)(slotSubWest.data() + 0 * 0x10u + 8u) == 12.5f);

    const unsigned long long emptyParkedArgs[7] = { (unsigned long long)(uintptr_t)vehWagon.data(), 0, 0, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_EMPTY_BLD_VEH_CARGO_POPUP_RVA, emptyParkedArgs, &ret));
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_EMPTY_BLD_VEH_CARGO_CONFIRM_RVA, emptyParkedArgs, &ret));
    TEST_CHECK(g_a7DiscardCarriedCalls == 0);

    // When CanDiscardStorage returns 0 at boundary, storage remains unchanged on first test
    g_a7CanDiscardStorageRet = 0;
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_a7DiscardCargoCalls == 3);
    TEST_CHECK(g_a7DiscardLastVeh == vehWagon.data() && g_a7DiscardLastFlag == 0);
    TEST_CHECK(*(uint64_t*)(vehWest.data() + VEH_LOAD_TIMER_55C_OFF) == 0ULL);
    TEST_CHECK(*(float*)(vehWest.data() + VEH_LOAD_RATE_568_OFF) == 1.0f);
    TEST_CHECK(vehWest[VEH_LOAD_FLAG_59C_OFF] == 0);
    TEST_CHECK(*(uint64_t*)(vehWagon.data() + VEH_LOAD_TIMER_55C_OFF) == 0ULL);
    TEST_CHECK(g_a7DiscardCarriedCalls == 1 && g_a7CarriedVeh == vehWest.data() && g_a7CarriedArgs[0] == 1 && g_a7CarriedArgs[4] == 0x3F800000u);
    TEST_CHECK(*(float*)(slotSubWest.data() + 0 * 0x10u + 8u) == 12.5f);

    // Solo vehicle (empty 0x3A0..0x3A8) discarding at bay preserves unloading counters (exact parity with 0x8084DC..0x8084F0),
    // and re-submitting empty storage with CanDiscardStorageRet == 1 zeros both subslots
    std::vector<BYTE> soloVeh(VEHICLE_STRUCT_BYTES, 0);
    *(int*)(soloVeh.data() + VEH_ID_OFFSET) = 104;
    *(float*)(soloVeh.data() + VEH_POS_OFFSET) = -500.0f;
    *(BYTE**)(soloVeh.data() + VEH_BAY_TARGET_BLD_OFFSET) = bldWest.data();
    setUnloadBusy(soloVeh.data());
    vehs.push_back(soloVeh.data());
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehs);
    TwoStates_RegisterVehicleOwner(104, 1);
    const unsigned long long discardSolo[7] = { (unsigned long long)(uintptr_t)soloVeh.data(), 1, 0, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_DISCARD_VEH_CARGO_RVA, discardSolo, &ret));

    g_a7CanDiscardStorageRet = 1;
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_EMPTY_STORAGE_RVA, slotWestArgs, &ret) && ret == 0);
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_a7DiscardCargoCalls == 4);
    TEST_CHECK(g_a7DiscardLastVeh == soloVeh.data() && g_a7DiscardLastFlag == 1);
    TEST_CHECK(*(uint64_t*)(soloVeh.data() + VEH_LOAD_TIMER_55C_OFF) == 42ULL);
    TEST_CHECK(*(float*)(soloVeh.data() + VEH_LOAD_RATE_568_OFF) == 7.5f);
    TEST_CHECK(*(float*)(slotSubWest.data() + 0 * 0x10u + 8u) == 0.0f);
    TEST_CHECK(*(float*)(slotSubWest.data() + 1 * 0x10u + 8u) == 0.0f);

    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_A7_Bug3_Bug4_RepairAndCrimeCancel()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    GameCalls_ResetSessionState();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    g_a7RepairCancelCalls = 0;
    g_a7PlaySoundCalls = 0;
    g_a7PlaySoundLastR8 = 0xFFu;
    g_a7CrimeExpireCalls = 0;
    g_a7CrimeDeleteCalls = 0;
    WriteAbsJmp12(g_mockExeBuffer + FN_REPAIR_CANCEL_QUEUE_RVA, (void*)&MockA7RepairCancelQueue);
    WriteAbsJmp12(g_mockExeBuffer + FN_UI_PLAY_SOUND_RVA, (void*)&MockA7PlaySound);
    WriteAbsJmp12(g_mockExeBuffer + RVA_CRIME_EXPIRE_CASE, (void*)&MockA7CrimeExpireCase);
    WriteAbsJmp12(g_mockExeBuffer + FN_CRIME_DELETE_CASE_RVA, (void*)&MockA7CrimeDeleteCase);

    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_REPAIR_CANCEL_QUEUE_RVA, FN_REPAIR_CANCEL_QUEUE_RVA));
    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_CANCEL_CRIME_ASSIGN_RVA, FN_UI_PLAY_SOUND_RVA));
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_REPAIR_CANCEL_QUEUE_RVA), "WBII") == 0);
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_CANCEL_CRIME_ASSIGN_RVA), "WxIBI") == 0);

    std::vector<BYTE> bldWest(BUILDING_STRUCT_BYTES, 0), bldEast(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> region(0x200, 0), cityStats(0x400, 0);
    *(int*)bldWest.data() = 301;
    *(float*)(bldWest.data() + OBJ_POS_OFFSET) = -600.0f;
    *(BYTE**)(bldWest.data() + BLD_CITY_REGION_PTR_OFF) = region.data();
    *(BYTE**)(region.data() + REGION_CITY_STATS_PTR_OFF) = cityStats.data();
    *(int*)bldEast.data() = 302;
    *(float*)(bldEast.data() + OBJ_POS_OFFSET) = 600.0f;
    std::vector<BYTE*> blds = { bldWest.data(), bldEast.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, blds);

    std::vector<BYTE> crimeCase(0x78, 0);
    *(int32_t*)(crimeCase.data() + CASE_STATUS_OFF) = 5;
    *(BYTE**)(crimeCase.data() + CASE_BLD_OFF) = bldWest.data();
    *(int32_t*)(crimeCase.data() + CASE_TYPE_OFF) = 2;
    std::vector<BYTE*> cases = { crimeCase.data() };
    WriteMockVectorHeader(world + WORLD_CRIME_CASES_BEGIN_OFF, cases);

    // 1. SP path for SITE_CANCEL_CRIME_ASSIGN_RVA passes r8b == 1 to PlaySound & does not skip retAddr
    unsigned long long ret = 0;
    const unsigned long long crimeWestArgs[7] = {
        (unsigned long long)(uintptr_t)world, 0,
        (unsigned long long)(uintptr_t)crimeCase.data(),
        (unsigned long long)(uintptr_t)bldWest.data(), 0, 0, 0
    };
    unsigned long long retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_CANCEL_CRIME_ASSIGN_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_CANCEL_CRIME_ASSIGN_RVA, crimeWestArgs, &ret, &retAddr));
    TEST_CHECK(g_a7PlaySoundCalls == 1 && g_a7PlaySoundLastR8 == 1);
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_CANCEL_CRIME_ASSIGN_AFTER_RVA));

    // 2. TwoStates & Lockstep Capture + Boundary Replay
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    Commands_SetSession(COMMANDS_HOST);

    const unsigned long long repairEast[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)bldEast.data(), 2, 0, 0, 0, 0 };
    const unsigned long long repairWest[7] = { (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)bldWest.data(), 2, 0, 0, 0, 0 };
    const unsigned long long crimeEastArgs[7] = {
        (unsigned long long)(uintptr_t)world, 0,
        (unsigned long long)(uintptr_t)crimeCase.data(),
        (unsigned long long)(uintptr_t)bldEast.data(), 0, 0, 0
    };
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_REPAIR_CANCEL_QUEUE_RVA, repairEast, &ret));
    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_CANCEL_CRIME_ASSIGN_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_CANCEL_CRIME_ASSIGN_RVA, crimeEastArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_CANCEL_CRIME_ASSIGN_SKIP_RVA));
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    // Waiting Lobby block on both
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_REPAIR_CANCEL_QUEUE_RVA, repairWest, &ret));
    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_CANCEL_CRIME_ASSIGN_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_CANCEL_CRIME_ASSIGN_RVA, crimeWestArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_CANCEL_CRIME_ASSIGN_SKIP_RVA));
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 0;

    // Capture wrong-check rejection message while live, then submit live West repair + crime cancel
    BYTE rawCrimeMsg[256] = {};
    size_t crimeMsgSize = 0;
    TEST_CHECK(GameCalls_CaptureMsgForTest(SITE_CANCEL_CRIME_ASSIGN_RVA, crimeWestArgs, rawCrimeMsg, sizeof(rawCrimeMsg), &crimeMsgSize));

    TEST_CHECK(GameCalls_RunSiteForTest(SITE_REPAIR_CANCEL_QUEUE_RVA, repairWest, &ret));
    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_CANCEL_CRIME_ASSIGN_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_CANCEL_CRIME_ASSIGN_RVA, crimeWestArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_CANCEL_CRIME_ASSIGN_SKIP_RVA));
    TEST_CHECK(g_a7RepairCancelCalls == 0 && g_a7CrimeDeleteCalls == 0);

    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_a7RepairCancelCalls == 1 && g_a7RepairLastWorld == world && g_a7RepairLastBld == bldWest.data() &&
               g_a7RepairLastIdx == 2 && g_a7RepairLastFlag == 0);
    TEST_CHECK(g_a7CrimeExpireCalls == 1 && g_a7CrimeExpireLastCase == crimeCase.data() && g_a7CrimeExpireLastArg == 0.0f);
    TEST_CHECK(g_a7CrimeDeleteCalls == 1 && g_a7CrimeDeleteLastCase == crimeCase.data());
    TEST_CHECK(*(int32_t*)(cityStats.data() + CITY_STATS_CRIME2_OFF) == 1);
    TEST_CHECK(*(int32_t*)(world + WORLD_CRIME_EXPIRED_STAT2_OFF) == 1);
    TEST_CHECK(*(uint16_t*)(bldWest.data() + BLD_CRIME_CANCEL_COUNTERS_OFF + 2u * 4u) == 1u);

    // Mismatched crimeCase check must cleanly abort without calling expire/delete or bumping stats again
    TEST_CHECK(GameCalls_ApplyCommand(rawCrimeMsg, crimeMsgSize));
    TEST_CHECK(g_a7CrimeExpireCalls == 1 && g_a7CrimeDeleteCalls == 1);
    TEST_CHECK(*(int32_t*)(world + WORLD_CRIME_EXPIRED_STAT2_OFF) == 1);

    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_A7_Bug5_DoFindConnections()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    GameCalls_ResetSessionState();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    g_a7PfCtorCalls = 0;
    g_a7PfDtorCalls = 0;
    g_a7DoRemoveLinkCalls = 0;
    g_a7PfAddStartCalls = 0;
    g_a7PfAddLastNode = 0;
    g_a7PfAddLastArg5 = 0.0f;
    g_a7PfRunCalls = 0;
    g_a7PfSeenB4 = 0;
    g_a7PfSeenB0 = 0;
    g_a7PfSeen2C = 0.0f;
    WriteAbsJmp12(g_mockExeBuffer + FN_PF_CTOR_RVA, (void*)&MockA7PfCtor);
    WriteAbsJmp12(g_mockExeBuffer + FN_PF_DTOR_RVA, (void*)&MockA7PfDtor);
    WriteAbsJmp12(g_mockExeBuffer + FN_DO_REMOVE_LINK_RVA, (void*)&MockA7DoRemoveLink);
    WriteAbsJmp12(g_mockExeBuffer + FN_PF_ADD_START_RVA, (void*)&MockA7PfAddStart);
    WriteAbsJmp12(g_mockExeBuffer + FN_PF_RUN_RVA, (void*)&MockA7PfRun);
    WriteAbsJmp12(g_mockExeBuffer + FN_GAME_OP_NEW_RVA, (void*)&MockA7OpNew);
    WriteAbsJmp12(g_mockExeBuffer + FN_DO_VEC_PUSH_RVA, (void*)&MockA7VecPush);
    WriteAbsJmp12(g_mockExeBuffer + FN_DO_CFG_CTOR_RVA, (void*)&MockA7CfgCtor);
    *(float*)(g_mockExeBuffer + FLT_NEG_ONE_RVA) = -1.0f;

    std::vector<BYTE*> pfResults;
    std::vector<BYTE*> doVecStorage;
    std::vector<std::vector<BYTE>> opNewArena;
    opNewArena.reserve(64);
    g_a7PfMockResultsPtr = &pfResults;
    g_a7DoVecStoragePtr = &doVecStorage;
    g_a7OpNewArenaPtr = &opNewArena;

    // 8 candidate path results: [0] is depot (cat 0x2D, skipped), [1..7] are 7 factories (cat 5, max 6 attached)
    std::vector<BYTE> btypeDepot(0x400, 0), btypeFactory(0x400, 0);
    *(int32_t*)(btypeDepot.data() + BLD_TYPE_CAT_OFF) = 0x2D;
    *(int32_t*)(btypeFactory.data() + BLD_TYPE_CAT_OFF) = 5;
    std::vector<BYTE> resNodes(8 * 0x80u, 0);
    std::vector<BYTE*> resTargets(8, nullptr);
    std::vector<BYTE> candBlds(8 * BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> resStructs(8 * 0x48u, 0);
    std::vector<BYTE*> resLastPtrs(8, nullptr);
    for (int i = 0; i < 8; ++i) {
        BYTE* cb = candBlds.data() + (size_t)i * BUILDING_STRUCT_BYTES;
        *(int32_t*)cb = 450 + i;
        *(BYTE**)(cb + BLD_TYPE_OFFSET) = (i == 0) ? btypeDepot.data() : btypeFactory.data();
        BYTE* rn = resNodes.data() + (size_t)i * 0x80u;
        resTargets[i] = cb;
        *(BYTE***)(rn + 0x70) = &resTargets[i];
        resLastPtrs[i] = rn;
        BYTE* rs = resStructs.data() + (size_t)i * 0x48u;
        *(BYTE***)(rs + 0x00) = &resLastPtrs[i];
        *(BYTE***)(rs + 0x08) = &resLastPtrs[i] + 1;
        *(BYTE**)(rs + 0x40) = cb;
        pfResults.push_back(rs);
    }

    TEST_CHECK(GameCalls_HasCallSiteForTest(SITE_DO_FIND_CONNECTIONS_RVA, FN_PF_CTOR_RVA));
    TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(SITE_DO_FIND_CONNECTIONS_RVA), "xWB") == 0);

    std::vector<BYTE> doWest(BUILDING_STRUCT_BYTES, 0), doEast(BUILDING_STRUCT_BYTES, 0), facBld(BUILDING_STRUCT_BYTES, 0);
    *(int*)doWest.data() = 401;
    *(float*)(doWest.data() + OBJ_POS_OFFSET) = -700.0f;
    *(int*)doEast.data() = 402;
    *(float*)(doEast.data() + OBJ_POS_OFFSET) = 700.0f;
    *(int*)facBld.data() = 403;
    std::vector<BYTE*> blds = { doWest.data(), doEast.data(), facBld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, blds);

    std::vector<BYTE> oldLinkEntry(0x18, 0);
    *(BYTE**)(oldLinkEntry.data() + 8) = facBld.data();
    std::vector<BYTE*> oldLinks = { oldLinkEntry.data() };
    WriteMockVectorHeader(doWest.data() + BLD_DO_CONNECTIONS_BEGIN_OFF, oldLinks);

    std::vector<BYTE> roadNode(0x80, 0);
    std::vector<BYTE> vehEntry(BLD_DO_VEH_ENTRY_STRIDE, 0);
    *(int32_t*)(vehEntry.data() + 0) = 3;
    *(BYTE**)(vehEntry.data() + 0x30) = roadNode.data();
    *(BYTE**)(doWest.data() + BLD_DO_VEH_ENTRIES_BEGIN_OFF) = vehEntry.data();
    *(BYTE**)(doWest.data() + BLD_DO_VEH_ENTRIES_END_OFF) = vehEntry.data() + vehEntry.size();

    // 1. SP pass-through invokes native PF ctor without skipping retAddr
    alignas(16) BYTE spPf[0x400] = {};
    unsigned long long ret = 0;
    const unsigned long long doWestArgs[7] = {
        (unsigned long long)(uintptr_t)spPf, (unsigned long long)(uintptr_t)world,
        (unsigned long long)(uintptr_t)doWest.data(), 0, 0, 0, 0
    };
    const unsigned long long doEastArgs[7] = {
        (unsigned long long)(uintptr_t)spPf, (unsigned long long)(uintptr_t)world,
        (unsigned long long)(uintptr_t)doEast.data(), 0, 0, 0, 0
    };
    unsigned long long retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_DO_FIND_CONNECTIONS_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_DO_FIND_CONNECTIONS_RVA, doWestArgs, &ret, &retAddr));
    TEST_CHECK(g_a7PfCtorCalls == 1 && retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_DO_FIND_CONNECTIONS_AFTER_RVA));

    // 2. TwoStates, WaitingLobby & Capture/Replay
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    Commands_SetSession(COMMANDS_HOST);

    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_DO_FIND_CONNECTIONS_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_DO_FIND_CONNECTIONS_RVA, doEastArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_DO_FIND_CONNECTIONS_SKIP_RVA));
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_DO_FIND_CONNECTIONS_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_DO_FIND_CONNECTIONS_RVA, doWestArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_DO_FIND_CONNECTIONS_SKIP_RVA));
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 0;

    retAddr = (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_DO_FIND_CONNECTIONS_AFTER_RVA);
    TEST_CHECK(GameCalls_RunSiteWithRetAddrForTest(SITE_DO_FIND_CONNECTIONS_RVA, doWestArgs, &ret, &retAddr));
    TEST_CHECK(retAddr == (unsigned long long)(uintptr_t)(g_mockExeBuffer + SITE_DO_FIND_CONNECTIONS_SKIP_RVA));
    TEST_CHECK(g_a7DoRemoveLinkCalls == 0);

    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_a7DoRemoveLinkCalls == 1 && g_a7DoRemoveLastDo == doWest.data() && g_a7DoRemoveLastTarget == facBld.data());
    TEST_CHECK(g_a7PfCtorCalls == 2 && g_a7PfAddStartCalls == 1 && g_a7PfRunCalls == 1 && g_a7PfDtorCalls == 1);
    TEST_CHECK(g_a7PfSeenB4 == 4 && g_a7PfSeenB0 == 2 && fabsf(g_a7PfSeen2C - 30.0f) < 1e-4f);
    TEST_CHECK(g_a7PfAddLastNode == (unsigned long long)(uintptr_t)roadNode.data() &&
               fabsf(g_a7PfAddLastArg5 - (-1.0f)) < 1e-4f);
    // Depot [0] excluded and attachment capped at 6 connections ([1..6] out of 7 valid factories)
    TEST_CHECK(doVecStorage.size() == 6);
    TEST_CHECK(doWest[BLD_DO_HAS_CONN_FLAG_OFF] == 1);
    TEST_CHECK(fabsf(*(float*)(doWest.data() + BLD_DO_TIMER_OFF) - 3.0f) < 1e-4f);
    for (size_t i = 0; i < 6; ++i) {
        BYTE* entry = doVecStorage[i];
        TEST_CHECK(*(BYTE**)(entry + 0x08) == candBlds.data() + (i + 1) * BUILDING_STRUCT_BYTES);
        BYTE* cfg = *(BYTE**)(entry + 0x10);
        TEST_CHECK(cfg != nullptr && cfg[0x00] == 1 && cfg[0xC8] == 1 && cfg[0x28] == 1 && cfg[0xF0] == 1);
        TEST_CHECK(*(uint64_t*)(cfg + 0x10) == 0x11112222ULL && *(uint64_t*)(cfg + 0xD8) == 0x33334444ULL);
    }

    g_a7PfMockResultsPtr = nullptr;
    g_a7DoVecStoragePtr = nullptr;
    g_a7OpNewArenaPtr = nullptr;
    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_A7_Bug6_CopyWeightsTool()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BuildingSwitches_Reset();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    g_a7CopyToolCalls = 0;
    g_a7CopyHoverDst = nullptr;
    BuildingSwitches_SetCopyWeightsOverrideForTest(&MockA7CopyWeightsTool);

    std::vector<BYTE> btype5(0x440, 0), btype9(0x440, 0);
    *(int32_t*)(btype5.data() + BLD_TYPE_CAT_OFF) = 5;
    *(int32_t*)(btype9.data() + BLD_TYPE_CAT_OFF) = 9;

    std::vector<BYTE> srcBld(BUILDING_STRUCT_BYTES, 0), dstWest(BUILDING_STRUCT_BYTES, 0),
                      dstEast(BUILDING_STRUCT_BYTES, 0), dstPlanned(BUILDING_STRUCT_BYTES, 0),
                      dstWrongCat(BUILDING_STRUCT_BYTES, 0);
    auto initBld = [](BYTE* b, int id, float x, BYTE* btype, BYTE planned, float built) {
        *(int32_t*)b = id;
        *(float*)(b + OBJ_POS_OFFSET) = x;
        *(BYTE**)(b + 0x318) = btype;
        b[BLD_IS_PLANNED_OFF] = planned;
        *(float*)(b + BLD_BUILT_PROGRESS_OFF) = built;
    };
    initBld(srcBld.data(), 601, -400.0f, btype5.data(), 0, 1.0f);
    initBld(dstWest.data(), 602, -350.0f, btype5.data(), 0, 1.0f);
    initBld(dstEast.data(), 603, 450.0f, btype5.data(), 0, 1.0f);
    initBld(dstPlanned.data(), 604, -360.0f, btype5.data(), 1, 1.0f);
    initBld(dstWrongCat.data(), 605, -370.0f, btype9.data(), 0, 1.0f);

    // Put a pointer-like 64-bit value across weights [0..1] to verify IsNonPointerBuildingWord allows it
    *(uint64_t*)(srcBld.data() + BLD_COPY_WEIGHTS_BEGIN_OFFSET) = 0x00007FF812345678ULL;
    for (unsigned i = 2; i < 9; ++i) {
        *(uint32_t*)(srcBld.data() + BLD_COPY_WEIGHTS_BEGIN_OFFSET + i * 4u) = 100u + i;
    }

    std::vector<BYTE*> blds = { srcBld.data(), dstWest.data(), dstEast.data(), dstPlanned.data(), dstWrongCat.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, blds);
    *(BYTE**)(world + WORLD_COPY_TOOL_SRC_BLD_OFF) = srcBld.data();

    // 1. SP path mutates directly without lockstep command
    g_a7CopyHoverDst = dstPlanned.data();
    g_mockExeBuffer[0xA9EF51] = 1;
    TEST_CHECK(BuildingSwitches_CopyWeightsTool((unsigned long long)(uintptr_t)world, 0) == 1);
    TEST_CHECK(*(uint32_t*)(dstPlanned.data() + BLD_COPY_WEIGHTS_BEGIN_OFFSET + 8u) == 102u);
    memset(dstPlanned.data() + BLD_COPY_WEIGHTS_BEGIN_OFFSET, 0, BLD_COPY_WEIGHTS_END_OFFSET - BLD_COPY_WEIGHTS_BEGIN_OFFSET);

    // 2. Waiting lobby block clears PRESS_RVA temporarily and notifies without mutating or submitting
    Commands_SetSession(COMMANDS_HOST);
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    g_a7CopyHoverDst = dstWest.data();
    g_mockExeBuffer[0xA9EF51] = 1;
    TEST_CHECK(BuildingSwitches_CopyWeightsTool((unsigned long long)(uintptr_t)world, 0) == 1);
    TEST_CHECK(g_mockExeBuffer[0xA9EF51] == 1);
    TEST_CHECK(*(uint64_t*)(dstWest.data() + BLD_COPY_WEIGHTS_BEGIN_OFFSET) == 0ULL);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 0;

    // 3. Hover without press (PRESS_RVA == 0) submits nothing
    g_mockExeBuffer[0xA9EF51] = 0;
    TEST_CHECK(BuildingSwitches_CopyWeightsTool((unsigned long long)(uintptr_t)world, 0) == 1);
    TEST_CHECK(*(uint64_t*)(dstWest.data() + BLD_COPY_WEIGHTS_BEGIN_OFFSET) == 0ULL);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    // 4. Null dst restores prevHover; invalid planned/wrongCat/foreign targets submit nothing
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    g_mockExeBuffer[0xA9EF51] = 1;
    *(BYTE**)(world + WORLD_HOVERED_BLD_OFF) = srcBld.data();
    g_a7CopyHoverDst = nullptr;
    TEST_CHECK(BuildingSwitches_CopyWeightsTool((unsigned long long)(uintptr_t)world, 0) == 1);
    TEST_CHECK(*(BYTE**)(world + WORLD_HOVERED_BLD_OFF) == srcBld.data());

    BYTE* const kRejected[3] = { dstPlanned.data(), dstWrongCat.data(), dstEast.data() };
    for (BYTE* badDst : kRejected) {
        g_a7CopyHoverDst = badDst;
        BuildingSwitches_CopyWeightsTool((unsigned long long)(uintptr_t)world, 0);
        TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    }

    // 5. Valid click on dstWest defers local mutation & replays all 9 dwords at Commands_Boundary
    g_a7CopyHoverDst = dstWest.data();
    TEST_CHECK(BuildingSwitches_CopyWeightsTool((unsigned long long)(uintptr_t)world, 0) == 1);
    TEST_CHECK(*(uint64_t*)(dstWest.data() + BLD_COPY_WEIGHTS_BEGIN_OFFSET) == 0ULL);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));

    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(*(uint64_t*)(dstWest.data() + BLD_COPY_WEIGHTS_BEGIN_OFFSET) == 0x00007FF812345678ULL);
    for (unsigned i = 2; i < 9; ++i) {
        TEST_CHECK(*(uint32_t*)(dstWest.data() + BLD_COPY_WEIGHTS_BEGIN_OFFSET + i * 4u) == 100u + i);
    }

    BuildingSwitches_SetCopyWeightsOverrideForTest(nullptr);
    g_mockExeBuffer[0xA9EF51] = 0;
    Commands_SetSession(COMMANDS_OFF);
    BuildingSwitches_Reset();
    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_A7_Bug7_GameRulesRebuildStorages()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    GameCalls_ResetSessionState();
    Commands_SetSession(COMMANDS_OFF);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    g_a7RebuildStoragesCalls = 0;
    g_a7RebuildStoragesSeenBlds.clear();
    WriteAbsJmp12(g_mockExeBuffer + FN_REBUILD_BLD_STORAGES_RVA, (void*)&MockA7RebuildBldStorages);
    Commands_SetRebuildBldStoragesOverrideForTest(&MockA7RebuildBldStorages);

    const unsigned kRebuildSites[3] = {
        SITE_GAME_RULES_REBUILD_1_RVA, SITE_GAME_RULES_REBUILD_2_RVA, SITE_GAME_RULES_REBUILD_3_RVA
    };
    for (unsigned site : kRebuildSites) {
        TEST_CHECK(GameCalls_HasCallSiteForTest(site, FN_REBUILD_BLD_STORAGES_RVA));
        TEST_CHECK(strcmp(GameCalls_GetSiteSchemaForTest(site), "WB") == 0);
    }

    std::vector<BYTE> plannedBld(BUILDING_STRUCT_BYTES, 0), builtBld(BUILDING_STRUCT_BYTES, 0);
    plannedBld[BLD_IS_PLANNED_OFF] = 1;
    builtBld[BLD_IS_PLANNED_OFF] = 0;
    std::vector<BYTE*> blds = { plannedBld.data(), builtBld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, blds);

    // 1. SP path invokes native FN_REBUILD_BLD_STORAGES_RVA
    unsigned long long ret = 0;
    const unsigned long long rebuildArgs[7] = {
        (unsigned long long)(uintptr_t)world, (unsigned long long)(uintptr_t)plannedBld.data(), 0, 0, 0, 0, 0
    };
    TEST_CHECK(GameCalls_RunSiteForTest(SITE_GAME_RULES_REBUILD_1_RVA, rebuildArgs, &ret));
    TEST_CHECK(g_a7RebuildStoragesCalls == 1);

    // 2. Lockstep UI & WaitingLobby no-op all 3 sites without calling 0x1A11E0 or queueing commands
    Commands_SetSession(COMMANDS_HOST);
    for (unsigned site : kRebuildSites) {
        TEST_CHECK(GameCalls_RunSiteForTest(site, rebuildArgs, &ret));
    }
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    for (unsigned site : kRebuildSites) {
        TEST_CHECK(GameCalls_RunSiteForTest(site, rebuildArgs, &ret));
    }
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 0;
    TEST_CHECK(g_a7RebuildStoragesCalls == 1);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    // 3. ApplyGameRules invokes 0x1A11E0 ONLY on planned buildings when old5B8 != newC848 && newC848 > 1
    BYTE rulesCopy[16 * 4] = {};
    *(int32_t*)(world + WORLD_RULE_COMPLEX_STORAGES_OFF) = 1;
    *(int32_t*)(rulesCopy + 2 * 4) = 2; // kGameRules[2] maps 0xC848 -> 0x5B8
    g_a7RebuildStoragesSeenBlds.clear();
    TEST_CHECK(Commands_ApplyGameRulesForTest(rulesCopy, sizeof(rulesCopy)));
    TEST_CHECK(g_a7RebuildStoragesCalls == 2);
    TEST_CHECK(g_a7RebuildStoragesSeenBlds.size() == 1 && g_a7RebuildStoragesSeenBlds[0] == plannedBld.data());

    // Equal or <= 1 copy does not trigger rebuild
    *(int32_t*)(world + WORLD_RULE_COMPLEX_STORAGES_OFF) = 2;
    *(int32_t*)(rulesCopy + 2 * 4) = 2;
    TEST_CHECK(Commands_ApplyGameRulesForTest(rulesCopy, sizeof(rulesCopy)));
    TEST_CHECK(g_a7RebuildStoragesCalls == 2);

    *(int32_t*)(world + WORLD_RULE_COMPLEX_STORAGES_OFF) = 0;
    *(int32_t*)(rulesCopy + 2 * 4) = 1;
    TEST_CHECK(Commands_ApplyGameRulesForTest(rulesCopy, sizeof(rulesCopy)));
    TEST_CHECK(g_a7RebuildStoragesCalls == 2);

    Commands_SetRebuildBldStoragesOverrideForTest(nullptr);
    Commands_SetSession(COMMANDS_OFF);
    return true;
}

// ---------------------------------------------------------------------------
// v1.8.14 Networks Desync Fixes: Hover Demolish, Drag-Cancel/Upgrade & Mode 12
// ---------------------------------------------------------------------------

struct V1814RoadMockState {
    int fc040Calls = 0;
    int fcaf0Calls = 0;
    int commitCalls = 0;
    int shiftCancelCalls = 0;
    BYTE* tempStartNode = nullptr;
    BYTE* tempEndNode = nullptr;
    int fcaf0Mode = 0; // 0: leave gate=0, 1: set gate=1 with empty seg/node, 2: set gate=1 with seg+range
    int lastCommitOldType = 0;
    __int64 lastCommitUpgNode = 0;
    __int64 lastCommitUpgSeg = 0;
    int lastCommitRangeStart = 0;
    int lastCommitRangeEnd = 0;
    unsigned char lastCommitGate = 0;
    unsigned char lastCommitEndAttached = 0;
    __int64 lastCommitField740 = 0;
    unsigned char lastCommitKeyByte = 0;
    float lastCommitMouseRay[3] = {};
    float lastCommitCameraEye[3] = {};
    unsigned char lastFcaf0HoverFlag = 0;
    float lastFcaf0HoverPos[3] = {};
    __int64 lastFcaf0HoverEdge = 0;
    int lastFcaf0OldType = 0;
    std::vector<BYTE*>* removeNodeVecOnCommit = nullptr;
    // Mode 12 observation
    int32_t mode12SeenModalI32 = -1;
    unsigned char mode12SeenModalU8 = 0xFF;
    unsigned char mode12SeenHeldKey = 0xFF;
    unsigned char mode12SeenPress = 0;
    float mode12SeenRay[3] = {};
    float mode12SeenEye[3] = {};
    size_t mode12SeenViewListCount = 0;
    BYTE* mode12SeenViewListFirst = nullptr;
    BYTE* mode12TargetMgr = nullptr;
};

static V1814RoadMockState g_v1814Mock;

static void __fastcall MockV1814Fc040(__int64 manager, float*, unsigned __int64, char, int, unsigned __int64, float*)
{
    ++g_v1814Mock.fc040Calls;
    BYTE* mgr = (BYTE*)(uintptr_t)manager;
    if (g_v1814Mock.tempStartNode) *(BYTE**)(mgr + 0x428) = g_v1814Mock.tempStartNode;
    if (g_v1814Mock.tempEndNode) *(BYTE**)(mgr + 0x430) = g_v1814Mock.tempEndNode;
}

static void __fastcall MockV1814Fcaf0(__int64 manager, const float*, int, unsigned int,
                                      unsigned char, unsigned char, unsigned char, __int64, unsigned char, unsigned char)
{
    ++g_v1814Mock.fcaf0Calls;
    BYTE* mgr = (BYTE*)(uintptr_t)manager;
    if (g_v1814Mock.tempStartNode && !*(BYTE**)(mgr + 0x428)) *(BYTE**)(mgr + 0x428) = g_v1814Mock.tempStartNode;
    if (g_v1814Mock.tempEndNode && !*(BYTE**)(mgr + 0x430)) *(BYTE**)(mgr + 0x430) = g_v1814Mock.tempEndNode;
    g_v1814Mock.lastFcaf0HoverFlag = g_mockExeBuffer[0xA2E618];
    memcpy(g_v1814Mock.lastFcaf0HoverPos, g_mockExeBuffer + 0xA2E61C, 12);
    g_v1814Mock.lastFcaf0HoverEdge = *(__int64*)(g_mockExeBuffer + 0xA2E608);
    g_v1814Mock.lastFcaf0OldType = *(int*)(mgr + 0x394);
    if (g_v1814Mock.fcaf0Mode == 1) {
        *(unsigned char*)(mgr + 0x390) = 1;
        *(__int64*)(mgr + 0x380) = 0;
        *(__int64*)(mgr + NET_MGR_UPG_NODE_OFFSET) = 0;
    } else if (g_v1814Mock.fcaf0Mode == 2) {
        *(unsigned char*)(mgr + 0x390) = 1;
    }
}

static void __fastcall MockV1814Commit(__int64 manager, unsigned char, unsigned char, unsigned char,
                                       unsigned char, unsigned char, unsigned char)
{
    ++g_v1814Mock.commitCalls;
    BYTE* mgr = (BYTE*)(uintptr_t)manager;
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    g_v1814Mock.lastCommitOldType = *(int*)(mgr + 0x394);
    g_v1814Mock.lastCommitUpgNode = *(__int64*)(mgr + NET_MGR_UPG_NODE_OFFSET);
    g_v1814Mock.lastCommitUpgSeg = *(__int64*)(mgr + 0x380);
    g_v1814Mock.lastCommitRangeStart = *(int*)(mgr + 0x388);
    g_v1814Mock.lastCommitRangeEnd = *(int*)(mgr + 0x38C);
    g_v1814Mock.lastCommitGate = *(unsigned char*)(mgr + 0x390);
    g_v1814Mock.lastCommitEndAttached = *(unsigned char*)(mgr + 0x749);
    g_v1814Mock.lastCommitField740 = *(__int64*)(mgr + 0x740);
    g_v1814Mock.lastCommitKeyByte = g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x20];
    memcpy(g_v1814Mock.lastCommitMouseRay, world + WORLD_MOUSE_RAY_OFFSET, 12);
    memcpy(g_v1814Mock.lastCommitCameraEye, g_mockExeBuffer + CAMERA_EYE_RVA, 12);
    if (g_v1814Mock.removeNodeVecOnCommit) {
        g_v1814Mock.removeNodeVecOnCommit->clear();
        *(BYTE**)(mgr + NET_NODES_OFFSET) = nullptr;
        *(BYTE**)(mgr + NET_NODES_OFFSET + 8) = nullptr;
    }
}

static void* __fastcall MockV1814GameAlloc(size_t count, size_t stride)
{
    size_t bytes = count * stride;
    return calloc(1, bytes > 0 ? bytes : 16);
}

static void __fastcall MockV1814GameRelease(void* p, size_t, size_t)
{
    free(p);
}

static void __fastcall MockV1814ShiftCancel(__int64 worldPtr)
{
    ++g_v1814Mock.shiftCancelCalls;
    BYTE* world = (BYTE*)(uintptr_t)worldPtr;
    g_v1814Mock.mode12SeenModalI32 = *(int32_t*)(world + 0xBEA8);
    g_v1814Mock.mode12SeenModalU8 = *(unsigned char*)(world + 0xBEAC);
    g_v1814Mock.mode12SeenHeldKey = g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x2A];
    g_v1814Mock.mode12SeenPress = g_mockExeBuffer[0xA9EF51];
    memcpy(g_v1814Mock.mode12SeenRay, world + WORLD_MOUSE_RAY_OFFSET, 12);
    memcpy(g_v1814Mock.mode12SeenEye, g_mockExeBuffer + CAMERA_EYE_RVA, 12);
    if (g_v1814Mock.mode12TargetMgr) {
        BYTE** beg = *(BYTE***)(g_v1814Mock.mode12TargetMgr + 0xAA0);
        BYTE** end = *(BYTE***)(g_v1814Mock.mode12TargetMgr + 0xAA8);
        g_v1814Mock.mode12SeenViewListCount = (beg && end > beg) ? (size_t)(end - beg) : 0u;
        g_v1814Mock.mode12SeenViewListFirst = (g_v1814Mock.mode12SeenViewListCount > 0) ? beg[0] : nullptr;
        // Cancel the first planned segment found in +0xAA0..+0xAA8, mirroring 0x22F270
        if (g_v1814Mock.mode12SeenModalI32 == 0 && g_v1814Mock.mode12SeenModalU8 == 0 &&
            g_v1814Mock.mode12SeenPress != 0 && g_v1814Mock.mode12SeenViewListFirst != nullptr) {
            *(unsigned char*)(g_v1814Mock.mode12SeenViewListFirst + 0x140) = 0;
        }
    }
}

static bool SubTest_V1814_HoverDemolishCaptureAndReplay()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);
    g_v1814Mock = {};
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> roadMgr(0x1000, 0);
    std::vector<BYTE> node0(0x100, 0), node1(0x100, 0), standaloneNode(0x100, 0);
    std::vector<BYTE> tempStart(0x100, 0), tempEnd(0x100, 0);
    std::vector<BYTE> seg(0x200, 0);
    const float p0[3] = { 100.0f, 5.0f, 200.0f };
    const float p1[3] = { 120.0f, 5.0f, 200.0f };
    const float pSolo[3] = { 350.0f, 7.0f, 410.0f };
    memcpy(node0.data() + 4, p0, 12);
    memcpy(node1.data() + 4, p1, 12);
    memcpy(standaloneNode.data() + 4, pSolo, 12);

    *(BYTE**)(seg.data() + 0x20) = node0.data();
    *(BYTE**)(seg.data() + 0x28) = node1.data();
    *(int*)(seg.data() + 0x120) = 1;

    std::vector<BYTE*> segList = { seg.data() };
    std::vector<BYTE*> nodeList = { node0.data(), node1.data(), standaloneNode.data() };
    WriteMockVectorHeader(roadMgr.data() + 0x2B0, segList);
    WriteMockVectorHeader(roadMgr.data() + NET_NODES_OFFSET, nodeList);
    *(BYTE**)(world + 0xF840) = roadMgr.data();

    // 1. RoadSync_ReadDemolishHover reads manager+0x378 (MGR_UPG_NODE_OFFSET) even when hover globals are 0
    *(__int64*)(roadMgr.data() + NET_MGR_UPG_NODE_OFFSET) = (__int64)(uintptr_t)node0.data();
    *(__int64*)(roadMgr.data() + 0x380) = (__int64)(uintptr_t)seg.data();
    RoadSyncDemolishHover h = {};
    TEST_CHECK(RoadSync_ReadDemolishHover((__int64)(uintptr_t)roadMgr.data(), &h));
    TEST_CHECK(h.nodeKind == 1 && fabsf(h.node[0] - p0[0]) < 1e-4f && fabsf(h.node[2] - p0[2]) < 1e-4f);
    TEST_CHECK(h.edgeKind == 1 && h.edgePoints == 0);
    TEST_CHECK(fabsf(h.edgeA[0] - p0[0]) < 1e-4f && fabsf(h.edgeB[0] - p1[0]) < 1e-4f);

    // 2. RoadSync_ReadDemolishHover reads standalone degree-0 node from NET_NODES via kHoverNodeRvas
    *(__int64*)(roadMgr.data() + NET_MGR_UPG_NODE_OFFSET) = 0;
    *(__int64*)(roadMgr.data() + 0x380) = 0;
    *(__int64*)(g_mockExeBuffer + 0xA2E610) = (__int64)(uintptr_t)standaloneNode.data();
    TEST_CHECK(RoadSync_ReadDemolishHover((__int64)(uintptr_t)roadMgr.data(), &h));
    TEST_CHECK(h.nodeKind == 1 && fabsf(h.node[0] - pSolo[0]) < 1e-4f && fabsf(h.node[2] - pSolo[2]) < 1e-4f);
    *(__int64*)(g_mockExeBuffer + 0xA2E610) = 0;

    // Install replay mocks
    g_mockExeBuffer[0x238310] = 0xC3; // VEC_ASSIGN_RVA
    g_mockExeBuffer[0x568EF0] = 0xC3; // MANAGER_RESET_RVA
    g_mockExeBuffer[0x568DC0] = 0xC3; // queueDeleteMesh
    WriteAbsJmp12(g_mockExeBuffer + 0x5230E0, (void*)&MockV1814Fcaf0);
    WriteAbsJmp12(g_mockExeBuffer + 0x53F070, (void*)&MockV1814Commit);
    g_v1814Mock.tempStartNode = tempStart.data();
    g_v1814Mock.tempEndNode = tempEnd.data();

    // 3. Missing carried hover node (122517 #22) must abort cleanly without calling fcaf0/commit
    LsDemolishHoverMsg missingMsg = {};
    missingMsg.m.category = ROAD_SYNC_CATEGORY_ROAD;
    missingMsg.m.demolishType = 0x65;
    missingMsg.m.cursor[0] = 110.0f; missingMsg.m.cursor[1] = 5.0f; missingMsg.m.cursor[2] = 200.0f;
    missingMsg.hover.nodeKind = 1;
    missingMsg.hover.node[0] = 999.0f; missingMsg.hover.node[1] = 5.0f; missingMsg.hover.node[2] = 999.0f;
    TEST_CHECK(!RoadSync_ApplyCommandDemolishHover(missingMsg));
    TEST_CHECK(g_v1814Mock.fcaf0Calls == 0 && g_v1814Mock.commitCalls == 0);

    // 4. Stale real network node in MGR_START_NODE & stale MGR_UPG_OLD_TYPE >= 0 from prior upgrade:
    //    must NOT mutate real node0 coords, must set 0xA2E618=1/pos, must arm ArmHoverNodeDemolish even
    //    when fcaf0 leaves gate=1 with seg=0 && upgNode=0, and must pass MGR_UPG_OLD_TYPE == -1 to commit.
    *(BYTE**)(roadMgr.data() + 0x428) = node0.data();
    *(unsigned char*)(roadMgr.data() + 0x748) = 1;
    *(int*)(roadMgr.data() + 0x394) = 7; // stale upgrade type
    *(unsigned char*)(world + TOOL_DRAG_ACTIVE_OFFSET) = 0;

    g_v1814Mock.fcaf0Mode = 1; // gate=1, seg=0, upgNode=0
    LsDemolishHoverMsg nodeMsg = {};
    nodeMsg.m.category = ROAD_SYNC_CATEGORY_ROAD;
    nodeMsg.m.demolishType = 0x65;
    nodeMsg.m.cursor[0] = 111.0f; nodeMsg.m.cursor[1] = 5.0f; nodeMsg.m.cursor[2] = 201.0f;
    nodeMsg.hover.nodeKind = 1;
    memcpy(nodeMsg.hover.node, p0, 12);
    // Also attach reversed edge (p1 -> p0) to verify reversed hover edge lookup
    nodeMsg.hover.edgeKind = 1;
    memcpy(nodeMsg.hover.edgeA, p1, 12);
    memcpy(nodeMsg.hover.edgeB, p0, 12);
    nodeMsg.hover.edgePoints = 0;

    TEST_CHECK(RoadSync_ApplyCommandDemolishHover(nodeMsg));
    TEST_CHECK(g_v1814Mock.fcaf0Calls == 1 && g_v1814Mock.commitCalls == 1);
    TEST_CHECK(g_v1814Mock.lastFcaf0HoverFlag == 1);
    TEST_CHECK(fabsf(g_v1814Mock.lastFcaf0HoverPos[0] - p0[0]) < 1e-4f);
    TEST_CHECK(g_v1814Mock.lastFcaf0HoverEdge == (__int64)(uintptr_t)seg.data());
    TEST_CHECK(g_v1814Mock.lastFcaf0OldType == -1);
    TEST_CHECK(g_v1814Mock.lastCommitUpgNode == (__int64)(uintptr_t)node0.data());
    TEST_CHECK(g_v1814Mock.lastCommitOldType == -1);
    TEST_CHECK(g_v1814Mock.lastCommitGate == 1);
    // Real network node0 coordinates MUST remain untouched
    TEST_CHECK(fabsf(*(float*)(node0.data() + 4) - p0[0]) < 1e-4f);
    TEST_CHECK(fabsf(*(float*)(node0.data() + 12) - p0[2]) < 1e-4f);

    // 5. Hover edge fallback (nodeKind=0, edgeKind=1 reversed, 0-point segment, fcaf0 leaves gate=0)
    g_v1814Mock.fcaf0Calls = 0;
    g_v1814Mock.commitCalls = 0;
    g_v1814Mock.fcaf0Mode = 0;
    LsDemolishHoverMsg edgeMsg = {};
    edgeMsg.m.category = ROAD_SYNC_CATEGORY_ROAD;
    edgeMsg.m.demolishType = 0x65;
    edgeMsg.m.cursor[0] = 110.0f; edgeMsg.m.cursor[1] = 5.0f; edgeMsg.m.cursor[2] = 200.0f;
    edgeMsg.hover.edgeKind = 1;
    memcpy(edgeMsg.hover.edgeA, p1, 12);
    memcpy(edgeMsg.hover.edgeB, p0, 12);
    edgeMsg.hover.edgePoints = 0;
    TEST_CHECK(RoadSync_ApplyCommandDemolishHover(edgeMsg));
    TEST_CHECK(g_v1814Mock.commitCalls == 1);
    TEST_CHECK(g_v1814Mock.lastCommitUpgSeg == (__int64)(uintptr_t)seg.data());
    TEST_CHECK(g_v1814Mock.lastCommitRangeStart == -1 && g_v1814Mock.lastCommitRangeEnd == 0);
    TEST_CHECK(g_v1814Mock.lastCommitOldType == -1);

    *(BYTE**)(world + 0xF840) = nullptr;
    return true;
}

static bool SubTest_V1814_DragCancelAndUpgradeStateIsolation()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);
    g_v1814Mock = {};
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> roadMgr(0x1000, 0);
    std::vector<BYTE> node0(0x100, 0), node1(0x100, 0), tempStart(0x100, 0), tempEnd(0x100, 0);
    std::vector<BYTE> seg(0x200, 0);
    const float p0[3] = { 50.0f, 3.0f, 60.0f };
    const float p1[3] = { 90.0f, 3.0f, 60.0f };
    memcpy(node0.data() + 4, p0, 12);
    memcpy(node1.data() + 4, p1, 12);
    *(BYTE**)(seg.data() + 0x20) = node0.data();
    *(BYTE**)(seg.data() + 0x28) = node1.data();
    *(int*)(seg.data() + 0x120) = 1;
    std::vector<BYTE*> segList = { seg.data() };
    std::vector<BYTE*> nodeList = { node0.data(), node1.data() };
    WriteMockVectorHeader(roadMgr.data() + 0x2B0, segList);
    WriteMockVectorHeader(roadMgr.data() + NET_NODES_OFFSET, nodeList);
    *(BYTE**)(world + 0xF840) = roadMgr.data();

    g_mockExeBuffer[0x238310] = 0xC3;
    g_mockExeBuffer[0x568EF0] = 0xC3;
    g_mockExeBuffer[0x568DC0] = 0xC3;
    WriteAbsJmp12(g_mockExeBuffer + 0x522630, (void*)&MockV1814Fc040);
    WriteAbsJmp12(g_mockExeBuffer + 0x5230E0, (void*)&MockV1814Fcaf0);
    WriteAbsJmp12(g_mockExeBuffer + 0x53F070, (void*)&MockV1814Commit);
    g_v1814Mock.tempStartNode = tempStart.data();
    g_v1814Mock.tempEndNode = tempEnd.data();

    // 1. RoadSync_CancelLocalDrag clears drag scratch (0xD350..0xD367, SNAP_*, CONTINUING_Y) & manager upg/snap fields
    *(unsigned char*)(world + TOOL_DRAG_ACTIVE_OFFSET) = 1;
    *(long long*)(world + 0xF778) = 0x12345678ll;
    *(unsigned char*)(world + 0xF6F8) = 1;
    *(unsigned char*)(world + 0xF708) = 1;
    *(float*)(world + 0xFC0) = 4.5f;
    *(float*)(world + 0xD350) = 77.0f;
    *(int*)(world + 0xD364) = 99;
    *(unsigned char*)(roadMgr.data() + 0x312) = 1;
    *(__int64*)(roadMgr.data() + NET_MGR_UPG_NODE_OFFSET) = (__int64)(uintptr_t)node0.data();
    *(int*)(roadMgr.data() + 0x388) = 3;
    *(int*)(roadMgr.data() + 0x38C) = 8;
    *(int*)(roadMgr.data() + 0x394) = 4;
    *(int*)(roadMgr.data() + 0x398) = 2;
    *(int*)(roadMgr.data() + 0x39C) = 1;
    *(float*)(roadMgr.data() + 0x74C) = 12.0f;
    *(float*)(roadMgr.data() + 0x758) = 34.0f;

    RoadSync_CancelLocalDrag();
    TEST_CHECK(*(unsigned char*)(world + TOOL_DRAG_ACTIVE_OFFSET) == 0);
    TEST_CHECK(*(long long*)(world + 0xF778) == 0);
    TEST_CHECK(*(unsigned char*)(world + 0xF6F8) == 0 && *(unsigned char*)(world + 0xF708) == 0);
    TEST_CHECK(fabsf(*(float*)(world + 0xFC0)) < 1e-6f);
    TEST_CHECK(fabsf(*(float*)(world + 0xD350)) < 1e-6f && *(int*)(world + 0xD364) == 0);
    TEST_CHECK(*(unsigned char*)(roadMgr.data() + 0x312) == 0);
    TEST_CHECK(*(__int64*)(roadMgr.data() + NET_MGR_UPG_NODE_OFFSET) == 0);
    TEST_CHECK(*(int*)(roadMgr.data() + 0x388) == -1 && *(int*)(roadMgr.data() + 0x38C) == -1);
    TEST_CHECK(*(int*)(roadMgr.data() + 0x394) == -1 && *(int*)(roadMgr.data() + 0x398) == 0);
    TEST_CHECK(*(int*)(roadMgr.data() + 0x39C) == -1);
    TEST_CHECK(fabsf(*(float*)(roadMgr.data() + 0x74C)) < 1e-6f && fabsf(*(float*)(roadMgr.data() + 0x758)) < 1e-6f);

    // 2. RestoreManagerDragState cancels local drag instead of restoring a deleted/dangling attached node
    *(unsigned char*)(world + TOOL_DRAG_ACTIVE_OFFSET) = 1;
    *(BYTE**)(roadMgr.data() + 0x428) = node0.data();
    *(unsigned char*)(roadMgr.data() + 0x748) = 1;
    *(long long*)(world + 0xF778) = 0x5555ll;
    g_v1814Mock.fcaf0Mode = 2;
    g_v1814Mock.removeNodeVecOnCommit = &nodeList; // simulate demolish deleting node0 from NET_NODES
    RoadSyncDemolishMsg demMsg = {};
    demMsg.category = ROAD_SYNC_CATEGORY_ROAD;
    demMsg.demolishType = 0x65;
    demMsg.cursor[0] = 50.0f; demMsg.cursor[1] = 3.0f; demMsg.cursor[2] = 60.0f;
    TEST_CHECK(RoadSync_ApplyCommandDemolish(demMsg));
    TEST_CHECK(*(unsigned char*)(world + TOOL_DRAG_ACTIVE_OFFSET) == 0);
    TEST_CHECK(*(__int64*)(roadMgr.data() + 0x428) == 0);
    TEST_CHECK(*(long long*)(world + 0xF778) == 0);
    g_v1814Mock.removeNodeVecOnCommit = nullptr;

    // Restore nodeList and verify live anchor drag IS preserved across replay
    nodeList = { node0.data(), node1.data() };
    WriteMockVectorHeader(roadMgr.data() + NET_NODES_OFFSET, nodeList);
    *(unsigned char*)(world + TOOL_DRAG_ACTIVE_OFFSET) = 1;
    *(BYTE**)(roadMgr.data() + 0x428) = node0.data();
    *(unsigned char*)(roadMgr.data() + 0x748) = 1;
    TEST_CHECK(RoadSync_ApplyCommandDemolish(demMsg));
    TEST_CHECK(*(unsigned char*)(world + TOOL_DRAG_ACTIVE_OFFSET) == 1);
    TEST_CHECK(*(BYTE**)(roadMgr.data() + 0x428) == node0.data());
    *(unsigned char*)(world + TOOL_DRAG_ACTIVE_OFFSET) = 0;

    // 3. ApplyUpgrade resets stale drag/upg/input state even when TOOL_DRAG_ACTIVE == 0
    g_v1814Mock.commitCalls = 0;
    *(BYTE**)(roadMgr.data() + 0x430) = node1.data(); // stale attached end node
    *(__int64*)(roadMgr.data() + NET_MGR_UPG_NODE_OFFSET) = (__int64)(uintptr_t)node0.data();
    *(unsigned char*)(roadMgr.data() + 0x749) = 1;
    *(__int64*)(roadMgr.data() + 0x740) = (__int64)(uintptr_t)node1.data();
    g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x20] = 0x7F;
    *(float*)(world + WORLD_MOUSE_RAY_OFFSET) = -123.0f;
    *(float*)(g_mockExeBuffer + CAMERA_EYE_RVA) = -456.0f;
    *(float*)(world + CURSOR_X_OFFSET) = 11.0f;

    RoadSyncUpgradeMsg upg = {};
    upg.category = ROAD_SYNC_CATEGORY_ROAD;
    upg.newType = 2;
    upg.pieceCount = 1;
    memcpy(upg.pieces[0].segStart, p0, 12);
    memcpy(upg.pieces[0].segEnd, p1, 12);
    upg.pieces[0].segPointCount = 0;
    upg.pieces[0].rangeStart = -1;
    upg.pieces[0].rangeEnd = 0;
    upg.pieces[0].oldType = 1;
    TEST_CHECK(RoadSync_ApplyCommandUpgrade(upg));
    TEST_CHECK(g_v1814Mock.commitCalls == 1);
    TEST_CHECK(g_v1814Mock.lastCommitUpgNode == 0);
    TEST_CHECK(g_v1814Mock.lastCommitEndAttached == 0 && g_v1814Mock.lastCommitField740 == 0);
    TEST_CHECK(g_v1814Mock.lastCommitKeyByte == 0);
    TEST_CHECK(fabsf(g_v1814Mock.lastCommitMouseRay[0] - p1[0]) < 1e-4f);
    TEST_CHECK(fabsf(g_v1814Mock.lastCommitCameraEye[0] - p1[0]) < 1e-4f);
    // Input/cursor restored and manager arming state reset after upgrade
    TEST_CHECK(g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x20] == 0x7F);
    TEST_CHECK(fabsf(*(float*)(world + WORLD_MOUSE_RAY_OFFSET) - (-123.0f)) < 1e-4f);
    TEST_CHECK(fabsf(*(float*)(g_mockExeBuffer + CAMERA_EYE_RVA) - (-456.0f)) < 1e-4f);
    TEST_CHECK(fabsf(*(float*)(world + CURSOR_X_OFFSET) - 11.0f) < 1e-4f);
    TEST_CHECK(*(unsigned char*)(roadMgr.data() + 0x390) == 0);
    TEST_CHECK(*(__int64*)(roadMgr.data() + 0x380) == 0);
    TEST_CHECK(*(__int64*)(roadMgr.data() + NET_MGR_UPG_NODE_OFFSET) == 0);

    *(BYTE**)(world + 0xF840) = nullptr;
    return true;
}

static bool SubTest_V1814_GroupToolMode12ViewListAndModalBlock()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);
    ViewListScope_Bind(&g_mockHost);
    Commands_SetSession(COMMANDS_OFF);
    g_v1814Mock = {};
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // Mock renderer lock + allocators so ViewListScope_Begin populates +0xAA0..+0xAA8 from +0x2B0..+0x2B8
    std::vector<BYTE> mockRenderer(0x200, 0);
    CRITICAL_SECTION* cs = (CRITICAL_SECTION*)(mockRenderer.data() + 0x80);
    InitializeCriticalSection(cs);
    *(BYTE**)(g_mockExeBuffer + 0x9E03A0) = mockRenderer.data();
    WriteAbsJmp12(g_mockExeBuffer + 0x1A20, (void*)&MockV1814GameAlloc);
    WriteAbsJmp12(g_mockExeBuffer + 0x1A90, (void*)&MockV1814GameRelease);
    WriteAbsJmp12(g_mockExeBuffer + 0x22F270, (void*)&MockV1814ShiftCancel);

    std::vector<BYTE> roadMgr(0x1000, 0);
    std::vector<BYTE> node0(0x100, 0), node1(0x100, 0);
    std::vector<BYTE> plannedSeg(0x200, 0);
    const float p0[3] = { 300.0f, 10.0f, 400.0f };
    const float p1[3] = { 320.0f, 10.0f, 400.0f };
    memcpy(node0.data() + 4, p0, 12);
    memcpy(node1.data() + 4, p1, 12);
    *(BYTE**)(plannedSeg.data() + 0x20) = node0.data();
    *(BYTE**)(plannedSeg.data() + 0x28) = node1.data();
    *(unsigned char*)(plannedSeg.data() + 0x140) = 1; // EDGE_PLANNED_OFFSET

    std::vector<BYTE*> segList = { plannedSeg.data() };
    WriteMockVectorHeader(roadMgr.data() + 0x2B0, segList);
    // Leave +0xAA0..+0xAA8 empty (Host camera looking elsewhere!)
    *(BYTE**)(world + 0xF840) = roadMgr.data();
    *(int*)(world + 0x140EC) = 1;
    *(BYTE**)(world + 0x140F0) = roadMgr.data();

    // Seed modal blockers and held key
    *(int32_t*)(world + 0xBEA8) = 7;
    *(unsigned char*)(world + 0xBEAC) = 1;
    g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x2A] = 0x55;
    g_v1814Mock.mode12TargetMgr = roadMgr.data();

    // 1. Local ShiftCancelTool must NOT submit a command when world+0xBEA8/0xBEAC are non-zero
    Commands_SetSession(COMMANDS_HOST);
    g_mockExeBuffer[0xA9EF51] = 1;
    RoadSync_ShiftCancelTool((__int64)(uintptr_t)world);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    g_mockExeBuffer[0xA9EF51] = 0;
    Commands_SetSession(COMMANDS_OFF);

    // 2. ApplyCommandGroupTool mode 12 must populate +0xAA0 via ViewListScope, clear 0xBEA8/0xBEAC and keys,
    //    cancel the off-camera planned piece, and restore all state cleanly.
    g_v1814Mock.shiftCancelCalls = 0;
    RoadSyncGroupToolMsg m = {};
    m.category = ROAD_SYNC_GROUP_TOOL_CATEGORY;
    m.mode = 12;
    m.cursor[0] = 310.0f; m.cursor[1] = 10.0f; m.cursor[2] = 400.0f;
    m.box[0] = 0.0f; m.box[1] = -1.0f; m.box[2] = 0.0f;    // mouseRay
    m.box[3] = 310.0f; m.box[4] = 80.0f; m.box[5] = 400.0f; // cameraEye
    strncpy_s(m.toolName, sizeof(m.toolName), "road_asphalt", _TRUNCATE);

    TEST_CHECK(RoadSync_ApplyCommandGroupTool(m));
    TEST_CHECK(g_v1814Mock.shiftCancelCalls == 1);
    TEST_CHECK(g_v1814Mock.mode12SeenModalI32 == 0 && g_v1814Mock.mode12SeenModalU8 == 0);
    TEST_CHECK(g_v1814Mock.mode12SeenHeldKey == 0 && g_v1814Mock.mode12SeenPress == 1);
    TEST_CHECK(fabsf(g_v1814Mock.mode12SeenRay[1] - (-1.0f)) < 1e-4f);
    TEST_CHECK(fabsf(g_v1814Mock.mode12SeenEye[0] - 310.0f) < 1e-4f);
    TEST_CHECK(g_v1814Mock.mode12SeenViewListCount == 1);
    TEST_CHECK(g_v1814Mock.mode12SeenViewListFirst == plannedSeg.data());
    TEST_CHECK(*(unsigned char*)(plannedSeg.data() + 0x140) == 0); // planned piece cancelled!
    // Restored after replay
    TEST_CHECK(*(int32_t*)(world + 0xBEA8) == 7);
    TEST_CHECK(*(unsigned char*)(world + 0xBEAC) == 1);
    TEST_CHECK(g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x2A] == 0x55);
    TEST_CHECK(*(BYTE**)(roadMgr.data() + 0xAA0) == nullptr && *(BYTE**)(roadMgr.data() + 0xAA8) == nullptr);

    *(BYTE**)(world + 0xF840) = nullptr;
    *(int*)(world + 0x140EC) = 0;
    *(BYTE**)(g_mockExeBuffer + 0x9E03A0) = nullptr;
    DeleteCriticalSection(cs);
    return true;
}

namespace {

struct V1835GroupAndLevelMockState {
    int origGroupCalls = 0;
    int lastGroupMode = -1;
    unsigned char seenRealisticInCall = 0xFFu;
    unsigned char seenFreeLandscapeInCall = 0xFFu;
    unsigned char freeLandscapeOutOfBounds = 0u;
    int freeBoundsCalls = 0;

    int maskOpenCalls = 0;
    int maskCloseCalls = 0;
    void* lastMaskTerrain = nullptr;
    int recomputeCalls = 0;
    std::vector<__int64> recomputedSites;
    __int64* dynamicQueueEndSlot = nullptr;
    __int64 dynamicShrinkToCount = -1;
    __int64* dynamicQueueFirst = nullptr;

    __int64 seenHoverNodeInFcaf0 = -1;
    __int64 seenEndNodeInCommit = 0;
    __int64 seenSnap740InCommit = 0;
    unsigned char seenEndAttachedInCommit = 0xFFu;
    bool throwInCommit = false;
};

static V1835GroupAndLevelMockState g_v1835Mock;

static __int64 MockV1835OrigGroupTool(__int64 world, int mode)
{
    ++g_v1835Mock.origGroupCalls;
    g_v1835Mock.lastGroupMode = mode;
    const BYTE* w = reinterpret_cast<const BYTE*>(world);
    g_v1835Mock.seenRealisticInCall = w[WORLD_REALISTIC_MODE_OFFSET];
    g_v1835Mock.seenFreeLandscapeInCall = w[WORLD_FREE_LANDSCAPE_OFFSET];
    return 1;
}

static unsigned char MockV1835FreeLandscapeBoundsCheck(__int64, const float*)
{
    ++g_v1835Mock.freeBoundsCalls;
    return g_v1835Mock.freeLandscapeOutOfBounds;
}

static void __fastcall MockV1835TerrainMaskOpen(void* terrain)
{
    ++g_v1835Mock.maskOpenCalls;
    g_v1835Mock.lastMaskTerrain = terrain;
}

static void __fastcall MockV1835TerrainMaskClose(void* terrain)
{
    ++g_v1835Mock.maskCloseCalls;
    g_v1835Mock.lastMaskTerrain = terrain;
}

static void MockV1835RecomputeLevelling(__int64, __int64 site, __int64, unsigned char, unsigned char)
{
    ++g_v1835Mock.recomputeCalls;
    g_v1835Mock.recomputedSites.push_back(site);
    // On first call, dynamically shrink queue end to prove per-iteration (qLast - qFirst) >> 3 recomputation!
    if (g_v1835Mock.recomputeCalls == 1 &&
        g_v1835Mock.dynamicQueueEndSlot != nullptr &&
        g_v1835Mock.dynamicQueueFirst != nullptr &&
        g_v1835Mock.dynamicShrinkToCount >= 0) {
        *g_v1835Mock.dynamicQueueEndSlot = reinterpret_cast<__int64>(
            g_v1835Mock.dynamicQueueFirst + g_v1835Mock.dynamicShrinkToCount);
    }
}

static void* g_capturedHookedGroupTool = nullptr;
static int MockCaptureGroupToolInlineHook(void*, void* detour, void** origOut, const unsigned char*, size_t, const char*)
{
    g_capturedHookedGroupTool = detour;
    if (origOut) *origOut = reinterpret_cast<void*>(&MockV1835OrigGroupTool);
    return 1;
}

static RoadSyncPoint g_v1835RouteScratch[16];
static __int64* MockV1835VecAssign(__int64* dst, const void* srcHdr)
{
    if (!dst) return dst;
    struct Hdr { const RoadSyncPoint* b; const RoadSyncPoint* e; const RoadSyncPoint* c; };
    const Hdr* h = static_cast<const Hdr*>(srcHdr);
    size_t n = (h && h->b && h->e && h->e >= h->b) ? static_cast<size_t>(h->e - h->b) : 0u;
    if (n > 16u) n = 16u;
    if (n > 0u) memcpy(g_v1835RouteScratch, h->b, n * sizeof(RoadSyncPoint));
    dst[0] = reinterpret_cast<__int64>(g_v1835RouteScratch);
    dst[1] = reinterpret_cast<__int64>(g_v1835RouteScratch + n);
    dst[2] = reinterpret_cast<__int64>(g_v1835RouteScratch + 16u);
    return dst;
}

static void MockV1835MgrReset(__int64 mgr, __int64)
{
    if (!mgr) return;
    *reinterpret_cast<__int64*>(mgr + 0x410) = reinterpret_cast<__int64>(g_v1835RouteScratch);
    *reinterpret_cast<__int64*>(mgr + 0x418) = reinterpret_cast<__int64>(g_v1835RouteScratch);
    *reinterpret_cast<__int64*>(mgr + 0x420) = reinterpret_cast<__int64>(g_v1835RouteScratch + 16u);
}

static void MockV1835Fcaf0(__int64, float*, int, unsigned int, __int64, __int64, __int64, __int64, __int64, __int64)
{
    g_v1835Mock.seenHoverNodeInFcaf0 = *reinterpret_cast<const long long*>(g_mockExeBuffer + 0xA2E610u);
}

static void MockV1835Commit(__int64 mgr, int, int, int, int, int, int)
{
    g_v1835Mock.seenEndNodeInCommit = *reinterpret_cast<const __int64*>(mgr + 0x430);
    g_v1835Mock.seenSnap740InCommit = *reinterpret_cast<const __int64*>(mgr + 0x740);
    g_v1835Mock.seenEndAttachedInCommit = *reinterpret_cast<const unsigned char*>(mgr + 0x749);
    if (g_v1835Mock.throwInCommit) {
        RaiseException(0xC0000005u, 0, 0, nullptr);
    }
}

static void MockV1835PowerLowWrapper(__int64 thisPtr, int typeId, unsigned int variant)
{
    if (g_mockExeBuffer[0xA9EF50u] == 0u && g_mockExeBuffer[0xA9EF51u] == 0u) {
        const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(ROAD_SYNC_CATEGORY_POWER_LOW);
        const __int64 mgr = info ? *reinterpret_cast<const __int64*>(thisPtr + info->managerOffset) : 0;
        MockV1835Commit(mgr, typeId, static_cast<int>(variant), 0, 0, 0, 0);
    }
}

static __int64 MockV1835AllocDragNode()
{
    static BYTE s_dragNodes[16][0x100] = {};
    static int s_idx = 0;
    const int slot = (s_idx++) & 15;
    memset(s_dragNodes[slot], 0, sizeof(s_dragNodes[slot]));
    return reinterpret_cast<__int64>(s_dragNodes[slot]);
}

} // namespace

static bool SubTest_V1835_GroupToolPowerLowAndLevellingDrain()
{
    const bool prevSessionRunning = Determinism_SessionRunning();
    struct V1835CleanupGuard {
        bool prevRunning;
        ~V1835CleanupGuard() {
            g_v1835Mock.throwInCommit = false;
            Commands_SetSession(COMMANDS_OFF);
            (void)Commands_TakeLocal();
            RoadSync_SetDragNodeAllocatorForTest(nullptr);
            RoadSync_Bind(&g_mockHost);
            BuildSync_Bind(&g_mockHost);
            Determinism_SetSessionRunningForTest(prevRunning);
            Determinism_SetActiveForTest(false);
            SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
            ResetMockWorldMemory();
        }
    } cleanup{ prevSessionRunning };

    ResetMockWorldMemory();
    g_v1835Mock = {};
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // --- 1. M-A5: BuildSync_DrainPendingLevellingQueue (0x13AF20 + MaskTextureOpen/Close + per-iter qCount) ---
    std::vector<BYTE> mockEngine(0x1200u, 0u);
    std::vector<BYTE> mockTerrain(0x400u, 0u);
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + ENGINE_RVA) = mockEngine.data();
    *reinterpret_cast<BYTE**>(mockEngine.data() + ENGINE_TERRAIN_OFFSET) = mockTerrain.data();
    *reinterpret_cast<void**>(g_mockExeBuffer + IMPORT_TERRAIN_MASK_OPEN_RVA) = reinterpret_cast<void*>(&MockV1835TerrainMaskOpen);
    *reinterpret_cast<void**>(g_mockExeBuffer + IMPORT_TERRAIN_MASK_CLOSE_RVA) = reinterpret_cast<void*>(&MockV1835TerrainMaskClose);
    WriteAbsJmp12(g_mockExeBuffer + RECOMPUTE_LEVELLING_RVA, reinterpret_cast<void*>(&MockV1835RecomputeLevelling));

    std::vector<BYTE> conSiteA(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> nonConBld(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> conSiteC(BUILDING_STRUCT_BYTES, 0u);
    __int64 conVec[2] = {
        reinterpret_cast<__int64>(conSiteA.data()),
        reinterpret_cast<__int64>(conSiteC.data()),
    };
    *reinterpret_cast<__int64**>(world + WORLD_CONSTRUCTIONS_OFFSET) = conVec;
    *reinterpret_cast<__int64**>(world + WORLD_CONSTRUCTIONS_OFFSET + 8u) = conVec + 2;

    __int64 levelQueue[3] = {
        reinterpret_cast<__int64>(conSiteA.data()),
        reinterpret_cast<__int64>(nonConBld.data()),
        reinterpret_cast<__int64>(conSiteC.data()),
    };
    *reinterpret_cast<__int64**>(world + WORLD_LEVELLING_QUEUE_BEGIN_OFF) = levelQueue;
    *reinterpret_cast<__int64**>(world + WORLD_LEVELLING_QUEUE_END_OFF) = levelQueue + 3;
    // When conSiteA runs, shrink queue end from 3 -> 2 so conSiteC at [2] must NOT be read (per-iter qCount!)
    g_v1835Mock.dynamicQueueFirst = levelQueue;
    g_v1835Mock.dynamicQueueEndSlot = reinterpret_cast<__int64*>(world + WORLD_LEVELLING_QUEUE_END_OFF);
    g_v1835Mock.dynamicShrinkToCount = 2;

    BuildSync_Bind(&g_mockHost);
    BuildSync_DrainPendingLevellingQueue(reinterpret_cast<__int64>(world));
    TEST_CHECK(g_v1835Mock.maskOpenCalls == 1 && g_v1835Mock.maskCloseCalls == 1);
    TEST_CHECK(g_v1835Mock.lastMaskTerrain == mockTerrain.data());
    TEST_CHECK(g_v1835Mock.recomputeCalls == 1 && g_v1835Mock.recomputedSites.size() == 1u);
    TEST_CHECK(g_v1835Mock.recomputedSites[0] == reinterpret_cast<__int64>(conSiteA.data()));
    // Queue reset to empty (qLast == qFirst)
    TEST_CHECK(*reinterpret_cast<__int64**>(world + WORLD_LEVELLING_QUEUE_END_OFF) ==
               *reinterpret_cast<__int64**>(world + WORLD_LEVELLING_QUEUE_BEGIN_OFF));

    // --- 2. M-A4a: HookedGroupTool / CheckGroupToolCommit realistic & 0x434DC0 free-landscape bounds + CallGroupTool ---
    WriteAbsJmp12(g_mockExeBuffer + FREE_LANDSCAPE_BOUNDS_CHECK_RVA,
                  reinterpret_cast<void*>(&MockV1835FreeLandscapeBoundsCheck));
    TsmHost captureHost = g_mockHost;
    captureHost.installInlineHook = &MockCaptureGroupToolInlineHook;
    g_capturedHookedGroupTool = nullptr;
    RoadSync_Bind(&captureHost);
    TEST_CHECK(RoadSync_InstallGroupToolHook() && g_capturedHookedGroupTool != nullptr);
    typedef __int64 (*GroupToolEntryFn)(__int64, int);
    const auto hookedGroupTool = reinterpret_cast<GroupToolEntryFn>(g_capturedHookedGroupTool);

    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");
    Determinism_SetActiveForTest(true);
    Determinism_SetSessionRunningForTest(false);
    Commands_SetSession(COMMANDS_HOST);
    TEST_CHECK(Commands_TakeLocal());

    auto primeGroupDragRelease = [&]() {
        const float box[6] = { -120.0f, 10.0f, -80.0f, -60.0f, 10.0f, -20.0f };
        const float cur[3] = { -90.0f, 10.0f, -50.0f };
        memcpy(world + 0x14014u, box, sizeof(box));
        memcpy(world + 0xF9Cu, cur, sizeof(cur));
        world[0x140EBu] = 1u; // drag = 1
        g_mockExeBuffer[0xA9EF50u] = 0u; // down = 0 (button released -> commit frame!)
    };

    // Realistic mode (world[0x1450A]=1) blocks mode=0 (auto-build) commit, allows mode=2 (CO assign)
    world[WORLD_REALISTIC_MODE_OFFSET] = 1u;
    world[WORLD_FREE_LANDSCAPE_OFFSET] = 0u;
    primeGroupDragRelease();
    (void)hookedGroupTool(reinterpret_cast<__int64>(world), 0);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    // Free-landscape out-of-bounds (world[0x10C0]=1 & 0x434DC0 -> 1) blocks mode=2 commit
    world[WORLD_REALISTIC_MODE_OFFSET] = 0u;
    world[WORLD_FREE_LANDSCAPE_OFFSET] = 1u;
    g_v1835Mock.freeLandscapeOutOfBounds = 1u;
    primeGroupDragRelease();
    (void)hookedGroupTool(reinterpret_cast<__int64>(world), 2);
    TEST_CHECK(g_v1835Mock.freeBoundsCalls >= 1 && !Commands_Due(Commands_ApplyEpoch()));

    // Free-landscape in-bounds (0x434DC0 -> 0) submits LS_CMD_GROUP_TOOL and clears drag!
    g_v1835Mock.freeLandscapeOutOfBounds = 0u;
    primeGroupDragRelease();
    (void)hookedGroupTool(reinterpret_cast<__int64>(world), 2);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()) && world[0x140EBu] == 0u);
    Commands_SetSession(COMMANDS_OFF);

    // CallGroupTool(mode=0) temporarily zeroes WORLD_REALISTIC_MODE_OFFSET & WORLD_FREE_LANDSCAPE_OFFSET,
    // restores them afterward, and drains WORLD+0x11CF0 levelling queue when Determinism_IsActive()!
    world[WORLD_REALISTIC_MODE_OFFSET] = 1u;
    world[WORLD_FREE_LANDSCAPE_OFFSET] = 1u;
    g_v1835Mock.recomputeCalls = 0;
    g_v1835Mock.dynamicShrinkToCount = -1;
    *reinterpret_cast<__int64**>(world + WORLD_LEVELLING_QUEUE_BEGIN_OFF) = levelQueue;
    *reinterpret_cast<__int64**>(world + WORLD_LEVELLING_QUEUE_END_OFF) = levelQueue + 1;
    RoadSyncGroupToolMsg grp0 = {};
    grp0.category = ROAD_SYNC_GROUP_TOOL_CATEGORY;
    grp0.mode = 0;
    TEST_CHECK(RoadSync_ApplyCommandGroupTool(grp0));
    TEST_CHECK(g_v1835Mock.seenRealisticInCall == 0u && g_v1835Mock.seenFreeLandscapeInCall == 0u);
    TEST_CHECK(world[WORLD_REALISTIC_MODE_OFFSET] == 1u && world[WORLD_FREE_LANDSCAPE_OFFSET] == 1u);
    TEST_CHECK(g_v1835Mock.recomputeCalls == 1);

    // --- 3. M-A4b: POWER_LOW typeId=20 (snapFlags & 0x02) endHoverNode gating, port node (+0xA10 stride 0x60),
    //               non-overwrite of MGR_END_NODE_OFFSET (+0x430), and SEH restore of MGR_TYPE/VARIANT/5C4 ---
    RoadSync_Bind(&g_mockHost);
    RoadSync_SetDragNodeAllocatorForTest(&MockV1835AllocDragNode);
    WriteAbsJmp12(g_mockExeBuffer + 0x3D9F30u, reinterpret_cast<void*>(&MockV1835PowerLowWrapper));
    g_mockExeBuffer[0x522630u] = 0xC3u; // FC040_RVA
    g_mockExeBuffer[0x568DC0u] = 0xC3u; // queueDeleteMesh
    WriteAbsJmp12(g_mockExeBuffer + 0x5230E0u, reinterpret_cast<void*>(&MockV1835Fcaf0));
    WriteAbsJmp12(g_mockExeBuffer + 0x53F070u, reinterpret_cast<void*>(&MockV1835Commit));
    WriteAbsJmp12(g_mockExeBuffer + 0x238310u, reinterpret_cast<void*>(&MockV1835VecAssign));
    WriteAbsJmp12(g_mockExeBuffer + 0x568EF0u, reinterpret_cast<void*>(&MockV1835MgrReset));

    const RoadSyncCategoryInfo* pwrLowInfo = RoadSync_GetCategoryInfo(ROAD_SYNC_CATEGORY_POWER_LOW);
    TEST_CHECK(pwrLowInfo != nullptr);
    std::vector<BYTE> pwrMgr(0x1000u, 0u);
    *reinterpret_cast<BYTE**>(world + pwrLowInfo->managerOffset) = pwrMgr.data();
    *reinterpret_cast<int*>(pwrMgr.data() + 0x528u) = 77; // saved MGR_TYPE_OFFSET
    *reinterpret_cast<int*>(pwrMgr.data() + 0x52Cu) = 3;  // saved MGR_VARIANT_OFFSET
    *reinterpret_cast<int*>(pwrMgr.data() + 0x5C4u) = 9;  // saved MGR_FLAG_5C4_OFFSET

    std::vector<BYTE> overheadEndNode(0x100u, 0u);
    std::vector<BYTE> portEndNode(0x100u, 0u);
    const float overheadPos[3] = { 240.0f, 28.0f, 360.0f };
    const float underEndPos[3] = { 240.0f, 10.0f, 360.0f };
    const float portNodePos[3] = { 280.0f, 10.0f, 360.0f };
    memcpy(overheadEndNode.data() + 4u, overheadPos, 12u);
    memcpy(portEndNode.data() + 4u, portNodePos, 12u);
    std::vector<BYTE*> netNodes = { overheadEndNode.data(), portEndNode.data() };
    WriteMockVectorHeader(pwrMgr.data() + NET_NODES_OFFSET, netNodes);

    std::vector<BYTE> subBld(BUILDING_STRUCT_BYTES, 0u);
    InitMockSoftSyncBuildingIdentity(subBld.data(), 15, 14, 280.0f, 360.0f);
    std::vector<BYTE> portSlots(2u * 0x60u, 0u);
    *reinterpret_cast<__int64*>(portSlots.data() + 1u * 0x60u + 0x30u) = reinterpret_cast<__int64>(portEndNode.data());
    *reinterpret_cast<BYTE**>(subBld.data() + 0xA10u) = portSlots.data();
    *reinterpret_cast<BYTE**>(subBld.data() + 0xA18u) = portSlots.data() + portSlots.size();
    std::vector<BYTE*> worldBlds = { subBld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, worldBlds);

    // Case A: Underground typeId=20 with snapFlags==0 directly beneath overheadEndNode (same X/Z, different Y)
    // -> endHoverNode MUST stay 0 (NOT snapping to overhead pole!)
    auto pwrMsg = std::make_unique<RoadSyncMsg>();
    pwrMsg->seg.category = ROAD_SYNC_CATEGORY_POWER_LOW;
    pwrMsg->seg.typeId = 20;
    pwrMsg->seg.variant = 0;
    pwrMsg->seg.snapFlags = 0u;
    pwrMsg->seg.startNode[0] = 200.0f; pwrMsg->seg.startNode[1] = 10.0f; pwrMsg->seg.startNode[2] = 360.0f;
    memcpy(pwrMsg->seg.endNode, underEndPos, 12u);
    RoadSync_ApplyCommandSegment(*pwrMsg);
    TEST_CHECK(g_v1835Mock.seenHoverNodeInFcaf0 == 0);
    TEST_CHECK(g_v1835Mock.seenSnap740InCommit == 0 && g_v1835Mock.seenEndAttachedInCommit == 0u);
    TEST_CHECK(g_v1835Mock.seenEndNodeInCommit != 0 &&
               g_v1835Mock.seenEndNodeInCommit != reinterpret_cast<__int64>(overheadEndNode.data()));

    // Case B: snapFlags = 0x02 with endPort (portIndex=1) -> resolves portEndNode into +0x740 without overwriting +0x430!
    pwrMsg->seg.snapFlags = 0x02u;
    pwrMsg->seg.endPort.valid = 1;
    pwrMsg->seg.endPort.portIndex = 1;
    pwrMsg->seg.endPort.bldPos[0] = 280.0f;
    pwrMsg->seg.endPort.bldPos[1] = 10.0f;
    pwrMsg->seg.endPort.bldPos[2] = 360.0f;
    memcpy(pwrMsg->seg.endNode, portNodePos, 12u);
    RoadSync_ApplyCommandSegment(*pwrMsg);
    TEST_CHECK(g_v1835Mock.seenSnap740InCommit == reinterpret_cast<__int64>(portEndNode.data()));
    TEST_CHECK(g_v1835Mock.seenEndAttachedInCommit == 1u);
    TEST_CHECK(g_v1835Mock.seenEndNodeInCommit != 0 &&
               g_v1835Mock.seenEndNodeInCommit != reinterpret_cast<__int64>(portEndNode.data()));

    // Case C: SEH exception in COMMIT still restores MGR_TYPE (77), MGR_VARIANT (3), MGR_FLAG_5C4 (9)
    g_v1835Mock.throwInCommit = true;
    RoadSync_ApplyCommandSegment(*pwrMsg);
    g_v1835Mock.throwInCommit = false;
    TEST_CHECK(*reinterpret_cast<const int*>(pwrMgr.data() + 0x528u) == 77);
    TEST_CHECK(*reinterpret_cast<const int*>(pwrMgr.data() + 0x52Cu) == 3);
    TEST_CHECK(*reinterpret_cast<const int*>(pwrMgr.data() + 0x5C4u) == 9);

    RoadSync_SetDragNodeAllocatorForTest(nullptr);
    Determinism_SetActiveForTest(false);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    ResetMockWorldMemory();
    return true;
}

struct JoinHubMockRecorder {
    int toolCalls;
    int joinEdgesCalls;
    unsigned char joinEdgesReturn;
    unsigned long long joinEdgesNet;
    int joinEdgesLo;
    int joinEdgesHi;
    unsigned char joinEdgesZero;
    int removeLoopCalls;
    unsigned long long removeLoopNet;
    unsigned long long removeLoopSeg;
    int refreshRoadCalls;
    unsigned long long refreshRoadNet;
    int refreshRailCalls;
    unsigned long long refreshRailNet;
    int fn146570Calls;
    unsigned long long fn146570World;
    unsigned long long fn146570Arg1;
    unsigned long long fn146570Arg2;
    int fn147BC0Calls;
    unsigned long long fn147BC0World;
    unsigned long long fn147BC0Arg1;
    unsigned long long fn147BC0Arg2;
    int fn59EFA0Calls;
    unsigned long long fn59EFA0Ctx;
    unsigned long long fn59EFA0Node;
    unsigned long long fn59EFA0A3;
    unsigned long long fn59EFA0A4;
    int fn054960Calls;
    unsigned long long fn054960Vec;
    unsigned long long fn054960Val;
    int fn148590Calls;
    unsigned long long fn148590World;
    unsigned long long fn148590Node;
    unsigned long long fn148590A3;
    unsigned char fn148590A4;
    BYTE* mergedSegToPush;
};

static JoinHubMockRecorder g_jhMock = {};

static void ResetJoinHubMock(unsigned char joinRet, BYTE* mergedSeg)
{
    memset(&g_jhMock, 0, sizeof(g_jhMock));
    g_jhMock.joinEdgesReturn = joinRet;
    g_jhMock.mergedSegToPush = mergedSeg;
}

static unsigned long long __fastcall MockJoinHubTool3E8A60(unsigned long long, unsigned long long)
{
    ++g_jhMock.toolCalls;
    return 0;
}

static unsigned char __fastcall MockJoinEdges564AF0(unsigned long long net, int lo, int hi, unsigned char zero)
{
    ++g_jhMock.joinEdgesCalls;
    g_jhMock.joinEdgesNet = net;
    g_jhMock.joinEdgesLo = lo;
    g_jhMock.joinEdgesHi = hi;
    g_jhMock.joinEdgesZero = zero;
    if (g_jhMock.joinEdgesReturn && g_jhMock.mergedSegToPush && net) {
        BYTE** segEnd = *(BYTE***)(net + 0x2B8);
        if (segEnd) {
            *segEnd = g_jhMock.mergedSegToPush;
            *(BYTE***)(net + 0x2B8) = segEnd + 1;
        }
    }
    return g_jhMock.joinEdgesReturn;
}

static void __fastcall MockRemoveLoopSeg567A10(unsigned long long net, unsigned long long seg)
{
    ++g_jhMock.removeLoopCalls;
    g_jhMock.removeLoopNet = net;
    g_jhMock.removeLoopSeg = seg;
}

static void __fastcall MockRefreshRoad577D90(unsigned long long net)
{
    ++g_jhMock.refreshRoadCalls;
    g_jhMock.refreshRoadNet = net;
}

static void __fastcall MockRefreshRail577A10(unsigned long long net)
{
    ++g_jhMock.refreshRailCalls;
    g_jhMock.refreshRailNet = net;
}

static void __fastcall MockJoinUpdate146570(unsigned long long world, unsigned long long n1, unsigned long long n2)
{
    ++g_jhMock.fn146570Calls;
    g_jhMock.fn146570World = world;
    g_jhMock.fn146570Arg1 = n1;
    g_jhMock.fn146570Arg2 = n2;
}

static void __fastcall MockJoinUpdate147BC0(unsigned long long world, unsigned long long n1, unsigned long long n2)
{
    ++g_jhMock.fn147BC0Calls;
    g_jhMock.fn147BC0World = world;
    g_jhMock.fn147BC0Arg1 = n1;
    g_jhMock.fn147BC0Arg2 = n2;
}

static void __fastcall MockJoinUpdate59EFA0(unsigned long long ctx, unsigned long long node, unsigned long long a3, unsigned long long a4)
{
    ++g_jhMock.fn59EFA0Calls;
    g_jhMock.fn59EFA0Ctx = ctx;
    g_jhMock.fn59EFA0Node = node;
    g_jhMock.fn59EFA0A3 = a3;
    g_jhMock.fn59EFA0A4 = a4;
}

static void __fastcall MockPushPtr054960(unsigned long long vec, const unsigned long long* val)
{
    ++g_jhMock.fn054960Calls;
    g_jhMock.fn054960Vec = vec;
    g_jhMock.fn054960Val = val ? *val : 0;
}

static void __fastcall MockJoinUpdate148590(unsigned long long world, unsigned long long node, unsigned long long a3, unsigned char a4)
{
    ++g_jhMock.fn148590Calls;
    g_jhMock.fn148590World = world;
    g_jhMock.fn148590Node = node;
    g_jhMock.fn148590A3 = a3;
    g_jhMock.fn148590A4 = a4;
}

static void InstallJoinHubMockHooks()
{
    WriteAbsJmp12(g_mockExeBuffer + 0x3E8A60u, (void*)&MockJoinHubTool3E8A60);
    WriteAbsJmp12(g_mockExeBuffer + 0x564AF0u, (void*)&MockJoinEdges564AF0);
    WriteAbsJmp12(g_mockExeBuffer + 0x567A10u, (void*)&MockRemoveLoopSeg567A10);
    WriteAbsJmp12(g_mockExeBuffer + 0x577D90u, (void*)&MockRefreshRoad577D90);
    WriteAbsJmp12(g_mockExeBuffer + 0x577A10u, (void*)&MockRefreshRail577A10);
    WriteAbsJmp12(g_mockExeBuffer + 0x146570u, (void*)&MockJoinUpdate146570);
    WriteAbsJmp12(g_mockExeBuffer + 0x147BC0u, (void*)&MockJoinUpdate147BC0);
    WriteAbsJmp12(g_mockExeBuffer + 0x59EFA0u, (void*)&MockJoinUpdate59EFA0);
    WriteAbsJmp12(g_mockExeBuffer + 0x054960u, (void*)&MockPushPtr054960);
    WriteAbsJmp12(g_mockExeBuffer + 0x148590u, (void*)&MockJoinUpdate148590);
}

static void InitJoinNodePair(std::vector<BYTE>& node, const float pos[3],
                             std::vector<BYTE*>& edgeVec, BYTE* e0, BYTE* e1)
{
    std::fill(node.begin(), node.end(), static_cast<BYTE>(0));
    memcpy(node.data() + 4, pos, 12);
    edgeVec = { e0, e1 };
    WriteMockVectorHeader(node.data() + 0x28, edgeVec);
}

static bool VerifyRoadJoinHubResult(BYTE* world, BYTE* roadNet, BYTE* nMergedA, BYTE* nMergedB, BYTE* ctx68)
{
    TEST_CHECK(g_jhMock.joinEdgesCalls == 1 && g_jhMock.joinEdgesNet == (unsigned long long)(uintptr_t)roadNet);
    TEST_CHECK(g_jhMock.joinEdgesLo == 0 && g_jhMock.joinEdgesHi == 1 && g_jhMock.joinEdgesZero == 0);
    TEST_CHECK(g_jhMock.refreshRoadCalls == 2 && g_jhMock.refreshRailCalls == 0);
    TEST_CHECK(g_jhMock.fn146570Calls == 1 && g_jhMock.fn146570World == (unsigned long long)(uintptr_t)world &&
               g_jhMock.fn146570Arg1 == (unsigned long long)(uintptr_t)nMergedA &&
               g_jhMock.fn146570Arg2 == (unsigned long long)(uintptr_t)nMergedB);
    TEST_CHECK(g_jhMock.fn147BC0Calls == 1 && g_jhMock.fn147BC0Arg1 == (unsigned long long)(uintptr_t)nMergedA &&
               g_jhMock.fn147BC0Arg2 == (unsigned long long)(uintptr_t)nMergedB);
    TEST_CHECK(g_jhMock.fn59EFA0Calls == 1 && g_jhMock.fn59EFA0Ctx == (unsigned long long)(uintptr_t)ctx68 &&
               g_jhMock.fn59EFA0Node == (unsigned long long)(uintptr_t)nMergedA &&
               g_jhMock.fn59EFA0A3 == 0 && g_jhMock.fn59EFA0A4 == 0);
    TEST_CHECK(g_jhMock.fn054960Calls == 1 && g_jhMock.fn054960Vec == (unsigned long long)(uintptr_t)(world + 0x12070) &&
               g_jhMock.fn054960Val == (unsigned long long)(uintptr_t)nMergedA);
    TEST_CHECK(g_jhMock.fn148590Calls == 1 && g_jhMock.fn148590World == (unsigned long long)(uintptr_t)world &&
               g_jhMock.fn148590Node == (unsigned long long)(uintptr_t)nMergedB &&
               g_jhMock.fn148590A3 == 0 && g_jhMock.fn148590A4 == 1);
    return true;
}

static bool VerifyPedJoinHubResult(BYTE* pedNet, BYTE* nPed, BYTE* ctx68)
{
    TEST_CHECK(g_jhMock.joinEdgesCalls == 1 && g_jhMock.joinEdgesNet == (unsigned long long)(uintptr_t)pedNet);
    TEST_CHECK(g_jhMock.refreshRoadCalls == 1 && g_jhMock.refreshRailCalls == 0);
    TEST_CHECK(g_jhMock.fn146570Calls == 1 && g_jhMock.fn146570Arg1 == (unsigned long long)(uintptr_t)nPed &&
               g_jhMock.fn146570Arg2 == 0);
    TEST_CHECK(g_jhMock.fn147BC0Calls == 1 && g_jhMock.fn147BC0Arg1 == (unsigned long long)(uintptr_t)nPed &&
               g_jhMock.fn147BC0Arg2 == 0);
    TEST_CHECK(g_jhMock.fn59EFA0Calls == 1 && g_jhMock.fn59EFA0Ctx == (unsigned long long)(uintptr_t)ctx68 &&
               g_jhMock.fn59EFA0Node == (unsigned long long)(uintptr_t)nPed);
    TEST_CHECK(g_jhMock.fn054960Calls == 1 && g_jhMock.fn054960Val == (unsigned long long)(uintptr_t)nPed);
    TEST_CHECK(g_jhMock.fn148590Calls == 0);
    return true;
}

static bool VerifyRailPipeLoopJoinHub(BYTE* world, BYTE* railNet, BYTE* pipeNet,
                                      BYTE* nRail, BYTE* nPipe, BYTE* nLoop, BYTE* eLoop)
{
    // 5. RAIL join: calls ONLY 0x564AF0 + 0x577A10 (no road node updates!).
    ResetJoinHubMock(1, nullptr);
    *(BYTE**)(world + 0xF6F0) = nRail;
    RouteTools_JoinHubTool((unsigned long long)(uintptr_t)world, 1);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_jhMock.joinEdgesCalls == 1 && g_jhMock.joinEdgesNet == (unsigned long long)(uintptr_t)railNet);
    TEST_CHECK(g_jhMock.refreshRailCalls == 1 && g_jhMock.refreshRailNet == (unsigned long long)(uintptr_t)railNet);
    TEST_CHECK(g_jhMock.refreshRoadCalls == 0 && g_jhMock.fn146570Calls == 0 &&
               g_jhMock.fn147BC0Calls == 0 && g_jhMock.fn59EFA0Calls == 0 && g_jhMock.fn148590Calls == 0);

    // 6. PIPE (other network): calls ONLY 0x564AF0 (neither road nor rail refreshes).
    ResetJoinHubMock(1, nullptr);
    *(BYTE**)(world + 0xF6F0) = nPipe;
    RouteTools_JoinHubTool((unsigned long long)(uintptr_t)world, 1);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_jhMock.joinEdgesCalls == 1 && g_jhMock.joinEdgesNet == (unsigned long long)(uintptr_t)pipeNet);
    TEST_CHECK(g_jhMock.refreshRoadCalls == 0 && g_jhMock.refreshRailCalls == 0 && g_jhMock.fn146570Calls == 0);

    // 7. Loop node (idx0 == idx1 in seg+0xD0..0xD8): calls 0x567A10 and never road updates.
    ResetJoinHubMock(0, nullptr);
    *(BYTE**)(world + 0xF6F0) = nLoop;
    RouteTools_JoinHubTool((unsigned long long)(uintptr_t)world, 0);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_jhMock.removeLoopCalls == 1 && g_jhMock.removeLoopNet == (unsigned long long)(uintptr_t)pipeNet &&
               g_jhMock.removeLoopSeg == (unsigned long long)(uintptr_t)eLoop);
    TEST_CHECK(g_jhMock.joinEdgesCalls == 0 && g_jhMock.fn146570Calls == 0);
    return true;
}

static bool SubTest_V1816_JoinHubExactAbiAndStride0x50()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    SeedRouteToolsRoutinesForTest();
    InstallJoinHubMockHooks();

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> ctx68(0x100, 0);
    *(BYTE**)(world + 0x68) = ctx68.data();

    // 4 distinct networks stored at stride 0x50 in world+0x140F0 (Road, Ped, Rail, Pipe)
    std::vector<BYTE> roadNet(0xB00, 0), pedNet(0xB00, 0), railNet(0xB00, 0), pipeNet(0xB00, 0);
    *(BYTE**)(world + 0xF840) = roadNet.data();
    *(BYTE**)(world + 0xFA08) = pedNet.data();
    *(BYTE**)(world + 0xF9A8) = railNet.data();
    *(int*)(world + 0x140EC) = 4;
    *(BYTE**)(world + 0x140F0 + 0 * 0x50) = roadNet.data();
    *(BYTE**)(world + 0x140F0 + 1 * 0x50) = pedNet.data();
    *(BYTE**)(world + 0x140F0 + 2 * 0x50) = railNet.data();
    *(BYTE**)(world + 0x140F0 + 3 * 0x50) = pipeNet.data();

    std::vector<BYTE> nRoad(0x100, 0), nPed(0x100, 0), nRail(0x100, 0), nPipe(0x100, 0);
    std::vector<BYTE> nMergedA(0x100, 0), nMergedB(0x100, 0), nLoop(0x100, 0);
    std::vector<BYTE> eR0(0x200, 0), eR1(0x200, 0), eRMerged(0x200, 0);
    std::vector<BYTE> eP0(0x200, 0), eP1(0x200, 0);
    std::vector<BYTE> eL0(0x200, 0), eL1(0x200, 0);
    std::vector<BYTE> ePipe0(0x200, 0), ePipe1(0x200, 0), eLoop(0x200, 0);

    *(BYTE**)(eRMerged.data() + 0x20) = nMergedA.data();
    *(BYTE**)(eRMerged.data() + 0x28) = nMergedB.data();

    const float pRoad[3] = { 100.0f, 10.0f, 200.0f };
    const float pPed[3]  = { 200.0f, 10.0f, 200.0f };
    const float pRail[3] = { 300.0f, 10.0f, 200.0f };
    const float pPipe[3] = { 400.0f, 10.0f, 200.0f };
    const float pLoop[3] = { 500.0f, 10.0f, 200.0f };

    std::vector<BYTE*> roadNodeEdges, pedNodeEdges, railNodeEdges, pipeNodeEdges, loopNodeEdges;
    InitJoinNodePair(nRoad, pRoad, roadNodeEdges, eR0.data(), eR1.data());
    InitJoinNodePair(nPed, pPed, pedNodeEdges, eP0.data(), eP1.data());
    InitJoinNodePair(nRail, pRail, railNodeEdges, eL0.data(), eL1.data());
    InitJoinNodePair(nPipe, pPipe, pipeNodeEdges, ePipe0.data(), ePipe1.data());
    InitJoinNodePair(nLoop, pLoop, loopNodeEdges, eLoop.data(), eLoop.data());

    std::vector<BYTE*> loopExtra = { nLoop.data() };
    WriteMockVectorHeader(eLoop.data() + 0xD0, loopExtra);

    std::vector<BYTE*> roadNodes = { nRoad.data() }, pedNodes = { nPed.data() },
                       railNodes = { nRail.data() }, pipeNodes = { nPipe.data(), nLoop.data() };
    WriteMockVectorHeader(roadNet.data() + 0x298, roadNodes);
    WriteMockVectorHeader(pedNet.data() + 0x298, pedNodes);
    WriteMockVectorHeader(railNet.data() + 0x298, railNodes);
    WriteMockVectorHeader(pipeNet.data() + 0x298, pipeNodes);

    // Reserve capacity of 4 pointers for roadSegs so MockJoinEdges564AF0 can append eRMerged safely.
    BYTE* roadSegBuf[4] = { eR0.data(), eR1.data(), nullptr, nullptr };
    *(BYTE***)(roadNet.data() + 0x2B0) = roadSegBuf;
    *(BYTE***)(roadNet.data() + 0x2B8) = roadSegBuf + 2;
    *(BYTE***)(roadNet.data() + 0x2C0) = roadSegBuf + 4;

    std::vector<BYTE*> pedSegs = { eP0.data(), eP1.data() };
    std::vector<BYTE*> railSegs = { eL0.data(), eL1.data() };
    std::vector<BYTE*> pipeSegs = { ePipe0.data(), ePipe1.data(), eLoop.data() };
    WriteMockVectorHeader(pedNet.data() + 0x2B0, pedSegs);
    WriteMockVectorHeader(railNet.data() + 0x2B0, railSegs);
    WriteMockVectorHeader(pipeNet.data() + 0x2B0, pipeSegs);

    // 1. Stride 0x50 lookup finds networks at index 1, 2, 3 (would fail with old i*8 stride).
    unsigned long long foundNet = 0;
    TEST_CHECK(RouteTools_FindNetworkNodeByPosForTest((unsigned long long)(uintptr_t)world, pPed, &foundNet) == (unsigned long long)(uintptr_t)nPed.data());
    TEST_CHECK(foundNet == (unsigned long long)(uintptr_t)pedNet.data());
    TEST_CHECK(RouteTools_FindNetworkNodeByPosForTest((unsigned long long)(uintptr_t)world, pPipe, &foundNet) == (unsigned long long)(uintptr_t)nPipe.data());
    TEST_CHECK(foundNet == (unsigned long long)(uintptr_t)pipeNet.data());

    Commands_SetSession(COMMANDS_HOST);
    BYTE* press = g_mockExeBuffer + 0xA9EF51;

    // 2. Vehicle blocker on edge (+0x38 != +0x40) or construction blocker (+0x100 != 0) must block capture!
    BYTE* dummyVeh[1] = { world };
    *(BYTE***)(eR0.data() + 0x38) = dummyVeh;
    *(BYTE***)(eR0.data() + 0x40) = dummyVeh + 1;
    *(BYTE**)(world + 0xF6F0) = nRoad.data();
    *press = 1;
    RouteTools_JoinHubTool((unsigned long long)(uintptr_t)world, 1);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    *(BYTE***)(eR0.data() + 0x38) = nullptr;
    *(BYTE***)(eR0.data() + 0x40) = nullptr;
    *(unsigned long long*)(eR1.data() + 0x100) = 0x1234ULL;
    RouteTools_JoinHubTool((unsigned long long)(uintptr_t)world, 1);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    *(unsigned long long*)(eR1.data() + 0x100) = 0;

    // 3. ROAD join with joined=1: verify exact 64-bit node pointer ABI (fixes 0x5AA0BF & 0x59F082 crashes!)
    ResetJoinHubMock(1, eRMerged.data());
    RouteTools_JoinHubTool((unsigned long long)(uintptr_t)world, 1);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    if (!VerifyRoadJoinHubResult(world, roadNet.data(), nMergedA.data(), nMergedB.data(), ctx68.data())) return false;

    // 4. PEDESTRIAN join with joined=0: falls back to original node with secondary=0 and no 0x148590 call.
    ResetJoinHubMock(0, nullptr);
    *(BYTE**)(world + 0xF6F0) = nPed.data();
    RouteTools_JoinHubTool((unsigned long long)(uintptr_t)world, 1);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    if (!VerifyPedJoinHubResult(pedNet.data(), nPed.data(), ctx68.data())) return false;

    if (!VerifyRailPipeLoopJoinHub(world, railNet.data(), pipeNet.data(),
                                   nRail.data(), nPipe.data(), nLoop.data(), eLoop.data())) {
        return false;
    }

    *press = 0;
    Commands_SetSession(COMMANDS_OFF);
    return true;
}

struct HoverCursor2MockState {
    int replayCalls;
    int eraseCalls;
    unsigned long long seenEdge;
    unsigned long long seenNode;
    float seenCursor[3];
    float seenCursor2[3];
};

static HoverCursor2MockState g_hc2Mock = {};

static unsigned long long __fastcall MockHoverSign43BD70(unsigned long long world, unsigned long long)
{
    if (g_mockExeBuffer[0xA9EF51] != 0) {
        ++g_hc2Mock.replayCalls;
        g_hc2Mock.seenEdge = *(unsigned long long*)(world + 0xF6E8);
        g_hc2Mock.seenNode = *(unsigned long long*)(world + 0xF6F0);
        memcpy(g_hc2Mock.seenCursor, (const void*)(world + 0xF9C), 12);
        memcpy(g_hc2Mock.seenCursor2, (const void*)(world + 0xFA8), 12);
    }
    return 0;
}

static unsigned long long __fastcall MockHoverSignErase43C2E0(unsigned long long world, unsigned long long)
{
    if (g_mockExeBuffer[0xA9EF51] != 0) {
        ++g_hc2Mock.eraseCalls;
        g_hc2Mock.seenEdge = *(unsigned long long*)(world + 0xF6E8);
        g_hc2Mock.seenNode = *(unsigned long long*)(world + 0xF6F0);
    }
    return 0;
}

static bool SubTest_V1816_HoverSignCursor2Sync()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    memset(&g_hc2Mock, 0, sizeof(g_hc2Mock));

    TEST_CHECK(REPUBLICMP_PROTOCOL >= 68);

    // Seed exact 16-byte prologue for HoverTools_Sign (kind 2 @ 0x43BD70), latch Ready(2), then install mock.
    static const BYTE kSignPrologue[16] = {
        0x48, 0x8b, 0xc4, 0x55, 0x48, 0x83, 0xec, 0x70,
        0x80, 0xb9, 0xec, 0x0f, 0x00, 0x00, 0x00, 0x48
    };
    memcpy(g_mockExeBuffer + 0x43BD70u, kSignPrologue, sizeof(kSignPrologue));
    HoverTools_ResetReadyForTest();
    TEST_CHECK(HoverTools_Ready(2));
    WriteAbsJmp12(g_mockExeBuffer + 0x43BD70u, (void*)&MockHoverSign43BD70);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> roadNet(0xB00, 0);
    std::vector<BYTE> menuBuf(0x2D0 * 2, 0);
    strncpy_s((char*)menuBuf.data(), 32, "road_sign_car", _TRUNCATE);
    *(BYTE**)(world + 0xF840) = roadNet.data();
    *(BYTE**)(world + 0xD320) = menuBuf.data();
    *(BYTE**)(world + 0xD328) = menuBuf.data() + menuBuf.size();
    *(BYTE**)(world + 0xD4C8) = menuBuf.data();

    const float capCursor[3]  = { 100.0f, 10.0f, 200.0f };
    const float capCursor2[3] = { 103.5f, 10.0f, 201.25f };
    memcpy(world + 0xF9C, capCursor, 12);
    memcpy(world + 0xFA8, capCursor2, 12);

    Commands_SetSession(COMMANDS_HOST);
    BYTE* press = g_mockExeBuffer + 0xA9EF51;
    *press = 1;
    HoverTools_Sign((unsigned long long)(uintptr_t)world, 0);
    *press = 0;
    TEST_CHECK(g_hc2Mock.replayCalls == 0);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));

    // Simulate remote PC having its own completely different local cursor2 (+0xFA8) before replay.
    const float remoteCursor2[3] = { 9000.0f, 50.0f, -8000.0f };
    memcpy(world + 0xFA8, remoteCursor2, 12);

    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_hc2Mock.replayCalls == 1);
    TEST_CHECK(fabsf(g_hc2Mock.seenCursor[0] - 100.0f) < 1e-4f && fabsf(g_hc2Mock.seenCursor[2] - 200.0f) < 1e-4f);
    TEST_CHECK(fabsf(g_hc2Mock.seenCursor2[0] - 103.5f) < 1e-4f && fabsf(g_hc2Mock.seenCursor2[2] - 201.25f) < 1e-4f);

    // Local cursor2 must be restored cleanly after replay.
    float afterCursor2[3] = {};
    memcpy(afterCursor2, world + 0xFA8, 12);
    TEST_CHECK(fabsf(afterCursor2[0] - 9000.0f) < 1e-4f && fabsf(afterCursor2[2] - (-8000.0f)) < 1e-4f);

    Commands_SetSession(COMMANDS_OFF);
    HoverTools_ResetReadyForTest();
    return true;
}

static bool SubTest_V1816_SmokeRoadJoinSignHelpersAndPoison()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    SeedRouteToolsRoutinesForTest();
    InstallJoinHubMockHooks();
    memset(&g_hc2Mock, 0, sizeof(g_hc2Mock));

    static const BYTE kSignErasePrologue[16] = {
        0x40, 0x53, 0x48, 0x83, 0xec, 0x30, 0x80, 0xb9,
        0xec, 0x0f, 0x00, 0x00, 0x00, 0x48, 0x8b, 0xd9
    };
    static const BYTE kSignPrologue[16] = {
        0x48, 0x8b, 0xc4, 0x55, 0x48, 0x83, 0xec, 0x70,
        0x80, 0xb9, 0xec, 0x0f, 0x00, 0x00, 0x00, 0x48
    };
    memcpy(g_mockExeBuffer + 0x43C2E0u, kSignErasePrologue, sizeof(kSignErasePrologue));
    memcpy(g_mockExeBuffer + 0x43BD70u, kSignPrologue, sizeof(kSignPrologue));
    HoverTools_ResetReadyForTest();
    TEST_CHECK(HoverTools_Ready(1) && HoverTools_Ready(2));
    WriteAbsJmp12(g_mockExeBuffer + 0x43C2E0u, (void*)&MockHoverSignErase43C2E0);
    WriteAbsJmp12(g_mockExeBuffer + 0x43BD70u, (void*)&MockHoverSign43BD70);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> ctx68(0x100, 0), roadNet(0xB00, 0), menuBuf(0x2D0 * 2, 0);
    strncpy_s((char*)menuBuf.data(), 32, "road_sign_car", _TRUNCATE);
    strncpy_s((char*)(menuBuf.data() + 0x2D0), 32, "road_sign_erase", _TRUNCATE);
    *(BYTE**)(world + 0x68) = ctx68.data();
    *(BYTE**)(world + 0xF840) = roadNet.data();
    *(BYTE**)(world + 0xD320) = menuBuf.data();
    *(BYTE**)(world + 0xD328) = menuBuf.data() + menuBuf.size();
    *(int*)(world + 0x140EC) = 1;
    *(BYTE**)(world + 0x140F0) = roadNet.data();

    std::vector<BYTE> nA(0x100, 0), nM(0x100, 0), nB(0x100, 0), e0(0x200, 0), e1(0x200, 0);
    const float pA[3] = { 82.0f, 10.0f, 200.0f };
    const float pM[3] = { 100.0f, 10.0f, 200.0f };
    const float pB[3] = { 118.0f, 10.0f, 200.0f };
    memcpy(nA.data() + 4, pA, 12);
    memcpy(nB.data() + 4, pB, 12);
    std::vector<BYTE*> mEdges;
    InitJoinNodePair(nM, pM, mEdges, e0.data(), e1.data());

    // Build a 6-point interior buffer (stride 24 bytes) for e0 so midIdx=3 is valid for HoverTools_Sign.
    float e0Pts[6 * 6] = {};
    for (int i = 0; i < 6; ++i) {
        e0Pts[i * 6 + 0] = 82.0f + static_cast<float>(i) * 3.0f;
        e0Pts[i * 6 + 1] = 10.0f;
        e0Pts[i * 6 + 2] = 200.0f;
    }
    *(BYTE**)(e0.data() + 0x08) = reinterpret_cast<BYTE*>(e0Pts);
    *(BYTE**)(e0.data() + 0x10) = reinterpret_cast<BYTE*>(e0Pts + 6 * 6);
    *(BYTE**)(e0.data() + 0x20) = nA.data();
    *(BYTE**)(e0.data() + 0x28) = nM.data();
    *(BYTE**)(e1.data() + 0x20) = nM.data();
    *(BYTE**)(e1.data() + 0x28) = nB.data();

    std::vector<BYTE*> nodes = { nA.data(), nM.data(), nB.data() };
    std::vector<BYTE*> edges = { e0.data(), e1.data() };
    WriteMockVectorHeader(roadNet.data() + 0x298, nodes);
    WriteMockVectorHeader(roadNet.data() + 0x2B0, edges);

    // 1. SmokePoison diverges world+0xFA8 (cursor2) cleanly between HOST (< -1800) and CLIENT (> +1800).
    SmokePoison_InitForTest(true, 12345ULL);
    SmokePoison_ApplyFrameDivergence(g_mockExeBuffer, true, 10ULL, 12345ULL);
    float hostC2[3] = {}, cliC2[3] = {};
    memcpy(hostC2, world + 0xFA8, 12);
    SmokePoison_ApplyFrameDivergence(g_mockExeBuffer, false, 10ULL, 12345ULL);
    memcpy(cliC2, world + 0xFA8, 12);
    TEST_CHECK(hostC2[0] < -1800.0f && cliC2[0] > 1800.0f);
    SmokePoison_InitForTest(false, 20261130ULL);

    Commands_SetSession(COMMANDS_HOST);

    // 2. RouteTools_SubmitSmokeJoinHub submits & replays ROUTE_JOIN_HUB cleanly.
    ResetJoinHubMock(0, nullptr);
    TEST_CHECK(RouteTools_SubmitSmokeJoinHub(pM));
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_jhMock.joinEdgesCalls == 1 && g_jhMock.fn146570Calls == 1 &&
               g_jhMock.fn146570Arg1 == (unsigned long long)(uintptr_t)nM.data());

    // 3. HoverTools_SubmitSmokeRoadSign places on edge with exact midIdx=3 point + cursor2 over poisoned local cursor2.
    const float sidePos[3] = { 5.0f, 0.0f, 2.5f };
    float outPt[3] = {};
    TEST_CHECK(!HoverTools_HasRoadSignNearPos(pM, 8.0f));
    TEST_CHECK(HoverTools_SubmitSmokeRoadSign("road_sign_car", pM, sidePos, false, outPt));
    TEST_CHECK(fabsf(outPt[0] - 91.0f) < 1e-4f && fabsf(outPt[2] - 200.0f) < 1e-4f);
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_hc2Mock.replayCalls == 1 && g_hc2Mock.seenEdge == (unsigned long long)(uintptr_t)e0.data() &&
               g_hc2Mock.seenNode == 0ULL);
    TEST_CHECK(fabsf(g_hc2Mock.seenCursor[0] - 91.0f) < 1e-4f &&
               fabsf(g_hc2Mock.seenCursor2[0] - 96.0f) < 1e-4f &&
               fabsf(g_hc2Mock.seenCursor2[2] - 202.5f) < 1e-4f);

    // 4. With sign attached (nM+0xB8 != 0), HasRoadSignNearPos returns true and road_sign_erase submits kind=1.
    *(unsigned long long*)(nM.data() + 0xB8) = (unsigned long long)(uintptr_t)ctx68.data();
    TEST_CHECK(HoverTools_HasRoadSignNearPos(pM, 8.0f));
    const float zeroOff[3] = { 0.0f, 0.0f, 0.0f };
    TEST_CHECK(HoverTools_SubmitSmokeRoadSign("road_sign_erase", pM, zeroOff, true, nullptr));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_hc2Mock.eraseCalls == 1 && g_hc2Mock.seenEdge == 0ULL &&
               g_hc2Mock.seenNode == (unsigned long long)(uintptr_t)nM.data());

    Commands_SetSession(COMMANDS_OFF);
    HoverTools_ResetReadyForTest();
    return true;
}

bool Test_Audit7Fixes_M1()
{
    printf("    [Audit7-1: RVA_RESEARCH_RECOMPUTE Prologue, Fallback Clear & SP Isolation] ...\n"); fflush(stdout);
    if (!SubTest_A7_Bug1_ResearchRecomputeAndSpIsolation()) return false;

    printf("    [Audit7-2: Discard Cargo, Empty Storage & Empty Parked Vehicles] ...\n"); fflush(stdout);
    if (!SubTest_A7_Bug2_DiscardAndEmptySites()) return false;

    printf("    [Audit7-3/4: Repair Queue Cancel & Crime/Emergency Cancel Assignment] ...\n"); fflush(stdout);
    if (!SubTest_A7_Bug3_Bug4_RepairAndCrimeCancel()) return false;

    printf("    [Audit7-5: Distribution Office Find Connections] ...\n"); fflush(stdout);
    if (!SubTest_A7_Bug5_DoFindConnections()) return false;

    printf("    [Audit7-6: building_copyweights Late Tool] ...\n"); fflush(stdout);
    if (!SubTest_A7_Bug6_CopyWeightsTool()) return false;

    printf("    [Audit7-7: Pre-0x3370F0 Building Storage Rebuild & ApplyGameRules] ...\n"); fflush(stdout);
    if (!SubTest_A7_Bug7_GameRulesRebuildStorages()) return false;

    printf("    [V1814-1: Hover Demolish Capture, Node Safety & Edge Fallback] ...\n"); fflush(stdout);
    if (!SubTest_V1814_HoverDemolishCaptureAndReplay()) return false;

    printf("    [V1814-2: Drag-Cancel Cleanup, Stale Anchor Invalidation & Upgrade Isolation] ...\n"); fflush(stdout);
    if (!SubTest_V1814_DragCancelAndUpgradeStateIsolation()) return false;

    printf("    [V1814-3: Group Tool Mode 12 ViewListScope & Modal Blocker Parity] ...\n"); fflush(stdout);
    if (!SubTest_V1814_GroupToolMode12ViewListAndModalBlock()) return false;

    printf("    [V1835-4: Group Tool Realistic/434DC0 Bounds, POWER_LOW type=20 Snap/Port & 0x13AF20 Levelling Drain] ...\n"); fflush(stdout);
    if (!SubTest_V1835_GroupToolPowerLowAndLevellingDrain()) return false;

    printf("    [V1816-1: JoinHub Exact ABI (Road/Ped/Rail/Pipe/Loop), Blocker Guard & Stride 0x50] ...\n"); fflush(stdout);
    if (!SubTest_V1816_JoinHubExactAbiAndStride0x50()) return false;

    printf("    [V1816-2: HoverTools_Sign cursor2 (+0xFA8) Capture, Replay & Restore] ...\n"); fflush(stdout);
    if (!SubTest_V1816_HoverSignCursor2Sync()) return false;

    printf("    [V1816-3: Live E2E Road JoinHub & RoadSign Helpers + cursor2 Poison] ...\n"); fflush(stdout);
    if (!SubTest_V1816_SmokeRoadJoinSignHelpersAndPoison()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Test 60: Hotfix v1.7.1 (included with external-linkage forwarding wrapper)
// ---------------------------------------------------------------------------

#define Test_HotfixV171_All Test_HotfixV171_All_Impl
#include "hotfix_v171_tests.cpp"
#undef Test_HotfixV171_All

bool Test_HotfixV171_All()
{
    return Test_HotfixV171_All_Impl();
}

// ---------------------------------------------------------------------------
// Test 61: RCO & Rail Construction Fixes (included with external-linkage forwarding wrapper)
// ---------------------------------------------------------------------------

#define Test_RcoRailConstructionFixes_All Test_RcoRailConstructionFixes_All_Impl
#include "rco_rail_construction_tests.cpp"
#undef Test_RcoRailConstructionFixes_All

bool Test_RcoRailConstructionFixes_All()
{
    return Test_RcoRailConstructionFixes_All_Impl();
}

// ---------------------------------------------------------------------------
// Test 82: v1.8.17 Forklift/CargoDtor (0x124C10), Link ZeroInit, ApplyGoThere,
//          ApplyVehicleCopy, ROUTE_JOIN_HUB BuildMode/Owner Sync, SaveDelta & P2P Bulk
// ---------------------------------------------------------------------------

#pragma pack(push, 1)
struct V1817RouteMsg {
    unsigned kind;
    unsigned origin;
    int index;
    RouteRef object;
    RouteRef building;
    RouteRef node;
    RouteRef vehicle;
    RouteRef subject;
    unsigned char ctrl;
    float posA[3];
    float posB[3];
};
#pragma pack(pop)

extern void CargoSettings_ResetReadyForTest(void);
extern bool CargoSettings_CheckReadyForTest(void);

struct V1817CargoMockState {
    int realDtorCalls;
    int wrongDtorCalls;
    int copyCalls;
    int opNewCalls;
    int recCtorCalls;
    int deallocCalls;
    bool failRecAlloc;
    bool sawPoisonedHalfInRealDtor;
    bool linkZeroBeforeCtor;
    bool recZeroBeforeCtor;
    U64 lastDeallocPtr;
    U64 lastDeallocCount;
    U64 lastDeallocElemSize;
    BYTE* lastAllocLink;
    BYTE* lastAllocRec;
    BYTE linkPool[0x18];
    BYTE recPool[0x198];
    std::vector<BYTE*>* linkVecBacking;
};
static V1817CargoMockState g_v1817Cargo = {};

static void __fastcall V1817_MockWrongCargoDtor(U64, U64)
{
    ++g_v1817Cargo.wrongDtorCalls;
}

static void __fastcall V1817_MockRealCargoDtor(U64 at, U64)
{
    ++g_v1817Cargo.realDtorCalls;
    if (at && *(const uint64_t*)(at + 0x20) == 0x0101010101010101ULL &&
        *(const U64*)(at + 0x08) != 0 && *(const uint64_t*)(at + 0x30) == 0x3F8000000000002AULL) {
        g_v1817Cargo.sawPoisonedHalfInRealDtor = true;
    }
}

static U64 __fastcall V1817_MockCargoCopy(U64 dst, U64 src)
{
    ++g_v1817Cargo.copyCalls;
    if (dst && src) memcpy((void*)dst, (const void*)src, 0xC8);
    return dst;
}

static U64 __fastcall V1817_MockOpNew(U64 sz)
{
    ++g_v1817Cargo.opNewCalls;
    if (sz == 0x18) {
        memset(g_v1817Cargo.linkPool, 0xAA, sizeof(g_v1817Cargo.linkPool));
        g_v1817Cargo.lastAllocLink = g_v1817Cargo.linkPool;
        return (U64)g_v1817Cargo.linkPool;
    }
    if (sz == 0x198) {
        if (g_v1817Cargo.failRecAlloc) return 0;
        memset(g_v1817Cargo.recPool, 0xAA, sizeof(g_v1817Cargo.recPool));
        g_v1817Cargo.lastAllocRec = g_v1817Cargo.recPool;
        return (U64)g_v1817Cargo.recPool;
    }
    return 0;
}

static void __fastcall V1817_MockDealloc001A90(U64 ptr, U64 count, U64 elemSize)
{
    ++g_v1817Cargo.deallocCalls;
    g_v1817Cargo.lastDeallocPtr = ptr;
    g_v1817Cargo.lastDeallocCount = count;
    g_v1817Cargo.lastDeallocElemSize = elemSize;
}

static bool AllBytesZero(const BYTE* p, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (p[i] != 0) return false;
    }
    return true;
}

static U64 __fastcall V1817_MockRecCtor(U64 rec)
{
    ++g_v1817Cargo.recCtorCalls;
    if (g_v1817Cargo.lastAllocLink) {
        g_v1817Cargo.linkZeroBeforeCtor = AllBytesZero(g_v1817Cargo.lastAllocLink, 0x18);
    }
    if (rec && (BYTE*)rec == g_v1817Cargo.lastAllocRec) {
        g_v1817Cargo.recZeroBeforeCtor = AllBytesZero((const BYTE*)rec, 0x198);
    }
    return rec;
}

static void __fastcall V1817_MockVecLinkPush(U64 vecAddr, const U64* val)
{
    if (!g_v1817Cargo.linkVecBacking || !val) return;
    g_v1817Cargo.linkVecBacking->push_back((BYTE*)(*val));
    WriteMockVectorHeader((BYTE*)vecAddr, *g_v1817Cargo.linkVecBacking);
}

static void __fastcall V1817_MockVecPtrPushNoop(U64, const U64*)
{
}

static std::vector<BYTE> BuildV1817CargoLinkPacket(const RouteRef& objRef, const RouteRef& targetRef,
                                                   unsigned recTotal, unsigned short recIdx,
                                                   U64 resDefPtr, BYTE kind = 1, BYTE half = 0,
                                                   int extraIntVec1 = 0)
{
    std::vector<BYTE> pkt;
    auto pushRaw = [&](const void* p, size_t n) {
        pkt.insert(pkt.end(), (const BYTE*)p, (const BYTE*)p + n);
    };
    const unsigned magic = 0x32534743u;
    const BYTE active = 1;
    const U64 tail190 = 0x3F0000003E800000ULL;
    BYTE scalars[22] = {};
    scalars[0] = 1;
    pushRaw(&magic, 4);
    pushRaw(&kind, 1);
    pushRaw(&half, 1);
    pushRaw(&recIdx, 2);
    pushRaw(&recTotal, 4);
    pushRaw(&objRef, sizeof(objRef));
    pushRaw(&targetRef, sizeof(targetRef));
    pushRaw(&active, 1);
    pushRaw(&tail190, 8);
    pushRaw(scalars, sizeof(scalars));

    BYTE defEnc[136] = {};
    size_t defLen = 0;
    const bool hasDef = (resDefPtr != 0) && Ref_EncodeDefPtrBytes(resDefPtr, defEnc, sizeof(defEnc), defLen);
    const unsigned v0Count = hasDef ? 1u : 0u;
    pushRaw(&v0Count, 4);
    if (hasDef) {
        pushRaw(defEnc, defLen);
        const U64 val = 0x42480000ULL;
        pushRaw(&val, 8);
    }
    const unsigned v1Count = (extraIntVec1 != 0) ? 1u : 0u;
    pushRaw(&v1Count, 4);
    if (extraIntVec1 != 0) pushRaw(&extraIntVec1, 4);
    const unsigned zero = 0;
    for (int v = 2; v < 7; ++v) pushRaw(&zero, 4);
    return pkt;
}

static bool SubTest_V1817_CargoDtorAndLinkZeroInit()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    memset(&g_v1817Cargo, 0, sizeof(g_v1817Cargo));
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    const unsigned char sigDestroyWrongBody[27] = {
        0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x33, 0xff,
        0x48, 0x8b, 0x89, 0x60, 0x00, 0x00, 0x00, 0x48, 0x85, 0xc9, 0x74, 0x2c
    };
    const unsigned char sigDestroy[27] = {
        0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x33, 0xff,
        0x48, 0x8b, 0x89, 0xb0, 0x00, 0x00, 0x00, 0x48, 0x85, 0xc9, 0x74, 0x2c
    };
    const unsigned char sigCopy[16]    = { 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0xc7, 0x44, 0x24, 0x20, 0xfe };
    const unsigned char sigRefresh[16] = { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x54, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48 };
    memcpy(g_mockExeBuffer + 0x21FBF0, sigCopy, 16);
    memcpy(g_mockExeBuffer + 0x4BFC10, sigRefresh, 16);

    // Negative check: 0x0F6520 body ([rcx+0x60]) with identical 16-byte MSVC prologue MUST be rejected
    memcpy(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, sigDestroyWrongBody, sizeof(sigDestroyWrongBody));
    TEST_CHECK(!CargoSettings_CheckReadyForTest());

    // Positive check: real 0x124C10 body ([rcx+0xB0]) MUST pass Ready()
    memcpy(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, sigDestroy, sizeof(sigDestroy));
    TEST_CHECK(CargoSettings_CheckReadyForTest());

    // Trap old wrong destructor RVA (0x0F6520) and wire real 0x124C10 + CreateBuildingLinkNative hooks
    WriteAbsJmp12(g_mockExeBuffer + 0x0F6520u, (void*)&V1817_MockWrongCargoDtor);
    WriteAbsJmp12(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, (void*)&V1817_MockRealCargoDtor);
    WriteAbsJmp12(g_mockExeBuffer + 0x21FBF0u, (void*)&V1817_MockCargoCopy);
    WriteAbsJmp12(g_mockExeBuffer + RVA_OPERATOR_NEW, (void*)&V1817_MockOpNew);
    WriteAbsJmp12(g_mockExeBuffer + 0x001A90u, (void*)&V1817_MockDealloc001A90);
    WriteAbsJmp12(g_mockExeBuffer + RVA_CARGO_RECORD_CTOR, (void*)&V1817_MockRecCtor);
    WriteAbsJmp12(g_mockExeBuffer + RVA_VEC_LINK_PUSH_BACK, (void*)&V1817_MockVecLinkPush);
    WriteAbsJmp12(g_mockExeBuffer + RVA_VEC_PTR_PUSH_BACK, (void*)&V1817_MockVecPtrPushNoop);

    // Mock resource table (1 resource def at world + WORLD_RESOURCES_OFFSET)
    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE, 0);
    strcpy_s((char*)resTable.data(), 32, "boards");
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET)     = resTable.data();
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 8) = resTable.data() + resTable.size();

    std::vector<BYTE> forkliftGar(BUILDING_STRUCT_BYTES, 0), whA(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> whB(BUILDING_STRUCT_BYTES, 0), whC(BUILDING_STRUCT_BYTES, 0);
    *(int*)forkliftGar.data() = 8101;
    *(int*)whA.data() = 8102;
    *(int*)whB.data() = 8103;
    *(int*)whC.data() = 8104;
    std::vector<BYTE*> worldBlds = { forkliftGar.data(), whA.data(), whB.data(), whC.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, worldBlds);

    // Pre-existing link to whA with non-empty vec[0], 0x0101010101010101 at +0x20, non-zero scalar at +0x30
    std::vector<BYTE> recA(0x198, 0), linkA(0x18, 0);
    std::vector<BYTE> pairBuf(16, 0);
    *(U64*)(pairBuf.data() + 0) = (U64)resTable.data();
    *(U64*)(recA.data() + 0x08) = (U64)pairBuf.data();
    *(U64*)(recA.data() + 0x10) = (U64)(pairBuf.data() + 16);
    *(U64*)(recA.data() + 0x18) = (U64)(pairBuf.data() + 16); // vec[0].cap (old 0x0F6520 treated +0x18 as a vector!)
    *(uint64_t*)(recA.data() + 0x20) = 0x0101010101010101ULL;  // InitStopDefaults pattern
    *(uint64_t*)(recA.data() + 0x30) = 0x3F8000000000002AULL;  // scalar inside kScalars {0x2C, 8}
    linkA[0] = 1;
    *(U64*)(linkA.data() + 0x08) = (U64)whA.data();
    *(U64*)(linkA.data() + 0x10) = (U64)recA.data();

    std::vector<BYTE*> linkVec = { linkA.data() };
    linkVec.reserve(4);
    g_v1817Cargo.linkVecBacking = &linkVec;
    WriteMockVectorHeader(forkliftGar.data() + 0xD38, linkVec);

    RouteRef garRef = kNoRef, whARef = kNoRef, whBRef = kNoRef, whCRef = kNoRef;
    TEST_CHECK(Ref_Building((U64)forkliftGar.data(), garRef));
    TEST_CHECK(Ref_Building((U64)whA.data(), whARef));
    TEST_CHECK(Ref_Building((U64)whB.data(), whBRef));
    TEST_CHECK(Ref_Building((U64)whC.data(), whCRef));

    // A. Existing forklift link: invokes 0x124C10 (NOT 0x0F6520) on poisoned half
    auto pktA = BuildV1817CargoLinkPacket(garRef, whARef, 1, 0, (U64)resTable.data());
    TEST_CHECK(CargoSettings_ApplyCommand(pktA.data(), pktA.size()));
    TEST_CHECK(g_v1817Cargo.realDtorCalls == 1 && g_v1817Cargo.wrongDtorCalls == 0);
    TEST_CHECK(g_v1817Cargo.sawPoisonedHalfInRealDtor);

    // B. New link to whB: CreateBuildingLinkNative MUST zero 0x18 & 0x198 before recCtor (even with 0xAA allocator)
    auto pktB = BuildV1817CargoLinkPacket(garRef, whBRef, 2, 1, (U64)resTable.data());
    TEST_CHECK(CargoSettings_ApplyCommand(pktB.data(), pktB.size()));
    TEST_CHECK(g_v1817Cargo.opNewCalls == 2 && g_v1817Cargo.recCtorCalls == 1);
    TEST_CHECK(g_v1817Cargo.linkZeroBeforeCtor && g_v1817Cargo.recZeroBeforeCtor);
    TEST_CHECK(g_v1817Cargo.realDtorCalls == 2 && g_v1817Cargo.wrongDtorCalls == 0);

    // C. Partial-OOM: opNew(0x18) succeeds, opNew(0x198) returns 0 -> MUST free link via 0x001A90 (zero leak)
    g_v1817Cargo.failRecAlloc = true;
    auto pktC = BuildV1817CargoLinkPacket(garRef, whCRef, 3, 2, (U64)resTable.data());
    TEST_CHECK(!CargoSettings_ApplyCommand(pktC.data(), pktC.size()));
    TEST_CHECK(g_v1817Cargo.deallocCalls == 1 &&
               g_v1817Cargo.lastDeallocPtr == (U64)g_v1817Cargo.linkPool &&
               g_v1817Cargo.lastDeallocCount == 1u && g_v1817Cargo.lastDeallocElemSize == 0x18u);
    TEST_CHECK(linkVec.size() == 2u);
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    g_v1817Cargo.failRecAlloc = false;
    g_v1817Cargo.linkVecBacking = nullptr;
    CargoSettings_ResetReadyForTest();
    return true;
}

struct V1817VehCopyMockState {
    int initStopCalls;
    int clearStopsCalls;
    int pushPtrCalls;
    int addStopCalls;
    int resize680Calls;
    int resize638Calls;
    int initDefaultsCalls;
    int copyHalfCalls;
    int linePutCalls;
    int lineStartCalls;
    U64 resize680Vec, resize680N;
    U64 resize638Vec, resize638N;
    U64 lastPushedPtr;
    U64 linePutLine;
    U64 linePutDstVeh;
    std::vector<U64>* dst680Buf;
    std::vector<BYTE>* dst638Buf;
};
static V1817VehCopyMockState g_v1817Copy = {};

static void __fastcall V1817_MockInitStop169D80(void* p) { ++g_v1817Copy.initStopCalls; if (p) memset(p, 0, 0x198); }
static void __fastcall V1817_MockClearStops21A4A0(U64) { ++g_v1817Copy.clearStopsCalls; }

static void __fastcall V1817_MockPushPtr054960(U64 vec, const U64* ptr)
{
    ++g_v1817Copy.pushPtrCalls;
    if (ptr) g_v1817Copy.lastPushedPtr = *ptr;
    if (g_v1817Copy.dst680Buf && ptr) {
        g_v1817Copy.dst680Buf->push_back(*ptr);
        *(U64*)(vec + 0) = (U64)g_v1817Copy.dst680Buf->data();
        *(U64*)(vec + 8) = (U64)(g_v1817Copy.dst680Buf->data() + g_v1817Copy.dst680Buf->size());
    }
}

static void __fastcall V1817_MockAddStop21A5F0(U64, void*) { ++g_v1817Copy.addStopCalls; }

static void __fastcall V1817_MockResize680(U64 vec, U64 n)
{
    ++g_v1817Copy.resize680Calls;
    g_v1817Copy.resize680Vec = vec;
    g_v1817Copy.resize680N = n;
    if (g_v1817Copy.dst680Buf) {
        g_v1817Copy.dst680Buf->assign(static_cast<size_t>(n), 0);
        *(U64*)(vec + 0) = (U64)g_v1817Copy.dst680Buf->data();
        *(U64*)(vec + 8) = (U64)(g_v1817Copy.dst680Buf->data() + g_v1817Copy.dst680Buf->size());
    }
}

static void __fastcall V1817_MockResize638(U64 vec, U64 n)
{
    ++g_v1817Copy.resize638Calls;
    g_v1817Copy.resize638Vec = vec;
    g_v1817Copy.resize638N = n;
    if (g_v1817Copy.dst638Buf) {
        g_v1817Copy.dst638Buf->assign(static_cast<size_t>(n) * 0x198u, 0);
        *(U64*)(vec + 0) = (U64)g_v1817Copy.dst638Buf->data();
        *(U64*)(vec + 8) = (U64)(g_v1817Copy.dst638Buf->data() + g_v1817Copy.dst638Buf->size());
    }
}

static void __fastcall V1817_MockInitDefaults6AF210(U64, U64 stopRec)
{
    ++g_v1817Copy.initDefaultsCalls;
    if (stopRec) memset((void*)(stopRec + 0x20), 1, 9);
}

static void __fastcall V1817_MockCopyHalf1FBA40(U64 dst, U64 src)
{
    ++g_v1817Copy.copyHalfCalls;
    if (dst && src) memcpy((void*)dst, (const void*)src, 0xC8);
}

static void __fastcall V1817_MockLinePut4BDF90(U64, U64 line, U64 dstVeh, U64, U64)
{
    ++g_v1817Copy.linePutCalls;
    g_v1817Copy.linePutLine = line;
    g_v1817Copy.linePutDstVeh = dstVeh;
}

static unsigned char __fastcall V1817_MockHomeTest1C3220(U64, U64)
{
    return 1;
}

static void __fastcall V1817_MockLineStart3DA390(U64, U64)
{
    ++g_v1817Copy.lineStartCalls;
}

static bool SubTest_V1817_GoThereAndVehicleCopy()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    memset(&g_v1817Cargo, 0, sizeof(g_v1817Cargo));
    memset(&g_v1817Copy, 0, sizeof(g_v1817Copy));
    SeedRouteToolsRoutinesForTest();
    TEST_CHECK(RouteTools_Ready());

    WriteAbsJmp12(g_mockExeBuffer + 0x0F6520u, (void*)&V1817_MockWrongCargoDtor);
    WriteAbsJmp12(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, (void*)&V1817_MockRealCargoDtor);
    WriteAbsJmp12(g_mockExeBuffer + 0x169D80u, (void*)&V1817_MockInitStop169D80);
    WriteAbsJmp12(g_mockExeBuffer + 0x21A4A0u, (void*)&V1817_MockClearStops21A4A0);
    WriteAbsJmp12(g_mockExeBuffer + 0x054960u, (void*)&V1817_MockPushPtr054960);
    WriteAbsJmp12(g_mockExeBuffer + 0x21A5F0u, (void*)&V1817_MockAddStop21A5F0);
    WriteAbsJmp12(g_mockExeBuffer + 0x219C00u, (void*)&V1817_MockResize680);
    WriteAbsJmp12(g_mockExeBuffer + 0x46ED00u, (void*)&V1817_MockResize638);
    WriteAbsJmp12(g_mockExeBuffer + 0x6AF210u, (void*)&V1817_MockInitDefaults6AF210);
    WriteAbsJmp12(g_mockExeBuffer + 0x1FBA40u, (void*)&V1817_MockCopyHalf1FBA40);
    WriteAbsJmp12(g_mockExeBuffer + 0x4BDF90u, (void*)&V1817_MockLinePut4BDF90);
    WriteAbsJmp12(g_mockExeBuffer + 0x1C3220u, (void*)&V1817_MockHomeTest1C3220);
    WriteAbsJmp12(g_mockExeBuffer + 0x3DA390u, (void*)&V1817_MockLineStart3DA390);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    BYTE fakeLinesMgr[64] = {};
    *(U64*)(world + WORLD_LINES_OFFSET) = (U64)fakeLinesMgr;

    std::vector<BYTE> srcVeh(VEHICLE_STRUCT_BYTES, 0), dstVeh(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(srcVeh.data() + VEH_ID_OFFSET) = 9101u;
    *(unsigned*)(dstVeh.data() + VEH_ID_OFFSET) = 9102u;
    std::vector<BYTE*> vehList = { srcVeh.data(), dstVeh.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);

    RouteRef srcRef = kNoRef, dstRef = kNoRef;
    TEST_CHECK(Ref_Vehicle((U64)srcVeh.data(), srcRef));
    TEST_CHECK(Ref_Vehicle((U64)dstVeh.data(), dstRef));

    // A. ApplyGoThere (kind=5): calls 0x124C10 twice, 0x0F6520 zero times
    V1817RouteMsg goMsg = {};
    goMsg.kind = 5u; // ROUTE_GO_THERE
    goMsg.object = goMsg.building = goMsg.node = goMsg.subject = kNoRef;
    goMsg.vehicle = dstRef;
    goMsg.posA[0] = 512.0f; goMsg.posA[1] = 12.0f; goMsg.posA[2] = 768.0f;
    TEST_CHECK(RouteTools_ApplyCommand(&goMsg, sizeof(goMsg)));
    TEST_CHECK(g_v1817Cargo.realDtorCalls == 2 && g_v1817Cargo.wrongDtorCalls == 0);
    TEST_CHECK_NEAR(*(float*)(dstVeh.data() + 0x728), 512.0f, 1e-4f);

    // B. ApplyVehicleCopy (kind=10): 2 real stops + 1 trailing depot stop on srcVeh; trailing depot stop on dstVeh
    std::vector<U64> src680 = { 0xAAA1ULL, 0xAAA2ULL, 0xDEAD0001ULL };
    std::vector<BYTE> src638(3u * 0x198u, 0);
    src638[0x00] = 0x11; src638[0xC8] = 0x22; *(U64*)(src638.data() + 0x190) = 0x11112222ULL;
    src638[0x198 + 0x00] = 0x33; src638[0x198 + 0xC8] = 0x44; *(U64*)(src638.data() + 0x198 + 0x190) = 0x33334444ULL;
    *(U64*)(srcVeh.data() + 0x680) = (U64)src680.data();
    *(U64*)(srcVeh.data() + 0x688) = (U64)(src680.data() + src680.size());
    *(U64*)(srcVeh.data() + 0x638) = (U64)src638.data();
    *(U64*)(srcVeh.data() + 0x640) = (U64)(src638.data() + src638.size());
    srcVeh[0x5FD] = 1; // trailing depot stop excluded -> n = 2
    const U64 expectedLinePtr = 0x1122334455667788ULL;
    *(U64*)(srcVeh.data() + 0x650) = expectedLinePtr;

    std::vector<U64> dst680 = { 0xBEEF9999ULL };
    std::vector<BYTE> dst638(0x198u, 0);
    dst680.reserve(8);
    dst638.reserve(8u * 0x198u);
    g_v1817Copy.dst680Buf = &dst680;
    g_v1817Copy.dst638Buf = &dst638;
    *(U64*)(dstVeh.data() + 0x680) = (U64)dst680.data();
    *(U64*)(dstVeh.data() + 0x688) = (U64)(dst680.data() + dst680.size());
    *(U64*)(dstVeh.data() + 0x4F8) = 0xCAFE0001ULL;
    dstVeh[0x5FD] = 1;

    V1817RouteMsg cpMsg = {};
    cpMsg.kind = 10u; // ROUTE_VEHICLE_COPY
    cpMsg.object = srcRef;
    cpMsg.vehicle = dstRef;
    cpMsg.building = cpMsg.node = cpMsg.subject = kNoRef;
    cpMsg.ctrl = 1; // native VehicleCopyTool (0x2CD416..0x2CDA56) must NOT call LINE_START on ctrl
    TEST_CHECK(RouteTools_ApplyCommand(&cpMsg, sizeof(cpMsg)));

    TEST_CHECK(g_v1817Copy.resize680Calls == 1 && g_v1817Copy.resize680Vec == (U64)(dstVeh.data() + 0x680) && g_v1817Copy.resize680N == 2u);
    TEST_CHECK(g_v1817Copy.resize638Calls == 1 && g_v1817Copy.resize638Vec == (U64)(dstVeh.data() + 0x638) && g_v1817Copy.resize638N == 2u);
    TEST_CHECK(g_v1817Copy.initDefaultsCalls == 2);
    TEST_CHECK(g_v1817Copy.copyHalfCalls == 4);
    TEST_CHECK(dst680.size() == 3u && dst680[0] == 0xAAA1ULL && dst680[1] == 0xAAA2ULL && dst680[2] == 0xBEEF9999ULL);
    TEST_CHECK(dst638[0x00] == 0x11 && dst638[0xC8] == 0x22 && *(U64*)(dst638.data() + 0x190) == 0x11112222ULL);
    TEST_CHECK(dst638[0x198 + 0x00] == 0x33 && dst638[0x198 + 0xC8] == 0x44);
    TEST_CHECK(*(U64*)(srcVeh.data() + 0x650) == expectedLinePtr);
    TEST_CHECK(g_v1817Copy.linePutCalls == 1 && g_v1817Copy.linePutLine == expectedLinePtr &&
               g_v1817Copy.linePutDstVeh == (U64)dstVeh.data());
    TEST_CHECK(g_v1817Copy.lineStartCalls == 0);
    TEST_CHECK(g_v1817Cargo.realDtorCalls == 4 && g_v1817Cargo.wrongDtorCalls == 0);

    // C. ApplyVehicleCopy self-copy guard (srcVeh == dstVeh): clean no-op without wiping stops
    V1817RouteMsg selfMsg = cpMsg;
    selfMsg.vehicle = srcRef;
    TEST_CHECK(RouteTools_ApplyCommand(&selfMsg, sizeof(selfMsg)));
    TEST_CHECK(g_v1817Copy.resize680Calls == 1 && g_v1817Copy.resize638Calls == 1 &&
               g_v1817Copy.initDefaultsCalls == 2 && g_v1817Copy.copyHalfCalls == 4 &&
               g_v1817Copy.linePutCalls == 1 && g_v1817Copy.lineStartCalls == 0);
    TEST_CHECK(src638[0x00] == 0x11 && src680[0] == 0xAAA1ULL);
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    g_v1817Copy.dst680Buf = nullptr;
    g_v1817Copy.dst638Buf = nullptr;
    RouteTools_ResetReadyForTest();
    return true;
}

struct V1817JoinModeMockState {
    int calls;
    int seenMode[4];
    BYTE seenAutoSearch;
    bool faultOnCall;
    BYTE* mergedSeg;
};
static V1817JoinModeMockState g_v1817Join = {};

static unsigned char __fastcall V1817_MockJoinEdges564AF0(unsigned long long net, int, int, unsigned char)
{
    ++g_v1817Join.calls;
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    g_v1817Join.seenMode[0] = *(const int*)(world + BUILD_MODE_RUB_OFFSET);
    g_v1817Join.seenMode[1] = *(const int*)(world + BUILD_MODE_USD_OFFSET);
    g_v1817Join.seenMode[2] = *(const int*)(world + BUILD_MODE_B00_OFFSET);
    g_v1817Join.seenMode[3] = *(const int*)(world + BUILD_MODE_B04_OFFSET);
    g_v1817Join.seenAutoSearch = *(const BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET);
    if (g_v1817Join.faultOnCall) {
        RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
    }
    if (g_v1817Join.mergedSeg && net) {
        BYTE** segEnd = *(BYTE***)(net + 0x2B8);
        if (segEnd) {
            *segEnd = g_v1817Join.mergedSeg;
            *(BYTE***)(net + 0x2B8) = segEnd + 1;
        }
        return 1;
    }
    return 0;
}

static V1817RouteMsg MakeV1817JoinHubMsg(const float pos[3], int rub, int usd, int b00, int b04,
                                         BYTE autoSearch, int senderOwner)
{
    V1817RouteMsg m = {};
    m.kind = 8u; // ROUTE_JOIN_HUB
    m.object = m.building = m.node = m.vehicle = m.subject = kNoRef;
    m.building.list  = static_cast<unsigned>(rub);
    m.building.place = usd;
    m.building.check = 0x424D4F44u; // 'BMOD'
    m.node.list      = static_cast<unsigned>(b00);
    m.node.place     = b04;
    m.vehicle.check  = 0x41535243u; // 'ASRC'
    m.vehicle.list   = static_cast<unsigned>(autoSearch);
    m.vehicle.place  = senderOwner;
    memcpy(m.posA, pos, 12);
    return m;
}

static void SetMockBldPosXZ(std::vector<BYTE>& bld, float x, float z)
{
    *(float*)(bld.data() + OBJ_POS_OFFSET) = x;
    *(float*)(bld.data() + OBJ_POS_OFFSET + 8) = z;
}

static bool SubTest_V1817_JoinHubCaptureRoundTrip(BYTE* world, BYTE* roadNet, BYTE* nRoadWest,
                                                  BYTE* e0, BYTE* eMergedCap, BYTE* newSiteCap,
                                                  BYTE** roadSegBuf)
{
    const double rub[2] = { 100000.0, 100000.0 }, usd[2] = { 50000.0, 50000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 0.0f, false, rub, usd);
    Commands_SetSession(COMMANDS_HOST);

    *(BYTE**)(e0 + 0x138) = nullptr;
    *(BYTE***)(roadNet + 0x2B8) = roadSegBuf + 2;
    *(BYTE**)(world + 0xF6F0) = nRoadWest;
    g_mockExeBuffer[0xA9EF51u] = 1; // PRESS_RVA

    // Sender (Host, State 1) BuildMode & autoSearchOffices at capture time
    *(int*)(world + BUILD_MODE_RUB_OFFSET) = 1;
    *(int*)(world + BUILD_MODE_USD_OFFSET) = 0;
    *(int*)(world + BUILD_MODE_B00_OFFSET) = 1;
    *(int*)(world + BUILD_MODE_B04_OFFSET) = 1;
    *(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) = 1;

    RouteTools_JoinHubTool((U64)(uintptr_t)world, 1);
    g_mockExeBuffer[0xA9EF51u] = 0;
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));

    // Flip local BuildMode & autoSearch to opposite values before boundary replay
    *(int*)(world + BUILD_MODE_RUB_OFFSET) = 0;
    *(int*)(world + BUILD_MODE_USD_OFFSET) = 1;
    *(int*)(world + BUILD_MODE_B00_OFFSET) = 0;
    *(int*)(world + BUILD_MODE_B04_OFFSET) = 0;
    *(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) = 0;

    memset(&g_v1817Join, 0, sizeof(g_v1817Join));
    g_v1817Join.mergedSeg = eMergedCap;
    Commands_Boundary(Commands_ApplyEpoch());

    TEST_CHECK(g_v1817Join.calls == 1);
    TEST_CHECK(g_v1817Join.seenMode[0] == 1 && g_v1817Join.seenMode[1] == 0 &&
               g_v1817Join.seenMode[2] == 1 && g_v1817Join.seenMode[3] == 1 &&
               g_v1817Join.seenAutoSearch == 1);
    TEST_CHECK(*(int*)(world + BUILD_MODE_RUB_OFFSET) == 0 && *(int*)(world + BUILD_MODE_USD_OFFSET) == 1 &&
               *(int*)(world + BUILD_MODE_B00_OFFSET) == 0 && *(int*)(world + BUILD_MODE_B04_OFFSET) == 0 &&
               *(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) == 0);
    // PackRouteBuildMode captured TwoStates_LocalState()==1 -> preserved onto newSiteCap even at East X=+250
    TEST_CHECK(TwoStates_GetBuildingOwnerSlot(newSiteCap) == 1);
    Commands_SetSession(COMMANDS_OFF);
    return true;
}

static bool SubTest_V1817_RouteJoinHubBuildModeAndOwnerSync()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    SeedRouteToolsRoutinesForTest();
    InstallJoinHubMockHooks();
    WriteAbsJmp12(g_mockExeBuffer + 0x564AF0u, (void*)&V1817_MockJoinEdges564AF0);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> ctx68(0x100, 0), roadNet(0xB00, 0);
    *(BYTE**)(world + 0x68) = ctx68.data();
    *(BYTE**)(world + 0xF840) = roadNet.data();
    *(int*)(world + 0x140EC) = 1;
    *(BYTE**)(world + 0x140F0) = roadNet.data();

    // Match live 0x2F68C0 (CreateMergedSite): [sitePtr+0x00] is 0/uninitialized while OBJ_POS_OFFSET (+0x350/+0x358) holds (x, z)
    std::vector<BYTE> oldSiteWest(BUILDING_STRUCT_BYTES, 0), oldSiteEast(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> newSiteA(BUILDING_STRUCT_BYTES, 0), newSiteB(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> newSiteC(BUILDING_STRUCT_BYTES, 0), newSiteCap(BUILDING_STRUCT_BYTES, 0);
    SetMockBldPosXZ(oldSiteWest, +300.0f, 400.0f); // West=1 site in East territory
    SetMockBldPosXZ(newSiteA,    +320.0f, 420.0f); // Merged site also in East territory (id==0!)
    SetMockBldPosXZ(oldSiteEast, -300.0f, 400.0f); // East=2 site in West territory
    SetMockBldPosXZ(newSiteB,    -320.0f, 420.0f); // Merged site also in West territory (id==0!)
    SetMockBldPosXZ(newSiteC,    -450.0f, 450.0f); // Fallback senderOwner=2 in West territory
    SetMockBldPosXZ(newSiteCap,  +250.0f, 250.0f); // Capture round-trip Host=1 in East territory
    std::vector<BYTE*> consVec = {
        oldSiteWest.data(), oldSiteEast.data(), newSiteA.data(),
        newSiteB.data(), newSiteC.data(), newSiteCap.data()
    };
    WriteMockVectorHeader(world + WORLD_CONSTRUCTIONS_OFFSET, consVec);

    std::vector<BYTE> nRoad(0x100, 0), nRoadWest(0x100, 0), nA(0x100, 0), nB(0x100, 0);
    std::vector<BYTE> e0(0x200, 0), e1(0x200, 0);
    std::vector<BYTE> eMergedA(0x200, 0), eMergedB(0x200, 0), eMergedC(0x200, 0), eMergedCap(0x200, 0);
    *(BYTE**)(e0.data() + 0x138) = oldSiteWest.data();
    auto wireMerged = [&](std::vector<BYTE>& seg, std::vector<BYTE>& site) {
        *(BYTE**)(seg.data() + 0x20) = nA.data();
        *(BYTE**)(seg.data() + 0x28) = nB.data();
        *(BYTE**)(seg.data() + 0x138) = site.data();
    };
    wireMerged(eMergedA, newSiteA);
    wireMerged(eMergedB, newSiteB);
    wireMerged(eMergedC, newSiteC);
    wireMerged(eMergedCap, newSiteCap);

    const float posEast[3] = { +300.0f, 10.0f, 400.0f };
    const float posWest[3] = { -200.0f, 10.0f, 200.0f };
    std::vector<BYTE*> nodeEdgesEast, nodeEdgesWest;
    InitJoinNodePair(nRoad, posEast, nodeEdgesEast, e0.data(), e1.data());
    InitJoinNodePair(nRoadWest, posWest, nodeEdgesWest, e0.data(), e1.data());
    std::vector<BYTE*> roadNodes = { nRoad.data(), nRoadWest.data() };
    WriteMockVectorHeader(roadNet.data() + 0x298, roadNodes);
    BYTE* roadSegBuf[6] = { e0.data(), e1.data(), nullptr, nullptr, nullptr, nullptr };
    *(BYTE***)(roadNet.data() + 0x2B0) = roadSegBuf;
    *(BYTE***)(roadNet.data() + 0x2B8) = roadSegBuf + 2;
    *(BYTE***)(roadNet.data() + 0x2C0) = roadSegBuf + 6;

    const double rub[2] = { 100000.0, 100000.0 }, usd[2] = { 50000.0, 50000.0 };
    TwoStates_OnSessionJoined(false, COOP_MODE_TWO_STATES, 0.0f, false, rub, usd);
    TwoStates_RegisterBuildingOwner(TwoStates_BuildingPosKey(+300.0f, 400.0f), 1);
    TwoStates_RegisterBuildingOwner(TwoStates_BuildingPosKey(-300.0f, 400.0f), 2);
    TEST_CHECK(TwoStates_GetBuildingOwnerSlot(oldSiteWest.data()) == 1);
    TEST_CHECK(TwoStates_GetBuildingOwnerSlot(oldSiteEast.data()) == 2);

    // 1. [P0-2/P0-3] West=1 site in East zone joined with OPPOSITE senderOwner=2 MUST preserve owner=1 via PosKey
    *(int*)(world + BUILD_MODE_RUB_OFFSET) = 0;
    *(int*)(world + BUILD_MODE_USD_OFFSET) = 0;
    *(int*)(world + BUILD_MODE_B00_OFFSET) = 0;
    *(int*)(world + BUILD_MODE_B04_OFFSET) = 0;
    *(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) = 0;

    memset(&g_v1817Join, 0, sizeof(g_v1817Join));
    g_v1817Join.mergedSeg = eMergedA.data();
    auto msg1 = MakeV1817JoinHubMsg(posEast, 1, 0, 1, 0, 1, 2);
    TEST_CHECK(RouteTools_ApplyCommand(&msg1, sizeof(msg1)));
    TEST_CHECK(g_v1817Join.calls == 1);
    TEST_CHECK(g_v1817Join.seenMode[0] == 1 && g_v1817Join.seenMode[1] == 0 &&
               g_v1817Join.seenMode[2] == 1 && g_v1817Join.seenMode[3] == 0 &&
               g_v1817Join.seenAutoSearch == 1);
    TEST_CHECK(*(int*)(world + BUILD_MODE_RUB_OFFSET) == 0 && *(int*)(world + BUILD_MODE_USD_OFFSET) == 0 &&
               *(int*)(world + BUILD_MODE_B00_OFFSET) == 0 && *(int*)(world + BUILD_MODE_B04_OFFSET) == 0 &&
               *(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) == 0);
    TEST_CHECK(TwoStates_GetBuildingOwnerSlot(newSiteA.data()) == 1);

    // 2. [P0-2/P0-3] East=2 site in West zone joined with OPPOSITE senderOwner=1 MUST preserve owner=2 via PosKey
    *(BYTE**)(e0.data() + 0x138) = oldSiteEast.data();
    *(int*)(world + BUILD_MODE_RUB_OFFSET) = 1;
    *(int*)(world + BUILD_MODE_USD_OFFSET) = 0;
    *(int*)(world + BUILD_MODE_B00_OFFSET) = 1;
    *(int*)(world + BUILD_MODE_B04_OFFSET) = 0;
    *(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) = 1;
    *(BYTE***)(roadNet.data() + 0x2B8) = roadSegBuf + 2;

    memset(&g_v1817Join, 0, sizeof(g_v1817Join));
    g_v1817Join.mergedSeg = eMergedB.data();
    auto msg2 = MakeV1817JoinHubMsg(posEast, 0, 1, 0, 1, 0, 1);
    TEST_CHECK(RouteTools_ApplyCommand(&msg2, sizeof(msg2)));
    TEST_CHECK(g_v1817Join.seenMode[0] == 0 && g_v1817Join.seenMode[1] == 1 &&
               g_v1817Join.seenMode[2] == 0 && g_v1817Join.seenMode[3] == 1 &&
               g_v1817Join.seenAutoSearch == 0);
    TEST_CHECK(*(int*)(world + BUILD_MODE_RUB_OFFSET) == 1 && *(int*)(world + BUILD_MODE_USD_OFFSET) == 0 &&
               *(int*)(world + BUILD_MODE_B00_OFFSET) == 1 && *(int*)(world + BUILD_MODE_B04_OFFSET) == 0 &&
               *(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) == 1);
    TEST_CHECK(TwoStates_GetBuildingOwnerSlot(newSiteB.data()) == 2);

    // 3. No prior site -> falls back to senderOwner=2 even when merged site lies in West zone
    *(BYTE**)(e0.data() + 0x138) = nullptr;
    *(BYTE***)(roadNet.data() + 0x2B8) = roadSegBuf + 2;
    memset(&g_v1817Join, 0, sizeof(g_v1817Join));
    g_v1817Join.mergedSeg = eMergedC.data();
    auto msg3 = MakeV1817JoinHubMsg(posEast, 0, 1, 0, 1, 0, 2);
    TEST_CHECK(RouteTools_ApplyCommand(&msg3, sizeof(msg3)));
    TEST_CHECK(TwoStates_GetBuildingOwnerSlot(newSiteC.data()) == 2);

    // 4. SEH fault inside JoinEdges MUST restore local BuildMode, autoSearch, and SafeSEH depth
    *(BYTE***)(roadNet.data() + 0x2B8) = roadSegBuf + 2;
    memset(&g_v1817Join, 0, sizeof(g_v1817Join));
    g_v1817Join.faultOnCall = true;
    TEST_CHECK(!RouteTools_ApplyCommand(&msg3, sizeof(msg3)));
    TEST_CHECK(*(int*)(world + BUILD_MODE_RUB_OFFSET) == 1 && *(int*)(world + BUILD_MODE_USD_OFFSET) == 0 &&
               *(int*)(world + BUILD_MODE_B00_OFFSET) == 1 && *(int*)(world + BUILD_MODE_B04_OFFSET) == 0 &&
               *(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) == 1);
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);

    // 5. Full PackRouteBuildMode capture -> Commands_Boundary replay round-trip
    TEST_CHECK(SubTest_V1817_JoinHubCaptureRoundTrip(
        world, roadNet.data(), nRoadWest.data(), e0.data(), eMergedCap.data(), newSiteCap.data(), roadSegBuf));

    TwoStates_OnSessionEnded();
    RouteTools_ResetReadyForTest();
    return true;
}

static bool SubTest_V1817_AddBorderStopRelayAndSafeSeh()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);

    // 1. Relay stub contract: CALL_ADD_BORDER_STOP (0x81873A / 0x818A2C) MUST copy r14 (4D 89 F1),
    //    while CALL_INVITE_CITIZENS (0x734FDE..0x735C0E) MUST keep r12 (4D 89 E1).
    struct RelayExpect { unsigned siteRva; BYTE regModRm; unsigned skipImm; };
    const RelayExpect kRelays[] = {
        { 0x81873Au, 0xF1u, 0x1EFu }, // add Soviet border stop -> mov r9, r14
        { 0x818A2Cu, 0xF1u, 0x1EDu }, // add Western border stop -> mov r9, r14
        { 0x818D5Du, 0xE1u, 0x50u  }, // delete stop -> skip 0x50
        { 0x734FDEu, 0xE1u, 0x1CEu }, // invite USD -> mov r9, r12
        { 0x7354DAu, 0xE1u, 0x187u }, // invite tut -> mov r9, r12
        { 0x7356EDu, 0xE1u, 0x1A2u }, // invite RUB -> mov r9, r12
        { 0x735C0Eu, 0xE1u, 0x1FAu }, // invite exp -> mov r9, r12
    };
    void* const fakeTarget = reinterpret_cast<void*>(static_cast<uintptr_t>(0x00007FF712345678ULL));
    for (const auto& exp : kRelays) {
        BYTE stub[32] = {};
        TEST_CHECK(GameCalls_BuildRelayStubForTest(exp.siteRva, fakeTarget, stub));
        TEST_CHECK(stub[0] == 0x4Du && stub[1] == 0x89u && stub[2] == exp.regModRm);
        TEST_CHECK(stub[3] == 0x48u && stub[4] == 0x81u && stub[5] == 0x04u && stub[6] == 0x24u);
        unsigned actualSkip = 0;
        memcpy(&actualSkip, stub + 7, 4);
        TEST_CHECK(actualSkip == exp.skipImm);
        TEST_CHECK(stub[11] == 0xFFu && stub[12] == 0x25u);
        void* actualTarget = nullptr;
        memcpy(&actualTarget, stub + 17, 8);
        TEST_CHECK(actualTarget == fakeTarget);
    }

    // 2. Capture of CALL_ADD_BORDER_STOP with valid r14 vehicle window resets [win+0x264] = -1
    //    when customLine == 0, preserves [win+0x264] when customLine == 1, and safely ignores non-pointer
    //    a[3] = 1/2 (exact CRASH_20261203_124754 regression: WRITE at 0x265 with zero fault/VEH).
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> veh(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> sovBorder(BUILDING_STRUCT_BYTES, 0), westBorder(BUILDING_STRUCT_BYTES, 0);
    *(unsigned*)(veh.data() + VEH_ID_OFFSET) = 9601u;
    *(int*)sovBorder.data() = 9602;
    *(int*)westBorder.data() = 9603;
    std::vector<BYTE*> vehList = { veh.data() };
    std::vector<BYTE*> bldList = { sovBorder.data(), westBorder.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldList);
    *(BYTE**)(world + WORLD_SOVIET_BORDER_BLD_OFF) = sovBorder.data();
    *(BYTE**)(world + WORLD_WESTERN_BORDER_BLD_OFF) = westBorder.data();

    Commands_SetSession(COMMANDS_HOST);
    std::vector<BYTE> vehWin(0x300, 0);
    *(int*)(vehWin.data() + 0x264) = 3;
    veh[VEH_CUSTOM_LINE_FLAG_OFF] = 0;

    unsigned long long argsValid[7] = {
        reinterpret_cast<U64>(veh.data()),
        reinterpret_cast<U64>(sovBorder.data()),
        static_cast<U64>(static_cast<unsigned>(-1)),
        reinterpret_cast<U64>(vehWin.data()),
        0, 0, 0
    };
    unsigned long long outRet = 0;
    TEST_CHECK(GameCalls_RunSiteForTest(0x81873Au, argsValid, &outRet));
    TEST_CHECK(outRet == 0x1EFu);
    TEST_CHECK(*(int*)(vehWin.data() + 0x264) == -1);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));

    // customLine == 1: must NOT clobber [win+0x264]
    *(int*)(vehWin.data() + 0x264) = 4;
    veh[VEH_CUSTOM_LINE_FLAG_OFF] = 1;
    TEST_CHECK(GameCalls_RunSiteForTest(0x81873Au, argsValid, &outRet));
    TEST_CHECK(*(int*)(vehWin.data() + 0x264) == 4);

    // Regression guard: non-pointer a[3] = 1 (Soviet) and a[3] = 2 (Western) must NEVER fault
    veh[VEH_CUSTOM_LINE_FLAG_OFF] = 0;
    unsigned long long argsBadSov[7] = {
        reinterpret_cast<U64>(veh.data()), reinterpret_cast<U64>(sovBorder.data()), 0, 1ULL, 0, 0, 0
    };
    unsigned long long argsBadWest[7] = {
        reinterpret_cast<U64>(veh.data()), reinterpret_cast<U64>(westBorder.data()), 0, 2ULL, 0, 0, 0
    };
    TEST_CHECK(GameCalls_RunSiteForTest(0x81873Au, argsBadSov, &outRet));
    TEST_CHECK(outRet == 0x1EFu);
    TEST_CHECK(GameCalls_RunSiteForTest(0x818A2Cu, argsBadWest, &outRet));
    TEST_CHECK(outRet == 0x1EDu);

    Commands_SetSession(COMMANDS_OFF);
    return true;
}

struct DiagLogCaptureEntry_Audit {
    std::string cat;
    std::string body;
};

struct DiagLogCaptureGuard_Audit {
    std::vector<DiagLogCaptureEntry_Audit> entries;
    static void Callback(const char* cat, const char* body, void* ctx)
    {
        auto* self = static_cast<DiagLogCaptureGuard_Audit*>(ctx);
        if (self) {
            self->entries.push_back({ cat ? cat : "", body ? body : "" });
        }
    }
    DiagLogCaptureGuard_Audit() { DiagLog_SetPrintfTestSinkForTest(&Callback, this); }
    ~DiagLogCaptureGuard_Audit() { DiagLog_SetPrintfTestSinkForTest(nullptr, nullptr); }
    DiagLogCaptureGuard_Audit(const DiagLogCaptureGuard_Audit&) = delete;
    DiagLogCaptureGuard_Audit& operator=(const DiagLogCaptureGuard_Audit&) = delete;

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

struct V1817ExtCargoState {
    bool faultDtor;
    bool faultRefresh;
    bool faultOpNew;
    bool failLinkAlloc;
    bool faultBackRef;
    bool faultRevert;
    int revertPartnerCalls;
    int revertIdxCalls;
    int backRefCalls;
    int lastCopiedVec1Int;
    U64 lastBackRefVecAddr;
    std::vector<U64>* backRefBacking;
    std::vector<BYTE>* copiedVec0Backing;
    BYTE* addStationSrcBld;
    BYTE* addStationLinkPtr;
};
static V1817ExtCargoState g_v1817ExtCargo = {};

static void __fastcall V1817_ExtCargoDtor(U64 at, U64 arg2)
{
    if (g_v1817ExtCargo.faultDtor) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
    V1817_MockRealCargoDtor(at, arg2);
}

static U64 __fastcall V1817_ExtCargoCopy(U64 dst, U64 src)
{
    if (dst && src) {
        memcpy((void*)dst, (const void*)src, 0xC8);
        // Inspect live stand-in vec[1] (+0x38) and deep-copy vec[0] (+0x08) into persistent backing
        // so ReadHalf() after CargoSettings_ApplyCommand returns never touches freed stand-in storage.
        const U64 v1Beg = *(const U64*)(src + 0x38);
        const U64 v1End = *(const U64*)(src + 0x40);
        if (v1Beg && v1End >= v1Beg + 4) {
            g_v1817ExtCargo.lastCopiedVec1Int = *(const int*)v1Beg;
        }
        const U64 v0Beg = *(const U64*)(src + 0x08);
        const U64 v0End = *(const U64*)(src + 0x10);
        static const unsigned kAllVecOffs[7] = { 0x08, 0x38, 0x50, 0x68, 0x80, 0x98, 0xB0 };
        for (unsigned off : kAllVecOffs) {
            memset((BYTE*)dst + off, 0, 24);
        }
        if (g_v1817ExtCargo.copiedVec0Backing && v0Beg && v0End > v0Beg && (v0End - v0Beg) <= 256) {
            const size_t nBytes = static_cast<size_t>(v0End - v0Beg);
            g_v1817ExtCargo.copiedVec0Backing->assign((const BYTE*)v0Beg, (const BYTE*)v0Beg + nBytes);
            WriteMockVectorHeader((BYTE*)dst + 0x08, *g_v1817ExtCargo.copiedVec0Backing);
        }
    }
    ++g_v1817Cargo.copyCalls;
    return dst;
}

static void __fastcall V1817_ExtCargoRefresh(U64, U64)
{
    if (g_v1817ExtCargo.faultRefresh) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
}

static U64 __fastcall V1817_ExtCargoOpNew(U64 sz)
{
    if (g_v1817ExtCargo.faultOpNew) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
    if (sz == 0x18 && g_v1817ExtCargo.failLinkAlloc) return 0;
    return V1817_MockOpNew(sz);
}

static void __fastcall V1817_ExtVecPtrPush(U64 vecAddr, const U64* val)
{
    if (g_v1817ExtCargo.faultBackRef) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
    ++g_v1817ExtCargo.backRefCalls;
    g_v1817ExtCargo.lastBackRefVecAddr = vecAddr;
    if (g_v1817ExtCargo.backRefBacking && val) {
        g_v1817ExtCargo.backRefBacking->push_back(*val);
        WriteMockVectorHeader((BYTE*)vecAddr, *g_v1817ExtCargo.backRefBacking);
    }
}

static U64 __fastcall V1817_ExtAddStationNative(U64)
{
    if (g_v1817ExtCargo.addStationSrcBld && g_v1817ExtCargo.addStationLinkPtr && g_v1817Cargo.linkVecBacking) {
        g_v1817Cargo.linkVecBacking->push_back(g_v1817ExtCargo.addStationLinkPtr);
        WriteMockVectorHeader(g_v1817ExtCargo.addStationSrcBld + 0xD38, *g_v1817Cargo.linkVecBacking);
    }
    return 1;
}

static void __fastcall V1817_ExtRemovePartner(U64, U64, U64)
{
    if (g_v1817ExtCargo.faultRevert) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
    ++g_v1817ExtCargo.revertPartnerCalls;
}

static void __fastcall V1817_ExtRemoveLinkIdx(U64, U64, int)
{
    if (g_v1817ExtCargo.faultRevert) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
    ++g_v1817ExtCargo.revertIdxCalls;
    if (g_v1817Cargo.linkVecBacking && !g_v1817Cargo.linkVecBacking->empty()) {
        g_v1817Cargo.linkVecBacking->pop_back();
        if (g_v1817ExtCargo.addStationSrcBld) {
            WriteMockVectorHeader(g_v1817ExtCargo.addStationSrcBld + 0xD38, *g_v1817Cargo.linkVecBacking);
        }
    }
}

static bool SubTest_V1817_CargoEdgeCasesAndLogs()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    memset(&g_v1817Cargo, 0, sizeof(g_v1817Cargo));
    memset(&g_v1817ExtCargo, 0, sizeof(g_v1817ExtCargo));
    DiagLogCaptureGuard_Audit logs;

    const unsigned char sigDestroy[27] = {
        0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x33, 0xff,
        0x48, 0x8b, 0x89, 0xb0, 0x00, 0x00, 0x00, 0x48, 0x85, 0xc9, 0x74, 0x2c
    };
    const unsigned char sigCopy[16]    = { 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0xc7, 0x44, 0x24, 0x20, 0xfe };
    const unsigned char sigRefresh[16] = { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x54, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48 };
    memcpy(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, sigDestroy, sizeof(sigDestroy));
    memcpy(g_mockExeBuffer + 0x21FBF0u, sigCopy, 16);
    memcpy(g_mockExeBuffer + 0x4BFC10u, sigRefresh, 16);
    TEST_CHECK(CargoSettings_CheckReadyForTest());

    WriteAbsJmp12(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, (void*)&V1817_ExtCargoDtor);
    WriteAbsJmp12(g_mockExeBuffer + 0x21FBF0u, (void*)&V1817_ExtCargoCopy);
    WriteAbsJmp12(g_mockExeBuffer + 0x4BFC10u, (void*)&V1817_ExtCargoRefresh);
    WriteAbsJmp12(g_mockExeBuffer + RVA_OPERATOR_NEW, (void*)&V1817_ExtCargoOpNew);
    WriteAbsJmp12(g_mockExeBuffer + RVA_STD_DEALLOCATE, (void*)&V1817_MockDealloc001A90);
    WriteAbsJmp12(g_mockExeBuffer + RVA_CARGO_RECORD_CTOR, (void*)&V1817_MockRecCtor);
    WriteAbsJmp12(g_mockExeBuffer + RVA_VEC_LINK_PUSH_BACK, (void*)&V1817_MockVecLinkPush);
    WriteAbsJmp12(g_mockExeBuffer + RVA_VEC_PTR_PUSH_BACK, (void*)&V1817_ExtVecPtrPush);
    WriteAbsJmp12(g_mockExeBuffer + 0x2D36D0u, (void*)&V1817_ExtAddStationNative);
    WriteAbsJmp12(g_mockExeBuffer + RVA_REMOVE_PARTNER_LINK, (void*)&V1817_ExtRemovePartner);
    WriteAbsJmp12(g_mockExeBuffer + RVA_REMOVE_LINK_BY_INDEX, (void*)&V1817_ExtRemoveLinkIdx);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE, 0);
    strcpy_s((char*)resTable.data(), 32, "steel");
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET)     = resTable.data();
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 8) = resTable.data() + resTable.size();

    std::vector<BYTE> bldTypeFork(0x400, 0), bldTypeDist(0x400, 0);
    *(int*)(bldTypeFork.data() + 0x368) = 0x2D;
    *(int*)(bldTypeDist.data() + 0x368) = 0x11;
    std::vector<BYTE> srcFork(BUILDING_STRUCT_BYTES, 0), srcDist(BUILDING_STRUCT_BYTES, 0), dstWh(BUILDING_STRUCT_BYTES, 0);
    *(int*)srcFork.data() = 8501; *(BYTE**)(srcFork.data() + 0x318) = bldTypeFork.data();
    *(int*)srcDist.data() = 8502; *(BYTE**)(srcDist.data() + 0x318) = bldTypeDist.data();
    *(int*)dstWh.data()   = 8503;
    *(float*)(srcFork.data() + OBJ_POS_OFFSET) = -200.0f;
    *(float*)(srcDist.data() + OBJ_POS_OFFSET) = +200.0f;
    std::vector<BYTE*> blds = { srcFork.data(), srcDist.data(), dstWh.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, blds);

    std::vector<BYTE> veh(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(veh.data() + VEH_ID_OFFSET) = 8510u;
    std::vector<BYTE> stopRecs(0x198u, 0);
    *(BYTE**)(veh.data() + 0x638) = stopRecs.data();
    *(BYTE**)(veh.data() + 0x640) = stopRecs.data() + stopRecs.size();
    BYTE fakeLine[32] = {}, fakeLinesMgr[32] = {};
    *(BYTE**)(veh.data() + 0x650) = fakeLine;
    *(BYTE**)(world + WORLD_LINES_OFFSET) = fakeLinesMgr;
    std::vector<BYTE*> vehs = { veh.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehs);

    RouteRef forkRef = kNoRef, distRef = kNoRef, dstRef = kNoRef, vehRef = kNoRef;
    TEST_CHECK(Ref_Building((U64)srcFork.data(), forkRef));
    TEST_CHECK(Ref_Building((U64)srcDist.data(), distRef));
    TEST_CHECK(Ref_Building((U64)dstWh.data(), dstRef));
    TEST_CHECK(Ref_Vehicle((U64)veh.data(), vehRef));

    std::vector<BYTE*> forkLinks, distLinks;
    std::vector<U64> backRefD78, backRefD90;
    std::vector<BYTE> copiedVec0;
    forkLinks.reserve(8); distLinks.reserve(8);
    backRefD78.reserve(8); backRefD90.reserve(8);
    copiedVec0.reserve(64);
    g_v1817ExtCargo.copiedVec0Backing = &copiedVec0;

    // 1. EnsurePartnerBackRef subType==0x2D (+0xD78) + link_created INFO + half==1 & vec[1] roundtrip
    g_v1817Cargo.linkVecBacking = &forkLinks;
    g_v1817ExtCargo.backRefBacking = &backRefD78;
    auto pktFork = BuildV1817CargoLinkPacket(forkRef, dstRef, 1, 0, (U64)resTable.data(), 1, 1, 77);
    TEST_CHECK(CargoSettings_ApplyCommand(pktFork.data(), pktFork.size()));
    TEST_CHECK(g_v1817ExtCargo.lastCopiedVec1Int == 77);
    TEST_CHECK(g_v1817ExtCargo.backRefCalls == 1 &&
               g_v1817ExtCargo.lastBackRefVecAddr == (U64)(dstWh.data() + 0xD78u));
    TEST_CHECK(logs.HasMatch("INFO", "[CARGO] link_created src=#0 dst=#2 rec=0 active=1"));

    // 2. EnsurePartnerBackRef subType!=0x2D (+0xD90) + deduplication when already present
    g_v1817Cargo.linkVecBacking = &distLinks;
    g_v1817ExtCargo.backRefBacking = &backRefD90;
    auto pktDist = BuildV1817CargoLinkPacket(distRef, dstRef, 1, 0, (U64)resTable.data(), 1, 0, 0);
    TEST_CHECK(CargoSettings_ApplyCommand(pktDist.data(), pktDist.size()));
    TEST_CHECK(g_v1817ExtCargo.backRefCalls == 2 &&
               g_v1817ExtCargo.lastBackRefVecAddr == (U64)(dstWh.data() + 0xD90u));
    // Re-applying with existing link does not push duplicate back-ref
    TEST_CHECK(CargoSettings_ApplyCommand(pktDist.data(), pktDist.size()));
    TEST_CHECK(g_v1817ExtCargo.backRefCalls == 2);

    // 3. EnsurePartnerBackRef SEH fault emits op=back_ref and keeps SafeSEH depth==0
    std::vector<BYTE*> forkLinks2;
    forkLinks2.reserve(4);
    WriteMockVectorHeader(srcFork.data() + 0xD38, forkLinks2);
    g_v1817Cargo.linkVecBacking = &forkLinks2;
    backRefD78.clear();
    WriteMockVectorHeader(dstWh.data() + 0xD78, backRefD78);
    g_v1817ExtCargo.faultBackRef = true;
    TEST_CHECK(CargoSettings_ApplyCommand(pktFork.data(), pktFork.size()));
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    TEST_CHECK(logs.HasMatch("WARN", "[CARGO] seh_fault op=back_ref kind=1 rec=0 half=0 SEH fault 0xC0000005"));
    g_v1817ExtCargo.faultBackRef = false;

    // 4. Natives SEH fault (op=replace) & Refresh SEH fault (op=refresh)
    g_v1817ExtCargo.faultDtor = true;
    TEST_CHECK(!CargoSettings_ApplyCommand(pktFork.data(), pktFork.size()));
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    TEST_CHECK(logs.HasMatch("WARN", "[CARGO] seh_fault op=replace kind=1 rec=0 half=1 SEH fault 0xC0000005"));
    g_v1817ExtCargo.faultDtor = false;

    g_v1817ExtCargo.faultRefresh = true;
    auto pktVehStop = BuildV1817CargoLinkPacket(vehRef, kNoRef, 1, 0, (U64)resTable.data(), 0, 0, 0);
    TEST_CHECK(!CargoSettings_ApplyCommand(pktVehStop.data(), pktVehStop.size()));
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    TEST_CHECK(logs.HasMatch("WARN", "[CARGO] seh_fault op=refresh kind=0 rec=0 half=0 SEH fault 0xC0000005"));
    g_v1817ExtCargo.faultRefresh = false;

    // 5. CreateBuildingLinkNative OOM (opNew(0x18)==0 -> freedLink=0), SEH fault (op=create_link), & missing RVA
    forkLinks2.clear();
    WriteMockVectorHeader(srcFork.data() + 0xD38, forkLinks2);
    g_v1817ExtCargo.failLinkAlloc = true;
    TEST_CHECK(!CargoSettings_ApplyCommand(pktFork.data(), pktFork.size()));
    TEST_CHECK(logs.HasMatch("WARN", "[CARGO] link_oom") && logs.HasMatch("WARN", "freedLink=0"));
    g_v1817ExtCargo.failLinkAlloc = false;

    g_v1817ExtCargo.faultOpNew = true;
    TEST_CHECK(!CargoSettings_ApplyCommand(pktFork.data(), pktFork.size()));
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    TEST_CHECK(logs.HasMatch("WARN", "[CARGO] seh_fault op=create_link kind=1 rec=0 half=1 SEH fault 0xC0000005"));
    g_v1817ExtCargo.faultOpNew = false;

    const BYTE savedOpNewByte = g_mockExeBuffer[RVA_OPERATOR_NEW];
    g_mockExeBuffer[RVA_OPERATOR_NEW] = 0;
    TEST_CHECK(!CargoSettings_ApplyCommand(pktFork.data(), pktFork.size()));
    g_mockExeBuffer[RVA_OPERATOR_NEW] = savedOpNewByte;

    // 6. Smoke submit + read-back roundtrip (BuildingLink & VehicleStop, deep-copied vec[0] safe under ASan),
    // verifying KIND_LINK writes RECORD_TAIL_190 float thresholds while KIND_STOP preserves stop+0x190 (GoThere marker).
    Commands_SetSession(COMMANDS_HOST);
    const U64 kGoThereSentinel = reinterpret_cast<U64>(g_mockExeBuffer + 0xA9F770u);
    *reinterpret_cast<U64*>(stopRecs.data() + 0x190) = kGoThereSentinel;
    TEST_CHECK(CargoSettings_SubmitSmokeBuildingLink((U64)srcFork.data(), (U64)dstWh.data(), true, true, true));
    TEST_CHECK(CargoSettings_SubmitSmokeVehicleStop((U64)veh.data(), 0u, true, true));
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    unsigned char flag = 0;
    unsigned v0cnt = 0;
    TEST_CHECK(CargoSettings_ReadSmokeHalfState(1, (U64)srcFork.data(), (U64)dstWh.data(), 0u, &flag, &v0cnt));
    TEST_CHECK(flag == 1u && v0cnt == 1u);
    TEST_CHECK(g_v1817Cargo.lastAllocRec != nullptr &&
               *reinterpret_cast<U64*>(g_v1817Cargo.lastAllocRec + 0x190) == 0x3F0000003E800000ULL);
    TEST_CHECK(CargoSettings_ReadSmokeHalfState(0, (U64)veh.data(), 0ULL, 0u, &flag, &v0cnt));
    TEST_CHECK(flag == 1u && v0cnt == 1u);
    TEST_CHECK(*reinterpret_cast<U64*>(stopRecs.data() + 0x190) == kGoThereSentinel);

    TEST_CHECK(CargoSettings_SubmitSmokeVehicleStop((U64)veh.data(), 0u, false, false));
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(CargoSettings_ReadSmokeHalfState(0, (U64)veh.data(), 0ULL, 0u, &flag, &v0cnt));
    TEST_CHECK(flag == 0u && v0cnt == 0u);
    TEST_CHECK(*reinterpret_cast<U64*>(stopRecs.data() + 0x190) == kGoThereSentinel);

    // 7. RunAddStationTool capture + RevertLocalAddedLink (normal & TwoStates block & SEH fault op=revert_link)
    std::vector<BYTE> addedRec(0x198u, 0), addedLink(0x18u, 0);
    addedLink[0] = 1;
    *(BYTE**)(addedLink.data() + 0x08) = dstWh.data();
    *(BYTE**)(addedLink.data() + 0x10) = addedRec.data();
    forkLinks2.clear();
    WriteMockVectorHeader(srcFork.data() + 0xD38, forkLinks2);
    g_v1817ExtCargo.addStationSrcBld = srcFork.data();
    g_v1817ExtCargo.addStationLinkPtr = addedLink.data();
    *(BYTE**)(world + 0xD338) = srcFork.data();
    (void)CargoSettings_AddStationTool((U64)world);
    TEST_CHECK(g_v1817ExtCargo.revertPartnerCalls == 1 && g_v1817ExtCargo.revertIdxCalls == 1);
    TEST_CHECK(forkLinks2.empty());
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());

    // Foreign building in TwoStates is reverted and NOT submitted; SEH fault in revert logs op=revert_link
    const double rub[2] = { 100000.0, 100000.0 }, usd[2] = { 50000.0, 50000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 0.0f, false, rub, usd); // local=1 (West)
    distLinks.clear();
    WriteMockVectorHeader(srcDist.data() + 0xD38, distLinks);
    g_v1817Cargo.linkVecBacking = &distLinks;
    g_v1817ExtCargo.addStationSrcBld = srcDist.data();
    *(BYTE**)(world + 0xD338) = srcDist.data(); // East (+200) -> foreign to West!
    g_v1817ExtCargo.faultRevert = true;
    (void)CargoSettings_AddStationTool((U64)world);
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    TEST_CHECK(logs.HasMatch("WARN", "[CARGO] seh_fault op=revert_link kind=1 rec=0 half=0 SEH fault 0xC0000005"));
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    g_v1817ExtCargo.faultRevert = false;
    g_v1817Cargo.linkVecBacking = nullptr;
    g_v1817ExtCargo.backRefBacking = nullptr;
    g_v1817ExtCargo.copiedVec0Backing = nullptr;
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    CargoSettings_ResetReadyForTest();
    return true;
}

struct V1817ExtRouteState {
    bool faultGoInit;
    bool faultCopyHalf;
    bool faultSquare;
    int squareCalls;
    int squareSeenMode[4];
    BYTE squareSeenAuto;
    U64 copyToolTargetVeh;
};
static V1817ExtRouteState g_v1817ExtRoute = {};

static void __fastcall V1817_ExtInitStop169D80(void* p)
{
    if (g_v1817ExtRoute.faultGoInit) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
    V1817_MockInitStop169D80(p);
}

static void __fastcall V1817_ExtCopyHalf1FBA40(U64 dst, U64 src)
{
    if (g_v1817ExtRoute.faultCopyHalf) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
    V1817_MockCopyHalf1FBA40(dst, src);
}

static U64 __fastcall V1817_ExtSecondRoadTool(U64 world, U64, U64)
{
    ++g_v1817ExtRoute.squareCalls;
    g_v1817ExtRoute.squareSeenMode[0] = *(const int*)(world + BUILD_MODE_RUB_OFFSET);
    g_v1817ExtRoute.squareSeenMode[1] = *(const int*)(world + BUILD_MODE_USD_OFFSET);
    g_v1817ExtRoute.squareSeenMode[2] = *(const int*)(world + BUILD_MODE_B00_OFFSET);
    g_v1817ExtRoute.squareSeenMode[3] = *(const int*)(world + BUILD_MODE_B04_OFFSET);
    g_v1817ExtRoute.squareSeenAuto = *(const BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET);
    if (g_v1817ExtRoute.faultSquare) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
    return 0;
}

static U64 __fastcall V1817_ExtVehCopyToolCapture(U64 world)
{
    if (g_v1817ExtRoute.copyToolTargetVeh) {
        (void)RouteTools_DepotMark(world, g_v1817ExtRoute.copyToolTargetVeh, 0, 0, 0, 0, 0);
    }
    return 0;
}

static bool SubTest_V1817_RouteToolsEdgeCasesAndLogs()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    memset(&g_v1817Cargo, 0, sizeof(g_v1817Cargo));
    memset(&g_v1817Copy, 0, sizeof(g_v1817Copy));
    memset(&g_v1817ExtRoute, 0, sizeof(g_v1817ExtRoute));
    DiagLogCaptureGuard_Audit logs;

    SeedRouteToolsRoutinesForTest();
    TEST_CHECK(RouteTools_Ready());
    InstallJoinHubMockHooks();
    WriteAbsJmp12(g_mockExeBuffer + 0x564AF0u, (void*)&V1817_MockJoinEdges564AF0);
    WriteAbsJmp12(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, (void*)&V1817_MockRealCargoDtor);
    WriteAbsJmp12(g_mockExeBuffer + 0x169D80u, (void*)&V1817_ExtInitStop169D80);
    WriteAbsJmp12(g_mockExeBuffer + 0x21A4A0u, (void*)&V1817_MockClearStops21A4A0);
    WriteAbsJmp12(g_mockExeBuffer + 0x054960u, (void*)&V1817_MockPushPtr054960);
    WriteAbsJmp12(g_mockExeBuffer + 0x21A5F0u, (void*)&V1817_MockAddStop21A5F0);
    WriteAbsJmp12(g_mockExeBuffer + 0x219C00u, (void*)&V1817_MockResize680);
    WriteAbsJmp12(g_mockExeBuffer + 0x46ED00u, (void*)&V1817_MockResize638);
    WriteAbsJmp12(g_mockExeBuffer + 0x6AF210u, (void*)&V1817_MockInitDefaults6AF210);
    WriteAbsJmp12(g_mockExeBuffer + 0x1FBA40u, (void*)&V1817_ExtCopyHalf1FBA40);
    WriteAbsJmp12(g_mockExeBuffer + 0x4BDF90u, (void*)&V1817_MockLinePut4BDF90);
    WriteAbsJmp12(g_mockExeBuffer + 0x3EE750u, (void*)&V1817_ExtSecondRoadTool);
    WriteAbsJmp12(g_mockExeBuffer + 0x2CD2E0u, (void*)&V1817_ExtVehCopyToolCapture);
    g_mockExeBuffer[0x42FC30u] = 0xC3; // ret for DEPOT_MARK after RouteTools_Ready() cached

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    BYTE fakeLinesMgr[64] = {};
    *(U64*)(world + WORLD_LINES_OFFSET) = (U64)fakeLinesMgr;

    std::vector<BYTE> srcVeh(VEHICLE_STRUCT_BYTES, 0), dstVeh(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(srcVeh.data() + VEH_ID_OFFSET) = 9301u;
    *(unsigned*)(dstVeh.data() + VEH_ID_OFFSET) = 9302u;
    std::vector<BYTE*> vehList = { srcVeh.data(), dstVeh.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);
    RouteRef srcRef = kNoRef, dstRef = kNoRef;
    TEST_CHECK(Ref_Vehicle((U64)srcVeh.data(), srcRef));
    TEST_CHECK(Ref_Vehicle((U64)dstVeh.data(), dstRef));

    // 1. ApplyGoThere: missing vehicle + SEH fault + RouteTools_SubmitSmokeGoThere
    V1817RouteMsg goMsg = {};
    goMsg.kind = 5u;
    goMsg.object = goMsg.building = goMsg.node = goMsg.vehicle = goMsg.subject = kNoRef;
    TEST_CHECK(!RouteTools_ApplyCommand(&goMsg, sizeof(goMsg)));

    goMsg.vehicle = dstRef;
    g_v1817ExtRoute.faultGoInit = true;
    TEST_CHECK(!RouteTools_ApplyCommand(&goMsg, sizeof(goMsg)));
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    TEST_CHECK(logs.HasMatch("WARN", "[ROUTE] go_there replay SEH fault 0xC0000005"));
    g_v1817ExtRoute.faultGoInit = false;

    Commands_SetSession(COMMANDS_HOST);
    const float goPos[3] = { 120.0f, 5.0f, -80.0f };
    TEST_CHECK(RouteTools_SubmitSmokeGoThere((U64)dstVeh.data(), goPos));
    TEST_CHECK(!RouteTools_SubmitSmokeGoThere(0x1234ULL, goPos));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK_NEAR(*(float*)(dstVeh.data() + 0x728), 120.0f, 1e-4f);

    // 2. ApplyVehicleCopy edge cases: n==0, src680 > src638 clamp, dst 0x5FD==1 empty 0x680 clears 0x5FD, 0x698 clamp, SEH fault, logs
    std::vector<U64> dst680;
    std::vector<BYTE> dst638;
    dst680.reserve(8);
    dst638.reserve(8u * 0x198u);
    g_v1817Copy.dst680Buf = &dst680;
    g_v1817Copy.dst638Buf = &dst638;
    dstVeh[0x5FD] = 1; // empty dst680 -> savedDepotStop==0 MUST clear +0x5FD to 0!
    *(int*)(dstVeh.data() + 0x698) = 9;

    V1817RouteMsg cpMsg = {};
    cpMsg.kind = 10u;
    cpMsg.object = srcRef;
    cpMsg.vehicle = dstRef;
    cpMsg.building = cpMsg.node = cpMsg.subject = kNoRef;
    TEST_CHECK(RouteTools_ApplyCommand(&cpMsg, sizeof(cpMsg)));
    TEST_CHECK(g_v1817Copy.resize680N == 0u && dstVeh[0x5FD] == 0 && *(int*)(dstVeh.data() + 0x698) == -1);
    TEST_CHECK(logs.HasMatch("INFO", "[ROUTE] veh_copy src=#0 dst=#1 n=0 depotStop=0 self=0"));

    // src680 has 4 ptrs while src638 only has 2 records -> clamped to n=2 (no OOB read!)
    std::vector<U64> src680 = { 0x1111ULL, 0x2222ULL, 0x3333ULL, 0x4444ULL };
    std::vector<BYTE> src638(2u * 0x198u, 0);
    *(U64*)(srcVeh.data() + 0x680) = (U64)src680.data();
    *(U64*)(srcVeh.data() + 0x688) = (U64)(src680.data() + src680.size());
    *(U64*)(srcVeh.data() + 0x638) = (U64)src638.data();
    *(U64*)(srcVeh.data() + 0x640) = (U64)(src638.data() + src638.size());
    *(int*)(dstVeh.data() + 0x698) = 7;
    TEST_CHECK(RouteTools_ApplyCommand(&cpMsg, sizeof(cpMsg)));
    TEST_CHECK(g_v1817Copy.resize680N == 2u && *(int*)(dstVeh.data() + 0x698) == 1);
    TEST_CHECK(logs.HasMatch("INFO", "[ROUTE] veh_copy src=#0 dst=#1 n=2 depotStop=0 self=0"));

    // Self-copy emits self=1
    V1817RouteMsg selfCp = cpMsg;
    selfCp.vehicle = srcRef;
    TEST_CHECK(RouteTools_ApplyCommand(&selfCp, sizeof(selfCp)));
    TEST_CHECK(logs.HasMatch("INFO", "[ROUTE] veh_copy src=#0 dst=#0 n=0 depotStop=0 self=1"));

    // SEH fault inside 0x1FBA40 -> SafeSEH depth==0 + WARN log
    g_v1817ExtRoute.faultCopyHalf = true;
    TEST_CHECK(!RouteTools_ApplyCommand(&cpMsg, sizeof(cpMsg)));
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    TEST_CHECK(logs.HasMatch("WARN", "[ROUTE] vehicle_copy replay SEH fault 0xC0000005"));
    g_v1817ExtRoute.faultCopyHalf = false;

    // 3. RouteTools_VehicleCopyTool capture: self-copy ignored, foreign blocked in TwoStates, valid submitted
    const double rub[2] = { 100000.0, 100000.0 }, usd[2] = { 50000.0, 50000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 0.0f, false, rub, usd);
    TwoStates_RegisterVehicleOwner(9301, 1);
    TwoStates_RegisterVehicleOwner(9302, 2); // foreign to Host(1)
    *(BYTE**)(world + 0xD338) = srcVeh.data();
    g_mockExeBuffer[0xA9EF51u] = 1; // PRESS_RVA
    g_v1817ExtRoute.copyToolTargetVeh = (U64)srcVeh.data(); // self-copy
    (void)RouteTools_VehicleCopyTool((U64)world);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    g_v1817ExtRoute.copyToolTargetVeh = (U64)dstVeh.data(); // foreign
    (void)RouteTools_VehicleCopyTool((U64)world);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    TwoStates_RegisterVehicleOwner(9302, 1); // now owned by Host(1)
    (void)RouteTools_VehicleCopyTool((U64)world);
    g_mockExeBuffer[0xA9EF51u] = 0;
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());

    // 4. ApplyJoinHub P1 #3 regressions: stale high sitePtr on e0 -> e1 site, planned seg owner preservation, NaN site, logs
    RoadSync_ClearPlannedSegments();
    std::vector<BYTE> ctx68(0x100, 0), roadNet(0xB00, 0), railNet(0xB00, 0);
    *(BYTE**)(world + 0x68) = ctx68.data();
    *(BYTE**)(world + 0xF840) = roadNet.data();
    *(BYTE**)(world + 0xF9A8) = railNet.data();
    *(int*)(world + 0x140EC) = 2;
    *(BYTE**)(world + 0x140F0) = roadNet.data();
    *(BYTE**)(world + 0x140F0 + 0x50) = railNet.data();

    std::vector<BYTE> e1SiteEast(BUILDING_STRUCT_BYTES, 0), mergedSiteE1(BUILDING_STRUCT_BYTES, 0), nanSite(BUILDING_STRUCT_BYTES, 0);
    SetMockBldPosXZ(e1SiteEast, -350.0f, 350.0f);
    SetMockBldPosXZ(mergedSiteE1, -360.0f, 360.0f);
    *(float*)(nanSite.data() + OBJ_POS_OFFSET) = std::numeric_limits<float>::quiet_NaN();
    *(float*)(nanSite.data() + OBJ_POS_OFFSET + 8) = 100.0f;
    TwoStates_RegisterBuildingOwner(TwoStates_BuildingPosKey(-350.0f, 350.0f), 2); // East=2 site in West zone

    std::vector<BYTE> nRoad(0x100, 0), nRail(0x100, 0), nP0(0x60, 0), nP1(0x60, 0);
    *(float*)(nP0.data() + 4) = -420.0f; *(float*)(nP0.data() + 12) = 420.0f;
    *(float*)(nP1.data() + 4) = -400.0f; *(float*)(nP1.data() + 12) = 420.0f;
    std::vector<BYTE> e0(0x200, 0), e1(0x200, 0), eMerged1(0x200, 0), eMergedPlanned(0x200, 0), eMergedNan(0x200, 0);
    *(BYTE**)(eMerged1.data() + 0x138) = mergedSiteE1.data();
    *(BYTE**)(eMergedPlanned.data() + 0x20) = nP0.data();
    *(BYTE**)(eMergedPlanned.data() + 0x28) = nP1.data();
    eMergedPlanned[0x140] = 1; // planned merged segment with sitePtr == 0
    *(BYTE**)(eMergedNan.data() + 0x138) = nanSite.data();

    const float posRoad[3] = { -350.0f, 10.0f, 350.0f };
    const float posRail[3] = { +350.0f, 10.0f, 350.0f };
    std::vector<BYTE*> roadNodeEdges, railNodeEdges;
    InitJoinNodePair(nRoad, posRoad, roadNodeEdges, e0.data(), e1.data());
    InitJoinNodePair(nRail, posRail, railNodeEdges, e0.data(), e1.data());
    std::vector<BYTE*> roadNodes = { nRoad.data() }, railNodes = { nRail.data() };
    WriteMockVectorHeader(roadNet.data() + 0x298, roadNodes);
    WriteMockVectorHeader(railNet.data() + 0x298, railNodes);
    BYTE* roadSegBuf[6] = { e0.data(), e1.data(), nullptr, nullptr, nullptr, nullptr };
    BYTE* railSegBuf[6] = { e0.data(), e1.data(), nullptr, nullptr, nullptr, nullptr };
    *(BYTE***)(roadNet.data() + 0x2B0) = roadSegBuf; *(BYTE***)(roadNet.data() + 0x2B8) = roadSegBuf + 2;
    *(BYTE***)(railNet.data() + 0x2B0) = railSegBuf; *(BYTE***)(railNet.data() + 0x2B8) = railSegBuf + 2;

    // 4a. Stale/unreadable sitePtr on e0+0x138 (readable at +0, PAGE_NOACCESS at +OBJ_POS_OFFSET)
    //     passes IsPointerLikeX64 regardless of ASLR, MUST fail SafeReadPod without falsely returning 1,
    //     and fall through to valid e1+0x138 (East=2).
    BYTE* staleRegion = static_cast<BYTE*>(VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    TEST_CHECK(staleRegion != nullptr);
    DWORD oldStaleProt = 0;
    TEST_CHECK(VirtualProtect(staleRegion + 4096, 4096, PAGE_NOACCESS, &oldStaleProt) != FALSE);
    BYTE* staleSitePtr = staleRegion + 4096 - 0x40; // +0 readable, +0x350 in PAGE_NOACCESS
    *(BYTE**)(e0.data() + 0x138) = staleSitePtr;
    *(BYTE**)(e1.data() + 0x138) = e1SiteEast.data();
    memset(&g_v1817Join, 0, sizeof(g_v1817Join));
    g_v1817Join.mergedSeg = eMerged1.data();
    auto msgStale = MakeV1817JoinHubMsg(posRoad, 0, 0, 0, 0, 1, 1);
    TEST_CHECK(RouteTools_ApplyCommand(&msgStale, sizeof(msgStale)));
    VirtualFree(staleRegion, 0, MEM_RELEASE);
    TEST_CHECK(TwoStates_GetBuildingOwnerSlot(mergedSiteE1.data()) == 2);
    TEST_CHECK(logs.HasMatch("INFO", "[ROUTE] join_hub net=road joined=1 loop=0") &&
               logs.HasMatch("INFO", "owner=2(src=site)"));

    // 4b. Planned segments (sitePtr==0, +0x140==1): ResolvePreJoinSiteOwner uses planned owner & PreserveMergedSiteOwner tags lastSeg + PosKey
    *(BYTE**)(e0.data() + 0x138) = nullptr;
    *(BYTE**)(e1.data() + 0x138) = nullptr;
    e0[0x140] = 1;
    e1[0x140] = 1;
    RoadSync_RegisterPlannedSegmentOwner((__int64)e0.data(), 2); // East=2 planned road in West territory!
    *(BYTE***)(roadNet.data() + 0x2B8) = roadSegBuf + 2;
    memset(&g_v1817Join, 0, sizeof(g_v1817Join));
    g_v1817Join.mergedSeg = eMergedPlanned.data();
    auto msgPlanned = MakeV1817JoinHubMsg(posRoad, 0, 0, 0, 0, 0, 1); // opposite senderOwner=1
    TEST_CHECK(RouteTools_ApplyCommand(&msgPlanned, sizeof(msgPlanned)));
    TEST_CHECK(RoadSync_GetPlannedSegmentOwner((__int64)eMergedPlanned.data()) == 2);
    TEST_CHECK(TwoStates_GetBuildingOwner(0, -410.0f, 420.0f) == 2);
    TEST_CHECK(logs.HasMatch("INFO", "owner=2(src=planned)"));

    // 4b-neg. Completed non-planned segment (sitePtr==0, +0x140==0) MUST NOT be inserted into g_plannedSegOwner
    std::vector<BYTE> nC0(0x60, 0), nC1(0x60, 0), eMergedCompleted(0x200, 0);
    *(float*)(nC0.data() + 4) = -460.0f; *(float*)(nC0.data() + 12) = 450.0f;
    *(float*)(nC1.data() + 4) = -440.0f; *(float*)(nC1.data() + 12) = 450.0f;
    *(BYTE**)(eMergedCompleted.data() + 0x20) = nC0.data();
    *(BYTE**)(eMergedCompleted.data() + 0x28) = nC1.data();
    eMergedCompleted[0x140] = 0; // completed road (not planned)
    e0[0x140] = 0;
    e1[0x140] = 0;
    *(BYTE***)(roadNet.data() + 0x2B8) = roadSegBuf + 2;
    memset(&g_v1817Join, 0, sizeof(g_v1817Join));
    g_v1817Join.mergedSeg = eMergedCompleted.data();
    auto msgCompleted = MakeV1817JoinHubMsg(posRoad, 0, 0, 0, 0, 0, 2); // East=2 sender in West territory
    TEST_CHECK(RouteTools_ApplyCommand(&msgCompleted, sizeof(msgCompleted)));
    TEST_CHECK(RoadSync_GetPlannedSegmentOwner((__int64)eMergedCompleted.data()) == 1); // geographic West fallback, NOT inserted as 2
    TEST_CHECK(TwoStates_GetBuildingOwner(0, -450.0f, 450.0f) == 1);

    // 4c. Rail join with senderOwner==0 -> zone fallback (East=+350 -> owner=2(src=zone)) & NaN merged site not registered
    e0[0x140] = 0;
    e1[0x140] = 0;
    memset(&g_v1817Join, 0, sizeof(g_v1817Join));
    g_v1817Join.mergedSeg = eMergedNan.data();
    auto msgRail = MakeV1817JoinHubMsg(posRail, 1, 0, 0, 0, 1, 0);
    TEST_CHECK(RouteTools_ApplyCommand(&msgRail, sizeof(msgRail)));
    TEST_CHECK(logs.HasMatch("INFO", "[ROUTE] join_hub net=rail joined=1 loop=0") &&
               logs.HasMatch("INFO", "owner=2(src=zone)"));

    // 5. ApplySquareRoad (ROUTE_SQUARE_ROAD, kind=4): mirrors & restores BuildMode + 0xC838, incl. capture & SEH fault
    *(int*)(world + BUILD_MODE_RUB_OFFSET) = 0;
    *(int*)(world + BUILD_MODE_USD_OFFSET) = 1;
    *(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) = 0;
    V1817RouteMsg sqMsg = MakeV1817JoinHubMsg(posRoad, 1, 0, 70, 20, 1, 1);
    sqMsg.kind = 4u; // ROUTE_SQUARE_ROAD
    TEST_CHECK(RouteTools_ApplyCommand(&sqMsg, sizeof(sqMsg)));
    TEST_CHECK(g_v1817ExtRoute.squareCalls == 1 && g_v1817ExtRoute.squareSeenMode[0] == 1 &&
               g_v1817ExtRoute.squareSeenMode[1] == 0 && g_v1817ExtRoute.squareSeenAuto == 1);
    TEST_CHECK(*(int*)(world + BUILD_MODE_RUB_OFFSET) == 0 && *(int*)(world + BUILD_MODE_USD_OFFSET) == 1 &&
               *(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) == 0);

    // RouteTools_SecondRoadTool capture packs WORLD+0xC838 (includeAutoSearch=true) -> boundary replay mirrors it
    *(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) = 1;
    *(BYTE*)(world + 0xD34C) = 1;
    *(int*)(world + 0x11AB0) = -1;
    *(U64*)(world + 0xF6A8) = 0x1000ULL;
    *(U64*)(world + 0xF6B0) = 0x1008ULL;
    *(U64*)(world + 0xF848) = 0ULL;
    *(float*)(world + 0xF6C0) = -150.0f; *(float*)(world + 0xF6C8) = 150.0f;
    *(float*)(world + 0xF9CC) = -120.0f; *(float*)(world + 0xF9D4) = 180.0f;
    g_mockExeBuffer[0xA9EF50u] = 0;
    (void)RouteTools_SecondRoadTool((U64)world, 2, 1);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    *(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) = 0;
    g_v1817ExtRoute.squareSeenAuto = 0;
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_v1817ExtRoute.squareSeenAuto == 1);
    TEST_CHECK(*(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) == 0);

    g_v1817ExtRoute.faultSquare = true;
    TEST_CHECK(!RouteTools_ApplyCommand(&sqMsg, sizeof(sqMsg)));
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    TEST_CHECK(*(BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET) == 0);
    TEST_CHECK(logs.HasMatch("WARN", "[ROUTE] square_road_replay SEH fault 0xC0000005"));
    g_v1817ExtRoute.faultSquare = false;

    g_v1817Copy.dst680Buf = nullptr;
    g_v1817Copy.dst638Buf = nullptr;
    RoadSync_ClearPlannedSegments();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    RouteTools_ResetReadyForTest();
    return true;
}

struct V1817BorderMockState {
    bool faultAddStop;
    int addStopCalls;
    U64 lastBorderBld;
    unsigned lastInsertIdx;
    int notifyCalls;
    std::vector<BYTE>* stopsBuf;
};
static V1817BorderMockState g_v1817Border = {};

static unsigned char __fastcall V1817_MockVehAddStop(U64 veh, U64 bld, unsigned idx, unsigned char)
{
    if (g_v1817Border.faultAddStop) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
    ++g_v1817Border.addStopCalls;
    g_v1817Border.lastBorderBld = bld;
    g_v1817Border.lastInsertIdx = idx;
    if (g_v1817Border.stopsBuf) {
        g_v1817Border.stopsBuf->resize(g_v1817Border.stopsBuf->size() + VEH_STOP_RECORD_STRIDE, 0);
        *(BYTE**)(veh + VEH_STOPS_LIST_OFFSET) = g_v1817Border.stopsBuf->data();
        *(BYTE**)(veh + VEH_STOPS_LIST_OFFSET + 8) = g_v1817Border.stopsBuf->data() + g_v1817Border.stopsBuf->size();
    }
    return 1;
}

static void __fastcall V1817_MockLinesNotify(U64, U64)
{
    ++g_v1817Border.notifyCalls;
}

static bool SubTest_V1817_GameCallsBorderStopAndDepotLogs()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Commands_SetSession(COMMANDS_OFF);
    GameCalls_ResetSessionState();
    memset(&g_v1817Border, 0, sizeof(g_v1817Border));
    DiagLogCaptureGuard_Audit logs;

    WriteAbsJmp12(g_mockExeBuffer + RVA_VEH_ADD_STOP, (void*)&V1817_MockVehAddStop);
    g_mockExeBuffer[RVA_VEH_REBUILD_CARGO_SUM] = 0xC3; // ret
    WriteAbsJmp12(g_mockExeBuffer + RVA_LINES_NOTIFY_VEH, (void*)&V1817_MockLinesNotify);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    BYTE fakeLinesMgr[32] = {};
    *(BYTE**)(world + WORLD_LINES_OFFSET) = fakeLinesMgr;

    std::vector<BYTE> vType(0x300, 0), veh(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> sovBorder(BUILDING_STRUCT_BYTES, 0), westBorder(BUILDING_STRUCT_BYTES, 0);
    *(int*)(vType.data() + VEH_TYPE_CATEGORY_OFFSET) = 6; // cableway/cat 6
    *(unsigned*)(veh.data() + VEH_ID_OFFSET) = 9701u;
    *(BYTE**)(veh.data() + VEH_TYPE_PTR_OFFSET) = vType.data();
    *(int*)(veh.data() + 0x182C) = 1;
    *(int*)sovBorder.data() = 9702;
    *(int*)westBorder.data() = 9703;
    std::vector<BYTE*> vehList = { veh.data() };
    std::vector<BYTE*> bldList = { sovBorder.data(), westBorder.data() };
    WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, vehList);
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldList);
    *(BYTE**)(world + WORLD_SOVIET_BORDER_BLD_OFF) = sovBorder.data();
    *(BYTE**)(world + WORLD_WESTERN_BORDER_BLD_OFF) = westBorder.data();

    // 1. CALL_ADD_BORDER_STOP replay: Soviet (cat==6 && +0x182C==1 clears halves) + Western (insertIdx>=0 sets unload=1)
    std::vector<BYTE> stopsBuf;
    stopsBuf.reserve(4u * VEH_STOP_RECORD_STRIDE);
    g_v1817Border.stopsBuf = &stopsBuf;

    Commands_SetSession(COMMANDS_HOST);
    std::vector<BYTE> vehWin(0x300, 0);
    unsigned long long argsSov[7] = {
        (U64)veh.data(), (U64)sovBorder.data(), static_cast<U64>(static_cast<unsigned>(-1)), (U64)vehWin.data(), 0, 0, 0
    };
    unsigned long long outRet = 0;
    TEST_CHECK(GameCalls_RunSiteForTest(0x81873Au, argsSov, &outRet));
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_v1817Border.addStopCalls == 1 && g_v1817Border.lastBorderBld == (U64)sovBorder.data() &&
               g_v1817Border.notifyCalls == 1);
    TEST_CHECK(stopsBuf.size() == VEH_STOP_RECORD_STRIDE && stopsBuf[0] == 0 && stopsBuf[VEH_STOP_HALF_STRIDE] == 0);

    unsigned long long argsWest[7] = {
        (U64)veh.data(), (U64)westBorder.data(), 0ULL, (U64)vehWin.data(), 0, 0, 0
    };
    TEST_CHECK(GameCalls_RunSiteForTest(0x818A2Cu, argsWest, &outRet));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(g_v1817Border.addStopCalls == 2 && g_v1817Border.lastBorderBld == (U64)westBorder.data());
    TEST_CHECK(stopsBuf.size() == 2u * VEH_STOP_RECORD_STRIDE &&
               stopsBuf[VEH_STOP_RECORD_STRIDE + VEH_STOP_HALF_STRIDE] == 1);

    // 2. border_stop_bad_win WARN log + rate-limit <= 8/session + GameCalls_ResetSessionState() reset
    logs.entries.clear();
    unsigned long long argsBad[7] = { (U64)veh.data(), (U64)sovBorder.data(), 0ULL, 1ULL, 0, 0, 0 };
    for (int i = 0; i < 12; ++i) {
        TEST_CHECK(GameCalls_RunSiteForTest(0x81873Au, argsBad, &outRet));
    }
    TEST_CHECK(logs.CountMatch("WARN", "[GAME_CALL] border_stop_bad_win site=0x81873A") == 8);
    GameCalls_ResetSessionState();
    TEST_CHECK(GameCalls_RunSiteForTest(0x81873Au, argsBad, &outRet));
    TEST_CHECK(logs.CountMatch("WARN", "[GAME_CALL] border_stop_bad_win site=0x81873A") == 9);
    Commands_Boundary(Commands_ApplyEpoch()); // drain queued commands

    // 3. Replay SEH fault logs replay SEH fault & keeps SafeSEH depth==0
    g_v1817Border.faultAddStop = true;
    TEST_CHECK(GameCalls_RunSiteForTest(0x81873Au, argsSov, &outRet));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    TEST_CHECK(logs.HasMatch("WARN", "replay SEH fault 0xC0000005"));

    // 4. ExecuteNonCaptureCall SEH fault emits noncap_seh_fault & keeps SafeSEH depth==0
    Commands_SetSession(COMMANDS_OFF);
    TEST_CHECK(GameCalls_RunSiteForTest(0x81873Au, argsSov, &outRet));
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    TEST_CHECK(logs.HasMatch("WARN", "[GAME_CALL] noncap_seh_fault site=0x81873A") &&
               logs.HasMatch("WARN", "SEH fault 0xC0000005"));
    g_v1817Border.faultAddStop = false;

    // 5. HandleWaitingLobbyBlock on CALL_ADD_BORDER_STOP & CALL_DELETE_STOP
    Commands_SetSession(COMMANDS_HOST);
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    TEST_CHECK(SaveSync_IsWaitingLobbyActive());
    TEST_CHECK(GameCalls_RunSiteForTest(0x81873Au, argsSov, &outRet) && outRet == 0x1EFu);
    unsigned long long argsDel[7] = { (U64)veh.data(), 0ULL, 0, 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_RunSiteForTest(0x818D5Du, argsDel, &outRet) && outRet == 0x50u);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");

    // 6. Depot self-drop guard edge cases & INFO [GAME_CALL] depot_self_drop_skip log
    TEST_CHECK(!GameCalls_IsDepotRowSelfDrop(0ULL, 0ULL, 0ULL, 0ULL));
    TEST_CHECK(!GameCalls_IsDepotRowSelfDrop((U64)veh.data(), 0x3E9ULL, 0x100001ULL, 0ULL));
    std::vector<BYTE> childVeh(VEHICLE_STRUCT_BYTES, 0);
    *(BYTE**)(childVeh.data() + VEH_PARENT_PTR_OFFSET) = veh.data();
    TEST_CHECK(GameCalls_IsDepotRowSelfDrop((U64)veh.data(), 0ULL, (U64)childVeh.data(), 0ULL));

    unsigned long long uncoupleSelfArgs[7] = { (U64)world, (U64)veh.data(), (U64)veh.data(), 0ULL, 0, 0, 0 };
    unsigned long long coupleSelfArgs[7]   = { (U64)world, (U64)childVeh.data(), (U64)veh.data(), 0, 0, 0, 0 };
    TEST_CHECK(GameCalls_RunSiteForTest(0x8064D7u, uncoupleSelfArgs, &outRet));
    TEST_CHECK(GameCalls_RunSiteForTest(0x806528u, coupleSelfArgs, &outRet));
    TEST_CHECK(logs.CountMatch("INFO", "[GAME_CALL] depot_self_drop_skip") >= 2);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    // 7. RecoverOrphanedCarrierMechanisms SEH fault emits carrier_recover_seh & keeps SafeSEH depth==0
    //    Use a 2-page split (page0 RW at +0, page1 NOACCESS at +VEH_LINK_PTR_OFFSET) so IsPointerLikeX64
    //    always accepts the vehicle pointer regardless of ASLR and the read inside __try deterministically faults.
    BYTE* guardRegion = static_cast<BYTE*>(VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    TEST_CHECK(guardRegion != nullptr);
    DWORD oldGuardProt = 0;
    TEST_CHECK(VirtualProtect(guardRegion + 4096, 4096, PAGE_NOACCESS, &oldGuardProt) != FALSE);
    BYTE* splitVeh = guardRegion + 4096 - 0x40;
    GameCalls_RecoverOrphanedCarrierMechanismsForTest(reinterpret_cast<unsigned long long>(splitVeh));
    VirtualFree(guardRegion, 0, MEM_RELEASE);
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    TEST_CHECK(logs.HasMatch("WARN", "[GAME_CALL] carrier_recover_seh") &&
               logs.HasMatch("WARN", "SEH fault 0xC0000005"));

    g_v1817Border.stopsBuf = nullptr;
    Commands_SetSession(COMMANDS_OFF);
    GameCalls_ResetSessionState();
    return true;
}

bool Test_V1817_ForkliftJoinHubAndSaveDelta()
{
    printf("    [V1817-1: CargoHalf Dtor (0x124C10 vs 0x0F6520) & CreateBuildingLinkNative ZeroInit] ...\n");
    fflush(stdout);
    if (!SubTest_V1817_CargoDtorAndLinkZeroInit()) return false;

    printf("    [V1817-1B: Cargo Edge Cases, Partner Back-Refs, AddStation & Canonical Logs] ...\n");
    fflush(stdout);
    if (!SubTest_V1817_CargoEdgeCasesAndLogs()) return false;

    printf("    [V1817-2: ApplyGoThere & ApplyVehicleCopy Exact Sequence (0x219C00..0x124C10)] ...\n");
    fflush(stdout);
    if (!SubTest_V1817_GoThereAndVehicleCopy()) return false;

    printf("    [V1817-2B: ROUTE_JOIN_HUB BuildMode, AutoSearch (0xC838), Owner Sync & RAII Fault Restore] ...\n");
    fflush(stdout);
    if (!SubTest_V1817_RouteJoinHubBuildModeAndOwnerSync()) return false;

    printf("    [V1817-2C: RouteTools Edge Cases, Planned-Seg Owner, SquareRoad 0xC838 & Canonical Logs] ...\n");
    fflush(stdout);
    if (!SubTest_V1817_RouteToolsEdgeCasesAndLogs()) return false;

    printf("    [V1817-2D: CALL_ADD_BORDER_STOP Relay (r14 vs r12) & SafeSEH Window Guard] ...\n");
    fflush(stdout);
    if (!SubTest_V1817_AddBorderStopRelayAndSafeSeh()) return false;

    printf("    [V1817-2E: BorderStop Replay, WaitingLobby, Depot Self-Drop & Carrier Recovery Logs] ...\n");
    fflush(stdout);
    if (!SubTest_V1817_GameCallsBorderStopAndDepotLogs()) return false;

    return SubTest_V1817_SaveDeltaAndSteamP2PBulk();
}

// ---------------------------------------------------------------------------
// Wave-2 InviteCitizens & ApplyWorkerRelocate Replay Guards Suite
// ---------------------------------------------------------------------------

namespace {

int g_w2InviteSpawnCalls = 0;
unsigned long long g_w2InviteLastTarget = 0ULL;
std::vector<BYTE> g_w2InviteCitStorage;
std::vector<BYTE*> g_w2InviteCitVec;

unsigned long long __fastcall Wave2MockSpawnCitizen(unsigned long long w, unsigned long long bld,
                                                    unsigned char /*isChild*/, unsigned char /*isSoviet*/,
                                                    unsigned char /*isThirdWorld*/, unsigned char /*unusedZero*/)
{
    ++g_w2InviteSpawnCalls;
    g_w2InviteLastTarget = bld;
    if (g_w2InviteCitStorage.size() < 0x750u) {
        g_w2InviteCitStorage.assign(0x750u, 0u);
    }
    BYTE* cit = g_w2InviteCitStorage.data();
    *reinterpret_cast<unsigned long long*>(cit + CIT_HOME_BUILDING_OFFSET) = bld;
    g_w2InviteCitVec.push_back(cit);
    *reinterpret_cast<BYTE***>(w + WORLD_CITIZENS_OFFSET) = g_w2InviteCitVec.data();
    *reinterpret_cast<BYTE***>(w + WORLD_CITIZENS_OFFSET + 8u) = g_w2InviteCitVec.data() + g_w2InviteCitVec.size();
    return reinterpret_cast<unsigned long long>(cit);
}

int Wave2MockInviteRand()
{
    return 1; // % 2 != 0 -> no extra child spawn to keep counts simple
}

float Wave2MockInviteRandFloat(float minVal, float maxVal)
{
    return 0.5f * (minVal + maxVal);
}

int g_w2RelocWorkerCalls = 0;

unsigned char __fastcall Wave2MockRelocWorker(unsigned long long /*world*/, unsigned long long /*src*/,
                                              unsigned long long /*dst*/, unsigned char /*testOnly*/,
                                              unsigned char /*onlyEducated*/)
{
    ++g_w2RelocWorkerCalls;
    return 1u;
}

} // namespace

static bool SubTest_Wave2_InviteCitizensGuardsAndUnlimitedMoney()
{
    ResetMockWorldMemory();
    GameCalls_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    g_w2InviteSpawnCalls = 0;
    g_w2InviteCitVec.clear();
    WriteAbsJmp12(g_mockExeBuffer + RVA_SPAWN_CITIZEN, reinterpret_cast<void*>(&Wave2MockSpawnCitizen));
    *reinterpret_cast<int (**)()>(g_mockExeBuffer + RVA_IAT_RAND) = &Wave2MockInviteRand;
    *reinterpret_cast<float (**)(float, float)>(g_mockExeBuffer + RVA_IAT_RAND_FLOAT) = &Wave2MockInviteRandFloat;
    *reinterpret_cast<float*>(g_mockExeBuffer + RVA_INVITE_EXPERT_MULT_FLOAT) = 2.5f;
    *reinterpret_cast<float*>(g_mockExeBuffer + RVA_INVITE_EXPERT_EDU_MIN_FLOAT) = 2.05f;
    *reinterpret_cast<float*>(g_mockExeBuffer + RVA_INVITE_EXPERT_EDU_MAX_FLOAT) = 2.30f;

    *reinterpret_cast<double*>(world + WORLD_RUB_OFFSET) = 50000.0;
    *reinterpret_cast<float*>(world + WORLD_PRICE_IMMIGRANT_RUB_OFF) = 200.0f;
    *reinterpret_cast<float*>(world + WORLD_IMMIGRANT_BASE_SPEND_RUB_OFF) = 200.0f;
    *reinterpret_cast<float*>(world + WORLD_IMMIGRANT_RATE_MULT_RUB_OFF) = 1.0f;
    *(world + WORLD_UNLIMITED_MONEY_OFFSET) = 0u;

    std::vector<BYTE> resSpec(0x100, 0);
    *reinterpret_cast<float*>(resSpec.data() + RES_SPEC_MAX_FLATS_FLOAT_OFF) = 5.0f;
    std::vector<BYTE> bldType(0x400, 0);
    *reinterpret_cast<int*>(bldType.data() + BLD_TYPE_CAT_OFF) = BLD_CAT_RESIDENTIAL;
    *reinterpret_cast<BYTE**>(bldType.data() + BLD_TYPE_RES_SPEC_PTR_OFF) = resSpec.data();
    std::vector<BYTE> resBld(BUILDING_STRUCT_BYTES, 0);
    *reinterpret_cast<int*>(resBld.data()) = 301;
    *reinterpret_cast<BYTE**>(resBld.data() + BLD_TYPE_OFFSET) = bldType.data();
    *reinterpret_cast<float*>(resBld.data() + OBJ_POS_OFFSET) = 1200.0f; // East X
    *reinterpret_cast<float*>(resBld.data() + OBJ_POS_OFFSET + 8u) = 100.0f;

    // 1. Rejects progress < 1.0f
    *reinterpret_cast<float*>(resBld.data() + BLD_PROGRESS_OFFSET) = 0.5f;
    resBld[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;
    GameCalls_InviteCitizensForTest(reinterpret_cast<unsigned long long>(world),
                                    reinterpret_cast<unsigned long long>(resBld.data()), 2u);
    TEST_CHECK(g_w2InviteSpawnCalls == 0);
    TEST_CHECK_NEAR(*reinterpret_cast<double*>(world + WORLD_RUB_OFFSET), 50000.0, 1e-4);

    // 2. Rejects +0xEA8 != 0 (demolishing)
    *reinterpret_cast<float*>(resBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    resBld[BLD_IS_DEMOLITION_SITE_OFFSET] = 1u;
    GameCalls_InviteCitizensForTest(reinterpret_cast<unsigned long long>(world),
                                    reinterpret_cast<unsigned long long>(resBld.data()), 2u);
    TEST_CHECK(g_w2InviteSpawnCalls == 0);
    resBld[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;

    // 3. Rejects cat != BLD_CAT_RESIDENTIAL (2)
    *reinterpret_cast<int*>(bldType.data() + BLD_TYPE_CAT_OFF) = 0x0E;
    GameCalls_InviteCitizensForTest(reinterpret_cast<unsigned long long>(world),
                                    reinterpret_cast<unsigned long long>(resBld.data()), 2u);
    TEST_CHECK(g_w2InviteSpawnCalls == 0);
    *reinterpret_cast<int*>(bldType.data() + BLD_TYPE_CAT_OFF) = BLD_CAT_RESIDENTIAL;

    // 4. Rejects foreign TwoStates building; accepts owned building
    double sRub[2] = { 50000.0, 50000.0 };
    double sUsd[2] = { 10000.0, 10000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, sRub, sUsd);
    TwoStates_RegisterBuildingOwner(301, 2);

    TwoStates_BeginCommand(1);
    GameCalls_InviteCitizensForTest(reinterpret_cast<unsigned long long>(world),
                                    reinterpret_cast<unsigned long long>(resBld.data()), 2u);
    TwoStates_EndCommand(1);
    TEST_CHECK(g_w2InviteSpawnCalls == 0);

    TwoStates_BeginCommand(2);
    GameCalls_InviteCitizensForTest(reinterpret_cast<unsigned long long>(world),
                                    reinterpret_cast<unsigned long long>(resBld.data()), 2u);
    TwoStates_EndCommand(2);
    TEST_CHECK(g_w2InviteSpawnCalls == 5);
    TwoStates_OnSessionEnded();

    // 5. WORLD_UNLIMITED_MONEY_OFFSET (0x5A0): low treasury rejected when 0, accepted without deduction when 1
    g_w2InviteSpawnCalls = 0;
    *reinterpret_cast<double*>(world + WORLD_RUB_OFFSET) = 50.0; // <= 200.0 price
    *(world + WORLD_UNLIMITED_MONEY_OFFSET) = 0u;
    GameCalls_InviteCitizensForTest(reinterpret_cast<unsigned long long>(world),
                                    reinterpret_cast<unsigned long long>(resBld.data()), 2u);
    TEST_CHECK(g_w2InviteSpawnCalls == 0);
    TEST_CHECK_NEAR(*reinterpret_cast<double*>(world + WORLD_RUB_OFFSET), 50.0, 1e-4);

    *(world + WORLD_UNLIMITED_MONEY_OFFSET) = 1u;
    GameCalls_InviteCitizensForTest(reinterpret_cast<unsigned long long>(world),
                                    reinterpret_cast<unsigned long long>(resBld.data()), 2u);
    TEST_CHECK(g_w2InviteSpawnCalls == 5);
    TEST_CHECK_NEAR(*reinterpret_cast<double*>(world + WORLD_RUB_OFFSET), 50.0, 1e-4);
    *(world + WORLD_UNLIMITED_MONEY_OFFSET) = 0u;
    g_w2InviteCitVec.clear();
    return true;
}

static bool SubTest_Wave2_ApplyWorkerRelocateGuards()
{
    ResetMockWorldMemory();
    RouteTools_Bind(&g_mockHost);
    SeedRouteToolsRoutinesForTest();
    TEST_CHECK(RouteTools_Ready());
    TwoStates_OnSessionEnded();

    WriteAbsJmp12(g_mockExeBuffer + 0x87DDD0u, reinterpret_cast<void*>(&Wave2MockRelocWorker));

    std::vector<BYTE> dstSlot0(0xE0, 0);
    *reinterpret_cast<float*>(dstSlot0.data() + 0x8Cu) = 20.0f;

    std::vector<BYTE> srcBld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> dstBld(BUILDING_STRUCT_BYTES, 0);
    *reinterpret_cast<int*>(srcBld.data()) = 401;
    *reinterpret_cast<int*>(dstBld.data()) = 402;
    *reinterpret_cast<BYTE**>(dstBld.data() + 0x970u) = dstSlot0.data();

    std::vector<BYTE*> bldVec = { srcBld.data(), dstBld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec);

    RouteRef srcRef = kNoRef;
    RouteRef dstRef = kNoRef;
    TEST_CHECK(Ref_Building(reinterpret_cast<U64>(srcBld.data()), srcRef));
    TEST_CHECK(Ref_Building(reinterpret_cast<U64>(dstBld.data()), dstRef));

    V1817RouteMsg m = {};
    m.kind = 9u; // ROUTE_WORKER_RELOCATE
    m.index = 0; // up to 10 workers
    m.object = srcRef;
    m.building = dstRef;
    m.node = kNoRef;
    m.vehicle = kNoRef;
    m.subject = kNoRef;

    // 1. Reject under-construction srcBld
    *reinterpret_cast<float*>(srcBld.data() + BLD_PROGRESS_OFFSET) = 0.5f;
    *reinterpret_cast<float*>(dstBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    g_w2RelocWorkerCalls = 0;
    TEST_CHECK(!RouteTools_ApplyCommand(&m, sizeof(m)));
    TEST_CHECK(g_w2RelocWorkerCalls == 0);

    // 2. Reject under-construction dstBld
    *reinterpret_cast<float*>(srcBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *reinterpret_cast<float*>(dstBld.data() + BLD_PROGRESS_OFFSET) = 0.99f;
    TEST_CHECK(!RouteTools_ApplyCommand(&m, sizeof(m)));
    TEST_CHECK(g_w2RelocWorkerCalls == 0);

    // 3. Reject demolishing srcBld (+0xEA8 != 0)
    *reinterpret_cast<float*>(dstBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    srcBld[BLD_IS_DEMOLITION_SITE_OFFSET] = 1u;
    TEST_CHECK(!RouteTools_ApplyCommand(&m, sizeof(m)));
    TEST_CHECK(g_w2RelocWorkerCalls == 0);
    srcBld[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;

    // 4. Reject demolishing dstBld (+0xEA8 != 0)
    dstBld[BLD_IS_DEMOLITION_SITE_OFFSET] = 1u;
    TEST_CHECK(!RouteTools_ApplyCommand(&m, sizeof(m)));
    TEST_CHECK(g_w2RelocWorkerCalls == 0);
    dstBld[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;

    // 5. Accept when both srcBld and dstBld are completed (progress >= 1.0f) and active (+0xEA8 == 0)
    TEST_CHECK(RouteTools_ApplyCommand(&m, sizeof(m)));
    TEST_CHECK(g_w2RelocWorkerCalls == 10);
    RouteTools_ResetReadyForTest();
    return true;
}

static bool SubTest_Wave2_SmokeInviteTargetFiltering()
{
    ResetMockWorldMemory();
    GameCalls_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    g_w2InviteSpawnCalls = 0;
    g_w2InviteLastTarget = 0ULL;
    g_w2InviteCitVec.clear();
    WriteAbsJmp12(g_mockExeBuffer + RVA_SPAWN_CITIZEN, reinterpret_cast<void*>(&Wave2MockSpawnCitizen));
    *reinterpret_cast<int (**)()>(g_mockExeBuffer + RVA_IAT_RAND) = &Wave2MockInviteRand;
    *reinterpret_cast<float (**)(float, float)>(g_mockExeBuffer + RVA_IAT_RAND_FLOAT) = &Wave2MockInviteRandFloat;
    *reinterpret_cast<float*>(g_mockExeBuffer + RVA_INVITE_EXPERT_MULT_FLOAT) = 2.5f;
    *reinterpret_cast<float*>(g_mockExeBuffer + RVA_INVITE_EXPERT_EDU_MIN_FLOAT) = 2.05f;
    *reinterpret_cast<float*>(g_mockExeBuffer + RVA_INVITE_EXPERT_EDU_MAX_FLOAT) = 2.30f;

    *reinterpret_cast<double*>(world + WORLD_RUB_OFFSET) = 50000.0;
    *reinterpret_cast<float*>(world + WORLD_PRICE_IMMIGRANT_RUB_OFF) = 200.0f;
    *reinterpret_cast<float*>(world + WORLD_IMMIGRANT_BASE_SPEND_RUB_OFF) = 200.0f;
    *reinterpret_cast<float*>(world + WORLD_IMMIGRANT_RATE_MULT_RUB_OFF) = 1.0f;
    *reinterpret_cast<int*>(world + WORLD_UNLIMITED_MONEY_OFFSET) = 0;
    *reinterpret_cast<__int64*>(world + WORLD_ROAD_MANAGER_OFFSET) = 1ll;
    TEST_CHECK(SaveSync_IsWorldLoaded());

    std::vector<BYTE> specNonRes(0x100, 0), specDemol(0x100, 0), specValid(0x100, 0);
    *reinterpret_cast<float*>(specNonRes.data() + RES_SPEC_MAX_FLATS_FLOAT_OFF) = 18.0f;
    *reinterpret_cast<float*>(specDemol.data() + RES_SPEC_MAX_FLATS_FLOAT_OFF) = 20.0f;
    *reinterpret_cast<float*>(specValid.data() + RES_SPEC_MAX_FLATS_FLOAT_OFF) = 24.0f;

    std::vector<BYTE> typeNonRes(0x400, 0), typeDemol(0x400, 0), typeValid(0x400, 0);
    *reinterpret_cast<int*>(typeNonRes.data() + BLD_TYPE_CAT_OFF) = 0x0E; // non-residential with non-null resSpec
    *reinterpret_cast<BYTE**>(typeNonRes.data() + BLD_TYPE_RES_SPEC_PTR_OFF) = specNonRes.data();
    *reinterpret_cast<int*>(typeDemol.data() + BLD_TYPE_CAT_OFF) = BLD_CAT_RESIDENTIAL;
    *reinterpret_cast<BYTE**>(typeDemol.data() + BLD_TYPE_RES_SPEC_PTR_OFF) = specDemol.data();
    *reinterpret_cast<int*>(typeValid.data() + BLD_TYPE_CAT_OFF) = BLD_CAT_RESIDENTIAL;
    *reinterpret_cast<BYTE**>(typeValid.data() + BLD_TYPE_RES_SPEC_PTR_OFF) = specValid.data();

    std::vector<BYTE> nonResBld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> demolResBld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> validResBld(BUILDING_STRUCT_BYTES, 0);
    *reinterpret_cast<int*>(nonResBld.data()) = 501;
    *reinterpret_cast<BYTE**>(nonResBld.data() + BLD_TYPE_OFFSET) = typeNonRes.data();
    *reinterpret_cast<float*>(nonResBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    nonResBld[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;

    *reinterpret_cast<int*>(demolResBld.data()) = 502;
    *reinterpret_cast<BYTE**>(demolResBld.data() + BLD_TYPE_OFFSET) = typeDemol.data();
    *reinterpret_cast<float*>(demolResBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    demolResBld[BLD_IS_DEMOLITION_SITE_OFFSET] = 1u;

    *reinterpret_cast<int*>(validResBld.data()) = 503;
    *reinterpret_cast<BYTE**>(validResBld.data() + BLD_TYPE_OFFSET) = typeValid.data();
    *reinterpret_cast<float*>(validResBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    validResBld[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;

    Commands_SetSession(COMMANDS_HOST);

    // 1. Only non-residential (cat != 2, maxFlats=18) and demolishing residential (+0xEA8=1): must reject both
    std::vector<BYTE*> invalidOnly = { nonResBld.data(), demolResBld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, invalidOnly);
    int freeFlats = -1;
    TEST_CHECK(!GameCalls_SubmitSmokeInviteCitizens(1, 2u, &freeFlats));
    TEST_CHECK(freeFlats == 0);
    TEST_CHECK(!Commands_Due(0));

    // 2. Append valid completed non-demolishing residential (cat=2, +0xEA8=0, maxFlats=24): skips first two, picks #3
    std::vector<BYTE*> withValid = { nonResBld.data(), demolResBld.data(), validResBld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, withValid);
    TEST_CHECK(GameCalls_SubmitSmokeInviteCitizens(1, 2u, &freeFlats));
    TEST_CHECK(freeFlats == 24);
    TEST_CHECK(Commands_Due(0));

    // 3. Replay submitted LS_CMD_GAME_CALL at boundary and verify citizens spawn into validResBld
    Commands_Boundary(0);
    TEST_CHECK(g_w2InviteSpawnCalls == 10);
    TEST_CHECK(g_w2InviteLastTarget == reinterpret_cast<unsigned long long>(validResBld.data()));

    Commands_SetSession(COMMANDS_OFF);
    g_w2InviteCitVec.clear();
    return true;
}

bool Test_Wave2_InviteAndWorkerRelocateGuards()
{
    printf("    [Reloc-1: InviteCitizensNow Guards & WORLD_UNLIMITED_MONEY_OFFSET] ...\n"); fflush(stdout);
    if (!SubTest_Wave2_InviteCitizensGuardsAndUnlimitedMoney()) return false;

    printf("    [Reloc-2: SmokeInviteCitizens Residential & Demolish Target Filter] ...\n"); fflush(stdout);
    if (!SubTest_Wave2_SmokeInviteTargetFiltering()) return false;

    printf("    [Reloc-3: ApplyWorkerRelocate Under-Construction & Demolishing Guards] ...\n"); fflush(stdout);
    if (!SubTest_Wave2_ApplyWorkerRelocateGuards()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Test 91: v1.8.20 Bug #5 (Decorative Pavements second_road_* + Trees Brush/Saplings)
// ---------------------------------------------------------------------------

namespace {

struct V1820DecorTreeMockState {
    int secondRoadCalls;
    int secondRoadCancelCalls;
    unsigned char lastDownInSecondRoad;
    unsigned long long lastTypeInSecondRoad;
    float lastEndPosInSecondRoad[3];
    int treeBrushCalls;
    unsigned char treeSeenDown;
    unsigned char treeSeenPress;
    unsigned char treeSeenMenus[3];
    float treeSeenTimerFps0;
    float treeSeenTimerFps1;
    unsigned treeSeenTimerWord2;
    unsigned treeSeenTimerWord3;
    int forestAddCalls;
};

static V1820DecorTreeMockState g_v1820DecorMock = {};

static unsigned __int64 __fastcall V1820MockSecondRoadTool(unsigned __int64 world, unsigned __int64 type, unsigned __int64 /*square*/)
{
    ++g_v1820DecorMock.secondRoadCalls;
    g_v1820DecorMock.lastTypeInSecondRoad = type;
    if (g_mockExeBuffer) {
        g_v1820DecorMock.lastDownInSecondRoad = g_mockExeBuffer[0xA9EF50u];
    }
    if (world) {
        memcpy(g_v1820DecorMock.lastEndPosInSecondRoad,
               reinterpret_cast<const void*>(world + RouteTools_GetSecondRoadEndPosOffsetForTest()), 12);
    }
    return 1ULL;
}

static void __fastcall V1820MockSecondRoadCancel(unsigned __int64 /*mgr*/, unsigned __int64 /*seg*/, int /*a3*/, int /*a4*/, unsigned char /*a5*/)
{
    ++g_v1820DecorMock.secondRoadCancelCalls;
}

static unsigned __int64 __fastcall V1820MockTreeBrush(unsigned __int64 world, unsigned __int64 /*a2*/)
{
    ++g_v1820DecorMock.treeBrushCalls;
    if (g_mockExeBuffer) {
        g_v1820DecorMock.treeSeenDown = g_mockExeBuffer[0xA9EF50u];
        g_v1820DecorMock.treeSeenPress = g_mockExeBuffer[0xA9EF51u];
        const BYTE* tm = g_mockExeBuffer + 0xA1EEF0u;
        memcpy(&g_v1820DecorMock.treeSeenTimerFps0, tm + 0, 4);
        memcpy(&g_v1820DecorMock.treeSeenTimerFps1, tm + 4, 4);
        memcpy(&g_v1820DecorMock.treeSeenTimerWord2, tm + 8, 4);
        memcpy(&g_v1820DecorMock.treeSeenTimerWord3, tm + 12, 4);
    }
    if (world) {
        const BYTE* w = reinterpret_cast<const BYTE*>(world);
        g_v1820DecorMock.treeSeenMenus[0] = w[0xFECu];
        g_v1820DecorMock.treeSeenMenus[1] = w[0xFEEu];
        g_v1820DecorMock.treeSeenMenus[2] = w[0xFF3u];
    }
    return 1ULL;
}

static void V1820MockAddToForest(const char* name, const float pos[3])
{
    (void)name;
    (void)pos;
    ++g_v1820DecorMock.forestAddCalls;
}

} // namespace

static bool SubTest_V1820_Bug5_DecorPavementsAndSecondRoadTool()
{
    ResetMockWorldMemory();
    RouteTools_Bind(&g_mockHost);
    Commands_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();

    // 1. All 11 second_road_* tools (incl. rail ballast _l3/_l4, _square, _cancel) + water_square are carried
    static const char* const kCarriedDecor[] = {
        "water_square",
        "second_road_airplane", "second_road_airplane_square",
        "second_road_basicroad", "second_road_basicroad_square",
        "second_road_l2", "second_road_l2_square",
        "second_road_l3", "second_road_l3_square",
        "second_road_l4", "second_road_l4_square",
        "second_road_cancel"
    };
    for (const char* name : kCarriedDecor) {
        TEST_CHECK(Commands_IsToolCarriedForTest(name));
    }
    TEST_CHECK(!Commands_IsToolCarriedForTest("second_road"));
    TEST_CHECK(!Commands_IsToolCarriedForTest("paint_grass"));

    // 2. Verified 0xF6CC end-pos offset and square validation bounds
    TEST_CHECK(RouteTools_GetSecondRoadEndPosOffsetForTest() == 0xF6CCu);
    const float okA[3] = { 10.0f, 5.0f, 20.0f };
    const float okB[3] = { 30.0f, 5.0f, 40.0f };
    const float badNan[3] = { std::numeric_limits<float>::quiet_NaN(), 5.0f, 40.0f };
    TEST_CHECK(RouteTools_IsSquareRoadValidForTest(0x1000ULL, 0x1018ULL, okA, okB));
    TEST_CHECK(!RouteTools_IsSquareRoadValidForTest(0ULL, 0x1018ULL, okA, okB));
    TEST_CHECK(!RouteTools_IsSquareRoadValidForTest(0x1018ULL, 0x1018ULL, okA, okB));
    TEST_CHECK(!RouteTools_IsSquareRoadValidForTest(0x1018ULL, 0x1010ULL, okA, okB));
    TEST_CHECK(!RouteTools_IsSquareRoadValidForTest(0x1000ULL, 0x1004ULL, okA, okB));
    TEST_CHECK(!RouteTools_IsSquareRoadValidForTest(0x1000ULL, 0x1000ULL + 4097ULL * 8ULL, okA, okB));
    TEST_CHECK(!RouteTools_IsSquareRoadValidForTest(0x1000ULL, 0x1018ULL, okA, badNan));

    // 3. Mock SecondRoadTool capture (with step-frame release guard) + ApplySquareRoad replay
    SeedRouteToolsRoutinesForTest();
    TEST_CHECK(RouteTools_Ready());
    WriteAbsJmp12(g_mockExeBuffer + 0x3EE750u, reinterpret_cast<void*>(&V1820MockSecondRoadTool));
    WriteAbsJmp12(g_mockExeBuffer + 0x569980u, reinterpret_cast<void*>(&V1820MockSecondRoadCancel));

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> secondMgr(0x400u, 0u);
    *reinterpret_cast<BYTE**>(world + 0xF848u) = secondMgr.data();
    std::vector<unsigned __int64> sqPreview = { 0x44440000ULL, 0x44441000ULL };
    WriteMockVectorHeader(world + 0xF6A8u, sqPreview);
    *reinterpret_cast<float*>(world + 0xF6C0u) = 110.0f;
    *reinterpret_cast<float*>(world + 0xF6C4u) = 12.0f;
    *reinterpret_cast<float*>(world + 0xF6C8u) = 130.0f;
    *reinterpret_cast<float*>(world + 0xF6CCu) = 220.0f;
    *reinterpret_cast<float*>(world + 0xF6D0u) = 12.0f;
    *reinterpret_cast<float*>(world + 0xF6D4u) = 340.0f;
    *reinterpret_cast<int*>(world + 0xF6DCu) = -1; // must NEVER be corrupted by 1-byte write
    *reinterpret_cast<int*>(world + 0x11AB0u) = 5; // stale building error must NOT block SecondRoadTool

    g_v1820DecorMock = {};
    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");
    Determinism_SetActiveForTest(true);
    Determinism_SetSessionRunningForTest(false);
    Commands_SetSession(COMMANDS_HOST);

    // 3a. Step-frame mouse-up (!Commands_TakeLocal()) keeps down=1 preview-only and submits nothing
    Determinism_BeforePrepare();
    TEST_CHECK(!Commands_TakeLocal());
    world[0xD34Cu] = 1u;
    g_mockExeBuffer[0xA9EF50u] = 0u;
    RouteTools_SecondRoadTool(reinterpret_cast<unsigned __int64>(world), 3ULL, 1ULL);
    TEST_CHECK(g_v1820DecorMock.secondRoadCalls == 1);
    TEST_CHECK(g_v1820DecorMock.lastDownInSecondRoad == 1u);
    TEST_CHECK(g_mockExeBuffer[0xA9EF50u] == 0u);
    TEST_CHECK(!Commands_Due(0));
    TEST_CHECK(*reinterpret_cast<const int*>(world + 0xF6DCu) == -1);

    // 3b. Next UI frame (Commands_TakeLocal() == true) captures ROUTE_SQUARE_ROAD and cancels preview
    Determinism_AfterLate();
    TEST_CHECK(Commands_TakeLocal());
    RouteTools_SecondRoadTool(reinterpret_cast<unsigned __int64>(world), 3ULL, 1ULL);
    TEST_CHECK(g_v1820DecorMock.secondRoadCalls == 2);
    TEST_CHECK(g_v1820DecorMock.secondRoadCancelCalls == 2);
    TEST_CHECK(world[0xD34Cu] == 0u);
    TEST_CHECK(*reinterpret_cast<const int*>(world + 0xF6DCu) == -1);
    TEST_CHECK(Commands_Due(0));

    // 3c. Replay at boundary writes 0xF6CC = (220, 12, 340), restores local 0xF6CC & 0xF6DC == -1
    const float staleEnd[3] = { 9.0f, 9.0f, 9.0f };
    memcpy(world + 0xF6CCu, staleEnd, 12);
    Commands_Boundary(0);
    TEST_CHECK(g_v1820DecorMock.secondRoadCalls == 3);
    TEST_CHECK(g_v1820DecorMock.lastTypeInSecondRoad == 3ULL);
    TEST_CHECK_NEAR(g_v1820DecorMock.lastEndPosInSecondRoad[0], 220.0f, 1e-4);
    TEST_CHECK_NEAR(g_v1820DecorMock.lastEndPosInSecondRoad[2], 340.0f, 1e-4);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(world + 0xF6CCu), 9.0f, 1e-4);
    TEST_CHECK(*reinterpret_cast<const int*>(world + 0xF6DCu) == -1);

    Commands_SetSession(COMMANDS_OFF);
    Determinism_SetActiveForTest(false);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    RouteTools_ResetReadyForTest();
    return true;
}

static bool SubTest_V1820_Bug5_TreeToolsFixedTimerAndSaplings()
{
    ResetMockWorldMemory();
    BrushTools_Bind(&g_mockHost);
    BrushTools_ResetStepPressForTest();
    BrushTools_SetTestTimeMs(0);
    Commands_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();

    // 1. All 8 tree tool prefixes recognized
    static const char* const kTrees[] = {
        "tree_birch", "palma_01", "jungle_02", "fjord_pine",
        "afgan_cedar", "afghan_oak", "tallkriak", "leafkriak"
    };
    for (const char* t : kTrees) {
        TEST_CHECK(Commands_IsTreeToolForTest(t));
    }
    TEST_CHECK(!Commands_IsTreeToolForTest("terrain_level"));
    TEST_CHECK(!Commands_IsTreeToolForTest("second_road_l3"));
    TEST_CHECK(!Commands_IsTreeToolForTest(nullptr));

    // 2. BrushTools_FillFixedTimer sets 30.0f in [0] and [1], 30 in [2], 1 in [3]
    unsigned char timerBytes[16] = {};
    BrushTools_FillFixedTimer(timerBytes, 30.0f);
    float fps0 = 0.0f, fps1 = 0.0f;
    unsigned w2 = 0u, w3 = 0u;
    memcpy(&fps0, timerBytes + 0, 4);
    memcpy(&fps1, timerBytes + 4, 4);
    memcpy(&w2, timerBytes + 8, 4);
    memcpy(&w3, timerBytes + 12, 4);
    TEST_CHECK_NEAR(fps0, 30.0f, 1e-6);
    TEST_CHECK_NEAR(fps1, 30.0f, 1e-6);
    TEST_CHECK(w2 == 30u);
    TEST_CHECK(w3 == 1u);

    // 3. Seed 0x317A50 prologue so BrushTools_Ready(3) caches 1, then install mock tree brush
    static const unsigned char kTreeExpect[16] = {
        0x48, 0x8b, 0xc4, 0x55, 0x53, 0x56, 0x57, 0x41,
        0x56, 0x48, 0x8d, 0xa8, 0xd8, 0xfe, 0xff, 0xff
    };
    memcpy(g_mockExeBuffer + 0x317A50u, kTreeExpect, 16);
    TEST_CHECK(BrushTools_Ready(3));
    WriteAbsJmp12(g_mockExeBuffer + 0x317A50u, reinterpret_cast<void*>(&V1820MockTreeBrush));

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> menuBuf(0x2D0u, 0u);
    strncpy_s(reinterpret_cast<char*>(menuBuf.data()), 32, "tree_birch", _TRUNCATE);
    *reinterpret_cast<BYTE**>(world + 0xD320u) = menuBuf.data();
    *reinterpret_cast<BYTE**>(world + 0xD328u) = menuBuf.data() + menuBuf.size();
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = menuBuf.data();
    *reinterpret_cast<float*>(world + 0xF9Cu) = 150.0f;
    *reinterpret_cast<float*>(world + 0xFA0u) = 10.0f;
    *reinterpret_cast<float*>(world + 0xFA4u) = 250.0f;
    *reinterpret_cast<float*>(world + 0xFC8u) = 12.0f;

    g_v1820DecorMock = {};
    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");
    Determinism_SetActiveForTest(true);
    Determinism_SetSessionRunningForTest(false);
    Commands_SetSession(COMMANDS_HOST);

    // 3a. Click lands on a step frame -> masked to 0 and latched in g_deferredStepPress
    // Clear SELECTED_OFFSET during ProbeAdmission so toolHold does not suppress g_frameStep,
    // simulating a Co-op session step frame where tools do not pause ticks.
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = nullptr;
    Determinism_BeforePrepare();
    TEST_CHECK(Determinism_InStepFrame());
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = menuBuf.data();
    g_mockExeBuffer[0xA9EF50u] = 0u;
    g_mockExeBuffer[0xA9EF51u] = 1u;
    BrushTools_Tree(reinterpret_cast<unsigned __int64>(world), 0ULL);
    TEST_CHECK(g_v1820DecorMock.treeBrushCalls == 1);
    TEST_CHECK(g_v1820DecorMock.treeSeenPress == 0u);
    TEST_CHECK(!Commands_Due(0));

    // 3b. Next UI frame consumes deferred press even though hardware press byte is now 0
    Determinism_AfterLate();
    g_mockExeBuffer[0xA9EF51u] = 0u;
    BrushTools_Tree(reinterpret_cast<unsigned __int64>(world), 0ULL);
    TEST_CHECK(g_v1820DecorMock.treeBrushCalls == 2);
    TEST_CHECK(Commands_Due(0));

    // 3c. Boundary replay clears kMenus[0..2], forces fixed 30.0f timer & press=1, and restores menus + timer
    world[0xFECu] = 1u;
    world[0xFEEu] = 1u;
    world[0xFF3u] = 1u;
    const float badUiFps = 144.0f;
    memcpy(g_mockExeBuffer + 0xA1EEF0u + 4u, &badUiFps, 4);
    Commands_Boundary(0);
    TEST_CHECK(g_v1820DecorMock.treeBrushCalls == 3);
    TEST_CHECK(g_v1820DecorMock.treeSeenDown == 1u);
    TEST_CHECK(g_v1820DecorMock.treeSeenPress == 1u);
    TEST_CHECK(g_v1820DecorMock.treeSeenMenus[0] == 0u &&
               g_v1820DecorMock.treeSeenMenus[1] == 0u &&
               g_v1820DecorMock.treeSeenMenus[2] == 0u);
    TEST_CHECK_NEAR(g_v1820DecorMock.treeSeenTimerFps0, 30.0f, 1e-6);
    TEST_CHECK_NEAR(g_v1820DecorMock.treeSeenTimerFps1, 30.0f, 1e-6);
    TEST_CHECK(g_v1820DecorMock.treeSeenTimerWord2 == 30u);
    TEST_CHECK(g_v1820DecorMock.treeSeenTimerWord3 == 1u);
    TEST_CHECK(world[0xFECu] == 1u && world[0xFEEu] == 1u && world[0xFF3u] == 1u);
    float restoredFps1 = 0.0f;
    memcpy(&restoredFps1, g_mockExeBuffer + 0xA1EEF0u + 4u, 4);
    TEST_CHECK_NEAR(restoredFps1, 144.0f, 1e-6);

    // 4. Multi-batch sapling drain (>64 SAPLING_BATCH) while paused (timer == 0.0f)
    static constexpr int kSaplingCount = 70;
    std::vector<BYTE> saplings(static_cast<size_t>(kSaplingCount) * 0x34u, 0u);
    for (int i = 0; i < kSaplingCount; ++i) {
        BYTE* e = saplings.data() + static_cast<size_t>(i) * 0x34u;
        strncpy_s(reinterpret_cast<char*>(e), 32, "tree_birch", _TRUNCATE);
        *reinterpret_cast<float*>(e + 0x20u) = 0.0f; // timer == 0.0f
        *reinterpret_cast<float*>(e + 0x28u) = static_cast<float>(i);
    }
    *reinterpret_cast<BYTE**>(world + 0x117E0u) = saplings.data();
    *reinterpret_cast<BYTE**>(world + 0x117E8u) = saplings.data() + saplings.size();

    TEST_CHECK(!SimPatches_TestDrainNewSaplings(world, &V1820MockAddToForest, false));
    TEST_CHECK(g_v1820DecorMock.forestAddCalls == 0);
    TEST_CHECK(SimPatches_TestDrainNewSaplings(world, &V1820MockAddToForest, true));
    TEST_CHECK(g_v1820DecorMock.forestAddCalls == kSaplingCount);
    for (int i = 0; i < kSaplingCount; ++i) {
        const BYTE* e = saplings.data() + static_cast<size_t>(i) * 0x34u;
        TEST_CHECK(*reinterpret_cast<const unsigned int*>(e + 0x20u) == 0x3A83126Fu);
    }

    Commands_SetSession(COMMANDS_OFF);
    Determinism_SetActiveForTest(false);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    BrushTools_ResetStepPressForTest();
    return true;
}

bool Test_V1820_Bug5_DecorPavementsAndTrees()
{
    printf("    [Bug #5a: Decorative Pavements second_road_* Carried List, 0xF6CC & Square Capture/Replay] ...\n"); fflush(stdout);
    if (!SubTest_V1820_Bug5_DecorPavementsAndSecondRoadTool()) return false;

    printf("    [Bug #5b: Tree Tools Prefix List, Fixed Timer, Step-Press Latch & Multi-Batch Saplings] ...\n"); fflush(stdout);
    if (!SubTest_V1820_Bug5_TreeToolsFixedTimerAndSaplings()) return false;

    return true;
}
