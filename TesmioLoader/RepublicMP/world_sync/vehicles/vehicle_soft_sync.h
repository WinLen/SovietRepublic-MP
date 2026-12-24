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

#ifndef SOFT_SYNC_VEH_CARGO_MAX
#define SOFT_SYNC_VEH_CARGO_MAX 10
#endif

void VehicleSoftSync_Bind(const TsmHost* host);
void VehicleSoftSync_Reset();

// Host: schedules an immediate soft-sync batch on the next tick boundary
// (called when StateHash comparison notices vehicle logical or position drift).
void VehicleSoftSync_RequestImmediate();
void VehicleSoftSync_RequestImmediateSweep();
bool VehicleSoftSync_ConsumeImmediateRequestedForTest();

// Host, main thread after a simulation tick completes.
void VehicleSoftSync_HostTick(unsigned long long tick);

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
bool VehicleSoftSync_TestScheduleIdxHeal();
unsigned VehicleSoftSync_LastSweepBldSentForTest();
unsigned VehicleSoftSync_LastSweepVehSentForTest();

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
