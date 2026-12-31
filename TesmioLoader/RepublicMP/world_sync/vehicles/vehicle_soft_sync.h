// SPDX-License-Identifier: GPL-3.0-only
// Soft authoritative vehicle synchronization (Host -> Client).
//
// Instead of treating in-transit vehicle coordinate micro-differences as fatal
// DESYNCs, the simulation keeps routes, stops and cargo synchronized via
// Lockstep commands while the Host periodically (and on-demand whenever
// StateHash detects vehicle drift) sends compact authoritative vehicle state
// batches (LS_CMD_VEHICLE_SOFT_SYNC) to self-heal fuel, wear, speed, cargo
// amounts and in-transit positions on the Client.
#pragma once

#include "tesmio_plugin.h"
#include <stdint.h>

#ifndef SOFT_SYNC_VEH_CARGO_MAX
#define SOFT_SYNC_VEH_CARGO_MAX 10
#endif

#define VSS_RESEARCH_PROGRESS_MAGIC 0x52534831u
#define SOFT_SYNC_RESEARCH_ITEMS_MAX 256u

#pragma pack(push, 1)
struct VehicleSoftSyncResearchEntry {
    uint8_t  stateSlot; // 0 = Mode=0 WORLD_RESEARCH_VEC, 1..2 = Mode=1 g_engineResearch[0..1]
    uint8_t  available; // authoritative RESEARCH_ITEM_AVAILABLE_OFFSET
    uint16_t techIdx;   // index in research vector (0..255)
    float    progress;  // authoritative RESEARCH_ITEM_PROGRESS_OFFSET
};
#pragma pack(pop)
static_assert(sizeof(VehicleSoftSyncResearchEntry) == 8u,
              "VehicleSoftSyncResearchEntry wire size must be 8 bytes");

unsigned TwoStates_CaptureSoftSyncResearch(const BYTE* world,
                                           VehicleSoftSyncResearchEntry* outEntries,
                                           unsigned maxEntries);
void TwoStates_RefreshSoftSyncResearchEntries(const BYTE* world,
                                              VehicleSoftSyncResearchEntry* entries,
                                              unsigned count);
bool TwoStates_ApplySoftSyncResearch(BYTE* world,
                                     const VehicleSoftSyncResearchEntry* entries,
                                     unsigned count,
                                     bool* outAnyUpdated = nullptr);

void VehicleSoftSync_Bind(const TsmHost* host);
void VehicleSoftSync_Reset();

// Host: schedules an immediate soft-sync batch on the next tick boundary
// (called when StateHash comparison notices vehicle logical or position drift).
void VehicleSoftSync_RequestImmediate();
void VehicleSoftSync_RequestImmediateSweep();
unsigned long long VehicleSoftSync_LastSweepDoneTick();
bool VehicleSoftSync_ConsumeImmediateRequestedForTest();

// Host, main thread after a simulation tick completes.
void VehicleSoftSync_HostTick(unsigned long long tick);
typedef void (*VehicleSoftSyncPacketSinkFn)(const void* data, size_t size, void* ctx);
int VehicleSoftSync_RunHostTickForTest(unsigned long long tick,
                                       VehicleSoftSyncPacketSinkFn sinkFn,
                                       void* sinkCtx);

// Host, main thread inside Commands_Boundary right before sending/applying a soft-sync batch.
void VehicleSoftSync_RefreshCommandTreasury(void* data, size_t size);

// Both PCs, main thread inside Commands_Boundary.
bool VehicleSoftSync_ApplyCommand(const void* data, size_t size);

// Resolves the building a vehicle (or its lead locomotive if a coupled wagon) is currently parked/stopped at.
BYTE* VehicleSoftSync_ResolveEffectiveBld(const BYTE* v);
bool VehicleSoftSync_IsRailSplinePositionManaged(const BYTE* v);
bool VehicleSoftSync_HasActiveEnginePathForTest(const BYTE* v);
bool VehicleSoftSync_IsVehicleInSpaceFlightForTest(const BYTE* w, const BYTE* v);
void VehicleSoftSync_TranslateWithChildrenForTest(BYTE* v, float dx, float dy, float dz, bool smoothBlend);

// Test helper: builds a wire packet into outBuf (returns true if non-empty).
bool VehicleSoftSync_BuildPacketForTest(void* outBuf, size_t maxBytes, size_t* outSize, bool immediate);
bool VehicleSoftSync_BuildExactPacketForTest(void* outBuf, size_t maxBytes, size_t* outSize);
bool VehicleSoftSync_TestShiftedBldApply();
bool VehicleSoftSync_TestFarmFieldDedupAndCropStage();
bool VehicleSoftSync_TestScheduleIdxHeal();
bool VehicleSoftSync_TestSubThresholdCargoQuantization();
bool VehicleSoftSync_TestV39ResearchCoStopsAndContainers();
unsigned VehicleSoftSync_LastSweepBldSentForTest();
unsigned VehicleSoftSync_LastSweepVehSentForTest();
bool VehicleSoftSync_IsUrgentSweepPendingOrActiveForTest();
int VehicleSoftSync_ComputeUrgentImmediateBatchesPerTickForTest(unsigned totalBld, unsigned totalCon, unsigned totalVeh);
bool VehicleSoftSync_IsVehicleActivelyBayDockedForTest(const BYTE* v, bool stoppedAtBld);
unsigned VehicleSoftSync_GetCoIdleHomeStreakForTest(unsigned vehicleId);
unsigned long long VehicleSoftSync_GetDockedMismatchStreakTicksForTest(unsigned vehicleId);
unsigned long long VehicleSoftSync_GetResearchUpdatedForTest();

struct VehicleSoftSyncDiagStats {
    unsigned long long batchesSent;
    unsigned long long batchesApplied;
    unsigned long long immediateSweeps;
    unsigned long long vehiclesSynced;
    unsigned long long posSnapped;
    unsigned long long posBlended;
    unsigned long long activePathCatchups;
    unsigned long long cargoUpdated;
    unsigned long long bldStorageUpdated;
    float lastMaxDriftM;
    float lastPostSyncMaxDriftM;
    float allTimeMaxDriftM;
    unsigned long long bldUpdated;
    unsigned long long vehUpdated;
    unsigned long long sweepsCompleted;
    int lastSweepBatches;
    int lastSweepPerTick;
    int lastSweepTicks;
    bool lastSweepHitCap;
};
void VehicleSoftSync_GetDiagStats(VehicleSoftSyncDiagStats* out);
