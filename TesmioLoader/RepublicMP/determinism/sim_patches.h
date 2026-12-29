// SPDX-License-Identifier: GPL-3.0-only
// Simulation patches: the rest of the camera, keyboard and frame-rate paths
// inside the simulation, so two runs (two PCs) from the same save step the
// same way. Active only together with the determinism layer (determinism.h:
// the probe now, a lockstep session later) - never in a 0.4 replay session,
// where some of them would only cost visuals.
//
// Byte patches, each checked against the original bytes first (nothing is
// written unless every site matches) and put back when the layer goes off:
//   - vehicles "became visible": the two blocks gated on a vehicle entering
//     the camera (6a5475 in 6a5410, 6ab9d4 in 6a7520) re-target its agents
//     and draw random numbers - skipped, as for any vehicle off the camera;
//   - vehicle placement: road and rail vehicles' scene nodes (6af0c0,
//     6ad960) are placed the off-screen way; the traffic code tests the
//     vehicle ahead through those nodes. On-screen vehicles are drawn
//     without the terrain tilt;
//   - vehicle "checked" flag +13da starts from 0, not from the camera flag
//     (66e74c): the drive routine skipped its neighbour check for vehicles
//     the camera saw;
//   - road sign zones (548b36) update only while the piece lists vehicles,
//     not while the camera sees it;
//   - followed vehicle: the camera's own update calls of a followed vehicle
//     (10e4f, 10e87, 10ebd, 10f22) are NOPs and the early worker updates it
//     like any other (3fadbc);
//   - debug keys inside the simulation: Ctrl+N / Ctrl+M (building pass), T
//     (vehicle routine), H (Late body, twice), Ctrl in the school window,
//     Ctrl+I (car building), E+L+C (depot), and the calendar keys (fa41).
//
// Call relays (installed at start, behaving natively while the layer is off):
//   - building visibility (13ce50): the building pass's GetNode answers an
//     off-screen node for the isolated probe; command sessions keep the
//     native building view and need camera-independence validation;
//   - saplings (9e4d, 30d9b2): a new planting entry starts growing in Late on
//     the tick it appears, not on whichever rendered frame came next; the
//     forest add itself stays on the render thread, queued.
//   - render before Early (105df3): the frame waits for the render thread
//     before it takes the renderer lock;
//   - interface searches (482b52): the UI routine searches in vectors of
//     its own, so it never changes the result pool the simulation picks from.
//   - Prepare at speed 0 (105e56): the camera object no longer moves on its
//     own while the game runs.
// And the Late body (30d1a0):
//   - population count world+0xc720 is recounted with the interface's rule
//     before Early and before Late (the simulation reads it; the interface
//     recounts it on its own frames);
//   - the autosave timer world+0 is held at 0 (a save ages every vehicle).
//
// (by SoylentGreed)
#pragma once

#include "tesmio_plugin.h"
#include <stdint.h>

void SimPatches_Bind(const TsmHost* host);

// Installs the call relays and the Late hook. Call once from TsmPluginStart.
bool SimPatches_Install();

// Writes the byte patches and turns the relays on. Main thread, with the
// simulation not running (the probe calls it right before a load). False refuses the probe.
bool SimPatches_Apply();

// Per frame (Present hook): puts the byte patches back once the layer is off.
void SimPatches_Tick();

// Main thread, right before Early (determinism.cpp's step hook).
void SimPatches_BeforeEarly(__int64 world);
// Main thread, right after Early.
void SimPatches_AfterEarly();

// Serializes HookedBuildingRenderPass (+0x115A/+0x115C temporary render-thread
// camera visibility writes) against Early (o_simStep) on g_simThread.
void SimPatches_AcquireBuildingVisSimLock(void);
void SimPatches_ReleaseBuildingVisSimLock(void);

// Post-LoadWorld deterministic world normalization before tick 1:
// resets building (+0x115A/+0x115C) and vehicle (+0x1418/+0x141C) visibility
// flags/distances to off-camera invariants (0 / 100000.0f), normalizes citizen
// work-shift speed multipliers ([cit + 0x670]) across all loaded citizens, and
// recounts world+0xC7C0 (Population) immediately after LoadWorld completes.
void SimPatches_NormalizeWorldAfterLoad(unsigned char* exeBase = nullptr);
size_t SimPatches_SanitizeZombieOpenWindows(unsigned char* exeBase = nullptr);

// For the probe log: the last population count written (-1 = never).
int SimPatches_LastPopulation();

// Main thread, at the start of a frame (determinism.cpp's timer Start hook):
// while the patches are on, waits for the render thread's frame to finish.
void SimPatches_WaitRender(bool recordTelemetry = true);
// Unconditional render-quiesce wait on Main Thread before lazy co-op inline hook patching.
void SimPatches_WaitRenderForHookInstall(void);
// After loading: retain private vector storage, discard entries from the previous city.
void SimPatches_ResetSearches();

struct VisibleKept {
    BYTE* building;
    BYTE  visible;
    float distance;
};
void RestoreVisibleKeptSafe(VisibleKept* kept, size_t keptCount);
void SimPatches_TestBuildingRenderPassRestore(
    VisibleKept* kept, size_t keptCount, void (*passBody)(void*), void* ctx, bool* outInPassAfter);
void SimPatches_RunBuildingRenderPassWithSimLockForTest(
    VisibleKept* kept, size_t keptCount, bool enforceOffCameraRestore,
    void (*passBody)(void*), void* ctx);
bool SimPatches_HasBytePatchForTest(unsigned int rva, unsigned char* outSize = nullptr);
bool SimPatches_GetBytePatchBytesForTest(unsigned int rva, unsigned char* outOrig,
                                         unsigned char* outPatch, unsigned char* outSize = nullptr);

void SimPatches_TestC3dSaveOriginalValues(void* material);
void SimPatches_TestC3dChangeValuesTo(void* material, const float color[4]);
void SimPatches_TestC3dRestoreOriginalValues(void* material);
bool SimPatches_IsC3dMeshRenderSafeForTest(const void* mesh, int p5);
void SimPatches_TestC3dMeshRender(void* mesh, int p1, bool p2, bool p3, int p4, int p5);

void SimPatches_TestSanitizeVehicleArrival(void* vehicle);
void SimPatches_TestHookedVehicleArrivalStep(void* vehicle);
void SimPatches_TestBuildVehicleWaypoints(void* vehicle, unsigned char a2 = 0);
unsigned char SimPatches_TestIsVehicleAtDepotOrStop(const void* bld, const void* veh, unsigned char a4 = 0);
bool SimPatches_ShouldIncludeMeshlessStorageInVisible(
    bool nodeVisible, unsigned __int64 storageBegin, unsigned __int64 storageEnd,
    float cameraZDist, int bldCategory = -1);
void SimPatches_TestNormalizeAllBuildingVisibility();
unsigned long long SimPatches_GetDisasterHeldSkips();
void SimPatches_TestDetDisastersHeldSkip(void* world);
unsigned long long SimPatches_GetMeasurementToolCalls();

// Crash A: validates a rail segment + signal block (+0xB8, +0x08/+0x14) or connected-node vector (+0x10/+0x18).
bool SimPatches_IsSignalSegmentSafe(const void* segPtr);
bool SimPatches_TestHookedUpdateSignalBlock(void* world, void* segPtr);
bool SimPatches_HasToolCallForTest(unsigned siteRva, unsigned targetRva);
size_t SimPatches_GetToolCallCountForTest();
bool SimPatches_AllToolCallSitesUniqueForTest();

// Drains deferred vehicle/city deletion queues created inside Apply(c) so held frames cannot
// execute or misattribute vehicle sale refunds across Late/PrivateLate boundaries.
void SimPatches_DrainDeferredDeletesInCommand(BYTE* world, bool drainVeh, bool drainCity);
void SimPatches_SetDeferredDeleteOverridesForTest(void (*vehFn)(BYTE*), void (*cityFn)(BYTE*));
void SimPatches_InvokeDrainHooksForTest(BYTE* world, bool isStepFrame, bool isApplying);

// F1/overlay wireframe pass (0x4A8D15 -> 0x0000D7B0) bit-exact terrain position restoration:
// eliminates non-invertible float32 (y + 0.3f) - 0.3f 1-ULP drift on C3D_TERRAIN::position.
bool SimPatches_TestRenderWorldTerrainPosRestore(
    void* terrain,
    float* (*getPosFn)(void*, float[3]),
    void (*setPosFn)(void*, const float[3]),
    void (*renderBody)(void*),
    void* renderCtx);
unsigned long long SimPatches_GetTerrainPosDriftFixes();

// Drains WORLD+0x11EA8 demolished/cancelled buildings via RVA_REFRESH_SYNC_BUILDINGS (0x150420)
// inside Commands_Boundary while preserving auxiliary queues WORLD+0x11EC0 / WORLD+0x11ED8.
bool SimPatches_DrainDemolishedBuildingsInCommand(BYTE* world, __int64 bld);
void SimPatches_SetDemolishDrainOverridesForTest(void (*pushFn)(void*, const void*), void (*refreshFn)(BYTE*));

// Starts any newly planted saplings (timer == 0.0f at WORLD+0x117E0) synchronously into C3D_FOREST
// and refreshes WORLD+0x60 foliageGrid tree cells deterministically at tick boundary (including while minimized/paused).
bool SimPatches_StartQueuedSaplings(__int64 world);
bool SimPatches_TestDrainNewSaplings(BYTE* world, void (*addToForestFn)(const char*, const float[3]), bool treesLoaded);

// Refreshes WORLD+0x60 foliageGrid tree-density/pollution-shielding cells around pos (0x60F980).
bool SimPatches_RefreshFoliageGridTrees(BYTE* world, const float pos[3], float radius);
// Removes un-grown saplings in WORLD+0x117E0 within [x-r, x+r] x [z-r, z+r] when trees are cleared.
int SimPatches_PruneSaplingsInRadius(BYTE* world, const float pos[3], float radius);
// Read-only probe for unit tests & live E2E (works while minimized / off-render):
// counts alive (deleted == 0) C3D_FOREST tree instances in [x-radius, x+radius] x [z-radius, z+radius].
int SimPatches_CountForestTreesInRadius(float x, float z, float radius,
                                        int* outTotalAliveTrees = nullptr,
                                        int* outActiveSaplings = nullptr);
void SimPatches_SetFoliageAndForestOverridesForTest(
    void (*refreshFoliageFn)(void* grid, const float* pos, float radius),
    bool (*forestAddFn)(void* forest, const float* pos, char* name));

// Citizen visual mesh placement & work-shift speed determinism ([cit + 0x670]):
// Computes [0.8f, 1.2f] shift speed multiplier strictly from immutable citizen identity
// (+0x04, +0x08, +0x0C, +0x748) and sessionSeed (never mutable +0x10 post-shift rest timer),
// isolating visual 3D mesh/anim calls (0x864570/0x86F850/0x86FCB0) into PrivateRng
// and normalizing [cit + 0x670] on world load, visual placement, and GetCitizenWorkShiftSpeed (0x878090).
float SimPatches_ComputeDeterministicCitizenShiftSpeedMul(
    int32_t firstNameId, int32_t surnameId, int32_t variantId,
    int32_t foreignNationId, uint64_t sessionSeed);
inline float SimPatches_ComputeDeterministicCitizenShiftSpeedMul(
    int32_t firstNameId, int32_t surnameId, int32_t variantId,
    uint32_t /*deprecatedMutableRestTimerBits*/, int32_t foreignNationId, uint64_t sessionSeed)
{
    return SimPatches_ComputeDeterministicCitizenShiftSpeedMul(
        firstNameId, surnameId, variantId, foreignNationId, sessionSeed);
}
bool SimPatches_ApplyDeterministicCitizenShiftSpeedMul(unsigned char* cit, uint64_t sessionSeed);
void SimPatches_RunCitizenVisualPlacementForTest(
    unsigned char* cit, void (*mockVisualBody)(unsigned char* cit, void* ctx), void* ctx);
float SimPatches_RunCitizenWorkShiftSpeedForTest(
    void* world, unsigned char* cit, float (*mockOrigSpeedFn)(void* world, unsigned char* cit));
