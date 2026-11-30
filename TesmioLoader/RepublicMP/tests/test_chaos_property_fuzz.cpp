// SPDX-License-Identifier: GPL-3.0-only
// Suite #80: Offline property-based fuzzing for dirty local globals, Capture->Revert->Apply
// switches, corrupted C3D_MESH::Render, and concurrent TwoStates/Lockstep interleaving.
#include "test_harness.h"
#include "../session/smoke_chaos_poison.h"
#include "../determinism/sim_patches.h"

namespace {

static void SetupBuildingTypeAndBuilding(
    std::vector<BYTE>& bldType, std::vector<BYTE>& bld, unsigned bldId, float x, float z)
{
    bldType.assign(0x1000, 0);
    *(int*)(bldType.data() + BLD_TYPE_CAT_OFF) = 0x0E;
    bld.assign(BUILDING_STRUCT_BYTES, 0);
    *(unsigned*)bld.data() = bldId;
    *(BYTE**)(bld.data() + BLD_TYPE_OFFSET) = bldType.data();
    *(float*)(bld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    float pos[3] = { x, 10.0f, z };
    memcpy(bld.data() + OBJ_POS_OFFSET, pos, sizeof(pos));
}

static bool SubTest_Chaos_PoisonAndTimerResetInvariant()
{
    ResetMockWorldMemory();
    Determinism_Bind(&g_mockHost);
    uint64_t rng = 0x20261130A1B2C3D4ULL;
    SmokePoison_InitForTest(true, 0x20261130ULL);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> roadMgr(0x1000, 0), pedMgr(0x1000, 0);
    *(BYTE**)(world + WORLD_ROAD_MANAGER_OFFSET) = roadMgr.data();
    *(BYTE**)(world + WORLD_PED_MANAGER_OFFSET) = pedMgr.data();

    // Negative test first: without Determinism_ResetFrameCountersForTest, Host vs Client timers diverge > 1.5f
    SmokePoison_DivergePreResyncTimers(g_mockExeBuffer, true);
    const float hostPre = *(const float*)(g_mockExeBuffer + MIDDAY_PRICE_TIMER_RVA);
    SmokePoison_DivergePreResyncTimers(g_mockExeBuffer, false);
    const float clientPre = *(const float*)(g_mockExeBuffer + MIDDAY_PRICE_TIMER_RVA);
    TEST_CHECK(fabsf(hostPre - clientPre) > 1.5f);

    // 500 seeded poison + reset cycles
    for (int iter = 0; iter < 500; ++iter) {
        const bool isHost = (iter & 1) == 0;
        const unsigned long long simTick = 1ULL + (SmokePoison_NextU64(&rng) % 5000ULL);
        SmokePoison_ApplyFrameDivergence(g_mockExeBuffer, isHost, simTick, 0x20261130ULL);
        SmokePoison_DivergePreResyncTimers(g_mockExeBuffer, isHost);

        // Safe modifier keys / mouse buttons must never set VK_ESCAPE (0x1B) or click-edge (+0x301)
        TEST_CHECK(g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x1Bu] == 0);
        TEST_CHECK(g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x301u] == 0);

        Determinism_ResetFrameCountersForTest(g_mockExeBuffer);
        TEST_CHECK(*(const float*)(g_mockExeBuffer + MIDDAY_PRICE_TIMER_RVA) == 0.0f);
        TEST_CHECK(*(const int*)(g_mockExeBuffer + 0x9E03B8u) == 0);
        TEST_CHECK(*(const int*)(g_mockExeBuffer + 0x9E0400u) == 0);
    }

    SmokePoison_InitForTest(false, 20261130ULL);
    return true;
}

static bool SubTest_Chaos_CorruptedC3dMeshRenderFuzz()
{
    ResetMockWorldMemory();
    SimPatches_Bind(&g_mockHost);
    uint64_t rng = 0xCAFEBABE12345678ULL;
    std::vector<BYTE> meshBuf(0x100, 0);
    std::vector<BYTE> subArrBuf(0x200, 0);

    for (int iter = 0; iter < 500; ++iter) {
        memset(meshBuf.data(), 0, meshBuf.size());
        const int countVal = static_cast<int>(SmokePoison_NextU64(&rng) % 128ULL) - 4;
        const uint64_t mode = SmokePoison_NextU64(&rng) % 4ULL;
        uintptr_t arrPtr = 0;
        if (mode == 0ULL) arrPtr = 0ULL;
        else if (mode == 1ULL) arrPtr = 0x100ULL + (SmokePoison_NextU64(&rng) % 0x1000ULL);
        else if (mode == 2ULL) arrPtr = 0xDEAD000000000000ULL;
        else arrPtr = reinterpret_cast<uintptr_t>(subArrBuf.data());

        *(int32_t*)(meshBuf.data() + C3D_MESH_SUBMESH_COUNT_OFFSET) = countVal;
        *(uintptr_t*)(meshBuf.data() + C3D_MESH_SUBMESH_ARRAY_OFFSET) = arrPtr;
        const int p5 = static_cast<int>(SmokePoison_NextU64(&rng) % 4ULL) - 1;

        const bool expectedSafe = (mode == 3ULL) && (countVal >= 0);
        TEST_CHECK(SimPatches_IsC3dMeshRenderSafeForTest(meshBuf.data(), p5) == expectedSafe);
        if (!expectedSafe) {
            SimPatches_TestC3dMeshRender(meshBuf.data(), 0, true, false, 0, p5);
        }
    }
    return true;
}

static bool SubTest_Chaos_SwitchCapturePropertyFuzz()
{
    ResetMockWorldMemory();
    Commands_Bind(&g_mockHost);
    BuildingSwitches_Bind(&g_mockHost);
    VehicleSwitches_Bind(&g_mockHost);
    TwoStates_Bind(&g_mockHost);
    Commands_SetSession(COMMANDS_HOST);
    TwoStates_SetMode(COOP_MODE_TWO_STATES);
    BuildingSwitches_Reset();
    VehicleSwitches_Reset();

    std::vector<BYTE> bldType, bld, veh(VEHICLE_STRUCT_BYTES, 0);
    SetupBuildingTypeAndBuilding(bldType, bld, 501u, -600.0f, -400.0f);
    *(uint32_t*)(bld.data() + 0x500) = 0x11112222u;
    *(uint32_t*)(bld.data() + 0x114) = 0x00410042u;

    *(unsigned*)(veh.data() + VEH_ID_OFFSET) = 701u;
    *(float*)(veh.data() + OBJ_POS_OFFSET) = -620.0f;
    *(float*)(veh.data() + OBJ_POS_OFFSET + 8) = -420.0f;
    *(uint32_t*)(veh.data() + 0x610) = 0x33334444u;
    *(uint32_t*)(veh.data() + 0x10C) = 0x00560053u;

    std::vector<BYTE*> mockBlds = { bld.data() };
    std::vector<BYTE*> mockVehs = { veh.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_RVA + WORLD_VEHICLES_OFFSET, mockVehs);

    static const unsigned kViewOnlyBldOffs[] = { BLD_ANIM_SUBMESH_OFFSET, BLD_ANIM_FRAME_OFFSET };
    static const unsigned kViewOnlyVehOffs[] = { VEH_ROCKET_PROGRESS_OFFSET, VEH_TRAIL_BUFFER_OFFSET };
    static const unsigned kValidBldOffs[] = { 0x500u, 0x114u };
    static const unsigned kValidVehOffs[] = { 0x610u, 0x10Cu };

    uint64_t rng = 0x9988776655443322ULL;
    for (int iter = 0; iter < 60; ++iter) {
        // 1. Property: excluded view offsets must NEVER emit lockstep commands
        g_mockExeBuffer[SWITCH_PRESS_RVA] = 1;
        BuildingSwitches_Before(false);
        VehicleSwitches_Before(false);
        const unsigned bvOff = kViewOnlyBldOffs[SmokePoison_NextU64(&rng) % 2ULL];
        const unsigned vvOff = kViewOnlyVehOffs[SmokePoison_NextU64(&rng) % 2ULL];
        const uint32_t origBv = *(uint32_t*)(bld.data() + bvOff);
        const uint32_t origVv = *(uint32_t*)(veh.data() + vvOff);
        *(uint32_t*)(bld.data() + bvOff) = origBv ^ 0x1234u;
        *(uint32_t*)(veh.data() + vvOff) = origVv ^ 0x5678u;
        BuildingSwitches_After(false);
        VehicleSwitches_After(false);
        g_mockExeBuffer[SWITCH_PRESS_RVA] = 0;
        TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));
        *(uint32_t*)(bld.data() + bvOff) = origBv;
        *(uint32_t*)(veh.data() + vvOff) = origVv;

        // 2. Property: valid non-view offsets MUST revert immediately, emit command, and converge after Boundary
        const unsigned bOff = kValidBldOffs[SmokePoison_NextU64(&rng) % 2ULL];
        const unsigned vOff = kValidVehOffs[SmokePoison_NextU64(&rng) % 2ULL];
        const uint32_t oldB = *(uint32_t*)(bld.data() + bOff);
        const uint32_t oldV = *(uint32_t*)(veh.data() + vOff);
        const uint32_t nextB = (oldB ^ 0x00010001u) & 0x00FFFFFFu;
        const uint32_t nextV = (oldV ^ 0x00010001u) & 0x00FFFFFFu;

        g_mockExeBuffer[SWITCH_PRESS_RVA] = 1;
        BuildingSwitches_Before(false);
        VehicleSwitches_Before(false);
        *(uint32_t*)(bld.data() + bOff) = nextB;
        *(uint32_t*)(veh.data() + vOff) = nextV;
        BuildingSwitches_After(false);
        VehicleSwitches_After(false);
        g_mockExeBuffer[SWITCH_PRESS_RVA] = 0;

        TEST_CHECK(*(uint32_t*)(bld.data() + bOff) == oldB);
        TEST_CHECK(*(uint32_t*)(veh.data() + vOff) == oldV);
        TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
        Commands_Boundary(Commands_ApplyEpoch());
        TEST_CHECK(*(uint32_t*)(bld.data() + bOff) == nextB);
        TEST_CHECK(*(uint32_t*)(veh.data() + vOff) == nextV);
    }

    Commands_SetSession(COMMANDS_OFF);
    BuildingSwitches_Reset();
    VehicleSwitches_Reset();
    return true;
}

static bool SubTest_Chaos_TwoStatesInterleaving()
{
    ResetMockWorldMemory();
    Commands_Bind(&g_mockHost);
    TwoStates_Bind(&g_mockHost);
    const double initRub[2] = { 500000.0, 400000.0 };
    const double initUsd[2] = { 200000.0, 150000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    Commands_SetSession(COMMANDS_HOST);

    uint64_t rng = 0x11223344AABBCCDDULL;
    double expectedWest = 500000.0;
    double expectedEast = 400000.0;

    for (int i = 0; i < 200; ++i) {
        const int owner = (SmokePoison_NextU64(&rng) & 1ULL) ? 2 : 1;
        const double delta = static_cast<double>(100ULL + (SmokePoison_NextU64(&rng) % 500ULL));
        TwoStates_BeginCommand(owner);
        double curRub = 0.0;
        (void)SafeReadPod(g_mockExeBuffer + WORLD_RVA + WORLD_RUB_OFFSET, &curRub);
        curRub -= delta;
        (void)SafeWritePod(g_mockExeBuffer + WORLD_RVA + WORLD_RUB_OFFSET, curRub);
        TwoStates_EndCommand(owner);
        if (owner == 1) expectedWest -= delta;
        else expectedEast -= delta;
    }

    const double gotWest = TwoStates_GetRubles(1);
    const double gotEast = TwoStates_GetRubles(2);
    TEST_CHECK(fabs(gotWest - expectedWest) < 1e-6);
    TEST_CHECK(fabs(gotEast - expectedEast) < 1e-6);

    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    return true;
}

static int g_testVehDrainCalls = 0;
static int g_testCityDrainCalls = 0;

static void MockVehDrainHook(BYTE* world)
{
    ++g_testVehDrainCalls;
    if (!world) return;
    uint64_t bBegin = 0, bEnd = 0;
    if (SafeReadPod(world + WORLD_PENDING_VEH_DEL_B_OFFSET, &bBegin) &&
        SafeReadPod(world + WORLD_PENDING_VEH_DEL_B_OFFSET + 8u, &bEnd) &&
        bEnd > bBegin) {
        (void)SafeWritePod(world + WORLD_PENDING_VEH_DEL_B_OFFSET + 8u, bBegin);
        double usd = 0.0;
        if (SafeReadPod(world + WORLD_USD_OFFSET, &usd)) {
            (void)SafeWritePod(world + WORLD_USD_OFFSET, usd + 14862.9961);
        }
    }
}

static void MockCityDrainHook(BYTE* /*world*/)
{
    ++g_testCityDrainCalls;
}

static bool SubTest_Chaos_DeferredDeleteDrainIsolation()
{
    ResetMockWorldMemory();
    Determinism_Bind(&g_mockHost);
    Commands_Bind(&g_mockHost);
    TwoStates_Bind(&g_mockHost);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    (void)SafeWritePod(world + WORLD_RUB_OFFSET, 10000000.0);
    (void)SafeWritePod(world + WORLD_USD_OFFSET, 2778263.0);
    (void)SafeWritePod(world + WORLD_PENDING_VEH_DEL_A_OFFSET, (uint64_t)0x1000);
    (void)SafeWritePod(world + WORLD_PENDING_VEH_DEL_A_OFFSET + 8u, (uint64_t)0x1000);
    (void)SafeWritePod(world + WORLD_PENDING_VEH_DEL_B_OFFSET, (uint64_t)0x2000);
    (void)SafeWritePod(world + WORLD_PENDING_VEH_DEL_B_OFFSET + 8u, (uint64_t)0x2000);
    (void)SafeWritePod(world + WORLD_PENDING_CITY_DEL_OFFSET, (uint64_t)0x3000);
    (void)SafeWritePod(world + WORLD_PENDING_CITY_DEL_OFFSET + 8u, (uint64_t)0x3000);

    g_testVehDrainCalls = 0;
    g_testCityDrainCalls = 0;
    SimPatches_SetDeferredDeleteOverridesForTest(&MockVehDrainHook, &MockCityDrainHook);
    Determinism_SetActiveForTest(true);

    // 1. Held-frame PrivateLate (!isStepFrame && !isApplying) MUST suppress both delete queues.
    SimPatches_InvokeDrainHooksForTest(world, false, false);
    TEST_CHECK(g_testVehDrainCalls == 0);
    TEST_CHECK(g_testCityDrainCalls == 0);

    // 2. Step-frame Late (isStepFrame == true) or active command Apply (isApplying == true) MUST allow draining.
    SimPatches_InvokeDrainHooksForTest(world, true, false);
    TEST_CHECK(g_testVehDrainCalls == 1);
    TEST_CHECK(g_testCityDrainCalls == 1);
    SimPatches_InvokeDrainHooksForTest(world, false, true);
    TEST_CHECK(g_testVehDrainCalls == 2);
    TEST_CHECK(g_testCityDrainCalls == 2);

    // 3. Repro fail_20261130_154247_seed20261130: Host State 1 queues a deferred vehicle sale inside Apply(c).
    // Verify Apply(c) drains world+0x129E8 immediately under TwoStates_BeginCommand(1) -> TwoStates_EndCommand(1):
    // State 1 (West) gets +14862.9961 USD, State 2 (East) stays unchanged, and HeldFrame Late emits ZERO LS_CMD_MONEY.
    const double initRub[2] = { 10000000.0, 5400000.0 };
    const double initUsd[2] = { 2000000.0, 778263.0 };
    TwoStates_OnSessionJoined(false, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd); // simulate Client view (LocalState=2)
    Commands_SetSession(COMMANDS_HOST);
    Commands_AfterFrame(true);

    // Queue a deferred vehicle sale into world+0x129E8 and verify draining under TwoStates_BeginCommand(1) -> EndCommand(1)
    TEST_CHECK(SafeWritePod(world + WORLD_PENDING_VEH_DEL_B_OFFSET + 8u, (uint64_t)0x2010ULL));
    uint64_t endBefore = 0;
    TEST_CHECK(SafeReadPod(world + WORLD_PENDING_VEH_DEL_B_OFFSET + 8u, &endBefore) && endBefore == 0x2010ULL);

    TwoStates_BeginCommand(1);
    SimPatches_DrainDeferredDeletesInCommand(world, true, false);
    TwoStates_EndCommand(1);
    Commands_RecordMoney(); // Determinism_BeforePrepare records post-boundary balances before held Late

    uint64_t endAfter = 0;
    TEST_CHECK(SafeReadPod(world + WORLD_PENDING_VEH_DEL_B_OFFSET + 8u, &endAfter) && endAfter == 0x2000ULL);
    TEST_CHECK(fabs(TwoStates_GetDollars(1) - 2014862.9961) < 1e-3);
    TEST_CHECK(fabs(TwoStates_GetDollars(2) - 778263.0) < 1e-6);

    // Held-frame Late after command drain: queue still empty, Commands_LateBegin/End emits no spurious command.
    Commands_LateBegin();
    SimPatches_InvokeDrainHooksForTest(world, false, false);
    Commands_LateEnd();
    TEST_CHECK(!Commands_Due(100));
    TEST_CHECK(fabs(TwoStates_GetDollars(1) - 2014862.9961) < 1e-3);
    TEST_CHECK(fabs(TwoStates_GetDollars(2) - 778263.0) < 1e-6);

    SimPatches_SetDeferredDeleteOverridesForTest(nullptr, nullptr);
    Determinism_SetActiveForTest(false);
    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    return true;
}

} // namespace

bool Test_ChaosPropertyFuzz()
{
    printf("    [Chaos-1: 500x Poison divergence & timer reset + negative assertion] ...\n"); fflush(stdout);
    if (!SubTest_Chaos_PoisonAndTimerResetInvariant()) return false;

    printf("    [Chaos-2: 500x Corrupted C3D_MESH::Render crash guard fuzz] ...\n"); fflush(stdout);
    if (!SubTest_Chaos_CorruptedC3dMeshRenderFuzz()) return false;

    printf("    [Chaos-3: Building/Vehicle Switch Capture->Revert->Apply property fuzz] ...\n"); fflush(stdout);
    if (!SubTest_Chaos_SwitchCapturePropertyFuzz()) return false;

    printf("    [Chaos-4: 200x TwoStates concurrent attribution interleaving] ...\n"); fflush(stdout);
    if (!SubTest_Chaos_TwoStatesInterleaving()) return false;

    printf("    [Chaos-5: Held-frame deferred vehicle/city delete drain isolation] ...\n"); fflush(stdout);
    if (!SubTest_Chaos_DeferredDeleteDrainIsolation()) return false;

    return true;
}
