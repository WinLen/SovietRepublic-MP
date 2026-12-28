// SPDX-License-Identifier: GPL-3.0-only
// Camera-independent building placement: an inline hook on FUN_140569d70,
// the network collision query.
//
// The building tool (FUN_1402bade0) checks its spot and lays its automatic
// access road with 19 direct calls of this query, and two of its inputs come
// from what the local camera sees: argument 10 (byte 1 = test only the
// camera-visible edges, network+0xaa0) and a shortlist the tool fills from
// the visible edges first (network+0xb00/+0xb08, FUN_14056ddd0) - a
// nonempty shortlist replaces the whole network regardless of argument 10.
// With the two cameras in different places the same placement therefore
// tested different roads: the access road took another route on the other
// PC (a duplicate next to the sender's, or one the sender's demolition
// couldn't find), or the building was refused there.
//
// For those 19 call sites only (identified by return address) the hook runs
// the query against the whole network: argument 10 cleared and the
// shortlist's end set to its begin for the call, then restored. Every other
// caller (194 in the road planner alone) gets the native query untouched.
//
// (by SoylentGreed)
#pragma once

#include "tesmio_plugin.h"

#define HOOK_COLLISION_QUERY_RVA 0x590250
#define HOOK_BUILD_SHORTLIST_RVA 0x5942B0

struct PlacementCollisionHitDiag {
    bool valid;
    bool isDirectToolHit;
    int hitCount;
    unsigned int callerRva;
    unsigned int hookRva;
    __int64 networkPtr;
    int category;               // ROAD_SYNC_CATEGORY_* (0..12), -2 for AIRTAXI, -1 if unknown
    unsigned int managerOffset; // WORLD + managerOffset (0 if unknown)
    int segIndex;               // index in [network + 0x2B0..+0x2B8], or -1 if unresolved
    float queryPos[3];          // probe world XYZ (or AABB center for 0x58FF30)
    float clearanceH;
    float clearanceV;
};

void PlacementCollision_Bind(const TsmHost* host);
bool InstallPlacementCollisionHook();

// Explicit placement/validation scope: while active, all direct and nested
// network shortlist builders and collision queries evaluate against the whole
// committed network (+0x2B0..+0x2B8) rather than camera view lists (+0xAA0).
void PlacementCollision_BeginScope(bool active);
void PlacementCollision_EndScope(bool active);
bool PlacementCollision_InScope();

// Lightweight diagnostic capture of the colliding manager/segment inside an
// active placement or remote replay scope.
void PlacementCollision_ResetLastHitDiag();
bool PlacementCollision_GetLastHitDiag(PlacementCollisionHitDiag* out);

// Unit-test helper: populates [network + 0xB00..+0xB08] from [network + 0x2B0..+0x2B8]
// using the same AABB test as 0x5942B0 (falls back to mockOrigFn if segment memory is partial).
bool PlacementCollision_TestBuildShortlistWholeNetwork(
    __int64 network, float minPt[3], float maxPt[3], float margin,
    void (*mockOrigFn)(__int64, float*, float*, float),
    void (*mockPushBackFn)(void*, const __int64*) = nullptr);

// Fast-path diagnostics & unit-test counters for stamped whole-map shortlists.
void PlacementCollision_GetShortlistFastPathStatsForTest(
    unsigned long long* outEmptySkips,
    unsigned long long* outShortlistHits,
    unsigned long long* outFullFallbacks);
void PlacementCollision_ResetShortlistFastPathStatsForTest();

bool PlacementCollision_TestQueryFastPath(
    __int64 network, __int64 a10,
    bool (*mockOrigFn)(__int64, __int64, float, float,
                       __int64, __int64, __int64, __int64, __int64, __int64,
                       __int64, __int64, __int64, __int64, __int64, __int64,
                       __int64, __int64, __int64, __int64));
