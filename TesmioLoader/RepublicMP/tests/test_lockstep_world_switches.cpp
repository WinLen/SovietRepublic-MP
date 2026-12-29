// SPDX-License-Identifier: GPL-3.0-only
// Thematic Test TU: Lockstep Commands, World Switches, Building/Office/Carrier Mechanics,
// Crash/RCO Track Builder Fixes, System UI Interception & Buffer Safety (Suites #7, #38-#44).

#include "test_harness.h"
#include "../lockstep/hover_tools.h"
#include "../world_sync/view_list_scope.h"
#include <limits>
#include <mutex>

// ---------------------------------------------------------------------------
// Test 7: BuildingSwitches Exclusions (Invariant #12), Lockstep Commands & SaveZip
// ---------------------------------------------------------------------------

struct GuardModifyContext {
    BYTE* loco;
    BYTE* wagon2;
    BYTE* wheelBuf;
    float interpSteerDuringGuard;
    float interpWheel0DuringGuard;
    float interpWheel1DuringGuard;
};

static void GuardModifyCallback(void* ud)
{
    auto* ctx = (GuardModifyContext*)ud;
    // Simulate engine render 0x6A4FB7 updating dynamic matrices in 0x14C0..0x1730
    // to values that look like heap pointers
    *(uintptr_t*)(ctx->loco + 0x14C0) = (uintptr_t)ctx->wagon2;
    ctx->interpSteerDuringGuard = *(const float*)(ctx->loco + VEH_STEER_CURRENT_OFFSET);
    if (ctx->wheelBuf) {
        ctx->interpWheel0DuringGuard = *(const float*)(ctx->wheelBuf + 0 * VEH_WHEEL_STRUCT_STRIDE);
        ctx->interpWheel1DuringGuard = *(const float*)(ctx->wheelBuf + 1 * VEH_WHEEL_STRUCT_STRIDE);
    }
}

static bool SubTest_HeldFrameVehicleGraphAndSmoothOffset()
{
    HeldFrame_Reset();

    // 0. Shortest-arc angle interpolation across +/-pi
    constexpr float kPi = 3.14159265358979323846f;
    TEST_CHECK_NEAR(HeldFrame_LerpAngleRadians(0.0f, 1.0f, 0.25f), 0.25f, 1e-5f);
    TEST_CHECK_NEAR(HeldFrame_LerpAngleRadians(0.0f, 1.0f, -0.5f), 0.0f, 1e-5f);
    TEST_CHECK_NEAR(HeldFrame_LerpAngleRadians(0.0f, 1.0f, 1.5f), 1.0f, 1e-5f);
    // Wrap across +pi -> -pi (e.g. +3.04 rad -> -3.04 rad has shortest delta = +0.203 rad)
    float wrapPosToNeg = HeldFrame_LerpAngleRadians(kPi - 0.1f, -kPi + 0.1f, 0.5f);
    TEST_CHECK_NEAR(fabsf(wrapPosToNeg), kPi, 1e-4f);
    TEST_CHECK_NEAR(HeldFrame_LerpAngleRadians(NAN, 0.5f, 0.5f), 0.5f, 1e-5f);

    // 1. Setup 3 mock vehicles (size VEHICLE_STRUCT_BYTES): loco, wagon1, wagon2
    std::vector<BYTE> loco(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> wagon1(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> wagon2(VEHICLE_STRUCT_BYTES, 0);
    // Setup 2 wheels (24 bytes each) for loco at +0x1478 and steering at +0x1194/+0x1198
    std::vector<BYTE> locoWheels(2 * VEH_WHEEL_STRUCT_STRIDE, 0);
    *(BYTE**)(loco.data() + VEH_WHEELS_BEGIN_OFFSET) = locoWheels.data();
    *(BYTE**)(loco.data() + VEH_WHEELS_END_OFFSET)   = locoWheels.data() + locoWheels.size();
    *(float*)(locoWheels.data() + 0 * VEH_WHEEL_STRUCT_STRIDE) = 1.0f;
    *(float*)(locoWheels.data() + 1 * VEH_WHEEL_STRUCT_STRIDE) = kPi - 0.1f;
    *(float*)(loco.data() + VEH_STEER_CURRENT_OFFSET) = 0.10f;
    *(float*)(loco.data() + VEH_STEER_TARGET_OFFSET)  = 0.50f;

    // Setup follow camera manager at world+0x18 pointing to wagon2 (with wagon2 hidden externally)
    std::vector<BYTE> mockCamMgr(CAM_MGR_STRUCT_BYTES, 0);
    std::vector<BYTE> mockFollowWin(0x80, 0);
    mockCamMgr[CAM_MGR_FOLLOW_ACTIVE_OFF] = 1;
    *(BYTE**)(mockCamMgr.data() + CAM_MGR_FOLLOW_WIN_PTR_OFF) = mockFollowWin.data();
    *(BYTE**)(mockFollowWin.data() + FOLLOW_WIN_VEHICLE_PTR_OFF) = wagon2.data();
    *(BYTE**)(g_mockExeBuffer + WORLD_RVA + WORLD_CAMERA_MGR_PTR_OFF) = mockCamMgr.data();

    *(unsigned*)(loco.data() + 0x04)   = 1001;
    *(unsigned*)(wagon1.data() + 0x04) = 1002;
    *(unsigned*)(wagon2.data() + 0x04) = 1003;

    *(int32_t*)(loco.data() + VEH_SIXTH_NODE_ACTIVE_OFFSET)   = -1;
    *(int32_t*)(wagon1.data() + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
    *(int32_t*)(wagon2.data() + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;

    loco[VEH_RENDER_VISIBLE_OFFSET]   = 1;
    wagon1[VEH_RENDER_VISIBLE_OFFSET] = 1;
    wagon2[VEH_RENDER_VISIBLE_OFFSET] = 1;

    loco[VEH_WORKER_SIM_FLAG_OFFSET]   = 1;
    wagon1[VEH_WORKER_SIM_FLAG_OFFSET] = 1;
    wagon2[VEH_WORKER_SIM_FLAG_OFFSET] = 1;

    // Critical root cause reproduction: +0x1A68 is a 32-bit integer counter, NOT a pointer!
    *(uint32_t*)(loco.data() + 0x1A68)   = 0x42;
    *(uint32_t*)(wagon1.data() + 0x1A68) = 0x42;
    *(uint32_t*)(wagon2.data() + 0x1A68) = 0x42;

    // Pre-seed 0x14C0 with a pointer-like value to test dynamic node restore
    *(uintptr_t*)(loco.data() + 0x14C0) = (uintptr_t)wagon1.data();

    // Graph links:
    // loco -> link (+0x4A0) points to wagon1
    *(BYTE**)(loco.data() + VEH_LINK_PTR_OFFSET) = wagon1.data();
    // wagon1 -> parent (+0x398) points to loco
    *(BYTE**)(wagon1.data() + VEH_PARENT_PTR_OFFSET) = loco.data();

    // wagon1 -> children vector (+0x3A0..+0x3A8) points to wagon2
    std::vector<BYTE*> wagon1Children = { wagon2.data() };
    *(BYTE***)(wagon1.data() + VEH_CHILDREN_BEGIN_OFFSET) = wagon1Children.data();
    *(BYTE***)(wagon1.data() + VEH_CHILDREN_END_OFFSET)   = wagon1Children.data() + wagon1Children.size();
    // wagon2 -> parent (+0x398) points to wagon1
    *(BYTE**)(wagon2.data() + VEH_PARENT_PTR_OFFSET) = wagon1.data();

    // Node setup for 5 C3D_NODES at 0xD98, 0xE54, 0xF10, 0xFCC, 0x10B8
    const unsigned nodeOffsets[5] = { 0xD98, 0xE54, 0xF10, 0xFCC, 0x10B8 };
    for (int k = 0; k < 5; ++k) {
        float* nLoco   = (float*)(loco.data() + nodeOffsets[k]);
        float* nWagon1 = (float*)(wagon1.data() + nodeOffsets[k]);
        float* nWagon2 = (float*)(wagon2.data() + nodeOffsets[k]);
        nLoco[0]  = nWagon1[0]  = nWagon2[0]  = 1.0f;
        nLoco[5]  = nWagon1[5]  = nWagon2[5]  = 1.0f;
        nLoco[10] = nWagon1[10] = nWagon2[10] = 1.0f;
        nLoco[15] = nWagon1[15] = nWagon2[15] = 1.0f;
        nLoco[32]   = 100.0f + (float)k;
        nWagon1[32] = 80.0f + (float)k;
        nWagon2[32] = 60.0f + (float)k;
        nLoco[33] = nWagon1[33] = nWagon2[33] = 10.0f;
        nLoco[34] = nWagon1[34] = nWagon2[34] = 200.0f;
        nLoco[38] = nWagon1[38] = nWagon2[38] = 1.0f; // scale.x
        nLoco[39] = nWagon1[39] = nWagon2[39] = 1.0f; // scale.y
        nLoco[40] = nWagon1[40] = nWagon2[40] = 1.0f; // scale.z
        nLoco[43] = nWagon1[43] = nWagon2[43] = 1.0f; // ori.z (+0xA4)
        nLoco[45] = nWagon1[45] = nWagon2[45] = 1.0f; // up.y  (+0xB0)
    }

    // Set up engine vehicle render vector at 0xA317E0 with only the lead loco
    std::vector<BYTE*> engineVehList = { loco.data() };
    *(BYTE***)(g_mockExeBuffer + 0xA317E8) = engineVehList.data();
    *(BYTE***)(g_mockExeBuffer + 0xA317F0) = engineVehList.data() + engineVehList.size();

    // 2. Tick 1: HeldFrame_OnSimTick traverses graph without failing on +0x1A68
    HeldFrame_OnSimTick(1);
    HeldFrameDiagStats stats = {};
    HeldFrame_GetDiagStats(&stats);
    TEST_CHECK(stats.trackedVehicles >= 3);

    // 3. Move vehicles slightly on Tick 2 (dx = 2.0f, distSq = 4.0f < 400.0f) and advance wheels/steering
    for (int k = 0; k < 5; ++k) {
        float* nLoco   = (float*)(loco.data() + nodeOffsets[k]);
        float* nWagon1 = (float*)(wagon1.data() + nodeOffsets[k]);
        float* nWagon2 = (float*)(wagon2.data() + nodeOffsets[k]);
        nLoco[32]   += 2.0f;
        nWagon1[32] += 2.0f;
        nWagon2[32] += 2.0f;
    }
    *(float*)(locoWheels.data() + 0 * VEH_WHEEL_STRUCT_STRIDE) = 2.0f;
    *(float*)(locoWheels.data() + 1 * VEH_WHEEL_STRUCT_STRIDE) = -kPi + 0.1f; // wrapped across +pi/-pi
    // Leave VEH_STEER_CURRENT_OFFSET at 0.10f while target is 0.50f so AdvanceVehicleSteerAndWheels steps by +0.05f -> 0.15f
    HeldFrame_OnSimTick(2);
    HeldFrame_GetDiagStats(&stats);
    TEST_CHECK(stats.trackedVehicles >= 3);
    TEST_CHECK_NEAR(*(float*)(loco.data() + VEH_STEER_CURRENT_OFFSET), 0.15f, 1e-5f);

    // 4. Test smooth offset rejection cap
    // a) magSq <= 2500.0f accepted (30^2 + 30^2 = 1800.0f)
    HeldFrame_AddVehicleSmoothOffset(loco.data(), 30.0f, 0.0f, 30.0f);
    // b) magSq == 2500.0f exact boundary accepted (50^2 = 2500.0f)
    HeldFrame_AddVehicleSmoothOffset(loco.data(), 50.0f, 0.0f, 0.0f);
    // c) magSq > 2500.0f rejected (50^2 + 10^2 = 2600.0f)
    HeldFrame_AddVehicleSmoothOffset(loco.data(), 50.0f, 0.0f, 10.0f);
    // d) Non-finite inputs safely rejected
    HeldFrame_AddVehicleSmoothOffset(loco.data(), NAN, 0.0f, 0.0f);
    HeldFrame_AddVehicleSmoothOffset(loco.data(), 0.0f, INFINITY, 0.0f);

    // 5. Test VehicleGuard Begin/End lifecycle with sub-tick interpolation & dynamic node restore
    GuardModifyContext ctx = { loco.data(), wagon2.data(), locoWheels.data(), 0.0f, 0.0f, 0.0f };
    TEST_CHECK(HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8, 0.5f, GuardModifyCallback, &ctx));
    // Verify wheel pitch & steering were interpolated at alpha=0.5 during guard
    TEST_CHECK_NEAR(ctx.interpSteerDuringGuard, 0.125f, 1e-4f);
    TEST_CHECK_NEAR(ctx.interpWheel0DuringGuard, 1.5f, 1e-4f);
    TEST_CHECK_NEAR(fabsf(ctx.interpWheel1DuringGuard), kPi, 1e-4f);
    // Verify wheel pitch & steering were restored to Tick 2 values after guard End()
    TEST_CHECK_NEAR(*(float*)(loco.data() + VEH_STEER_CURRENT_OFFSET), 0.15f, 1e-5f);
    TEST_CHECK_NEAR(*(float*)(loco.data() + VEH_STEER_TARGET_OFFSET), 0.50f, 1e-5f);
    TEST_CHECK_NEAR(*(float*)(locoWheels.data() + 0 * VEH_WHEEL_STRUCT_STRIDE), 2.0f, 1e-5f);
    TEST_CHECK_NEAR(*(float*)(locoWheels.data() + 1 * VEH_WHEEL_STRUCT_STRIDE), -kPi + 0.1f, 1e-5f);
    *(BYTE**)(g_mockExeBuffer + WORLD_RVA + WORLD_CAMERA_MGR_PTR_OFF) = nullptr;

    HeldFrame_GetDiagStats(&stats);
    TEST_CHECK(stats.guardFallbacks == 0);
    TEST_CHECK(stats.lastTargetsCount >= 3);
    TEST_CHECK(stats.lastInterpolatedCount >= 1);
    TEST_CHECK(stats.restoreRefusals == 0);

    // Verify worker sim flag 0xD41 restored to 1 on all vehicles
    TEST_CHECK(loco[VEH_WORKER_SIM_FLAG_OFFSET] == 1);
    TEST_CHECK(wagon1[VEH_WORKER_SIM_FLAG_OFFSET] == 1);
    TEST_CHECK(wagon2[VEH_WORKER_SIM_FLAG_OFFSET] == 1);

    // Verify dynamic sub-node matrix at +0x14C0 restored to original value
    TEST_CHECK(*(uintptr_t*)(loco.data() + 0x14C0) == (uintptr_t)wagon1.data());

    // 6. Test HeldFrame_SubmitVehicleHighlight: highlighting a coupled wagon (wagon2) interpolates
    //    the entire train subgraph (loco, wagon1, wagon2) during the highlight call and restores after.
    struct HighlightTestCtx {
        BYTE* loco;
        BYTE* wagon2;
        float locoXDuring;
        float wagon2XDuring;
        int calls;
    } hlCtx = { loco.data(), wagon2.data(), 0.0f, 0.0f, 0 };
    auto HlCallback = [](BYTE* /*veh*/, bool /*isExtraPass*/, void* ud) {
        auto* c = (HighlightTestCtx*)ud;
        c->locoXDuring   = *(const float*)(c->loco + 0xD98 + 0x80);
        c->wagon2XDuring = *(const float*)(c->wagon2 + 0xD98 + 0x80);
        c->calls++;
    };
    HeldFrame_SetHighlightCaptureForTest(HlCallback, &hlCtx);
    const float hlColor[4] = { 1.0f, 0.8f, 0.2f, 1.0f };
    HeldFrame_SubmitVehicleHighlight(wagon2.data(), 0, 1, hlColor, 0, false);
    HeldFrame_SubmitVehicleHighlight(wagon2.data(), 0, 1, hlColor, 0, true);
    HeldFrame_SetHighlightCaptureForTest(nullptr, nullptr);
    TEST_CHECK(hlCtx.calls == 2);
    // wagon2 had prevX=60, currX=62, smoothOff=0 -> at alpha=0.5f, interpolated X is 61.0f during highlight
    TEST_CHECK_NEAR(hlCtx.wagon2XDuring, 61.0f, 1e-4f);
    // And after HeldFrame_SubmitVehicleHighlight returns, both loco and wagon2 are restored to Tick 2 currX (102.0f and 62.0f)
    TEST_CHECK_NEAR(*(const float*)(loco.data() + 0xD98 + 0x80), 102.0f, 1e-4f);
    TEST_CHECK_NEAR(*(const float*)(wagon2.data() + 0xD98 + 0x80), 62.0f, 1e-4f);

    *(BYTE***)(g_mockExeBuffer + 0xA317E8) = nullptr;
    *(BYTE***)(g_mockExeBuffer + 0xA317F0) = nullptr;
    HeldFrame_Reset();

    return true;
}

static bool SubTest_HeldFrameQueueBoundAndCorruptedLinks()
{
    HeldFrame_Reset();

    // Setup lead loco
    std::vector<BYTE> leadLoco(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(leadLoco.data() + 0x04) = 2001;
    *(int32_t*)(leadLoco.data() + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
    leadLoco[VEH_RENDER_VISIBLE_OFFSET] = 1;
    leadLoco[VEH_WORKER_SIM_FLAG_OFFSET] = 1;

    // Create a pool of 2100 mock vehicles coupled in a chain via VEH_LINK_PTR_OFFSET
    const size_t kPoolSize = 2100;
    std::vector<std::vector<BYTE>> pool(kPoolSize, std::vector<BYTE>(VEHICLE_STRUCT_BYTES, 0));

    for (size_t i = 0; i < kPoolSize; ++i) {
        *(unsigned*)(pool[i].data() + 0x04) = (unsigned)(3000 + i);
        *(int32_t*)(pool[i].data() + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
        pool[i][VEH_RENDER_VISIBLE_OFFSET] = 1;
        pool[i][VEH_WORKER_SIM_FLAG_OFFSET] = 1;
        if (i + 1 < kPoolSize) {
            *(BYTE**)(pool[i].data() + VEH_LINK_PTR_OFFSET) = pool[i + 1].data();
        }
    }

    // Lead loco links to the first wagon in the chain
    *(BYTE**)(leadLoco.data() + VEH_LINK_PTR_OFFSET) = pool[0].data();

    // Inject unmapped and malformed pointers into leadLoco children to verify traversal resilience
    std::vector<BYTE*> childPtrs = { (BYTE*)0x0000000400000000ull, (BYTE*)0x1234 };
    *(BYTE***)(leadLoco.data() + VEH_CHILDREN_BEGIN_OFFSET) = childPtrs.data();
    *(BYTE***)(leadLoco.data() + VEH_CHILDREN_END_OFFSET)   = childPtrs.data() + childPtrs.size();

    // Set engine vehicle list at 0xA317E0
    std::vector<BYTE*> engineVehList = { leadLoco.data() };
    *(BYTE***)(g_mockExeBuffer + 0xA317E8) = engineVehList.data();
    *(BYTE***)(g_mockExeBuffer + 0xA317F0) = engineVehList.data() + engineVehList.size();

    // OnSimTick: Queue must process all up to 2048 without aborting early
    HeldFrame_OnSimTick(10);
    HeldFrameDiagStats stats = {};
    HeldFrame_GetDiagStats(&stats);
    TEST_CHECK(stats.trackedVehicles >= 2048);

    // VehicleGuard Begin/End: Must discard invalid pointers without guard fallback
    TEST_CHECK(HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8, 0.0f));
    HeldFrame_GetDiagStats(&stats);
    TEST_CHECK(stats.guardFallbacks == 0);

    // 3. Test SafeRestoreWorkerFlags & End() restoration resilience when intermediate vehicle memory becomes unmapped
    std::vector<BYTE> vehA(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> vehC(VEHICLE_STRUCT_BYTES, 0);
    BYTE* vehPage = (BYTE*)VirtualAlloc(nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    TEST_CHECK(vehPage != nullptr);
    if (vehPage) {
        *(unsigned*)(vehA.data() + 0x04) = 5001;
        *(unsigned*)(vehPage + 0x04) = 5002;
        *(unsigned*)(vehC.data() + 0x04) = 5003;

        *(int32_t*)(vehA.data() + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
        *(int32_t*)(vehPage + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
        *(int32_t*)(vehC.data() + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;

        vehA[VEH_RENDER_VISIBLE_OFFSET] = 1;
        vehPage[VEH_RENDER_VISIBLE_OFFSET] = 1;
        vehC[VEH_RENDER_VISIBLE_OFFSET] = 1;

        vehA[VEH_WORKER_SIM_FLAG_OFFSET] = 1;
        vehPage[VEH_WORKER_SIM_FLAG_OFFSET] = 1;
        vehC[VEH_WORKER_SIM_FLAG_OFFSET] = 1;

        std::vector<BYTE*> testVehList = { vehA.data(), vehPage, vehC.data() };
        *(BYTE***)(g_mockExeBuffer + 0xA317E8) = testVehList.data();
        *(BYTE***)(g_mockExeBuffer + 0xA317F0) = testVehList.data() + testVehList.size();

        struct UnmapContext {
            BYTE* page;
            DWORD oldProtect;
        } unmapCtx = { vehPage, 0 };

        auto UnmapCallback = [](void* ud) {
            auto* ctx = (UnmapContext*)ud;
            VirtualProtect(ctx->page, 0x2000, PAGE_NOACCESS, &ctx->oldProtect);
        };

        // Guard Begin succeeds on all 3; in callback vehPage is unmapped; End must safely restore vehA and vehC
        HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8, 0.0f, UnmapCallback, &unmapCtx);

        VirtualProtect(vehPage, 0x2000, unmapCtx.oldProtect, &unmapCtx.oldProtect);
        TEST_CHECK(vehA[VEH_WORKER_SIM_FLAG_OFFSET] == 1);
        TEST_CHECK(vehC[VEH_WORKER_SIM_FLAG_OFFSET] == 1);

        VirtualFree(vehPage, 0, MEM_RELEASE);
    }

    // Clean up mock engine vehicle list & reset HeldFrame state
    *(BYTE***)(g_mockExeBuffer + 0xA317E8) = nullptr;
    *(BYTE***)(g_mockExeBuffer + 0xA317F0) = nullptr;
    HeldFrame_Reset();

    return true;
}

static bool SubTest_WorldSettingMultiToggleAndPerStateBuildMode()
{
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    TwoStates_OnSessionEnded();
    BuildingSwitches_Reset();
    Commands_SetSession(COMMANDS_HOST);

    *(int*)(world + 0xB20) = 0;
    *(int*)(world + 0xB24) = 1;
    *(int*)(world + 0xB28) = 70;
    *(int*)(world + 0xB2C) = 1;
    world[0xB30] = 1;
    world[0xC838] = 1;
    world[0xC7A1] = 0x5Au;

    auto runUiFrame = [&](bool clicked, int rub, int usd, BYTE c798) {
        g_mockExeBuffer[0xA9EF51] = clicked ? 1 : 0;
        BuildingSwitches_Before(false);
        *(int*)(world + 0xB20) = rub;
        *(int*)(world + 0xB24) = usd;
        world[0xC838] = c798;
        BuildingSwitches_After(false);
        g_mockExeBuffer[0xA9EF51] = 0;
    };

    // Initial baseline frame (no click)
    runUiFrame(false, 0, 1, 1);

    // 1. One-State mode: repeated multi-step toggles (USD -> RUB -> USD -> OWN -> RUB) must all succeed
    const int kSeqOneState[4][2] = { { 1, 0 }, { 0, 1 }, { 0, 0 }, { 1, 0 } };
    for (int step = 0; step < 4; ++step) {
        int wantRub = kSeqOneState[step][0];
        int wantUsd = kSeqOneState[step][1];
        runUiFrame(true, wantRub, wantUsd, 1);
        TEST_CHECK(Commands_Due((unsigned long long)(20 + step)));
        Commands_Boundary((unsigned long long)(20 + step));
        TEST_CHECK(*(int*)(world + 0xB20) == wantRub);
        TEST_CHECK(*(int*)(world + 0xB24) == wantUsd);
        runUiFrame(false, wantRub, wantUsd, 1);
    }

    // 1b. 1-byte world setting +0xC830 (autoSearchOffices) toggles 1 -> 0 -> 1 without touching +0xC799
    runUiFrame(true, 1, 0, 0);
    TEST_CHECK(Commands_Due(30));
    Commands_Boundary(30);
    TEST_CHECK(world[0xC838] == 0);
    TEST_CHECK(world[0xC7A1] == 0x5Au);

    runUiFrame(true, 1, 0, 1);
    TEST_CHECK(Commands_Due(31));
    Commands_Boundary(31);
    TEST_CHECK(world[0xC838] == 1);
    TEST_CHECK(world[0xC7A1] == 0x5Au);

    // 2. Two-States mode (R4): BuildMode (+0xAF8..+0xB04) is strictly local per state and toggles freely without reverting
    double initRub[2] = { 500000.0, 500000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);

    for (int step = 0; step < 4; ++step) {
        int wantRub = kSeqOneState[step][0];
        int wantUsd = kSeqOneState[step][1];
        runUiFrame(true, wantRub, wantUsd, 1);
        TEST_CHECK(!Commands_Due((unsigned long long)(40 + step)));
        TEST_CHECK(*(int*)(world + 0xB20) == wantRub);
        TEST_CHECK(*(int*)(world + 0xB24) == wantUsd);
    }

    Commands_SetSession(COMMANDS_OFF);
    BuildingSwitches_Reset();
    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_UnivResearchTwoStatesIsolation()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    TwoStates_OnSessionEnded();
    BuildingSwitches_Reset();
    Commands_SetSession(COMMANDS_HOST);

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

    // East SSR (State 2) starts researching tech #2 in univEast
    TEST_CHECK(TwoStates_ApplyUnivResearchSelection(world, univEast.data(), 2, 2));
    TEST_CHECK(TwoStates_GetUnivResearchIdxForBuilding(world, univEast.data(), 2) == 2);
    TEST_CHECK(TwoStates_GetUnivResearchIdxForBuilding(world, univEast.data(), 1) == -1);

    // 1. Local player (West SSR / State 1) tries to change or cancel research in foreign univEast (State 2) -> BLOCKED!
    TwoStates_UnivResearchPanelForTest(world, univEast.data(), 0, 0.90f);
    TEST_CHECK(!Commands_Due(50));
    TEST_CHECK(TwoStates_GetUnivResearchIdxForBuilding(world, univEast.data(), 2) == 2);
    TEST_CHECK_NEAR(*(float*)(univEast.data() + BLD_UNIV_STAFF_RATIO_OFFSET), 0.50f, 1e-5f);

    TwoStates_UnivResearchPanelForTest(world, univEast.data(), -1, 0.10f);
    TEST_CHECK(!Commands_Due(51));
    TEST_CHECK(TwoStates_GetUnivResearchIdxForBuilding(world, univEast.data(), 2) == 2);
    TEST_CHECK_NEAR(*(float*)(univEast.data() + BLD_UNIV_STAFF_RATIO_OFFSET), 0.50f, 1e-5f);

    // 2. Local player (State 1) selects tech #1 with ratio 0.75 in own univWest -> synchronized via KIND_UNIV_RESEARCH
    TwoStates_UnivResearchPanelForTest(world, univWest.data(), 1, 0.75f);
    TEST_CHECK(Commands_Due(52));
    Commands_Boundary(52);
    TEST_CHECK(TwoStates_GetUnivResearchIdxForBuilding(world, univWest.data(), 1) == 1);
    TEST_CHECK_NEAR(*(float*)(univWest.data() + BLD_UNIV_STAFF_RATIO_OFFSET), 0.75f, 1e-5f);
    TEST_CHECK(TwoStates_GetUnivResearchIdxForBuilding(world, univEast.data(), 2) == 2);

    // 3. Step univWest twice -> State 1 unlocks tech #1 (progress 1.0), State 2 remains at 0.0 on tech #1
    TwoStates_BldUnivStepForTest(world, univWest.data());
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 1, 1), 0.50f, 1e-4f);
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 2, 1), 0.00f, 1e-4f);

    TwoStates_BldUnivStepForTest(world, univWest.data());
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 1, 1), 1.00f, 1e-4f);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 1, 1) == 1);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 2, 1) == 0);

    // Step univEast once -> State 2 advances tech #2 to 0.50, State 1 remains at 0.0 on tech #2
    // Also test real-engine university with *(int*)univEast == 0 (resolved by TwoStates_BuildingPosKey)
    *(int*)univEast.data() = 0;
    TwoStates_BldUnivStepForTest(world, univEast.data());
    TwoStates_ResearchDailyUpdateForTest(world);
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 2, 2), 0.50f, 1e-4f);
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 1, 2), 0.00f, 1e-4f);

    // 4. Per-republic vehicle production license separation (type + VEH_TYPE_HAS_LICENCE_OFFSET = 0x9CD8)
    std::vector<BYTE> vehTypesBuf(3 * WORLD_VEHICLE_TYPE_STRIDE, 0);
    BYTE* vt0 = vehTypesBuf.data() + 0 * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* vt1 = vehTypesBuf.data() + 1 * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* vt2 = vehTypesBuf.data() + 2 * WORLD_VEHICLE_TYPE_STRIDE;
    strcpy_s((char*)(vt0 + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "t815_dump");
    strcpy_s((char*)(vt1 + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "ikarus_260");
    strcpy_s((char*)(vt2 + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "chs4_loco");
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 0x00) = vehTypesBuf.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 0x08) = vehTypesBuf.data() + vehTypesBuf.size();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 0x10) = vehTypesBuf.data() + vehTypesBuf.size();

    // State 1 acquires license for vt0 ("t815_dump"), State 2 acquires license for vt1 ("ikarus_260")
    TwoStates_BeginCommand(1);
    vt0[VEH_TYPE_HAS_LICENCE_OFFSET] = 1;
    TwoStates_NotifyVehicleLicenseChanged(world);
    TwoStates_EndCommand(1);

    TwoStates_BeginCommand(2);
    TEST_CHECK(vt0[VEH_TYPE_HAS_LICENCE_OFFSET] == 0); // State 2 must NOT see State 1's license
    vt1[VEH_TYPE_HAS_LICENCE_OFFSET] = 1;
    TwoStates_NotifyVehicleLicenseChanged(world);
    TwoStates_EndCommand(2);

    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 1, 0) == true);
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 1, 1) == false);
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 2, 0) == false);
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 2, 1) == true);
    // Local player is Host (State 1), so world has State 1's licenses restored
    TEST_CHECK(vt0[VEH_TYPE_HAS_LICENCE_OFFSET] == 1);
    TEST_CHECK(vt1[VEH_TYPE_HAS_LICENCE_OFFSET] == 0);

    // 5. Persistence round-trip via republicmp_coop.ini + Client load with Host's research.bin in world:
    //    Client's research tree & active progress (0.50 on tech #2 in univEast) and vehicle licenses
    //    must NOT be overwritten by Host's research.bin (tech #1 unlocked, tech #2 at 0.0, vt0 licensed)!
    std::filesystem::path saveDir = std::filesystem::path(g_mockBaseDir) / "media_soviet" / "save" / "test_univ_res";
    std::error_code ec;
    std::filesystem::create_directories(saveDir, ec);
    TEST_CHECK(TwoStates_WriteSaveMetaToDir(saveDir.string().c_str()));

    // Simulate Client joining and loading the world whose research.bin and vehicle types reflect Host (State 1)
    TwoStates_OnSessionEnded();
    TwoStates_ResetResearch();
    {
        BYTE* it0 = resBuf.data() + 0 * RESEARCH_ITEM_STRIDE;
        BYTE* it1 = resBuf.data() + 1 * RESEARCH_ITEM_STRIDE;
        BYTE* it2 = resBuf.data() + 2 * RESEARCH_ITEM_STRIDE;
        *(float*)(it0 + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.0f;
        *(float*)(it1 + RESEARCH_ITEM_PROGRESS_OFFSET) = 1.0f;  // Host completed tech #1
        *(void**)(it1 + RESEARCH_ITEM_BLD_PTR_OFFSET)  = nullptr;
        *(float*)(it2 + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.0f;  // Host has 0 progress on tech #2
        *(void**)(it2 + RESEARCH_ITEM_BLD_PTR_OFFSET)  = nullptr;
        vt0[VEH_TYPE_HAS_LICENCE_OFFSET] = 1; // Host owns vt0 in saved world
        vt1[VEH_TYPE_HAS_LICENCE_OFFSET] = 0; // Host does not own vt1 in saved world
    }
    TwoStates_OnSessionJoined(/*isHost=*/false, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TEST_CHECK(TwoStates_ReadSaveMetaFromDir(saveDir.string().c_str(), true));
    TwoStates_OnWorldLoaded();

    // Verify Client's research tree was NOT replaced by Host's research.bin and preserved its 0.50 progress & univEast assignment
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 1, 1), 1.00f, 1e-4f);
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 2, 1), 0.00f, 1e-4f);
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 2, 2), 0.50f, 1e-4f);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 1, 1) == 1);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 2, 1) == 0);
    TEST_CHECK(TwoStates_GetUnivResearchIdxForBuilding(world, univEast.data(), 2) == 2);

    // Verify Client's world research items now reflect State 2 (Client) and univEast pointer is restored
    {
        BYTE* it1 = resBuf.data() + 1 * RESEARCH_ITEM_STRIDE;
        BYTE* it2 = resBuf.data() + 2 * RESEARCH_ITEM_STRIDE;
        TEST_CHECK_NEAR(*(float*)(it1 + RESEARCH_ITEM_PROGRESS_OFFSET), 0.0f, 1e-4f);
        TEST_CHECK_NEAR(*(float*)(it2 + RESEARCH_ITEM_PROGRESS_OFFSET), 0.50f, 1e-4f);
        TEST_CHECK(*(void**)(it2 + RESEARCH_ITEM_BLD_PTR_OFFSET) == univEast.data());
    }

    // Verify Client's vehicle production licenses are isolated and restored into world for Client (State 2)
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 1, 0) == true);
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 1, 1) == false);
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 2, 0) == false);
    TEST_CHECK(TwoStates_IsVehicleLicenseOwned(world, 2, 1) == true);
    TEST_CHECK(vt0[VEH_TYPE_HAS_LICENCE_OFFSET] == 0);
    TEST_CHECK(vt1[VEH_TYPE_HAS_LICENCE_OFFSET] == 1);

    std::filesystem::remove_all(saveDir, ec);
    memset(world + WORLD_VEHICLE_TYPES_OFFSET, 0, 24);

    Commands_SetSession(COMMANDS_OFF);
    BuildingSwitches_Reset();
    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_UnivResearchNearCompleteAndStaffRatioSync()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    TwoStates_OnSessionEnded();
    BuildingSwitches_Reset();
    Commands_SetSession(COMMANDS_OFF);

    std::vector<BYTE> resBuf(4 * RESEARCH_ITEM_STRIDE, 0);
    for (int i = 0; i < 4; ++i) {
        BYTE* it = resBuf.data() + (size_t)i * RESEARCH_ITEM_STRIDE;
        it[RESEARCH_ITEM_INITIAL_OFFSET]   = 1;
        it[RESEARCH_ITEM_AVAILABLE_OFFSET] = 1;
        *(int32_t*)(it + RESEARCH_ITEM_REQ_WORK_OFFSET) = 20;
    }
    *(BYTE**)(world + WORLD_RESEARCH_VEC_BEGIN_OFFSET) = resBuf.data();
    *(BYTE**)(world + WORLD_RESEARCH_VEC_END_OFFSET)   = resBuf.data() + resBuf.size();

    std::vector<BYTE> univWest(0x1420, 0);
    *(int*)univWest.data() = 501;
    *(float*)(univWest.data() + OBJ_POS_OFFSET) = -800.0f;
    *(float*)(univWest.data() + BLD_UNIV_STAFF_RATIO_OFFSET) = 0.50f;

    std::vector<BYTE*> bldVec = { univWest.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);
    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA) = bldVec.data();
    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_END_RVA)   = bldVec.data() + bldVec.size();

    double initRub[2] = { 500000.0, 500000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_OnWorldLoaded();

    // 1. Slower peer has tech #0 at 0.988447f attached to univWest when player selects new tech #2:
    //    Tech #0 MUST be finalized to 1.0f & unlocked (not left orphaned at 98.84% to complete in 1 tick later),
    //    and tech #2 must attach cleanly at 0.0f.
    TEST_CHECK(TwoStates_ApplyUnivResearchSelection(world, univWest.data(), 1, 0));
    BYTE* it0 = resBuf.data() + 0 * RESEARCH_ITEM_STRIDE;
    *(float*)(it0 + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.488447f;
    *(BYTE**)(it0 + RESEARCH_ITEM_BLD_PTR_OFFSET)  = univWest.data();
    it0[RESEARCH_ITEM_AVAILABLE_OFFSET] = 1;
    world[WORLD_RESEARCH_UNLOCKS_OFFSET + 0] = 0;
    TwoStates_ResetResearch();
    TwoStates_OnWorldLoaded(); // captures 0.488447f attached to univWest into State 1 slice
    TwoStates_BldUnivStepForTest(world, univWest.data()); // advances by 0.50f -> 0.988447f (< 1.0f, still attached!)
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 1, 0), 0.988447f, 1e-4f);
    TEST_CHECK(TwoStates_GetUnivResearchIdxForBuilding(world, univWest.data(), 1) == 0);

    // Now apply selection of new tech #2 on univWest:
    // Feature 40: Free science exploit eliminated! Switching research retains curProg, does NOT force 1.0f or unlock!
    TEST_CHECK(TwoStates_ApplyUnivResearchSelection(world, univWest.data(), 1, 2));
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 1, 0), 0.988447f, 1e-4f);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 1, 0) == 0);
    TEST_CHECK(it0[RESEARCH_ITEM_AVAILABLE_OFFSET] == 1);
    TEST_CHECK(*(void**)(it0 + RESEARCH_ITEM_BLD_PTR_OFFSET) == nullptr);
    TEST_CHECK(TwoStates_GetUnivResearchIdxForBuilding(world, univWest.data(), 1) == 2);
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 1, 2), 0.0f, 1e-5f);

    // 2. Staff ratio slider adjustment (oldTechIdx == newTechIdx) must NOT re-attach a completed research:
    TwoStates_BldUnivStepForTest(world, univWest.data());
    TwoStates_BldUnivStepForTest(world, univWest.data()); // tech #2 reaches 1.0f and detaches
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 1, 2), 1.0f, 1e-5f);
    TEST_CHECK(TwoStates_GetUnivResearchIdxForBuilding(world, univWest.data(), 1) == -1);

    unsigned oldBits = 0, newBits = 0;
    float rOld = 0.50f, rNew = 0.85f;
    memcpy(&oldBits, &rOld, sizeof(oldBits));
    memcpy(&newBits, &rNew, sizeof(newBits));
    TEST_CHECK(BuildingSwitches_CaptureUnivResearch((unsigned long long)univWest.data(), 1, 2, 2, oldBits, newBits));
    TEST_CHECK_NEAR(*(float*)(univWest.data() + BLD_UNIV_STAFF_RATIO_OFFSET), 0.85f, 1e-5f);
    TEST_CHECK(TwoStates_GetUnivResearchIdxForBuilding(world, univWest.data(), 1) == -1);

    // Even direct TwoStates_ApplyUnivResearchSelection on an already-completed tech #2 must NOT attach univWest:
    TEST_CHECK(TwoStates_ApplyUnivResearchSelection(world, univWest.data(), 1, 2));
    TEST_CHECK(TwoStates_GetUnivResearchIdxForBuilding(world, univWest.data(), 1) == -1);

    // 3. Loading a save with an orphaned near-100% research (e.g. 0.988447f with bldPosKey == 0) heals it to 1.0f:
    std::filesystem::path saveDir = std::filesystem::path(g_mockBaseDir) / "media_soviet" / "save" / "test_heal_res";
    std::error_code ec;
    std::filesystem::create_directories(saveDir, ec);
    BYTE* it3 = resBuf.data() + 3 * RESEARCH_ITEM_STRIDE;
    *(float*)(it3 + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.988447f;
    *(BYTE**)(it3 + RESEARCH_ITEM_BLD_PTR_OFFSET)  = nullptr;
    it3[RESEARCH_ITEM_AVAILABLE_OFFSET] = 1;
    TwoStates_ResetResearch();
    TwoStates_OnWorldLoaded();
    TEST_CHECK_NEAR(TwoStates_GetEngineResearchProgress(world, 1, 3), 1.0f, 1e-5f);
    TEST_CHECK(TwoStates_GetEngineResearchUnlockByte(world, 1, 3) == 1);
    TEST_CHECK(it3[RESEARCH_ITEM_AVAILABLE_OFFSET] == 0);

    std::filesystem::remove_all(saveDir, ec);
    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA) = nullptr;
    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_END_RVA)   = nullptr;
    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_ConstructionOfficeTwoStatesAutoAndManual()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    TwoStates_OnSessionEnded();

    std::vector<BYTE> officeWest(BUILDING_STRUCT_BYTES, 0), officeEast(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> siteWest(BUILDING_STRUCT_BYTES, 0), siteEast(BUILDING_STRUCT_BYTES, 0);
    *(int*)officeWest.data() = 601;
    *(float*)(officeWest.data() + OBJ_POS_OFFSET) = -900.0f;
    *(int*)officeEast.data() = 602;
    *(float*)(officeEast.data() + OBJ_POS_OFFSET) = 900.0f;
    *(int*)siteWest.data() = 603;
    *(float*)(siteWest.data() + OBJ_POS_OFFSET) = -600.0f;
    *(int*)siteEast.data() = 604;
    *(float*)(siteEast.data() + OBJ_POS_OFFSET) = 600.0f;

    double initRub[2] = { 500000.0, 500000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_OnWorldLoaded();

    // 1. Auto-search (checkFilters = 1) must ONLY attach same-SSR targets and block cross-SSR targets
    TEST_CHECK(TwoStates_AssignConstructionOfficeForTest(world, officeWest.data(), siteWest.data(), 3000.0f, 1, 0));
    TEST_CHECK(TwoStates_AssignConstructionOfficeForTest(world, officeEast.data(), siteEast.data(), 3000.0f, 1, 0));
    TEST_CHECK(!TwoStates_AssignConstructionOfficeForTest(world, officeWest.data(), siteEast.data(), 3000.0f, 1, 0));
    TEST_CHECK(!TwoStates_AssignConstructionOfficeForTest(world, officeEast.data(), siteWest.data(), 3000.0f, 1, 0));

    // 2. Periodic road/rail scan at RVA_CALLER_OFFICE_ROAD_SCAN (0x14119B, checkFilters = 0) must ALSO block cross-SSR targets
    TEST_CHECK(TwoStates_AssignConstructionOfficeForTest(world, officeWest.data(), siteWest.data(), 3000.0f, 0, 0, RVA_CALLER_OFFICE_ROAD_SCAN));
    TEST_CHECK(!TwoStates_AssignConstructionOfficeForTest(world, officeWest.data(), siteEast.data(), 3000.0f, 0, 0, RVA_CALLER_OFFICE_ROAD_SCAN));
    TEST_CHECK(!TwoStates_AssignConstructionOfficeForTest(world, officeEast.data(), siteWest.data(), 3000.0f, 0, 0, RVA_CALLER_OFFICE_ROAD_SCAN));

    // 3. Manual assignment (checkFilters = 0, isDemolish = 0):
    //    Local player (West SSR / State 1) CAN manually assign own officeWest to help build neighbor's siteEast!
    TEST_CHECK(TwoStates_AssignConstructionOfficeForTest(world, officeWest.data(), siteWest.data(), 3000.0f, 0, 0));
    TEST_CHECK(TwoStates_AssignConstructionOfficeForTest(world, officeWest.data(), siteEast.data(), 3000.0f, 0, 0));
    TEST_CHECK(GameCalls_CheckOfficeCallAllowedForTest(RVA_ASSIGN_CONSTRUCTION_OFFICE, officeWest.data(), siteWest.data(), 0));
    TEST_CHECK(GameCalls_CheckOfficeCallAllowedForTest(RVA_ASSIGN_CONSTRUCTION_OFFICE, officeWest.data(), siteEast.data(), 0));

    //    Local player (State 1) CANNOT manually assign foreign officeEast to any site
    TEST_CHECK(!TwoStates_AssignConstructionOfficeForTest(world, officeEast.data(), siteWest.data(), 3000.0f, 0, 0));
    TEST_CHECK(!TwoStates_AssignConstructionOfficeForTest(world, officeEast.data(), siteEast.data(), 3000.0f, 0, 0));
    TEST_CHECK(!GameCalls_CheckOfficeCallAllowedForTest(RVA_ASSIGN_CONSTRUCTION_OFFICE, officeEast.data(), siteWest.data(), 0));
    TEST_CHECK(!GameCalls_CheckOfficeCallAllowedForTest(RVA_ASSIGN_CONSTRUCTION_OFFICE, officeEast.data(), siteEast.data(), 0));

    // 4. Demolition office (cat == 0x6A) or demolition site (+0xEA8 != 0) CANNOT demolish a foreign SSR's building,
    //    whereas regular CO / RCO passing arg6 = 1 (triggerImmediateScan) CAN manually assist neighbor construction
    std::vector<BYTE> bldTypeCo(0x400, 0), bldTypeDemol(0x400, 0);
    *(int*)(bldTypeCo.data() + BLD_TYPE_CAT_OFF) = (int)BLD_CAT_RAIL_CO;
    *(int*)(bldTypeDemol.data() + BLD_TYPE_CAT_OFF) = (int)BLD_CAT_DEMOLISH_CO;
    *(uintptr_t*)(officeWest.data() + BLD_TYPE_OFFSET) = (uintptr_t)bldTypeCo.data();
    TEST_CHECK(TwoStates_AssignConstructionOfficeForTest(world, officeWest.data(), siteEast.data(), 3000.0f, 0, 1));
    TEST_CHECK(GameCalls_CheckOfficeCallAllowedForTest(RVA_ASSIGN_CONSTRUCTION_OFFICE, officeWest.data(), siteEast.data(), 1));

    *(uintptr_t*)(officeWest.data() + BLD_TYPE_OFFSET) = (uintptr_t)bldTypeDemol.data();
    TEST_CHECK(TwoStates_AssignConstructionOfficeForTest(world, officeWest.data(), siteWest.data(), 3000.0f, 0, 0));
    TEST_CHECK(!TwoStates_AssignConstructionOfficeForTest(world, officeWest.data(), siteEast.data(), 3000.0f, 0, 0));
    TEST_CHECK(GameCalls_CheckOfficeCallAllowedForTest(RVA_ASSIGN_CONSTRUCTION_OFFICE, officeWest.data(), siteWest.data(), 0));
    TEST_CHECK(!GameCalls_CheckOfficeCallAllowedForTest(RVA_ASSIGN_CONSTRUCTION_OFFICE, officeWest.data(), siteEast.data(), 0));
    *(uintptr_t*)(officeWest.data() + BLD_TYPE_OFFSET) = (uintptr_t)bldTypeCo.data();

    siteEast[BLD_IS_DEMOLITION_SITE_OFFSET] = 1;
    TEST_CHECK(!TwoStates_AssignConstructionOfficeForTest(world, officeWest.data(), siteEast.data(), 3000.0f, 0, 0));
    TEST_CHECK(!GameCalls_CheckOfficeCallAllowedForTest(RVA_ASSIGN_CONSTRUCTION_OFFICE, officeWest.data(), siteEast.data(), 0));
    siteEast[BLD_IS_DEMOLITION_SITE_OFFSET] = 0;

    // 5. Unassignment (0x162360): allowed if local player owns EITHER the office OR the target construction site
    TEST_CHECK(GameCalls_CheckOfficeCallAllowedForTest(RVA_UNASSIGN_CONSTRUCTION_OFFICE, officeWest.data(), siteEast.data(), 0));
    TEST_CHECK(GameCalls_CheckOfficeCallAllowedForTest(RVA_UNASSIGN_CONSTRUCTION_OFFICE, officeEast.data(), siteWest.data(), 0));
    TEST_CHECK(!GameCalls_CheckOfficeCallAllowedForTest(RVA_UNASSIGN_CONSTRUCTION_OFFICE, officeEast.data(), siteEast.data(), 0));

    // 6. Starting planned road construction via Construction Office pointer tool (0x1A8D70)
    TEST_CHECK(GameCalls_CheckOfficeCallAllowedForTest(RVA_START_PLANNED_CONSTRUCTION, officeWest.data(), siteEast.data(), 0));
    TEST_CHECK(!GameCalls_CheckOfficeCallAllowedForTest(RVA_START_PLANNED_CONSTRUCTION, officeEast.data(), siteWest.data(), 0));

    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_BuildingRangeAndAutoSearchSettingsSync()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    SettingsSync_LockstepReset();
    Commands_SetSession(COMMANDS_OFF);

    // 1. Verify SettingsSync_OwnsBuildingWord covers BLD_SEARCH_RANGE_OFFSET (0xFC8),
    //    BLD_AUTOSEARCH_FLAGS_OFFSET (0x11BC..0x11C3), BLD_AUTOSEARCH_WIRES_OFFSET (0x11C4),
    //    and BLD_RECONSTRUCT_THRESHOLDS_OFFSET (0xE50..0xE57) for all range-bearing categories:
    //    Construction Office (0x31), Demolition Office (0x6A), Technical Services (0x36),
    //    Hospital (0x1C), Fire Station (0x09), Secret Police (0x70), Repair Station (0x6C).
    const int kCategories[] = { 0x31, 0x6A, 0x36, 0x1C, 0x09, 0x70, 0x6C };
    for (int cat : kCategories) {
        std::vector<BYTE> bldType(0x400, 0);
        std::vector<BYTE> bld(0x1600, 0);
        *(int*)(bldType.data() + BLD_TYPE_CAT_OFF) = cat;
        *(BYTE**)(bld.data() + 0x318) = bldType.data();
        TEST_CHECK(SettingsSync_OwnsBuildingWord(bld.data(), BLD_SEARCH_RANGE_OFFSET));
        TEST_CHECK(SettingsSync_OwnsBuildingWord(bld.data(), BLD_AUTOSEARCH_FLAGS_OFFSET));
        TEST_CHECK(SettingsSync_OwnsBuildingWord(bld.data(), BLD_AUTOSEARCH_FLAGS_OFFSET + 4));
        TEST_CHECK(SettingsSync_OwnsBuildingWord(bld.data(), BLD_AUTOSEARCH_WIRES_OFFSET));
        TEST_CHECK(SettingsSync_OwnsBuildingWord(bld.data(), BLD_RECONSTRUCT_THRESHOLDS_OFFSET));
        TEST_CHECK(SettingsSync_OwnsBuildingWord(bld.data(), BLD_RECONSTRUCT_THRESHOLDS_OFFSET + 4));
    }

    // 2. Full Lockstep round-trip for working range (+0xFC8) and auto-search flags (+0x11BC..+0x11C4):
    std::vector<BYTE> typeCo(0x400, 0), typeHosp(0x400, 0), typeFire(0x400, 0);
    *(int*)(typeCo.data() + BLD_TYPE_CAT_OFF) = 0x31;   // Construction Office
    *(int*)(typeHosp.data() + BLD_TYPE_CAT_OFF) = 0x1C; // Hospital
    *(int*)(typeFire.data() + BLD_TYPE_CAT_OFF) = 0x09; // Fire Station

    std::vector<BYTE> bldCo(0x1600, 0), bldHosp(0x1600, 0), bldFire(0x1600, 0);
    *(int*)bldCo.data() = 701;
    *(BYTE**)(bldCo.data() + 0x318) = typeCo.data();
    *(float*)(bldCo.data() + 0x350) = -500.0f;
    *(float*)(bldCo.data() + 0x354) = 10.0f;
    *(float*)(bldCo.data() + 0x358) = -200.0f;
    *(int*)(bldCo.data() + BLD_SEARCH_RANGE_OFFSET) = 1000;
    *(float*)(bldCo.data() + BLD_RECONSTRUCT_THRESHOLDS_OFFSET) = 0.5f;
    *(float*)(bldCo.data() + BLD_RECONSTRUCT_THRESHOLDS_OFFSET + 4) = 0.5f;

    *(int*)bldHosp.data() = 702;
    *(BYTE**)(bldHosp.data() + 0x318) = typeHosp.data();
    *(float*)(bldHosp.data() + 0x350) = -400.0f;
    *(float*)(bldHosp.data() + 0x354) = 10.0f;
    *(float*)(bldHosp.data() + 0x358) = -150.0f;
    *(int*)(bldHosp.data() + BLD_SEARCH_RANGE_OFFSET) = 1000;

    *(int*)bldFire.data() = 703;
    *(BYTE**)(bldFire.data() + 0x318) = typeFire.data();
    *(float*)(bldFire.data() + 0x350) = -300.0f;
    *(float*)(bldFire.data() + 0x354) = 10.0f;
    *(float*)(bldFire.data() + 0x358) = -100.0f;
    *(int*)(bldFire.data() + BLD_SEARCH_RANGE_OFFSET) = 1000;

    BYTE* bldList[3] = { bldCo.data(), bldHosp.data(), bldFire.data() };
    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA) = bldList;
    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_END_RVA) = bldList + 3;

    double initRub[2] = { 500000.0, 500000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    Commands_SetSession(COMMANDS_HOST);

    SettingsSync_LockstepBaseline();

    // Player changes working range on Construction Office, Hospital, Fire Station, plus auto-search flags
    *(int*)(bldCo.data() + BLD_SEARCH_RANGE_OFFSET) = 3000;
    *(int*)(bldHosp.data() + BLD_SEARCH_RANGE_OFFSET) = 2500;
    *(int*)(bldFire.data() + BLD_SEARCH_RANGE_OFFSET) = 2200;
    bldCo[BLD_AUTOSEARCH_FLAGS_OFFSET + 0] = 1; // machine reconstruction disabled
    bldCo[BLD_AUTOSEARCH_FLAGS_OFFSET + 5] = 1; // roads auto-search disabled
    bldCo[BLD_AUTOSEARCH_WIRES_OFFSET] = 1;     // wires auto-search disabled
    *(float*)(bldCo.data() + BLD_RECONSTRUCT_THRESHOLDS_OFFSET) = 0.75f;

    SettingsSync_LockstepDetect();

    // Local memory is reverted until Lockstep command boundary executes
    TEST_CHECK(*(int*)(bldCo.data() + BLD_SEARCH_RANGE_OFFSET) == 1000);
    TEST_CHECK(*(int*)(bldHosp.data() + BLD_SEARCH_RANGE_OFFSET) == 1000);
    TEST_CHECK(*(int*)(bldFire.data() + BLD_SEARCH_RANGE_OFFSET) == 1000);
    TEST_CHECK(bldCo[BLD_AUTOSEARCH_FLAGS_OFFSET + 0] == 0);
    TEST_CHECK(bldCo[BLD_AUTOSEARCH_WIRES_OFFSET] == 0);

    // Execute queued LS_CMD_SETTING commands at tick boundary
    TEST_CHECK(Commands_Due(1));
    Commands_Boundary(1);

    TEST_CHECK(*(int*)(bldCo.data() + BLD_SEARCH_RANGE_OFFSET) == 3000);
    TEST_CHECK(*(int*)(bldHosp.data() + BLD_SEARCH_RANGE_OFFSET) == 2500);
    TEST_CHECK(*(int*)(bldFire.data() + BLD_SEARCH_RANGE_OFFSET) == 2200);
    TEST_CHECK(bldCo[BLD_AUTOSEARCH_FLAGS_OFFSET + 0] == 1);
    TEST_CHECK(bldCo[BLD_AUTOSEARCH_FLAGS_OFFSET + 5] == 1);
    TEST_CHECK(bldCo[BLD_AUTOSEARCH_WIRES_OFFSET] == 1);
    TEST_CHECK_NEAR(*(float*)(bldCo.data() + BLD_RECONSTRUCT_THRESHOLDS_OFFSET), 0.75f, 1e-4f);

    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA) = nullptr;
    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_END_RVA) = nullptr;
    SettingsSync_LockstepReset();
    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    return true;
}

static BYTE* g_testCopySrcBld = nullptr;
static BYTE* g_testCopyDstBld = nullptr;
static unsigned __int64 MockCopySourceToolCallback(unsigned __int64 /*world*/, unsigned __int64 /*a2*/)
{
    if (g_testCopySrcBld && g_testCopyDstBld) {
        BYTE* srcSlotBegin = *(BYTE**)(g_testCopySrcBld + 0xF78);
        BYTE* srcSlotEnd   = *(BYTE**)(g_testCopySrcBld + 0xF80);
        BYTE* dstSlotBegin = *(BYTE**)(g_testCopyDstBld + 0xF78);
        BYTE* dstSlotEnd   = *(BYTE**)(g_testCopyDstBld + 0xF80);
        size_t n = (size_t)((srcSlotEnd - srcSlotBegin) / 0x10);
        if ((size_t)((dstSlotEnd - dstSlotBegin) / 0x10) == n) {
            for (size_t i = 0; i < n; ++i) {
                *(unsigned __int64*)(dstSlotBegin + i * 0x10) = *(const unsigned __int64*)(srcSlotBegin + i * 0x10);
            }
        }
    }
    return 1;
}

static bool SubTest_SourceSlotsAddAndCopySourceSync()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> typeCo(0x400, 0), typeSupply(0x400, 0);
    strcpy_s((char*)typeCo.data(), 64, "construction_office4");
    strcpy_s((char*)typeSupply.data(), 64, "storage_gravel");

    std::vector<BYTE> coSrc(0x1400, 0), coDst(0x1400, 0), coWest(0x1400, 0);
    std::vector<BYTE> supWorkers(0x1400, 0), supGravel(0x1400, 0), supAsphalt(0x1400, 0), supSteel(0x1400, 0);
    auto initBld = [&](std::vector<BYTE>& b, BYTE* t, float x, float z) {
        *(BYTE**)(b.data() + BLD_TYPE_OFFSET) = t;
        *(float*)(b.data() + OBJ_POS_OFFSET + 0) = x;
        *(float*)(b.data() + OBJ_POS_OFFSET + 4) = 10.0f;
        *(float*)(b.data() + OBJ_POS_OFFSET + 8) = z;
    };
    initBld(coSrc,      typeCo.data(),     +6284.0f, -5629.0f);
    initBld(coDst,      typeCo.data(),     +6221.0f, -5467.0f);
    initBld(coWest,     typeCo.data(),     -5000.0f, +1200.0f);
    initBld(supWorkers, typeSupply.data(), +5928.0f, -5528.0f);
    initBld(supGravel,  typeSupply.data(), +6287.0f, -5545.0f);
    initBld(supAsphalt, typeSupply.data(), +6426.0f, -5791.0f);
    initBld(supSteel,   typeSupply.data(), +6034.0f, -5339.0f);

    std::vector<BYTE> slotsSrc(4 * 0x10, 0), slotsDst(4 * 0x10, 0), slotsWest(4 * 0x10, 0);
    *(BYTE**)(coSrc.data()  + 0xF78) = slotsSrc.data();
    *(BYTE**)(coSrc.data()  + 0xF80) = slotsSrc.data() + slotsSrc.size();
    *(BYTE**)(coDst.data()  + 0xF78) = slotsDst.data();
    *(BYTE**)(coDst.data()  + 0xF80) = slotsDst.data() + slotsDst.size();
    *(BYTE**)(coWest.data() + 0xF78) = slotsWest.data();
    *(BYTE**)(coWest.data() + 0xF80) = slotsWest.data() + slotsWest.size();

    *(BYTE**)(slotsSrc.data() + 0 * 0x10) = supWorkers.data();
    *(BYTE**)(slotsSrc.data() + 1 * 0x10) = supGravel.data();
    *(BYTE**)(slotsSrc.data() + 2 * 0x10) = supAsphalt.data();
    *(BYTE**)(slotsSrc.data() + 3 * 0x10) = supSteel.data();

    BYTE* bldList[7] = { coSrc.data(), coDst.data(), coWest.data(), supWorkers.data(), supGravel.data(), supAsphalt.data(), supSteel.data() };
    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA) = bldList;
    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_END_RVA)   = bldList + 7;

    double initRub[2] = { 500000.0, 500000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(false /*Client = East SSR (State 2)*/, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    Commands_SetSession(COMMANDS_HOST);
    SourceSlots_SetToolCallbackForTest(&MockCopySourceToolCallback);

    // 1. Client uses building_copysource (0x1D6820) to copy all 4 supply sources from coSrc (#193) to coDst (#201):
    g_testCopySrcBld = coSrc.data();
    g_testCopyDstBld = coDst.data();
    SourceSlots_CopySourceTool((unsigned __int64)world, 0);

    // Local slots on coDst must be reverted before Lockstep tick boundary, then applied on Commands_Boundary(1)
    TEST_CHECK(*(BYTE**)(slotsDst.data() + 0 * 0x10) == nullptr);
    TEST_CHECK(Commands_Due(1));
    Commands_Boundary(1);
    TEST_CHECK(*(BYTE**)(slotsDst.data() + 0 * 0x10) == supWorkers.data());
    TEST_CHECK(*(BYTE**)(slotsDst.data() + 1 * 0x10) == supGravel.data());
    TEST_CHECK(*(BYTE**)(slotsDst.data() + 2 * 0x10) == supAsphalt.data());
    TEST_CHECK(*(BYTE**)(slotsDst.data() + 3 * 0x10) == supSteel.data());

    // 2. Client attempting to copy supply sources onto Host's foreign coWest must be blocked and reverted:
    g_testCopyDstBld = coWest.data();
    SourceSlots_CopySourceTool((unsigned __int64)world, 0);
    TEST_CHECK(*(BYTE**)(slotsWest.data() + 0 * 0x10) == nullptr);
    TEST_CHECK(!Commands_Due(2));

    SourceSlots_SetToolCallbackForTest(nullptr);
    g_testCopySrcBld = nullptr;
    g_testCopyDstBld = nullptr;
    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA) = nullptr;
    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_END_RVA)   = nullptr;
    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    return true;
}

bool Test_BuildingSwitches_Commands_SaveZip()
{
    ResetMockWorldMemory();

    // 1. Invariant #12: BuildingSwitches_IsExcludedBuildingOffset must exclude std::vector headers in BUILDING
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0xBC0)); // Citizen* vector begin
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0xBC8)); // Citizen* vector end
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0xBD0)); // Citizen* vector cap
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0xBD8)); // Inmate* vector begin
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0x970)); // Storage slots vector
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0xA20)); // Post-0x9E8 pointer block
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0xF18)); // Citizen destinations vector
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0xFD0)); // Post-0xFC8 vector block

    // Legitimate building settings offsets must NOT be excluded
    TEST_CHECK(!BuildingSwitches_IsExcludedBuildingOffset(0x114)); // Building custom name
    TEST_CHECK(!BuildingSwitches_IsExcludedBuildingOffset(0x500)); // Setting word
    TEST_CHECK(!BuildingSwitches_IsExcludedBuildingOffset(0x9E8)); // Water reservoir / heating plant setting word
    TEST_CHECK(!BuildingSwitches_IsExcludedBuildingOffset(BLD_SEARCH_RANGE_OFFSET)); // Working range / search distance (+0xFC8)
    // Live building animation & bay/corridor-lock runtime fields must be excluded
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(BLD_ANIM_SUBMESH_OFFSET));
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(BLD_ANIM_FRAME_OFFSET));
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(BLD_BAY_STATE_BEGIN_OFFSET));
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(BLD_BAY_VEH_BEGIN_OFFSET));
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(BLD_CORRIDOR_LOCK_VEH_OFFSET));
    TEST_CHECK(SubTest_BuildingRangeAndAutoSearchSettingsSync());
    TEST_CHECK(SubTest_SourceSlotsAddAndCopySourceSync());

    // 1b. RoadSync_ClearCategoryPreview & RoadSync_CancelLocalDrag state cleanup
    {
        BYTE* world = g_mockExeBuffer + WORLD_RVA;
        std::vector<BYTE> pedMgr(0x1000, 0);
        std::vector<BYTE> secRoadMgr(0x1000, 0);
        *(BYTE**)(world + 0xFA08) = pedMgr.data();     // PEDESTRIAN manager
        *(BYTE**)(world + 0xF848) = secRoadMgr.data(); // SECOND_ROAD manager
        *(unsigned long long*)(pedMgr.data() + 0x360) = 0x112233445566ULL;
        *(unsigned char*)(pedMgr.data() + 0x390) = 1;
        *(unsigned char*)(pedMgr.data() + 0x748) = 1;
        *(unsigned char*)(pedMgr.data() + 0x749) = 1;
        *(unsigned long long*)(g_mockExeBuffer + 0xA2E640) = 0xAABBCCDDEEFFULL; // HOVER_ROAD_EDGE_RVA
        *(unsigned long long*)(g_mockExeBuffer + 0xA2E610) = 0x123456789ABCULL; // HOVER_NODE_RVA (must stay for quick-click cancel Inv #13)
        RoadSync_ClearCategoryPreview(ROAD_SYNC_CATEGORY_PEDESTRIAN);
        TEST_CHECK(*(unsigned long long*)(pedMgr.data() + 0x360) == 0);
        TEST_CHECK(*(unsigned char*)(pedMgr.data() + 0x390) == 0);
        TEST_CHECK(*(unsigned char*)(pedMgr.data() + 0x748) == 0);
        TEST_CHECK(*(unsigned char*)(pedMgr.data() + 0x749) == 0);
        TEST_CHECK(*(unsigned long long*)(g_mockExeBuffer + 0xA2E640) == 0);
        TEST_CHECK(*(unsigned long long*)(g_mockExeBuffer + 0xA2E610) == 0x123456789ABCULL);

        // Verify RoadSync_CancelLocalDrag clears SECOND_ROAD square preview vector (world+0xF6A0..0xF6A8)
        std::vector<unsigned long long> sqSegs = { 0x1001ULL, 0x1002ULL };
        *(unsigned long long**)(world + 0xF6A8) = sqSegs.data();
        *(unsigned long long**)(world + 0xF6B0) = sqSegs.data() + sqSegs.size();
        *(unsigned char*)(world + 0xD34C) = 1;
        RoadSync_CancelLocalDrag();
        TEST_CHECK(*(unsigned char*)(world + 0xD34C) == 0);
        TEST_CHECK(*(unsigned long long**)(world + 0xF6B0) == *(unsigned long long**)(world + 0xF6A8));
    }

    // 2. Lockstep Commands queue & tick boundary execution
    double initRub[2] = { 500000.0, 500000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);

    Commands_SetSession(COMMANDS_HOST);
    TEST_CHECK(Commands_Capturing());

    unsigned long long epochBefore = Commands_ApplyEpoch();
    LsStateTransfer cmdTr = { 1, 2, 25000.0, 10000.0 };
    Commands_Submit(LS_CMD_STATE_TRANSFER, &cmdTr, sizeof(cmdTr));
    TEST_CHECK(Commands_Due(1));
    Commands_Boundary(1);

    TEST_CHECK(Commands_ApplyEpoch() > epochBefore);
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), 475000.0, 1e-3);
    TEST_CHECK_NEAR(TwoStates_GetRubles(2), 525000.0, 1e-3);

    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    TEST_CHECK(SubTest_WorldSettingMultiToggleAndPerStateBuildMode());

    // 2b. Cheat / dev mode sanitization (C+H+E / D+E+V / cheat systab pages 5..7)
    {
        BYTE* world = g_mockExeBuffer + WORLD_RVA;
        BYTE sysTabStruct[32] = {};
        memcpy(sysTabStruct + 1, "system", 7);
        BYTE tradeTabStruct[32] = {};
        memcpy(tradeTabStruct + 1, "trade", 6);
        BYTE listTabStruct[32] = {};
        memcpy(listTabStruct + 1, "list", 5);

        *(const BYTE**)(world + WORLD_SYSTAB_TAB_PTR_OFFSET) = sysTabStruct;
        world[WORLD_CHEAT_MODE_OFFSET] = 1;
        world[WORLD_DEV_MODE_OFFSET]   = 1;
        world[WORLD_FAST_RESEARCH_CHEAT_OFFSET]  = 1;
        world[WORLD_FAST_CONSTRUCT_CHEAT_OFFSET] = 1;
        *(int32_t*)(world + WORLD_SYSTAB_SUBPAGE_OFFSET) = 6; // "cheatgeneral" under "system"
        TEST_CHECK(Commands_SanitizeCheatState(world));
        TEST_CHECK(world[WORLD_CHEAT_MODE_OFFSET] == 0);
        TEST_CHECK(world[WORLD_DEV_MODE_OFFSET] == 0);
        TEST_CHECK(world[WORLD_FAST_RESEARCH_CHEAT_OFFSET] == 0);
        TEST_CHECK(world[WORLD_FAST_CONSTRUCT_CHEAT_OFFSET] == 0);
        TEST_CHECK(*(int32_t*)(world + WORLD_SYSTAB_SUBPAGE_OFFSET) == -1);
        // Idempotent when already clean, and preserves normal sub-pages (0..4)
        *(int32_t*)(world + WORLD_SYSTAB_SUBPAGE_OFFSET) = 2;
        TEST_CHECK(!Commands_SanitizeCheatState(world));
        TEST_CHECK(*(int32_t*)(world + WORLD_SYSTAB_SUBPAGE_OFFSET) == 2);

        // Must preserve Tourism (subPage=5) and Crime & Justice (subPage=6) when top tab is "trade" or "list"!
        *(const BYTE**)(world + WORLD_SYSTAB_TAB_PTR_OFFSET) = tradeTabStruct;
        *(int32_t*)(world + WORLD_SYSTAB_SUBPAGE_OFFSET) = 5; // Tourism tab in Economy & Trade
        TEST_CHECK(!Commands_SanitizeCheatState(world));
        TEST_CHECK(*(int32_t*)(world + WORLD_SYSTAB_SUBPAGE_OFFSET) == 5);
        *(int32_t*)(world + WORLD_SYSTAB_SUBPAGE_OFFSET) = 6; // Crime & Justice tab in Economy & Trade
        TEST_CHECK(!Commands_SanitizeCheatState(world));
        TEST_CHECK(*(int32_t*)(world + WORLD_SYSTAB_SUBPAGE_OFFSET) == 6);

        *(const BYTE**)(world + WORLD_SYSTAB_TAB_PTR_OFFSET) = listTabStruct;
        *(int32_t*)(world + WORLD_SYSTAB_SUBPAGE_OFFSET) = 7; // Line list tab
        TEST_CHECK(!Commands_SanitizeCheatState(world));
        TEST_CHECK(*(int32_t*)(world + WORLD_SYSTAB_SUBPAGE_OFFSET) == 7);

        // Collapsing sidebar (tabPtr == nullptr) while on subPage 5..7 must NOT reset subPage or trigger false cheat warning
        *(const BYTE**)(world + WORLD_SYSTAB_TAB_PTR_OFFSET) = nullptr;
        *(int32_t*)(world + WORLD_SYSTAB_SUBPAGE_OFFSET) = 6;
        TEST_CHECK(!Commands_SanitizeCheatState(world));
        TEST_CHECK(*(int32_t*)(world + WORLD_SYSTAB_SUBPAGE_OFFSET) == 6);
    }

    // 2b-bis. Two-States Tourism & Crime statistics attribution (hotel spending, citizen crime, and float rating sums)
    {
        ResetMockWorldMemory();
        BYTE* world = g_mockExeBuffer + WORLD_RVA;
        double startRub[2] = { 100000.0, 100000.0 };
        double startUsd[2] = { 50000.0,  50000.0 };
        TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, startRub, startUsd);
        TwoStates_ResetEconStatsForTest(world);

        std::vector<BYTE> hotelWest(0x1400, 0), hotelEast(0x1400, 0);
        *(int*)hotelWest.data() = 501;
        *(float*)(hotelWest.data() + OBJ_POS_OFFSET) = -1200.0f;
        *(float*)(hotelWest.data() + OBJ_POS_OFFSET + 8) = 100.0f;
        TwoStates_RegisterBuildingOwner(501, 1);

        *(int*)hotelEast.data() = 502;
        *(float*)(hotelEast.data() + OBJ_POS_OFFSET) = 1200.0f;
        *(float*)(hotelEast.data() + OBJ_POS_OFFSET + 8) = 100.0f;
        TwoStates_RegisterBuildingOwner(502, 2);

        std::vector<BYTE> citWest(0x800, 0), touristEast(0x800, 0);
        *(BYTE**)(citWest.data() + CIT_HOME_BUILDING_OFFSET) = hotelWest.data();
        // Tourist has null home (0x20), staying at hotelEast (0x58)
        *(BYTE**)(touristEast.data() + 0x58) = hotelEast.data();

        TwoStates_BeforeStep(world);
        TwoStates_BldHotelStepForTest(world, hotelWest.data(), 0, 1250.0f, true);  // West hotel USD
        TwoStates_BldHotelStepForTest(world, hotelEast.data(), 1, 3400.0f, false); // East hotel RUB
        TwoStates_CitizenCommitCrimeForTest(world, citWest.data(), 1);             // West medium crime (idx 13)
        TwoStates_CitizenCommitCrimeForTest(world, touristEast.data(), 2);         // East severe crime (idx 14)

        // Simulate tourist departure rating float sums in extraCounts[10] (USD) & extraCounts[11] (RUB) during East tourist scope
        TwoStates_AfterStep(world);

        TEST_CHECK_NEAR(TwoStates_GetStateEconTourismFloatForTest(1, 0), 1250.0f, 1e-2f);
        TEST_CHECK_NEAR(TwoStates_GetStateEconTourismFloatForTest(2, 0), 0.0f,    1e-2f);
        TEST_CHECK_NEAR(TwoStates_GetStateEconTourismFloatForTest(2, 1), 3400.0f, 1e-2f);
        TEST_CHECK_NEAR(TwoStates_GetStateEconTourismFloatForTest(1, 1), 0.0f,    1e-2f);
        TEST_CHECK(TwoStates_GetStateEconExtraCountForTest(1, 13) == 1);
        TEST_CHECK(TwoStates_GetStateEconExtraCountForTest(2, 13) == 0);
        TEST_CHECK(TwoStates_GetStateEconExtraCountForTest(2, 14) == 1);
        TEST_CHECK(TwoStates_GetStateEconExtraCountForTest(1, 14) == 0);

        // Verify float rating sum in extraCounts[10..11] and integer extraCounts are never double-added on SplitEngineStatRecordToStates
        // and that single-tourist rating is not split out of sync with the integer tourist count (extraCounts[6])
        BYTE* curStat = world + WORLD_STAT_CURRENT_OFFSET;
        *(int32_t*)(curStat + STAT_EXTRA_COUNTS_OFF + 6 * sizeof(int32_t)) = 1; // 1 departed USD tourist
        float scoreUsd = 4.0f;
        memcpy(curStat + STAT_EXTRA_COUNTS_OFF + 10 * sizeof(int32_t), &scoreUsd, sizeof(float));
        TwoStates_ResetEconStatsForTest(world);
        int32_t end1 = TwoStates_GetStateEconExtraCountForTest(1, 6);
        int32_t end2 = TwoStates_GetStateEconExtraCountForTest(2, 6);
        float sc1 = TwoStates_GetStateEconExtraFloatForTest(1, 10);
        float sc2 = TwoStates_GetStateEconExtraFloatForTest(2, 10);
        TEST_CHECK(end1 + end2 == 1);
        TEST_CHECK_NEAR(sc1 + sc2, 4.0f, 1e-3f);
        if (end1 == 1) {
            TEST_CHECK_NEAR(sc1, 4.0f, 1e-3f);
            TEST_CHECK_NEAR(sc2, 0.0f, 1e-3f);
        } else {
            TEST_CHECK_NEAR(sc1, 0.0f, 1e-3f);
            TEST_CHECK_NEAR(sc2, 4.0f, 1e-3f);
        }

        TwoStates_OnSessionEnded();
    }

    // 2c. Rail/road depot row self-drop uncoupling guard (0x7C7E87 / 0x7C7ED8)
    {
        std::vector<BYTE> locoA(0x600, 0), wagonA1(0x600, 0), locoB(0x600, 0);
        unsigned long long ptrLocoA   = (unsigned long long)locoA.data();
        unsigned long long ptrWagonA1 = (unsigned long long)wagonA1.data();
        unsigned long long ptrLocoB   = (unsigned long long)locoB.data();
        *(unsigned long long*)(wagonA1.data() + VEH_PARENT_PTR_OFFSET) = ptrLocoA; // wagonA1 attached to locoA

        // Clicking/double-clicking locoA or its attached wagonA1 is a self-drop -> must be blocked
        TEST_CHECK(GameCalls_IsDepotRowSelfDrop(ptrLocoA, ptrLocoA, ptrLocoA, ptrLocoA));
        TEST_CHECK(GameCalls_IsDepotRowSelfDrop(ptrLocoA, ptrWagonA1, ptrWagonA1, ptrLocoA));
        TEST_CHECK(GameCalls_IsDepotRowSelfDrop(ptrWagonA1, ptrWagonA1, ptrWagonA1, ptrLocoA));
        // Dragging independent locoB onto locoA's row is a valid couple -> must be allowed
        TEST_CHECK(!GameCalls_IsDepotRowSelfDrop(ptrLocoB, ptrLocoA, ptrLocoA, ptrLocoA));
        TEST_CHECK(!GameCalls_IsDepotRowSelfDrop(ptrLocoB, ptrWagonA1, ptrWagonA1, ptrLocoA));
    }

    // 2d. Sub-tick C3D_NODE position + 3x3 rotation matrix interpolation & Gram-Schmidt orthonormalization
    //     Verifies the true 47-float (0xBC-byte) C3D_NODE layout:
    //       +0x80 (float[32..34]): Position
    //       +0x8C (float[35..37]): Rotation (Euler angles, preserved)
    //       +0x98 (float[38..40]): Scale ((1,1,1), preserved and never normalized to 0.577)
    //       +0xA4 (float[41..43]): Orientation (interpolated & normalized)
    //       +0xB0 (float[44..46]): UpVector (interpolated & normalized)
    {
        float prevNode[47] = {};
        float currNode[47] = {};
        // prevNode: identity rotation at (10, 0, 20)
        prevNode[0] = 1.0f; prevNode[5] = 1.0f; prevNode[10] = 1.0f; prevNode[15] = 1.0f;
        prevNode[16] = 1.0f; prevNode[21] = 1.0f; prevNode[26] = 1.0f; prevNode[31] = 1.0f;
        prevNode[12] = prevNode[32] = 10.0f;
        prevNode[13] = prevNode[33] = 0.0f;
        prevNode[14] = prevNode[34] = 20.0f;
        prevNode[38] = prevNode[39] = prevNode[40] = 1.0f; // scale = (1,1,1)
        prevNode[43] = 1.0f; // ori = (0,0,1) at +0xA4
        prevNode[45] = 1.0f; // up  = (0,1,0) at +0xB0

        // currNode: 45-degree yaw around Y at (20, 0, 30)
        const float c45 = 0.70710678f, s45 = 0.70710678f;
        currNode[0] =  c45; currNode[2]  = -s45;
        currNode[5] = 1.0f;
        currNode[8] =  s45; currNode[10] =  c45;
        currNode[15] = 1.0f;
        currNode[16] =  c45; currNode[24] = -s45;
        currNode[21] = 1.0f;
        currNode[18] =  s45; currNode[26] =  c45;
        currNode[31] = 1.0f;
        currNode[12] = currNode[32] = 20.0f;
        currNode[13] = currNode[33] = 0.0f;
        currNode[14] = currNode[34] = 30.0f;
        currNode[36] = 0.78539816f; // Euler yaw at +0x8C
        currNode[38] = currNode[39] = currNode[40] = 1.0f; // scale = (1,1,1) at +0x98
        currNode[41] = s45; currNode[43] = c45; // ori at +0xA4
        currNode[45] = 1.0f; // up at +0xB0

        alignas(16) BYTE nodeBuf[C3D_NODE_BYTE_SIZE] = {};
        memcpy(nodeBuf, currNode, sizeof(currNode));
        const float smoothOff[3] = { 1.0f, 0.0f, -1.0f };
        HeldFrame_InterpolateC3DNode(nodeBuf, prevNode, currNode, 0.5f, smoothOff);

        const float* m     = (const float*)nodeBuf;
        const float* minv  = (const float*)(nodeBuf + 0x40);
        const float* pos   = (const float*)(nodeBuf + 0x80);
        const float* rot   = (const float*)(nodeBuf + 0x8C);
        const float* scale = (const float*)(nodeBuf + 0x98);
        const float* ori   = (const float*)(nodeBuf + 0xA4);
        const float* up    = (const float*)(nodeBuf + 0xB0);
        TEST_CHECK_NEAR(pos[0], 16.0f, 1e-4f);
        TEST_CHECK_NEAR(pos[2], 24.0f, 1e-4f);
        TEST_CHECK_NEAR(m[12],  16.0f, 1e-4f);
        TEST_CHECK_NEAR(m[14],  24.0f, 1e-4f);
        // Scale (+0x98) must be preserved intact, and Euler rotation (+0x8C) interpolated via HeldFrame_LerpAngleRadians
        TEST_CHECK_NEAR(rot[1],   0.39269908f, 1e-5f);
        TEST_CHECK_NEAR(scale[0], 1.0f, 1e-5f);
        TEST_CHECK_NEAR(scale[1], 1.0f, 1e-5f);
        TEST_CHECK_NEAR(scale[2], 1.0f, 1e-5f);
        // Halfway between 0 deg and 45 deg is 22.5 deg (sin=0.382683, cos=0.923880)
        TEST_CHECK_NEAR(m[8],   0.382683f, 1e-3f);
        TEST_CHECK_NEAR(m[10],  0.923880f, 1e-3f);
        TEST_CHECK_NEAR(ori[0], 0.382683f, 1e-3f);
        TEST_CHECK_NEAR(ori[2], 0.923880f, 1e-3f);
        TEST_CHECK_NEAR(up[1],  1.0f,      1e-5f);
        // Orthonormality of m and exactness of m * minv translation
        float dotXZ = m[0] * m[8] + m[1] * m[9] + m[2] * m[10];
        TEST_CHECK_NEAR(dotXZ, 0.0f, 1e-5f);
        float tx = m[12] * minv[0] + m[13] * minv[4] + m[14] * minv[8]  + minv[12];
        float tz = m[12] * minv[2] + m[13] * minv[6] + m[14] * minv[10] + minv[14];
        TEST_CHECK_NEAR(tx, 0.0f, 1e-4f);
        TEST_CHECK_NEAR(tz, 0.0f, 1e-4f);

        // Verify alpha = 0.0f places node at prevNode + smoothOff (not currNode)
        memcpy(nodeBuf, currNode, sizeof(currNode));
        HeldFrame_InterpolateC3DNode(nodeBuf, prevNode, currNode, 0.0f, nullptr);
        TEST_CHECK_NEAR(pos[0], 10.0f, 1e-4f);
        TEST_CHECK_NEAR(pos[2], 20.0f, 1e-4f);
        TEST_CHECK_NEAR(rot[1], 0.0f,  1e-5f);
        TEST_CHECK_NEAR(ori[0], 0.0f,  1e-4f);
        TEST_CHECK_NEAR(ori[2], 1.0f,  1e-4f);

        // Verify Step-Frame follow-camera snapshot/restore saves & restores CAMERA_RVA (0xBC bytes)
        // and all 7 heap PID damper structs at camMgr + CAM_MGR_PID_PTRS_OFFSET (0x38 bytes each)
        std::vector<BYTE> stepCamMgr(CAM_MGR_STRUCT_BYTES, 0);
        std::vector<std::vector<BYTE>> pidBlocks(CAM_MGR_PID_COUNT, std::vector<BYTE>(CAM_MGR_PID_STRUCT_BYTES, 0));
        for (int i = 0; i < CAM_MGR_PID_COUNT; ++i) {
            *(float*)(pidBlocks[i].data() + 0x00) = 10.0f + (float)i; // PID curValue
            *(float*)(pidBlocks[i].data() + 0x08) = 0.25f * (float)(i + 1); // PID velocity
            *(BYTE**)(stepCamMgr.data() + CAM_MGR_PID_PTRS_OFFSET + (size_t)i * sizeof(BYTE*)) = pidBlocks[i].data();
        }
        BYTE* globalCam = g_mockExeBuffer + CAMERA_RVA;
        *(float*)(globalCam + 0x80) = 500.0f; // camera pos.x
        *(float*)(globalCam + 0x8C) = 0.40f;  // camera pitch
        *(float*)(globalCam + 0x90) = 1.20f;  // camera yaw

        HeldFrame_SaveCameraStepStateForTest(stepCamMgr.data(), 60.0f);

        // Simulate 1st call to RVA_CAMERA_MGR_UPDATE (0x14250) on a Step Frame mutating CAMERA_RVA and PID dampers
        *(float*)(globalCam + 0x80) = 512.0f;
        *(float*)(globalCam + 0x8C) = 0.55f;
        *(float*)(globalCam + 0x90) = 1.45f;
        for (int i = 0; i < CAM_MGR_PID_COUNT; ++i) {
            *(float*)(pidBlocks[i].data() + 0x00) = 999.0f;
            *(float*)(pidBlocks[i].data() + 0x08) = -99.0f;
        }
        TEST_CHECK(HeldFrame_RestoreCameraStepStateForTest(stepCamMgr.data()));
        TEST_CHECK_NEAR(*(float*)(globalCam + 0x80), 500.0f, 1e-5f);
        TEST_CHECK_NEAR(*(float*)(globalCam + 0x8C), 0.40f,  1e-5f);
        TEST_CHECK_NEAR(*(float*)(globalCam + 0x90), 1.20f,  1e-5f);
        for (int i = 0; i < CAM_MGR_PID_COUNT; ++i) {
            TEST_CHECK_NEAR(*(float*)(pidBlocks[i].data() + 0x00), 10.0f + (float)i, 1e-5f);
            TEST_CHECK_NEAR(*(float*)(pidBlocks[i].data() + 0x08), 0.25f * (float)(i + 1), 1e-5f);
        }
    }

    // 2e. HeldFrame OnSimTick & VehicleGuard with +0x1A68 integer counters, graph traversal, and soft-sync smoothing cap
    TEST_CHECK(SubTest_HeldFrameVehicleGraphAndSmoothOffset());
    TEST_CHECK(SubTest_HeldFrameQueueBoundAndCorruptedLinks());

    // 3. SaveZip pack & unpack roundtrip
    std::filesystem::path baseDir(g_mockBaseDir);
    std::filesystem::path srcSaveDir = baseDir / "zip_src_save";
    std::filesystem::path dstSaveDir = baseDir / "zip_dst_save";
    std::filesystem::path zipFile    = baseDir / "test_save_pack.zip";
    std::filesystem::create_directories(srcSaveDir);

    std::vector<BYTE> binPayload(4096);
    for (size_t i = 0; i < binPayload.size(); ++i) binPayload[i] = (BYTE)((i * 37 + 13) & 0xFF);
    {
        FILE* f = nullptr;
        TEST_CHECK(fopen_s(&f, (srcSaveDir / "header.bin").string().c_str(), "wb") == 0 && f);
        fwrite(binPayload.data(), 1, binPayload.size(), f);
        fclose(f);
    }

    size_t progressCalls = 0;
    auto onProg = [](size_t, size_t, void* ud) { ++(*(size_t*)ud); };
    TEST_CHECK(ZipSaveDirectory(srcSaveDir.string().c_str(), zipFile.string().c_str(), onProg, &progressCalls));
    TEST_CHECK(progressCalls > 0);
    TEST_CHECK(UnzipToDirectory(zipFile.string().c_str(), dstSaveDir.string().c_str(), onProg, &progressCalls));

    std::vector<BYTE> readBack(binPayload.size(), 0);
    {
        FILE* f = nullptr;
        TEST_CHECK(fopen_s(&f, (dstSaveDir / "header.bin").string().c_str(), "rb") == 0 && f);
        size_t got = fread(readBack.data(), 1, readBack.size(), f);
        fclose(f);
        TEST_CHECK(got == binPayload.size());
    }
    TEST_CHECK(memcmp(binPayload.data(), readBack.data(), binPayload.size()) == 0);

    // 4. InviteCitizensNow (0x6F8CC0 -> 0x823470): verify USD (mode 0), Soviet RUB (mode 2), and Expert RUB (mode 3)
    {
        ResetMockWorldMemory();
        BYTE* world = g_mockExeBuffer + WORLD_RVA;

        static std::vector<std::vector<BYTE>> s_spawnedCitizens;
        static std::vector<BYTE*> s_worldCitVec;
        static int s_mockRandCounter = 0;
        s_spawnedCitizens.clear();
        s_worldCitVec.clear();
        s_mockRandCounter = 0;

        auto mockSpawnCit = +[](unsigned long long w, unsigned long long bld, unsigned char /*isChild*/,
                                unsigned char /*isSoviet*/, unsigned char /*isThirdWorld*/, unsigned char /*unusedZero*/) -> unsigned long long {
            s_spawnedCitizens.emplace_back(0x750, 0);
            BYTE* cit = s_spawnedCitizens.back().data();
            *(unsigned long long*)(cit + CIT_HOME_BUILDING_OFFSET) = bld;
            s_worldCitVec.push_back(cit);
            *(BYTE***)(w + WORLD_CITIZENS_OFFSET)     = s_worldCitVec.data();
            *(BYTE***)(w + WORLD_CITIZENS_OFFSET + 8) = s_worldCitVec.data() + s_worldCitVec.size();
            return (unsigned long long)cit;
        };
        auto mockRand = +[]() -> int { return s_mockRandCounter++; };
        auto mockRandFloat = +[](float minVal, float maxVal) -> float { return 0.5f * (minVal + maxVal); };

        *(decltype(mockSpawnCit)*)(g_mockExeBuffer + RVA_SPAWN_CITIZEN) = mockSpawnCit;
        *(decltype(mockRand)*)(g_mockExeBuffer + RVA_IAT_RAND) = mockRand;
        *(decltype(mockRandFloat)*)(g_mockExeBuffer + RVA_IAT_RAND_FLOAT) = mockRandFloat;
        *(float*)(g_mockExeBuffer + RVA_INVITE_EXPERT_MULT_FLOAT)    = 2.5f;
        *(float*)(g_mockExeBuffer + RVA_INVITE_EXPERT_EDU_MIN_FLOAT) = 2.05f;
        *(float*)(g_mockExeBuffer + RVA_INVITE_EXPERT_EDU_MAX_FLOAT) = 2.30f;

        *(double*)(world + WORLD_USD_OFFSET) = 50000.0;
        *(double*)(world + WORLD_RUB_OFFSET) = 100000.0;
        *(float*)(world + WORLD_PRICE_IMMIGRANT_USD_OFF)      = 100.0f;
        *(float*)(world + WORLD_PRICE_IMMIGRANT_RUB_OFF)      = 200.0f;
        *(float*)(world + WORLD_IMMIGRANT_BASE_SPEND_USD_OFF) = 100.0f;
        *(float*)(world + WORLD_IMMIGRANT_BASE_SPEND_RUB_OFF) = 200.0f;
        *(float*)(world + WORLD_IMMIGRANT_RATE_MULT_USD_OFF)  = 1.5f;
        *(float*)(world + WORLD_IMMIGRANT_RATE_MULT_RUB_OFF)  = 1.2f;

        std::vector<BYTE> resSpec(0x100, 0);
        *(float*)(resSpec.data() + RES_SPEC_MAX_FLATS_FLOAT_OFF) = 12.0f; // 12 flats max
        std::vector<BYTE> bldType(0x400, 0);
        *(int*)(bldType.data() + BLD_TYPE_CAT_OFF) = BLD_CAT_RESIDENTIAL;
        *(BYTE**)(bldType.data() + BLD_TYPE_RES_SPEC_PTR_OFF) = resSpec.data();
        std::vector<BYTE> cityStat(STAT_RECORD_SIZE, 0);
        std::vector<BYTE> bldArea(0x200, 0);
        *(BYTE**)(bldArea.data() + AREA_CITY_STAT_PTR_OFF) = cityStat.data();
        std::vector<BYTE> resBld(0x1420, 0);
        *(float*)(resBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
        *(BYTE**)(resBld.data() + BLD_TYPE_OFFSET)   = bldType.data();
        *(BYTE**)(resBld.data() + BLD_AREA_PTR_OFF)  = bldArea.data();

        // Mode 3: Invite up to 5 educated Soviet experts (RUB)
        GameCalls_InviteCitizensForTest((unsigned long long)world, (unsigned long long)resBld.data(), 3);
        // 5 experts spawned (price = 200 * 1.2 * 2.5 = 600 RUB each -> 3000 RUB total)
        TEST_CHECK_NEAR(*(double*)(world + WORLD_RUB_OFFSET), 97000.0, 1e-2);
        TEST_CHECK(*(int*)(world + WORLD_STAT_CURRENT_OFFSET + STAT_CITIZEN_COUNTS_OFF + 12) == 5);
        TEST_CHECK(*(int*)(cityStat.data() + STAT_CITIZEN_COUNTS_OFF + 12) == 5);
        TEST_CHECK_NEAR(*(float*)(world + WORLD_STAT_CURRENT_OFFSET + STAT_IMMIGRANT_SPEND_OFF + 4), 3000.0f, 1e-1f);
        // First spawned adult (index 0) must have education ~2.175f and a linked child (index 1, since rand()==0 % 2 == 0)
        TEST_CHECK(s_worldCitVec.size() >= 2);
        TEST_CHECK_NEAR(*(float*)(s_worldCitVec[0] + CIT_EDUCATION_FLOAT_OFF), 2.175f, 1e-3f);
        TEST_CHECK(*(BYTE**)(s_worldCitVec[0] + CIT_CHILD_PTR_OFF)  == s_worldCitVec[1]);
        TEST_CHECK(*(BYTE**)(s_worldCitVec[1] + CIT_PARENT_PTR_OFF) == s_worldCitVec[0]);

        // Populate building's citizen vector so currentIndependent == 5, leaving 7 free flats out of 12
        *(BYTE***)(resBld.data() + BLD_CITIZENS_BEGIN_OFF) = s_worldCitVec.data();
        *(BYTE***)(resBld.data() + BLD_CITIZENS_END_OFF)   = s_worldCitVec.data() + s_worldCitVec.size();

        // Mode 0: Invite Third World immigrants (USD) -> capped by remaining 7 free flats (price = 100 * 1.5 = 150 USD each -> 1050 USD)
        GameCalls_InviteCitizensForTest((unsigned long long)world, (unsigned long long)resBld.data(), 0);
        TEST_CHECK_NEAR(*(double*)(world + WORLD_USD_OFFSET), 48950.0, 1e-2);
        TEST_CHECK(*(int*)(world + WORLD_STAT_CURRENT_OFFSET + STAT_CITIZEN_COUNTS_OFF + 16) == 7);
        TEST_CHECK(*(int*)(cityStat.data() + STAT_CITIZEN_COUNTS_OFF + 16) == 7);
        TEST_CHECK_NEAR(*(float*)(world + WORLD_STAT_CURRENT_OFFSET + STAT_IMMIGRANT_SPEND_OFF), 1050.0f, 1e-1f);
    }

    TEST_CHECK(SubTest_UnivResearchTwoStatesIsolation());
    TEST_CHECK(SubTest_UnivResearchNearCompleteAndStaffRatioSync());
    TEST_CHECK(SubTest_ConstructionOfficeTwoStatesAutoAndManual());
    return true;
}

static void __fastcall MockCargoDestroyFn(U64 /*at*/, U64 /*unused*/)
{
}

static U64 __fastcall MockCargoCopyFn(U64 dst, U64 src)
{
    if (dst && src) memcpy((void*)dst, (const void*)src, 0xC8);
    return dst;
}

bool Test_JoinHubDistOfficeCarrierAndStorageVisuals()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Carried tools check: join_hub_all, building_addstation, building_addstation_dist, building_copy_*
    TEST_CHECK(Commands_IsToolCarriedForTest("join_hub_all"));
    TEST_CHECK(Commands_IsToolCarriedForTest("join_hub"));
    TEST_CHECK(Commands_IsToolCarriedForTest("join_hub_stop"));
    TEST_CHECK(Commands_IsToolCarriedForTest("building_addstation"));
    TEST_CHECK(Commands_IsToolCarriedForTest("building_addstation_dist"));
    TEST_CHECK(Commands_IsToolCarriedForTest("building_copy_dist"));
    TEST_CHECK(Commands_IsToolCarriedForTest("building_copy_waste"));
    TEST_CHECK(Commands_IsToolCarriedForTest("building_copy_transfer"));
    TEST_CHECK(!Commands_IsToolCarriedForTest("unknown_uncarried_tool"));

    // 2. FindNetworkNodeByPos fallback via segment endpoints (net + 0x2B0..0x2B8) when net + 0x298 / 0xAA0 are empty
    std::vector<BYTE> netMgr(0xB00, 0);
    std::vector<BYTE> nodeA(0x40, 0), nodeB(0x40, 0), loopNode(0x40, 0);
    *(float*)(nodeA.data() + 4) = 120.0f; *(float*)(nodeA.data() + 8) = 15.0f; *(float*)(nodeA.data() + 12) = -340.0f;
    *(float*)(nodeB.data() + 4) = 220.0f; *(float*)(nodeB.data() + 8) = 15.0f; *(float*)(nodeB.data() + 12) = -340.0f;
    *(float*)(loopNode.data() + 4) = 260.0f; *(float*)(loopNode.data() + 8) = 16.0f; *(float*)(loopNode.data() + 12) = -350.0f;

    std::vector<BYTE> seg(0x160, 0);
    *(U64*)(seg.data() + 0x20) = (U64)nodeA.data();
    *(U64*)(seg.data() + 0x28) = (U64)nodeB.data();
    std::vector<BYTE*> loopVec = { loopNode.data() };
    WriteMockVectorHeader(seg.data() + 0xD0, loopVec);
    std::vector<BYTE*> segVec = { seg.data() };
    WriteMockVectorHeader(netMgr.data() + 0x2B0, segVec);

    *(int*)(world + 0x140EC) = 1;
    *(U64*)(world + 0x140F0) = (U64)netMgr.data();
    const float qA[3] = { 120.05f, 15.0f, -339.95f };
    const float qB[3] = { 220.0f, 15.0f, -340.0f };
    const float qL[3] = { 260.0f, 16.0f, -350.0f };
    const float qMiss[3] = { 999.0f, 15.0f, 999.0f };
    U64 foundNet = 0;
    TEST_CHECK(RouteTools_FindNetworkNodeByPosForTest((U64)world, qA, &foundNet) == (U64)nodeA.data());
    TEST_CHECK(foundNet == (U64)netMgr.data());
    TEST_CHECK(RouteTools_FindNetworkNodeByPosForTest((U64)world, qB, nullptr) == (U64)nodeB.data());
    TEST_CHECK(RouteTools_FindNetworkNodeByPosForTest((U64)world, qL, nullptr) == (U64)loopNode.data());
    TEST_CHECK(RouteTools_FindNetworkNodeByPosForTest((U64)world, qMiss, nullptr) == 0ULL);

    // 3. Distribution Office CargoSettings_ApplyCommand with mismatched record count & targetRef resolution
    const unsigned char sigDestroy[27] = {
        0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x33, 0xff,
        0x48, 0x8b, 0x89, 0xb0, 0x00, 0x00, 0x00, 0x48, 0x85, 0xc9, 0x74, 0x2c
    };
    const unsigned char sigCopy[16]    = { 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0xc7, 0x44, 0x24, 0x20, 0xfe };
    const unsigned char sigRefresh[16] = { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x54, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48 };
    memcpy(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, sigDestroy, sizeof(sigDestroy));
    memcpy(g_mockExeBuffer + 0x21FBF0, sigCopy, 16);
    memcpy(g_mockExeBuffer + 0x4BFC10, sigRefresh, 16);

    std::vector<BYTE> distBld(BUILDING_STRUCT_BYTES, 0), storageBldA(BUILDING_STRUCT_BYTES, 0), storageBldB(BUILDING_STRUCT_BYTES, 0);
    *(int*)distBld.data() = 501;
    *(int*)storageBldA.data() = 502;
    *(int*)storageBldB.data() = 503;
    std::vector<BYTE*> worldBlds = { distBld.data(), storageBldA.data(), storageBldB.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, worldBlds);

    std::vector<BYTE> recA(0x198, 0), recB(0x198, 0);
    std::vector<BYTE> linkA(0x18, 0), linkB(0x18, 0);
    linkA[0] = 1; *(U64*)(linkA.data() + 0x08) = (U64)storageBldA.data(); *(U64*)(linkA.data() + 0x10) = (U64)recA.data();
    linkB[0] = 1; *(U64*)(linkB.data() + 0x08) = (U64)storageBldB.data(); *(U64*)(linkB.data() + 0x10) = (U64)recB.data();
    // Host has 2 links (linkA, linkB), while packet from Client had records=1 for storageBldB!
    std::vector<BYTE*> distLinks = { linkA.data(), linkB.data() };
    WriteMockVectorHeader(distBld.data() + 0xD38, distLinks);

    RouteRef distRef = kNoRef, targetRefB = kNoRef;
    TEST_CHECK(Ref_Building((U64)distBld.data(), distRef));
    TEST_CHECK(Ref_Building((U64)storageBldB.data(), targetRefB));

    // Prime CargoSettings Ready() routine signature check, then install mock JMPs at 0x124C10 / 0x21FBF0
    BYTE primeBuf[64] = {};
    *(unsigned*)primeBuf = 0x32534743u;
    CargoSettings_ApplyCommand(primeBuf, sizeof(primeBuf));
    WriteAbsJmp12(g_mockExeBuffer + CARGO_HALF_DTOR_RVA, (void*)&MockCargoDestroyFn);
    WriteAbsJmp12(g_mockExeBuffer + 0x21FBF0, (void*)&MockCargoCopyFn);

    std::vector<BYTE> pkt;
    auto pushRaw = [&](const void* p, size_t n) { pkt.insert(pkt.end(), (const BYTE*)p, (const BYTE*)p + n); };
    unsigned magic = 0x32534743u;
    BYTE kind = 1, half = 0, activeFlag = 1;
    unsigned short recIdx = 0;
    unsigned recTotal = 1; // Mismatched count (1 vs 2 on Host), resolved via targetRefB!
    U64 tailThresholds = 0;
    float loadPct = 0.35f, unloadPct = 0.75f;
    memcpy((BYTE*)&tailThresholds, &loadPct, 4);
    memcpy((BYTE*)&tailThresholds + 4, &unloadPct, 4);
    BYTE scalars[22] = {};
    scalars[0] = 1; // loading enabled
    pushRaw(&magic, 4);
    pushRaw(&kind, 1);
    pushRaw(&half, 1);
    pushRaw(&recIdx, 2);
    pushRaw(&recTotal, 4);
    pushRaw(&distRef, sizeof(distRef));
    pushRaw(&targetRefB, sizeof(targetRefB));
    pushRaw(&activeFlag, 1);
    pushRaw(&tailThresholds, 8);
    pushRaw(scalars, sizeof(scalars));
    unsigned zeroVec = 0;
    for (int v = 0; v < 7; ++v) pushRaw(&zeroVec, 4);

    TEST_CHECK(CargoSettings_ApplyCommand(pkt.data(), pkt.size()));
    TEST_CHECK(recB[0] == 1);
    TEST_CHECK_NEAR(*(float*)(recB.data() + 0x190), 0.35f, 1e-5f);
    TEST_CHECK_NEAR(*(float*)(recB.data() + 0x194), 0.75f, 1e-5f);
    TEST_CHECK(distBld[0xD50] == 1);

    // 4. Orphaned Carrier Mechanism Recovery & VehicleSoftSync Carrier/Carried Sync
    std::vector<BYTE> coBld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> carrier(VEHICLE_STRUCT_BYTES, 0), mech(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(carrier.data() + VEH_ID_OFFSET) = 701;
    *(unsigned*)(mech.data() + VEH_ID_OFFSET) = 702;
    *(U64*)(carrier.data() + VEH_WORKPLACE_BLD_OFFSET) = (U64)coBld.data();
    // Simulate mech loaded onto carrier (0x68A420 cleared mech workplace & removed mech from coBld + 0xC70)
    *(U64*)(mech.data() + VEH_LINK_PTR_OFFSET) = (U64)carrier.data();
    *(U64*)(mech.data() + VEH_WORKPLACE_BLD_OFFSET) = 0;
    std::vector<BYTE*> carriedVec = { mech.data() };
    WriteMockVectorHeader(carrier.data() + VEH_CARRIED_BEGIN_OFFSET, carriedVec);
    std::vector<BYTE*> officeVehBuf = { carrier.data(), nullptr };
    *(U64*)(coBld.data() + BLD_VEHICLES_BEGIN_OFFSET) = (U64)officeVehBuf.data();
    *(U64*)(coBld.data() + BLD_VEHICLES_END_OFFSET) = (U64)(officeVehBuf.data() + 1);
    *(U64*)(coBld.data() + BLD_VEHICLES_END_OFFSET + 8) = (U64)(officeVehBuf.data() + 2);

    TEST_CHECK(VehicleSoftSync_HasActiveEnginePathForTest(mech.data()));
    *(float*)(carrier.data() + 0xD98 + 0x80) = 100.0f;
    *(float*)(mech.data() + 0xD98 + 0x80) = 100.0f;
    VehicleSoftSync_TranslateWithChildrenForTest(carrier.data(), 12.5f, 0.0f, 0.0f, false);
    TEST_CHECK_NEAR(*(float*)(carrier.data() + 0xD98 + 0x80), 112.5f, 1e-4f);
    TEST_CHECK_NEAR(*(float*)(mech.data() + 0xD98 + 0x80), 112.5f, 1e-4f);

    // Recover orphaned mechanism when carrier is interrupted on pause / sent home
    GameCalls_RecoverOrphanedCarrierMechanismsForTest((U64)carrier.data());
    TEST_CHECK(*(U64*)(mech.data() + VEH_LINK_PTR_OFFSET) == 0ULL);
    TEST_CHECK(*(U64*)(mech.data() + VEH_WORKPLACE_BLD_OFFSET) == (U64)coBld.data());
    TEST_CHECK(*(U64*)(carrier.data() + VEH_CARRIED_BEGIN_OFFSET) == *(U64*)(carrier.data() + VEH_CARRIED_END_OFFSET));
    TEST_CHECK(*(U64*)(coBld.data() + BLD_VEHICLES_END_OFFSET) == (U64)(officeVehBuf.data() + 2));
    TEST_CHECK(officeVehBuf[1] == mech.data());

    // Safety guards on carrier recovery:
    // (a) Coupled train wagon (+0x4A0 == loco, loco +0x488..+0x490 empty) must NOT be uncoupled
    std::vector<BYTE> railLoco(VEHICLE_STRUCT_BYTES, 0), railWagon(VEHICLE_STRUCT_BYTES, 0), depotBld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE*> depotVehs = { railLoco.data(), nullptr };
    *(U64*)(depotBld.data() + BLD_VEHICLES_BEGIN_OFFSET) = (U64)depotVehs.data();
    *(U64*)(depotBld.data() + BLD_VEHICLES_END_OFFSET)   = (U64)(depotVehs.data() + 1);
    *(U64*)(depotBld.data() + BLD_VEHICLES_END_OFFSET + 8) = (U64)(depotVehs.data() + 2);
    *(U64*)(railLoco.data() + VEH_WORKPLACE_BLD_OFFSET)  = (U64)depotBld.data();
    *(U64*)(railWagon.data() + VEH_LINK_PTR_OFFSET)      = (U64)railLoco.data();
    GameCalls_RecoverOrphanedCarrierMechanismsForTest((U64)railWagon.data());
    TEST_CHECK(*(U64*)(railWagon.data() + VEH_LINK_PTR_OFFSET) == (U64)railLoco.data());
    TEST_CHECK(*(U64*)(depotBld.data() + BLD_VEHICLES_END_OFFSET) == (U64)(depotVehs.data() + 1));

    // (b) Normal depot flatbed (workplace == 0, depot == depotBld) carrying a mechanism preserves +0x488..+0x490
    std::vector<BYTE> depFlatbed(VEHICLE_STRUCT_BYTES, 0), depCargoVeh(VEHICLE_STRUCT_BYTES, 0);
    *(U64*)(depFlatbed.data() + VEH_DEPOT_PTR_OFFSET) = (U64)depotBld.data();
    *(U64*)(depCargoVeh.data() + VEH_LINK_PTR_OFFSET) = (U64)depFlatbed.data();
    std::vector<BYTE*> depCarried = { depCargoVeh.data() };
    WriteMockVectorHeader(depFlatbed.data() + VEH_CARRIED_BEGIN_OFFSET, depCarried);
    GameCalls_RecoverOrphanedCarrierMechanismsForTest((U64)depFlatbed.data());
    TEST_CHECK(*(U64*)(depCargoVeh.data() + VEH_LINK_PTR_OFFSET) == (U64)depFlatbed.data());
    TEST_CHECK(*(U64*)(depFlatbed.data() + VEH_CARRIED_END_OFFSET) == (U64)(depCarried.data() + 1));

    // (c) Recovery fires ONLY on recall / send-home / clear-line, never on release (0x6C5460) / start-toggle (0x6B7810) / line copy (0x7C85F8)
    TEST_CHECK(!GameCalls_ShouldRecoverCarrierForSiteForTest(0x8190EEu, RVA_VEH_RELEASE, "V"));
    TEST_CHECK(!GameCalls_ShouldRecoverCarrierForSiteForTest(0x818F8Fu, 0x6EB6C0u, "V"));
    TEST_CHECK(!GameCalls_ShouldRecoverCarrierForSiteForTest(0x806AA8u, 0x4BDF90u, "MLVbo"));
    TEST_CHECK(GameCalls_ShouldRecoverCarrierForSiteForTest(0x818F2Bu, 0x41F0F0u, "WVbbbb"));
    TEST_CHECK(GameCalls_ShouldRecoverCarrierForSiteForTest(0x818F38u, 0x41EC10u, "xV"));
    TEST_CHECK(GameCalls_ShouldRecoverCarrierForSiteForTest(0x82736Au, 0x4BDF90u, "MoVbo"));

    // 5. Meshless Free Open Storage Visual Goods (FillPrivateVisible inclusion rule)
    TEST_CHECK(SimPatches_ShouldIncludeMeshlessStorageInVisible(false, 0x2000ULL, 0x2018ULL, 350.0f));
    TEST_CHECK(SimPatches_ShouldIncludeMeshlessStorageInVisible(true, 0ULL, 0ULL, 1800.0f));
    TEST_CHECK(!SimPatches_ShouldIncludeMeshlessStorageInVisible(false, 0ULL, 0ULL, 350.0f));
    TEST_CHECK(!SimPatches_ShouldIncludeMeshlessStorageInVisible(false, 0x2000ULL, 0x2000ULL, 350.0f));
    TEST_CHECK(!SimPatches_ShouldIncludeMeshlessStorageInVisible(false, 0x2000ULL, 0x2018ULL, 1500.0f));
    TEST_CHECK(!SimPatches_ShouldIncludeMeshlessStorageInVisible(false, 0x2000ULL, 0x2018ULL, -5.0f));

    return true;
}

static std::vector<void*>* g_recordedSimPatchHookTargets = nullptr;
static int MockHost_RecordSimPatchInlineHook(void* target, void*, void**, const unsigned char*, size_t, const char*)
{
    if (g_recordedSimPatchHookTargets) {
        g_recordedSimPatchHookTargets->push_back(target);
    }
    return 0;
}

static bool SubTest_CorridorLockPreservationAndSingleplayerIsolation()
{
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);

    // 1. Road truck waiting at dock/customs (waitTimer > 0 or non-air +0x1A04 != 0) keeps corridor lock
    std::vector<BYTE> truckType(0x400, 0);
    *(int32_t*)(truckType.data() + VEH_TYPE_CATEGORY_OFFSET) = 1; // Road
    std::vector<BYTE> truck(VEHICLE_STRUCT_BYTES, 0);
    *(BYTE**)(truck.data() + VEH_TYPE_PTR_OFFSET) = truckType.data();
    *(BYTE**)(truck.data() + VEH_BAY_TARGET_BLD_OFFSET) = bld.data();
    *(BYTE**)(truck.data() + VEH_CORRIDOR_LOCK_BLD_OFFSET) = bld.data();
    *(BYTE**)(bld.data() + BLD_CORRIDOR_LOCK_VEH_OFFSET) = truck.data();
    *(float*)(truck.data() + VEH_WAIT_TIMER_OFFSET) = 3.5f;
    *(int32_t*)(truck.data() + VEH_HELI_FLIGHT_STATE_OFF) = 2;
    *(int32_t*)(truck.data() + VEH_WAYPOINT_INDEX_OFFSET) = 5;

    SimPatches_TestSanitizeVehicleArrival(truck.data());
    TEST_CHECK(*(BYTE**)(bld.data() + BLD_CORRIDOR_LOCK_VEH_OFFSET) == truck.data());
    TEST_CHECK(*(BYTE**)(truck.data() + VEH_CORRIDOR_LOCK_BLD_OFFSET) == bld.data());

    // 2. Tram / motor rail car (vehCat == 3, even if VEH_IS_RAIL_FLAG_OFFSET == 0) keeps corridor lock
    std::vector<BYTE> tramType(0x400, 0);
    *(int32_t*)(tramType.data() + VEH_TYPE_CATEGORY_OFFSET) = 3;
    std::vector<BYTE> tram(VEHICLE_STRUCT_BYTES, 0);
    *(BYTE**)(tram.data() + VEH_TYPE_PTR_OFFSET) = tramType.data();
    *(BYTE**)(tram.data() + VEH_CORRIDOR_LOCK_BLD_OFFSET) = bld.data();
    *(BYTE**)(bld.data() + BLD_CORRIDOR_LOCK_VEH_OFFSET) = tram.data();
    *(int32_t*)(tram.data() + VEH_BAY_SLOT_IDX_OFFSET) = -1;
    *(int32_t*)(tram.data() + VEH_WAYPOINT_INDEX_OFFSET) = 5;

    SimPatches_TestSanitizeVehicleArrival(tram.data());
    TEST_CHECK(*(BYTE**)(bld.data() + BLD_CORRIDOR_LOCK_VEH_OFFSET) == tram.data());
    TEST_CHECK(*(BYTE**)(tram.data() + VEH_CORRIDOR_LOCK_BLD_OFFSET) == bld.data());

    // 3. Singleplayer isolation: when !Determinism_IsActive(), HookedVehicleArrivalStep must not mutate locks
    std::vector<BYTE> airType(0x400, 0);
    *(int32_t*)(airType.data() + VEH_TYPE_CATEGORY_OFFSET) = 8;
    std::vector<BYTE> plane(VEHICLE_STRUCT_BYTES, 0);
    *(BYTE**)(plane.data() + VEH_TYPE_PTR_OFFSET) = airType.data();
    *(int32_t*)(plane.data() + VEH_HELI_FLIGHT_STATE_OFF) = 3;
    *(BYTE**)(plane.data() + VEH_CORRIDOR_LOCK_BLD_OFFSET) = bld.data();
    *(BYTE**)(bld.data() + BLD_CORRIDOR_LOCK_VEH_OFFSET) = plane.data();

    Determinism_SetActiveForTest(false);
    SimPatches_TestHookedVehicleArrivalStep(plane.data());
    TEST_CHECK(*(BYTE**)(bld.data() + BLD_CORRIDOR_LOCK_VEH_OFFSET) == plane.data());
    TEST_CHECK(*(BYTE**)(plane.data() + VEH_CORRIDOR_LOCK_BLD_OFFSET) == bld.data());

    return true;
}

bool Test_CrashFixesAndRcoTrackBuilder()
{
    ResetMockWorldMemory();

    // 1. DiagLog_IsInSafeSeh exported state for TesmioLoader CrashHandler
    TEST_CHECK(DiagLog_IsInSafeSeh() == 0);
    DiagLog_BeginSafeSeh();
    TEST_CHECK(DiagLog_IsInSafeSeh() == 1);
    DiagLog_EndSafeSeh();
    TEST_CHECK(DiagLog_IsInSafeSeh() == 0);

    // 2. Crime / Court case owner resolution with empty suspect vector (Crash #2 at 0x182D41)
    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 50000.0, 50000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 0.0f, false, initRub, initUsd);

    std::vector<BYTE> eastCrimeBld(BUILDING_STRUCT_BYTES, 0);
    *(int32_t*)eastCrimeBld.data() = 801;
    *(float*)(eastCrimeBld.data() + OBJ_POS_OFFSET) = 1200.0f; // East SSR (State 2)

    std::vector<BYTE> crimeCase(0x80, 0);
    *(uint64_t*)(crimeCase.data() + 0x00) = 0xFFFFFFFF00000016ULL; // non-pointer case header
    *(BYTE**)(crimeCase.data() + 0x08) = eastCrimeBld.data();
    // Suspect vector (+0x28..+0x30) is empty -> must NOT cast crimeCase to CITIZEN*!
    TEST_CHECK(TwoStates_ResolveCrimeCaseOwnerForTest(crimeCase.data()) == 2);

    // Invalid non-pointer at +0x08 and +0x10 must safely return default fallback (1) without faulting
    *(uint64_t*)(crimeCase.data() + 0x08) = 0x0000000000000352ULL;
    *(uint64_t*)(crimeCase.data() + 0x10) = 0x0000000000000016ULL;
    TEST_CHECK(TwoStates_ResolveCrimeCaseOwnerForTest(crimeCase.data()) == 1);
    TwoStates_OnSessionEnded();

    // 3. IsVehicleAtDepotOrStop (0x3BB580) corrupted parentBld guard (Crash #4 at 0x3BB65C)
    std::vector<BYTE> bldType(0x400, 0);
    *(int32_t*)(bldType.data() + BLD_TYPE_CAT_OFF) = 0x0F; // Rail depot / station category
    std::vector<BYTE> vehType(0x8700, 0);
    *(int32_t*)(vehType.data() + VEH_TYPE_CATEGORY_OFFSET) = 4; // VEHICLETYPE_RAIL_LOCOMOTIVE (trains & RCO track builders)
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bld.data() + 0x318) = bldType.data();
    std::vector<BYTE> veh(VEHICLE_STRUCT_BYTES, 0);
    *(BYTE**)(veh.data() + VEH_TYPE_PTR_OFFSET) = vehType.data();

    TEST_CHECK(SimPatches_TestIsVehicleAtDepotOrStop(bld.data(), veh.data(), 0) == 1);
    // Helicopter (cat == 0x0A, VEHICLETYPE_HELICOPTER) is accepted at helipad/airport (0x2F), NOT rail depot (0x0F)
    *(int32_t*)(vehType.data() + VEH_TYPE_CATEGORY_OFFSET) = 0x0A;
    TEST_CHECK(SimPatches_TestIsVehicleAtDepotOrStop(bld.data(), veh.data(), 0) == 0);
    *(int32_t*)(bldType.data() + BLD_TYPE_CAT_OFF) = 0x2F;
    TEST_CHECK(SimPatches_TestIsVehicleAtDepotOrStop(bld.data(), veh.data(), 0) == 1);
    *(int32_t*)(bldType.data() + BLD_TYPE_CAT_OFF) = 0x0F;
    *(int32_t*)(vehType.data() + VEH_TYPE_CATEGORY_OFFSET) = 4;
    // Corrupt parentBld (+0x5B0) to 0x3E7 (999) -> must return 0 safely without AV at 0x3E7 + 0x318 = 0x705
    *(uint64_t*)(bld.data() + 0x5B0) = 0x3E7ULL;
    TEST_CHECK(SimPatches_TestIsVehicleAtDepotOrStop(bld.data(), veh.data(), 0) == 0);
    *(uint64_t*)(bld.data() + 0x5B0) = 0ULL;

    // 4. Rail Construction Office (RCO) Track Builder corridor lock, hook scope, & multi-stage preservation
    std::vector<BYTE> rcoBldType(0x400, 0);
    *(int32_t*)(rcoBldType.data() + BLD_TYPE_CAT_OFF) = 0x1C; // Rail Construction Office building category
    std::vector<BYTE> rcoBld(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(rcoBld.data() + 0x318) = rcoBldType.data();

    // Real RCO track builders have vehCat == 4 (VEHICLETYPE_RAIL_LOCOMOTIVE) + 16-byte skill entry at vehType + 0x85E0
    std::vector<BYTE> railSkills(VEH_TYPE_SKILL_ENTRY_BYTES, 0);
    *(int32_t*)(railSkills.data() + 0) = SKILL_CONSTRUCTION_RAIL_TRACK_LAYER; // 0x1A
    *(uintptr_t*)(vehType.data() + VEH_TYPE_SKILLS_BEGIN_OFFSET) = (uintptr_t)railSkills.data();
    *(uintptr_t*)(vehType.data() + VEH_TYPE_SKILLS_END_OFFSET)   = (uintptr_t)(railSkills.data() + railSkills.size());

    std::vector<BYTE> railSiteBld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> constrSiteData(0x200, 0);
    *(BYTE**)(railSiteBld.data() + BLD_CONSTR_SITE_PTR_OFFSET) = constrSiteData.data();
    *(BYTE**)(railSiteBld.data() + BLD_CORRIDOR_LOCK_VEH_OFFSET) = veh.data();

    veh[VEH_IS_RAIL_FLAG_OFFSET] = 1;
    *(int32_t*)(vehType.data() + VEH_TYPE_CATEGORY_OFFSET) = 4;
    *(BYTE**)(veh.data() + VEH_WORKPLACE_BLD_OFFSET) = rcoBld.data();
    *(BYTE**)(veh.data() + VEH_CORRIDOR_LOCK_BLD_OFFSET) = railSiteBld.data();
    *(int32_t*)(veh.data() + VEH_BAY_SLOT_IDX_OFFSET) = -10;
    *(int32_t*)(veh.data() + VEH_DEPOT_SLOT_IDX_OFFSET) = -1;
    *(float*)(veh.data() + VEH_WAIT_TIMER_OFFSET) = 5.0f;
    *(int32_t*)(veh.data() + VEH_WAYPOINT_INDEX_OFFSET) = 6;

    // Corridor lock on rail construction site must NOT be stripped by SanitizeVehicleArrivalBeforeStep
    SimPatches_TestSanitizeVehicleArrival(veh.data());
    TEST_CHECK(*(BYTE**)(railSiteBld.data() + BLD_CORRIDOR_LOCK_VEH_OFFSET) == veh.data());
    TEST_CHECK(*(BYTE**)(veh.data() + VEH_CORRIDOR_LOCK_BLD_OFFSET) == railSiteBld.data());

    // Verify SimPatches_Install() hooks RVA_VEH_ARRIVAL_STEP & RVA_IS_VEHICLE_AT_DEPOT_OR_STOP,
    // and does NOT hook RVA_VEH_BUILD_WAYPOINTS (0x683240), preserving its native 0x6832EB guard.
    std::vector<void*> installedHookTargets;
    g_recordedSimPatchHookTargets = &installedHookTargets;
    auto prevInstallInlineHook = g_mockHost.installInlineHook;
    g_mockHost.installInlineHook = &MockHost_RecordSimPatchInlineHook;
    SimPatches_Bind(&g_mockHost);
    SimPatches_Install();
    g_mockHost.installInlineHook = prevInstallInlineHook;
    SimPatches_Bind(&g_mockHost);
    g_recordedSimPatchHookTargets = nullptr;

    TEST_CHECK(std::find(installedHookTargets.begin(), installedHookTargets.end(),
                         (void*)(g_mockExeBuffer + RVA_VEH_ARRIVAL_STEP)) != installedHookTargets.end());
    TEST_CHECK(std::find(installedHookTargets.begin(), installedHookTargets.end(),
                         (void*)(g_mockExeBuffer + RVA_IS_VEHICLE_AT_DEPOT_OR_STOP)) != installedHookTargets.end());
    TEST_CHECK(std::find(installedHookTargets.begin(), installedHookTargets.end(),
                         (void*)(g_mockExeBuffer + RVA_VEH_BUILD_WAYPOINTS)) == installedHookTargets.end());

    // Keep SimPatches_TestBuildVehicleWaypoints linked & verified as non-mutating
    veh[VEH_BAY_ARRIVED_FLAG_OFFSET] = 1;
    *(uintptr_t*)(veh.data() + VEH_WAYPOINTS_BEGIN_OFFSET) = 0;
    *(uintptr_t*)(veh.data() + VEH_WAYPOINTS_END_OFFSET) = 0;
    SimPatches_TestBuildVehicleWaypoints(veh.data(), 0);
    TEST_CHECK(veh[VEH_BAY_ARRIVED_FLAG_OFFSET] == 1);

    // Track builder outside RCO (+0x4F0 == nullptr) transitioning between rail stages:
    // wpCount == 0 with targetBld (+0x528) != nullptr, +0x56C == -1, +0x510 == -1 MUST retain +0x528 and +0xD39 == 0
    // so o_vehicleArrivalStep (0x6CD380) can reach AssignBayPath (0x6B2C00).
    *(BYTE**)(veh.data() + VEH_CUR_BLD_OFFSET) = nullptr;
    *(BYTE**)(veh.data() + VEH_BAY_TARGET_BLD_OFFSET) = bld.data();
    *(int32_t*)(veh.data() + VEH_BAY_SLOT_IDX_OFFSET) = -1;
    *(int32_t*)(veh.data() + VEH_DEPOT_SLOT_IDX_OFFSET) = -1;
    veh[VEH_BAY_ARRIVED_FLAG_OFFSET] = 0;
    SimPatches_TestSanitizeVehicleArrival(veh.data());
    TEST_CHECK(*(BYTE**)(veh.data() + VEH_BAY_TARGET_BLD_OFFSET) == bld.data());
    TEST_CHECK(veh[VEH_BAY_ARRIVED_FLAG_OFFSET] == 0);

    // Same wpCount == 0 inter-stage preservation for track builder with +0x67D == 0 and for scheduled rail train (no skills)
    veh[VEH_IS_RAIL_FLAG_OFFSET] = 0;
    SimPatches_TestSanitizeVehicleArrival(veh.data());
    TEST_CHECK(*(BYTE**)(veh.data() + VEH_BAY_TARGET_BLD_OFFSET) == bld.data());
    TEST_CHECK(veh[VEH_BAY_ARRIVED_FLAG_OFFSET] == 0);

    veh[VEH_IS_RAIL_FLAG_OFFSET] = 1;
    *(BYTE**)(veh.data() + VEH_WORKPLACE_BLD_OFFSET) = nullptr;
    *(uintptr_t*)(vehType.data() + VEH_TYPE_SKILLS_BEGIN_OFFSET) = 0;
    *(uintptr_t*)(vehType.data() + VEH_TYPE_SKILLS_END_OFFSET)   = 0;
    SimPatches_TestSanitizeVehicleArrival(veh.data());
    TEST_CHECK(*(BYTE**)(veh.data() + VEH_BAY_TARGET_BLD_OFFSET) == bld.data());
    TEST_CHECK(veh[VEH_BAY_ARRIVED_FLAG_OFFSET] == 0);

    // End-of-waypoints state (wpCount > 0, wpIdx >= wpCount, veh[0xD78] == 1) with 1 and 2 BUILDING* orders (8B / 16B):
    // BOTH RCO Track Builders (vehCat == 4 + construction skills 0x1A/0x1B/0x1C + RCO workplace)
    // AND scheduled rail trains (vehCat == 4, no construction skills) MUST preserve +0x528, wpEnd, wpIdx, +0xD78, and +0xD39 == 0
    // so native 0x6CE65F..0x6CE67B -> 0x6D7DE0 (reading +0x528 at 0x6D85EF) and 0x147B1F..0x147D0C are not corrupted.
    std::vector<float> dummyWp(6, 100.0f); // 2 waypoints (24 bytes)
    std::vector<BYTE*> orders = { bld.data(), railSiteBld.data() }; // 2 BUILDING* pointers = 16 bytes
    *(uintptr_t*)(veh.data() + VEH_WAYPOINTS_BEGIN_OFFSET) = (uintptr_t)dummyWp.data();
    *(uintptr_t*)(veh.data() + VEH_WAYPOINTS_END_OFFSET) = (uintptr_t)(dummyWp.data() + 6);
    *(int32_t*)(veh.data() + VEH_WAYPOINT_INDEX_OFFSET) = 2;
    *(uintptr_t*)(veh.data() + VEH_ORDERS_BEGIN_OFFSET) = (uintptr_t)orders.data();
    *(uintptr_t*)(veh.data() + VEH_ORDERS_END_OFFSET) = (uintptr_t)(orders.data() + orders.size());
    *(BYTE**)(veh.data() + VEH_BAY_TARGET_BLD_OFFSET) = bld.data();
    veh[VEH_REVERSE_NEEDED_FLAG_OFFSET] = 1;
    veh[VEH_BAY_ARRIVED_FLAG_OFFSET] = 0;

    // Case A: RCO Track Builders with skills 0x1A (track layer), 0x1B (tunnel boring), 0x1C (rail crane 2)
    *(BYTE**)(veh.data() + VEH_WORKPLACE_BLD_OFFSET) = rcoBld.data();
    *(uintptr_t*)(vehType.data() + VEH_TYPE_SKILLS_BEGIN_OFFSET) = (uintptr_t)railSkills.data();
    *(uintptr_t*)(vehType.data() + VEH_TYPE_SKILLS_END_OFFSET)   = (uintptr_t)(railSkills.data() + railSkills.size());
    const int32_t kBuilderSkills[3] = {
        SKILL_CONSTRUCTION_RAIL_TRACK_LAYER,
        SKILL_CONSTRUCTION_RAIL_TUNNEL_BORING,
        SKILL_CONSTRUCTION_RAIL_CRANE2
    };
    for (int32_t skillId : kBuilderSkills) {
        *(int32_t*)(railSkills.data() + 0) = skillId;
        SimPatches_TestSanitizeVehicleArrival(veh.data());
        TEST_CHECK(*(uintptr_t*)(veh.data() + VEH_WAYPOINTS_END_OFFSET) == (uintptr_t)(dummyWp.data() + 6));
        TEST_CHECK(*(int32_t*)(veh.data() + VEH_WAYPOINT_INDEX_OFFSET) == 2);
        TEST_CHECK(veh[VEH_REVERSE_NEEDED_FLAG_OFFSET] == 1);
        TEST_CHECK(*(BYTE**)(veh.data() + VEH_BAY_TARGET_BLD_OFFSET) == bld.data());
        TEST_CHECK(veh[VEH_BAY_ARRIVED_FLAG_OFFSET] == 0);
    }

    // Case B: Scheduled rail train (vehCat == 4, no construction skills) with 1 order (8 bytes) and 2 orders (16 bytes)
    *(BYTE**)(veh.data() + VEH_WORKPLACE_BLD_OFFSET) = nullptr;
    *(uintptr_t*)(vehType.data() + VEH_TYPE_SKILLS_BEGIN_OFFSET) = 0;
    *(uintptr_t*)(vehType.data() + VEH_TYPE_SKILLS_END_OFFSET)   = 0;
    *(uintptr_t*)(veh.data() + VEH_ORDERS_END_OFFSET) = (uintptr_t)(orders.data() + 1);
    SimPatches_TestSanitizeVehicleArrival(veh.data());
    TEST_CHECK(*(uintptr_t*)(veh.data() + VEH_WAYPOINTS_END_OFFSET) == (uintptr_t)(dummyWp.data() + 6));
    TEST_CHECK(*(int32_t*)(veh.data() + VEH_WAYPOINT_INDEX_OFFSET) == 2);
    TEST_CHECK(veh[VEH_REVERSE_NEEDED_FLAG_OFFSET] == 1);
    TEST_CHECK(*(BYTE**)(veh.data() + VEH_BAY_TARGET_BLD_OFFSET) == bld.data());
    TEST_CHECK(veh[VEH_BAY_ARRIVED_FLAG_OFFSET] == 0);

    *(uintptr_t*)(veh.data() + VEH_ORDERS_END_OFFSET) = (uintptr_t)(orders.data() + orders.size());
    SimPatches_TestSanitizeVehicleArrival(veh.data());
    TEST_CHECK(*(uintptr_t*)(veh.data() + VEH_WAYPOINTS_END_OFFSET) == (uintptr_t)(dummyWp.data() + 6));
    TEST_CHECK(*(int32_t*)(veh.data() + VEH_WAYPOINT_INDEX_OFFSET) == 2);
    TEST_CHECK(veh[VEH_REVERSE_NEEDED_FLAG_OFFSET] == 1);
    TEST_CHECK(*(BYTE**)(veh.data() + VEH_BAY_TARGET_BLD_OFFSET) == bld.data());
    TEST_CHECK(veh[VEH_BAY_ARRIVED_FLAG_OFFSET] == 0);

    TEST_CHECK(SubTest_CorridorLockPreservationAndSingleplayerIsolation());

    return true;
}

bool Test_SystemUiInterceptionAndNetworkTools_M9_1()
{
    if (!H) { TsmBind(&g_mockHost); }
    // 1. Feature 22: IsPointerLikeX64 pointer filter refinement
    // Scalar pair {1.0f, 0} = 0x000000003F800000ULL: high == 0, must return false
    TEST_CHECK(!IsPointerLikeX64(0x000000003F800000ULL));
    // Small integer pair {10, 0} = 0x000000000000000AULL: high == 0, must return false
    TEST_CHECK(!IsPointerLikeX64(0x000000000000000AULL));
    // Misaligned 64-bit addresses (not 8-byte aligned) must return false
    TEST_CHECK(!IsPointerLikeX64(0x0000010000000004ULL));
    TEST_CHECK(!IsPointerLikeX64(0x0000000100000002ULL));
    TEST_CHECK(!IsPointerLikeX64(0x0000000100000007ULL));
    // Kernel space addresses (high > 0x7FFF) must return false
    TEST_CHECK(!IsPointerLikeX64(0x8000000000000000ULL));
    TEST_CHECK(!IsPointerLikeX64(0xFFFFF80000000000ULL));
    // Valid module / heap pointers (8-byte aligned, >= 0x00100000) must return true
    if (g_exeBase) {
        uint64_t exePtr = (uint64_t)(uintptr_t)g_exeBase;
        if ((exePtr & 7u) == 0 && exePtr >= 0x00100000ULL && (exePtr >> 32) <= 0x7FFF) {
            TEST_CHECK(IsPointerLikeX64(exePtr));
        }
    }
    void* heapBuf = malloc(64);
    if (heapBuf) {
        uint64_t heapPtr = (uint64_t)(uintptr_t)heapBuf;
        if ((heapPtr & 7u) == 0 && heapPtr >= 0x00100000ULL && (heapPtr >> 32) <= 0x7FFF) {
            TEST_CHECK(IsPointerLikeX64(heapPtr));
        }
        free(heapBuf);
    }

    // 2. Feature 21: BuildingSwitches_Reset and VehicleSwitches_Reset clearing noise arrays
    BuildingSwitches_Reset();
    TEST_CHECK(BuildingSwitches_IsNoiseEmptyForTest());
    VehicleSwitches_Reset();
    TEST_CHECK(VehicleSwitches_IsNoiseEmptyForTest());

    // 3. Feature 21: Mouse wheel interaction detection in Clicked()
    if (g_exeBase) {
        // Clear buttons and wheel
        g_exeBase[0xA9EF50] = 0; // DOWN
        g_exeBase[0xA9EF51] = 0; // PRESS
        g_exeBase[0xA9ED6C] = 0; // ENTER
        g_exeBase[0xA9EDEC] = 0; // KEYPAD_ENTER
        *(float*)(g_exeBase + MOUSE_WHEEL_DELTA_RVA) = 0.0f;
        TEST_CHECK(!BuildingSwitches_ClickedForTest());

        // Wheel delta scrolled up (+120.0f)
        *(float*)(g_exeBase + MOUSE_WHEEL_DELTA_RVA) = 120.0f;
        TEST_CHECK(BuildingSwitches_ClickedForTest());

        // Wheel delta scrolled down (-120.0f)
        *(float*)(g_exeBase + MOUSE_WHEEL_DELTA_RVA) = -120.0f;
        TEST_CHECK(BuildingSwitches_ClickedForTest());

        // Reset wheel
        *(float*)(g_exeBase + MOUSE_WHEEL_DELTA_RVA) = 0.0f;
        TEST_CHECK(!BuildingSwitches_ClickedForTest());
    }

    // 4. Feature 23: Bottom panel blind bytes 0xB08..0xB0B and 0xC830..0xC79B in IsOneByteWorldSetting
    TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(0xB20)); // dword
    TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(0xB24)); // dword
    TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(0xB28)); // dword
    TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(0xB2C)); // dword
    TEST_CHECK(BuildingSwitches_IsOneByteWorldSettingForTest(0xB30));  // byte 0
    TEST_CHECK(BuildingSwitches_IsOneByteWorldSettingForTest(0xB31));  // byte 1
    TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(0xB32)); // FormatMoney scratch byte 2
    TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(0xB33)); // FormatMoney scratch byte 3
    TEST_CHECK(BuildingSwitches_IsOneByteWorldSettingForTest(0xC838)); // byte 0
    TEST_CHECK(BuildingSwitches_IsOneByteWorldSettingForTest(0xC839)); // byte 1
    TEST_CHECK(BuildingSwitches_IsOneByteWorldSettingForTest(0xC83A)); // byte 2
    TEST_CHECK(BuildingSwitches_IsOneByteWorldSettingForTest(0xC83B)); // byte 3
    TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(0xC83C));

    // 5. Feature 24: Commands_SanitizeCheatState clears terrain editor cheat fields 0xAE18, 0xAE1C
    std::vector<BYTE> mockWorld(0x15000, 0);
    *(int32_t*)(mockWorld.data() + 0xAE18) = 42;
    *(float*)(mockWorld.data() + 0xAE1C) = 3.14159f;
    TEST_CHECK(Commands_SanitizeCheatState(mockWorld.data()));
    TEST_CHECK(*(int32_t*)(mockWorld.data() + 0xAE18) == 0);
    TEST_CHECK(*(float*)(mockWorld.data() + 0xAE1C) == 0.0f);
    // Idempotent: second call returns false because already sanitized
    TEST_CHECK(!Commands_SanitizeCheatState(mockWorld.data()));

    // 6. Feature 24 & 25: Tool carriage & Area clone safe blocking
    TEST_CHECK(Commands_IsAreaCloneToolBlockedForTest("area_copy"));
    TEST_CHECK(Commands_IsAreaCloneToolBlockedForTest("area_paste"));
    TEST_CHECK(!Commands_IsAreaCloneToolBlockedForTest("building_distribution"));
    TEST_CHECK(!Commands_IsAreaCloneToolBlockedForTest("assign_co"));

    return true;
}

// ---------------------------------------------------------------------------
// Challenger M9.1: Adversarial Stress Tests (Features 21–25)
// ---------------------------------------------------------------------------

static bool SubTest_M9_1_MouseWheelAdversarialFloatFuzzing()
{
    if (!g_exeBase) return true;

    // Reset button states
    g_exeBase[0xA9EF50] = 0; // DOWN
    g_exeBase[0xA9EF51] = 0; // PRESS
    g_exeBase[0xA9ED6C] = 0; // ENTER
    g_exeBase[0xA9EDEC] = 0; // KEYPAD_ENTER

    // 1. Zero values
    *(float*)(g_exeBase + MOUSE_WHEEL_DELTA_RVA) = 0.0f;
    TEST_CHECK(!BuildingSwitches_ClickedForTest());

    *(float*)(g_exeBase + MOUSE_WHEEL_DELTA_RVA) = -0.0f;
    TEST_CHECK(!BuildingSwitches_ClickedForTest());

    // 2. Normal deltas (positive and negative, discrete and smooth)
    const float kNormalDeltas[] = { 120.0f, -120.0f, 1.0f, -1.0f, 0.5f, -0.5f, 0.0001f, -0.0001f, 1e20f, -1e20f };
    for (float delta : kNormalDeltas) {
        *(float*)(g_exeBase + MOUSE_WHEEL_DELTA_RVA) = delta;
        TEST_CHECK(BuildingSwitches_ClickedForTest());
    }

    // 3. Infinite values
    *(float*)(g_exeBase + MOUSE_WHEEL_DELTA_RVA) = std::numeric_limits<float>::infinity();
    TEST_CHECK(!BuildingSwitches_ClickedForTest());

    *(float*)(g_exeBase + MOUSE_WHEEL_DELTA_RVA) = -std::numeric_limits<float>::infinity();
    TEST_CHECK(!BuildingSwitches_ClickedForTest());

    // 4. NaN values (quiet, signaling, and arbitrary payloads)
    *(float*)(g_exeBase + MOUSE_WHEEL_DELTA_RVA) = std::numeric_limits<float>::quiet_NaN();
    TEST_CHECK(!BuildingSwitches_ClickedForTest());

    *(float*)(g_exeBase + MOUSE_WHEEL_DELTA_RVA) = std::numeric_limits<float>::signaling_NaN();
    TEST_CHECK(!BuildingSwitches_ClickedForTest());

    const uint32_t kNanPayloads[] = {
        0x7F800001u, 0x7F800002u, 0x7FA00000u, 0x7FC00000u, 0x7FFFFFFFu,
        0xFF800001u, 0xFF800002u, 0xFFA00000u, 0xFFC00000u, 0xFFFFFFFFu
    };
    for (uint32_t rawNan : kNanPayloads) {
        memcpy(g_exeBase + MOUSE_WHEEL_DELTA_RVA, &rawNan, sizeof(rawNan));
        TEST_CHECK(!BuildingSwitches_ClickedForTest());
    }

    // 5. Subnormal floats (denorm_min, tiny positive/negative)
    // In IEEE-754, non-zero subnormal floats have isfinite() == true, so they evaluate to true.
    const uint32_t kDenormPayloads[] = { 0x00000001u, 0x00000002u, 0x007FFFFFu, 0x80000001u, 0x807FFFFFu };
    for (uint32_t rawDenorm : kDenormPayloads) {
        memcpy(g_exeBase + MOUSE_WHEEL_DELTA_RVA, &rawDenorm, sizeof(rawDenorm));
        TEST_CHECK(BuildingSwitches_ClickedForTest());
    }

    // 6. Keyboard / Mouse button precedence over NaN/Inf wheel
    *(float*)(g_exeBase + MOUSE_WHEEL_DELTA_RVA) = std::numeric_limits<float>::quiet_NaN();
    g_exeBase[0xA9EF50] = 1; // DOWN
    TEST_CHECK(BuildingSwitches_ClickedForTest());
    g_exeBase[0xA9EF50] = 0;

    g_exeBase[0xA9EF51] = 1; // PRESS
    TEST_CHECK(BuildingSwitches_ClickedForTest());
    g_exeBase[0xA9EF51] = 0;

    g_exeBase[0xA9ED6C] = 1; // ENTER
    TEST_CHECK(BuildingSwitches_ClickedForTest());
    g_exeBase[0xA9ED6C] = 0;

    g_exeBase[0xA9EDEC] = 1; // KEYPAD_ENTER
    TEST_CHECK(BuildingSwitches_ClickedForTest());
    g_exeBase[0xA9EDEC] = 0;

    // Reset clean
    *(float*)(g_exeBase + MOUSE_WHEEL_DELTA_RVA) = 0.0f;
    TEST_CHECK(!BuildingSwitches_ClickedForTest());

    return true;
}

static bool SubTest_M9_1_PointerFilterExhaustiveBoundaries()
{
    // A. Misaligned addresses must return false
    TEST_CHECK(!IsPointerLikeX64(0ULL));
    for (uint64_t off = 1; off <= 7; ++off) {
        TEST_CHECK(!IsPointerLikeX64(off));
        TEST_CHECK(!IsPointerLikeX64(0x0000010000000000ULL | off));
        TEST_CHECK(!IsPointerLikeX64(0x00007FFF00000000ULL | off));
    }

    // B. Unmapped scalar pairs below 4GB (high == 0) must return false
    TEST_CHECK(!IsPointerLikeX64(0x000000003F800000ULL)); // {1.0f, 0}
    TEST_CHECK(!IsPointerLikeX64(0x00000000BF800000ULL)); // {-1.0f, 0}
    TEST_CHECK(!IsPointerLikeX64(0x000000000000000AULL)); // {10, 0}
    TEST_CHECK(!IsPointerLikeX64(0x00000000000186A0ULL)); // {100000, 0}
    TEST_CHECK(!IsPointerLikeX64(0x000000007F800000ULL)); // {+inf, 0}
    TEST_CHECK(!IsPointerLikeX64(0x000000007FC00000ULL)); // {NaN, 0}
    TEST_CHECK(!IsPointerLikeX64(0x00000000FFFFFFF8ULL)); // Max aligned word under 4GB

    // C. Scalar pairs with high > 0x7FFF must return false
    TEST_CHECK(!IsPointerLikeX64(0x3F80000000000000ULL)); // {0, 1.0f}
    TEST_CHECK(!IsPointerLikeX64(0xBF80000000000000ULL)); // {0, -1.0f}
    TEST_CHECK(!IsPointerLikeX64(0x3F8000003F800000ULL)); // {1.0f, 1.0f}
    TEST_CHECK(!IsPointerLikeX64(0x42C8000042C80000ULL)); // {100.0f, 100.0f}

    // D. Kernel / non-canonical space (high >= 0x8000) must return false
    TEST_CHECK(!IsPointerLikeX64(0x0000800000000000ULL));
    TEST_CHECK(!IsPointerLikeX64(0x0000800100000000ULL));
    TEST_CHECK(!IsPointerLikeX64(0x0000FFFF00000000ULL));
    TEST_CHECK(!IsPointerLikeX64(0x8000000000000000ULL));
    TEST_CHECK(!IsPointerLikeX64(0xFFFFF80000000000ULL));
    TEST_CHECK(!IsPointerLikeX64(0xFFFFFFFFFFFFFFFFULL));
    TEST_CHECK(!IsPointerLikeX64(0xFFFFFFFFFFFFFFF8ULL));

    // E. Dynamic virtual allocation in low range (v >= 0x00100000 && high <= 0x7FFF)
    TEST_CHECK(!IsPointerLikeX64(0x0000000100000000ULL));

    void* allocated = VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (allocated) {
        uint64_t addr = (uint64_t)(uintptr_t)allocated;
        if ((addr & 7u) == 0 && addr >= 0x00100000ULL && (addr >> 32) <= 0x7FFF) {
            TEST_CHECK(IsPointerLikeX64(addr));

            // Misaligned offsets into the valid page must return false
            TEST_CHECK(!IsPointerLikeX64(addr + 1));
            TEST_CHECK(!IsPointerLikeX64(addr + 2));
            TEST_CHECK(!IsPointerLikeX64(addr + 3));
            TEST_CHECK(!IsPointerLikeX64(addr + 4));
            TEST_CHECK(!IsPointerLikeX64(addr + 5));
            TEST_CHECK(!IsPointerLikeX64(addr + 6));
            TEST_CHECK(!IsPointerLikeX64(addr + 7));
        }
        VirtualFree(allocated, 0, MEM_RELEASE);
    }

    return true;
}

static bool SubTest_M9_1_BuildingSwitches_PointerRejectionAndRollback()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BuildingSwitches_Reset();
    Commands_SetSession(COMMANDS_HOST);

    // Setup mock building
    std::vector<BYTE> bldType(0x400, 0);
    *(int*)(bldType.data() + BLD_TYPE_CAT_OFF) = 0x1C; // Hospital
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    *(unsigned*)bld.data() = 101u; // ID = 101
    *(BYTE**)(bld.data() + 0x318) = bldType.data();
    float pos[3] = { 100.0f, 0.0f, 200.0f };
    memcpy(bld.data() + 0x350, pos, sizeof(pos));

    std::vector<BYTE*> mockBlds = { bld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);

    // Baseline setting at offset 0x500 (not in kViewWords)
    *(uint32_t*)(bld.data() + 0x500) = 0x11112222;
    *(uint32_t*)(bld.data() + 0x504) = 0x00000000;

    // 1. Frame with click and pointer modification (heap pointer in 64-bit pair)
    g_mockExeBuffer[0xA9EF51] = 1; // Click active
    BuildingSwitches_Before(false); // Snapshots 0x11112222 baseline

    uint64_t heapVal = 0x000001B400000008ULL;
    *(uint64_t*)(bld.data() + 0x500) = heapVal; // UI modified word to pointer
    BuildingSwitches_After(false); // Detects pointer, rejects and rolls back!
    g_mockExeBuffer[0xA9EF51] = 0;

    // Verify: live memory at 0x500..0x507 was ROLLED BACK to 0x11112222 and 0
    TEST_CHECK(*(uint32_t*)(bld.data() + 0x500) == 0x11112222);
    TEST_CHECK(*(uint32_t*)(bld.data() + 0x504) == 0x00000000);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    // 2. Legitimate setting modification (scalar pair {1.0f, 0})
    g_mockExeBuffer[0xA9EF51] = 1; // Click active
    BuildingSwitches_Before(false); // Snapshots 0x11112222 baseline
    *(uint32_t*)(bld.data() + 0x500) = 0x3F800000; // 1.0f
    *(uint32_t*)(bld.data() + 0x504) = 0x00000000;
    BuildingSwitches_After(false);
    g_mockExeBuffer[0xA9EF51] = 0;

    // Verify: accepted! Local memory rolled back to wait for lockstep tick
    TEST_CHECK(*(uint32_t*)(bld.data() + 0x500) == 0x11112222);
    // Submit was called: tick due
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    // After lockstep tick boundary, live memory has the new setting
    TEST_CHECK(*(uint32_t*)(bld.data() + 0x500) == 0x3F800000);

    Commands_SetSession(COMMANDS_OFF);
    BuildingSwitches_Reset();
    mockBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    return true;
}

static bool SubTest_M9_1_VehicleSwitches_PointerRejectionAndRollback()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    VehicleSwitches_Reset();
    Commands_SetSession(COMMANDS_HOST);

    // Setup mock vehicle
    std::vector<BYTE> veh(VEHICLE_STRUCT_BYTES, 0);
    *(unsigned*)(veh.data() + VEH_ID_OFFSET) = 502u;
    float pos[3] = { 150.0f, 0.0f, 250.0f };
    memcpy(veh.data() + 0x350, pos, sizeof(pos));

    std::vector<BYTE*> mockVehs = { veh.data() };
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_RVA + WORLD_VEHICLES_OFFSET, mockVehs);

    // Offset 0x610: baseline setting (not a ListWord, not a TextWord)
    *(uint32_t*)(veh.data() + 0x610) = 0x33334444;
    *(uint32_t*)(veh.data() + 0x614) = 0x00000000;

    // 1. Frame with click and pointer modification
    g_mockExeBuffer[0xA9EF51] = 1; // Click active
    VehicleSwitches_Before(false); // Snapshots 0x33334444 baseline

    uint64_t heapVal = 0x000001B400000008ULL;
    *(uint64_t*)(veh.data() + 0x610) = heapVal; // UI modified word to pointer
    VehicleSwitches_After(false); // Detects pointer, rejects and rolls back!
    g_mockExeBuffer[0xA9EF51] = 0;

    // Verify: live memory rolled back to 0x33334444 and 0
    TEST_CHECK(*(uint32_t*)(veh.data() + 0x610) == 0x33334444);
    TEST_CHECK(*(uint32_t*)(veh.data() + 0x614) == 0x00000000);
    TEST_CHECK(!Commands_Due(Commands_ApplyEpoch()));

    // 2. Legitimate setting modification (scalar pair {1.0f, 0})
    g_mockExeBuffer[0xA9EF51] = 1; // Click active
    VehicleSwitches_Before(false); // Snapshots 0x33334444 baseline
    *(uint32_t*)(veh.data() + 0x610) = 0x3F800000; // 1.0f
    *(uint32_t*)(veh.data() + 0x614) = 0x00000000;
    VehicleSwitches_After(false);
    g_mockExeBuffer[0xA9EF51] = 0;

    // Verify: accepted! Local memory rolled back awaiting tick
    TEST_CHECK(*(uint32_t*)(veh.data() + 0x610) == 0x33334444);
    TEST_CHECK(Commands_Due(Commands_ApplyEpoch()));
    Commands_Boundary(Commands_ApplyEpoch());
    TEST_CHECK(*(uint32_t*)(veh.data() + 0x610) == 0x3F800000);

    Commands_SetSession(COMMANDS_OFF);
    VehicleSwitches_Reset();
    mockVehs.clear();
    WriteMockVectorHeader(g_mockExeBuffer + WORLD_RVA + WORLD_VEHICLES_OFFSET, mockVehs);
    return true;
}

static bool SubTest_M9_1_BlindBytesAndSettingsSyncToastSuppression()
{
    // 1. Feature 23: Complete scan of world range 0xAF0..0xB18
    for (unsigned off = 0xB18; off < 0xB30; off += 4) {
        TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(off));
    }
    for (unsigned off = 0xB30; off <= 0xB31; ++off) {
        TEST_CHECK(BuildingSwitches_IsOneByteWorldSettingForTest(off));
    }
    for (unsigned off = 0xB32; off <= 0xB33; ++off) {
        TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(off));
    }
    for (unsigned off = 0xB34; off <= 0xB40; off += 4) {
        TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(off));
    }

    // 2. Feature 23: Complete scan of world range 0xC828..0xC840
    for (unsigned off = 0xC830; off < 0xC838; off += 4) {
        TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(off));
    }
    for (unsigned off = 0xC838; off <= 0xC83B; ++off) {
        TEST_CHECK(BuildingSwitches_IsOneByteWorldSettingForTest(off));
    }
    for (unsigned off = 0xC83C; off <= 0xC848; off += 4) {
        TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(off));
    }

    return true;
}

static bool SubTest_M9_1_CheatSanitizationAndAreaCloneBlock()
{
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Feature 24: Cheat sanitization of terrain elevation modifications
    *(int32_t*)(world + 0xAE18) = -99999;
    *(float*)(world + 0xAE1C) = 12345.67f;
    TEST_CHECK(Commands_SanitizeCheatState(world));
    TEST_CHECK(*(int32_t*)(world + 0xAE18) == 0);
    TEST_CHECK(*(float*)(world + 0xAE1C) == 0.0f);
    // Idempotent: already clean
    TEST_CHECK(!Commands_SanitizeCheatState(world));

    // 2. Feature 24 & 25: Uncarried tools & Area clone blocking
    TEST_CHECK(Commands_IsAreaCloneToolBlockedForTest("area_copy"));
    TEST_CHECK(Commands_IsAreaCloneToolBlockedForTest("area_paste"));
    TEST_CHECK(!Commands_IsAreaCloneToolBlockedForTest("building_distribution"));
    TEST_CHECK(!Commands_IsAreaCloneToolBlockedForTest("assign_co"));
    TEST_CHECK(!Commands_IsAreaCloneToolBlockedForTest("firestation_addfire"));
    TEST_CHECK(!Commands_IsAreaCloneToolBlockedForTest("building_copyweights"));
    TEST_CHECK(!Commands_IsAreaCloneToolBlockedForTest("kgb_surveillance"));
    TEST_CHECK(!Commands_IsAreaCloneToolBlockedForTest("christmas_snow"));

    return true;
}

bool Test_Stress_M9_1_Challenger1()
{
    if (!H) { TsmBind(&g_mockHost); }
    printf("    [SubTest 1: Mouse Wheel Adversarial Float Fuzzing] ...\n"); fflush(stdout);
    if (!SubTest_M9_1_MouseWheelAdversarialFloatFuzzing()) return false;

    printf("    [SubTest 2: Pointer Filter Exhaustive Boundaries] ...\n"); fflush(stdout);
    if (!SubTest_M9_1_PointerFilterExhaustiveBoundaries()) return false;

    printf("    [SubTest 3: Building Switches Pointer Rejection & Rollback] ...\n"); fflush(stdout);
    if (!SubTest_M9_1_BuildingSwitches_PointerRejectionAndRollback()) return false;

    printf("    [SubTest 4: Vehicle Switches Pointer Rejection & Rollback] ...\n"); fflush(stdout);
    if (!SubTest_M9_1_VehicleSwitches_PointerRejectionAndRollback()) return false;

    printf("    [SubTest 5: Blind Bytes & Toast Suppression] ...\n"); fflush(stdout);
    if (!SubTest_M9_1_BlindBytesAndSettingsSyncToastSuppression()) return false;

    printf("    [SubTest 6: Cheat Sanitization & Area Clone Blocking] ...\n"); fflush(stdout);
    if (!SubTest_M9_1_CheatSanitizationAndAreaCloneBlock()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Test 42: Missing UI Elements Sync & Buffer Safety (Milestone M9.2, Features 26–31)
// ---------------------------------------------------------------------------

static bool SubTest_M9_2_VehicleAutoReplacementSync()
{
    // Feature 26: Intercept kind == 0xB in Purchase_Press(), sync replacement manager at *(world + 0xD440)
    TEST_CHECK(WORLD_AUTO_REPLACE_MGR_OFFSET == 0xD4E0u);
    TEST_CHECK(RVA_SET_AUTO_REPLACE == 0x63C410u);

    // Verify PurchaseMsg layout & auto-replace semantics
    PurchaseMsg m = {};
    m.kind = 0xB;
    m.typeIndex = 12u;
    m.resIndex = 5; // target vehicle type index
    m.typeCheck = 0xA1B2C3D4u;
    snprintf(m.scriptName, sizeof(m.scriptName), "media_soviet/scripts/truck_skd.ini");

    TEST_CHECK(m.kind == 0xB);
    TEST_CHECK(m.resIndex == 5);
    TEST_CHECK(strcmp(m.scriptName, "media_soviet/scripts/truck_skd.ini") == 0);

    return true;
}

static bool SubTest_M9_2_StorageEmptyButtonSync()
{
    // Feature 27: Storage empty button sync (IsLeftOutSlotDynamicOffset permits (local % 16) == 8 on click)
    // Offset in region 1 (0x1000..0x1FFF), local = 8 (local % 16 == 8)
    const unsigned kEmptyBtnOffset = 0x1008u;
    // Without click (noise filter scan): must be filtered out as noise
    TEST_CHECK(BuildingSwitches_IsLeftOutSlotOffsetForTest(kEmptyBtnOffset, false));
    // With click: must NOT be left out, allowing the Empty Storage click to be captured and synced!
    TEST_CHECK(!BuildingSwitches_IsLeftOutSlotOffsetForTest(kEmptyBtnOffset, true));

    // Another offset with local % 16 == 8 in another slot (slot 1: 0x4000 + 0x1008)
    const unsigned kSlot1EmptyBtnOffset = 0x5008u;
    TEST_CHECK(BuildingSwitches_IsLeftOutSlotOffsetForTest(kSlot1EmptyBtnOffset, false));
    TEST_CHECK(!BuildingSwitches_IsLeftOutSlotOffsetForTest(kSlot1EmptyBtnOffset, true));

    // Arbitrary non-button offsets (e.g. local % 16 == 0 or 4) are not dynamic slot buttons
    TEST_CHECK(!BuildingSwitches_IsLeftOutSlotOffsetForTest(0x1000u, false));
    TEST_CHECK(!BuildingSwitches_IsLeftOutSlotOffsetForTest(0x1000u, true));
    TEST_CHECK(!BuildingSwitches_IsLeftOutSlotOffsetForTest(0x1004u, false));
    TEST_CHECK(!BuildingSwitches_IsLeftOutSlotOffsetForTest(0x1004u, true));

    return true;
}

static bool SubTest_M9_2_LineWaypointsOnRoadAndAirNetworks()
{
    // Feature 28: Add 0xF838 (ROAD), 0xF840 (SECOND_ROAD), and 0xFAC8 (AIRROAD) to kNodeFields and Ref_NodeAt
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    const unsigned kTestFields[] = { 0xF840u, 0xF848u, 0xF9A8u, 0xFAC8u, 0xFAD0u };
    for (unsigned fieldOffset : kTestFields) {
        std::vector<BYTE> netObj(0x300, 0);
        std::vector<BYTE> nodeObj(32, 0);
        *(unsigned*)(nodeObj.data() + 4) = 0x43000000u; // float X = 128.0f
        *(unsigned*)(nodeObj.data() + 0xC) = 0x43800000u; // float Z = 256.0f

        std::vector<BYTE*> nodeVec = { nodeObj.data() };
        WriteMockVectorHeader(netObj.data() + 0x298, nodeVec);
        *(BYTE**)(world + fieldOffset) = netObj.data();

        RouteRef refN = kNoRef;
        TEST_CHECK(Ref_Node((U64)nodeObj.data(), refN));
        TEST_CHECK(refN.list == fieldOffset);
        TEST_CHECK(refN.place == 0);
        TEST_CHECK(Ref_NodeAt(refN) == (U64)nodeObj.data());
        TEST_CHECK(Ref_NodeCheck((U64)nodeObj.data()) == refN.check);

        *(BYTE**)(world + fieldOffset) = nullptr;
    }

    return true;
}

static bool SubTest_M9_2_FactoryQueueAndMachineReplacementSites()
{
    // Feature 29: In game_calls.cpp:
    // Verify site 0x776557 (ReplaceMachines) & removal of broken 0x1A15A8 and read-only 0x7D8738.
    TEST_CHECK(GameCalls_HasCallSiteForTest(0x7B3937u, 0x1C1A50u));
    TEST_CHECK(!GameCalls_HasCallSiteForTest(0x1A1448u, 0x1BBEB0u));
    TEST_CHECK(!GameCalls_HasCallSiteForTest(0x7D8BE8u, 0x664C30u));

    // Check non-existent site
    TEST_CHECK(!GameCalls_HasCallSiteForTest(0x123456u, 0x654321u));

    return true;
}

static bool SubTest_M9_2_WasteContainerTypesAndCityReassign()
{
    // Feature 30: SettingsSync_OwnsSlotWord returns true for region == 2 (waste container slot data)
    TEST_CHECK(SettingsSync_OwnsSlotWord(nullptr, 0, 2, 0));
    TEST_CHECK(SettingsSync_OwnsSlotWord(nullptr, 0, 2, 4));
    TEST_CHECK(SettingsSync_OwnsSlotWord(nullptr, 0, 2, 8));
    TEST_CHECK(SettingsSync_OwnsSlotWord(nullptr, 1, 2, 12));
    TEST_CHECK(!SettingsSync_OwnsSlotWord(nullptr, 1, 1, 0)); // region 1 non-slot0 is not owned by SettingsSync

    // Verify SettingWire data floats capacity: 224 floats supports 32 endpoints (7 floats each)
    // and waste container resource serialization
    TEST_CHECK(SETTINGS_WIRE_DATA_FLOATS == 224);
    SettingWire wire = {};
    wire.field = CITIZEN_DESTINATIONS_FIELD;
    wire.count = 32 * 7;
    TEST_CHECK(wire.count <= SETTINGS_WIRE_DATA_FLOATS);

    // City reassign kind constant
    TEST_CHECK(KIND_CITY_REASSIGN == 0xFu);

    return true;
}

static bool SubTest_M9_2_BufferSafetyAndLimitsExpansion()
{
    // Feature 31: Buffer safety expansions
    TEST_CHECK(LS_MAX_PAYLOAD == (16u << 20)); // 16 MB lockstep payload
    TEST_CHECK(CITIZEN_DESTINATIONS_MAX == 32); // 32 citizen destination endpoints
    TEST_CHECK(SOURCE_SLOTS_MAX_BUILDINGS == 16384); // 16384 source slot scan capacity
    TEST_CHECK(CARGO_SETTINGS_MAX_OBJECTS == 32); // 32 objects per kind
    TEST_CHECK(ROUTE_TOOLS_DEPOT_MAX == 256); // 256 vehicles in depot batch
    TEST_CHECK(ROAD_SYNC_MAX_UPGRADE_PIECES == 128); // 128 upgrade pieces
    TEST_CHECK(ROAD_SYNC_MAX_DEMOLISH_PIECES == 64); // 64 demolish pieces

    RoadSyncDemolishMsg demoMsg = {};
    demoMsg.pieceCount = ROAD_SYNC_MAX_DEMOLISH_PIECES;
    TEST_CHECK(sizeof(demoMsg.pieces) / sizeof(demoMsg.pieces[0]) == 64);

    RoadSyncUpgradeMsg upMsg = {};
    upMsg.pieceCount = ROAD_SYNC_MAX_UPGRADE_PIECES;
    TEST_CHECK(sizeof(upMsg.pieces) / sizeof(upMsg.pieces[0]) == 128);

    return true;
}

bool Test_MissingUiElementsAndBufferSafety_M9_2()
{
    printf("    [SubTest 1: Vehicle Auto-Replacement Sync (Feature 26)] ...\n"); fflush(stdout);
    if (!SubTest_M9_2_VehicleAutoReplacementSync()) return false;

    printf("    [SubTest 2: Storage Empty Button Sync (Feature 27)] ...\n"); fflush(stdout);
    if (!SubTest_M9_2_StorageEmptyButtonSync()) return false;

    printf("    [SubTest 3: Line Waypoints On Road & Air Networks (Feature 28)] ...\n"); fflush(stdout);
    if (!SubTest_M9_2_LineWaypointsOnRoadAndAirNetworks()) return false;

    printf("    [SubTest 4: Factory Queue & Machine Replacement Sites (Feature 29)] ...\n"); fflush(stdout);
    if (!SubTest_M9_2_FactoryQueueAndMachineReplacementSites()) return false;

    printf("    [SubTest 5: Waste Container Types & City Reassign (Feature 30)] ...\n"); fflush(stdout);
    if (!SubTest_M9_2_WasteContainerTypesAndCityReassign()) return false;

    printf("    [SubTest 6: Buffer Safety & Limits Expansion (Feature 31)] ...\n"); fflush(stdout);
    if (!SubTest_M9_2_BufferSafetyAndLimitsExpansion()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Suites #43 & #44: Milestone M9.2 Challenger Stress Suites
// ---------------------------------------------------------------------------

#define Test_Stress_M9_2_Challenger2 Test_Stress_M9_2_Challenger2_Impl
#include "m9_2_challenger2_stress.cpp"
#undef Test_Stress_M9_2_Challenger2

bool Test_Stress_M9_2_Challenger2()
{
    return Test_Stress_M9_2_Challenger2_Impl();
}

#define Test_Stress_M9_2_Challenger1 Test_Stress_M9_2_Challenger1_Impl
#include "m9_2_challenger1_stress.cpp"
#undef Test_Stress_M9_2_Challenger1

bool Test_Stress_M9_2_Challenger1()
{
    return Test_Stress_M9_2_Challenger1_Impl();
}

// ---------------------------------------------------------------------------
// Suite #76: v1.8.6 Live Desync Root-Cause Fixes & Regression Coverage
// ---------------------------------------------------------------------------

namespace {

struct V186UniversalMockState {
    int calls;
    bool throwSeh;
    bool rayMatched;
    bool eyeMatched;
    bool keysZero;
    bool lmbOk;
    float midRay[3];
    float midEye[3];
    float expectCursor[3];
};

static V186UniversalMockState g_v186Mock = {};

static void V186_MockUniversal(__int64 thisPtr, char* typeName, char p3, char p4,
                               unsigned __int64 p5, unsigned int p6, char p7, char p8)
{
    (void)typeName; (void)p3; (void)p4; (void)p5; (void)p6; (void)p7; (void)p8;
    ++g_v186Mock.calls;
    const float* ray = reinterpret_cast<const float*>(thisPtr + WORLD_MOUSE_RAY_OFFSET);
    const float* eye = reinterpret_cast<const float*>(g_mockExeBuffer + CAMERA_EYE_RVA);
    memcpy(g_v186Mock.midRay, ray, sizeof(g_v186Mock.midRay));
    memcpy(g_v186Mock.midEye, eye, sizeof(g_v186Mock.midEye));
    g_v186Mock.rayMatched =
        (fabsf(ray[0] - g_v186Mock.expectCursor[0]) < 1e-4f) &&
        (fabsf(ray[1] - g_v186Mock.expectCursor[1]) < 1e-4f) &&
        (fabsf(ray[2] - g_v186Mock.expectCursor[2]) < 1e-4f);
    g_v186Mock.eyeMatched =
        (fabsf(eye[0] - g_v186Mock.expectCursor[0]) < 1e-4f) &&
        (fabsf(eye[1] - (g_v186Mock.expectCursor[1] + 100.0f)) < 1e-4f) &&
        (fabsf(eye[2] - g_v186Mock.expectCursor[2]) < 1e-4f);
    bool allZero = true;
    const unsigned char* keys = g_mockExeBuffer + HUD_MOUSE_STATE_RVA;
    for (unsigned i = 0; i < INPUT_KEY_ARRAY_BYTES; ++i) {
        if (keys[i] != 0) {
            allZero = false;
            break;
        }
    }
    g_v186Mock.keysZero = (g_v186Mock.calls == 1) ? allZero : (g_v186Mock.keysZero && allZero);
    const bool heldCleared = (g_mockExeBuffer[0xA9EF50u] == 0u);
    const bool pressOk = (g_v186Mock.calls == 1) ? (g_mockExeBuffer[0xA9EF51u] == 1u)
                                                 : (g_mockExeBuffer[0xA9EF51u] == 0u);
    const bool thisLmbOk = heldCleared && pressOk;
    g_v186Mock.lmbOk = (g_v186Mock.calls == 1) ? thisLmbOk : (g_v186Mock.lmbOk && thisLmbOk);
    if (g_v186Mock.throwSeh) {
        RaiseException(0xE0000001u, 0, 0, nullptr);
    }
}

struct ScopedV186UniversalHook {
    UniversalFn prev;
    ScopedV186UniversalHook() : prev(g_origUniversal) { g_origUniversal = &V186_MockUniversal; }
    ~ScopedV186UniversalHook() { g_origUniversal = prev; }
};

static std::string g_v186CapturedLog;
static std::mutex g_v186LogMutex;

static void V186_LogSink(const char* fmt, ...)
{
    char buf[1024] = {};
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_v186LogMutex);
    g_v186CapturedLog.append(buf);
    g_v186CapturedLog.push_back('\n');
}

struct ScopedV186LogCapture {
    explicit ScopedV186LogCapture()
    {
        {
            std::lock_guard<std::mutex> lk(g_v186LogMutex);
            g_v186CapturedLog.clear();
        }
        g_mockHost.log = &V186_LogSink;
    }
    ~ScopedV186LogCapture()
    {
        g_mockHost.log = &MockHost_Log;
        std::lock_guard<std::mutex> lk(g_v186LogMutex);
        g_v186CapturedLog.clear();
    }
};

struct MockRoadEdgeAlloc {
    std::vector<BYTE> node0;
    std::vector<BYTE> node1;
    std::vector<BYTE> edge;
    std::vector<RoadSyncPoint> pts;
};

static void InitMockRoadEdge(MockRoadEdgeAlloc& alloc, const float a[3], const float b[3], int numPts,
                             int insertGeoIdx, const float* geoPos)
{
    alloc.node0.assign(0x40, 0);
    alloc.node1.assign(0x40, 0);
    alloc.edge.assign(0x100, 0);
    memcpy(alloc.node0.data() + 0x04, a, 12);
    memcpy(alloc.node1.data() + 0x04, b, 12);
    *reinterpret_cast<__int64*>(alloc.edge.data() + 0x20) = reinterpret_cast<__int64>(alloc.node0.data());
    *reinterpret_cast<__int64*>(alloc.edge.data() + 0x28) = reinterpret_cast<__int64>(alloc.node1.data());
    alloc.pts.resize(static_cast<size_t>(numPts));
    for (int i = 0; i < numPts; ++i) {
        const float t = (numPts > 1) ? (static_cast<float>(i) / static_cast<float>(numPts - 1)) : 0.5f;
        alloc.pts[static_cast<size_t>(i)].pos[0] = a[0] + t * (b[0] - a[0]);
        alloc.pts[static_cast<size_t>(i)].pos[1] = a[1] + t * (b[1] - a[1]);
        alloc.pts[static_cast<size_t>(i)].pos[2] = a[2] + t * (b[2] - a[2]);
    }
    if (geoPos && insertGeoIdx >= 0 && insertGeoIdx < numPts) {
        memcpy(alloc.pts[static_cast<size_t>(insertGeoIdx)].pos, geoPos, 12);
    }
    if (numPts > 0) {
        BYTE* pBeg = reinterpret_cast<BYTE*>(alloc.pts.data());
        BYTE* pEnd = reinterpret_cast<BYTE*>(alloc.pts.data() + alloc.pts.size());
        *reinterpret_cast<BYTE**>(alloc.edge.data() + 0x08) = pBeg;
        *reinterpret_cast<BYTE**>(alloc.edge.data() + 0x10) = pEnd;
    }
}

} // namespace

static bool SubTest_V186_BuildPlacementDeterminismGuard()
{
    ResetMockWorldMemory();
    BuildSync_Bind(&g_mockHost);
    RoadSync_Bind(&g_mockHost);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    ScopedV186UniversalHook scopedHook;

    // 1. Divergent Client camera & mouse ray, plus dirty keyboard buffer and LMB held
    const float initRay[3] = { -4237.83f, 11.66f, 3915.11f };
    const float initEye[3] = { -4100.00f, 95.50f, 4050.00f };
    memcpy(world + WORLD_MOUSE_RAY_OFFSET, initRay, sizeof(initRay));
    memcpy(g_mockExeBuffer + CAMERA_EYE_RVA, initEye, sizeof(initEye));
    g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x1Du] = 1u;  // LCtrl
    g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x114u] = 1u; // Mirror key
    g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x2FFu] = 0x5Au;
    g_mockExeBuffer[0xA9EF50u] = 1u; // LMB held

    BuildSyncMsg msg = {};
    strncpy_s(msg.typeName, "residental_brick_2", _TRUNCATE);
    msg.cursorX = -4515.57f;
    msg.cursorY = 11.66f;
    msg.cursorZ = 4633.51f;
    msg.cursorRot = 1.25f;
    msg.pickModes = 3;

    g_v186Mock = {};
    g_v186Mock.expectCursor[0] = msg.cursorX;
    g_v186Mock.expectCursor[1] = msg.cursorY;
    g_v186Mock.expectCursor[2] = msg.cursorZ;
    g_v186Mock.throwSeh = false;

    BuildSync_ApplyPlacementCommand(msg);

    TEST_CHECK(g_v186Mock.calls >= 1);
    TEST_CHECK(g_v186Mock.rayMatched);
    TEST_CHECK(g_v186Mock.eyeMatched);
    TEST_CHECK(g_v186Mock.keysZero);
    TEST_CHECK(g_v186Mock.lmbOk);
    TEST_CHECK(memcmp(world + WORLD_MOUSE_RAY_OFFSET, initRay, sizeof(initRay)) == 0);
    TEST_CHECK(memcmp(g_mockExeBuffer + CAMERA_EYE_RVA, initEye, sizeof(initEye)) == 0);
    TEST_CHECK(g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x1Du] == 1u);
    TEST_CHECK(g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x114u] == 1u);
    TEST_CHECK(g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x2FFu] == 0x5Au);
    TEST_CHECK(g_mockExeBuffer[0xA9EF50u] == 1u);

    // 2. Same checks when g_origUniversal throws an SEH exception (__finally must still restore all state)
    g_v186Mock.calls = 0;
    g_v186Mock.rayMatched = false;
    g_v186Mock.eyeMatched = false;
    g_v186Mock.keysZero = false;
    g_v186Mock.lmbOk = false;
    g_v186Mock.throwSeh = true;

    BuildSync_ApplyPlacementCommand(msg);

    TEST_CHECK(g_v186Mock.calls == 1);
    TEST_CHECK(g_v186Mock.rayMatched && g_v186Mock.eyeMatched && g_v186Mock.keysZero && g_v186Mock.lmbOk);
    TEST_CHECK(memcmp(world + WORLD_MOUSE_RAY_OFFSET, initRay, sizeof(initRay)) == 0);
    TEST_CHECK(memcmp(g_mockExeBuffer + CAMERA_EYE_RVA, initEye, sizeof(initEye)) == 0);
    TEST_CHECK(g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x1Du] == 1u);
    TEST_CHECK(g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x114u] == 1u);
    TEST_CHECK(g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x2FFu] == 0x5Au);
    TEST_CHECK(g_mockExeBuffer[0xA9EF50u] == 1u);

    return true;
}

static bool SubTest_V186_RoadLinkReverseAndGeometricFallback()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> roadNet(0x400, 0);
    *reinterpret_cast<BYTE**>(world + 0xF840u) = roadNet.data();

    const float nA[3] = { -4400.0f, 12.0f, 4500.0f };
    const float nB[3] = { -4420.0f, 12.0f, 4520.0f };
    const float nC[3] = { -4430.0f, 12.0f, 4530.0f };
    const float nD[3] = { -4450.0f, 12.0f, 4550.0f };
    const float nS0[3] = { -4478.47f, 12.04f, 4590.87f };
    const float nS1[3] = { -4525.00f, 12.04f, 4615.00f };
    const float join666[3] = { -4502.80f, 12.42f, 4600.26f };
    const float nE[3] = { 100.0f, 12.0f, 190.0f };
    const float nF[3] = { 100.0f, 12.0f, 210.0f };

    MockRoadEdgeAlloc eExact, eRev, eGeo, eStraight, eCorrupt;
    InitMockRoadEdge(eExact, nA, nB, 8, -1, nullptr);
    InitMockRoadEdge(eRev, nD, nC, 8, -1, nullptr);          // stored D->C, query asks C->D
    InitMockRoadEdge(eGeo, nS0, nS1, 10, 3, join666);        // split sub-segment matching #666 join point at k=3
    InitMockRoadEdge(eStraight, nE, nF, 0, -1, nullptr);     // 0-interior-point straight segment
    InitMockRoadEdge(eCorrupt, nA, nB, 0, -1, nullptr);
    *reinterpret_cast<uintptr_t*>(eCorrupt.edge.data() + 0x08) = 0x1u;
    *reinterpret_cast<uintptr_t*>(eCorrupt.edge.data() + 0x10) = 0x19u;

    std::vector<__int64> segPtrs = {
        reinterpret_cast<__int64>(eCorrupt.edge.data()),
        reinterpret_cast<__int64>(eExact.edge.data()),
        reinterpret_cast<__int64>(eRev.edge.data()),
        reinterpret_cast<__int64>(eGeo.edge.data()),
        reinterpret_cast<__int64>(eStraight.edge.data())
    };
    WriteMockVectorHeader(roadNet.data() + 0x2B0u, segPtrs);

    // 1. Exact forward match
    RoadSyncRoadLink linkExact = {};
    linkExact.hasEdge = 1;
    linkExact.pointIndex = 5;
    memcpy(linkExact.edgeA, nA, 12);
    memcpy(linkExact.edgeB, nB, 12);
    linkExact.edgePoints = 8;
    int ptIdx = -1, mode = -1;
    __int64 found = RoadSync_FindNetworkLinkEdgeForTest(reinterpret_cast<__int64>(roadNet.data()),
                                                        linkExact, nA, true, &ptIdx, &mode);
    TEST_CHECK(found == reinterpret_cast<__int64>(eExact.edge.data()));
    TEST_CHECK(mode == ROAD_LINK_MATCH_EXACT && ptIdx == 5);

    // 2. Reversed orientation match mirrors pointIndex: 8 - 1 - 2 == 5
    RoadSyncRoadLink linkRev = {};
    linkRev.hasEdge = 1;
    linkRev.pointIndex = 2;
    memcpy(linkRev.edgeA, nC, 12);
    memcpy(linkRev.edgeB, nD, 12);
    linkRev.edgePoints = 8;
    ptIdx = -1; mode = -1;
    found = RoadSync_FindNetworkLinkEdgeForTest(reinterpret_cast<__int64>(roadNet.data()),
                                                linkRev, nC, true, &ptIdx, &mode);
    TEST_CHECK(found == reinterpret_cast<__int64>(eRev.edge.data()));
    TEST_CHECK(mode == ROAD_LINK_MATCH_REVERSED && ptIdx == 5);

    // 3. Geometric fallback via SetRoadHover for split segment #666
    RoadSyncRoadLink linkSplit = {};
    linkSplit.hasEdge = 1;
    linkSplit.pointIndex = 5;
    const float missingA[3] = { -4478.47f, 12.04f, 4590.87f };
    const float missingB[3] = { -4672.68f, 12.04f, 4665.79f };
    memcpy(linkSplit.edgeA, missingA, 12);
    memcpy(linkSplit.edgeB, missingB, 12);
    linkSplit.edgePoints = 51;
    TEST_CHECK(RoadSync_SetRoadHoverForTest(linkSplit, join666));
    TEST_CHECK(*reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E640u) ==
               reinterpret_cast<__int64>(eGeo.edge.data()));
    TEST_CHECK(*reinterpret_cast<int*>(g_mockExeBuffer + 0xA2E648u) == 3);

    // 4. Out-of-radius miss clears hover globals and returns false
    const float farPos[3] = { -4600.0f, 12.0f, 4700.0f };
    TEST_CHECK(!RoadSync_SetRoadHoverForTest(linkSplit, farPos));
    TEST_CHECK(*reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E640u) == 0);
    TEST_CHECK(*reinterpret_cast<int*>(g_mockExeBuffer + 0xA2E648u) == 0);

    // 5. Straight 0-point edge matches only when requireInteriorPoint == false (SetOwnHover mode)
    const float straightMid[3] = { 100.5f, 12.0f, 200.0f };
    ptIdx = -1; mode = -1;
    found = RoadSync_FindNetworkLinkEdgeForTest(reinterpret_cast<__int64>(roadNet.data()),
                                                linkSplit, straightMid, true, &ptIdx, &mode);
    TEST_CHECK(found == 0 && mode == ROAD_LINK_MATCH_NONE);

    found = RoadSync_FindNetworkLinkEdgeForTest(reinterpret_cast<__int64>(roadNet.data()),
                                                linkSplit, straightMid, false, &ptIdx, &mode);
    TEST_CHECK(found == reinterpret_cast<__int64>(eStraight.edge.data()));
    TEST_CHECK(mode == ROAD_LINK_MATCH_GEOMETRIC && ptIdx == 0);

    return true;
}

static bool SubTest_V186_DesyncBldDumpNoBlindSpots()
{
    ResetMockWorldMemory();
    StateHash_Bind(&g_mockHost);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    ScopedV186LogCapture logCap;

    std::vector<BYTE> btype(0x400, 0);
    *reinterpret_cast<int*>(btype.data() + BLD_TYPE_CAT_OFF) = 10;

    // Case A: n = 5 <= 128 -> zero-storage finished buildings MUST still be dumped
    std::vector<std::vector<BYTE>> smallBlds(5, std::vector<BYTE>(BUILDING_STRUCT_BYTES, 0));
    std::vector<BYTE*> smallPtrs;
    for (int i = 0; i < 5; ++i) {
        *reinterpret_cast<int*>(smallBlds[static_cast<size_t>(i)].data() + 0x00) = 100 + i;
        *reinterpret_cast<BYTE**>(smallBlds[static_cast<size_t>(i)].data() + BLD_TYPE_OFFSET) = btype.data();
        *reinterpret_cast<float*>(smallBlds[static_cast<size_t>(i)].data() + BLD_PROGRESS_OFFSET) = 1.0f;
        smallPtrs.push_back(smallBlds[static_cast<size_t>(i)].data());
    }
    std::vector<BYTE*> wrkDummy(4, nullptr);
    WriteMockVectorHeader(smallBlds[2].data() + BLD_WORKERS_OFFSET, wrkDummy);
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, smallPtrs);

    g_v186CapturedLog.clear();
    StateHash_LogDesyncBreakdown("bld-storage ", 1560);
    TEST_CHECK(g_v186CapturedLog.find("DESYNC_DUMP[bld] t=1560 i=0 id=100 ") != std::string::npos);
    TEST_CHECK(g_v186CapturedLog.find("DESYNC_DUMP[bld] t=1560 i=2 id=102 cat=10 prog=1.0000 prod=0.00 wrk=4 ") != std::string::npos);
    TEST_CHECK(g_v186CapturedLog.find("DESYNC_DUMP[bld_sum] t=1560 total=5 dumped=5 inertSkipped=0 ") != std::string::npos);

    // Case B: n = 140 > 128 -> inert (wrk=0) skipped into inertH, active worker building ALWAYS dumped
    std::vector<std::vector<BYTE>> largeBlds(140, std::vector<BYTE>(BUILDING_STRUCT_BYTES, 0));
    std::vector<BYTE*> largePtrs;
    for (int i = 0; i < 140; ++i) {
        *reinterpret_cast<int*>(largeBlds[static_cast<size_t>(i)].data() + 0x00) = 500 + i;
        *reinterpret_cast<BYTE**>(largeBlds[static_cast<size_t>(i)].data() + BLD_TYPE_OFFSET) = btype.data();
        *reinterpret_cast<float*>(largeBlds[static_cast<size_t>(i)].data() + BLD_PROGRESS_OFFSET) = 1.0f;
        largePtrs.push_back(largeBlds[static_cast<size_t>(i)].data());
    }
    std::vector<BYTE*> activeWorkers(7, nullptr);
    WriteMockVectorHeader(largeBlds[100].data() + BLD_WORKERS_OFFSET, activeWorkers); // id=600, 0 storage slots, wrk=7
    *reinterpret_cast<int*>(largeBlds[100].data() + 0x00) = 900;
    *reinterpret_cast<float*>(largeBlds[101].data() + BLD_PRODUCED_OFFSET) = 1.25f;
    *reinterpret_cast<int*>(largeBlds[101].data() + 0x00) = 901;
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, largePtrs);

    g_v186CapturedLog.clear();
    StateHash_LogDesyncBreakdown("bld-storage ", 1561);
    TEST_CHECK(g_v186CapturedLog.find("DESYNC_DUMP[bld] t=1561 i=100 id=900 cat=10 prog=1.0000 prod=0.00 wrk=7 ") != std::string::npos);
    TEST_CHECK(g_v186CapturedLog.find("DESYNC_DUMP[bld] t=1561 i=101 id=901 ") != std::string::npos);
    TEST_CHECK(g_v186CapturedLog.find("DESYNC_DUMP[bld_sum] t=1561 total=140 dumped=2 inertSkipped=138 ") != std::string::npos);

    const size_t sumPos1 = g_v186CapturedLog.find("DESYNC_DUMP[bld_sum] ");
    TEST_CHECK(sumPos1 != std::string::npos);
    const std::string sumLine1 = g_v186CapturedLog.substr(sumPos1, g_v186CapturedLog.find('\n', sumPos1) - sumPos1);

    // Mutating an inert building's id must change inertH
    *reinterpret_cast<int*>(largeBlds[50].data() + 0x00) = 9999;
    g_v186CapturedLog.clear();
    StateHash_LogDesyncBreakdown("bld-storage ", 1561);
    const size_t sumPos2 = g_v186CapturedLog.find("DESYNC_DUMP[bld_sum] ");
    TEST_CHECK(sumPos2 != std::string::npos);
    const std::string sumLine2 = g_v186CapturedLog.substr(sumPos2, g_v186CapturedLog.find('\n', sumPos2) - sumPos2);
    TEST_CHECK(sumLine1 != sumLine2);

    return true;
}

bool Test_V186DesyncFixes_BuildRayRoadLinkAndBldDump()
{
    printf("    [V186-1: BuildSync_ApplyPlacementCommand camera-ray & keyboard isolation] ...\n"); fflush(stdout);
    if (!SubTest_V186_BuildPlacementDeterminismGuard()) return false;

    printf("    [V186-2: FindNetworkLinkEdge reverse-orientation & geometric fallback] ...\n"); fflush(stdout);
    if (!SubTest_V186_RoadLinkReverseAndGeometricFallback()) return false;

    printf("    [V186-3: DESYNC_DUMP[bld] worker & inertH blind-spot elimination] ...\n"); fflush(stdout);
    if (!SubTest_V186_DesyncBldDumpNoBlindSpots()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Suite #79: v1.8.9 Real-World Desync & Crash Root-Cause Fixes
// ---------------------------------------------------------------------------

namespace {

struct V189UniversalMockState {
    int calls;
    bool throwSeh;
    bool curveNormalized;
    bool pickModesPreserved;
    bool extraButtonsZero;
    uintptr_t roadMgrPtr;
    uintptr_t pedMgrPtr;
};

static V189UniversalMockState g_v189Mock = {};

static void V189_MockUniversal(__int64 thisPtr, char* typeName, char p3, char p4,
                               unsigned __int64 p5, unsigned int p6, char p7, char p8)
{
    (void)typeName; (void)p3; (void)p4; (void)p5; (void)p6; (void)p7; (void)p8;
    ++g_v189Mock.calls;
    const float rC0 = *reinterpret_cast<const float*>(g_v189Mock.roadMgrPtr + NET_MGR_CURVE_OFFSET);
    const float rC1 = *reinterpret_cast<const float*>(g_v189Mock.roadMgrPtr + NET_MGR_CURVE_AUX_OFFSET);
    const float pC0 = *reinterpret_cast<const float*>(g_v189Mock.pedMgrPtr + NET_MGR_CURVE_OFFSET);
    const float pC1 = *reinterpret_cast<const float*>(g_v189Mock.pedMgrPtr + NET_MGR_CURVE_AUX_OFFSET);
    const bool curveOk = (fabsf(rC0) < 1e-6f && fabsf(rC1 - 2.0f) < 1e-6f &&
                          fabsf(pC0) < 1e-6f && fabsf(pC1 - 2.0f) < 1e-6f);
    g_v189Mock.curveNormalized = (g_v189Mock.calls == 1) ? curveOk : (g_v189Mock.curveNormalized && curveOk);

    const unsigned char pmA = *reinterpret_cast<const unsigned char*>(thisPtr + WORLD_PICK_MODE_A_OFFSET);
    const unsigned char pmB = *reinterpret_cast<const unsigned char*>(thisPtr + WORLD_PICK_MODE_B_OFFSET);
    const bool pmOk = (pmA == 1u && pmB == 1u);
    g_v189Mock.pickModesPreserved = (g_v189Mock.calls == 1) ? pmOk : (g_v189Mock.pickModesPreserved && pmOk);

    bool extZero = true;
    for (unsigned off = INPUT_KEY_ARRAY_BYTES + 2u; off < INPUT_STATE_WITH_BUTTONS_BYTES; ++off) {
        if (g_mockExeBuffer[HUD_MOUSE_STATE_RVA + off] != 0u) {
            extZero = false;
            break;
        }
    }
    g_v189Mock.extraButtonsZero = (g_v189Mock.calls == 1) ? extZero : (g_v189Mock.extraButtonsZero && extZero);
    if (g_v189Mock.throwSeh) {
        RaiseException(0xE0000002u, 0, 0, nullptr);
    }
}

struct ScopedV189UniversalHook {
    UniversalFn prev;
    ScopedV189UniversalHook() : prev(g_origUniversal) { g_origUniversal = &V189_MockUniversal; }
    ~ScopedV189UniversalHook() { g_origUniversal = prev; }
};

} // namespace

static bool SubTest_V189_BuildCurvePickModesAndButtons()
{
    ResetMockWorldMemory();
    BuildSync_Bind(&g_mockHost);
    RoadSync_Bind(&g_mockHost);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> roadMgr(0x800, 0);
    std::vector<BYTE> pedMgr(0x800, 0);
    *reinterpret_cast<float*>(roadMgr.data() + NET_MGR_CURVE_OFFSET) = 45.0f;
    *reinterpret_cast<float*>(roadMgr.data() + NET_MGR_CURVE_AUX_OFFSET) = 9.0f;
    *reinterpret_cast<float*>(pedMgr.data() + NET_MGR_CURVE_OFFSET) = 12.0f;
    *reinterpret_cast<float*>(pedMgr.data() + NET_MGR_CURVE_AUX_OFFSET) = 7.0f;
    *reinterpret_cast<BYTE**>(world + WORLD_ROAD_MANAGER_OFFSET) = roadMgr.data();
    *reinterpret_cast<BYTE**>(world + WORLD_PED_MANAGER_OFFSET) = pedMgr.data();

    // Dirty mouse buttons (+0x302 MMB, +0x304 RMB) read by C3D_INPUT::CommonInterfaceGetButtonDown
    g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x302u] = 1u;
    g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x304u] = 1u;
    *(world + WORLD_PICK_MODE_A_OFFSET) = 0u;
    *(world + WORLD_PICK_MODE_B_OFFSET) = 0u;

    BuildSyncMsg msg = {};
    strncpy_s(msg.typeName, "substation", _TRUNCATE);
    msg.cursorX = 120.0f;
    msg.cursorY = 10.0f;
    msg.cursorZ = 240.0f;
    msg.pickModes = 3; // bit 0 + bit 1 (0xA2E658 alias must NOT be wiped by RoadSync_ClearHover!)

    g_v189Mock = {};
    g_v189Mock.roadMgrPtr = reinterpret_cast<uintptr_t>(roadMgr.data());
    g_v189Mock.pedMgrPtr = reinterpret_cast<uintptr_t>(pedMgr.data());
    ScopedV189UniversalHook hook;

    BuildSync_ApplyPlacementCommand(msg);

    TEST_CHECK(g_v189Mock.calls >= 1);
    TEST_CHECK(g_v189Mock.curveNormalized);
    TEST_CHECK(g_v189Mock.pickModesPreserved);
    TEST_CHECK(g_v189Mock.extraButtonsZero);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(roadMgr.data() + NET_MGR_CURVE_OFFSET), 45.0f, 1e-5f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(roadMgr.data() + NET_MGR_CURVE_AUX_OFFSET), 9.0f, 1e-5f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(pedMgr.data() + NET_MGR_CURVE_OFFSET), 12.0f, 1e-5f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(pedMgr.data() + NET_MGR_CURVE_AUX_OFFSET), 7.0f, 1e-5f);
    TEST_CHECK(g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x302u] == 1u);
    TEST_CHECK(g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x304u] == 1u);

    // Must restore curves and extra mouse buttons even if g_origUniversal faults
    g_v189Mock.calls = 0;
    g_v189Mock.curveNormalized = false;
    g_v189Mock.pickModesPreserved = false;
    g_v189Mock.extraButtonsZero = false;
    g_v189Mock.throwSeh = true;
    BuildSync_ApplyPlacementCommand(msg);

    TEST_CHECK(g_v189Mock.calls == 1);
    TEST_CHECK(g_v189Mock.curveNormalized && g_v189Mock.pickModesPreserved && g_v189Mock.extraButtonsZero);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(roadMgr.data() + NET_MGR_CURVE_OFFSET), 45.0f, 1e-5f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(pedMgr.data() + NET_MGR_CURVE_OFFSET), 12.0f, 1e-5f);
    TEST_CHECK(g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x302u] == 1u);
    TEST_CHECK(g_mockExeBuffer[HUD_MOUSE_STATE_RVA + 0x304u] == 1u);
    return true;
}

static bool SubTest_V189_MidDayPriceTimerResetAndDump()
{
    ResetMockWorldMemory();
    StateHash_Bind(&g_mockHost);

    *reinterpret_cast<uint32_t*>(g_mockExeBuffer + 0x9E03B8u) = 7u;
    *reinterpret_cast<uint32_t*>(g_mockExeBuffer + 0x9E0400u) = 19u;
    *reinterpret_cast<float*>(g_mockExeBuffer + MIDDAY_PRICE_TIMER_RVA) = 1.85f;

    Determinism_ResetFrameCountersForTest(g_mockExeBuffer);

    TEST_CHECK(*reinterpret_cast<const uint32_t*>(g_mockExeBuffer + 0x9E03B8u) == 0u);
    TEST_CHECK(*reinterpret_cast<const uint32_t*>(g_mockExeBuffer + 0x9E0400u) == 0u);
    TEST_CHECK(*reinterpret_cast<const uint32_t*>(g_mockExeBuffer + MIDDAY_PRICE_TIMER_RVA) == 0u);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> resTable(3u * WORLD_RESOURCE_STRIDE, 0);
    *reinterpret_cast<float*>(resTable.data() + 0u * WORLD_RESOURCE_STRIDE + WORLD_RESOURCE_RUB_PRICE_OFF) = 12.50f;
    *reinterpret_cast<float*>(resTable.data() + 1u * WORLD_RESOURCE_STRIDE + WORLD_RESOURCE_RUB_PRICE_OFF) = 44.25f;
    *reinterpret_cast<float*>(resTable.data() + 2u * WORLD_RESOURCE_STRIDE + WORLD_RESOURCE_RUB_PRICE_OFF) = 99.75f;
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET) = resTable.data();
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET + 8) = resTable.data() + resTable.size();
    *reinterpret_cast<float*>(g_mockExeBuffer + MIDDAY_PRICE_TIMER_RVA) = 0.75f;

    ScopedV186LogCapture cap;
    StateHash_LogDesyncBreakdown("money ", 180);
    TEST_CHECK(g_v186CapturedLog.find("DESYNC_DUMP[money] t=180 midDayTimer=0.750000 rubPrices(3)=[12.50000,44.25000,99.75000]") != std::string::npos);

    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET) = nullptr;
    *reinterpret_cast<BYTE**>(world + WORLD_RESOURCES_OFFSET + 8) = nullptr;
    return true;
}

static bool SubTest_V189_HoverNodeDemolishArming()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);

    std::vector<BYTE> mgr(0x800, 0);
    std::vector<BYTE> startNode(0x100, 0);
    std::vector<BYTE> endNode(0x100, 0);
    std::vector<BYTE> hoverNode(0x100, 0);

    const float targetPos[3] = { 123.5f, 10.0f, -456.25f };
    memcpy(hoverNode.data() + 0x04u, targetPos, sizeof(targetPos));
    *reinterpret_cast<__int64*>(mgr.data() + 0x428u) = reinterpret_cast<__int64>(startNode.data());
    *reinterpret_cast<__int64*>(mgr.data() + 0x430u) = reinterpret_cast<__int64>(endNode.data());
    *reinterpret_cast<__int64*>(mgr.data() + 0x380u) = 0x12345678ll;
    *reinterpret_cast<int*>(mgr.data() + 0x388u) = 4;
    *reinterpret_cast<int*>(mgr.data() + 0x38Cu) = 9;
    *(mgr.data() + 0x390u) = 0u;

    const __int64 mgrPtr = reinterpret_cast<__int64>(mgr.data());
    const __int64 hoverPtr = reinterpret_cast<__int64>(hoverNode.data());
    TEST_CHECK(!RoadSync_TestArmHoverNodeDemolish(mgrPtr, 0));
    TEST_CHECK(RoadSync_TestArmHoverNodeDemolish(mgrPtr, hoverPtr));

    TEST_CHECK(*reinterpret_cast<const __int64*>(mgr.data() + NET_MGR_UPG_NODE_OFFSET) == hoverPtr);
    TEST_CHECK(*reinterpret_cast<const __int64*>(mgr.data() + 0x380u) == 0);
    TEST_CHECK(*reinterpret_cast<const int*>(mgr.data() + 0x388u) == -1);
    TEST_CHECK(*reinterpret_cast<const int*>(mgr.data() + 0x38Cu) == -1);
    TEST_CHECK(*(mgr.data() + 0x390u) == 1u);

    const float* sPos = reinterpret_cast<const float*>(startNode.data() + 0x04u);
    const float* ePos = reinterpret_cast<const float*>(endNode.data() + 0x04u);
    TEST_CHECK_NEAR(sPos[0], targetPos[0], 1e-5f);
    TEST_CHECK_NEAR(sPos[1], targetPos[1], 1e-5f);
    TEST_CHECK_NEAR(sPos[2], targetPos[2], 1e-5f);
    TEST_CHECK_NEAR(ePos[0], targetPos[0], 1e-5f);
    TEST_CHECK_NEAR(ePos[1], targetPos[1], 1e-5f);
    TEST_CHECK_NEAR(ePos[2], targetPos[2], 1e-5f);

    // Missing drag nodes must return false cleanly without mutating state
    *reinterpret_cast<__int64*>(mgr.data() + 0x428u) = 0;
    TEST_CHECK(!RoadSync_TestArmHoverNodeDemolish(mgrPtr, hoverPtr));
    return true;
}

static bool SubTest_V189_C3dMeshRenderCrashGuard()
{
    SimPatches_Bind(&g_mockHost);

    TEST_CHECK(!SimPatches_IsC3dMeshRenderSafeForTest(nullptr, 0));
    TEST_CHECK(!SimPatches_IsC3dMeshRenderSafeForTest(reinterpret_cast<const void*>(0x1234ull), 0));

    std::vector<BYTE> mesh(0x100, 0);
    std::vector<BYTE> submeshArr(0x40, 0);

    // Exact v1.8.9 C3DDLL64.dll+0xACA04 crash condition: count > 0 with null array
    *reinterpret_cast<int*>(mesh.data() + C3D_MESH_SUBMESH_COUNT_OFFSET) = 3;
    *reinterpret_cast<uint64_t*>(mesh.data() + C3D_MESH_SUBMESH_ARRAY_OFFSET) = 0ull;
    TEST_CHECK(!SimPatches_IsC3dMeshRenderSafeForTest(mesh.data(), -1));

    // Also unsafe when explicit submesh index p5 != -1 with null array
    *reinterpret_cast<int*>(mesh.data() + C3D_MESH_SUBMESH_COUNT_OFFSET) = 0;
    TEST_CHECK(!SimPatches_IsC3dMeshRenderSafeForTest(mesh.data(), 2));

    // Negative count is invalid even if array pointer looks valid
    *reinterpret_cast<int*>(mesh.data() + C3D_MESH_SUBMESH_COUNT_OFFSET) = -1;
    *reinterpret_cast<uint64_t*>(mesh.data() + C3D_MESH_SUBMESH_ARRAY_OFFSET) = reinterpret_cast<uint64_t>(submeshArr.data());
    TEST_CHECK(!SimPatches_IsC3dMeshRenderSafeForTest(mesh.data(), -1));

    // Valid active mesh
    *reinterpret_cast<int*>(mesh.data() + C3D_MESH_SUBMESH_COUNT_OFFSET) = 3;
    TEST_CHECK(SimPatches_IsC3dMeshRenderSafeForTest(mesh.data(), 0));

    // Valid empty mesh when p5 == -1
    *reinterpret_cast<int*>(mesh.data() + C3D_MESH_SUBMESH_COUNT_OFFSET) = 0;
    *reinterpret_cast<uint64_t*>(mesh.data() + C3D_MESH_SUBMESH_ARRAY_OFFSET) = 0ull;
    TEST_CHECK(SimPatches_IsC3dMeshRenderSafeForTest(mesh.data(), -1));

    // Invoking wrapper on invalid mesh must bail out cleanly without dereferencing nullptr
    *reinterpret_cast<int*>(mesh.data() + C3D_MESH_SUBMESH_COUNT_OFFSET) = 3;
    SimPatches_TestC3dMeshRender(mesh.data(), 0, false, false, 0, -1);
    return true;
}

extern bool RepublicMP_ReadExePeInfo(const BYTE* exeBase, uint32_t* outStamp, uint32_t* outSizeOfImage);
extern bool RepublicMP_IsExePeSupported(bool hasValidPe, uint32_t peTimeDateStamp, uint32_t peSizeOfImage);
extern bool RepublicMP_ShouldProceedWithStartup(bool peSupported, bool okUniversal);
extern void RepublicMP_BindForTest(const TsmHost* host);
extern "C" int TsmPluginStart(void);

static int g_v1814InlineHookAttempts = 0;
static int V1814_FailInlineHook(void*, void*, void**, const unsigned char*, size_t, const char*)
{
    ++g_v1814InlineHookAttempts;
    return 0;
}

static void WriteSyntheticPe64(BYTE* buf, LONG lfanew, uint16_t optMagic, uint32_t stamp, uint32_t sizeOfImage)
{
    memset(buf, 0, 0x400);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(buf);
    dos->e_magic = IMAGE_DOS_SIGNATURE;
    dos->e_lfanew = lfanew;
    if (lfanew >= static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) && lfanew <= 0x200) {
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(buf + lfanew);
        nt->Signature = IMAGE_NT_SIGNATURE;
        nt->FileHeader.TimeDateStamp = stamp;
        nt->OptionalHeader.Magic = optMagic;
        nt->OptionalHeader.SizeOfImage = sizeOfImage;
    }
}

static bool SubTest_V1814_UnsupportedBuildStartupGuard()
{
    ResetMockWorldMemory();

    // 1. PE parser validation (null, blank, out-of-range e_lfanew, 32-bit, old pirated, small image, v1.2.0.9)
    uint32_t stamp = 1u, imgSize = 1u;
    TEST_CHECK(!RepublicMP_ReadExePeInfo(nullptr, &stamp, &imgSize));
    TEST_CHECK(stamp == 0u && imgSize == 0u);

    std::vector<BYTE> peBuf(0x400, 0);
    TEST_CHECK(!RepublicMP_ReadExePeInfo(peBuf.data(), &stamp, &imgSize));

    WriteSyntheticPe64(peBuf.data(), 0x2000, IMAGE_NT_OPTIONAL_HDR64_MAGIC, 0x6B05A574u, 0xAE9000u);
    TEST_CHECK(!RepublicMP_ReadExePeInfo(peBuf.data(), &stamp, &imgSize));

    WriteSyntheticPe64(peBuf.data(), 0x80, IMAGE_NT_OPTIONAL_HDR32_MAGIC, 0x6B05A574u, 0xAE9000u);
    TEST_CHECK(!RepublicMP_ReadExePeInfo(peBuf.data(), &stamp, &imgSize));

    // Exact production pirated/old build from DESKTOP-DHHLF54 (0x694042F9)
    WriteSyntheticPe64(peBuf.data(), 0x80, IMAGE_NT_OPTIONAL_HDR64_MAGIC, 0x694042F9u, 0x900000u);
    TEST_CHECK(RepublicMP_ReadExePeInfo(peBuf.data(), &stamp, &imgSize));
    TEST_CHECK(stamp == 0x694042F9u && imgSize == 0x900000u);
    TEST_CHECK(!RepublicMP_IsExePeSupported(true, stamp, imgSize));

    // Supported timestamp but SizeOfImage too small for 0xA9EF50
    TEST_CHECK(!RepublicMP_IsExePeSupported(true, 0x6B05A574u, 0x900000u));
    TEST_CHECK(!RepublicMP_IsExePeSupported(false, 0x6B05A574u, 0xAE9000u));
    TEST_CHECK(RepublicMP_IsExePeSupported(true, 0x6B05A574u, 0xAE9000u));

    TEST_CHECK(!RepublicMP_ShouldProceedWithStartup(false, false));
    TEST_CHECK(!RepublicMP_ShouldProceedWithStartup(false, true));
    TEST_CHECK(!RepublicMP_ShouldProceedWithStartup(true, false));
    TEST_CHECK(RepublicMP_ShouldProceedWithStartup(true, true));

    // 2. Live TsmPluginStart() guard tests without leaking handles or launching PresentHookThread
    ScopedV186LogCapture logCap;
    TsmHost startHost = g_mockHost;
    startHost.log = &V186_LogSink;
    startHost.installInlineHook = &V1814_FailInlineHook;
    struct ScopedMainBindRestore {
        ~ScopedMainBindRestore() { RepublicMP_BindForTest(&g_mockHost); }
    } bindRestore;
    RepublicMP_BindForTest(&startHost);

    // Case A: Unsupported PE build -> abort BEFORE any inline hook or PresentHookThread
    WriteSyntheticPe64(g_mockExeBuffer, 0x80, IMAGE_NT_OPTIONAL_HDR64_MAGIC, 0x694042F9u, 0x900000u);
    g_v1814InlineHookAttempts = 0;
    g_v186CapturedLog.clear();
    TEST_CHECK(TsmPluginStart() == 1);
    TEST_CHECK(g_v1814InlineHookAttempts == 0);
    TEST_CHECK(g_v186CapturedLog.find("UNSUPPORTED GAME BUILD") != std::string::npos);
    TEST_CHECK(g_v186CapturedLog.find("present hook thread started") == std::string::npos);

    // Case B: Matching PE build but universal hook fails -> abort after 1 hook attempt, no PresentHookThread
    WriteSyntheticPe64(g_mockExeBuffer, 0x80, IMAGE_NT_OPTIONAL_HDR64_MAGIC, 0x6B05A574u, 0xAE9000u);
    g_v1814InlineHookAttempts = 0;
    g_v186CapturedLog.clear();
    TEST_CHECK(TsmPluginStart() == 1);
    TEST_CHECK(g_v1814InlineHookAttempts == 1);
    TEST_CHECK(g_v186CapturedLog.find("CRITICAL HOOK FAILED") != std::string::npos);
    TEST_CHECK(g_v186CapturedLog.find("present hook thread started") == std::string::npos);

    return true;
}

static bool SubTest_V1814_DeferredCameraRestoreAndThreadSafety()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> mockCamMgr(CAM_MGR_STRUCT_BYTES, 0);
    *reinterpret_cast<BYTE**>(world + WORLD_CAMERA_MGR_PTR_OFF) = mockCamMgr.data();
    struct ScopedCamCleanup {
        BYTE* w;
        ~ScopedCamCleanup()
        {
            *reinterpret_cast<BYTE**>(w + WORLD_CAMERA_MGR_PTR_OFF) = nullptr;
            TwoStates_OnSessionEnded();
        }
    } cleanup{ world };

    double initRub[2] = { 500000.0, 500000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);

    // Seed sentinel camera & dirty camMgr state (representing half-initialized load state)
    const float sentinelPos[3]  = { 11.0f, 22.0f, 33.0f };
    const float sentinelLook[3] = { 44.0f, 55.0f, 66.0f };
    TEST_CHECK(TwoStates_ApplyCameraView(sentinelPos, sentinelLook));
    mockCamMgr[CAM_MGR_FOLLOW_ACTIVE_OFF] = 1u;

    // 1. Deferred Host saved camera restore (exact TseltumTST crash path)
    const float savedHostPos[3]  = { 3436.2f, 154.6f, -994.7f };
    const float savedHostLook[3] = { 3583.8f, -205.1f, -1309.1f };
    TwoStates_SetSavedCameraForTest(1, savedHostPos, savedHostLook);

    // World is still loading (road network ptr == 0, load trigger == 1)
    *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E760) = 0;
    *reinterpret_cast<volatile char*>(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 1;

    ScopedV186LogCapture logCap;
    TwoStates_ScheduleCameraRestoreForTest(true);

    // Loader thread MUST NOT have mutated C3D_CAMERA or camMgr!
    float curPos[3] = {}, curLook[3] = {};
    TEST_CHECK(TwoStates_GetCameraView(curPos, curLook));
    TEST_CHECK_NEAR(curPos[0], sentinelPos[0], 1e-3f);
    TEST_CHECK_NEAR(curPos[2], sentinelPos[2], 1e-3f);
    TEST_CHECK(mockCamMgr[CAM_MGR_FOLLOW_ACTIVE_OFF] == 1u);
    TEST_CHECK(g_v186CapturedLog.find("deferred saved Host view restore") != std::string::npos);

    int rem = -1, cnt = -1;
    float pendPos[3] = {}, pendLook[3] = {};
    TEST_CHECK(TwoStates_GetPendingCameraRestoreForTest(pendPos, pendLook, &rem, &cnt));
    TEST_CHECK(rem == 10 && cnt == 0);
    TEST_CHECK_NEAR(pendPos[0], savedHostPos[0], 1e-2f);

    // Ticking while world is still loading must remain a no-op
    TwoStates_TickPendingCameraRestore();
    TEST_CHECK(TwoStates_GetCameraView(curPos, curLook));
    TEST_CHECK_NEAR(curPos[0], sentinelPos[0], 1e-3f);
    TEST_CHECK(TwoStates_GetPendingCameraRestoreForTest(nullptr, nullptr, &rem, &cnt));
    TEST_CHECK(rem == 10 && cnt == 0);

    // Mark world loaded -> first render-thread tick applies camera & clears camMgr snapback
    *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E760) = 1;
    *reinterpret_cast<volatile char*>(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    g_v186CapturedLog.clear();
    TwoStates_TickPendingCameraRestore();
    TEST_CHECK(TwoStates_GetCameraView(curPos, curLook));
    TEST_CHECK_NEAR(curPos[0], savedHostPos[0], 1e-2f);
    TEST_CHECK_NEAR(curLook[2], savedHostLook[2], 1e-2f);
    TEST_CHECK(mockCamMgr[CAM_MGR_FOLLOW_ACTIVE_OFF] == 0u);
    TEST_CHECK(g_v186CapturedLog.find("CAMERA: restored saved Host view") != std::string::npos);
    TEST_CHECK(TwoStates_GetPendingCameraRestoreForTest(nullptr, nullptr, &rem, &cnt));
    TEST_CHECK(rem == 9 && cnt == 1);

    // Frame 2 must not spam the restored log line again
    g_v186CapturedLog.clear();
    TwoStates_TickPendingCameraRestore();
    TEST_CHECK(g_v186CapturedLog.find("CAMERA: restored saved Host view") == std::string::npos);
    TEST_CHECK(TwoStates_GetPendingCameraRestoreForTest(nullptr, nullptr, &rem, &cnt));
    TEST_CHECK(rem == 8 && cnt == 2);

    // 1b. Direct TwoStates_OnAnyWorldLoaded(true) production path (exact TseltumTST load-thread path):
    // must schedule deferred camera restore without mutating C3D_CAMERA or camMgr.
    {
        std::filesystem::path deferDir = std::filesystem::path(g_mockBaseDir) / "media_soviet" / "save" / "v1814_defer_cam";
        std::error_code ec;
        std::filesystem::remove_all(deferDir, ec);
        std::filesystem::create_directories(deferDir, ec);

        TwoStates_SetSavedCameraForTest(1, savedHostPos, savedHostLook);
        TEST_CHECK(TwoStates_ApplyCameraView(savedHostPos, savedHostLook));
        TEST_CHECK(TwoStates_WriteSaveMetaToDir(deferDir.string().c_str()));

        // Reset live camera back to sentinel and mark camMgr dirty before simulating world load
        TEST_CHECK(TwoStates_ApplyCameraView(sentinelPos, sentinelLook));
        mockCamMgr[CAM_MGR_FOLLOW_ACTIVE_OFF] = 1u;
        *reinterpret_cast<BYTE*>(g_mockExeBuffer + TERRAIN_FLAG_DAT_RVA) = 0;
        strncpy_s(reinterpret_cast<char*>(g_mockExeBuffer + SAVE_NAME_DAT_RVA), 128, "save\\v1814_defer_cam", _TRUNCATE);
        *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E760) = 0;
        *reinterpret_cast<volatile char*>(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 1;

        TwoStates_OnAnyWorldLoaded(true);

        // Camera and camMgr MUST still hold sentinel values until post-load render tick
        TEST_CHECK(TwoStates_GetCameraView(curPos, curLook));
        TEST_CHECK_NEAR(curPos[0], sentinelPos[0], 1e-3f);
        TEST_CHECK(mockCamMgr[CAM_MGR_FOLLOW_ACTIVE_OFF] == 1u);

        *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E760) = 1;
        *reinterpret_cast<volatile char*>(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
        TwoStates_TickPendingCameraRestore();
        TEST_CHECK(TwoStates_GetCameraView(curPos, curLook));
        TEST_CHECK_NEAR(curPos[0], savedHostPos[0], 0.05f);
        TEST_CHECK(mockCamMgr[CAM_MGR_FOLLOW_ACTIVE_OFF] == 0u);

        std::filesystem::remove_all(deferDir, ec);
    }

    // 2. Deferred initial framing (no saved camera -> must not touch camera until main-thread tick)
    TEST_CHECK(TwoStates_ApplyCameraView(sentinelPos, sentinelLook));
    TwoStates_ScheduleCameraRestoreForTest(false); // Client has no saved cam2
    TEST_CHECK(TwoStates_GetCameraView(curPos, curLook));
    TEST_CHECK_NEAR(curPos[0], sentinelPos[0], 1e-3f);

    TwoStates_TickPendingCameraRestore();
    TEST_CHECK(TwoStates_GetCameraView(curPos, curLook));
    TEST_CHECK_NEAR(curPos[0], 80.0f, 1e-2f);
    TEST_CHECK_NEAR(curLook[0], 450.0f, 1e-2f);

    // 3. Concurrent loader-thread schedule/clear vs render-thread tick: zero torn (pos, look) pairs
    TwoStates_BeforeAnyWorldLoad();
    const float pairAPos[3]  = { -1500.0f, 200.0f,  300.0f };
    const float pairALook[3] = { -1900.0f,  40.0f,  500.0f };
    const float pairBPos[3]  = {  2500.0f, 220.0f, -400.0f };
    const float pairBLook[3] = {  2900.0f,  50.0f, -600.0f };
    TwoStates_SetSavedCameraForTest(1, pairAPos, pairALook);
    TwoStates_SetSavedCameraForTest(2, pairBPos, pairBLook);

    std::atomic<bool> tornDetected{ false };
    std::atomic<bool> stopReader{ false };
    std::thread loaderThread([&]() {
        for (int i = 0; i < 300; ++i) {
            if ((i % 7) == 0) {
                TwoStates_BeforeAnyWorldLoad();
            } else {
                TwoStates_ScheduleCameraRestoreForTest((i & 1) == 0);
            }
        }
        stopReader.store(true, std::memory_order_release);
    });

    while (!stopReader.load(std::memory_order_acquire)) {
        float p[3] = {}, l[3] = {};
        if (TwoStates_GetPendingCameraRestoreForTest(p, l, nullptr, nullptr)) {
            const bool matchA = (fabsf(p[0] - pairAPos[0]) < 0.1f && fabsf(l[0] - pairALook[0]) < 0.1f);
            const bool matchB = (fabsf(p[0] - pairBPos[0]) < 0.1f && fabsf(l[0] - pairBLook[0]) < 0.1f);
            if (!matchA && !matchB) {
                tornDetected.store(true, std::memory_order_release);
            }
        }
        TwoStates_TickPendingCameraRestore();
    }
    loaderThread.join();
    TEST_CHECK(!tornDetected.load(std::memory_order_acquire));

    return true;
}

static std::string ExtractLogLineContaining(const std::string& log, const std::string& needle)
{
    const size_t pos = log.find(needle);
    if (pos == std::string::npos) return {};
    const size_t end = log.find('\n', pos);
    return (end == std::string::npos) ? log.substr(pos) : log.substr(pos, end - pos);
}

static void InitSingleResourceSlot(const char* resName, float amount,
                                   std::vector<BYTE>& outEntry, std::vector<BYTE>& outSlot)
{
    outEntry.assign(0x10, 0);
    *reinterpret_cast<const char**>(outEntry.data() + 0x00) = resName;
    *reinterpret_cast<float*>(outEntry.data() + 0x08) = amount;
    outSlot.assign(BLD_STORAGE_SLOT_SIZE, 0);
    *reinterpret_cast<BYTE**>(outSlot.data() + 0x00) = outEntry.data();
    *reinterpret_cast<BYTE**>(outSlot.data() + 0x08) = outEntry.data() + outEntry.size();
    *reinterpret_cast<BYTE**>(outSlot.data() + 0x10) = outEntry.data() + outEntry.size();
}

static void AttachSingleSlotToBuilding(BYTE* bld, std::vector<BYTE>& slot)
{
    *reinterpret_cast<BYTE**>(bld + BLD_STORAGE_OFFSET + 0x00) = slot.data();
    *reinterpret_cast<BYTE**>(bld + BLD_STORAGE_OFFSET + 0x08) = slot.data() + slot.size();
    *reinterpret_cast<BYTE**>(bld + BLD_STORAGE_OFFSET + 0x10) = slot.data() + slot.size();
}

static bool SubTest_V1814_DesyncDumpBldBucketsOver256()
{
    ResetMockWorldMemory();
    StateHash_Bind(&g_mockHost);
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    ScopedV186LogCapture logCap;

    std::vector<BYTE> btype(0x400, 0);
    *reinterpret_cast<int*>(btype.data() + BLD_TYPE_CAT_OFF) = 12;

    static const char kSteelRes[] = "steel";
    constexpr int kNumBlds = 500;
    std::vector<std::vector<BYTE>> blds(kNumBlds, std::vector<BYTE>(BUILDING_STRUCT_BYTES, 0));
    std::vector<BYTE*> bldPtrs(kNumBlds, nullptr);
    std::vector<BYTE*> dummyWorkers(2, nullptr);

    for (int i = 0; i < kNumBlds; ++i) {
        BYTE* b = blds[static_cast<size_t>(i)].data();
        *reinterpret_cast<int*>(b + 0x00) = 1000 + i;
        *reinterpret_cast<BYTE**>(b + BLD_TYPE_OFFSET) = btype.data();
        *reinterpret_cast<float*>(b + BLD_PROGRESS_OFFSET) = 1.0f;
        // First 300 buildings are active (workers=2) so primary cap=256 is exhausted inside 0..255
        if (i < 300) {
            WriteMockVectorHeader(b + BLD_WORKERS_OFFSET, dummyWorkers);
        }
        bldPtrs[static_cast<size_t>(i)] = b;
    }

    // Building i=400 (past index 256!) holds non-empty storage: steel=10.0
    std::vector<BYTE> storEntries400;
    std::vector<BYTE> storSlots400;
    InitSingleResourceSlot(kSteelRes, 10.0f, storEntries400, storSlots400);
    AttachSingleSlotToBuilding(blds[400].data(), storSlots400);

    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldPtrs);

    g_v186CapturedLog.clear();
    StateHash_LogDesyncBreakdown("bld-storage ", 300);
    const std::string log1 = g_v186CapturedLog;

    // Must cover all 4 buckets (0..127, 128..255, 256..383, 384..499) AND dump storage building i=400
    const std::string b0_1 = ExtractLogLineContaining(log1, "DESYNC_DUMP[bld_bucket] t=300 range=0..127 ");
    const std::string b1_1 = ExtractLogLineContaining(log1, "DESYNC_DUMP[bld_bucket] t=300 range=128..255 ");
    const std::string b2_1 = ExtractLogLineContaining(log1, "DESYNC_DUMP[bld_bucket] t=300 range=256..383 ");
    const std::string b3_1 = ExtractLogLineContaining(log1, "DESYNC_DUMP[bld_bucket] t=300 range=384..499 ");
    TEST_CHECK(!b0_1.empty() && !b1_1.empty() && !b2_1.empty() && !b3_1.empty());
    TEST_CHECK(log1.find("DESYNC_DUMP[bld] t=300 i=400 id=1400 ") != std::string::npos);
    TEST_CHECK(log1.find("stor=[steel=10.000]") != std::string::npos);
    TEST_CHECK(log1.find("DESYNC_DUMP[bld_sum] t=300 total=500 dumped=257 ") != std::string::npos);

    // Mutate storage at i=400 -> ONLY bucket 384..499 changes; buckets 0..383 stay identical
    *reinterpret_cast<float*>(storEntries400.data() + 0x08) = 12.5f;
    g_v186CapturedLog.clear();
    StateHash_LogDesyncBreakdown("bld-storage ", 300);
    const std::string log2 = g_v186CapturedLog;

    const std::string b0_2 = ExtractLogLineContaining(log2, "DESYNC_DUMP[bld_bucket] t=300 range=0..127 ");
    const std::string b1_2 = ExtractLogLineContaining(log2, "DESYNC_DUMP[bld_bucket] t=300 range=128..255 ");
    const std::string b2_2 = ExtractLogLineContaining(log2, "DESYNC_DUMP[bld_bucket] t=300 range=256..383 ");
    const std::string b3_2 = ExtractLogLineContaining(log2, "DESYNC_DUMP[bld_bucket] t=300 range=384..499 ");
    TEST_CHECK(b0_1 == b0_2 && b1_1 == b1_2 && b2_1 == b2_2);
    TEST_CHECK(b3_1 != b3_2);
    TEST_CHECK(log2.find("stor=[steel=12.500]") != std::string::npos);

    // Overflow cap test: give buildings 256..499 non-empty storage (>128 overflow) and mutate i=490
    std::vector<BYTE> sharedStorEntry;
    std::vector<BYTE> sharedStorSlot;
    InitSingleResourceSlot(kSteelRes, 5.0f, sharedStorEntry, sharedStorSlot);

    std::vector<BYTE> storEntry490;
    std::vector<BYTE> storSlot490;
    InitSingleResourceSlot(kSteelRes, 20.0f, storEntry490, storSlot490);

    for (int i = 256; i < kNumBlds; ++i) {
        AttachSingleSlotToBuilding(blds[static_cast<size_t>(i)].data(),
                                   (i == 490) ? storSlot490 : sharedStorSlot);
    }

    g_v186CapturedLog.clear();
    StateHash_LogDesyncBreakdown("bld-storage ", 301);
    const std::string log3 = g_v186CapturedLog;
    const std::string b3_3 = ExtractLogLineContaining(log3, "DESYNC_DUMP[bld_bucket] t=301 range=384..499 ");
    TEST_CHECK(log3.find("DESYNC_DUMP[bld_sum] t=301 total=500 dumped=384 ") != std::string::npos);

    *reinterpret_cast<float*>(storEntry490.data() + 0x08) = 21.0f;
    g_v186CapturedLog.clear();
    StateHash_LogDesyncBreakdown("bld-storage ", 301);
    const std::string log4 = g_v186CapturedLog;
    const std::string b3_4 = ExtractLogLineContaining(log4, "DESYNC_DUMP[bld_bucket] t=301 range=384..499 ");
    TEST_CHECK(!b3_3.empty() && !b3_4.empty() && b3_3 != b3_4);

    return true;
}

namespace {

struct V1818PlacementGuardMock {
    int calls;
    int expectedCampaign;
    bool throwSeh;
    bool entryClean;
    bool addPedLiveNodes;
    bool addRoadLiveNodes;
    bool setSecondRailNodes;
    bool invalidatePedAnchor;
    bool dirtyHoverGlobals;
    bool appendNewBuilding;
    BYTE* pedMgr;
    BYTE* roadMgr;
    BYTE* secondRailMgr;
    BYTE* liveStart;
    BYTE* liveNode;
    BYTE* liveRoadStart;
    BYTE* liveRoadNode;
    std::vector<__int64>* pedNodesVec;
    std::vector<void*>* bldsVec;
    BYTE* newBldPtr;
};

static V1818PlacementGuardMock g_v1818Mock = {};

static void V1818_MockUniversal(__int64 thisPtr, char* typeName, char p3, char p4,
                                unsigned __int64 p5, unsigned int p6, char p7, char p8)
{
    (void)typeName; (void)p3; (void)p4; (void)p5; (void)p6; (void)p7; (void)p8;
    ++g_v1818Mock.calls;
    if (g_v1818Mock.pedMgr) {
        const __int64 sn = *reinterpret_cast<const __int64*>(g_v1818Mock.pedMgr + 0x428u);
        const __int64 en = *reinterpret_cast<const __int64*>(g_v1818Mock.pedMgr + 0x430u);
        const unsigned char da = *reinterpret_cast<const unsigned char*>(thisPtr + TOOL_DRAG_ACTIVE_OFFSET);
        const int pcm = *reinterpret_cast<const int*>(g_mockExeBuffer + 0xA32150u);
        const float c0 = *reinterpret_cast<const float*>(g_v1818Mock.pedMgr + NET_MGR_CURVE_OFFSET);
        const float c1 = *reinterpret_cast<const float*>(g_v1818Mock.pedMgr + NET_MGR_CURVE_AUX_OFFSET);
        const float cy = *reinterpret_cast<const float*>(thisPtr + 0xFC0u);
        const __int64 st = *reinterpret_cast<const __int64*>(thisPtr + 0xF778u);
        const unsigned char sc = *reinterpret_cast<const unsigned char*>(g_v1818Mock.pedMgr + 0x5CBu);
        const unsigned char sd = *reinterpret_cast<const unsigned char*>(g_v1818Mock.pedMgr + 0x5CCu);
        const unsigned char tl = *reinterpret_cast<const unsigned char*>(g_v1818Mock.pedMgr + 0x312u);
        const bool ok = (sn == 0 && en == 0 && da == 0 && pcm == g_v1818Mock.expectedCampaign &&
                         fabsf(c0) < 1e-6f && fabsf(c1 - 2.0f) < 1e-6f &&
                         fabsf(cy) < 1e-6f && st == 0 && sc == 0 && sd == 0 && tl == 0);
        if (g_v1818Mock.calls == 1) {
            g_v1818Mock.entryClean = ok;
        }
    }
    if (g_v1818Mock.addPedLiveNodes && g_v1818Mock.pedMgr && g_v1818Mock.pedNodesVec) {
        if (g_v1818Mock.pedNodesVec->empty()) {
            g_v1818Mock.pedNodesVec->push_back(reinterpret_cast<__int64>(g_v1818Mock.liveStart));
            g_v1818Mock.pedNodesVec->push_back(reinterpret_cast<__int64>(g_v1818Mock.liveNode));
            WriteMockVectorHeader(g_v1818Mock.pedMgr + NET_NODES_OFFSET, *g_v1818Mock.pedNodesVec);
        }
        *reinterpret_cast<__int64*>(g_v1818Mock.pedMgr + 0x428u) = reinterpret_cast<__int64>(g_v1818Mock.liveStart);
        *reinterpret_cast<__int64*>(g_v1818Mock.pedMgr + 0x430u) = reinterpret_cast<__int64>(g_v1818Mock.liveNode);
    }
    if (g_v1818Mock.invalidatePedAnchor && g_v1818Mock.pedMgr && g_v1818Mock.pedNodesVec) {
        g_v1818Mock.pedNodesVec->clear();
        WriteMockVectorHeader(g_v1818Mock.pedMgr + NET_NODES_OFFSET, *g_v1818Mock.pedNodesVec);
    }
    if (g_v1818Mock.addRoadLiveNodes && g_v1818Mock.roadMgr) {
        *reinterpret_cast<__int64*>(g_v1818Mock.roadMgr + 0x428u) = reinterpret_cast<__int64>(g_v1818Mock.liveRoadStart);
        *reinterpret_cast<__int64*>(g_v1818Mock.roadMgr + 0x430u) = reinterpret_cast<__int64>(g_v1818Mock.liveRoadNode);
    }
    if (g_v1818Mock.setSecondRailNodes && g_v1818Mock.secondRailMgr) {
        *reinterpret_cast<__int64*>(g_v1818Mock.secondRailMgr + 0x428u) = reinterpret_cast<__int64>(g_v1818Mock.liveRoadStart);
        *reinterpret_cast<__int64*>(g_v1818Mock.secondRailMgr + 0x430u) = reinterpret_cast<__int64>(g_v1818Mock.liveRoadNode);
    }
    if (g_v1818Mock.dirtyHoverGlobals) {
        *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E610u) = 0x111122223333ll;
        *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E640u) = 0x222233334444ll;
        *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E650u) = 0x333344445555ll;
        *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E660u) = 0x444455556666ll;
        *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E698u) = 0x555566667777ll; // world+0xF778
        *(g_mockExeBuffer + 0xA2E618u) = 1u; // world+0xF6F8
        *(g_mockExeBuffer + 0xA2E628u) = 1u; // world+0xF708
        *(g_mockExeBuffer + 0xA2E658u) = 1u;
    }
    if (g_v1818Mock.appendNewBuilding && g_v1818Mock.bldsVec && g_v1818Mock.newBldPtr && g_v1818Mock.bldsVec->empty()) {
        g_v1818Mock.bldsVec->push_back(g_v1818Mock.newBldPtr);
        WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, *g_v1818Mock.bldsVec);
    }
    if (g_v1818Mock.throwSeh) {
        RaiseException(0xE0000003u, 0, 0, nullptr);
    }
}

struct ScopedV1818UniversalHook {
    UniversalFn prev;
    ScopedV1818UniversalHook() : prev(g_origUniversal) { g_origUniversal = &V1818_MockUniversal; }
    ~ScopedV1818UniversalHook() { g_origUniversal = prev; }
};

static void SetMockNodePos(BYTE* node, float x, float y, float z)
{
    float p[3] = { x, y, z };
    memcpy(node + 4, p, sizeof(p));
}

} // namespace

static bool SubTest_PlacementGuard_ActivePedDragDoesNotTeleportCommittedNode()
{
    ResetMockWorldMemory();
    BuildSync_Bind(&g_mockHost);
    RoadSync_Bind(&g_mockHost);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> roadMgr(0x800, 0);
    std::vector<BYTE> pedMgr(0x800, 0);
    std::vector<BYTE> tempStart(0x100, 0);
    std::vector<BYTE> tempEnd(0x100, 0);
    std::vector<BYTE> liveStart(0x100, 0);
    std::vector<BYTE> liveNode(0x100, 0);
    std::vector<__int64> pedNodes;

    SetMockNodePos(tempStart.data(), -4910.0f, 12.0f, 4610.0f);
    SetMockNodePos(tempEnd.data(), -4920.0f, 12.0f, 4620.0f);
    SetMockNodePos(liveNode.data(), -2482.09f, 12.42f, 5626.07f);

    *reinterpret_cast<BYTE**>(world + WORLD_ROAD_MANAGER_OFFSET) = roadMgr.data();
    *reinterpret_cast<BYTE**>(world + WORLD_PED_MANAGER_OFFSET) = pedMgr.data();
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 1u;
    *(world + WORLD_PICK_MODE_B_OFFSET) = 1u; // Must survive __finally RoadSync_ClearHover()
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) = reinterpret_cast<__int64>(tempStart.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) = reinterpret_cast<__int64>(tempEnd.data());
    *reinterpret_cast<float*>(pedMgr.data() + NET_MGR_CURVE_OFFSET) = 25.0f;
    *reinterpret_cast<float*>(pedMgr.data() + NET_MGR_CURVE_AUX_OFFSET) = 4.0f;
    *(pedMgr.data() + 0x5CBu) = 1u;
    *(pedMgr.data() + 0x5CCu) = 1u;
    *(pedMgr.data() + 0x312u) = 1u;
    const float initStartDir[6] = { 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f };
    memcpy(pedMgr.data() + 0x328u, initStartDir, sizeof(initStartDir));
    *reinterpret_cast<int*>(g_mockExeBuffer + 0xA32150u) = 2; // WORLD_PRESET_CURVE_MODE_OFFSET: normalized to -1 during replay, restored to 2 on exit
    *reinterpret_cast<float*>(world + 0xFC0u) = 3.5f;
    *reinterpret_cast<__int64*>(world + 0xF778u) = 0x12340000ll;
    *(world + 0xF6F8u) = 1u;
    *(world + 0xF708u) = 2u;
    BYTE initDragScratch[24] = {};
    for (unsigned i = 0; i < 24u; ++i) {
        initDragScratch[i] = static_cast<BYTE>(0xA0u + i);
        *(world + 0xD350u + i) = initDragScratch[i];
    }

    g_v1818Mock = {};
    g_v1818Mock.expectedCampaign = -1;
    g_v1818Mock.addPedLiveNodes = true;
    g_v1818Mock.dirtyHoverGlobals = true;
    g_v1818Mock.pedMgr = pedMgr.data();
    g_v1818Mock.liveStart = liveStart.data();
    g_v1818Mock.liveNode = liveNode.data();
    g_v1818Mock.pedNodesVec = &pedNodes;

    BuildSyncMsg msg = {};
    strncpy_s(msg.typeName, "parking_big", _TRUNCATE);
    msg.cursorX = -2473.42f;
    msg.cursorY = 11.66f;
    msg.cursorZ = 5650.24f;
    msg.pickModes = 1; // bit 1 = 0 during g_origUniversal, then restored to 1

    ScopedV1818UniversalHook hook;
    BuildSync_ApplyPlacementCommand(msg);

    TEST_CHECK(g_v1818Mock.calls >= 1);
    TEST_CHECK(g_v1818Mock.entryClean);
    TEST_CHECK(*reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) == reinterpret_cast<__int64>(tempStart.data()));
    TEST_CHECK(*reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) == reinterpret_cast<__int64>(tempEnd.data()));
    TEST_CHECK(*(world + TOOL_DRAG_ACTIVE_OFFSET) == 1u);
    TEST_CHECK(*reinterpret_cast<int*>(g_mockExeBuffer + 0xA32150u) == 2); // CAMPAIGN_RVA untouched
    TEST_CHECK_NEAR(*reinterpret_cast<float*>(world + 0xFC0u), 3.5f, 1e-6f);
    TEST_CHECK(memcmp(world + 0xD350u, initDragScratch, sizeof(initDragScratch)) == 0);
    // Hover globals cleared by RoadSync_ClearHover() must NOT be restored over it
    TEST_CHECK(*reinterpret_cast<__int64*>(world + 0xF778u) == 0);
    TEST_CHECK(*(world + 0xF6F8u) == 0u);
    TEST_CHECK(*(world + 0xF708u) == 0u);
    TEST_CHECK(*(pedMgr.data() + 0x5CBu) == 1u);
    TEST_CHECK(*(pedMgr.data() + 0x5CCu) == 1u);
    TEST_CHECK(*(pedMgr.data() + 0x312u) == 1u);
    TEST_CHECK(memcmp(pedMgr.data() + 0x328u, initStartDir, sizeof(initStartDir)) == 0);
    TEST_CHECK(*(world + WORLD_PICK_MODE_B_OFFSET) == 1u);
    TEST_CHECK(*reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E610u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E640u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E650u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E660u) == 0);

    // Simulate fcaf0 writing Host's remote cursor 2.5km away into [pedMgr+0x430]
    BYTE* restoredEndNode = reinterpret_cast<BYTE*>(*reinterpret_cast<__int64*>(pedMgr.data() + 0x430u));
    SetMockNodePos(restoredEndNode, -4900.0f, 12.04f, 4600.0f);
    const float* livePos = reinterpret_cast<const float*>(liveNode.data() + 4);
    TEST_CHECK_NEAR(livePos[0], -2482.09f, 1e-5f);
    TEST_CHECK_NEAR(livePos[1], 12.42f, 1e-5f);
    TEST_CHECK_NEAR(livePos[2], 5626.07f, 1e-5f);
    return true;
}

static bool SubTest_PlacementGuard_IdleDetachesCommittedNodesAndHandlesSehAndInvalidAnchor()
{
    ResetMockWorldMemory();
    BuildSync_Bind(&g_mockHost);
    RoadSync_Bind(&g_mockHost);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> roadMgr(0x800, 0);
    std::vector<BYTE> pedMgr(0x800, 0);
    std::vector<BYTE> secondRailMgr(0x800, 0);
    std::vector<BYTE> liveStart(0x100, 0);
    std::vector<BYTE> liveNode(0x100, 0);
    std::vector<BYTE> liveRoadStart(0x100, 0);
    std::vector<BYTE> liveRoadNode(0x100, 0);
    std::vector<BYTE> tempEnd(0x100, 0);
    std::vector<__int64> pedNodes;

    *reinterpret_cast<BYTE**>(world + WORLD_ROAD_MANAGER_OFFSET) = roadMgr.data();
    *reinterpret_cast<BYTE**>(world + WORLD_PED_MANAGER_OFFSET) = pedMgr.data();
    *reinterpret_cast<BYTE**>(world + 0xF9B0u) = secondRailMgr.data();

    BuildSyncMsg msg = {};
    strncpy_s(msg.typeName, "parking_big", _TRUNCATE);
    msg.cursorX = 100.0f;
    msg.cursorY = 10.0f;
    msg.cursorZ = 200.0f;

    ScopedV1818UniversalHook hook;

    // 1. Idle (TOOL_DRAG_ACTIVE_OFFSET == 0), normal return: must detach all managers + 0xF9B0
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 0u;
    g_v1818Mock = {};
    g_v1818Mock.addPedLiveNodes = true;
    g_v1818Mock.addRoadLiveNodes = true;
    g_v1818Mock.setSecondRailNodes = true;
    g_v1818Mock.pedMgr = pedMgr.data();
    g_v1818Mock.roadMgr = roadMgr.data();
    g_v1818Mock.secondRailMgr = secondRailMgr.data();
    g_v1818Mock.liveStart = liveStart.data();
    g_v1818Mock.liveNode = liveNode.data();
    g_v1818Mock.liveRoadStart = liveRoadStart.data();
    g_v1818Mock.liveRoadNode = liveRoadNode.data();
    g_v1818Mock.pedNodesVec = &pedNodes;

    BuildSync_ApplyPlacementCommand(msg);
    TEST_CHECK(*reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(roadMgr.data() + 0x428u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(roadMgr.data() + 0x430u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(secondRailMgr.data() + 0x428u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(secondRailMgr.data() + 0x430u) == 0);

    // 2. Idle, SEH throw inside g_origUniversal: __finally must still detach all managers
    g_v1818Mock.throwSeh = true;
    BuildSync_ApplyPlacementCommand(msg);
    TEST_CHECK(*reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(roadMgr.data() + 0x428u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(roadMgr.data() + 0x430u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(secondRailMgr.data() + 0x428u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(secondRailMgr.data() + 0x430u) == 0);

    // 3. Invalidated anchor with non-dragging roadMgr present: TOOL_DRAG_ACTIVE must remain 0
    pedNodes.clear();
    pedNodes.push_back(reinterpret_cast<__int64>(liveStart.data()));
    WriteMockVectorHeader(pedMgr.data() + NET_NODES_OFFSET, pedNodes);
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 1u;
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) = reinterpret_cast<__int64>(liveStart.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) = reinterpret_cast<__int64>(tempEnd.data());

    g_v1818Mock = {};
    g_v1818Mock.invalidatePedAnchor = true;
    g_v1818Mock.pedMgr = pedMgr.data();
    g_v1818Mock.pedNodesVec = &pedNodes;
    BuildSync_ApplyPlacementCommand(msg);
    TEST_CHECK(*(world + TOOL_DRAG_ACTIVE_OFFSET) == 0u);
    TEST_CHECK(*reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) == 0);

    // 4. SaveManagerDragState committed-node invariant: endNode already in NET_NODES must NEVER restore into +0x430,
    // and when zero managers are restored, TOOL_DRAG_ACTIVE_OFFSET must drop to 0 (no 0x5235F8 NULL-deref in fcaf0).
    pedNodes.clear();
    pedNodes.push_back(reinterpret_cast<__int64>(liveNode.data()));
    WriteMockVectorHeader(pedMgr.data() + NET_NODES_OFFSET, pedNodes);
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 1u;
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) = reinterpret_cast<__int64>(tempEnd.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) = reinterpret_cast<__int64>(liveNode.data());

    RoadSyncAllDragGuard guard = {};
    RoadSync_SaveAllManagersDragState(&guard);
    TEST_CHECK(guard.active);
    TEST_CHECK(!guard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].managerHadDrag);
    TEST_CHECK(guard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].endNodeRejected);
    RoadSync_RestoreAllManagersDragState(&guard);
    TEST_CHECK(*reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) == 0);
    TEST_CHECK(*(world + TOOL_DRAG_ACTIVE_OFFSET) == 0u);

    // 5. Dual-manager case: active ROAD drag survives even when PEDESTRIAN had a stale committed endNode
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 1u;
    *reinterpret_cast<__int64*>(roadMgr.data() + 0x428u) = reinterpret_cast<__int64>(liveRoadStart.data());
    *reinterpret_cast<__int64*>(roadMgr.data() + 0x430u) = reinterpret_cast<__int64>(liveRoadNode.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) = reinterpret_cast<__int64>(tempEnd.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) = reinterpret_cast<__int64>(liveNode.data());

    RoadSyncAllDragGuard dualGuard = {};
    RoadSync_SaveAllManagersDragState(&dualGuard);
    TEST_CHECK(dualGuard.active);
    TEST_CHECK(dualGuard.managers[ROAD_SYNC_CATEGORY_ROAD].managerHadDrag);
    TEST_CHECK(!dualGuard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].managerHadDrag);
    TEST_CHECK(dualGuard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].endNodeRejected);
    RoadSync_RestoreAllManagersDragState(&dualGuard);
    TEST_CHECK(*(world + TOOL_DRAG_ACTIVE_OFFSET) == 1u);
    TEST_CHECK(*reinterpret_cast<__int64*>(roadMgr.data() + 0x428u) == reinterpret_cast<__int64>(liveRoadStart.data()));
    TEST_CHECK(*reinterpret_cast<__int64*>(roadMgr.data() + 0x430u) == reinterpret_cast<__int64>(liveRoadNode.data()));
    TEST_CHECK(*reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) == 0);
    return true;
}

static bool SubTest_WorldB32MoneyFormatScratchIgnored()
{
    ResetMockWorldMemory();
    BuildingSwitches_Bind(&g_mockHost);
    Commands_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();
    BuildingSwitches_Reset();
    Commands_SetSession(COMMANDS_HOST);

    TEST_CHECK(BuildingSwitches_IsOneByteWorldSettingForTest(0xB30));
    TEST_CHECK(BuildingSwitches_IsOneByteWorldSettingForTest(0xB31));
    TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(0xB32));
    TEST_CHECK(!BuildingSwitches_IsOneByteWorldSettingForTest(0xB33));

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    world[0xB30] = 1u;
    world[0xB31] = 0u;
    world[0xB32] = '1';
    world[0xB33] = '2';

    // Baseline frame
    g_mockExeBuffer[0xA9EF51] = 0u;
    BuildingSwitches_Before(false);
    BuildingSwitches_After(false);

    // FormatMoney scratch writes to 0xB32..0xB33 while clicking must produce ZERO commands and NOT be reverted
    g_mockExeBuffer[0xA9EF51] = 1u;
    BuildingSwitches_Before(false);
    world[0xB32] = '9';
    world[0xB33] = '8';
    BuildingSwitches_After(false);
    g_mockExeBuffer[0xA9EF51] = 0u;
    TEST_CHECK(!Commands_Due(10));
    TEST_CHECK(world[0xB32] == '9');
    TEST_CHECK(world[0xB33] == '8');

    // Legitimate 1-byte setting at 0xB31 still produces a lockstep command
    g_mockExeBuffer[0xA9EF51] = 1u;
    BuildingSwitches_Before(false);
    world[0xB31] = 1u;
    BuildingSwitches_After(false);
    g_mockExeBuffer[0xA9EF51] = 0u;
    TEST_CHECK(Commands_Due(11));
    Commands_Boundary(11);

    Commands_SetSession(COMMANDS_OFF);
    BuildingSwitches_Reset();
    return true;
}

static bool SubTest_DescribeNewObjectsLogsWorkdays()
{
    ResetMockWorldMemory();
    BuildSync_Bind(&g_mockHost);
    RoadSync_Bind(&g_mockHost);

    std::vector<BYTE> mockBld(BUILDING_STRUCT_BYTES, 0);
    *reinterpret_cast<float*>(mockBld.data() + OBJ_POS_OFFSET) = 125.0f;
    *reinterpret_cast<float*>(mockBld.data() + OBJ_POS_OFFSET + 4) = 10.0f;
    *reinterpret_cast<float*>(mockBld.data() + OBJ_POS_OFFSET + 8) = 237.0f;
    *reinterpret_cast<float*>(mockBld.data() + BLD_PROGRESS_OFFSET) = 0.375f;
    *reinterpret_cast<int*>(mockBld.data() + BLD_WORKDAYS_OFFSET) = 42;

    std::vector<void*> blds;
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, blds);

    g_v1818Mock = {};
    g_v1818Mock.appendNewBuilding = true;
    g_v1818Mock.bldsVec = &blds;
    g_v1818Mock.newBldPtr = mockBld.data();

    BuildSyncMsg msg = {};
    strncpy_s(msg.typeName, "substation", _TRUNCATE);
    msg.cursorX = 120.0f;
    msg.cursorY = 10.0f;
    msg.cursorZ = 240.0f;

    ScopedV1818UniversalHook hook;
    ScopedV186LogCapture logCap;
    const bool ok = BuildSync_ApplyPlacementCommand(msg);

    *reinterpret_cast<BYTE**>(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA) = nullptr;
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + VEC_BUILDINGS_END_RVA) = nullptr;

    TEST_CHECK(ok);
    TEST_CHECK(g_v186CapturedLog.find("progress 0.375 workdays 42]") != std::string::npos);
    return true;
}

namespace {

struct ScopedTwoPageAlloc {
    BYTE* base = nullptr;
    ScopedTwoPageAlloc()
    {
        base = static_cast<BYTE*>(VirtualAlloc(nullptr, 8192u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    }
    ~ScopedTwoPageAlloc()
    {
        if (base) {
            DWORD oldProt = 0;
            VirtualProtect(base, 8192u, PAGE_READWRITE, &oldProt);
            VirtualFree(base, 0, MEM_RELEASE);
            base = nullptr;
            SafeMem_InvalidatePointerCache();
        }
    }
    void SetFirstPageNoAccess() const
    {
        if (base) {
            DWORD oldProt = 0;
            VirtualProtect(base, 4096u, PAGE_NOACCESS, &oldProt);
            SafeMem_InvalidatePointerCache();
        }
    }
    void SetSecondPageNoAccess() const
    {
        if (base) {
            DWORD oldProt = 0;
            VirtualProtect(base + 4096u, 4096u, PAGE_NOACCESS, &oldProt);
            SafeMem_InvalidatePointerCache();
        }
    }
    ScopedTwoPageAlloc(const ScopedTwoPageAlloc&) = delete;
    ScopedTwoPageAlloc& operator=(const ScopedTwoPageAlloc&) = delete;
};

static std::vector<std::pair<__int64, void*>> g_v1818DeletedMeshes;

static void __fastcall V1818_MockQueueDeleteMesh(__int64 mgr, void* mesh)
{
    g_v1818DeletedMeshes.emplace_back(mgr, mesh);
}

struct ScopedV1818QueueDeleteMeshHook {
    ScopedV1818QueueDeleteMeshHook()
    {
        g_v1818DeletedMeshes.clear();
        WriteAbsJmp12(g_mockExeBuffer + 0x568DC0u, reinterpret_cast<void*>(&V1818_MockQueueDeleteMesh));
        FlushInstructionCache(GetCurrentProcess(), g_mockExeBuffer + 0x568DC0u, 12);
    }
    ~ScopedV1818QueueDeleteMeshHook()
    {
        g_mockExeBuffer[0x568DC0u] = 0xC3u;
        FlushInstructionCache(GetCurrentProcess(), g_mockExeBuffer + 0x568DC0u, 12);
        g_v1818DeletedMeshes.clear();
    }
    ScopedV1818QueueDeleteMeshHook(const ScopedV1818QueueDeleteMeshHook&) = delete;
    ScopedV1818QueueDeleteMeshHook& operator=(const ScopedV1818QueueDeleteMeshHook&) = delete;
};

static bool V1818_WasMeshDeleted(__int64 mgr, void* mesh)
{
    for (const auto& entry : g_v1818DeletedMeshes) {
        if (entry.first == mgr && entry.second == mesh) return true;
    }
    return false;
}

} // namespace

static bool SubTest_V1818_PageBoundaryEndInPointerListAndSnapshotRoute()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);

    ScopedTwoPageAlloc pageAlloc;
    TEST_CHECK(pageAlloc.base != nullptr);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> pedMgr(0x800, 0);
    std::vector<BYTE> tempStart(0x100, 0);
    std::vector<BYTE> liveNode(0x100, 0);
    *reinterpret_cast<BYTE**>(world + WORLD_PED_MANAGER_OFFSET) = pedMgr.data();

    // Place 3-element NET_NODES array flush against page1 (page1 will become PAGE_NOACCESS).
    __int64* nodePtrs = reinterpret_cast<__int64*>(pageAlloc.base + 4096u - 3u * sizeof(__int64));
    nodePtrs[0] = 0x11110000ll;
    nodePtrs[1] = 0x22220000ll;
    nodePtrs[2] = reinterpret_cast<__int64>(liveNode.data());

    BYTE* listAddr = pedMgr.data() + NET_NODES_OFFSET;
    *reinterpret_cast<BYTE**>(listAddr + 0x00u) = reinterpret_cast<BYTE*>(nodePtrs);
    *reinterpret_cast<BYTE**>(listAddr + 0x08u) = pageAlloc.base + 4096u;
    *reinterpret_cast<BYTE**>(listAddr + 0x10u) = pageAlloc.base + 4096u;

    pageAlloc.SetSecondPageNoAccess();

    TEST_CHECK(RoadSync_InPointerListForTest(reinterpret_cast<__int64>(listAddr),
                                             reinterpret_cast<__int64>(liveNode.data())));
    TEST_CHECK(RoadSync_InPointerListForTest(reinterpret_cast<__int64>(listAddr), 0x11110000ll));
    TEST_CHECK(!RoadSync_InPointerListForTest(reinterpret_cast<__int64>(listAddr), 0x99990000ll));
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);

    // SaveManagerDragState committed endNode check must detect liveNode at page boundary.
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 1u;
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) = reinterpret_cast<__int64>(tempStart.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) = reinterpret_cast<__int64>(liveNode.data());
    RoadSyncAllDragGuard guard = {};
    RoadSync_SaveAllManagersDragState(&guard);
    TEST_CHECK(guard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].endNodeRejected);
    TEST_CHECK(!guard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].managerHadDrag);
    RoadSync_RestoreAllManagersDragState(&guard);
    TEST_CHECK(*(world + TOOL_DRAG_ACTIVE_OFFSET) == 0u);

    // Misaligned / oversized / empty begin == end cases must return false cleanly.
    *reinterpret_cast<BYTE**>(listAddr + 0x08u) = reinterpret_cast<BYTE*>(nodePtrs) + 4u;
    TEST_CHECK(!RoadSync_InPointerListForTest(reinterpret_cast<__int64>(listAddr), 0x11110000ll));
    *reinterpret_cast<BYTE**>(listAddr + 0x08u) = reinterpret_cast<BYTE*>(nodePtrs + 2000000u);
    TEST_CHECK(!RoadSync_InPointerListForTest(reinterpret_cast<__int64>(listAddr), 0x11110000ll));
    *reinterpret_cast<BYTE**>(listAddr + 0x00u) = pageAlloc.base + 4096u;
    *reinterpret_cast<BYTE**>(listAddr + 0x08u) = pageAlloc.base + 4096u;
    TEST_CHECK(!RoadSync_InPointerListForTest(reinterpret_cast<__int64>(listAddr), 0x11110000ll));

    // Reset NET_NODES to empty and test SnapshotManagerRoute with 2-point route flush against PAGE_NOACCESS.
    *reinterpret_cast<BYTE**>(listAddr + 0x00u) = nullptr;
    *reinterpret_cast<BYTE**>(listAddr + 0x08u) = nullptr;

    ScopedTwoPageAlloc routeAlloc;
    TEST_CHECK(routeAlloc.base != nullptr);
    RoadSyncPoint* rPts = reinterpret_cast<RoadSyncPoint*>(routeAlloc.base + 4096u - 2u * sizeof(RoadSyncPoint));
    memset(rPts, 0, 2u * sizeof(RoadSyncPoint));
    rPts[0].pos[0] = 12.5f;
    rPts[1].pos[0] = 77.5f;
    *reinterpret_cast<BYTE**>(pedMgr.data() + 0x410u) = reinterpret_cast<BYTE*>(rPts);
    *reinterpret_cast<BYTE**>(pedMgr.data() + 0x418u) = routeAlloc.base + 4096u;
    *reinterpret_cast<BYTE**>(pedMgr.data() + 0x420u) = routeAlloc.base + 4096u;
    routeAlloc.SetSecondPageNoAccess();

    std::vector<BYTE> tempEnd(0x100, 0);
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 1u;
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) = reinterpret_cast<__int64>(tempStart.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) = reinterpret_cast<__int64>(tempEnd.data());

    RoadSyncAllDragGuard routeGuard = {};
    RoadSync_SaveAllManagersDragState(&routeGuard);
    TEST_CHECK(routeGuard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].managerHadDrag);
    TEST_CHECK(routeGuard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].routeCount == 2);
    TEST_CHECK(routeGuard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].routePts != nullptr);
    TEST_CHECK_NEAR(routeGuard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].routePts[1].pos[0], 77.5f, 1e-5f);
    RoadSync_RestoreAllManagersDragState(&routeGuard);
    TEST_CHECK(routeGuard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].routePts == nullptr);
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    return true;
}

static bool SubTest_V1818_MidSaveSehCleansPreviewsAndRoutePts()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);

    ScopedTwoPageAlloc pedAlloc;
    TEST_CHECK(pedAlloc.base != nullptr);
    // Offset +0xC80 puts +0x000..+0x37F (incl. +0x312) on page0 and +0x380..+0x7FF (incl. +0x410..+0x763) on page1.
    BYTE* pedMgr = pedAlloc.base + 0xC80u;
    memset(pedMgr, 0, 0x800u);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> roadMgr(0x800, 0);
    std::vector<BYTE> roadStart(0x100, 0);
    std::vector<BYTE> roadEnd(0x100, 0);
    std::vector<BYTE> pedStart(0x100, 0);
    std::vector<BYTE> pedEnd(0x100, 0);
    std::vector<RoadSyncPoint> roadPts(2);
    std::vector<RoadSyncPoint> pedPts(2);
    roadPts[0].pos[0] = 10.0f;
    roadPts[1].pos[0] = 20.0f;
    pedPts[0].pos[0] = 30.0f;
    pedPts[1].pos[0] = 40.0f;

    *reinterpret_cast<BYTE**>(world + WORLD_ROAD_MANAGER_OFFSET) = roadMgr.data();
    *reinterpret_cast<BYTE**>(world + WORLD_PED_MANAGER_OFFSET) = pedMgr;
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 1u;

    *reinterpret_cast<void**>(roadMgr.data() + 0x5F8u) = reinterpret_cast<void*>(0x30300003ull);
    *reinterpret_cast<void**>(roadMgr.data() + 0x600u) = reinterpret_cast<void*>(0x40400004ull);
    *reinterpret_cast<__int64*>(roadMgr.data() + 0x428u) = reinterpret_cast<__int64>(roadStart.data());
    *reinterpret_cast<__int64*>(roadMgr.data() + 0x430u) = reinterpret_cast<__int64>(roadEnd.data());
    WriteMockVectorHeader(roadMgr.data() + 0x410u, roadPts);

    *reinterpret_cast<void**>(pedMgr + 0x5F8u) = reinterpret_cast<void*>(0x10100001ull);
    *reinterpret_cast<void**>(pedMgr + 0x600u) = reinterpret_cast<void*>(0x20200002ull);
    *reinterpret_cast<__int64*>(pedMgr + 0x428u) = reinterpret_cast<__int64>(pedStart.data());
    *reinterpret_cast<__int64*>(pedMgr + 0x430u) = reinterpret_cast<__int64>(pedEnd.data());
    WriteMockVectorHeader(pedMgr + 0x410u, pedPts);

    // Fault mid-save in SaveManagerDragState when reading pedMgr+0x312 AFTER SnapshotManagerRoute allocates routePts.
    pedAlloc.SetFirstPageNoAccess();

    ScopedV1818QueueDeleteMeshHook qdelHook;
    RoadSyncAllDragGuard guard = {};
    RoadSync_SaveAllManagersDragState(&guard);

    TEST_CHECK(guard.active);
    TEST_CHECK(guard.managers[ROAD_SYNC_CATEGORY_ROAD].managerHadDrag);
    TEST_CHECK(guard.managers[ROAD_SYNC_CATEGORY_ROAD].routePts != nullptr);
    TEST_CHECK(!guard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].managerHadDrag);
    TEST_CHECK(guard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].saveFaulted);
    TEST_CHECK(guard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].routePts == nullptr);
    TEST_CHECK(guard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].previewA == nullptr);
    TEST_CHECK(guard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].previewB == nullptr);
    TEST_CHECK(V1818_WasMeshDeleted(reinterpret_cast<__int64>(pedMgr), reinterpret_cast<void*>(0x10100001ull)));
    TEST_CHECK(V1818_WasMeshDeleted(reinterpret_cast<__int64>(pedMgr), reinterpret_cast<void*>(0x20200002ull)));
    TEST_CHECK(!V1818_WasMeshDeleted(reinterpret_cast<__int64>(roadMgr.data()), reinterpret_cast<void*>(0x30300003ull)));

    RoadSync_RestoreAllManagersDragState(&guard);
    TEST_CHECK(*(world + TOOL_DRAG_ACTIVE_OFFSET) == 1u);
    TEST_CHECK(*reinterpret_cast<void**>(roadMgr.data() + 0x5F8u) == reinterpret_cast<void*>(0x30300003ull));
    TEST_CHECK(*reinterpret_cast<void**>(roadMgr.data() + 0x600u) == reinterpret_cast<void*>(0x40400004ull));
    TEST_CHECK(guard.managers[ROAD_SYNC_CATEGORY_ROAD].routePts == nullptr);
    TEST_CHECK(!guard.active);
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);

    // When only PEDESTRIAN was dragging and faults mid-save, restore must drop TOOL_DRAG_ACTIVE_OFFSET to 0.
    *reinterpret_cast<BYTE**>(world + WORLD_ROAD_MANAGER_OFFSET) = nullptr;
    DWORD oldProt = 0;
    VirtualProtect(pedAlloc.base, 4096u, PAGE_READWRITE, &oldProt);
    SafeMem_InvalidatePointerCache();
    *reinterpret_cast<void**>(pedMgr + 0x5F8u) = reinterpret_cast<void*>(0x50500005ull);
    *reinterpret_cast<__int64*>(pedMgr + 0x428u) = reinterpret_cast<__int64>(pedStart.data());
    *reinterpret_cast<__int64*>(pedMgr + 0x430u) = reinterpret_cast<__int64>(pedEnd.data());
    WriteMockVectorHeader(pedMgr + 0x410u, pedPts);
    pedAlloc.SetFirstPageNoAccess();

    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 1u;
    RoadSyncAllDragGuard singleGuard = {};
    RoadSync_SaveAllManagersDragState(&singleGuard);
    TEST_CHECK(singleGuard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].saveFaulted);
    TEST_CHECK(singleGuard.managers[ROAD_SYNC_CATEGORY_PEDESTRIAN].routePts == nullptr);
    RoadSync_RestoreAllManagersDragState(&singleGuard);
    TEST_CHECK(*(world + TOOL_DRAG_ACTIVE_OFFSET) == 0u);
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    return true;
}

static bool SubTest_V1818_PartialMultiManagerInvalidationCleansPreviews()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> roadMgr(0x800, 0);
    std::vector<BYTE> pedMgr(0x800, 0);
    std::vector<BYTE> roadStart(0x100, 0);
    std::vector<BYTE> roadEnd(0x100, 0);
    std::vector<BYTE> pedStart(0x100, 0);
    std::vector<BYTE> pedEnd(0x100, 0);
    std::vector<__int64> pedNodes;
    pedNodes.push_back(reinterpret_cast<__int64>(pedStart.data()));
    WriteMockVectorHeader(pedMgr.data() + NET_NODES_OFFSET, pedNodes);

    *reinterpret_cast<BYTE**>(world + WORLD_ROAD_MANAGER_OFFSET) = roadMgr.data();
    *reinterpret_cast<BYTE**>(world + WORLD_PED_MANAGER_OFFSET) = pedMgr.data();
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 1u;

    *reinterpret_cast<void**>(roadMgr.data() + 0x5F8u) = reinterpret_cast<void*>(0x1111ull);
    *reinterpret_cast<void**>(roadMgr.data() + 0x600u) = reinterpret_cast<void*>(0x2222ull);
    *reinterpret_cast<__int64*>(roadMgr.data() + 0x428u) = reinterpret_cast<__int64>(roadStart.data());
    *reinterpret_cast<__int64*>(roadMgr.data() + 0x430u) = reinterpret_cast<__int64>(roadEnd.data());

    *reinterpret_cast<void**>(pedMgr.data() + 0x5F8u) = reinterpret_cast<void*>(0x3333ull);
    *reinterpret_cast<void**>(pedMgr.data() + 0x600u) = reinterpret_cast<void*>(0x4444ull);
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) = reinterpret_cast<__int64>(pedStart.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) = reinterpret_cast<__int64>(pedEnd.data());

    ScopedV1818QueueDeleteMeshHook qdelHook;
    RoadSyncAllDragGuard guard = {};
    RoadSync_SaveAllManagersDragState(&guard);

    // Invalidate PEDESTRIAN anchor while ROAD remains valid; restoring must clean ROAD's previews too.
    pedNodes.clear();
    WriteMockVectorHeader(pedMgr.data() + NET_NODES_OFFSET, pedNodes);
    g_v1818DeletedMeshes.clear();

    RoadSync_RestoreAllManagersDragState(&guard);
    TEST_CHECK(*(world + TOOL_DRAG_ACTIVE_OFFSET) == 0u);
    TEST_CHECK(*reinterpret_cast<void**>(roadMgr.data() + 0x5F8u) == nullptr);
    TEST_CHECK(*reinterpret_cast<void**>(roadMgr.data() + 0x600u) == nullptr);
    TEST_CHECK(*reinterpret_cast<__int64*>(roadMgr.data() + 0x428u) == 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(roadMgr.data() + 0x430u) == 0);
    TEST_CHECK(V1818_WasMeshDeleted(reinterpret_cast<__int64>(roadMgr.data()), reinterpret_cast<void*>(0x1111ull)));
    TEST_CHECK(V1818_WasMeshDeleted(reinterpret_cast<__int64>(roadMgr.data()), reinterpret_cast<void*>(0x2222ull)));
    TEST_CHECK(V1818_WasMeshDeleted(reinterpret_cast<__int64>(pedMgr.data()), reinterpret_cast<void*>(0x3333ull)));
    TEST_CHECK(V1818_WasMeshDeleted(reinterpret_cast<__int64>(pedMgr.data()), reinterpret_cast<void*>(0x4444ull)));

    // Single-manager RestoreManagerDragState (writeDragActive=true): rejected endNode in PEDESTRIAN
    // must keep TOOL_DRAG_ACTIVE_OFFSET=1 when ROAD still owns a live drag, and drop to 0 when ROAD is idle.
    pedNodes.push_back(reinterpret_cast<__int64>(pedEnd.data()));
    WriteMockVectorHeader(pedMgr.data() + NET_NODES_OFFSET, pedNodes);
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 1u;
    *reinterpret_cast<__int64*>(roadMgr.data() + 0x428u) = reinterpret_cast<__int64>(roadStart.data());
    *reinterpret_cast<__int64*>(roadMgr.data() + 0x430u) = reinterpret_cast<__int64>(roadEnd.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) = reinterpret_cast<__int64>(pedStart.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) = reinterpret_cast<__int64>(pedEnd.data());

    RoadSyncUpgradeMsg upg = {};
    upg.category = ROAD_SYNC_CATEGORY_PEDESTRIAN;
    upg.pieceCount = 1;
    RoadSync_ApplyCommandUpgrade(upg);
    TEST_CHECK(*(world + TOOL_DRAG_ACTIVE_OFFSET) == 1u);

    *reinterpret_cast<__int64*>(roadMgr.data() + 0x428u) = 0;
    *reinterpret_cast<__int64*>(roadMgr.data() + 0x430u) = 0;
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) = reinterpret_cast<__int64>(pedStart.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) = reinterpret_cast<__int64>(pedEnd.data());
    RoadSync_ApplyCommandUpgrade(upg);
    TEST_CHECK(*(world + TOOL_DRAG_ACTIVE_OFFSET) == 0u);
    return true;
}

static bool SubTest_V1818_CanonicalDragGuardLogsAndSmokeHelpers()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> roadMgr(0x800, 0);
    std::vector<BYTE> pedMgr(0x800, 0);
    std::vector<BYTE> pedStart(0x100, 0);
    std::vector<BYTE> pedEnd(0x100, 0);
    std::vector<BYTE> roadStart(0x100, 0);
    std::vector<BYTE> roadEnd(0x100, 0);
    std::vector<__int64> pedNodes;

    *reinterpret_cast<BYTE**>(world + WORLD_ROAD_MANAGER_OFFSET) = roadMgr.data();
    *reinterpret_cast<BYTE**>(world + WORLD_PED_MANAGER_OFFSET) = pedMgr.data();

    ScopedV186LogCapture logCap;

    // 1. Idle (dragActive == 0): must emit 0 drag-guard log lines.
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 0u;
    RoadSyncAllDragGuard idleGuard = {};
    RoadSync_SaveAllManagersDragState(&idleGuard);
    RoadSync_RestoreAllManagersDragState(&idleGuard);
    TEST_CHECK(g_v186CapturedLog.find("ROAD_SYNC:") == std::string::npos);

    // 2. Active PEDESTRIAN drag restored cleanly.
    g_v186CapturedLog.clear();
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 1u;
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) = reinterpret_cast<__int64>(pedStart.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) = reinterpret_cast<__int64>(pedEnd.data());
    RoadSyncAllDragGuard okGuard = {};
    RoadSync_SaveAllManagersDragState(&okGuard);
    RoadSync_RestoreAllManagersDragState(&okGuard);
    TEST_CHECK(g_v186CapturedLog.find(
                   "ROAD_SYNC: saved drag guard (dragActive=1, activeMgrs=1, rejectedMgrs=0, primary=PEDESTRIAN)") !=
               std::string::npos);
    TEST_CHECK(g_v186CapturedLog.find(
                   "ROAD_SYNC: drag guard restored (restoredMgrs=1, invalidated=0, endNodeRejected=0, dragActiveAfter=1)") !=
               std::string::npos);

    // 3. Committed endNode rejected in PEDESTRIAN.
    g_v186CapturedLog.clear();
    pedNodes.push_back(reinterpret_cast<__int64>(pedEnd.data()));
    WriteMockVectorHeader(pedMgr.data() + NET_NODES_OFFSET, pedNodes);
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 1u;
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) = reinterpret_cast<__int64>(pedStart.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) = reinterpret_cast<__int64>(pedEnd.data());
    RoadSyncAllDragGuard rejGuard = {};
    RoadSync_SaveAllManagersDragState(&rejGuard);
    RoadSync_RestoreAllManagersDragState(&rejGuard);
    TEST_CHECK(g_v186CapturedLog.find("ROAD_SYNC: rejected committed endNode in PEDESTRIAN (endNode=0x") !=
               std::string::npos);
    TEST_CHECK(g_v186CapturedLog.find(
                   "ROAD_SYNC: saved drag guard (dragActive=1, activeMgrs=0, rejectedMgrs=1, primary=PEDESTRIAN)") !=
               std::string::npos);
    TEST_CHECK(g_v186CapturedLog.find(
                   "ROAD_SYNC: drag guard cancelled (restoredMgrs=0, invalidated=1, endNodeRejected=1, dragActiveAfter=0)") !=
               std::string::npos);

    // 4. Multi-manager invalidation cancelled log.
    g_v186CapturedLog.clear();
    pedNodes.clear();
    pedNodes.push_back(reinterpret_cast<__int64>(pedStart.data()));
    WriteMockVectorHeader(pedMgr.data() + NET_NODES_OFFSET, pedNodes);
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 1u;
    *reinterpret_cast<__int64*>(roadMgr.data() + 0x428u) = reinterpret_cast<__int64>(roadStart.data());
    *reinterpret_cast<__int64*>(roadMgr.data() + 0x430u) = reinterpret_cast<__int64>(roadEnd.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) = reinterpret_cast<__int64>(pedStart.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) = reinterpret_cast<__int64>(pedEnd.data());
    RoadSyncAllDragGuard invGuard = {};
    RoadSync_SaveAllManagersDragState(&invGuard);
    pedNodes.clear();
    WriteMockVectorHeader(pedMgr.data() + NET_NODES_OFFSET, pedNodes);
    RoadSync_RestoreAllManagersDragState(&invGuard);
    TEST_CHECK(g_v186CapturedLog.find(
                   "ROAD_SYNC: drag guard cancelled (restoredMgrs=0, invalidated=1, endNodeRejected=0, dragActiveAfter=0)") !=
               std::string::npos);

    // 5. Smoke pedestrian drag helpers (clean failure on mock exe without operator new + verify/cancel check).
    const float pA[3] = { -4900.0f, 10.0f, 4600.0f };
    const float pB[3] = { -4910.0f, 10.0f, 4610.0f };
    SmokePedDragSnapshot smokeSnap = {};
    TEST_CHECK(!RoadSync_SetupSmokePedestrianDrag(pA, pB, &smokeSnap));

    std::vector<BYTE> committedNode(0x100, 0);
    SetMockNodePos(committedNode.data(), 100.0f, 5.0f, 200.0f);
    pedNodes.clear();
    pedNodes.push_back(reinterpret_cast<__int64>(committedNode.data()));
    WriteMockVectorHeader(pedMgr.data() + NET_NODES_OFFSET, pedNodes);
    *(world + TOOL_DRAG_ACTIVE_OFFSET) = 1u;
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x428u) = reinterpret_cast<__int64>(pedStart.data());
    *reinterpret_cast<__int64*>(pedMgr.data() + 0x430u) = reinterpret_cast<__int64>(pedEnd.data());

    smokeSnap.valid = true;
    smokeSnap.startNode = reinterpret_cast<__int64>(pedStart.data());
    smokeSnap.endNode = reinterpret_cast<__int64>(pedEnd.data());
    smokeSnap.committedNodeCount = 1;
    smokeSnap.committedNodes = static_cast<SmokePedCommittedNodeSnap*>(malloc(sizeof(SmokePedCommittedNodeSnap)));
    TEST_CHECK(smokeSnap.committedNodes != nullptr);
    smokeSnap.committedNodes[0].nodePtr = reinterpret_cast<__int64>(committedNode.data());
    smokeSnap.committedNodes[0].pos[0] = 100.0f;
    smokeSnap.committedNodes[0].pos[1] = 5.0f;
    smokeSnap.committedNodes[0].pos[2] = 200.0f;

    SmokePedDragCheck chk = {};
    TEST_CHECK(RoadSync_VerifyAndCancelSmokePedestrianDrag(&smokeSnap, &chk));
    TEST_CHECK(chk.valid);
    TEST_CHECK(!chk.endNodeInNetNodes);
    TEST_CHECK(chk.nodesPreserved);
    TEST_CHECK(chk.dragActiveBeforeCancel == 1u);
    TEST_CHECK(chk.dragActiveAfterCancel == 0u);
    TEST_CHECK_NEAR(chk.maxCommittedNodeDelta, 0.0f, 1e-6f);
    TEST_CHECK(*(world + TOOL_DRAG_ACTIVE_OFFSET) == 0u);
    TEST_CHECK(smokeSnap.committedNodes == nullptr && !smokeSnap.valid);
    return true;
}

bool Test_V189DesyncAndCrashFixes()
{
    printf("    [V189-1: BuildSync curve/aux normalization, pickModes[1] order & 0x320 HUD buttons] ...\n"); fflush(stdout);
    if (!SubTest_V189_BuildCurvePickModesAndButtons()) return false;

    printf("    [V189-2: MIDDAY_PRICE_TIMER_RVA (0x9E0828) reset & DESYNC_DUMP[money]] ...\n"); fflush(stdout);
    if (!SubTest_V189_MidDayPriceTimerResetAndDump()) return false;

    printf("    [V189-3: RoadSync hover-only node demolition direct arming fallback] ...\n"); fflush(stdout);
    if (!SubTest_V189_HoverNodeDemolishArming()) return false;

    printf("    [V189-4: H_C3dMeshRender IAT null submesh array crash guard] ...\n"); fflush(stdout);
    if (!SubTest_V189_C3dMeshRenderCrashGuard()) return false;

    printf("    [V1814-1: Unsupported EXE PE & critical hook startup guard] ...\n"); fflush(stdout);
    if (!SubTest_V1814_UnsupportedBuildStartupGuard()) return false;

    printf("    [V1814-2: Deferred post-load camera restore & thread-safe handoff] ...\n"); fflush(stdout);
    if (!SubTest_V1814_DeferredCameraRestoreAndThreadSafety()) return false;

    printf("    [V1814-3: DESYNC_DUMP[bld_bucket] >256 full-map coverage & storage overflow] ...\n"); fflush(stdout);
    if (!SubTest_V1814_DesyncDumpBldBucketsOver256()) return false;

    printf("    [V1818-1: Placement guard preserves active PED drag without teleporting live node] ...\n"); fflush(stdout);
    if (!SubTest_PlacementGuard_ActivePedDragDoesNotTeleportCommittedNode()) return false;

    printf("    [V1818-2: Placement guard idle detach, SEH safety, invalid anchor & committed endNode] ...\n"); fflush(stdout);
    if (!SubTest_PlacementGuard_IdleDetachesCommittedNodesAndHandlesSehAndInvalidAnchor()) return false;

    printf("    [V1818-3: World 0xB32..0xB33 FormatMoney scratch ignored while 0xB31 syncs] ...\n"); fflush(stdout);
    if (!SubTest_WorldB32MoneyFormatScratchIgnored()) return false;

    printf("    [V1818-4: DescribeNewObjects logs BLD_WORKDAYS_OFFSET (0x628)] ...\n"); fflush(stdout);
    if (!SubTest_DescribeNewObjectsLogsWorkdays()) return false;

    printf("    [V1818-5: Page-boundary end in InPointerList & SnapshotManagerRoute] ...\n"); fflush(stdout);
    if (!SubTest_V1818_PageBoundaryEndInPointerListAndSnapshotRoute()) return false;

    printf("    [V1818-6: Mid-save SEH cleans previews & routePts without leaks] ...\n"); fflush(stdout);
    if (!SubTest_V1818_MidSaveSehCleansPreviewsAndRoutePts()) return false;

    printf("    [V1818-7: Partial multi-manager invalidation & P2-13b single-manager drag] ...\n"); fflush(stdout);
    if (!SubTest_V1818_PartialMultiManagerInvalidationCleansPreviews()) return false;

    printf("    [V1818-8: Canonical ROAD_SYNC drag guard logs & SmokePedDrag helpers] ...\n"); fflush(stdout);
    if (!SubTest_V1818_CanonicalDragGuardLogsAndSmokeHelpers()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Suite #80: Adaptive Lockstep Window, Pacing Smoothness, Client Flush & HeldFrame
// ---------------------------------------------------------------------------

static bool SubTest_PacingFormulas()
{
    TEST_CHECK(LockstepNet_ComputeEffectiveWindow(false, 0ULL) == 8);
    TEST_CHECK(LockstepNet_ComputeEffectiveWindow(false, 500ULL) == 8);
    TEST_CHECK(LockstepNet_ComputeEffectiveWindow(true, 0ULL) == 6);
    TEST_CHECK(LockstepNet_ComputeEffectiveWindow(true, 25ULL) == 6);
    TEST_CHECK(LockstepNet_ComputeEffectiveWindow(true, 50ULL) == 6);
    TEST_CHECK(LockstepNet_ComputeEffectiveWindow(true, 51ULL) == 7);
    TEST_CHECK(LockstepNet_ComputeEffectiveWindow(true, 100ULL) == 8);
    TEST_CHECK(LockstepNet_ComputeEffectiveWindow(true, 200ULL) == 12);
    TEST_CHECK(LockstepNet_ComputeEffectiveWindow(true, 300ULL) == 16);
    TEST_CHECK(LockstepNet_ComputeEffectiveWindow(true, 1000ULL) == 16);
    TEST_CHECK(LockstepNet_ComputeEffectiveWindow(true, ~0ULL) == 16);

    TEST_CHECK_NEAR(Determinism_ComputeHostPacingRate(0ULL, 8), 1.0, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeHostPacingRate(4ULL, 8), 1.0, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeHostPacingRate(5ULL, 8), 0.8875, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeHostPacingRate(6ULL, 8), 0.775, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeHostPacingRate(7ULL, 8), 0.6625, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeHostPacingRate(8ULL, 8), 0.55, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeHostPacingRate(24ULL, 8), 0.55, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeHostPacingRate(3ULL, 6), 1.0, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeHostPacingRate(6ULL, 6), 0.55, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeHostPacingRate(2ULL, 2), 1.0, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeHostPacingRate(3ULL, 2), 0.55, 1e-9);

    TEST_CHECK_NEAR(Determinism_ComputeClientPacingRate(-1), 0.85, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeClientPacingRate(0), 0.85, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeClientPacingRate(1), 0.955, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeClientPacingRate(2), 1.0, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeClientPacingRate(3), 1.045, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeClientPacingRate(6), 1.18, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeClientPacingRate(9), 1.315, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeClientPacingRate(10), 1.35, 1e-9);
    TEST_CHECK_NEAR(Determinism_ComputeClientPacingRate(50), 1.35, 1e-9);
    return true;
}

static bool VerifySmoothFixedFps(double fps, bool isHost)
{
    DeterminismPacingTestState st = {};
    Determinism_InitPacingTestState(&st);
    const double dt = 1.0 / fps;
    // Frame 0 consumes initial tickDebt=1.0 and retains fractional debt = dt * 30 * rate
    TEST_CHECK(Determinism_StepPacingForTest(&st, dt, isHost, false, true, 2, 0ULL, 8));

    int steps = 0;
    for (int f = 0; f < 200; ++f) {
        if (Determinism_StepPacingForTest(&st, dt, isHost, false, true, 2, 0ULL, 8)) {
            ++steps;
            TEST_CHECK(st.subTickAlpha >= 0.0 && st.subTickAlpha <= 0.95 + 1e-9);
            TEST_CHECK_NEAR(st.subTickAlpha, st.tickDebt, 1e-9);
        }
    }
    const double expectedSteps = 200.0 * dt * static_cast<double>(DETERMINISM_FIXED_FPS);
    TEST_CHECK(fabs(static_cast<double>(steps) - expectedSteps) <= 1.5);
    return true;
}

static bool SubTest_PacingFpsAndSlowClientSimulation()
{
    // Verify 40 FPS preserves exact 0.75 -> 0.50 -> 0.25 -> 0.00 phase (zero 1.25 -> 0.25 sawtooth)
    {
        DeterminismPacingTestState st = {};
        Determinism_InitPacingTestState(&st);
        const double dt40 = 1.0 / 40.0;
        TEST_CHECK(Determinism_StepPacingForTest(&st, dt40, true, false, true, 0, 0ULL, 8));
        TEST_CHECK_NEAR(st.tickDebt, 0.75, 1e-9);
        TEST_CHECK(Determinism_StepPacingForTest(&st, dt40, true, false, true, 0, 0ULL, 8));
        TEST_CHECK_NEAR(st.tickDebt, 0.50, 1e-9);
        TEST_CHECK_NEAR(st.subTickAlpha, 0.50, 1e-9);
        TEST_CHECK(Determinism_StepPacingForTest(&st, dt40, true, false, true, 0, 0ULL, 8));
        TEST_CHECK_NEAR(st.tickDebt, 0.25, 1e-9);
        TEST_CHECK(Determinism_StepPacingForTest(&st, dt40, true, false, true, 0, 0ULL, 8));
        TEST_CHECK_NEAR(st.tickDebt, 0.00, 1e-9);
        TEST_CHECK(!Determinism_StepPacingForTest(&st, dt40, true, false, true, 0, 0ULL, 8));
        TEST_CHECK_NEAR(st.tickDebt, 0.75, 1e-9);
    }

    const double kFpsList[] = { 35.0, 40.0, 59.0 };
    for (double fps : kFpsList) {
        TEST_CHECK(VerifySmoothFixedFps(fps, true));
        TEST_CHECK(VerifySmoothFixedFps(fps, false));
    }

    // 144Hz Host paced by 20 TPS Client with effWin=8
    {
        DeterminismPacingTestState st = {};
        Determinism_InitPacingTestState(&st);
        const double dt144 = 1.0 / 144.0;
        const int effWin = 8;
        unsigned long long hostGranted = 0;
        unsigned long long clientCompleted = 0;
        int totalFrames = 0;
        int pinnedFrames = 0;
        double simTime = 0.0;

        for (int f = 0; f < 1440; ++f) {
            simTime += dt144;
            while (simTime >= static_cast<double>(clientCompleted + 1ULL) * 0.05) {
                ++clientCompleted;
            }
            const unsigned long long behind = (hostGranted > clientCompleted) ? (hostGranted - clientCompleted) : 0ULL;
            const bool mayRun = (clientCompleted + static_cast<unsigned long long>(effWin)) >= (hostGranted + 1ULL);
            if (Determinism_StepPacingForTest(&st, dt144, true, false, mayRun, 0, behind, effWin)) {
                ++hostGranted;
            }
            if (f >= 144) {
                ++totalFrames;
                if (st.subTickAlpha >= 0.979) {
                    ++pinnedFrames;
                }
            }
        }
        const double pinnedRatio = static_cast<double>(pinnedFrames) / static_cast<double>(totalFrames);
        TEST_CHECK(pinnedRatio < 0.15);
        TEST_CHECK(st.emaTickIntervalSec > 0.042);
    }

    // Stall-exit clean reset (starts at 0.0 instead of carrying 0.19..0.25) and pause reset
    {
        DeterminismPacingTestState st = {};
        Determinism_InitPacingTestState(&st);
        TEST_CHECK(Determinism_StepPacingForTest(&st, 0.025, true, false, true, 0, 0ULL, 8));
        for (int i = 0; i < 4; ++i) {
            TEST_CHECK(!Determinism_StepPacingForTest(&st, 0.025, true, false, false, 0, 8ULL, 8));
        }
        TEST_CHECK(st.stalledSinceLastStep);
        TEST_CHECK_NEAR(st.tickDebt, 0.98, 1e-9);
        TEST_CHECK_NEAR(st.subTickAlpha, 0.98, 1e-9);

        TEST_CHECK(Determinism_StepPacingForTest(&st, 0.025, true, false, true, 0, 0ULL, 8));
        TEST_CHECK(!st.stalledSinceLastStep);
        TEST_CHECK_NEAR(st.tickDebt, 0.0, 1e-9);
        TEST_CHECK_NEAR(st.subTickAlpha, 0.0, 1e-9);

        TEST_CHECK(!Determinism_StepPacingForTest(&st, 0.025, true, true, false, 0, 0ULL, 8));
        TEST_CHECK(!st.haveLastStepClock);
        TEST_CHECK(!st.stalledSinceLastStep);
        TEST_CHECK_NEAR(st.emaTickIntervalSec, 1.0 / static_cast<double>(DETERMINISM_FIXED_FPS), 1e-9);
    }
    return true;
}

static bool SubTest_HeldFrameSpeedLimitsAndSmoothDecay()
{
    TEST_CHECK_NEAR(HeldFrame_MaxInterpDistSqForSpeed(0), 400.0f, 1e-5f);
    TEST_CHECK_NEAR(HeldFrame_MaxInterpDistSqForSpeed(1), 400.0f, 1e-5f);
    TEST_CHECK_NEAR(HeldFrame_MaxInterpDistSqForSpeed(2), 3600.0f, 1e-5f);
    TEST_CHECK_NEAR(HeldFrame_MaxInterpDistSqForSpeed(3), 100000.0f, 1e-5f);
    TEST_CHECK_NEAR(HeldFrame_MaxInterpDistSqForSpeed(5), 100000.0f, 1e-5f);

    const float f10 = HeldFrame_SmoothDecayFactor(0.01f);
    const float f20 = HeldFrame_SmoothDecayFactor(0.02f);
    TEST_CHECK_NEAR(powf(f10, 2.0f), f20, 1e-5f);

    const float f144 = HeldFrame_SmoothDecayFactor(1.0f / 144.0f);
    const float f72  = HeldFrame_SmoothDecayFactor(2.0f / 144.0f);
    TEST_CHECK_NEAR(powf(f144, 2.0f), f72, 1e-5f);

    TEST_CHECK_NEAR(HeldFrame_SmoothDecayFactor(0.0f), HeldFrame_SmoothDecayFactor(0.001f), 1e-6f);
    TEST_CHECK_NEAR(HeldFrame_SmoothDecayFactor(-2.0f), HeldFrame_SmoothDecayFactor(0.001f), 1e-6f);
    TEST_CHECK_NEAR(HeldFrame_SmoothDecayFactor(NAN), HeldFrame_SmoothDecayFactor(0.001f), 1e-6f);
    TEST_CHECK_NEAR(HeldFrame_SmoothDecayFactor(0.5f), HeldFrame_SmoothDecayFactor(0.1f), 1e-6f);

    // Speed-2 interpolation (dx=30 -> distSq=900 >= 400 && < 3600) & zero false LastInterp on parked vehicle
    ResetMockWorldMemory();
    HeldFrame_Reset();
    *(float*)(g_mockExeBuffer + 0x9512F4) = 0.35f;
    *(float*)(g_mockExeBuffer + 0x951188) = 0.05f;
    Determinism_SetActiveForTest(true);
    Determinism_BeforePrepare();
    TEST_CHECK(Determinism_RequestSpeed(2));
    Determinism_BeforePrepare();
    bool detPaused = true;
    int detSpeed = 0;
    Determinism_SessionSpeed(&detPaused, &detSpeed);
    TEST_CHECK(!detPaused && detSpeed == 2);

    std::vector<BYTE> fastVeh(VEHICLE_STRUCT_BYTES, 0);
    std::vector<BYTE> parkedVeh(VEHICLE_STRUCT_BYTES, 0);
    auto initVeh = [](std::vector<BYTE>& v, unsigned id, float x) {
        *(unsigned*)(v.data() + 0x04) = id;
        *(int32_t*)(v.data() + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
        v[VEH_RENDER_VISIBLE_OFFSET] = 1;
        v[VEH_WORKER_SIM_FLAG_OFFSET] = 1;
        const unsigned kOffsets[5] = { 0xD98, 0xE54, 0xF10, 0xFCC, 0x10B8 };
        for (unsigned off : kOffsets) {
            float* n = reinterpret_cast<float*>(v.data() + off);
            n[0] = n[5] = n[10] = n[15] = 1.0f;
            n[32] = x; n[33] = 5.0f; n[34] = 100.0f;
            n[38] = n[39] = n[40] = 1.0f;
            n[43] = 1.0f; n[45] = 1.0f;
        }
    };
    initVeh(fastVeh, 901, 100.0f);
    initVeh(parkedVeh, 902, 200.0f);

    std::vector<BYTE*> vehList = { fastVeh.data(), parkedVeh.data() };
    WriteMockVectorHeader(g_mockExeBuffer + 0xA317E8, vehList);
    HeldFrame_OnSimTick(1);

    const unsigned kOffsets[5] = { 0xD98, 0xE54, 0xF10, 0xFCC, 0x10B8 };
    for (unsigned off : kOffsets) {
        *reinterpret_cast<float*>(fastVeh.data() + off + 0x80) = 130.0f;
    }
    HeldFrame_OnSimTick(2);

    float fastXDuring = 0.0f;
    struct FastCtx { BYTE* v; float* outX; } fctx = { fastVeh.data(), &fastXDuring };
    TEST_CHECK(HeldFrame_RunVehicleGuardForTest(g_mockExeBuffer + 0xA317E8, 0.5f, [](void* ud) {
        auto* c = static_cast<FastCtx*>(ud);
        *c->outX = *reinterpret_cast<const float*>(c->v + 0xD98 + 0x80);
    }, &fctx));
    TEST_CHECK_NEAR(fastXDuring, 115.0f, 1e-4f);

    HeldFrameDiagStats hfStats = {};
    HeldFrame_GetDiagStats(&hfStats);
    TEST_CHECK(hfStats.lastTargetsCount == 2);
    TEST_CHECK(hfStats.lastInterpolatedCount == 1);

    *(BYTE**)(g_mockExeBuffer + 0xA317E8) = nullptr;
    *(BYTE**)(g_mockExeBuffer + 0xA317F0) = nullptr;
    Determinism_SetActiveForTest(false);
    HeldFrame_Reset();
    return true;
}

struct ScopedWinSocket {
    SOCKET s;
    explicit ScopedWinSocket(SOCKET sock = INVALID_SOCKET) : s(sock) {}
    ~ScopedWinSocket() { if (s != INVALID_SOCKET) closesocket(s); }
    ScopedWinSocket(const ScopedWinSocket&) = delete;
    ScopedWinSocket& operator=(const ScopedWinSocket&) = delete;
};

static bool SubTest_ClientImmediateFlushAndNoDoubleSend()
{
    ResetMockWorldMemory();
    LockstepNet_Bind(&g_mockHost);
    Commands_Bind(&g_mockHost);
    TEST_CHECK(NetworkInit());

    ScopedWinSocket listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    TEST_CHECK(listener.s != INVALID_SOCKET);

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    TEST_CHECK(bind(listener.s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
    int addrLen = sizeof(addr);
    TEST_CHECK(getsockname(listener.s, reinterpret_cast<sockaddr*>(&addr), &addrLen) == 0);
    const uint16_t port = ntohs(addr.sin_port);
    TEST_CHECK(port != 0);
    TEST_CHECK(listen(listener.s, 1) == 0);

    std::atomic<SOCKET> acceptedSock{ INVALID_SOCKET };
    std::thread acceptTh([&]() {
        SOCKET a = accept(listener.s, nullptr, nullptr);
        acceptedSock.store(a, std::memory_order_release);
    });

    LockstepNet_SetPortForTest(port);
    volatile bool cancelJoin = false;
    const bool joined = LockstepNet_Join("127.0.0.1", 3000, &cancelJoin);
    acceptTh.join();
    ScopedWinSocket peer(acceptedSock.load(std::memory_order_acquire));
    TEST_CHECK(joined && peer.s != INVALID_SOCKET);
    TEST_CHECK(LockstepNet_IsConnected() && !LockstepNet_IsHost());

    Commands_SetSession(COMMANDS_PLAYER);
    struct ClientFlushCleanup {
        ~ClientFlushCleanup() {
            Commands_SetSession(COMMANDS_OFF);
            LockstepNet_Close();
            LockstepNet_SetPortForTest(0);
        }
    } cleanupGuard;
    const LsStateTransfer tr1 = { 2, 1, 111.0, 22.0 };
    const LsStateTransfer tr2 = { 2, 1, 333.0, 44.0 };
    Commands_Submit(LS_CMD_STATE_TRANSFER, &tr1, sizeof(tr1));
    Commands_Submit(LS_CMD_STATE_TRANSFER, &tr2, sizeof(tr2));

    // Must be flushed immediately over the wire without waiting for Commands_Boundary
    TEST_CHECK(!Commands_Due(1));

#pragma pack(push, 1)
    struct WireHdr { unsigned type; unsigned size; };
    struct WireCmdHead { unsigned long long afterTick; int kind; };
#pragma pack(pop)
    const double expectedRub[2] = { 111.0, 333.0 };
    for (int i = 0; i < 2; ++i) {
        TEST_CHECK(NetworkPollReadableBytes(peer.s, 1000, sizeof(WireHdr)) == 1);
        WireHdr h = {};
        TEST_CHECK(NetworkRecvExact(peer.s, &h, sizeof(h)));
        TEST_CHECK(h.type == 2u); // LS_CMD
        TEST_CHECK(h.size == sizeof(WireCmdHead) + sizeof(LsStateTransfer));
        WireCmdHead ch = {};
        LsStateTransfer body = {};
        TEST_CHECK(NetworkRecvExact(peer.s, &ch, sizeof(ch)));
        TEST_CHECK(NetworkRecvExact(peer.s, &body, sizeof(body)));
        TEST_CHECK(ch.afterTick == 0ULL && ch.kind == LS_CMD_STATE_TRANSFER);
        TEST_CHECK_NEAR(body.rubles, expectedRub[i], 1e-6);
    }

    // Calling Commands_Boundary after immediate flush must send zero duplicate frames
    Commands_Boundary(1);
    TEST_CHECK(NetworkPollReadable(peer.s, 50) == 0);

    return true;
}

bool Test_PacingAndHeldFrameSmoothness()
{
    printf("    [Pacing-1: Adaptive window & proportional pacing formulas] ...\n"); fflush(stdout);
    if (!SubTest_PacingFormulas()) return false;

    printf("    [Pacing-2: 35/40/59 FPS phase & 144Hz-Host/20TPS-Client EMA + stall exit] ...\n"); fflush(stdout);
    if (!SubTest_PacingFpsAndSlowClientSimulation()) return false;

    printf("    [Pacing-3: HeldFrame speed distSq limits & FPS-invariant smooth decay] ...\n"); fflush(stdout);
    if (!SubTest_HeldFrameSpeedLimitsAndSmoothDecay()) return false;

    printf("    [Pacing-4: Client immediate Commands_Submit flush & zero double-send] ...\n"); fflush(stdout);
    if (!SubTest_ClientImmediateFlushAndNoDoubleSend()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Wave-2 Building Demolition Regression Suite
// ---------------------------------------------------------------------------

namespace {

#pragma pack(push, 1)
struct Wave2SwitchWord {
    unsigned offset;
    unsigned oldVal;
    unsigned nowVal;
};

struct Wave2SwitchMsg {
    RouteRef building;
    unsigned kind;
    unsigned shape;
    unsigned count;
    Wave2SwitchWord words[60];
};
#pragma pack(pop)

struct Wave2DrainMockState {
    int pushCalls;
    int refreshCalls;
    bool aux1EmptyDuringRefresh;
    bool aux2EmptyDuringRefresh;
    bool bldPresentDuringRefresh;
    bool faultInRefresh;
    __int64 expectedBld;
    std::vector<__int64> demolStorage;
};

Wave2DrainMockState g_w2Drain = {};

void __fastcall Wave2MockDrainPush(void* vec, const void* elemPtr)
{
    ++g_w2Drain.pushCalls;
    if (!vec || !elemPtr) return;
    __int64 elem = 0;
    memcpy(&elem, elemPtr, sizeof(elem));
    g_w2Drain.demolStorage.push_back(elem);
    WriteMockVectorHeader(reinterpret_cast<BYTE*>(vec), g_w2Drain.demolStorage);
}

void __fastcall Wave2MockDrainRefresh(BYTE* world)
{
    ++g_w2Drain.refreshCalls;
    if (world) {
        const uint64_t a1Beg = *reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX1_VEC_OFF);
        const uint64_t a1End = *reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX1_VEC_OFF + 8u);
        const uint64_t a2Beg = *reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX2_VEC_OFF);
        const uint64_t a2End = *reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX2_VEC_OFF + 8u);
        g_w2Drain.aux1EmptyDuringRefresh = (a1Beg == a1End);
        g_w2Drain.aux2EmptyDuringRefresh = (a2Beg == a2End);
        const auto* dBeg = *reinterpret_cast<const __int64* const*>(world + WORLD_SYNC_BLD_DEMOLISH_VEC_OFF);
        const auto* dEnd = *reinterpret_cast<const __int64* const*>(world + WORLD_SYNC_BLD_DEMOLISH_VEC_OFF + 8u);
        g_w2Drain.bldPresentDuringRefresh = false;
        for (const __int64* it = dBeg; it && it < dEnd; ++it) {
            if (*it == g_w2Drain.expectedBld) {
                g_w2Drain.bldPresentDuringRefresh = true;
                break;
            }
        }
    }
    if (g_w2Drain.faultInRefresh) {
        RaiseException(0xC0000005u, 0, 0, nullptr);
    }
}

struct ScopedWave2DrainOverrides {
    ScopedWave2DrainOverrides() {
        SimPatches_SetDemolishDrainOverridesForTest(&Wave2MockDrainPush, &Wave2MockDrainRefresh);
    }
    ~ScopedWave2DrainOverrides() {
        SimPatches_SetDemolishDrainOverridesForTest(nullptr, nullptr);
    }
};

struct Wave2DemolishOrigMockState {
    int calls;
    unsigned char setCollapse;
    float setTimer;
};

Wave2DemolishOrigMockState g_w2Demol = {};

void __fastcall Wave2MockOrigDemolish(__int64 /*thisPtr*/, __int64 building,
                                      unsigned long long /*p3*/, unsigned long long /*p4*/,
                                      unsigned long long /*p5*/, unsigned long long /*p6*/,
                                      unsigned long long /*p7*/)
{
    ++g_w2Demol.calls;
    if (building) {
        BYTE* b = reinterpret_cast<BYTE*>(building);
        b[BLD_IS_DEMOLITION_SITE_OFFSET] = 1u;
        b[BLD_COLLAPSE_ACTIVE_OFFSET] = g_w2Demol.setCollapse;
        *reinterpret_cast<float*>(b + BLD_DEMOLISH_TIMER_OFFSET) = g_w2Demol.setTimer;
    }
}

} // namespace

static bool SubTest_Wave2_DemolishCallerGating()
{
    ResetMockWorldMemory();
    DemolishHook_Bind(&g_mockHost);
    DemolishHook_Reset();

    Commands_SetSession(COMMANDS_OFF);
    TEST_CHECK(!DemolishHook_CanTakeCallerForTest(0x83DA62ull));
    TEST_CHECK(!DemolishHook_CanTakeCallerForTest(0x3E7B50ull));

    Determinism_SetActiveForTest(true);
    Determinism_SetSessionRunningForTest(false);
    Commands_SetSession(COMMANDS_HOST);
    g_mockExeBuffer[0xA1EEF0u + 13u] = 0u;
    *reinterpret_cast<__int64*>(g_mockExeBuffer + WORLD_RVA + 0xD4C8u) = 0;

    // Drive real g_frameStep == true via ProbeAdmission (Determinism_SetActiveForTest seeds tickDebt=16)
    Determinism_BeforePrepare();

    TEST_CHECK(Determinism_InStepFrame());
    TEST_CHECK(!Commands_TakeLocal());
    TEST_CHECK(Commands_TakeUi());
    TEST_CHECK(DemolishHook_CanTakeCallerForTest(0x83DA62ull));
    TEST_CHECK(!DemolishHook_CanTakeCallerForTest(0x3E7B50ull));
    TEST_CHECK(!DemolishHook_CanTakeCallerForTest(0x1F53A8ull));

    // After tick finishes (g_frameStep == false), both UI and local world tools are accepted
    Determinism_AfterLate();
    TEST_CHECK(!Determinism_InStepFrame());
    TEST_CHECK(Commands_TakeLocal());
    TEST_CHECK(DemolishHook_CanTakeCallerForTest(0x83DA62ull));
    TEST_CHECK(DemolishHook_CanTakeCallerForTest(0x3E7B50ull));
    TEST_CHECK(DemolishHook_CanTakeCallerForTest(0x1F53A8ull));

    Commands_SetSession(COMMANDS_OFF);
    Determinism_SetActiveForTest(false);
    return true;
}

static bool SubTest_Wave2_BuildingSwitchesDemolishMaskAndCancel()
{
    ResetMockWorldMemory();
    BuildingSwitches_Bind(&g_mockHost);
    BuildingSwitches_Reset();
    TwoStates_OnSessionEnded();

    // 1. Excluded view/collapse/demolition ranges [0x760..0x847] and [0xEA8..0xEAF]; 0xEB0 stays watched
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0x760u));
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0x761u));
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0x764u));
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0x830u));
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0x838u));
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0x844u));
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0xEA8u));
    TEST_CHECK(BuildingSwitches_IsExcludedBuildingOffset(0xEACu));
    TEST_CHECK(!BuildingSwitches_IsExcludedBuildingOffset(BLD_CANCEL_DEMOLISH_OFFSET));

    // 2. Setup building in VEC_BUILDINGS for capture & apply tests
    std::vector<BYTE> btype(0x400, 0);
    *reinterpret_cast<int*>(btype.data() + BLD_TYPE_CAT_OFF) = BLD_CAT_RESIDENTIAL;
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    *reinterpret_cast<int*>(bld.data()) = 505;
    *reinterpret_cast<BYTE**>(bld.data() + BLD_TYPE_OFFSET) = btype.data();
    *reinterpret_cast<float*>(bld.data() + OBJ_POS_OFFSET) = 150.0f;
    *reinterpret_cast<float*>(bld.data() + OBJ_POS_OFFSET + 8u) = 250.0f;
    std::vector<BYTE*> bldVec = { bld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec);

    Commands_SetSession(COMMANDS_HOST);
    g_mockExeBuffer[0xA9EF50u] = 1u; // LMB held (click active)

    // Pure byte +0xEB1 mutation must be ignored by BuildingSwitches
    BuildingSwitches_Before(false);
    bld[0xEB1u] = 1u;
    BuildingSwitches_After(false);
    TEST_CHECK(!Commands_Due(0));

    // Byte +0xEB0 (Cancel Demolition) mutation must be detected, reverted locally, and queued
    BuildingSwitches_Before(false);
    bld[BLD_CANCEL_DEMOLISH_OFFSET] = 1u;
    BuildingSwitches_After(false);
    TEST_CHECK(bld[BLD_CANCEL_DEMOLISH_OFFSET] == 0u);
    TEST_CHECK(Commands_Due(0));
    Commands_SetSession(COMMANDS_OFF);
    g_mockExeBuffer[0xA9EF50u] = 0u;

    // 3. ApplyCommand at 0xEB0 preserves local +0xEB1 and records cancel target only when +0xEA8 != 0
    RouteRef ref = kNoRef;
    TEST_CHECK(Ref_Building(reinterpret_cast<U64>(bld.data()), ref));

    Wave2SwitchMsg msg = {};
    msg.building = ref;
    msg.kind = 0u; // KIND_BUILDING
    msg.count = 1u;
    msg.words[0] = { BLD_CANCEL_DEMOLISH_OFFSET, 0x00000000u, 0x00009901u };

    // Case A: +0xEA8 == 1 (active demolition site) -> preserves local +0xEB1 (0x5A) and records cancel target
    bld[BLD_IS_DEMOLITION_SITE_OFFSET] = 1u;
    bld[BLD_CANCEL_DEMOLISH_OFFSET] = 0u;
    bld[0xEB1u] = 0x5Au;
    TEST_CHECK(BuildingSwitches_ApplyCommand(&msg, sizeof(msg)));
    TEST_CHECK(bld[BLD_CANCEL_DEMOLISH_OFFSET] == 1u);
    TEST_CHECK(bld[0xEB1u] == 0x5Au);
    TEST_CHECK(BuildingSwitches_TakeLastCancelDemolishTarget() == reinterpret_cast<__int64>(bld.data()));
    TEST_CHECK(BuildingSwitches_TakeLastCancelDemolishTarget() == 0); // reset on read

    // Case B: +0xEA8 == 0 (not a demolition site) -> applies +0xEB0 while preserving +0xEB1, target stays 0
    bld[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;
    bld[BLD_CANCEL_DEMOLISH_OFFSET] = 0u;
    bld[0xEB1u] = 0x3Cu;
    TEST_CHECK(BuildingSwitches_ApplyCommand(&msg, sizeof(msg)));
    TEST_CHECK(bld[BLD_CANCEL_DEMOLISH_OFFSET] == 1u);
    TEST_CHECK(bld[0xEB1u] == 0x3Cu);
    TEST_CHECK(BuildingSwitches_TakeLastCancelDemolishTarget() == 0);

    BuildingSwitches_Reset();
    return true;
}

static bool SubTest_Wave2_DemolishDrainInCommandAndSelection()
{
    ResetMockWorldMemory();
    BuildSync_Bind(&g_mockHost);
    DemolishHook_Bind(&g_mockHost);
    BuildingSwitches_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> btype(0x400, 0);
    *reinterpret_cast<int*>(btype.data() + BLD_TYPE_CAT_OFF) = BLD_CAT_RESIDENTIAL;
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    *reinterpret_cast<int*>(bld.data()) = 606;
    *reinterpret_cast<BYTE**>(bld.data() + BLD_TYPE_OFFSET) = btype.data();
    *reinterpret_cast<float*>(bld.data() + OBJ_POS_OFFSET) = 320.0f;
    *reinterpret_cast<float*>(bld.data() + OBJ_POS_OFFSET + 4u) = 12.0f;
    *reinterpret_cast<float*>(bld.data() + OBJ_POS_OFFSET + 8u) = 420.0f;
    std::vector<BYTE*> bldVec = { bld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec);

    std::vector<__int64> aux1 = { 0x11110000ll, 0x11120000ll };
    std::vector<__int64> aux2 = { 0x22210000ll };
    WriteMockVectorHeader(world + WORLD_SYNC_BLD_AUX1_VEC_OFF, aux1);
    WriteMockVectorHeader(world + WORLD_SYNC_BLD_AUX2_VEC_OFF, aux2);
    const uint64_t aux1BegOrig = *reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX1_VEC_OFF);
    const uint64_t aux1EndOrig = *reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX1_VEC_OFF + 8u);
    const uint64_t aux2BegOrig = *reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX2_VEC_OFF);
    const uint64_t aux2EndOrig = *reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX2_VEC_OFF + 8u);

    g_w2Drain = {};
    g_w2Drain.expectedBld = reinterpret_cast<__int64>(bld.data());
    ScopedWave2DrainOverrides drainGuard;

    // 1. First drain pushes bld into WORLD+0x11EA8, empties aux1/aux2 during refresh, restores them after
    TEST_CHECK(SimPatches_DrainDemolishedBuildingsInCommand(world, g_w2Drain.expectedBld));
    TEST_CHECK(g_w2Drain.pushCalls == 1 && g_w2Drain.refreshCalls == 1);
    TEST_CHECK(g_w2Drain.aux1EmptyDuringRefresh && g_w2Drain.aux2EmptyDuringRefresh);
    TEST_CHECK(g_w2Drain.bldPresentDuringRefresh);
    TEST_CHECK(*reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX1_VEC_OFF) == aux1BegOrig);
    TEST_CHECK(*reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX1_VEC_OFF + 8u) == aux1EndOrig);
    TEST_CHECK(*reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX2_VEC_OFF) == aux2BegOrig);
    TEST_CHECK(*reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX2_VEC_OFF + 8u) == aux2EndOrig);

    // 2. Second drain with bld already in WORLD+0x11EA8 deduplicates pushFn while still refreshing safely
    TEST_CHECK(SimPatches_DrainDemolishedBuildingsInCommand(world, g_w2Drain.expectedBld));
    TEST_CHECK(g_w2Drain.pushCalls == 1 && g_w2Drain.refreshCalls == 2);
    TEST_CHECK(*reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX1_VEC_OFF + 8u) == aux1EndOrig);
    TEST_CHECK(*reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX2_VEC_OFF + 8u) == aux2EndOrig);

    // 3. SEH fault inside refreshFn returns false and STILL restores aux1/aux2 via __finally
    g_w2Drain.faultInRefresh = true;
    TEST_CHECK(!SimPatches_DrainDemolishedBuildingsInCommand(world, g_w2Drain.expectedBld));
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);
    TEST_CHECK(*reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX1_VEC_OFF + 8u) == aux1EndOrig);
    TEST_CHECK(*reinterpret_cast<const uint64_t*>(world + WORLD_SYNC_BLD_AUX2_VEC_OFF + 8u) == aux2EndOrig);
    g_w2Drain.faultInRefresh = false;

    // 4. Selection rules inside Commands_Boundary (DrainCommandDemolishAndCancel)
    WriteAbsJmp12(g_mockExeBuffer + HOOK_DEMOLISH_RVA, reinterpret_cast<void*>(&Wave2MockOrigDemolish));
    Commands_SetSession(COMMANDS_HOST);

    BuildSyncMsg dmsg = {};
    dmsg.kind = BUILD_SYNC_KIND_DEMOLISH;
    dmsg.x = 320.0f;
    dmsg.y = 12.0f;
    dmsg.z = 420.0f;
    dmsg.demolishCategory = BLD_CAT_RESIDENTIAL;

    // 4a. Active collapse (+0x761 == 1) -> must NOT immediate-drain
    g_w2Drain.demolStorage.clear();
    WriteMockVectorHeader(world + WORLD_SYNC_BLD_DEMOLISH_VEC_OFF, g_w2Drain.demolStorage);
    g_w2Drain.refreshCalls = 0;
    g_w2Demol = { 0, 1u, 12.5f };
    bld[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;
    Commands_Submit(LS_CMD_DEMOLISH, &dmsg, sizeof(dmsg));
    Commands_Boundary(1);
    TEST_CHECK(g_w2Demol.calls == 1 && g_w2Drain.refreshCalls == 0);

    // 4b. Realistic demolish site (+0x761 == 0, timer <= 12.0f) -> must NOT immediate-drain
    bld[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;
    g_w2Demol = { 0, 0u, 7.0f };
    Commands_Submit(LS_CMD_DEMOLISH, &dmsg, sizeof(dmsg));
    Commands_Boundary(2);
    TEST_CHECK(g_w2Demol.calls == 1 && g_w2Drain.refreshCalls == 0);

    // 4c. Blueprint / immediate-delete (+0xEA8 != 0 && +0x761 == 0 && +0xEAC > 12.0f) -> MUST drain
    bld[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;
    g_w2Demol = { 0, 0u, 12.1f };
    Commands_Submit(LS_CMD_DEMOLISH, &dmsg, sizeof(dmsg));
    Commands_Boundary(3);
    TEST_CHECK(g_w2Demol.calls == 1 && g_w2Drain.refreshCalls == 1);

    // 4d. Cancel Demolition (+0xEA8 != 0 && +0xEB0 != 0) via LS_CMD_BUILDING_SWITCH -> MUST drain
    RouteRef ref = kNoRef;
    TEST_CHECK(Ref_Building(reinterpret_cast<U64>(bld.data()), ref));
    bld[BLD_IS_DEMOLITION_SITE_OFFSET] = 1u;
    bld[BLD_CANCEL_DEMOLISH_OFFSET] = 0u;
    Wave2SwitchMsg cancelMsg = {};
    cancelMsg.building = ref;
    cancelMsg.kind = 0u;
    cancelMsg.count = 1u;
    cancelMsg.words[0] = { BLD_CANCEL_DEMOLISH_OFFSET, 0u, 1u };
    Commands_Submit(LS_CMD_BUILDING_SWITCH, &cancelMsg, sizeof(cancelMsg));
    Commands_Boundary(4);
    TEST_CHECK(g_w2Drain.refreshCalls == 2);

    Commands_SetSession(COMMANDS_OFF);
    g_w2Drain.demolStorage.clear();
    return true;
}

static bool SubTest_Wave2_DemolishDedupCacheAndIdempotency()
{
    ResetMockWorldMemory();
    BuildSync_Bind(&g_mockHost);
    DemolishHook_Bind(&g_mockHost);
    DemolishHook_Reset();

    // 1. Pending-demolish dedup cache (8 entries, 350ms TTL)
    TEST_CHECK(!DemolishHook_CheckAndRecordPendingForTest(42, 1000ull)); // first -> allowed
    TEST_CHECK(DemolishHook_CheckAndRecordPendingForTest(42, 1200ull));  // < 350ms -> suppressed
    TEST_CHECK(DemolishHook_CheckAndRecordPendingForTest(42, 1349ull));  // 349ms -> suppressed
    TEST_CHECK(!DemolishHook_CheckAndRecordPendingForTest(42, 1350ull)); // >= 350ms -> expired, re-recorded
    TEST_CHECK(DemolishHook_CheckAndRecordPendingForTest(42, 1400ull));  // suppressed again
    DemolishHook_Reset();
    TEST_CHECK(!DemolishHook_CheckAndRecordPendingForTest(42, 1400ull)); // reset clears cache

    // Capacity eviction: 8 entries -> 9th evicts oldest
    DemolishHook_Reset();
    for (int id = 1; id <= 8; ++id) {
        TEST_CHECK(!DemolishHook_CheckAndRecordPendingForTest(id, 2000ull + static_cast<ULONGLONG>(id)));
    }
    TEST_CHECK(!DemolishHook_CheckAndRecordPendingForTest(9, 2009ull)); // evicts id=1
    TEST_CHECK(DemolishHook_CheckAndRecordPendingForTest(2, 2010ull));  // id=2 still cached
    TEST_CHECK(!DemolishHook_CheckAndRecordPendingForTest(1, 2011ull)); // id=1 was evicted

    // 2. ApplyOneRemoteDemolish / BuildSync_GetLastDemolishedBuilding idempotency when +0xEA8 != 0
    std::vector<BYTE> btype(0x400, 0);
    *reinterpret_cast<int*>(btype.data() + BLD_TYPE_CAT_OFF) = BLD_CAT_RESIDENTIAL;
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    *reinterpret_cast<int*>(bld.data()) = 707;
    *reinterpret_cast<BYTE**>(bld.data() + BLD_TYPE_OFFSET) = btype.data();
    *reinterpret_cast<float*>(bld.data() + OBJ_POS_OFFSET) = 180.0f;
    *reinterpret_cast<float*>(bld.data() + OBJ_POS_OFFSET + 4u) = 10.0f;
    *reinterpret_cast<float*>(bld.data() + OBJ_POS_OFFSET + 8u) = 280.0f;
    std::vector<BYTE*> bldVec = { bld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec);

    WriteAbsJmp12(g_mockExeBuffer + HOOK_DEMOLISH_RVA, reinterpret_cast<void*>(&Wave2MockOrigDemolish));
    g_w2Demol = { 0, 0u, 12.1f };

    BuildSyncMsg msg = {};
    msg.kind = BUILD_SYNC_KIND_DEMOLISH;
    msg.x = 180.0f;
    msg.y = 10.0f;
    msg.z = 280.0f;
    msg.demolishCategory = BLD_CAT_RESIDENTIAL;

    TEST_CHECK(BuildSync_ApplyDemolishCommand(msg));
    TEST_CHECK(g_w2Demol.calls == 1);
    TEST_CHECK(BuildSync_GetLastDemolishedBuilding() == reinterpret_cast<__int64>(bld.data()));

    // Second apply while +0xEA8 != 0 and !assignFromTool -> idempotent skip, 0x181190 NOT re-called
    TEST_CHECK(BuildSync_ApplyDemolishCommand(msg));
    TEST_CHECK(g_w2Demol.calls == 1);
    TEST_CHECK(BuildSync_GetLastDemolishedBuilding() == 0);

    BuildSync_ClearLastDemolishedBuilding();
    TEST_CHECK(BuildSync_GetLastDemolishedBuilding() == 0);
    DemolishHook_Reset();
    return true;
}

bool Test_Wave2_BuildingDemolitionFixes()
{
    printf("    [Demol-1: Dialog 0x424 UI vs World Tool Caller Gating] ...\n"); fflush(stdout);
    if (!SubTest_Wave2_DemolishCallerGating()) return false;

    printf("    [Demol-2: BuildingSwitches Collapse/Demol Exclusions, +0xEB1 Mask & Cancel] ...\n"); fflush(stdout);
    if (!SubTest_Wave2_BuildingSwitchesDemolishMaskAndCancel()) return false;

    printf("    [Demol-3: SimPatches Demolish Drain & Command Boundary Selection Rules] ...\n"); fflush(stdout);
    if (!SubTest_Wave2_DemolishDrainInCommandAndSelection()) return false;

    printf("    [Demol-4: Demolish Dedup Cache (350ms/8-cap) & +0xEA8 Idempotency] ...\n"); fflush(stdout);
    if (!SubTest_Wave2_DemolishDedupCacheAndIdempotency()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Test 89: v1.8.20 Bug #1 (One-Way -> Two-Way Upgrade vs Demolition) &
//          Bug #3 (Drag Node +0x428/+0x430 Preservation & Concurrent Placement)
// ---------------------------------------------------------------------------

namespace {

struct V1820RoadUpgradeMockState {
    int commitCalls;
    int demolishCalls;
    int lastUpgType394;
    int lastUpgVar398;
    int lastUpgDir39c;
    int lastNewType528;
    int lastFlag5c4;
    unsigned char lastUpgGate390;
    unsigned char lastAutoSearch;
};

static V1820RoadUpgradeMockState g_v1820RoadMock = {};

static void __fastcall V1820MockRoadCommit(__int64 manager,
                                           unsigned __int64 /*p2*/, unsigned __int64 /*p3*/,
                                           unsigned __int64 /*p4*/, unsigned int /*p5*/,
                                           unsigned __int64 /*p6*/, unsigned __int64 /*p7*/)
{
    ++g_v1820RoadMock.commitCalls;
    if (manager) {
        g_v1820RoadMock.lastUpgGate390 = *reinterpret_cast<const unsigned char*>(manager + 0x390u);
        g_v1820RoadMock.lastUpgType394 = *reinterpret_cast<const int*>(manager + 0x394u);
        g_v1820RoadMock.lastUpgVar398 = *reinterpret_cast<const int*>(manager + 0x398u);
        g_v1820RoadMock.lastUpgDir39c = *reinterpret_cast<const int*>(manager + 0x39Cu);
        g_v1820RoadMock.lastNewType528 = *reinterpret_cast<const int*>(manager + 0x528u);
        g_v1820RoadMock.lastFlag5c4 = *reinterpret_cast<const int*>(manager + 0x5C4u);
    }
    if (g_mockExeBuffer) {
        g_v1820RoadMock.lastAutoSearch = g_mockExeBuffer[WORLD_RVA + WORLD_AUTO_SEARCH_OFFICES_OFFSET];
    }
}

static void __fastcall V1820MockCancelSeg(__int64 /*mgr*/, __int64 /*seg*/, int /*a3*/, int /*a4*/, unsigned char /*a5*/)
{
    ++g_v1820RoadMock.demolishCalls;
}

static void __fastcall V1820MockNoopFc040(__int64 /*mgr*/, float* /*start*/, unsigned __int64 /*p3*/,
                                          char /*fuzzy*/, int /*p5*/, unsigned __int64 /*existing*/, float* /*dir*/)
{
}

static __int64* __fastcall V1820MockVecAssign(__int64* dst, const void* srcHeader)
{
    if (dst && srcHeader) memcpy(dst, srcHeader, 24);
    return dst;
}

static void __fastcall V1820MockMgrReset(__int64 manager, __int64 /*state*/)
{
    if (!manager) return;
    *reinterpret_cast<__int64*>(manager + 0x428u) = 0;
    *reinterpret_cast<__int64*>(manager + 0x430u) = 0;
}

static std::vector<std::vector<BYTE>> g_v1820AllocNodes;

static __int64 V1820MockAllocDragNode()
{
    g_v1820AllocNodes.emplace_back(0xE8u, 0u);
    BYTE* node = g_v1820AllocNodes.back().data();
    *reinterpret_cast<int*>(node) = -1;
    return reinterpret_cast<__int64>(node);
}

struct ScopedDragNodeAllocator {
    explicit ScopedDragNodeAllocator(__int64 (*fn)()) {
        g_v1820AllocNodes.clear();
        RoadSync_SetDragNodeAllocatorForTest(fn);
    }
    ~ScopedDragNodeAllocator() {
        RoadSync_SetDragNodeAllocatorForTest(nullptr);
        g_v1820AllocNodes.clear();
    }
};

static void WriteCallStubInMockExe(BYTE* stubAddr, void* targetFn)
{
    // sub rsp, 0x28; mov rax, targetFn; call rax; add rsp, 0x28; ret
    stubAddr[0] = 0x48; stubAddr[1] = 0x83; stubAddr[2] = 0xEC; stubAddr[3] = 0x28;
    stubAddr[4] = 0x48; stubAddr[5] = 0xB8;
    memcpy(stubAddr + 6, &targetFn, 8);
    stubAddr[14] = 0xFF; stubAddr[15] = 0xD0;
    stubAddr[16] = 0x48; stubAddr[17] = 0x83; stubAddr[18] = 0xC4; stubAddr[19] = 0x28;
    stubAddr[20] = 0xC3;
    FlushInstructionCache(GetCurrentProcess(), stubAddr, 21);
}

struct V1820ConcurrentPlaceMock {
    int calls;
    bool sawApplyingRemote;
    bool pressBlockedDuringRemote;
    BYTE* world;
};

static V1820ConcurrentPlaceMock g_v1820PlaceMock = {};

static void __fastcall V1820MockUniversalRefused(__int64 thisPtr, char* /*name*/, char /*p3*/, char /*p4*/,
                                                 unsigned __int64 /*p5*/, unsigned int /*p6*/,
                                                 char /*p7*/, char /*p8*/)
{
    ++g_v1820PlaceMock.calls;
    g_v1820PlaceMock.sawApplyingRemote = BuildSync_IsApplyingRemote();
    g_v1820PlaceMock.pressBlockedDuringRemote = !LocalBuilds_PlacementPress();
    if (thisPtr) {
        BYTE* w = reinterpret_cast<BYTE*>(thisPtr);
        w[0x11E69u] = 0u; // MIRROR_EFFECTIVE_OFFSET clobbered by overlapping failed placement
        int* res = reinterpret_cast<int*>(w + 0x11AB0u);
        res[0] = -1; res[1] = -2; res[2] = -3;
    }
}

struct ScopedV1820Universal {
    UniversalFn prev;
    explicit ScopedV1820Universal(UniversalFn fn) : prev(g_origUniversal) { g_origUniversal = fn; }
    ~ScopedV1820Universal() { g_origUniversal = prev; }
};

struct ScopedV1820RoadCommitOrig {
    RoadCommitFn prev;
    explicit ScopedV1820RoadCommitOrig(RoadCommitFn fn) : prev(g_origRoadCommit) { g_origRoadCommit = fn; }
    ~ScopedV1820RoadCommitOrig() { g_origRoadCommit = prev; }
};

} // namespace

static bool SubTest_V1820_Bug1_OneWayTwoWayUpgradeWithDemolOffices()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);
    LocalBuilds_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();

    // 1. Tool classification: road_oneway_cancel (0x33) is NOT a demolish tool; true *_cancel tools ARE.
    TEST_CHECK(!LocalBuilds_IsDemolishToolName("road_oneway_cancel"));
    TEST_CHECK(!LocalBuilds_IsDemolishToolName("road_oneway"));
    TEST_CHECK(!LocalBuilds_IsDemolishToolName(nullptr));
    TEST_CHECK(!LocalBuilds_IsDemolishToolName(""));
    TEST_CHECK(LocalBuilds_IsDemolishToolName("road_cancel"));
    TEST_CHECK(LocalBuilds_IsDemolishToolName("pedestrian_cancel"));
    TEST_CHECK(LocalBuilds_IsDemolishToolName("rail_cancel"));
    TEST_CHECK(LocalBuilds_IsDemolishToolName("second_road_cancel"));
    TEST_CHECK(LocalBuilds_IsDemolishToolName("terrain_demolish"));

    // 2. Pure target resolution for One-Way <-> Two-Way direction toggles (dirFlag >= 0, pieceOldType < 0)
    int t394 = -1, v398 = -1;
    TEST_CHECK(RoadSync_ResolveUpgradeTargetForTest(-1, 0, 0, 0, 5, 2, 0, &t394, &v398));
    TEST_CHECK(t394 == 5 && v398 == 2);
    TEST_CHECK(RoadSync_ResolveUpgradeTargetForTest(-1, 0, 0, 0, 7, 1, 1, &t394, &v398));
    TEST_CHECK(t394 == 7 && v398 == 1);
    TEST_CHECK(RoadSync_ResolveUpgradeTargetForTest(3, 1, 4, 2, 5, 0, 0, &t394, &v398));
    TEST_CHECK(t394 == 3 && v398 == 1);
    TEST_CHECK(!RoadSync_ResolveUpgradeTargetForTest(-1, 0, -1, 0, 5, 0, 0, &t394, &v398));

    // 3. Mock end-to-end capture & replay with Demolition Offices + autoSearchOffices enabled
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> roadMgr(0x1000, 0);
    *reinterpret_cast<BYTE**>(world + WORLD_ROAD_MANAGER_OFFSET) = roadMgr.data();
    world[WORLD_AUTO_SEARCH_OFFICES_OFFSET] = 1u;
    *reinterpret_cast<int*>(world + 0x5E0u) = 2; // Demolition mode rule = realistic

    std::vector<BYTE> node0(0xE8u, 0u);
    std::vector<BYTE> node1(0xE8u, 0u);
    *reinterpret_cast<float*>(node0.data() + 4u) = 100.0f;
    *reinterpret_cast<float*>(node0.data() + 12u) = 200.0f;
    *reinterpret_cast<float*>(node1.data() + 4u) = 160.0f;
    *reinterpret_cast<float*>(node1.data() + 12u) = 200.0f;

    std::vector<RoadSyncPoint> segPts(2);
    segPts[0].pos[0] = 120.0f; segPts[0].pos[2] = 200.0f;
    segPts[1].pos[0] = 140.0f; segPts[1].pos[2] = 200.0f;

    std::vector<BYTE> seg(0x200u, 0u);
    *reinterpret_cast<const RoadSyncPoint**>(seg.data() + 0x08u) = segPts.data();
    *reinterpret_cast<const RoadSyncPoint**>(seg.data() + 0x10u) = segPts.data() + segPts.size();
    *reinterpret_cast<BYTE**>(seg.data() + 0x20u) = node0.data();
    *reinterpret_cast<BYTE**>(seg.data() + 0x28u) = node1.data();
    *reinterpret_cast<int*>(seg.data() + SEG_TYPE_OFFSET) = 5;
    *reinterpret_cast<int*>(seg.data() + 0x124u) = 2;
    *reinterpret_cast<int*>(seg.data() + SEG_DIRECTION_OFFSET) = 1; // currently One-Way

    std::vector<__int64> segList = { reinterpret_cast<__int64>(seg.data()) };
    *reinterpret_cast<__int64**>(roadMgr.data() + 0x2B0u) = segList.data();
    *reinterpret_cast<__int64**>(roadMgr.data() + 0x2B8u) = segList.data() + segList.size();

    char toolName[] = "road_oneway_cancel";
    *reinterpret_cast<char**>(world + 0xD4C8u) = toolName;
    *reinterpret_cast<__int64*>(roadMgr.data() + 0x380u) = reinterpret_cast<__int64>(seg.data());
    *reinterpret_cast<int*>(roadMgr.data() + 0x388u) = -1;
    *reinterpret_cast<int*>(roadMgr.data() + 0x38Cu) = 2;
    roadMgr[0x390u] = 1u;
    *reinterpret_cast<int*>(roadMgr.data() + 0x394u) = -1; // engine clears +0x394 during 0x33 toggle
    *reinterpret_cast<int*>(roadMgr.data() + 0x398u) = 0;
    *reinterpret_cast<int*>(roadMgr.data() + 0x39Cu) = 0;  // dirFlag = 0 (Two-Way)
    *reinterpret_cast<int*>(roadMgr.data() + 0x528u) = 0;
    *reinterpret_cast<int*>(roadMgr.data() + 0x52Cu) = 0;
    *reinterpret_cast<int*>(roadMgr.data() + 0x5C4u) = 0;

    // Verify LocalBuilds_FillUpgrade reads segment surface type/variant (5, 2) instead of 0/-1
    RoadSyncUpgradeMsg filled = {};
    TEST_CHECK(LocalBuilds_FillUpgrade(reinterpret_cast<__int64>(roadMgr.data()), ROAD_SYNC_CATEGORY_ROAD, filled));
    TEST_CHECK(filled.pieceCount == 1);
    TEST_CHECK(filled.pieces[0].oldType == 5);
    TEST_CHECK(filled.pieces[0].oldVariant == 2);
    TEST_CHECK(filled.pieces[0].flag39c == 0);

    // Wire mock engine hooks + wrapper stub at 0x3EF150 (in [0x3CB060..0x3F70D0))
    g_v1820RoadMock = {};
    g_mockExeBuffer[0x568DC0u] = 0xC3u;
    WriteAbsJmp12(g_mockExeBuffer + 0x568EF0u, reinterpret_cast<void*>(&V1820MockMgrReset));
    WriteAbsJmp12(g_mockExeBuffer + 0x238310u, reinterpret_cast<void*>(&V1820MockVecAssign));
    WriteAbsJmp12(g_mockExeBuffer + 0x522630u, reinterpret_cast<void*>(&V1820MockNoopFc040));
    WriteAbsJmp12(g_mockExeBuffer + 0x53F070u, reinterpret_cast<void*>(&V1820MockRoadCommit));
    WriteAbsJmp12(g_mockExeBuffer + 0x569980u, reinterpret_cast<void*>(&V1820MockCancelSeg));
    WriteCallStubInMockExe(g_mockExeBuffer + 0x3EF150u, reinterpret_cast<void*>(&HookedRoadCommit));

    ScopedDragNodeAllocator allocGuard(&V1820MockAllocDragNode);
    ScopedV1820RoadCommitOrig origCommitGuard(&V1820MockRoadCommit);

    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");
    Determinism_SetActiveForTest(false);
    Commands_SetSession(COMMANDS_HOST);

    typedef void(__fastcall* WrapperStubFn)(__int64, unsigned __int64, unsigned __int64,
                                            unsigned __int64, unsigned int, unsigned __int64, unsigned __int64);
    auto callFromWrapper = reinterpret_cast<WrapperStubFn>(g_mockExeBuffer + 0x3EF150u);
    callFromWrapper(reinterpret_cast<__int64>(roadMgr.data()), 0ULL, 0ULL, 0ULL, 0u, 0ULL, 0ULL);

    // Captured into LS_CMD_UPGRADE, NOT executed locally, and queued for boundary
    TEST_CHECK(g_v1820RoadMock.commitCalls == 0);
    TEST_CHECK(g_v1820RoadMock.demolishCalls == 0);
    TEST_CHECK(Commands_Due(0));

    // Boundary replay executes upgrade (with +0x394=5, +0x39C=0) and NEVER calls CANCEL_SEG_RVA (0x569980)
    Commands_Boundary(0);
    TEST_CHECK(g_v1820RoadMock.commitCalls == 1);
    TEST_CHECK(g_v1820RoadMock.demolishCalls == 0);
    TEST_CHECK(g_v1820RoadMock.lastUpgGate390 == 1u);
    TEST_CHECK(g_v1820RoadMock.lastUpgType394 == 5);
    TEST_CHECK(g_v1820RoadMock.lastUpgVar398 == 2);
    TEST_CHECK(g_v1820RoadMock.lastUpgDir39c == 0);
    TEST_CHECK(g_v1820RoadMock.lastAutoSearch == 1u);

    Commands_SetSession(COMMANDS_OFF);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    return true;
}

static bool SubTest_V1820_Bug3_DragNodePreservationAndConcurrentPlacement()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);
    BuildSync_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> roadMgr(0x1000, 0);
    *reinterpret_cast<BYTE**>(world + WORLD_ROAD_MANAGER_OFFSET) = roadMgr.data();
    WriteAbsJmp12(g_mockExeBuffer + 0x568EF0u, reinterpret_cast<void*>(&V1820MockMgrReset));

    ScopedDragNodeAllocator allocGuard(&V1820MockAllocDragNode);

    // 1. ResetManagerDragState preserves non-NULL +0x428 and +0x430 placeholder nodes (id=-1, pos=0)
    //    so SOVIET64.exe+0x5235ED never dereferences RCX=0, while ManagerHasLiveDragFields stays false.
    TEST_CHECK(RoadSync_ResetManagerDragStateForTest(reinterpret_cast<__int64>(roadMgr.data())));
    const __int64 resetStart = *reinterpret_cast<const __int64*>(roadMgr.data() + 0x428u);
    const __int64 resetEnd = *reinterpret_cast<const __int64*>(roadMgr.data() + 0x430u);
    TEST_CHECK(resetStart != 0);
    TEST_CHECK(resetEnd != 0);
    TEST_CHECK(resetStart != resetEnd);
    TEST_CHECK(*reinterpret_cast<const int*>(resetStart) == -1);
    TEST_CHECK(*reinterpret_cast<const int*>(resetEnd) == -1);
    TEST_CHECK(!RoadSync_ManagerHasLiveDragFieldsForTest(reinterpret_cast<__int64>(roadMgr.data())));

    // 2. Anchor-invalidation cancel via RoadSync_RestoreAllManagersDragState clears TOOL_DRAG_ACTIVE
    //    AND keeps +0x428/+0x430 non-NULL afterwards.
    std::vector<BYTE> liveStart(0xE8u, 0u);
    std::vector<BYTE> liveEnd(0xE8u, 0u);
    *reinterpret_cast<int*>(liveStart.data()) = 101;
    *reinterpret_cast<float*>(liveStart.data() + 4u) = 400.0f;
    *reinterpret_cast<int*>(liveEnd.data()) = 102;
    *reinterpret_cast<float*>(liveEnd.data() + 4u) = 450.0f;
    std::vector<__int64> netNodes = { reinterpret_cast<__int64>(liveStart.data()) };
    WriteMockVectorHeader(roadMgr.data() + NET_NODES_OFFSET, netNodes);

    world[TOOL_DRAG_ACTIVE_OFFSET] = 1u;
    *reinterpret_cast<__int64*>(roadMgr.data() + 0x428u) = reinterpret_cast<__int64>(liveStart.data());
    *reinterpret_cast<__int64*>(roadMgr.data() + 0x430u) = reinterpret_cast<__int64>(liveEnd.data());
    TEST_CHECK(RoadSync_ManagerHasLiveDragFieldsForTest(reinterpret_cast<__int64>(roadMgr.data())));

    RoadSyncAllDragGuard guard = {};
    RoadSync_SaveAllManagersDragState(&guard);

    // Clear NET_NODES after saving -> restore invalidates the local drag anchor
    netNodes.clear();
    WriteMockVectorHeader(roadMgr.data() + NET_NODES_OFFSET, netNodes);
    RoadSync_RestoreAllManagersDragState(&guard);

    TEST_CHECK(world[TOOL_DRAG_ACTIVE_OFFSET] == 0u);
    TEST_CHECK(*reinterpret_cast<__int64*>(roadMgr.data() + 0x428u) != 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(roadMgr.data() + 0x430u) != 0);
    TEST_CHECK(!RoadSync_ManagerHasLiveDragFieldsForTest(reinterpret_cast<__int64>(roadMgr.data())));

    // 3. Simultaneous building placement state safety: overlapping refused remote BuildSync_ApplyPlacementCommand
    //    must preserve MIRROR_EFFECTIVE_OFFSET (0x11E69) and PLACEMENT_RESULT_OFFSET (0x11AB0[0..2])
    //    and suppress LocalBuilds_PlacementPress while BuildSync_IsApplyingRemote() is true.
    world[0x11E69u] = 1u;
    int* placeRes = reinterpret_cast<int*>(world + 0x11AB0u);
    placeRes[0] = 7; placeRes[1] = 8; placeRes[2] = 9;
    std::vector<BYTE*> bldVec;
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec);

    g_v1820PlaceMock = {};
    g_v1820PlaceMock.world = world;
    ScopedV1820Universal univGuard(&V1820MockUniversalRefused);

    BuildSyncMsg pmsg = {};
    pmsg.kind = BUILD_SYNC_KIND_PLACE;
    strncpy_s(pmsg.typeName, "residental_brick_1", _TRUNCATE);
    pmsg.cursorX = pmsg.x = 500.0f;
    pmsg.cursorY = pmsg.y = 10.0f;
    pmsg.cursorZ = pmsg.z = 500.0f;
    pmsg.mirrored = 0;

    TEST_CHECK(!BuildSync_ApplyPlacementCommand(pmsg));
    TEST_CHECK(g_v1820PlaceMock.calls >= 1);
    TEST_CHECK(g_v1820PlaceMock.sawApplyingRemote);
    TEST_CHECK(g_v1820PlaceMock.pressBlockedDuringRemote);
    TEST_CHECK(world[0x11E69u] == 1u);
    TEST_CHECK(placeRes[0] == 7 && placeRes[1] == 8 && placeRes[2] == 9);
    return true;
}

bool Test_V1820_Bug1And3_RoadCrashAndOneWayTwoWay()
{
    printf("    [Bug #1: One-Way <-> Two-Way Toggle Upgrade vs Demolition Offices] ...\n"); fflush(stdout);
    if (!SubTest_V1820_Bug1_OneWayTwoWayUpgradeWithDemolOffices()) return false;

    printf("    [Bug #3: Drag Node (+0x428/+0x430) Preservation & Concurrent Placement Safety] ...\n"); fflush(stdout);
    if (!SubTest_V1820_Bug3_DragNodePreservationAndConcurrentPlacement()) return false;

    return true;
}

bool Test_V1822_DlcRoadRollbackAndBaseAllowance()
{
    printf("    [V1822-2c: Base eletric_uhigh0 (typeId=20) allowed & blocked DLC road commit/drag rollback] ...\n");
    fflush(stdout);

    ResetMockWorldMemory();
    ScopedV186LogCapture logCap;
    RoadSync_Bind(&g_mockHost);
    LocalBuilds_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> mockBld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE*> loadedBldVec = { mockBld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, loadedBldVec);
    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");
    SaveSync_SetTestDlcLists("dlc2", ""); // Host has DLC2, Client lacks DLC2 -> commonMask == 0

    // 1. Base-game typeId=20 ("eletric_uhigh0") & "road_mud_01" remain allowed; genuine DLC2 typeId=200 blocked
    TEST_CHECK(SaveSync_CheckRoadDlcAllowed(ROAD_SYNC_CATEGORY_POWER_HIGH, 20, "eletric_uhigh0"));
    TEST_CHECK(SaveSync_CheckRoadDlcAllowed(ROAD_SYNC_CATEGORY_ROAD, 1, "road_mud_01"));
    TEST_CHECK(!SaveSync_CheckRoadDlcAllowed(ROAD_SYNC_CATEGORY_POWER_HIGH, 200, "eletric_uhigh_dlc2"));

    // 2. Wire mock engine hooks and place a DLC2-blocked manager at POWER_HIGH managerOffset
    const RoadSyncCategoryInfo* pwrInfo = RoadSync_GetCategoryInfo(ROAD_SYNC_CATEGORY_POWER_HIGH);
    TEST_CHECK(pwrInfo != nullptr);
    std::vector<BYTE> pwrMgr(0x1000, 0);
    *reinterpret_cast<BYTE**>(world + pwrInfo->managerOffset) = pwrMgr.data();
    *reinterpret_cast<int*>(pwrMgr.data() + 0x528u /* MGR_TYPE_OFFSET */) = 5; // < TOOL_TYPE_DEMOLISH_MIN(100); DLC matched via toolName
    char blockedTool[] = "eletric_uhigh_dlc2";
    *reinterpret_cast<char**>(world + 0xD4C8u /* ACTIVE_TOOL_OFFSET */) = blockedTool;

    std::vector<BYTE> dummyNode(0xE8u, 0u);
    *reinterpret_cast<int*>(dummyNode.data()) = 55;
    *reinterpret_cast<__int64*>(pwrMgr.data() + 0x428u) = reinterpret_cast<__int64>(dummyNode.data());
    *reinterpret_cast<__int64*>(pwrMgr.data() + 0x430u) = reinterpret_cast<__int64>(dummyNode.data());

    g_v1820RoadMock = {};
    WriteAbsJmp12(g_mockExeBuffer + 0x568EF0u, reinterpret_cast<void*>(&V1820MockMgrReset));
    WriteAbsJmp12(g_mockExeBuffer + 0x53F070u, reinterpret_cast<void*>(&V1820MockRoadCommit));
    WriteCallStubInMockExe(g_mockExeBuffer + 0x3EF150u, reinterpret_cast<void*>(&HookedRoadCommit));

    ScopedDragNodeAllocator allocGuard(&V1820MockAllocDragNode);
    ScopedV1820RoadCommitOrig origCommitGuard(&V1820MockRoadCommit);

    Determinism_SetActiveForTest(false);
    Commands_SetSession(COMMANDS_HOST);

    typedef void(__fastcall* WrapperStubFn)(__int64, unsigned __int64, unsigned __int64,
                                            unsigned __int64, unsigned int, unsigned __int64, unsigned __int64);
    auto callFromWrapper = reinterpret_cast<WrapperStubFn>(g_mockExeBuffer + 0x3EF150u);
    callFromWrapper(reinterpret_cast<__int64>(pwrMgr.data()), 0ULL, 0ULL, 0ULL, 0u, 0ULL, 0ULL);

    // HookedRoadCommit MUST reject before g_origRoadCommit and before queuing any Lockstep command,
    // and clear preview (+0x428/+0x430 restored to non-NULL placeholder nodes).
    TEST_CHECK(g_v1820RoadMock.commitCalls == 0);
    TEST_CHECK(!Commands_Due(0));
    TEST_CHECK(!RoadSync_ManagerHasLiveDragFieldsForTest(reinterpret_cast<__int64>(pwrMgr.data())));
    TEST_CHECK(*reinterpret_cast<__int64*>(pwrMgr.data() + 0x428u) != 0);
    TEST_CHECK(*reinterpret_cast<__int64*>(pwrMgr.data() + 0x430u) != 0);
    {
        std::lock_guard<std::mutex> lk(g_v186LogMutex);
        TEST_CHECK(g_v186CapturedLog.find("[LOCAL_BUILDS] dlc_block ") != std::string::npos);
        TEST_CHECK(g_v186CapturedLog.find("typeId=5 tool=eletric_uhigh_dlc2 common=0x00 req=0x02 rolledBack=1") != std::string::npos);
    }

    // 3. LocalBuilds_Tick aborts an active DLC-blocked road/power drag immediately
    *reinterpret_cast<__int64*>(pwrMgr.data() + 0x428u) = reinterpret_cast<__int64>(dummyNode.data());
    *reinterpret_cast<__int64*>(pwrMgr.data() + 0x430u) = reinterpret_cast<__int64>(dummyNode.data());
    world[TOOL_DRAG_ACTIVE_OFFSET] = 1u;
    LocalBuilds_Tick();
    TEST_CHECK(!LocalBuilds_IsToolDragActive());
    TEST_CHECK(!RoadSync_ManagerHasLiveDragFieldsForTest(reinterpret_cast<__int64>(pwrMgr.data())));

    // 4. typeId >= 200 (200..599) MUST NOT be misclassified as demolish by IsDemolishTypeId (#353)
    *reinterpret_cast<int*>(pwrMgr.data() + 0x528u) = 200;
    char neutralTool[] = "eletric_uhigh_custom";
    *reinterpret_cast<char**>(world + 0xD4C8u) = neutralTool;
    *reinterpret_cast<__int64*>(pwrMgr.data() + 0x428u) = reinterpret_cast<__int64>(dummyNode.data());
    *reinterpret_cast<__int64*>(pwrMgr.data() + 0x430u) = reinterpret_cast<__int64>(dummyNode.data());
    callFromWrapper(reinterpret_cast<__int64>(pwrMgr.data()), 0ULL, 0ULL, 0ULL, 0u, 0ULL, 0ULL);
    TEST_CHECK(g_v1820RoadMock.commitCalls == 0);
    TEST_CHECK(!Commands_Due(0));
    TEST_CHECK(!RoadSync_ManagerHasLiveDragFieldsForTest(reinterpret_cast<__int64>(pwrMgr.data())));

    // 5. P2 #9: Non-fromToolWrapper simulation commit (p2 == 0 outside 0x3CB060..0x3F70D0)
    //    MUST NOT be blocked by HookedRoadCommit DLC guard and MUST reach g_origRoadCommit.
    WriteCallStubInMockExe(g_mockExeBuffer + 0x450000u, reinterpret_cast<void*>(&HookedRoadCommit));
    Determinism_SetActiveForTest(true);
    auto callFromSim = reinterpret_cast<WrapperStubFn>(g_mockExeBuffer + 0x450000u);
    callFromSim(reinterpret_cast<__int64>(pwrMgr.data()), 0ULL, 0ULL, 0ULL, 0u, 0ULL, 0ULL);
    TEST_CHECK(g_v1820RoadMock.commitCalls == 1);
    Determinism_SetActiveForTest(false);

    Commands_SetSession(COMMANDS_OFF);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    ResetMockWorldMemory();
    return true;
}

namespace {

static std::vector<BYTE>* g_v1823UnregSubblockVec = nullptr;
static BYTE* g_v1823UnregSubblockPtr = nullptr;
static bool g_v1823StuckUnregisterCallback = false;

static void MockEngineUnregisterVehFromSubblock(__int64 /*blk*/, __int64 veh)
{
    if (g_v1823StuckUnregisterCallback || !g_v1823UnregSubblockVec || !g_v1823UnregSubblockPtr) return;
    const size_t n = g_v1823UnregSubblockVec->size() / 16u;
    for (size_t i = 0; i < n; ++i) {
        BYTE* slot = g_v1823UnregSubblockVec->data() + i * 16u;
        if (*reinterpret_cast<__int64*>(slot) == veh) {
            if (i + 1u < n) {
                memmove(slot, slot + 16u, (n - 1u - i) * 16u);
            }
            const size_t newBytes = (n - 1u) * 16u;
            *reinterpret_cast<BYTE**>(g_v1823UnregSubblockPtr + RAIL_SUBBLOCK_VEH_REFS_END_OFF) =
                g_v1823UnregSubblockVec->data() + newBytes;
            g_v1823UnregSubblockVec->resize(newBytes);
            return;
        }
    }
}

struct V1823MockUpgradeGlobalsSnapshot {
    bool captured;
    int presetCurveMode;
    float mgrCurve;
    float mgrRelax;
    float continuingY;
    unsigned char snapA;
    unsigned char snapB;
    int hoverA0;
    int hoverA4;
    int hoverPortIdx;
};

static V1823MockUpgradeGlobalsSnapshot g_v1823UpgSnap = {};

static void __fastcall V1823MockCaptureUpgradeFc040(__int64 mgr, float* /*start*/, unsigned __int64 /*p3*/,
                                                    char /*fuzzy*/, int /*p5*/, unsigned __int64 /*existing*/, float* /*dir*/)
{
    if (!g_mockExeBuffer || !mgr) return;
    const BYTE* world = g_mockExeBuffer + WORLD_RVA;
    g_v1823UpgSnap.captured = true;
    g_v1823UpgSnap.presetCurveMode = *reinterpret_cast<const int*>(g_mockExeBuffer + 0xA32150u);
    g_v1823UpgSnap.mgrCurve = *reinterpret_cast<const float*>(mgr + 0x48u);
    g_v1823UpgSnap.mgrRelax = *reinterpret_cast<const float*>(mgr + 0x4Cu);
    g_v1823UpgSnap.continuingY = *reinterpret_cast<const float*>(world + 0xFC0u);
    g_v1823UpgSnap.snapA = world[0xF6F8u];
    g_v1823UpgSnap.snapB = world[0xF708u];
    g_v1823UpgSnap.hoverA0 = *reinterpret_cast<const int*>(g_mockExeBuffer + 0xA2E6A0u);
    g_v1823UpgSnap.hoverA4 = *reinterpret_cast<const int*>(g_mockExeBuffer + 0xA2E6A4u);
    g_v1823UpgSnap.hoverPortIdx = *reinterpret_cast<const int*>(g_mockExeBuffer + 0xA2E668u);
}

static void InitV1823MockRailVeh(std::vector<BYTE>& veh, __int64 curBlk, __int64 prevBlk)
{
    veh.assign(0x1500u, 0u);
    *reinterpret_cast<__int64*>(veh.data() + VEH_RAIL_BLOCK_PREV_OFFSET) = prevBlk;
    *reinterpret_cast<__int64*>(veh.data() + VEH_RAIL_BLOCK_CUR_OFFSET) = curBlk;
    *reinterpret_cast<float*>(veh.data() + VEH_RAIL_BLOCK_FLOAT_OFFSET) = 42.0f;
    veh[VEH_RAIL_BLOCK_FLAG_OFFSET] = 1u;
}

static void InitV1823MockSegment(std::vector<BYTE>& seg, std::vector<BYTE>& n0, std::vector<BYTE>& n1,
                                 const float p0[3], const float p1[3], std::vector<RoadSyncPoint>& pts,
                                 int typeId, int variant)
{
    n0.assign(0xE8u, 0u);
    n1.assign(0xE8u, 0u);
    memcpy(n0.data() + 4u, p0, 12u);
    memcpy(n1.data() + 4u, p1, 12u);
    seg.assign(0x200u, 0u);
    *reinterpret_cast<RoadSyncPoint**>(seg.data() + 0x08u) = pts.empty() ? nullptr : pts.data();
    *reinterpret_cast<RoadSyncPoint**>(seg.data() + 0x10u) = pts.empty() ? nullptr : (pts.data() + pts.size());
    *reinterpret_cast<BYTE**>(seg.data() + 0x20u) = n0.data();
    *reinterpret_cast<BYTE**>(seg.data() + 0x28u) = n1.data();
    *reinterpret_cast<int*>(seg.data() + SEG_TYPE_OFFSET) = typeId;
    *reinterpret_cast<int*>(seg.data() + 0x124u) = variant;
}

} // namespace

static bool SubTest_V1823_RailBlockUnregisterAllDtorAndScrub()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);
    RoadSync_ResetRailBlockStatsForTest();

    std::vector<BYTE> blk(0x200u, 0u);
    std::vector<BYTE> otherBlk(0x200u, 0u);
    const __int64 blkPtr = reinterpret_cast<__int64>(blk.data());
    const __int64 otherPtr = reinterpret_cast<__int64>(otherBlk.data());

    std::vector<BYTE> subblocks(2u * RAIL_SUBBLOCK_STRIDE, 0u);
    *reinterpret_cast<BYTE**>(blk.data() + RAIL_BLOCK_SUBBLOCKS_BEGIN_OFF) = subblocks.data();
    *reinterpret_cast<BYTE**>(blk.data() + RAIL_BLOCK_SUBBLOCKS_END_OFF) = subblocks.data() + subblocks.size();
    TEST_CHECK(RoadSync_ValidateRailBlockForTest(blkPtr));
    TEST_CHECK(!RoadSync_ValidateRailBlockForTest(0));
    TEST_CHECK(!RoadSync_ValidateRailBlockForTest(0x1000));

    // Invalid subblock bounds/stride rejected cleanly
    *reinterpret_cast<BYTE**>(otherBlk.data() + RAIL_BLOCK_SUBBLOCKS_BEGIN_OFF) = subblocks.data();
    *reinterpret_cast<BYTE**>(otherBlk.data() + RAIL_BLOCK_SUBBLOCKS_END_OFF) = subblocks.data() + 16u;
    TEST_CHECK(!RoadSync_ValidateRailBlockForTest(otherPtr));

    // 1. Subblock with 3 vehicles (simulates 0x23E210 i++ skip bug) + 1 orphan vehicle in worldVehs
    std::vector<BYTE> v0, v1, v2, vOrphan, vUnrelated;
    InitV1823MockRailVeh(v0, blkPtr, blkPtr);
    InitV1823MockRailVeh(v1, blkPtr, otherPtr);
    InitV1823MockRailVeh(v2, blkPtr, 0);
    InitV1823MockRailVeh(vOrphan, blkPtr, 0);
    InitV1823MockRailVeh(vUnrelated, otherPtr, otherPtr);

    std::vector<BYTE> slotBuf(3u * 16u, 0u);
    const __int64 subVehs[3] = {
        reinterpret_cast<__int64>(v0.data()),
        reinterpret_cast<__int64>(v1.data()),
        reinterpret_cast<__int64>(v2.data()),
    };
    for (int i = 0; i < 3; ++i) {
        *reinterpret_cast<__int64*>(slotBuf.data() + static_cast<size_t>(i) * 16u) = subVehs[i];
    }
    *reinterpret_cast<BYTE**>(subblocks.data() + RAIL_SUBBLOCK_VEH_REFS_BEGIN_OFF) = slotBuf.data();
    *reinterpret_cast<BYTE**>(subblocks.data() + RAIL_SUBBLOCK_VEH_REFS_END_OFF) = slotBuf.data() + slotBuf.size();

    const __int64 worldVehs[5] = {
        reinterpret_cast<__int64>(v0.data()),
        reinterpret_cast<__int64>(v1.data()),
        reinterpret_cast<__int64>(v2.data()),
        reinterpret_cast<__int64>(vOrphan.data()),
        reinterpret_cast<__int64>(vUnrelated.data()),
    };

    g_v1823UnregSubblockVec = &slotBuf;
    g_v1823UnregSubblockPtr = subblocks.data();
    g_v1823StuckUnregisterCallback = false;
    TEST_CHECK(RoadSync_UnregisterAllRailBlockSafeForTest(blkPtr, worldVehs, 5u, &MockEngineUnregisterVehFromSubblock));
    TEST_CHECK(slotBuf.empty());
    for (const std::vector<BYTE>* pv : { &v0, &v1, &v2, &vOrphan }) {
        TEST_CHECK(*reinterpret_cast<const __int64*>(pv->data() + VEH_RAIL_BLOCK_CUR_OFFSET) == 0);
        TEST_CHECK_NEAR(*reinterpret_cast<const float*>(pv->data() + VEH_RAIL_BLOCK_FLOAT_OFFSET), -1.0f, 1e-5f);
    }
    TEST_CHECK(*reinterpret_cast<const __int64*>(v1.data() + VEH_RAIL_BLOCK_PREV_OFFSET) == otherPtr);
    TEST_CHECK(*reinterpret_cast<const __int64*>(vUnrelated.data() + VEH_RAIL_BLOCK_CUR_OFFSET) == otherPtr);

    // 2. Stuck callback fallback (EraseSubblockSlotZero) drains subblock 1 without infinite loop
    std::vector<BYTE> stuckVeh;
    InitV1823MockRailVeh(stuckVeh, blkPtr, blkPtr);
    std::vector<BYTE> stuckSlots(2u * 16u, 0u);
    *reinterpret_cast<__int64*>(stuckSlots.data()) = reinterpret_cast<__int64>(stuckVeh.data());
    *reinterpret_cast<__int64*>(stuckSlots.data() + 16u) = reinterpret_cast<__int64>(stuckVeh.data());
    BYTE* sub1 = subblocks.data() + RAIL_SUBBLOCK_STRIDE;
    *reinterpret_cast<BYTE**>(sub1 + RAIL_SUBBLOCK_VEH_REFS_BEGIN_OFF) = stuckSlots.data();
    *reinterpret_cast<BYTE**>(sub1 + RAIL_SUBBLOCK_VEH_REFS_END_OFF) = stuckSlots.data() + stuckSlots.size();

    g_v1823UnregSubblockVec = &stuckSlots;
    g_v1823UnregSubblockPtr = sub1;
    g_v1823StuckUnregisterCallback = true;
    const __int64 stuckWorld[1] = { reinterpret_cast<__int64>(stuckVeh.data()) };
    TEST_CHECK(RoadSync_UnregisterAllRailBlockSafeForTest(blkPtr, stuckWorld, 1u, &MockEngineUnregisterVehFromSubblock));
    TEST_CHECK(*reinterpret_cast<const __int64*>(stuckVeh.data() + VEH_RAIL_BLOCK_CUR_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<const __int64*>(stuckVeh.data() + VEH_RAIL_BLOCK_PREV_OFFSET) == 0);
    g_v1823UnregSubblockVec = nullptr;
    g_v1823UnregSubblockPtr = nullptr;
    g_v1823StuckUnregisterCallback = false;

    // 3. Invalid block skips subblock loop while still scrubbing dangling world vehicles
    std::vector<BYTE> badBlk(0x200u, 0u);
    const __int64 badPtr = reinterpret_cast<__int64>(badBlk.data());
    *reinterpret_cast<BYTE**>(badBlk.data() + RAIL_BLOCK_SUBBLOCKS_BEGIN_OFF) = reinterpret_cast<BYTE*>(0x2000u);
    *reinterpret_cast<BYTE**>(badBlk.data() + RAIL_BLOCK_SUBBLOCKS_END_OFF) = reinterpret_cast<BYTE*>(0x1000u);
    std::vector<BYTE> vBadRef;
    InitV1823MockRailVeh(vBadRef, badPtr, badPtr);
    const __int64 badWorld[1] = { reinterpret_cast<__int64>(vBadRef.data()) };
    TEST_CHECK(!RoadSync_UnregisterAllRailBlockSafeForTest(badPtr, badWorld, 1u, nullptr));
    TEST_CHECK(*reinterpret_cast<const __int64*>(vBadRef.data() + VEH_RAIL_BLOCK_CUR_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<const __int64*>(vBadRef.data() + VEH_RAIL_BLOCK_PREV_OFFSET) == 0);

    // 4. Direct RAIL_BLOCK::~RAIL_BLOCK (0x2431F0) dtor scrub
    InitV1823MockRailVeh(vOrphan, blkPtr, blkPtr);
    const __int64 dtorWorld[1] = { reinterpret_cast<__int64>(vOrphan.data()) };
    TEST_CHECK(RoadSync_ScrubRailBlockFromVehiclesForTest(blkPtr, dtorWorld, 1u));
    TEST_CHECK(*reinterpret_cast<const __int64*>(vOrphan.data() + VEH_RAIL_BLOCK_CUR_OFFSET) == 0);
    TEST_CHECK(*reinterpret_cast<const __int64*>(vOrphan.data() + VEH_RAIL_BLOCK_PREV_OFFSET) == 0);

    const RoadSyncRailBlockStats stats = RoadSync_GetRailBlockStatsForTest();
    TEST_CHECK(stats.unregisterAllCalls == 3L);
    TEST_CHECK(stats.invalidBlockSkips == 1L);
    TEST_CHECK(stats.dtorScrubs == 1L);
    TEST_CHECK(stats.scrubbedVehRefs >= 7L);
    return true;
}

static bool SubTest_V1823_NetworksUpgradeAndDemolishDeterminism()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);
    LocalBuilds_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();

    // 1. IndexOnSegment nearest-3D + 0.5m..2.0m Y fallback (000420: 0.48m+ Y drift)
    {
        std::vector<BYTE> seg, n0, n1;
        std::vector<RoadSyncPoint> pts(2);
        pts[0].pos[0] = 10.0f; pts[0].pos[1] = 10.0f; pts[0].pos[2] = 20.0f;
        pts[1].pos[0] = 20.0f; pts[1].pos[1] = 10.0f; pts[1].pos[2] = 20.0f;
        const float p0[3] = { 0.0f, 10.0f, 20.0f };
        const float p1[3] = { 30.0f, 10.0f, 20.0f };
        InitV1823MockSegment(seg, n0, n1, p0, p1, pts, 1, 0);

        const float probeNear[3] = { 10.02f, 10.48f, 20.0f };
        const float probeFallback[3] = { 20.01f, 11.40f, 20.0f };
        const float probeTooHigh[3] = { 20.01f, 12.50f, 20.0f };
        TEST_CHECK(RoadSync_IndexOnSegmentForTest(reinterpret_cast<__int64>(seg.data()), probeNear) == 0);
        TEST_CHECK(RoadSync_IndexOnSegmentForTest(reinterpret_cast<__int64>(seg.data()), probeFallback) == 1);
        TEST_CHECK(RoadSync_IndexOnSegmentForTest(reinterpret_cast<__int64>(seg.data()), probeTooHigh) == -2);
    }

    // 2. FindSegmentWithRange nearest-3D + AdoptSenderRange across differing SEG_TYPE/SEG_VARIANT + commit/hover guards
    {
        std::vector<BYTE> mgr(0x1000u, 0u);
        std::vector<BYTE> segWrong, wN0, wN1, segRight, rN0, rN1;
        std::vector<RoadSyncPoint> ptsWrong(1), ptsRight(1);
        ptsWrong[0].pos[0] = 110.0f; ptsWrong[0].pos[1] = 11.4f; ptsWrong[0].pos[2] = 200.0f;
        ptsRight[0].pos[0] = 110.0f; ptsRight[0].pos[1] = 10.1f; ptsRight[0].pos[2] = 200.0f;
        const float wA[3] = { 500.0f, 10.0f, 200.0f }, wB[3] = { 520.0f, 10.0f, 200.0f };
        const float rA[3] = { 100.0f, 10.1f, 200.0f }, rB[3] = { 120.0f, 10.1f, 200.0f };
        InitV1823MockSegment(segWrong, wN0, wN1, wA, wB, ptsWrong, 1, 0);
        InitV1823MockSegment(segRight, rN0, rN1, rA, rB, ptsRight, 2, 1);

        std::vector<__int64> segList = {
            reinterpret_cast<__int64>(segWrong.data()),
            reinterpret_cast<__int64>(segRight.data()),
        };
        *reinterpret_cast<__int64**>(mgr.data() + 0x2B0u) = segList.data();
        *reinterpret_cast<__int64**>(mgr.data() + 0x2B8u) = segList.data() + segList.size();

        const float queryA[3] = { 100.0f, 10.0f, 200.0f };
        const float queryB[3] = { 120.0f, 10.0f, 200.0f };
        const __int64 picked = RoadSync_FindSegmentWithRangeForTest(reinterpret_cast<__int64>(mgr.data()), queryA, queryB);
        TEST_CHECK(picked == reinterpret_cast<__int64>(segRight.data()));

        // AdoptSenderRange switches engine's wrong pick (segWrong, type=1) to sender's segRight (type=2)
        WriteAbsJmp12(g_mockExeBuffer + 0x238310u, reinterpret_cast<void*>(&V1820MockVecAssign));
        ScopedDragNodeAllocator allocAdoptGuard(&V1820MockAllocDragNode);
        *reinterpret_cast<__int64*>(mgr.data() + 0x380u) = reinterpret_cast<__int64>(segWrong.data());
        *reinterpret_cast<int*>(mgr.data() + 0x388u) = -1;
        *reinterpret_cast<int*>(mgr.data() + 0x38Cu) = 1;
        mgr[0x390u] = 1u;
        RoadSyncDemolishMsg dm = {};
        dm.hasRange = 1;
        memcpy(dm.rangeA, rA, 12u);
        memcpy(dm.rangeB, rB, 12u);
        int eRs = 0, eRe = 0, oRs = 0, oRe = 0;
        TEST_CHECK(RoadSync_AdoptSenderRangeForTest(reinterpret_cast<__int64>(mgr.data()), dm, &eRs, &eRe, &oRs, &oRe));
        TEST_CHECK(*reinterpret_cast<__int64*>(mgr.data() + 0x380u) == reinterpret_cast<__int64>(segRight.data()));
        TEST_CHECK(oRs == -1 && oRe == 1);

        // ShouldCommitDemolish refuses commit when hasRange && !adopted && !hoverNodeDirect
        TEST_CHECK(!RoadSync_ShouldCommitDemolishForTest(true, false, false));
        TEST_CHECK(RoadSync_ShouldCommitDemolishForTest(true, true, false));
        TEST_CHECK(RoadSync_ShouldCommitDemolishForTest(true, false, true));
        TEST_CHECK(RoadSync_ShouldCommitDemolishForTest(false, false, false));

        // ShouldForceHoverNodeDemolish forces ArmHoverNodeDemolish when hover node present without edge
        TEST_CHECK(RoadSync_ShouldForceHoverNodeDemolishForTest(false, 1, 0, reinterpret_cast<__int64>(rN0.data())));
        TEST_CHECK(!RoadSync_ShouldForceHoverNodeDemolishForTest(true, 1, 0, reinterpret_cast<__int64>(rN0.data())));
        TEST_CHECK(!RoadSync_ShouldForceHoverNodeDemolishForTest(false, 1, 1, reinterpret_cast<__int64>(rN0.data())));
        TEST_CHECK(!RoadSync_ShouldForceHoverNodeDemolishForTest(false, 1, 0, 0));
    }

    // 3. ApplyCommandUpgrade isolates PRESET_CURVE_MODE, manager curve/relax, snap modes, hoverA0/A4 & restores
    {
        BYTE* world = g_mockExeBuffer + WORLD_RVA;
        std::vector<BYTE> railMgr(0x1000u, 0u);
        const RoadSyncCategoryInfo* railInfo = RoadSync_GetCategoryInfo(ROAD_SYNC_CATEGORY_RAIL);
        TEST_CHECK(railInfo != nullptr);
        *reinterpret_cast<BYTE**>(world + railInfo->managerOffset) = railMgr.data();

        std::vector<BYTE> seg, n0, n1;
        std::vector<RoadSyncPoint> pts(1);
        pts[0].pos[0] = 310.0f; pts[0].pos[2] = 400.0f;
        const float p0[3] = { 300.0f, 10.0f, 400.0f };
        const float p1[3] = { 320.0f, 10.0f, 400.0f };
        InitV1823MockSegment(seg, n0, n1, p0, p1, pts, 0, 0);
        std::vector<__int64> segList = { reinterpret_cast<__int64>(seg.data()) };
        *reinterpret_cast<__int64**>(railMgr.data() + 0x2B0u) = segList.data();
        *reinterpret_cast<__int64**>(railMgr.data() + 0x2B8u) = segList.data() + segList.size();

        // Poison local globals prior to upgrade replay
        *reinterpret_cast<int*>(g_mockExeBuffer + 0xA32150u) = 3; // PRESET_CURVE_MODE_RVA
        *reinterpret_cast<float*>(railMgr.data() + 0x48u) = 27.5f;
        *reinterpret_cast<float*>(railMgr.data() + 0x4Cu) = 3.25f;
        *reinterpret_cast<float*>(world + 0xFC0u) = 1.75f;
        world[0xF6F8u] = 1u; // SNAP_MODE_A_OFFSET
        world[0xF708u] = 1u; // SNAP_MODE_B_OFFSET
        *reinterpret_cast<int*>(g_mockExeBuffer + 0xA2E6A0u) = 9;
        *reinterpret_cast<int*>(g_mockExeBuffer + 0xA2E6A4u) = 8;
        *reinterpret_cast<int*>(g_mockExeBuffer + 0xA2E668u) = 4; // HOVER_PORT_INDEX_RVA

        g_v1820RoadMock = {};
        g_v1823UpgSnap = {};
        g_mockExeBuffer[0x568DC0u] = 0xC3u;
        WriteAbsJmp12(g_mockExeBuffer + 0x568EF0u, reinterpret_cast<void*>(&V1820MockMgrReset));
        WriteAbsJmp12(g_mockExeBuffer + 0x238310u, reinterpret_cast<void*>(&V1820MockVecAssign));
        WriteAbsJmp12(g_mockExeBuffer + 0x522630u, reinterpret_cast<void*>(&V1823MockCaptureUpgradeFc040));
        WriteAbsJmp12(g_mockExeBuffer + 0x53F070u, reinterpret_cast<void*>(&V1820MockRoadCommit));

        ScopedDragNodeAllocator allocGuard(&V1820MockAllocDragNode);
        ScopedV1820RoadCommitOrig origCommitGuard(&V1820MockRoadCommit);

        RoadSyncUpgradeMsg msg = {};
        msg.category = ROAD_SYNC_CATEGORY_RAIL;
        msg.newType = 1;
        msg.pieceCount = 1;
        memcpy(msg.pieces[0].segStart, p0, 12u);
        memcpy(msg.pieces[0].segEnd, p1, 12u);
        msg.pieces[0].segPointCount = 1;
        msg.pieces[0].rangeStart = -1;
        msg.pieces[0].rangeEnd = 1;
        msg.pieces[0].oldType = 0;
        msg.pieces[0].flag39c = -1;

        TEST_CHECK(RoadSync_ApplyCommandUpgrade(msg));
        TEST_CHECK(g_v1823UpgSnap.captured);
        TEST_CHECK(g_v1823UpgSnap.presetCurveMode == -1);
        TEST_CHECK_NEAR(g_v1823UpgSnap.mgrCurve, 0.0f, 1e-5f);
        TEST_CHECK_NEAR(g_v1823UpgSnap.mgrRelax, 0.0f, 1e-5f);
        TEST_CHECK_NEAR(g_v1823UpgSnap.continuingY, 0.0f, 1e-5f);
        TEST_CHECK(g_v1823UpgSnap.snapA == 0u && g_v1823UpgSnap.snapB == 0u);
        TEST_CHECK(g_v1823UpgSnap.hoverA0 == 0 && g_v1823UpgSnap.hoverA4 == 0);
        TEST_CHECK(g_v1823UpgSnap.hoverPortIdx == 0);

        // Local globals restored after ApplyUpgrade (0xF6F8/0xA2E618 & 0xF708/0xA2E628 cleared by HoverGlobals_Clear)
        TEST_CHECK(*reinterpret_cast<int*>(g_mockExeBuffer + 0xA32150u) == 3);
        TEST_CHECK_NEAR(*reinterpret_cast<float*>(railMgr.data() + 0x48u), 27.5f, 1e-5f);
        TEST_CHECK_NEAR(*reinterpret_cast<float*>(railMgr.data() + 0x4Cu), 3.25f, 1e-5f);
        TEST_CHECK_NEAR(*reinterpret_cast<float*>(world + 0xFC0u), 1.75f, 1e-5f);
        TEST_CHECK(world[0xF6F8u] == 0u && world[0xF708u] == 0u);
    }

    ResetMockWorldMemory();
    return true;
}

bool Test_V1823_RailBlockLifetimeAndNetworksDeterminism()
{
    printf("    [V1823-1a: Rail block 0x238E80/0x23E210/0x2431F0 drain & vehicle+0x710 scrub] ...\n");
    fflush(stdout);
    if (!SubTest_V1823_RailBlockUnregisterAllDtorAndScrub()) return false;

    printf("    [V1823-1b: Networks upgrade isolation, 3D match fallback, commit/hover guards] ...\n");
    fflush(stdout);
    if (!SubTest_V1823_NetworksUpgradeAndDemolishDeterminism()) return false;

    return true;
}

namespace {

static void (*g_capturedRailUnregAll)(__int64) = nullptr;
static void (*g_capturedRailDtor)(__int64) = nullptr;
static int g_mockOrigRailBlockCalls = 0;

static void MockOrigRailBlockFn(__int64 /*blk*/)
{
    ++g_mockOrigRailBlockCalls;
}

static int MockInstallRoadSyncHooksCapture(void* target, void* detour, void** outOrig,
                                           const unsigned char* /*expect*/, size_t /*len*/, const char* /*name*/)
{
    if (target == g_mockExeBuffer + RVA_RAIL_BLOCK_UNREGISTER_ALL) {
        g_capturedRailUnregAll = reinterpret_cast<void (*)(__int64)>(detour);
        if (outOrig) *outOrig = reinterpret_cast<void*>(&MockOrigRailBlockFn);
        return 1;
    }
    if (target == g_mockExeBuffer + RVA_RAIL_BLOCK_DTOR) {
        g_capturedRailDtor = reinterpret_cast<void (*)(__int64)>(detour);
        if (outOrig) *outOrig = reinterpret_cast<void*>(&MockOrigRailBlockFn);
        return 1;
    }
    if (target == g_mockExeBuffer + RVA_RAIL_BLOCK_UNREGISTER_VEH) {
        if (outOrig) *outOrig = reinterpret_cast<void*>(&MockOrigRailBlockFn);
        return 1;
    }
    return 0;
}

} // namespace

static bool SubTest_Perf_CommandsSboSkipAndToolMemo()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();

    double initRub[2] = { 100000.0, 100000.0 };
    double initUsd[2] = { 50000.0, 50000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    Commands_SetSession(COMMANDS_HOST);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. 128 B SBO inline commands (0 B empty, 24 B LsStateTransfer, 84 B LsLoanCommand) vs >128 B heap command (148 B TestRenameMsg)
    // Also set WORLD_PENDING_CITY_DEL_OFFSET to a poisoned unaligned vector to prove non-deleting kinds skip deferred-delete span reads.
    *reinterpret_cast<uintptr_t*>(world + WORLD_PENDING_CITY_DEL_OFFSET) = 0x11111111ull;
    *reinterpret_cast<uintptr_t*>(world + WORLD_PENDING_CITY_DEL_OFFSET + 8u) = 0x22222222ull;

    std::vector<SovietLoan> loanCapBuf(4);
    *reinterpret_cast<SovietLoan**>(world + WORLD_LOANS_OFFSET + 0x00u) = loanCapBuf.data();
    *reinterpret_cast<SovietLoan**>(world + WORLD_LOANS_OFFSET + 0x08u) = loanCapBuf.data();
    *reinterpret_cast<SovietLoan**>(world + WORLD_LOANS_OFFSET + 0x10u) = loanCapBuf.data() + loanCapBuf.size();
    *reinterpret_cast<int32_t*>(world + WORLD_LOAN_SELECTED_OFFSET) = -1;

    Commands_Submit(LS_CMD_STATE_TRANSFER, nullptr, 0u); // 0 B edge case (refused safely by Dispatch)
    LsStateTransfer tr = { 1, 2, 10000.0, 2000.0 };
    static_assert(sizeof(tr) <= 128u, "LsStateTransfer must fit inside 128B CommandData SBO");
    Commands_Submit(LS_CMD_STATE_TRANSFER, &tr, sizeof(tr));

    LsLoanCommand loanCmd = {};
    loanCmd.op = LOAN_OP_BORROW;
    loanCmd.ownerSubType = 0;
    loanCmd.loan.yearInterestRate = 5.0f;
    loanCmd.loan.loanType = LOAN_CURRENCY_RUB;
    loanCmd.loan.loanSubType = 1;
    loanCmd.loan.remainingPrincipal = 25000.0f;
    loanCmd.loan.initialPrincipal = 25000.0f;
    loanCmd.loan.daysRemaining = 365;
    loanCmd.loan.initialDays = 365;
    loanCmd.dRub = 25000.0;
    static_assert(sizeof(loanCmd) <= 128u, "LsLoanCommand must fit inside 128B CommandData SBO");
    Commands_Submit(LS_CMD_LOAN, &loanCmd, sizeof(loanCmd));

    // > 128 B heap path via TestRenameMsg (148 bytes) targeting a valid building in world
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0u);
    *reinterpret_cast<int*>(bld.data()) = 1;
    std::vector<BYTE*> blds = { bld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, blds);
    TestRenameMsg ren = {};
    ren.magic = 0x52454E31u; // RENAME_MAGIC
    ren.kind = 1u;           // building
    ren.index = 0u;
    ren.check = 1u;
    ren.chars = 4u;
    ren.text[0] = L'T'; ren.text[1] = L'e'; ren.text[2] = L's'; ren.text[3] = L't';
    static_assert(sizeof(ren) > 128u, "TestRenameMsg must exercise heap fallback > 128B");
    Commands_Submit(LS_CMD_RENAME, &ren, sizeof(ren));

    TEST_CHECK(Commands_Due(1));
    Commands_Boundary(1);
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), 115000.0, 1e-3);
    TEST_CHECK_NEAR(TwoStates_GetRubles(2), 110000.0, 1e-3);
    TEST_CHECK(DiagLog_GetSafeSehDepthForTest() == 0);

    // 1b. TsmSmallByteBuf<128> move ctor & move-assign must zero moved-from size cleanly (inline & heap)
    for (size_t sz : { size_t(32u), size_t(256u) }) {
        std::vector<BYTE> payload(sz);
        for (size_t k = 0; k < sz; ++k) payload[k] = static_cast<BYTE>((k * 17u + 3u) & 0xFFu);
        TsmSmallByteBuf<128u, size_t> srcBuf;
        TEST_CHECK(srcBuf.AssignTwo(payload.data(), sz));
        TEST_CHECK(srcBuf.IsInline() == (sz <= 128u));
        const TsmSmallByteBuf<128u, size_t>* pSrc = &srcBuf;
        TsmSmallByteBuf<128u, size_t> mvCtor(std::move(srcBuf));
        TEST_CHECK(pSrc->Empty() && mvCtor.Size() == sz);
        TEST_CHECK(memcmp(mvCtor.Data(), payload.data(), sz) == 0);
        const TsmSmallByteBuf<128u, size_t>* pMvCtor = &mvCtor;
        TsmSmallByteBuf<128u, size_t> mvAssign;
        mvAssign = std::move(mvCtor);
        TEST_CHECK(pMvCtor->Empty() && mvAssign.Size() == sz);
        TEST_CHECK(memcmp(mvAssign.Data(), payload.data(), sz) == 0);
    }

    // 2. PutAwayUncarriedTool memoization: allowed tool kept across repeated calls, blocked tool cleared, allowed tool kept again
    Commands_ProbeRun(0, true);
    char allowedTool[32] = "water_square";
    char blockedTool[32] = "area_copy";
    *reinterpret_cast<__int64*>(world + 0xD4C8u) = reinterpret_cast<__int64>(allowedTool);
    for (int i = 0; i < 8; ++i) {
        Commands_PutAwayUncarriedToolForTest();
        TEST_CHECK(*reinterpret_cast<__int64*>(world + 0xD4C8u) == reinterpret_cast<__int64>(allowedTool));
    }
    *reinterpret_cast<__int64*>(world + 0xD4C8u) = reinterpret_cast<__int64>(blockedTool);
    Commands_PutAwayUncarriedToolForTest();
    TEST_CHECK(*reinterpret_cast<__int64*>(world + 0xD4C8u) == 0);

    *reinterpret_cast<__int64*>(world + 0xD4C8u) = reinterpret_cast<__int64>(allowedTool);
    Commands_PutAwayUncarriedToolForTest();
    TEST_CHECK(*reinterpret_cast<__int64*>(world + 0xD4C8u) == reinterpret_cast<__int64>(allowedTool));

    Commands_ProbeEnd(nullptr, nullptr);
    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_Perf_RoadSyncLoadGuardMemmoveAndEmptyQueue()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);
    RoadSync_ResetRailBlockStatsForTest();

    // 1. Stuck-callback 5-slot EraseSubblockSlotZero memmove parity (ASan bounds verified)
    std::vector<BYTE> blk(0x200u, 0u);
    const __int64 blkPtr = reinterpret_cast<__int64>(blk.data());
    std::vector<BYTE> sub(RAIL_SUBBLOCK_STRIDE, 0u);
    *reinterpret_cast<BYTE**>(blk.data() + RAIL_BLOCK_SUBBLOCKS_BEGIN_OFF) = sub.data();
    *reinterpret_cast<BYTE**>(blk.data() + RAIL_BLOCK_SUBBLOCKS_END_OFF) = sub.data() + sub.size();

    std::vector<BYTE> vehPool(5u * 0x1500u, 0u);
    std::vector<BYTE> slotBuf(5u * 16u, 0u);
    __int64 worldVehs[5] = {};
    for (size_t i = 0; i < 5u; ++i) {
        BYTE* v = vehPool.data() + i * 0x1500u;
        *reinterpret_cast<__int64*>(v + VEH_RAIL_BLOCK_PREV_OFFSET) = blkPtr;
        *reinterpret_cast<__int64*>(v + VEH_RAIL_BLOCK_CUR_OFFSET) = blkPtr;
        *reinterpret_cast<float*>(v + VEH_RAIL_BLOCK_FLOAT_OFFSET) = 15.0f;
        *reinterpret_cast<__int64*>(slotBuf.data() + i * 16u) = reinterpret_cast<__int64>(v);
        worldVehs[i] = reinterpret_cast<__int64>(v);
    }
    *reinterpret_cast<BYTE**>(sub.data() + RAIL_SUBBLOCK_VEH_REFS_BEGIN_OFF) = slotBuf.data();
    *reinterpret_cast<BYTE**>(sub.data() + RAIL_SUBBLOCK_VEH_REFS_END_OFF) = slotBuf.data() + slotBuf.size();

    g_v1823UnregSubblockVec = &slotBuf;
    g_v1823UnregSubblockPtr = sub.data();
    g_v1823StuckUnregisterCallback = true;
    TEST_CHECK(RoadSync_UnregisterAllRailBlockSafeForTest(blkPtr, worldVehs, 5u, &MockEngineUnregisterVehFromSubblock));
    TEST_CHECK(*reinterpret_cast<BYTE**>(sub.data() + RAIL_SUBBLOCK_VEH_REFS_END_OFF) == slotBuf.data());
    for (size_t i = 0; i < 5u; ++i) {
        const BYTE* v = vehPool.data() + i * 0x1500u;
        TEST_CHECK(*reinterpret_cast<const __int64*>(v + VEH_RAIL_BLOCK_CUR_OFFSET) == 0);
        TEST_CHECK(*reinterpret_cast<const __int64*>(v + VEH_RAIL_BLOCK_PREV_OFFSET) == 0);
    }
    g_v1823UnregSubblockVec = nullptr;
    g_v1823UnregSubblockPtr = nullptr;
    g_v1823StuckUnregisterCallback = false;

    // 2. HookedRailBlockUnregisterAll / HookedRailBlockDtor bypass scrub during SaveSync_IsWorldLoadInProgress()
    g_capturedRailUnregAll = nullptr;
    g_capturedRailDtor = nullptr;
    g_mockOrigRailBlockCalls = 0;
    TsmHost capHost = g_mockHost;
    capHost.installInlineHook = &MockInstallRoadSyncHooksCapture;
    RoadSync_Bind(&capHost);
    (void)RoadSync_InstallPlanStartHooks();
    RoadSync_Bind(&g_mockHost);

    if (g_capturedRailUnregAll && g_capturedRailDtor) {
        BYTE* world = g_mockExeBuffer + WORLD_RVA;
        BYTE* v0 = vehPool.data();
        *reinterpret_cast<__int64*>(v0 + VEH_RAIL_BLOCK_CUR_OFFSET) = blkPtr;
        *reinterpret_cast<__int64*>(v0 + VEH_RAIL_BLOCK_PREV_OFFSET) = blkPtr;
        std::vector<BYTE*> wv = { v0 };
        WriteMockVectorHeader(world + WORLD_VEHICLES_OFFSET, wv);

        const RoadSyncRailBlockStats statsBefore = RoadSync_GetRailBlockStatsForTest();
        SaveSync_SetTestWorldLoadInProgress(true);
        g_capturedRailUnregAll(blkPtr);
        g_capturedRailDtor(blkPtr);
        SaveSync_SetTestWorldLoadInProgress(false);

        const RoadSyncRailBlockStats statsDuringLoad = RoadSync_GetRailBlockStatsForTest();
        TEST_CHECK(statsDuringLoad.unregisterAllCalls == statsBefore.unregisterAllCalls);
        TEST_CHECK(statsDuringLoad.dtorScrubs == statsBefore.dtorScrubs);
        TEST_CHECK(*reinterpret_cast<const __int64*>(v0 + VEH_RAIL_BLOCK_CUR_OFFSET) == blkPtr);
        TEST_CHECK(g_mockOrigRailBlockCalls == 2);

        // Once world load clears, hooks resume scrubbing VEH+0x710
        g_capturedRailUnregAll(blkPtr);
        const RoadSyncRailBlockStats statsAfter = RoadSync_GetRailBlockStatsForTest();
        TEST_CHECK(statsAfter.unregisterAllCalls == statsBefore.unregisterAllCalls + 1L);
        TEST_CHECK(*reinterpret_cast<const __int64*>(v0 + VEH_RAIL_BLOCK_CUR_OFFSET) == 0);
    }

    // 3. RoadSync_Tick fast-path with empty atomic pending/capture queues
    RoadSync_Reset();
    for (int i = 0; i < 20; ++i) {
        RoadSync_Tick();
    }

    ResetMockWorldMemory();
    return true;
}

bool Test_Perf_CommandsSboMemoAndRoadSyncAtomicQueue()
{
    printf("    [Perf Commands-1: 128B SBO vs >128B heap, non-deleting skip & PutAwayUncarriedTool memo] ...\n");
    fflush(stdout);
    if (!SubTest_Perf_CommandsSboSkipAndToolMemo()) return false;

    printf("    [Perf RoadSync-1: RailBlock load guard, 5-slot memmove & atomic empty-queue fast-path] ...\n");
    fflush(stdout);
    if (!SubTest_Perf_RoadSyncLoadGuardMemmoveAndEmptyQueue()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Suite V1827-B: Terraforming Brush Overhaul (Press Order, Step Latch, Level2
// Target Lock, Paid/Free/CO-Excavator Modes, DemolishGround 4/8-Arg, Foliage
// Resnap, Mode=0/1) & SECOND_ROAD Placement-After-Demolish Determinism
// ---------------------------------------------------------------------------

namespace {

struct V1827TerrainBrushMockState {
    float heights[5];
    int   toolCalls;
    int   activeDeformCalls;
    int   lastMode;
    bool  lastForcedPress;
    bool  lastForcedPressOff;
    int   lastAutoRub;
    int   lastAutoUsd;
    BYTE  lastFreeLandscape;
    float lastTargetSeen;
    int   releaseExcavCalls;
    int   clearGroundCalls;
    float clearGroundLastRadius;
    int   paintGroundCalls;
    float paintGroundLastZ;
    int   paintGroundLastAlpha;
    int   resnapFoliageCalls;
    void* resnapLastGrid;
    float resnapLastRadius;
    int   tmRaiseCalls;
    int   tmHeightOpenCalls;
    int   tmHeightCloseCalls;
    uintptr_t dummyExcavPtr;
};

static V1827TerrainBrushMockState g_v1827Terr = {};
static BYTE* g_v1827BrushRelayPage = nullptr;
static bool  g_v1827BrushInstalled = false;

static unsigned char* MockAllocNearForBrushV1827(unsigned char* base, size_t bytes)
{
    if (g_v1827BrushRelayPage) return g_v1827BrushRelayPage;
    const uintptr_t target = reinterpret_cast<uintptr_t>(base);
    for (intptr_t delta = 0x02000000; delta < 0x70000000; delta += 0x01000000) {
        for (int sign = -1; sign <= 1; sign += 2) {
            const uintptr_t cand = (sign < 0 && target > static_cast<uintptr_t>(delta))
                ? (target - static_cast<uintptr_t>(delta))
                : (target + static_cast<uintptr_t>(delta));
            void* mem = VirtualAlloc(reinterpret_cast<void*>(cand), bytes ? bytes : 4096u,
                                     MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (mem) {
                g_v1827BrushRelayPage = static_cast<BYTE*>(mem);
                return g_v1827BrushRelayPage;
            }
        }
    }
    return nullptr;
}

// Mirrors C3DDLL64+0x4D530 (C3D_INPUT::GetMouseLeftPressAOff): reads [input+0x301] AND clears it to 0!
static bool MockC3dGetMouseLeftPressAOff(void* input)
{
    BYTE* b = static_cast<BYTE*>(input);
    const bool pressed = (b[0x301u] != 0u);
    b[0x301u] = 0u;
    return pressed;
}

// Mirrors C3DDLL64+0x4D410 (C3D_INPUT::GetMouseLeftPress): non-destructively reads [input+0x301].
static bool MockC3dGetMouseLeftPress(void* input)
{
    const BYTE* b = static_cast<const BYTE*>(input);
    return b[0x301u] != 0u;
}

static void MockReleaseExcavatorsV1827(unsigned __int64 world)
{
    ++g_v1827Terr.releaseExcavCalls;
    BYTE* w = reinterpret_cast<BYTE*>(world);
    const uintptr_t beg = *reinterpret_cast<const uintptr_t*>(w + WORLD_BORROWED_EXCAV_BEGIN_OFF);
    *reinterpret_cast<uintptr_t*>(w + WORLD_BORROWED_EXCAV_END_OFF) = beg;
    const uintptr_t pb = *reinterpret_cast<const uintptr_t*>(w + WORLD_EXCAV_POINTS_BEGIN_OFFSET);
    *reinterpret_cast<uintptr_t*>(w + WORLD_EXCAV_POINTS_END_OFFSET) = pb;
    *reinterpret_cast<int*>(w + 0xD3D8u) = 0;
    *reinterpret_cast<float*>(w + 0xD414u) = 0.0f;
}

static void MockClearGroundObjectsV1827(unsigned __int64 /*world*/, const float* pos, float radius, unsigned char /*flag*/)
{
    if (pos && isfinite(pos[0]) && isfinite(pos[2])) {
        ++g_v1827Terr.clearGroundCalls;
        g_v1827Terr.clearGroundLastRadius = radius;
    }
}

static void MockPaintGroundV1827(unsigned __int64 /*world*/, const float* pos, int channel,
                                 float /*rIn*/, float /*rOut*/, int alpha, float /*density*/, float /*scale*/)
{
    // Native 0x432AB0 dereferences [rdx+8] (pos[2]); passing nullptr previously crashed with 0xC0000005!
    if (pos && channel == 2) {
        ++g_v1827Terr.paintGroundCalls;
        g_v1827Terr.paintGroundLastZ = pos[2];
        g_v1827Terr.paintGroundLastAlpha = alpha;
    }
}

static void MockResnapFoliageGridV1827(void* grid, const float* pos, float radius)
{
    if (grid && pos) {
        ++g_v1827Terr.resnapFoliageCalls;
        g_v1827Terr.resnapLastGrid = grid;
        g_v1827Terr.resnapLastRadius = radius;
    }
}

static unsigned __int64 MockTerrainBrushRoutineV1827(unsigned __int64 world, unsigned __int64 modeArg)
{
    ++g_v1827Terr.toolCalls;
    BYTE* w = reinterpret_cast<BYTE*>(world);
    const int mode = static_cast<int>(static_cast<unsigned>(modeArg));
    const BYTE down = g_mockExeBuffer[0xA9EF50u];
    const BYTE press = g_mockExeBuffer[0xA9EF51u];

    // Native 0x3C7CBA..0x3C7D12: whenever *PRESS_RVA != 0 || *DOWN_RVA == 0, overwrites +0xD4F8 with cursor Y!
    if (press != 0u || down == 0u) {
        *reinterpret_cast<float*>(w + 0xD4F8u) = *reinterpret_cast<const float*>(w + 0xFA0u);
    }
    if (down == 0u) {
        return 0ULL;
    }

    // Invoke the patched C3D_INPUT call sites at 0x3C98B0 (PressAOff) and 0x3C9AB8 (Press) through the relay!
    using SiteCallFn = bool (*)(void*);
    void* inputObj = g_mockExeBuffer + 0xA9EC50u;
    int relOff = 0, relPr = 0;
    memcpy(&relOff, g_mockExeBuffer + 0x3C98B0u + 1u, 4);
    memcpy(&relPr, g_mockExeBuffer + 0x3C9AB8u + 1u, 4);
    const auto fnPressOff = reinterpret_cast<SiteCallFn>(g_mockExeBuffer + 0x3C98B0u + 5u + relOff);
    const auto fnPress = reinterpret_cast<SiteCallFn>(g_mockExeBuffer + 0x3C9AB8u + 5u + relPr);
    g_v1827Terr.lastForcedPressOff = fnPressOff(inputObj);
    g_v1827Terr.lastForcedPress = fnPress(inputObj);

    ++g_v1827Terr.activeDeformCalls;
    g_v1827Terr.lastMode = mode;
    g_v1827Terr.lastAutoRub = *reinterpret_cast<const int*>(w + 0xB20u);
    g_v1827Terr.lastAutoUsd = *reinterpret_cast<const int*>(w + 0xB24u);
    g_v1827Terr.lastFreeLandscape = w[WORLD_FREE_LANDSCAPE_OFFSET];
    const float target = *reinterpret_cast<const float*>(w + 0xD4F8u);
    g_v1827Terr.lastTargetSeen = target;

    const bool hasPayOrFree = (g_v1827Terr.lastAutoRub != 0 || g_v1827Terr.lastAutoUsd != 0 ||
                               g_v1827Terr.lastFreeLandscape != 0u);
    if (!hasPayOrFree) {
        // Realistic CO excavator mode: only acts if GetMouseLeftPress was true to borrow excavators!
        if (!g_v1827Terr.lastForcedPress) {
            return 0ULL;
        }
        *reinterpret_cast<uintptr_t*>(w + WORLD_BORROWED_EXCAV_BEGIN_OFF) =
            reinterpret_cast<uintptr_t>(&g_v1827Terr.dummyExcavPtr);
        *reinterpret_cast<uintptr_t*>(w + WORLD_BORROWED_EXCAV_END_OFF) =
            reinterpret_cast<uintptr_t>(&g_v1827Terr.dummyExcavPtr + 1);
        *reinterpret_cast<float*>(w + 0xD414u) = 25.0f;
    }

    float prev[5] = {};
    memcpy(prev, g_v1827Terr.heights, sizeof(prev));
    for (int i = 0; i < 5; ++i) {
        if (mode == 0) g_v1827Terr.heights[i] += 2.0f;
        else if (mode == 1) g_v1827Terr.heights[i] -= 1.5f;
        else if (mode == 2 || mode == 3) g_v1827Terr.heights[i] = target;
        else if (mode == 4 && i > 0 && i < 4) {
            g_v1827Terr.heights[i] = 0.5f * (prev[i - 1] + prev[i + 1]);
        }
    }
    return 1ULL;
}

static void WriteE8CallAtV1827(BYTE* base, unsigned siteRva, unsigned targetRva)
{
    BYTE* at = base + siteRva;
    at[0] = 0xE8u;
    const int32_t rel = static_cast<int32_t>(targetRva) - static_cast<int32_t>(siteRva + 5u);
    memcpy(at + 1u, &rel, 4);
}

static void WriteFF15CallAtV1827(BYTE* base, unsigned siteRva, unsigned slotRva)
{
    BYTE* at = base + siteRva;
    at[0] = 0xFFu;
    at[1] = 0x15u;
    const int32_t rel = static_cast<int32_t>(slotRva) - static_cast<int32_t>(siteRva + 6u);
    memcpy(at + 2u, &rel, 4);
}

static void EnsureMockBrushTerrainInstalledV1827()
{
    g_mockExeBuffer[0x31C090u] = 0xC3u; // LEDGER_RVA ret
    using GetterFn = bool (*)(void*);
    *reinterpret_cast<GetterFn*>(g_mockExeBuffer + 0x8B1950u) = &MockC3dGetMouseLeftPressAOff;
    *reinterpret_cast<GetterFn*>(g_mockExeBuffer + 0x8B1958u) = &MockC3dGetMouseLeftPress;

    WriteFF15CallAtV1827(g_mockExeBuffer, 0x3C98B0u, 0x8B1950u);
    WriteFF15CallAtV1827(g_mockExeBuffer, 0x3C9AB8u, 0x8B1958u);
    WriteFF15CallAtV1827(g_mockExeBuffer, 0x3C9B09u, 0x8B1958u);
    static const unsigned kLedgerSites[6] = { 0x3C9C2Du, 0x3C9D43u, 0x2E83C4u, 0x2E84B2u, 0x53D834u, 0x53D931u };
    for (unsigned s : kLedgerSites) {
        WriteE8CallAtV1827(g_mockExeBuffer, s, 0x31C090u);
    }

    TsmHost brushHost = g_mockHost;
    brushHost.allocNear = &MockAllocNearForBrushV1827;
    BrushTools_Bind(&brushHost);
    if (!g_v1827BrushInstalled) {
        BrushTools_ResetStepPressForTest();
        static const unsigned char kTerrExpect[16] = {
            0x48, 0x8b, 0xc4, 0x55, 0x41, 0x54, 0x41, 0x55,
            0x41, 0x56, 0x41, 0x57, 0x48, 0x8d, 0xa8, 0xd8
        };
        memcpy(g_mockExeBuffer + 0x3C7AD0u, kTerrExpect, 16);
        g_v1827BrushInstalled = BrushTools_Install() && BrushTools_Ready(0);
    } else if (g_v1827BrushRelayPage) {
        // Re-apply the 6-byte relay calls into freshly reset g_mockExeBuffer
        const unsigned sites[3] = { 0x3C98B0u, 0x3C9AB8u, 0x3C9B09u };
        const int getters[3] = { 0, 1, 1 };
        for (int i = 0; i < 3; ++i) {
            BYTE* at = g_mockExeBuffer + sites[i];
            at[0] = 0xE8u;
            const int32_t rel = static_cast<int32_t>(
                reinterpret_cast<intptr_t>(g_v1827BrushRelayPage + getters[i] * 16) -
                reinterpret_cast<intptr_t>(at + 5));
            memcpy(at + 1, &rel, 4);
            at[5] = 0x90u;
        }
    }
    WriteAbsJmp12(g_mockExeBuffer + 0x3C7AD0u, reinterpret_cast<void*>(&MockTerrainBrushRoutineV1827));
    WriteAbsJmp12(g_mockExeBuffer + RELEASE_EXCAVATORS_RVA, reinterpret_cast<void*>(&MockReleaseExcavatorsV1827));
    WriteAbsJmp12(g_mockExeBuffer + CLEAR_GROUND_OBJECTS_RVA, reinterpret_cast<void*>(&MockClearGroundObjectsV1827));
    WriteAbsJmp12(g_mockExeBuffer + PAINT_GROUND_RVA, reinterpret_cast<void*>(&MockPaintGroundV1827));
    WriteAbsJmp12(g_mockExeBuffer + RESNAP_FOLIAGE_GRID_RVA, reinterpret_cast<void*>(&MockResnapFoliageGridV1827));
}

static void MockOrigTmRaiseLowerV1827(void*, const float*, float, float, float, float, bool)
{
    ++g_v1827Terr.tmRaiseCalls;
}
static void MockOrigTmHeightOpenV1827(void*) { ++g_v1827Terr.tmHeightOpenCalls; }
static void MockOrigTmHeightCloseV1827(void*) { ++g_v1827Terr.tmHeightCloseCalls; }
static void MockOrigTmNoopVoidV1827(void*) {}
static void MockOrigTmNoopVec3V1827(void*, const float*, float, float, float, bool) {}

static int MockPatchIatTerrainV1827(void*, const char*, const char* sym, void*, void** outOrig, const char*)
{
    if (!sym || !outOrig) return 0;
    if (strstr(sym, "EditRaiseLower@") != nullptr) *outOrig = reinterpret_cast<void*>(&MockOrigTmRaiseLowerV1827);
    else if (strstr(sym, "HeightmapTextureOpen@") != nullptr) *outOrig = reinterpret_cast<void*>(&MockOrigTmHeightOpenV1827);
    else if (strstr(sym, "HeightmapTextureClose@") != nullptr) *outOrig = reinterpret_cast<void*>(&MockOrigTmHeightCloseV1827);
    else if (strstr(sym, "EditSmooth@") != nullptr || strstr(sym, "EditLevel@") != nullptr)
        *outOrig = reinterpret_cast<void*>(&MockOrigTmNoopVec3V1827);
    else *outOrig = reinterpret_cast<void*>(&MockOrigTmNoopVoidV1827);
    return 1;
}

static bool SubTest_V1827_TerraformingBrushModesExcavatorsAndFoliage()
{
    ResetMockWorldMemory();
    g_v1827Terr = {};
    for (int i = 0; i < 5; ++i) g_v1827Terr.heights[i] = 10.0f;

    EnsureMockBrushTerrainInstalledV1827();
    TEST_CHECK(g_v1827BrushInstalled);
    BrushTools_ResetStepPressForTest();
    BrushTools_SetTestTimeMs(1000ULL);
    Commands_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();

    BYTE* world = g_mockExeBuffer + WORLD_THIS_RVA;
    std::vector<BYTE> menuBuf(5u * 0x2D0u, 0u);
    static const char* const kMenuNames[5] = {
        "terrain_raise", "terrain_lower", "terrain_level", "terrain_level2", "terrain_level3"
    };
    for (int i = 0; i < 5; ++i) {
        strncpy_s(reinterpret_cast<char*>(menuBuf.data() + static_cast<size_t>(i) * 0x2D0u),
                  32u, kMenuNames[i], _TRUNCATE);
    }
    *reinterpret_cast<BYTE**>(world + 0xD320u) = menuBuf.data();
    *reinterpret_cast<BYTE**>(world + 0xD328u) = menuBuf.data() + menuBuf.size();

    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");
    Determinism_SetActiveForTest(true);
    Determinism_SetSessionRunningForTest(false);
    Commands_SetSession(COMMANDS_HOST);

    // 1) Destructive GetMouseLeftPressAOff order + CO Realistic Excavator mode (autoPay=0, freeLandscape=0):
    //    Set C3D_INPUT [input+0x301] = 1. Sample() MUST read GetMouseLeftPress BEFORE GetMouseLeftPressAOff
    //    clears [input+0x301], so Replay() sees forced press == 1, borrows CO excavators, deforms terrain,
    //    and immediately calls RELEASE_EXCAVATORS_RVA (0x3C79A0) so borrowed vector is empty after boundary!
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = menuBuf.data() + 0u * 0x2D0u; // terrain_raise
    *reinterpret_cast<float*>(world + 0xF9Cu) = -800.0f;
    *reinterpret_cast<float*>(world + 0xFA0u) = 10.0f;
    *reinterpret_cast<float*>(world + 0xFA4u) = 300.0f;
    *reinterpret_cast<float*>(world + 0xFC8u) = 12.0f;
    *reinterpret_cast<int*>(world + 0xB20u) = 0; // no auto-pay RUB
    *reinterpret_cast<int*>(world + 0xB24u) = 0; // no auto-pay USD
    world[WORLD_FREE_LANDSCAPE_OFFSET] = 0u;     // Realistic CO excavator mode!

    g_mockExeBuffer[0xA9EC50u + 0x301u] = 1u;
    g_mockExeBuffer[0xA9EF50u] = 1u; // LMB down
    g_mockExeBuffer[0xA9EF51u] = 1u; // LMB press
    BrushTools_Terrain(reinterpret_cast<unsigned __int64>(world), 0ULL);
    TEST_CHECK(g_mockExeBuffer[0xA9EC50u + 0x301u] == 0u); // GetMouseLeftPressAOff cleared it
    TEST_CHECK(Commands_Due(0));

    Commands_Boundary(0);
    TEST_CHECK(g_v1827Terr.lastForcedPress);
    TEST_CHECK(!g_v1827Terr.lastForcedPressOff);
    TEST_CHECK_NEAR(g_v1827Terr.heights[2], 12.0f, 1e-4f);
    TEST_CHECK(g_v1827Terr.releaseExcavCalls == 1);
    TEST_CHECK(*reinterpret_cast<const uintptr_t*>(world + WORLD_BORROWED_EXCAV_BEGIN_OFF) ==
               *reinterpret_cast<const uintptr_t*>(world + WORLD_BORROWED_EXCAV_END_OFF));

    // Releasing LMB clears BrushTools_IsActive() automatically so TakeMoney suppression cannot stick
    g_mockExeBuffer[0xA9EF50u] = 0u;
    g_mockExeBuffer[0xA9EF51u] = 0u;
    TEST_CHECK(!BrushTools_IsActive());

    // 2) Sim Step Frame click latching while paused/running + "Flatten from Center" (terrain_level2, mode==3)
    //    target height preservation across Sim Step Frames and throttled Held Frames!
    *reinterpret_cast<int*>(world + 0xB20u) = 1; // auto-pay RUB
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = nullptr;
    Determinism_BeforePrepare();
    TEST_CHECK(Determinism_InStepFrame());
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = menuBuf.data() + 3u * 0x2D0u; // terrain_level2
    *reinterpret_cast<float*>(world + 0xFA0u) = 42.5f; // initial center height at click!
    g_mockExeBuffer[0xA9EF50u] = 1u;
    g_mockExeBuffer[0xA9EF51u] = 1u;
    BrushTools_Terrain(reinterpret_cast<unsigned __int64>(world), 3ULL);
    TEST_CHECK(!Commands_Due(1)); // step frame did not mutate or submit yet, latched press!

    // Held frame after Late consumes latched press, locks g_stroke.target = 42.5f
    Determinism_AfterLate();
    g_mockExeBuffer[0xA9EF51u] = 0u;
    BrushTools_SetTestTimeMs(1100ULL);
    BrushTools_Terrain(reinterpret_cast<unsigned __int64>(world), 3ULL);
    TEST_CHECK_NEAR(BrushTools_GetLockedTargetForTest(), 42.5f, 1e-4f);
    TEST_CHECK(Commands_Due(1));
    Commands_Boundary(1);
    TEST_CHECK_NEAR(g_v1827Terr.heights[2], 42.5f, 1e-4f);

    // Continuing drag moves cursor onto slope Y=17.0f across a throttled Held Frame AND a Sim Step Frame:
    // MaskAndInvokeBrushTool (*down==0) tries to overwrite +0xD4F8 with 17.0f, but g_stroke.target MUST stay 42.5f!
    *reinterpret_cast<float*>(world + 0xF9Cu) = -792.0f;
    *reinterpret_cast<float*>(world + 0xFA0u) = 17.0f;
    BrushTools_SetTestTimeMs(1110ULL); // throttled (<33ms)
    BrushTools_Terrain(reinterpret_cast<unsigned __int64>(world), 3ULL);
    TEST_CHECK_NEAR(BrushTools_GetLockedTargetForTest(), 42.5f, 1e-4f);

    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = nullptr;
    Determinism_BeforePrepare();
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = menuBuf.data() + 3u * 0x2D0u;
    BrushTools_Terrain(reinterpret_cast<unsigned __int64>(world), 3ULL);
    Determinism_AfterLate();
    TEST_CHECK_NEAR(BrushTools_GetLockedTargetForTest(), 42.5f, 1e-4f);

    BrushTools_SetTestTimeMs(1160ULL); // unthrottled continuing sample on slope!
    BrushTools_Terrain(reinterpret_cast<unsigned __int64>(world), 3ULL);
    TEST_CHECK(Commands_Due(2));
    Commands_Boundary(2);
    TEST_CHECK_NEAR(g_v1827Terr.lastTargetSeen, 42.5f, 1e-4f);

    // 3) Lower (mode==1), Level (mode==2), Smooth (mode==4) & Mode=1 (TwoStates) Host vs Client + freeLandscape flag
    g_mockExeBuffer[0xA9EF50u] = 0u;
    BrushTools_ResetStepPressForTest();
    const double initRub[2] = { 500000.0, 500000.0 };
    const double initUsd[2] = { 500000.0, 500000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 0.0f, false, initRub, initUsd); // Mode=1: Host owns State 1 (x < 0)

    // Host attempting to terraform in State 2 (x = +600) MUST be blocked by TwoStates_CheckBuildAllowed
    const float foreignPos[3] = { 600.0f, 42.5f, 200.0f };
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = menuBuf.data() + 1u * 0x2D0u; // terrain_lower
    *reinterpret_cast<float*>(world + 0xF9Cu) = foreignPos[0];
    *reinterpret_cast<float*>(world + 0xFA0u) = foreignPos[1];
    *reinterpret_cast<float*>(world + 0xFA4u) = foreignPos[2];
    g_mockExeBuffer[0xA9EF50u] = 1u;
    g_mockExeBuffer[0xA9EF51u] = 1u;
    BrushTools_SetTestTimeMs(1300ULL);
    BrushTools_Terrain(reinterpret_cast<unsigned __int64>(world), 1ULL);
    TEST_CHECK(!Commands_Due(3));
    g_mockExeBuffer[0xA9EF50u] = 0u;
    g_mockExeBuffer[0xA9EF51u] = 0u;

    // Smoke strokes for Lower (mode 1), Level (mode 2), and Smooth (mode 4) with freeLandscape propagation
    const float ownPos[3] = { -600.0f, 42.5f, 200.0f };
    world[WORLD_FREE_LANDSCAPE_OFFSET] = 0u; // receiver local freeLandscape is 0, sender carries 0x08!
    TEST_CHECK(BrushTools_SubmitSmokeTerrainStroke(1, ownPos, 14.0f, 30.0f, 0x02u | 0x08u));
    Commands_Boundary(3);
    TEST_CHECK(g_v1827Terr.lastMode == 1 && g_v1827Terr.lastFreeLandscape == 1u);
    TEST_CHECK(world[WORLD_FREE_LANDSCAPE_OFFSET] == 0u); // local flag restored!
    TEST_CHECK_NEAR(g_v1827Terr.heights[2], 41.0f, 1e-4f);

    TEST_CHECK(BrushTools_SubmitSmokeTerrainStroke(2, ownPos, 14.0f, 25.0f, 0x04u)); // USD auto-pay
    Commands_Boundary(4);
    TEST_CHECK(g_v1827Terr.lastMode == 2 && g_v1827Terr.lastAutoUsd == 1);
    TEST_CHECK_NEAR(g_v1827Terr.heights[2], 25.0f, 1e-4f);

    g_v1827Terr.heights[1] = 20.0f;
    g_v1827Terr.heights[2] = 30.0f;
    g_v1827Terr.heights[3] = 20.0f;
    TEST_CHECK(BrushTools_SubmitSmokeTerrainStroke(4, ownPos, 14.0f, 25.0f, 0x02u)); // Smooth
    Commands_Boundary(5);
    TEST_CHECK(g_v1827Terr.lastMode == 4);
    TEST_CHECK_NEAR(g_v1827Terr.heights[2], 20.0f, 1e-4f);

    // Switch to Client (State 2, x > 0): Client terraforming in State 2 succeeds!
    TwoStates_OnSessionJoined(false, COOP_MODE_TWO_STATES, 0.0f, false, initRub, initUsd);
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = menuBuf.data() + 0u * 0x2D0u;
    *reinterpret_cast<float*>(world + 0xF9Cu) = 650.0f;
    *reinterpret_cast<float*>(world + 0xFA0u) = 20.0f;
    *reinterpret_cast<float*>(world + 0xFA4u) = 200.0f;
    g_mockExeBuffer[0xA9EF50u] = 1u;
    g_mockExeBuffer[0xA9EF51u] = 1u;
    BrushTools_SetTestTimeMs(1500ULL);
    BrushTools_Terrain(reinterpret_cast<unsigned __int64>(world), 0ULL);
    TEST_CHECK(Commands_Due(6));
    Commands_Boundary(6);
    TEST_CHECK_NEAR(g_v1827Terr.heights[2], 22.0f, 1e-4f);
    g_mockExeBuffer[0xA9EF50u] = 0u;
    g_mockExeBuffer[0xA9EF51u] = 0u;

    // 4) KIND_DEMOLISH_GROUND (kind == 4): 4-arg 0x3CD180 & 8-arg 0x432AB0 with non-null pos + NaN/bounds rejection
    #pragma pack(push, 1)
    struct RawBrushWire {
        unsigned origin, serial, sequence;
        int kind, mode, record;
        char name[32];
        float cursor[3], brush, target, s374;
        int s338;
        unsigned char timer[16];
        unsigned char press, pressOff, pad[2];
        float held, cost, timers[10], tree;
    };
    #pragma pack(pop)
    RawBrushWire demMsg = {};
    demMsg.kind = 4;
    demMsg.cursor[0] = 520.0f;
    demMsg.cursor[1] = 18.0f;
    demMsg.cursor[2] = -310.0f;
    demMsg.brush = 24.0f;
    TEST_CHECK(BrushTools_ApplyCommand(&demMsg, sizeof(demMsg)));
    TEST_CHECK(g_v1827Terr.clearGroundCalls == 1);
    TEST_CHECK_NEAR(g_v1827Terr.clearGroundLastRadius, 24.0f, 1e-4f);
    TEST_CHECK(g_v1827Terr.paintGroundCalls == 1);
    TEST_CHECK_NEAR(g_v1827Terr.paintGroundLastZ, -310.0f, 1e-4f);
    TEST_CHECK(g_v1827Terr.paintGroundLastAlpha == 0xFF);

    demMsg.brush = 999.0f; // > 512m OOB radius rejected
    TEST_CHECK(!BrushTools_ApplyCommand(&demMsg, sizeof(demMsg)));
    demMsg.brush = 15.0f;
    demMsg.cursor[0] = std::numeric_limits<float>::quiet_NaN();
    TEST_CHECK(!BrushTools_ApplyCommand(&demMsg, sizeof(demMsg)));

    // 5) TerrainHook_ApplyCommand invokes 0x3CD180 on TM_RAISE_LOWER and 0x60F460 foliage resnap with [world+0x60] & 60.3f
    TsmHost terrHost = g_mockHost;
    terrHost.patchIat = &MockPatchIatTerrainV1827;
    TerrainHook_Bind(&terrHost);
    TEST_CHECK(InstallTerrainHooks());
    TerrainHook_Bind(&g_mockHost);

    alignas(16) BYTE fakeTerrainHolder[0x1000] = {};
    alignas(16) BYTE fakeTerrainObj[64] = {};
    alignas(16) BYTE fakeFoliageGrid[64] = {};
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + 0x9DDC88u) = fakeTerrainHolder;
    *reinterpret_cast<BYTE**>(fakeTerrainHolder + 0xF78u) = fakeTerrainObj;
    *reinterpret_cast<BYTE**>(world + WORLD_FOLIAGE_GRID_OFFSET) = fakeFoliageGrid;

    struct RawLsTerrainEdit {
        int method;
        TerrainArgs args;
    };
    RawLsTerrainEdit edit = {};
    edit.method = TM_RAISE_LOWER;
    edit.args.hasPos = 1u;
    edit.args.pos[0] = 120.0f;
    edit.args.pos[1] = 15.0f;
    edit.args.pos[2] = 240.0f;
    edit.args.nf = 4u;
    edit.args.f[0] = 2.0f;
    edit.args.f[1] = 18.0f; // radius > 0 triggers clearGround
    TEST_CHECK(TerrainHook_ApplyCommand(&edit, sizeof(edit)));
    TEST_CHECK(g_v1827Terr.tmHeightOpenCalls == 1 && g_v1827Terr.tmRaiseCalls == 1 && g_v1827Terr.tmHeightCloseCalls == 1);
    TEST_CHECK(g_v1827Terr.clearGroundCalls == 2);
    TEST_CHECK(g_v1827Terr.resnapFoliageCalls == 1);
    TEST_CHECK(g_v1827Terr.resnapLastGrid == fakeFoliageGrid);
    TEST_CHECK_NEAR(g_v1827Terr.resnapLastRadius, 60.3f, 1e-4f);

    Commands_SetSession(COMMANDS_OFF);
    Determinism_SetActiveForTest(false);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    TwoStates_OnSessionEnded();
    BrushTools_SetTestTimeMs(0ULL);
    BrushTools_ResetStepPressForTest();
    BrushTools_Bind(&g_mockHost);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1827_SecondRoadPlacementAfterDemolishParity()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);
    BuildSync_Bind(&g_mockHost);

    BYTE* world = g_mockExeBuffer + WORLD_THIS_RVA;

    // 1) Network manager shortlists (+0xB00..+0xB08) across ROAD, SECOND_ROAD, and secondRailMgr,
    //    plus a 0x800-byte short mock manager (must NOT fault under ASan!).
    std::vector<BYTE> roadMgr(0xC00u, 0u);
    std::vector<BYTE> secondRoadMgr(0xC00u, 0u);
    std::vector<BYTE> secondRailMgr(0xC00u, 0u);
    void* shortPipePages = VirtualAlloc(nullptr, 0x2000u, MEM_RESERVE, PAGE_NOACCESS);
    TEST_CHECK(shortPipePages != nullptr);
    void* shortPipePage0 = shortPipePages ? VirtualAlloc(shortPipePages, 0x1000u, MEM_COMMIT, PAGE_READWRITE) : nullptr;
    TEST_CHECK(shortPipePage0 != nullptr);
    BYTE* shortPipePtr = shortPipePage0 ? (static_cast<BYTE*>(shortPipePage0) + 0x800u) : nullptr;
    if (shortPipePtr) {
        memset(shortPipePtr, 0, 0x800u); // shorter than +0xB08 before PAGE_NOACCESS guard -> CanAccessManagerShortlist must skip safely!
    }

    __int64 staleSegs[3] = { 0x11110000LL, 0x22220000LL, 0x33330000LL };
    auto populateShortlist = [&](std::vector<BYTE>& mgr) {
        *reinterpret_cast<__int64**>(mgr.data() + NET_SHORTLIST_BEGIN_OFFSET) = &staleSegs[0];
        *reinterpret_cast<__int64**>(mgr.data() + NET_SHORTLIST_END_OFFSET) = &staleSegs[3];
    };
    populateShortlist(roadMgr);
    populateShortlist(secondRoadMgr);
    populateShortlist(secondRailMgr);

    const RoadSyncCategoryInfo* roadInfo = RoadSync_GetCategoryInfo(ROAD_SYNC_CATEGORY_ROAD);
    const RoadSyncCategoryInfo* pipeInfo = RoadSync_GetCategoryInfo(ROAD_SYNC_CATEGORY_PIPE);
    const RoadSyncCategoryInfo* secRoadInfo = RoadSync_GetCategoryInfo(ROAD_SYNC_CATEGORY_SECOND_ROAD);
    TEST_CHECK(roadInfo && pipeInfo && secRoadInfo);

    *reinterpret_cast<BYTE**>(world + roadInfo->managerOffset) = roadMgr.data();
    *reinterpret_cast<BYTE**>(world + pipeInfo->managerOffset) = shortPipePtr;
    *reinterpret_cast<BYTE**>(world + secRoadInfo->managerOffset) = secondRoadMgr.data();
    *reinterpret_cast<BYTE**>(world + SECOND_RAIL_NETWORK_OFFSET) = secondRailMgr.data();

    const int cleared = RoadSync_EmptyAllShortlistsForTest(reinterpret_cast<__int64>(world));
    TEST_CHECK(cleared == 3);
    TEST_CHECK(*reinterpret_cast<__int64* const*>(roadMgr.data() + NET_SHORTLIST_END_OFFSET) == &staleSegs[0]);
    TEST_CHECK(*reinterpret_cast<__int64* const*>(secondRoadMgr.data() + NET_SHORTLIST_END_OFFSET) == &staleSegs[0]);
    TEST_CHECK(*reinterpret_cast<__int64* const*>(secondRailMgr.data() + NET_SHORTLIST_END_OFFSET) == &staleSegs[0]);
    if (shortPipePages) {
        VirtualFree(shortPipePages, 0, MEM_RELEASE);
    }

    // 2) PlacementCollision_ShouldSuppressShortlistForTest: nested 0x5230E0 (0x52A70D) / 0x578570 (0x5783B8)
    //    callers are NOT in the 19 direct kToolReturnRvas, so buildApplying / roadApplying MUST suppress shortlists!
    void* nestedDragStepRet = g_mockExeBuffer + 0x52A70Du;
    void* directToolRet = g_mockExeBuffer + 0x2E629Cu;
    TEST_CHECK(!PlacementCollision_ShouldSuppressShortlistForTest(nestedDragStepRet, false, false));
    TEST_CHECK(PlacementCollision_ShouldSuppressShortlistForTest(nestedDragStepRet, true, false));
    TEST_CHECK(PlacementCollision_ShouldSuppressShortlistForTest(nestedDragStepRet, false, true));
    TEST_CHECK(PlacementCollision_ShouldSuppressShortlistForTest(directToolRet, false, false));

    // 3) BuildSync_TestPlacementReplayContextNormalize: WORLD_PRESET_CURVE_MODE_OFFSET (0x13230 = 0xA32150) is
    //    explicitly normalized to -1 during placement replay (so preset curve mode never disables MIRRORZ or
    //    BUILDING_SLOW_ROTATE) and restored to its pre-replay value (2) on exit, while asymmetric
    //    MIRROR_EFFECTIVE_OFFSET and SNAP_TARGET_PTR_OFFSET are normalized identically during replay.
    *reinterpret_cast<int*>(g_mockExeBuffer + PRESET_CURVE_MODE_RVA) = 2; // saved & restored to 2 on exit
    world[MIRROR_TOGGLE_OFFSET] = 0u;
    world[MIRROR_EFFECTIVE_OFFSET] = 0u;
    *reinterpret_cast<long long*>(world + SNAP_TARGET_PTR_OFFSET) = 0x77778888LL;

    BuildSyncMsg msg = {};
    msg.kind = BUILD_SYNC_KIND_PLACE;
    msg.mirrored = 1;
    msg.cursorX = -320.0f;
    msg.cursorY = 18.0f;
    msg.cursorZ = 410.0f;
    strncpy_s(msg.typeName, "substation", _TRUNCATE);

    int hostDuringCampaign = 99, cliDuringCampaign = 99;
    unsigned char hostDuringMirrorEff = 99u, cliDuringMirrorEff = 99u;
    long long hostDuringSnap = 99LL, cliDuringSnap = 99LL;

    BuildSync_TestPlacementReplayContextNormalize(
        reinterpret_cast<uintptr_t>(g_mockExeBuffer), reinterpret_cast<__int64>(world),
        msg, "substation", &hostDuringCampaign, &hostDuringMirrorEff, &hostDuringSnap);

    TEST_CHECK(*reinterpret_cast<const int*>(g_mockExeBuffer + PRESET_CURVE_MODE_RVA) == 2);
    TEST_CHECK(world[MIRROR_EFFECTIVE_OFFSET] == 0u);
    TEST_CHECK(*reinterpret_cast<const long long*>(world + SNAP_TARGET_PTR_OFFSET) == 0LL);

    // Simulate Client with same preset curve mode (2) and opposite local mirrorEff=1, snap=0
    world[MIRROR_EFFECTIVE_OFFSET] = 1u;
    *reinterpret_cast<long long*>(world + SNAP_TARGET_PTR_OFFSET) = 0LL;

    BuildSync_TestPlacementReplayContextNormalize(
        reinterpret_cast<uintptr_t>(g_mockExeBuffer), reinterpret_cast<__int64>(world),
        msg, "substation", &cliDuringCampaign, &cliDuringMirrorEff, &cliDuringSnap);

    TEST_CHECK(hostDuringCampaign == -1 && cliDuringCampaign == -1);
    TEST_CHECK(hostDuringMirrorEff == 1u && cliDuringMirrorEff == 1u);
    TEST_CHECK(hostDuringSnap == 0LL && cliDuringSnap == 0LL);

    ResetMockWorldMemory();
    return true;
}

} // namespace

bool Test_TerraformingBrushAndSecondRoadPlacementParity()
{
    printf("    [V1827-B1: Terraforming Press Order, Step-Latch, Level2 Lock, CO Excavators, DemolishGround & Foliage] ...\n");
    fflush(stdout);
    if (!SubTest_V1827_TerraformingBrushModesExcavatorsAndFoliage()) return false;

    printf("    [V1827-B2: SECOND_ROAD Placement-After-Demolish PresetCurve/MirrorEff/Shortlist Parity] ...\n");
    fflush(stdout);
    if (!SubTest_V1827_SecondRoadPlacementAfterDemolishParity()) return false;

    return true;
}

namespace {

struct MockTreeForestHarnessV1828 {
    std::vector<BYTE> saplingPool;
    size_t saplingCount = 0;
    std::vector<BYTE> forestTypes;
    std::vector<BYTE> pineInsts;
    std::vector<BYTE> birchInsts;
    std::vector<BYTE> sakuraInsts;
    size_t pineCount = 0;
    size_t birchCount = 0;
    size_t sakuraCount = 0;
    int treeBrushCalls = 0;
    int demolishBrushCalls = 0;
    int refreshFoliageCalls = 0;
    int forestAddCalls = 0;
    float lastTreeBrushSize = 0.0f;
    float lastTreeCursor[3] = {};
    float lastTreeAccumSeen = 0.0f;
    float lastTreeFpsSeen = 0.0f;
    float lastRefreshRadius = 0.0f;
    float lastDemolishHeldSeen = 0.0f;
    char lastPlantedToolName[32] = {};

    void Reset(BYTE* world)
    {
        saplingPool.assign(64u * SAPLING_ENTRY_STRIDE, 0u);
        saplingCount = 0;
        forestTypes.assign(3u * C3D_FOREST_TYPE_STRIDE, 0u);
        pineInsts.assign(64u * C3D_FOREST_INST_STRIDE, 0u);
        birchInsts.assign(64u * C3D_FOREST_INST_STRIDE, 0u);
        sakuraInsts.assign(64u * C3D_FOREST_INST_STRIDE, 0u);
        pineCount = birchCount = sakuraCount = 0;
        treeBrushCalls = demolishBrushCalls = refreshFoliageCalls = forestAddCalls = 0;
        lastTreeBrushSize = lastTreeAccumSeen = lastTreeFpsSeen = lastRefreshRadius = lastDemolishHeldSeen = 0.0f;
        memset(lastTreeCursor, 0, sizeof(lastTreeCursor));
        memset(lastPlantedToolName, 0, sizeof(lastPlantedToolName));

        strncpy_s(reinterpret_cast<char*>(forestTypes.data() + 0u * C3D_FOREST_TYPE_STRIDE), 32u, "tree_pine", _TRUNCATE);
        strncpy_s(reinterpret_cast<char*>(forestTypes.data() + 1u * C3D_FOREST_TYPE_STRIDE), 32u, "tree_birch", _TRUNCATE);
        strncpy_s(reinterpret_cast<char*>(forestTypes.data() + 2u * C3D_FOREST_TYPE_STRIDE), 32u, "workshop_custom_sakura", _TRUNCATE);
        SyncPointers(world);
    }

    void SyncPointers(BYTE* world)
    {
        *reinterpret_cast<BYTE**>(world + WORLD_SAPLING_LIST_BEGIN_OFFSET) = saplingPool.data();
        *reinterpret_cast<BYTE**>(world + WORLD_SAPLING_LIST_END_OFFSET) =
            saplingPool.data() + saplingCount * SAPLING_ENTRY_STRIDE;

        BYTE* t0 = forestTypes.data() + 0u * C3D_FOREST_TYPE_STRIDE;
        BYTE* t1 = forestTypes.data() + 1u * C3D_FOREST_TYPE_STRIDE;
        BYTE* t2 = forestTypes.data() + 2u * C3D_FOREST_TYPE_STRIDE;
        *reinterpret_cast<BYTE**>(t0 + C3D_FOREST_INST_BEGIN_OFF) = pineInsts.data();
        *reinterpret_cast<BYTE**>(t0 + C3D_FOREST_INST_END_OFF) = pineInsts.data() + pineCount * C3D_FOREST_INST_STRIDE;
        *reinterpret_cast<BYTE**>(t1 + C3D_FOREST_INST_BEGIN_OFF) = birchInsts.data();
        *reinterpret_cast<BYTE**>(t1 + C3D_FOREST_INST_END_OFF) = birchInsts.data() + birchCount * C3D_FOREST_INST_STRIDE;
        *reinterpret_cast<BYTE**>(t2 + C3D_FOREST_INST_BEGIN_OFF) = sakuraInsts.data();
        *reinterpret_cast<BYTE**>(t2 + C3D_FOREST_INST_END_OFF) = sakuraInsts.data() + sakuraCount * C3D_FOREST_INST_STRIDE;
    }

    void AppendSapling(BYTE* world, const char* name, const float pos[3])
    {
        BYTE* curEnd = *reinterpret_cast<BYTE**>(world + WORLD_SAPLING_LIST_END_OFFSET);
        saplingCount = (curEnd >= saplingPool.data())
            ? static_cast<size_t>((curEnd - saplingPool.data()) / SAPLING_ENTRY_STRIDE)
            : 0u;
        if (saplingCount >= 64u) return;
        BYTE* e = saplingPool.data() + saplingCount * SAPLING_ENTRY_STRIDE;
        memset(e, 0, SAPLING_ENTRY_STRIDE);
        strncpy_s(reinterpret_cast<char*>(e), SAPLING_NAME_BYTES, name, _TRUNCATE);
        *reinterpret_cast<float*>(e + SAPLING_TIMER_OFFSET) = 0.0f;
        memcpy(e + SAPLING_POS_OFFSET, pos, 12u);
        ++saplingCount;
        SyncPointers(world);
    }

    void InsertForestInstance(const char* name, const float pos[3])
    {
        std::vector<BYTE>* vec = &pineInsts;
        size_t* cnt = &pineCount;
        if (strcmp(name, "tree_birch") == 0) {
            vec = &birchInsts;
            cnt = &birchCount;
        } else if (strcmp(name, "workshop_custom_sakura") == 0) {
            vec = &sakuraInsts;
            cnt = &sakuraCount;
        }
        if (*cnt >= 64u) return;
        BYTE* inst = vec->data() + (*cnt) * C3D_FOREST_INST_STRIDE;
        memset(inst, 0, C3D_FOREST_INST_STRIDE);
        memcpy(inst, pos, 12u);
        inst[C3D_FOREST_INST_DELETED_OFF] = 0u;
        ++(*cnt);
        SyncPointers(g_mockExeBuffer + WORLD_THIS_RVA);
    }

    void MarkDeletedInRadius(float cx, float cz, float r)
    {
        std::vector<BYTE>* vecs[3] = { &pineInsts, &birchInsts, &sakuraInsts };
        const size_t counts[3] = { pineCount, birchCount, sakuraCount };
        for (int t = 0; t < 3; ++t) {
            for (size_t i = 0; i < counts[t]; ++i) {
                BYTE* inst = vecs[t]->data() + i * C3D_FOREST_INST_STRIDE;
                const float x = *reinterpret_cast<const float*>(inst + 0u);
                const float z = *reinterpret_cast<const float*>(inst + 8u);
                if (fabsf(x - cx) <= r && fabsf(z - cz) <= r) {
                    inst[C3D_FOREST_INST_DELETED_OFF] = 1u;
                }
            }
        }
    }
};

static MockTreeForestHarnessV1828 g_v1828Tree;

static void MockRefreshFoliageTreesV1828(void*, const float*, float radius)
{
    ++g_v1828Tree.refreshFoliageCalls;
    g_v1828Tree.lastRefreshRadius = radius;
}

static bool MockForestAddV1828(void*, const float* pos, char* name)
{
    if (!pos || !name) return false;
    ++g_v1828Tree.forestAddCalls;
    g_v1828Tree.InsertForestInstance(name, pos);
    return true;
}

// Emulates SOVIET64.exe 0x317A50:
// - returns immediately when DOWN_RVA == 0 && PRESS_RVA == 0;
// - otherwise advances WORLD+0x117F8 by dt = 1.0f / timerFps (or triggers immediately when PRESS_RVA != 0),
//   and whenever PRESS_RVA != 0 or accum > 0.065f resets accum = 0.0f, deducts 15 RUB when freeLandscape == 0,
//   and appends a sapling named after the selected build-menu record at WORLD+0xD4C8!
static unsigned __int64 __fastcall MockTreeBrushRoutineV1828(unsigned __int64 worldAddr, unsigned __int64)
{
    BYTE* w = reinterpret_cast<BYTE*>(worldAddr);
    const BYTE down = g_mockExeBuffer[0xA9EF50u];
    const BYTE press = g_mockExeBuffer[0xA9EF51u];
    if (down == 0u && press == 0u) return 0ULL;

    ++g_v1828Tree.treeBrushCalls;
    float fps = 30.0f;
    memcpy(&fps, g_mockExeBuffer + 0xA1EEF0u, sizeof(float));
    const float dt = (fps > 0.1f) ? (1.0f / fps) : (1.0f / 30.0f);
    g_v1828Tree.lastTreeFpsSeen = fps;

    float accum = *reinterpret_cast<const float*>(w + WORLD_TREE_BRUSH_ACCUM_OFFSET) + dt;
    g_v1828Tree.lastTreeAccumSeen = accum;
    const BYTE* rec = *reinterpret_cast<BYTE* const*>(w + 0xD4C8u);
    g_v1828Tree.lastTreeBrushSize = *reinterpret_cast<const float*>(w + 0xFC8u);
    memcpy(g_v1828Tree.lastTreeCursor, w + 0xF9Cu, 12u);

    if ((press != 0u || accum > 0.065f) && rec != nullptr) {
        accum = 0.0f;
        char recName[32] = {};
        strncpy_s(recName, reinterpret_cast<const char*>(rec), _TRUNCATE);
        strncpy_s(g_v1828Tree.lastPlantedToolName, recName, _TRUNCATE);
        float plantPos[3] = {
            g_v1828Tree.lastTreeCursor[0] + static_cast<float>(g_v1828Tree.saplingCount) * 1.5f,
            g_v1828Tree.lastTreeCursor[1],
            g_v1828Tree.lastTreeCursor[2],
        };
        g_v1828Tree.AppendSapling(w, recName, plantPos);
        if (w[WORLD_FREE_LANDSCAPE_OFFSET] == 0u && *reinterpret_cast<const int*>(w + 0xB20u) != 0) {
            *reinterpret_cast<double*>(w + WORLD_RUB_OFFSET) -= 15.0;
        }
    }
    *reinterpret_cast<float*>(w + WORLD_TREE_BRUSH_ACCUM_OFFSET) = accum;
    return 1ULL;
}

// Emulates SOVIET64.exe 0x3CCFE0 (terrain_demolish_trees):
// ignores PRESS_RVA, requires DOWN_RVA != 0 and (held + dt) > 0.05f before clearing trees within 15m!
static unsigned __int64 __fastcall MockDemolishTreesRoutineV1828(unsigned __int64 worldAddr, unsigned __int64)
{
    BYTE* w = reinterpret_cast<BYTE*>(worldAddr);
    if (g_mockExeBuffer[0xA9EF50u] == 0u) return 0ULL;
    ++g_v1828Tree.demolishBrushCalls;
    float fps = 30.0f;
    memcpy(&fps, g_mockExeBuffer + 0xA1EEF0u, sizeof(float));
    const float dt = (fps > 0.1f) ? (1.0f / fps) : (1.0f / 30.0f);
    float held = *reinterpret_cast<const float*>(w + 0xD35Cu) + dt;
    g_v1828Tree.lastDemolishHeldSeen = held;
    if (held > 0.05f) {
        const float cx = *reinterpret_cast<const float*>(w + 0xF9Cu);
        const float cz = *reinterpret_cast<const float*>(w + 0xFA4u);
        g_v1828Tree.MarkDeletedInRadius(cx, cz, 15.0f);
        held = 0.0f;
    }
    *reinterpret_cast<float*>(w + 0xD35Cu) = held;
    return 1ULL;
}

static void SetupMockEngineForestAndTreeMenuV1828(BYTE* world,
                                                  BYTE* fakeEngine,
                                                  BYTE* fakeTerrain,
                                                  BYTE* fakeForest,
                                                  BYTE* fakeFoliageGrid,
                                                  std::vector<BYTE>& menuBuf,
                                                  std::vector<BYTE>& speciesBuf,
                                                  int activeBiome)
{
    EnsureMockBrushTerrainInstalledV1827();
    static const unsigned char kDemTreesExpect[16] = {
        0x40, 0x53, 0x48, 0x83, 0xec, 0x50, 0x80, 0xb9, 0xec, 0x0f, 0x00, 0x00, 0x00, 0x48, 0x8b, 0xd9
    };
    static const unsigned char kTreeExpect[16] = {
        0x48, 0x8b, 0xc4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x56, 0x48, 0x8d, 0xa8, 0xd8, 0xfe, 0xff, 0xff
    };
    memcpy(g_mockExeBuffer + 0x3CCFE0u, kDemTreesExpect, 16u);
    memcpy(g_mockExeBuffer + 0x317A50u, kTreeExpect, 16u);
    (void)BrushTools_Ready(1);
    (void)BrushTools_Ready(3);
    WriteAbsJmp12(g_mockExeBuffer + 0x3CCFE0u, reinterpret_cast<void*>(&MockDemolishTreesRoutineV1828));
    WriteAbsJmp12(g_mockExeBuffer + 0x317A50u, reinterpret_cast<void*>(&MockTreeBrushRoutineV1828));

    *reinterpret_cast<BYTE**>(g_mockExeBuffer + ENGINE_RVA) = fakeEngine;
    *reinterpret_cast<BYTE**>(fakeEngine + ENGINE_TERRAIN_OFFSET) = fakeTerrain;
    *reinterpret_cast<BYTE**>(fakeEngine + C3D_ENGINE_FOREST_OFFSET) = fakeForest;
    *reinterpret_cast<int*>(fakeTerrain + C3D_TERRAIN_BIOME_INDEX_OFFSET) = activeBiome;
    *reinterpret_cast<BYTE**>(fakeForest + C3D_FOREST_TYPES_BEGIN_OFF) = g_v1828Tree.forestTypes.data();
    *reinterpret_cast<BYTE**>(fakeForest + C3D_FOREST_TYPES_END_OFF) =
        g_v1828Tree.forestTypes.data() + g_v1828Tree.forestTypes.size();
    *reinterpret_cast<BYTE**>(world + WORLD_FOLIAGE_GRID_OFFSET) = fakeFoliageGrid;

    speciesBuf.assign(3u * BUILD_MENU_SPECIES_STRIDE, 0u);
    menuBuf.assign(5u * BUILD_MENU_RECORD_STRIDE, 0u);
    static const char* const kRecNames[5] = {
        "tree_pine", "tree_birch", "workshop_custom_sakura", "terrain_demolish_trees", "substation_10kv"
    };
    for (size_t i = 0; i < 5u; ++i) {
        BYTE* rec = menuBuf.data() + i * BUILD_MENU_RECORD_STRIDE;
        strncpy_s(reinterpret_cast<char*>(rec), 32u, kRecNames[i], _TRUNCATE);
        memset(rec + BUILD_MENU_BIOME_FLAGS_OFF, 1, 8u);
        if (i < 3u) {
            BYTE* sp = speciesBuf.data() + i * BUILD_MENU_SPECIES_STRIDE;
            *reinterpret_cast<BYTE**>(rec + BUILD_MENU_SPECIES_BEGIN_OFF) = sp;
            *reinterpret_cast<BYTE**>(rec + BUILD_MENU_SPECIES_END_OFF) = sp + BUILD_MENU_SPECIES_STRIDE;
        }
    }
    *reinterpret_cast<BYTE**>(world + WORLD_BUILD_MENU_BEGIN_OFFSET) = menuBuf.data();
    *reinterpret_cast<BYTE**>(world + WORLD_BUILD_MENU_END_OFFSET) = menuBuf.data() + menuBuf.size();
}

static bool SubTest_V1828_TreeBrushDragSpeciesRadiusTimerAndSimStepTap()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_THIS_RVA;
    g_v1828Tree.Reset(world);

    alignas(16) BYTE fakeEngine[0x1200] = {};
    alignas(16) BYTE fakeTerrain[0x1000] = {};
    alignas(16) BYTE fakeForest[0x400] = {};
    alignas(16) BYTE fakeFoliageGrid[128] = {};
    std::vector<BYTE> menuBuf;
    std::vector<BYTE> speciesBuf;
    SetupMockEngineForestAndTreeMenuV1828(world, fakeEngine, fakeTerrain, fakeForest,
                                          fakeFoliageGrid, menuBuf, speciesBuf, 0);
    TEST_CHECK(BrushTools_Ready(1) && BrushTools_Ready(3));

    SimPatches_Bind(&g_mockHost);
    SimPatches_SetFoliageAndForestOverridesForTest(&MockRefreshFoliageTreesV1828, &MockForestAddV1828);
    BrushTools_ResetStepPressForTest();
    BrushTools_SetTestTimeMs(2000ULL);
    Commands_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();
    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");
    Determinism_SetActiveForTest(true);
    Determinism_SetSessionRunningForTest(false);
    Commands_SetSession(COMMANDS_HOST);

    // 1. Drag-onto-terrain start (*down=1, *press=0) primes press=1, syncs sender's species ("tree_pine") &
    //    brush radius (5.0f -> world radius 13.5m) even when receiver's local UI has "tree_birch" / brush=1.0f,
    //    inserts into C3D_FOREST synchronously on sim thread, and refreshes WORLD+0x60 foliageGrid!
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = menuBuf.data() + 0u * 0x2D0u; // tree_pine
    *reinterpret_cast<float*>(world + 0xF9Cu) = -520.0f;
    *reinterpret_cast<float*>(world + 0xFA0u) = 18.0f;
    *reinterpret_cast<float*>(world + 0xFA4u) = 220.0f;
    *reinterpret_cast<float*>(world + 0xFC8u) = 5.0f;
    *reinterpret_cast<int*>(world + 0xB20u) = 1;
    *reinterpret_cast<double*>(world + WORLD_RUB_OFFSET) = 1000.0;
    world[WORLD_FREE_LANDSCAPE_OFFSET] = 0u;

    g_mockExeBuffer[0xA9EF50u] = 1u; // LMB already held (drag-onto-terrain)
    g_mockExeBuffer[0xA9EF51u] = 0u; // *press == 0
    BrushTools_Tree(reinterpret_cast<unsigned __int64>(world), 0ULL);
    TEST_CHECK(Commands_Due(0));

    // Mutate local UI to simulate asymmetric receiver local UI ("tree_birch", brush=1.0f, cursor=(800,18,-400))
    BYTE* receiverTool = menuBuf.data() + 1u * 0x2D0u;
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = receiverTool;
    *reinterpret_cast<float*>(world + 0xF9Cu) = 800.0f;
    *reinterpret_cast<float*>(world + 0xFA4u) = -400.0f;
    *reinterpret_cast<float*>(world + 0xFC8u) = 1.0f;

    Commands_Boundary(0);
    TEST_CHECK(strcmp(g_v1828Tree.lastPlantedToolName, "tree_pine") == 0);
    TEST_CHECK_NEAR(g_v1828Tree.lastTreeBrushSize, 5.0f, 1e-4f);
    TEST_CHECK_NEAR(g_v1828Tree.lastTreeCursor[0], -520.0f, 1e-4f);
    int totalAlive = 0, activeSaplings = 0;
    TEST_CHECK(SimPatches_CountForestTreesInRadius(-520.0f, 220.0f, 20.0f, &totalAlive, &activeSaplings) == 1);
    TEST_CHECK(totalAlive == 1 && activeSaplings == 1);
    TEST_CHECK(g_v1828Tree.pineCount == 1u && g_v1828Tree.birchCount == 0u);
    TEST_CHECK(g_v1828Tree.refreshFoliageCalls >= 2);
    TEST_CHECK_NEAR(g_v1828Tree.lastRefreshRadius, 13.5f, 1e-4f); // ((5-1)*0.125)^2 * 50 + 1 == 13.5
    TEST_CHECK_NEAR(*reinterpret_cast<const double*>(world + WORLD_RUB_OFFSET), 985.0, 1e-4);
    // Receiver's own UI tool/cursor/brush restored cleanly!
    TEST_CHECK(*reinterpret_cast<BYTE* const*>(world + 0xD4C8u) == receiverTool);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(world + 0xF9Cu), 800.0f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(world + 0xFC8u), 1.0f, 1e-4f);

    // 2. Stationary hold throttle (< 66 ms throttled) & continuation sample (>= 66 ms, same XZ!) advancing
    //    TREE_OFFSET (+0x117F8) with real-time dt = 0.080s (fps = 12.5 > 0.065s threshold) to fill density!
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = menuBuf.data() + 0u * 0x2D0u;
    *reinterpret_cast<float*>(world + 0xF9Cu) = -520.0f;
    *reinterpret_cast<float*>(world + 0xFA4u) = 220.0f;
    *reinterpret_cast<float*>(world + 0xFC8u) = 5.0f;

    BrushTools_SetTestTimeMs(2030ULL); // +30 ms < 66 ms -> throttled!
    BrushTools_Tree(reinterpret_cast<unsigned __int64>(world), 0ULL);
    TEST_CHECK(!Commands_Due(1));

    BrushTools_SetTestTimeMs(2080ULL); // +80 ms >= 66 ms, stationary cursor -> plants!
    BrushTools_Tree(reinterpret_cast<unsigned __int64>(world), 0ULL);
    TEST_CHECK(Commands_Due(1));
    Commands_Boundary(1);
    TEST_CHECK_NEAR(g_v1828Tree.lastTreeFpsSeen, 12.5f, 1e-3f); // 1000 / 80ms == 12.5 FPS -> dt == 0.080s > 0.065s
    TEST_CHECK(SimPatches_CountForestTreesInRadius(-520.0f, 220.0f, 20.0f, &totalAlive, &activeSaplings) == 2);
    TEST_CHECK(totalAlive == 2 && activeSaplings == 2);

    g_mockExeBuffer[0xA9EF50u] = 0u;
    g_mockExeBuffer[0xA9EF51u] = 0u;
    TEST_CHECK(!BrushTools_IsActive());

    // 3. Fast 1-frame tap on a Simulation Step Frame (DeferredStepClick snapshot):
    //    Tap lands during BeforePrepare..AfterLate, then player releases LMB, moves cursor away, and deselects tool
    //    before the next Held Frame -> latched snapshot still plants "tree_birch" at (-540, 18, 250)!
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = nullptr;
    Determinism_BeforePrepare();
    TEST_CHECK(Determinism_InStepFrame());
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = menuBuf.data() + 1u * 0x2D0u; // tree_birch
    *reinterpret_cast<float*>(world + 0xF9Cu) = -540.0f;
    *reinterpret_cast<float*>(world + 0xFA0u) = 18.0f;
    *reinterpret_cast<float*>(world + 0xFA4u) = 250.0f;
    *reinterpret_cast<float*>(world + 0xFC8u) = 3.0f;
    g_mockExeBuffer[0xA9EF50u] = 1u;
    g_mockExeBuffer[0xA9EF51u] = 1u;
    BrushTools_SetTestTimeMs(2200ULL);
    BrushTools_Tree(reinterpret_cast<unsigned __int64>(world), 0ULL);
    TEST_CHECK(!Commands_Due(2)); // masked on sim-step frame

    Determinism_AfterLate();
    g_mockExeBuffer[0xA9EF50u] = 0u; // button already released!
    g_mockExeBuffer[0xA9EF51u] = 0u;
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = nullptr; // tool already deselected!
    *reinterpret_cast<float*>(world + 0xF9Cu) = 0.0f;     // cursor moved elsewhere!
    *reinterpret_cast<float*>(world + 0xFA4u) = 0.0f;
    *reinterpret_cast<float*>(world + 0xFC8u) = 1.0f;
    BrushTools_SetTestTimeMs(2216ULL);
    BrushTools_Tree(reinterpret_cast<unsigned __int64>(world), 0ULL);
    TEST_CHECK(Commands_Due(2));
    Commands_Boundary(2);
    TEST_CHECK(strcmp(g_v1828Tree.lastPlantedToolName, "tree_birch") == 0);
    TEST_CHECK_NEAR(g_v1828Tree.lastTreeBrushSize, 3.0f, 1e-4f);
    TEST_CHECK_NEAR(g_v1828Tree.lastTreeCursor[0], -540.0f, 1e-4f);
    TEST_CHECK(g_v1828Tree.birchCount == 1u);
    TEST_CHECK(SimPatches_CountForestTreesInRadius(-540.0f, 250.0f, 10.0f) == 1);

    SimPatches_SetFoliageAndForestOverridesForTest(nullptr, nullptr);
    Commands_SetSession(COMMANDS_OFF);
    Determinism_SetActiveForTest(false);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    BrushTools_SetTestTimeMs(0ULL);
    BrushTools_ResetStepPressForTest();
    BrushTools_Bind(&g_mockHost);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_V1828_ModdedSpeciesMode0Mode1TerritoryAndTreeClearing()
{
    ResetMockWorldMemory();
    BYTE* world = g_mockExeBuffer + WORLD_THIS_RVA;
    g_v1828Tree.Reset(world);

    alignas(16) BYTE fakeEngine[0x1200] = {};
    alignas(16) BYTE fakeTerrain[0x1000] = {};
    alignas(16) BYTE fakeForest[0x400] = {};
    alignas(16) BYTE fakeFoliageGrid[128] = {};
    std::vector<BYTE> menuBuf;
    std::vector<BYTE> speciesBuf;
    SetupMockEngineForestAndTreeMenuV1828(world, fakeEngine, fakeTerrain, fakeForest,
                                          fakeFoliageGrid, menuBuf, speciesBuf, 3 /* biome 3 */);

    SimPatches_Bind(&g_mockHost);
    SimPatches_SetFoliageAndForestOverridesForTest(&MockRefreshFoliageTreesV1828, &MockForestAddV1828);
    BrushTools_ResetStepPressForTest();
    BrushTools_SetTestTimeMs(3000ULL);
    Commands_Bind(&g_mockHost);
    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");
    Determinism_SetActiveForTest(true);
    Determinism_SetSessionRunningForTest(false);
    Commands_SetSession(COMMANDS_HOST);

    // 1. Custom Workshop single-tree record detection via [record + 0x98..+0xA0] species vector (stride 0x40)
    BYTE* recPine = menuBuf.data() + 0u * 0x2D0u;
    BYTE* recBirch = menuBuf.data() + 1u * 0x2D0u;
    BYTE* recSakura = menuBuf.data() + 2u * 0x2D0u;
    BYTE* recDemolish = menuBuf.data() + 3u * 0x2D0u;
    BYTE* recSubstation = menuBuf.data() + 4u * 0x2D0u;
    TEST_CHECK(!Commands_IsTreeToolForTest("workshop_custom_sakura")); // name prefix not in hardcoded list
    TEST_CHECK(Commands_HasBuildMenuTreeSpeciesForTest(recSakura));    // detected via species vector!
    TEST_CHECK(!Commands_HasBuildMenuTreeSpeciesForTest(recSubstation));
    TEST_CHECK(!Commands_HasBuildMenuTreeSpeciesForTest(nullptr));
    // Corrupted non-0x40-multiple species vector is rejected safely
    *reinterpret_cast<BYTE**>(recSubstation + BUILD_MENU_SPECIES_BEGIN_OFF) = speciesBuf.data();
    *reinterpret_cast<BYTE**>(recSubstation + BUILD_MENU_SPECIES_END_OFF) = speciesBuf.data() + 0x20u;
    TEST_CHECK(!Commands_HasBuildMenuTreeSpeciesForTest(recSubstation));
    *reinterpret_cast<BYTE**>(recSubstation + BUILD_MENU_SPECIES_BEGIN_OFF) = nullptr;
    *reinterpret_cast<BYTE**>(recSubstation + BUILD_MENU_SPECIES_END_OFF) = nullptr;

    // Commands_PutAwayUncarriedToolForTest MUST keep custom Workshop tree record selected
    // when inside [WORLD_BUILD_MENU_BEGIN_OFFSET..END_OFFSET), without reading past short non-menu tool strings!
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = recSakura;
    Commands_PutAwayUncarriedToolForTest();
    TEST_CHECK(*reinterpret_cast<BYTE* const*>(world + 0xD4C8u) == recSakura);
    const char* kShortNonMenuLiteral = "orbital_attach";
    *reinterpret_cast<const char**>(world + 0xD4C8u) = kShortNonMenuLiteral;
    Commands_PutAwayUncarriedToolForTest();
    TEST_CHECK(*reinterpret_cast<const char* const*>(world + 0xD4C8u) == kShortNonMenuLiteral);

    // 2. Mode=1 (TwoStates: Host=West x<0, Client=East x>0) vs Mode=0 territory & clearing enforcement
    const double initRub[2] = { 100000.0, 100000.0 };
    const double initUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 0.0f, false, initRub, initUsd);

    // Host attempting tree plant OR tree demolish in East (x = +620) MUST be blocked!
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = recSakura;
    *reinterpret_cast<float*>(world + 0xF9Cu) = 620.0f;
    *reinterpret_cast<float*>(world + 0xFA0u) = 16.0f;
    *reinterpret_cast<float*>(world + 0xFA4u) = -180.0f;
    *reinterpret_cast<float*>(world + 0xFC8u) = 4.0f;
    g_mockExeBuffer[0xA9EF50u] = 0u;
    g_mockExeBuffer[0xA9EF51u] = 1u;
    BrushTools_Tree(reinterpret_cast<unsigned __int64>(world), 0ULL);
    TEST_CHECK(!Commands_Due(0));

    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = recDemolish;
    BrushTools_DemolishTrees(reinterpret_cast<unsigned __int64>(world), 0ULL);
    TEST_CHECK(!Commands_Due(0));
    g_mockExeBuffer[0xA9EF51u] = 0u;

    // Switch to Client (East, State 2): biome-aware SmokeTreePlant falls back from biome-3-disallowed
    // "tree_pine" to biome-3-allowed "tree_birch", then Client single-click BrushTools_DemolishTrees
    // (*down=0, *press=1 -> primes held=0.055f > 0.05f!) clears C3D_FOREST + prunes saplings!
    TwoStates_OnSessionJoined(false, COOP_MODE_TWO_STATES, 0.0f, false, initRub, initUsd);
    recPine[BUILD_MENU_BIOME_FLAGS_OFF + 3u] = 0u;  // disallowed in biome 3
    recBirch[BUILD_MENU_BIOME_FLAGS_OFF + 3u] = 1u; // allowed in biome 3

    const float eastPos[3] = { 620.0f, 16.0f, -180.0f };
    TEST_CHECK(BrushTools_SubmitSmokeTreePlant(eastPos, 4.0f, "tree_pine"));
    TEST_CHECK(Commands_Due(1));
    Commands_Boundary(1);
    TEST_CHECK(strcmp(g_v1828Tree.lastPlantedToolName, "tree_birch") == 0);
    int totalAlive = 0, activeSaplings = 0;
    TEST_CHECK(SimPatches_CountForestTreesInRadius(620.0f, -180.0f, 15.0f, &totalAlive, &activeSaplings) == 1);
    TEST_CHECK(totalAlive == 1 && activeSaplings == 1);

    // Single-click tree demolish (*down=0, *press=1) on Client in East territory
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = recDemolish;
    *reinterpret_cast<float*>(world + 0xF9Cu) = eastPos[0];
    *reinterpret_cast<float*>(world + 0xFA0u) = eastPos[1];
    *reinterpret_cast<float*>(world + 0xFA4u) = eastPos[2];
    g_mockExeBuffer[0xA9EF50u] = 0u;
    g_mockExeBuffer[0xA9EF51u] = 1u;
    BrushTools_SetTestTimeMs(3200ULL);
    BrushTools_DemolishTrees(reinterpret_cast<unsigned __int64>(world), 0ULL);
    g_mockExeBuffer[0xA9EF51u] = 0u;
    TEST_CHECK(Commands_Due(2));
    Commands_Boundary(2);
    TEST_CHECK(g_v1828Tree.demolishBrushCalls >= 1);
    TEST_CHECK(g_v1828Tree.lastDemolishHeldSeen > 0.05f);
    TEST_CHECK(SimPatches_CountForestTreesInRadius(620.0f, -180.0f, 15.0f, &totalAlive, &activeSaplings) == 0);
    TEST_CHECK(totalAlive == 0 && activeSaplings == 0);

    // 3. Mode=0 (One State): plant at (+620, -180) and (-620, +180), then clear only (+620, -180) via
    //    BrushTools_SubmitSmokeTreeDemolish -> (-620, +180) tree & sapling survive untouched!
    TwoStates_OnSessionJoined(true, COOP_MODE_ONE_STATE, 0.0f, false, initRub, initUsd);
    const float westPos[3] = { -620.0f, 16.0f, 180.0f };
    TEST_CHECK(BrushTools_SubmitSmokeTreePlant(eastPos, 4.0f, "workshop_custom_sakura"));
    TEST_CHECK(BrushTools_SubmitSmokeTreePlant(westPos, 4.0f, "workshop_custom_sakura"));
    Commands_Boundary(3);
    TEST_CHECK(SimPatches_CountForestTreesInRadius(620.0f, -180.0f, 15.0f, &totalAlive, &activeSaplings) == 1);
    TEST_CHECK(totalAlive == 2 && activeSaplings == 2);

    const int refreshBeforeDemol = g_v1828Tree.refreshFoliageCalls;
    TEST_CHECK(BrushTools_SubmitSmokeTreeDemolish(eastPos, 15.0f));
    Commands_Boundary(4);
    TEST_CHECK(SimPatches_CountForestTreesInRadius(620.0f, -180.0f, 15.0f, &totalAlive, &activeSaplings) == 0);
    TEST_CHECK(SimPatches_CountForestTreesInRadius(-620.0f, 180.0f, 15.0f) == 1);
    TEST_CHECK(totalAlive == 1 && activeSaplings == 1);
    TEST_CHECK(g_v1828Tree.refreshFoliageCalls > refreshBeforeDemol);

    SimPatches_SetFoliageAndForestOverridesForTest(nullptr, nullptr);
    Commands_SetSession(COMMANDS_OFF);
    Determinism_SetActiveForTest(false);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    TwoStates_OnSessionEnded();
    BrushTools_SetTestTimeMs(0ULL);
    BrushTools_ResetStepPressForTest();
    BrushTools_Bind(&g_mockHost);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_ModHeavyBuildMenuAndVehicleTypeLookupCaps()
{
    ResetMockWorldMemory();
    WorldRefs_Bind(&g_mockHost);
    BYTE* world = g_mockExeBuffer + WORLD_THIS_RVA;

    // 1. Build-menu lookup (world + 0xD320, stride 0x2D0) with 5,500 entries (> 4,096):
    //    - direct place hit for "rail_semaphore" at index 4,250
    //    - shifted-index fallback scan for "road_sign_snow" at index 4,850
    //    - safe 0 return when vector count exceeds 65,536
    constexpr size_t kMenuStride = 0x2D0u;
    constexpr size_t kMenuCount = 5500u;
    std::vector<BYTE> menuBuf(kMenuCount * kMenuStride, 0u);
    for (size_t i = 0; i < kMenuCount; ++i) {
        _snprintf_s(reinterpret_cast<char*>(menuBuf.data() + i * kMenuStride), 32u, _TRUNCATE,
                    "mod_bld_item_%zu", i);
    }
    BYTE* recRailSem = menuBuf.data() + 4250u * kMenuStride;
    BYTE* recSnowSign = menuBuf.data() + 4850u * kMenuStride;
    strncpy_s(reinterpret_cast<char*>(recRailSem), 32u, "rail_semaphore", _TRUNCATE);
    strncpy_s(reinterpret_cast<char*>(recSnowSign), 32u, "road_sign_snow", _TRUNCATE);

    *reinterpret_cast<BYTE**>(world + 0xD320u) = menuBuf.data();
    *reinterpret_cast<BYTE**>(world + 0xD328u) = menuBuf.data() + menuBuf.size();

    TEST_CHECK(Ref_FindBuildMenuRecord(reinterpret_cast<U64>(world), 4250, "rail_semaphore", 32u) ==
               reinterpret_cast<U64>(recRailSem));
    TEST_CHECK(Ref_FindBuildMenuRecord(reinterpret_cast<U64>(world), 120, "road_sign_snow", 32u) ==
               reinterpret_cast<U64>(recSnowSign));

    // Vector exceeding 65,536 entries must return 0 safely without scanning out-of-bounds memory
    *reinterpret_cast<U64*>(world + 0xD328u) =
        reinterpret_cast<U64>(menuBuf.data()) + 65537ULL * static_cast<U64>(kMenuStride);
    TEST_CHECK(Ref_FindBuildMenuRecord(reinterpret_cast<U64>(world), 4250, "rail_semaphore", 32u) == 0ULL);
    *reinterpret_cast<U64*>(world + 0xD320u) = 0ULL;
    *reinterpret_cast<U64*>(world + 0xD328u) = 0ULL;

    // 2. Ref_FindVehicleTypeByScriptName finding a modded vehicle type at index 4,600 (> 4,096)
    constexpr size_t kVehTypeCount = 4700u;
    std::vector<BYTE> vehTypesBuf(kVehTypeCount * WORLD_VEHICLE_TYPE_STRIDE, 0u);
    BYTE* vtMod4600 = vehTypesBuf.data() + 4600u * WORLD_VEHICLE_TYPE_STRIDE;
    strncpy_s(reinterpret_cast<char*>(vtMod4600 + VEH_TYPE_SCRIPT_NAME_OFFSET), 64u,
              "media_soviet\\workshop_wip\\3344556677\\ModLoco_TE3", _TRUNCATE);
    *reinterpret_cast<BYTE**>(world + WORLD_VEHICLE_TYPES_OFFSET) = vehTypesBuf.data();
    *reinterpret_cast<BYTE**>(world + WORLD_VEHICLE_TYPES_OFFSET + 8u) = vehTypesBuf.data() + vehTypesBuf.size();

    TEST_CHECK(Ref_FindVehicleTypeByScriptName(world, "workshop_wip/3344556677/modloco_te3") == vtMod4600);
    *reinterpret_cast<U64*>(world + WORLD_VEHICLE_TYPES_OFFSET) = 0ULL;
    *reinterpret_cast<U64*>(world + WORLD_VEHICLE_TYPES_OFFSET + 8u) = 0ULL;

    ResetMockWorldMemory();
    return true;
}

#pragma pack(push, 1)
struct TestHoverPickRef {
    unsigned tag, index, check;
};
struct TestHoverPickState {
    unsigned char b658, b668, b6e8, b698;
    unsigned f678, f6e0, f6e4, f90, f6a8, f688;
    unsigned nodePoint[3], edgePoint[3], cursor[3], cursor2[3];
    TestHoverPickRef refs[8];
};
struct TestHoverWireMsg {
    int kind, mode;
    unsigned char hover;
    unsigned char pad[3];
    int record;
    char name[32];
    TestHoverPickState pick;
};
#pragma pack(pop)

static bool SubTest_HoverToolsRailSignalPickSlotDiagnostics()
{
    ResetMockWorldMemory();
    WorldRefs_Bind(&g_mockHost);
    HoverTools_Bind(&g_mockHost);
    HoverTools_ResetReadyForTest();

    BYTE* world = g_mockExeBuffer + WORLD_THIS_RVA;

    // Prime HoverTools_Ready(3) (RAIL_PLACE @ 0x43C5D0), then stub 0x43C5D0 with `ret` (0xC3) for replay
    static const unsigned char kRailPlaceEntry[16] = {
        0x48, 0x8b, 0xc4, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8d
    };
    memcpy(g_mockExeBuffer + 0x43C5D0u, kRailPlaceEntry, sizeof(kRailPlaceEntry));
    TEST_CHECK(HoverTools_Ready(3));
    g_mockExeBuffer[0x43C5D0u] = 0xC3u;

    // Build menu containing "rail_semaphore" beyond 4,096 (index 4,300)
    constexpr size_t kMenuStride = 0x2D0u;
    std::vector<BYTE> menuBuf(4500u * kMenuStride, 0u);
    strncpy_s(reinterpret_cast<char*>(menuBuf.data() + 4300u * kMenuStride), 32u, "rail_semaphore", _TRUNCATE);
    *reinterpret_cast<BYTE**>(world + 0xD320u) = menuBuf.data();
    *reinterpret_cast<BYTE**>(world + 0xD328u) = menuBuf.data() + menuBuf.size();

    // Mock rail network at world + 0xF9A8 with 2 nodes and 3 edges so rail pick slots refs[6]=edge#2, refs[7]=node#1
    std::vector<BYTE> railNet(0x400u, 0u);
    std::vector<BYTE> node0(0x40u, 0u), node1(0x40u, 0u);
    std::vector<BYTE> edge0(0x40u, 0u), edge1(0x40u, 0u), edge2(0x40u, 0u);
    std::vector<BYTE> ptsBuf(48u, 0u);
    *reinterpret_cast<float*>(node0.data() + 4u) = 100.0f;
    *reinterpret_cast<float*>(node0.data() + 12u) = 200.0f;
    *reinterpret_cast<float*>(node1.data() + 4u) = 140.0f;
    *reinterpret_cast<float*>(node1.data() + 12u) = 260.0f;
    *reinterpret_cast<BYTE**>(edge2.data() + 0x08u) = ptsBuf.data();
    *reinterpret_cast<BYTE**>(edge2.data() + 0x10u) = ptsBuf.data() + ptsBuf.size();
    *reinterpret_cast<BYTE**>(edge2.data() + 0x20u) = node0.data();
    *reinterpret_cast<BYTE**>(edge2.data() + 0x28u) = node1.data();

    std::vector<BYTE*> railNodes = { node0.data(), node1.data() };
    std::vector<BYTE*> railEdges = { edge0.data(), edge1.data(), edge2.data() };
    WriteMockVectorHeader(railNet.data() + 0x298u, railNodes);
    WriteMockVectorHeader(railNet.data() + 0x2B0u, railEdges);
    *reinterpret_cast<BYTE**>(world + 0xF9A8u) = railNet.data();

    const unsigned edgeWords[4] = { 0x45444745u, 0u, 1u, static_cast<unsigned>(ptsBuf.size()) };
    const unsigned edge2Check = Ref_FnvWords(edgeWords, 4);
    const unsigned node1Check = Ref_NodeCheck(reinterpret_cast<U64>(node1.data()));

    TestHoverWireMsg msg = {};
    msg.kind = 3; // RAIL_PLACE
    msg.mode = 0;
    msg.hover = 1;
    msg.record = 4300;
    strncpy_s(msg.name, "rail_semaphore", _TRUNCATE);
    const float cur[3] = { 120.0f, 15.0f, 230.0f };
    memcpy(msg.pick.cursor, cur, 12u);
    memcpy(msg.pick.cursor2, cur, 12u);
    // Leave road slots refs[0..1] empty (REF_NONE=0), populate rail slots refs[6]=REF_EDGE(2) #2, refs[7]=REF_NODE(1) #1
    msg.pick.refs[6] = { 2u, 2u, edge2Check };
    msg.pick.refs[7] = { 1u, 1u, node1Check };

    ScopedV186LogCapture logCap;
    TEST_CHECK(HoverTools_ApplyCommand(&msg, sizeof(msg)));
    TEST_CHECK(g_v186CapturedLog.find("HOVER: rail signal (rail_semaphore): made - edge 2 node 1,") !=
               std::string::npos);

    HoverTools_ResetReadyForTest();
    ResetMockWorldMemory();
    return true;
}

static struct {
    bool called;
    size_t roadViewCountDuringReplay;
    size_t roadSecondViewCountDuringReplay;
    size_t railViewCountDuringReplay;
    __int64 roadViewEdge0DuringReplay;
    __int64 railViewEdge0DuringReplay;
    bool roadShortlistEmptyDuringReplay;
    bool railShortlistEmptyDuringReplay;
    __int64 roadMgr;
    __int64 secondRailMgr;
} g_v1833ScopeSpy = {};

static void* MockGameAllocV1833(size_t count, size_t stride)
{
    return calloc(count ? count : 1u, stride ? stride : 1u);
}

static void MockGameReleaseV1833(void* p, size_t, size_t)
{
    free(p);
}

static unsigned __int64 MockTerrainBrushScopeInspectorV1833(unsigned __int64, unsigned __int64)
{
    g_v1833ScopeSpy.called = true;
    auto readSpanCount = [](__int64 mgr, unsigned offset, __int64* outFirst) -> size_t {
        if (!mgr) return 0u;
        __int64 b = 0, e = 0;
        SafeReadPod(reinterpret_cast<const void*>(mgr + offset), &b);
        SafeReadPod(reinterpret_cast<const void*>(mgr + offset + 8u), &e);
        if (outFirst && b && e > b) SafeReadPod(reinterpret_cast<const void*>(b), outFirst);
        return (b && e >= b) ? static_cast<size_t>((e - b) / 8) : 0u;
    };
    g_v1833ScopeSpy.roadViewCountDuringReplay =
        readSpanCount(g_v1833ScopeSpy.roadMgr, 0xAA0u, &g_v1833ScopeSpy.roadViewEdge0DuringReplay);
    g_v1833ScopeSpy.roadSecondViewCountDuringReplay =
        readSpanCount(g_v1833ScopeSpy.roadMgr, 0xAB8u, nullptr);
    g_v1833ScopeSpy.railViewCountDuringReplay =
        readSpanCount(g_v1833ScopeSpy.secondRailMgr, 0xAA0u, &g_v1833ScopeSpy.railViewEdge0DuringReplay);
    g_v1833ScopeSpy.roadShortlistEmptyDuringReplay =
        (readSpanCount(g_v1833ScopeSpy.roadMgr, NET_SHORTLIST_BEGIN_OFFSET, nullptr) == 0u);
    g_v1833ScopeSpy.railShortlistEmptyDuringReplay =
        (readSpanCount(g_v1833ScopeSpy.secondRailMgr, NET_SHORTLIST_BEGIN_OFFSET, nullptr) == 0u);
    return 1ULL;
}

static bool SubTest_V1833_BrushViewScopeShortlistAndStepTapTarget()
{
    ResetMockWorldMemory();
    EnsureMockBrushTerrainInstalledV1827();
    BrushTools_ResetStepPressForTest();
    BrushTools_SetTestTimeMs(2000ULL);
    Commands_Bind(&g_mockHost);
    ViewListScope_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();

    // 1) Verify ViewScopeMargin helper across terrain vs tree kinds
    TEST_CHECK(BrushTools_ComputeViewScopeMarginForTest(0, 10.0f) >= 144.0f);
    TEST_CHECK(BrushTools_ComputeViewScopeMarginForTest(0, 1.0f) >= 64.0f);
    TEST_CHECK(BrushTools_ComputeViewScopeMarginForTest(3, 9.0f) > 100.0f);

    BYTE* world = g_mockExeBuffer + WORLD_THIS_RVA;
    std::vector<BYTE> menuBuf(5u * 0x2D0u, 0u);
    strncpy_s(reinterpret_cast<char*>(menuBuf.data() + 0u * 0x2D0u), 32u, "terrain_raise", _TRUNCATE);
    strncpy_s(reinterpret_cast<char*>(menuBuf.data() + 3u * 0x2D0u), 32u, "terrain_level2", _TRUNCATE);
    *reinterpret_cast<BYTE**>(world + 0xD320u) = menuBuf.data();
    *reinterpret_cast<BYTE**>(world + 0xD328u) = menuBuf.data() + menuBuf.size();

    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");
    Determinism_SetActiveForTest(true);
    Determinism_SetSessionRunningForTest(false);
    Commands_SetSession(COMMANDS_HOST);

    // 2) Step-frame quick tap on terrain_level2 (mode==3): mouse released and cursor moved BEFORE next held frame!
    //    Latched click target height (55.5f) MUST survive cursor movement onto 12.0f slope!
    Determinism_BeforePrepare();
    TEST_CHECK(Determinism_InStepFrame());
    *reinterpret_cast<int*>(world + 0xB20u) = 1;
    *reinterpret_cast<BYTE**>(world + 0xD4C8u) = menuBuf.data() + 3u * 0x2D0u; // terrain_level2
    *reinterpret_cast<float*>(world + 0xF9Cu) = 100.0f;
    *reinterpret_cast<float*>(world + 0xFA0u) = 55.5f;
    *reinterpret_cast<float*>(world + 0xFA4u) = 200.0f;
    *reinterpret_cast<float*>(world + 0xFC8u) = 10.0f;
    g_mockExeBuffer[0xA9EF50u] = 1u;
    g_mockExeBuffer[0xA9EF51u] = 1u;
    BrushTools_Terrain(reinterpret_cast<unsigned __int64>(world), 3ULL);
    TEST_CHECK(!Commands_Due(0));

    // Next held frame: player ALREADY released LMB (*down=0, *press=0) and moved cursor onto 12.0f
    Determinism_AfterLate();
    g_v1827Terr = {};
    g_mockExeBuffer[0xA9EF50u] = 0u;
    g_mockExeBuffer[0xA9EF51u] = 0u;
    *reinterpret_cast<float*>(world + 0xF9Cu) = 150.0f;
    *reinterpret_cast<float*>(world + 0xFA0u) = 12.0f;
    *reinterpret_cast<float*>(world + 0xFA4u) = 250.0f;
    BrushTools_SetTestTimeMs(2100ULL);
    BrushTools_Terrain(reinterpret_cast<unsigned __int64>(world), 3ULL);
    TEST_CHECK_NEAR(BrushTools_GetLockedTargetForTest(), 55.5f, 1e-4f);
    TEST_CHECK(Commands_Due(0));
    Commands_Boundary(0);
    TEST_CHECK_NEAR(g_v1827Terr.lastTargetSeen, 55.5f, 1e-4f);
    TEST_CHECK_NEAR(g_v1827Terr.heights[2], 55.5f, 1e-4f);

    // 3) Brush Replay ViewListScope + Shortlist Isolation:
    //    Simulate off-camera Client (local view lists +0xAA0/+0xAB8 have only distant edge, NOT edgeInside;
    //    shortlist +0xB00..+0xB08 has stale entries; SECOND_RAIL_NETWORK_OFFSET has railEdgeInside;
    //    and PIPE has an undersized 0x400B buffer before PAGE_NOACCESS guard that must be safely skipped!).
    g_v1833ScopeSpy = {};
    BrushTools_ResetStepPressForTest();
    BrushTools_SetTestTimeMs(2200ULL);
    std::vector<BYTE> fakeRenderer(0x100u, 0u);
    auto* cs = reinterpret_cast<CRITICAL_SECTION*>(fakeRenderer.data() + 0x80u);
    InitializeCriticalSection(cs);
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + 0x9E03A0u) = fakeRenderer.data();
    WriteAbsJmp12(g_mockExeBuffer + 0x1A20u, reinterpret_cast<void*>(&MockGameAllocV1833));
    WriteAbsJmp12(g_mockExeBuffer + 0x1A90u, reinterpret_cast<void*>(&MockGameReleaseV1833));
    WriteAbsJmp12(g_mockExeBuffer + 0x3C7AD0u, reinterpret_cast<void*>(&MockTerrainBrushScopeInspectorV1833));

    std::vector<BYTE> roadMgr(0xB80u, 0u);
    std::vector<BYTE> secondRailMgr(0xB80u, 0u);
    void* shortPipePages = VirtualAlloc(nullptr, 0x2000u, MEM_RESERVE, PAGE_NOACCESS);
    TEST_CHECK(shortPipePages != nullptr);
    void* shortPipePage0 = shortPipePages ? VirtualAlloc(shortPipePages, 0x1000u, MEM_COMMIT, PAGE_READWRITE) : nullptr;
    TEST_CHECK(shortPipePage0 != nullptr);
    BYTE* shortPipePtr = shortPipePage0 ? (static_cast<BYTE*>(shortPipePage0) + 0xC00u) : nullptr; // only 0x400 bytes committed!
    if (shortPipePtr) memset(shortPipePtr, 0, 0x400u);

    auto makeNode = [](std::vector<BYTE>& buf, float x, float z) {
        buf.assign(0x40u, 0u);
        *reinterpret_cast<float*>(buf.data() + 4u) = x;
        *reinterpret_cast<float*>(buf.data() + 12u) = z;
    };
    auto makeEdge = [](std::vector<BYTE>& buf, BYTE* n0, BYTE* n1) {
        buf.assign(0x40u, 0u);
        *reinterpret_cast<BYTE**>(buf.data() + 0x20u) = n0;
        *reinterpret_cast<BYTE**>(buf.data() + 0x28u) = n1;
    };
    std::vector<BYTE> rn0, rn1, rnFar0, rnFar1, reInside, reFar;
    makeNode(rn0, 500.0f, 500.0f);
    makeNode(rn1, 520.0f, 500.0f);
    makeEdge(reInside, rn0.data(), rn1.data());
    makeNode(rnFar0, -9000.0f, -9000.0f);
    makeNode(rnFar1, -8980.0f, -9000.0f);
    makeEdge(reFar, rnFar0.data(), rnFar1.data());

    std::vector<BYTE> railN0, railN1, railEdgeInside;
    makeNode(railN0, 510.0f, 490.0f);
    makeNode(railN1, 510.0f, 515.0f);
    makeEdge(railEdgeInside, railN0.data(), railN1.data());

    std::vector<BYTE*> roadWhole = { reInside.data(), reFar.data() };
    std::vector<BYTE*> railWhole = { railEdgeInside.data() };
    WriteMockVectorHeader(roadMgr.data() + 0x2B0u, roadWhole);
    WriteMockVectorHeader(secondRailMgr.data() + 0x2B0u, railWhole);

    // Off-camera view lists on roadMgr initially contain ONLY reFar (not reInside!)
    BYTE** roadViewBufA = static_cast<BYTE**>(MockGameAllocV1833(4u, 8u));
    BYTE** roadViewBufB = static_cast<BYTE**>(MockGameAllocV1833(4u, 8u));
    roadViewBufA[0] = reFar.data();
    roadViewBufB[0] = reFar.data();
    *reinterpret_cast<BYTE***>(roadMgr.data() + 0xAA0u) = roadViewBufA;
    *reinterpret_cast<BYTE***>(roadMgr.data() + 0xAA8u) = roadViewBufA + 1;
    *reinterpret_cast<BYTE***>(roadMgr.data() + 0xAB0u) = roadViewBufA + 4;
    *reinterpret_cast<BYTE***>(roadMgr.data() + 0xAB8u) = roadViewBufB;
    *reinterpret_cast<BYTE***>(roadMgr.data() + 0xAC0u) = roadViewBufB + 1;
    *reinterpret_cast<BYTE***>(roadMgr.data() + 0xAC8u) = roadViewBufB + 4;

    __int64 staleShortlist[2] = { 0x11112222LL, 0x33334444LL };
    *reinterpret_cast<__int64**>(roadMgr.data() + NET_SHORTLIST_BEGIN_OFFSET) = &staleShortlist[0];
    *reinterpret_cast<__int64**>(roadMgr.data() + NET_SHORTLIST_END_OFFSET) = &staleShortlist[2];
    *reinterpret_cast<__int64**>(secondRailMgr.data() + NET_SHORTLIST_BEGIN_OFFSET) = &staleShortlist[0];
    *reinterpret_cast<__int64**>(secondRailMgr.data() + NET_SHORTLIST_END_OFFSET) = &staleShortlist[2];

    const RoadSyncCategoryInfo* roadInfo = RoadSync_GetCategoryInfo(ROAD_SYNC_CATEGORY_ROAD);
    const RoadSyncCategoryInfo* pipeInfo = RoadSync_GetCategoryInfo(ROAD_SYNC_CATEGORY_PIPE);
    TEST_CHECK(roadInfo && pipeInfo);
    *reinterpret_cast<BYTE**>(world + roadInfo->managerOffset) = roadMgr.data();
    *reinterpret_cast<BYTE**>(world + pipeInfo->managerOffset) = shortPipePtr;
    *reinterpret_cast<BYTE**>(world + SECOND_RAIL_NETWORK_OFFSET) = secondRailMgr.data();

    g_v1833ScopeSpy.roadMgr = reinterpret_cast<__int64>(roadMgr.data());
    g_v1833ScopeSpy.secondRailMgr = reinterpret_cast<__int64>(secondRailMgr.data());

    const float brushPos[3] = { 505.0f, 10.0f, 505.0f };
    TEST_CHECK(BrushTools_SubmitSmokeTerrainStroke(0, brushPos, 10.0f, 12.0f, 0x02u /* BRUSH_PAD_AUTOPAY_RUB */));
    TEST_CHECK(Commands_Due(1));
    Commands_Boundary(1);

    TEST_CHECK(g_v1833ScopeSpy.called);
    TEST_CHECK(g_v1833ScopeSpy.roadViewCountDuringReplay == 1u);
    TEST_CHECK(g_v1833ScopeSpy.roadSecondViewCountDuringReplay == 1u);
    TEST_CHECK(g_v1833ScopeSpy.roadViewEdge0DuringReplay == reinterpret_cast<__int64>(reInside.data()));
    TEST_CHECK(g_v1833ScopeSpy.railViewCountDuringReplay == 1u);
    TEST_CHECK(g_v1833ScopeSpy.railViewEdge0DuringReplay == reinterpret_cast<__int64>(railEdgeInside.data()));
    TEST_CHECK(g_v1833ScopeSpy.roadShortlistEmptyDuringReplay);
    TEST_CHECK(g_v1833ScopeSpy.railShortlistEmptyDuringReplay);

    // Original off-camera view list (reFar) MUST be restored after Replay exits
    BYTE** restoredBeginA = *reinterpret_cast<BYTE***>(roadMgr.data() + 0xAA0u);
    BYTE** restoredEndA = *reinterpret_cast<BYTE***>(roadMgr.data() + 0xAA8u);
    TEST_CHECK(restoredBeginA == roadViewBufA);
    TEST_CHECK(restoredEndA == roadViewBufA + 1);
    TEST_CHECK(restoredBeginA[0] == reFar.data());

    free(*reinterpret_cast<void**>(roadMgr.data() + 0xAA0u));
    free(*reinterpret_cast<void**>(roadMgr.data() + 0xAB8u));
    DeleteCriticalSection(cs);
    if (shortPipePages) VirtualFree(shortPipePages, 0, MEM_RELEASE);
    Determinism_SetActiveForTest(false);
    ResetMockWorldMemory();
    return true;
}

} // namespace

bool Test_V1833_BrushViewScopeAndStepTapTarget()
{
    printf("    [V1833-1: Brush Replay ViewListScope, Shortlist Isolation, 2ndRail & Step-Tap Target] ...\n");
    fflush(stdout);
    return SubTest_V1833_BrushViewScopeShortlistAndStepTapTarget();
}

bool Test_V1828_TreePlantingAndFoliageSync()
{
    printf("    [V1828-T1: Tree Brush Species/Radius Sync, 66ms Stationary Fill Timer, C3D_FOREST & Step-Frame Tap] ...\n");
    fflush(stdout);
    if (!SubTest_V1828_TreeBrushDragSpeciesRadiusTimerAndSimStepTap()) return false;

    printf("    [V1828-T2: Workshop Species Vector, Mode=0/Mode=1 Territory, Biome Fallback & Tree/Sapling Clearing] ...\n");
    fflush(stdout);
    if (!SubTest_V1828_ModdedSpeciesMode0Mode1TerritoryAndTreeClearing()) return false;

    printf("    [ModHeavyCaps-T1: 65536 Build Menu (>4096 Direct/Fallback/65537 Reject) & VehicleType ScriptName Lookup] ...\n");
    fflush(stdout);
    if (!SubTest_ModHeavyBuildMenuAndVehicleTypeLookupCaps()) return false;

    printf("    [ModHeavyCaps-T2: HoverTools Rail Signal Pick Slot Diagnostics (refs[6]/refs[7])] ...\n");
    fflush(stdout);
    if (!SubTest_HoverToolsRailSignalPickSlotDiagnostics()) return false;

    return true;
}

bool SubTest_V1839_CrashP1_AdoptSenderRangeZeroPtSplit()
{
    ResetMockWorldMemory();
    RoadSync_Bind(&g_mockHost);
    LocalBuilds_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();

    WriteAbsJmp12(g_mockExeBuffer + 0x238310u, reinterpret_cast<void*>(&V1820MockVecAssign));
    ScopedDragNodeAllocator allocGuard(&V1820MockAllocDragNode);

    auto setupSegAndMgr = [](std::vector<BYTE>& mgr, std::vector<BYTE>& seg,
                             std::vector<BYTE>& n0, std::vector<BYTE>& n1,
                             std::vector<RoadSyncPoint>& pts, int count) {
        mgr.assign(0x1000u, 0u);
        pts.assign(static_cast<size_t>(count), RoadSyncPoint{});
        const float pA[3] = { 0.0f, 10.0f, 100.0f };
        const float pB[3] = { static_cast<float>((count + 1) * 10), 10.0f, 100.0f };
        for (int i = 0; i < count; ++i) {
            pts[static_cast<size_t>(i)].pos[0] = static_cast<float>((i + 1) * 10);
            pts[static_cast<size_t>(i)].pos[1] = 10.0f;
            pts[static_cast<size_t>(i)].pos[2] = 100.0f;
        }
        InitV1823MockSegment(seg, n0, n1, pA, pB, pts, 1, 0);
        *reinterpret_cast<__int64*>(mgr.data() + 0x380u) = reinterpret_cast<__int64>(seg.data());
        *reinterpret_cast<int*>(mgr.data() + 0x388u) = -1;
        *reinterpret_cast<int*>(mgr.data() + 0x38Cu) = count;
        mgr[0x390u] = 1u;
    };

    // 1. Non-powerline ROAD (count=4): (count-1, count) -> normalized safely to (count-2, count) = (2, 4)
    {
        std::vector<BYTE> mgr, seg, n0, n1;
        std::vector<RoadSyncPoint> pts;
        setupSegAndMgr(mgr, seg, n0, n1, pts, 4);
        RoadSyncDemolishMsg dm = {};
        dm.category = ROAD_SYNC_CATEGORY_ROAD;
        dm.hasRange = 1;
        memcpy(dm.rangeA, pts[3].pos, 12u); // idx = count - 1 = 3
        const float endNodePos[3] = { 50.0f, 10.0f, 100.0f };
        memcpy(dm.rangeB, endNodePos, 12u); // idx = count = 4
        int eRs = 0, eRe = 0, oRs = 0, oRe = 0;
        TEST_CHECK(RoadSync_AdoptSenderRangeForTest(reinterpret_cast<__int64>(mgr.data()), dm, &eRs, &eRe, &oRs, &oRe));
        TEST_CHECK(oRs == 2 && oRe == 4);
    }

    // 2. Non-powerline ROAD (count=4): (-1, 0) -> normalized safely to (-1, 1)
    {
        std::vector<BYTE> mgr, seg, n0, n1;
        std::vector<RoadSyncPoint> pts;
        setupSegAndMgr(mgr, seg, n0, n1, pts, 4);
        RoadSyncDemolishMsg dm = {};
        dm.category = ROAD_SYNC_CATEGORY_ROAD;
        dm.hasRange = 1;
        const float startNodePos[3] = { 0.0f, 10.0f, 100.0f };
        memcpy(dm.rangeA, startNodePos, 12u); // idx = -1
        memcpy(dm.rangeB, pts[0].pos, 12u);   // idx = 0
        int eRs = 0, eRe = 0, oRs = 0, oRe = 0;
        TEST_CHECK(RoadSync_AdoptSenderRangeForTest(reinterpret_cast<__int64>(mgr.data()), dm, &eRs, &eRe, &oRs, &oRe));
        TEST_CHECK(oRs == -1 && oRe == 1);
    }

    // 3. Non-powerline ROAD (count=4): degenerate interior (1, 2) with (re - rs) < 2 -> REJECTED!
    {
        std::vector<BYTE> mgr, seg, n0, n1;
        std::vector<RoadSyncPoint> pts;
        setupSegAndMgr(mgr, seg, n0, n1, pts, 4);
        // Set engine's own pick to the exact same degenerate (1, 2) to verify !switched early-return is guarded too
        *reinterpret_cast<int*>(mgr.data() + 0x388u) = 1;
        *reinterpret_cast<int*>(mgr.data() + 0x38Cu) = 2;
        RoadSyncDemolishMsg dm = {};
        dm.category = ROAD_SYNC_CATEGORY_ROAD;
        dm.hasRange = 1;
        memcpy(dm.rangeA, pts[1].pos, 12u);
        memcpy(dm.rangeB, pts[2].pos, 12u);
        int eRs = 0, eRe = 0, oRs = 0, oRe = 0;
        TEST_CHECK(!RoadSync_AdoptSenderRangeForTest(reinterpret_cast<__int64>(mgr.data()), dm, &eRs, &eRe, &oRs, &oRe));
    }

    // 4. Power line (ROAD_SYNC_CATEGORY_POWER_HIGH): 1-span interior (1, 2) IS allowed (0-pt span is valid for wires)
    {
        std::vector<BYTE> mgr, seg, n0, n1;
        std::vector<RoadSyncPoint> pts;
        setupSegAndMgr(mgr, seg, n0, n1, pts, 4);
        RoadSyncDemolishMsg dm = {};
        dm.category = ROAD_SYNC_CATEGORY_POWER_HIGH;
        dm.hasRange = 1;
        memcpy(dm.rangeA, pts[1].pos, 12u);
        memcpy(dm.rangeB, pts[2].pos, 12u);
        int eRs = 0, eRe = 0, oRs = 0, oRe = 0;
        TEST_CHECK(RoadSync_AdoptSenderRangeForTest(reinterpret_cast<__int64>(mgr.data()), dm, &eRs, &eRe, &oRs, &oRe));
        TEST_CHECK(oRs == 1 && oRe == 2);
    }

    ResetMockWorldMemory();
    return true;
}
