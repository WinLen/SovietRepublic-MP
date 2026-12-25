// SPDX-License-Identifier: GPL-3.0-only
// Objects of the world as identities the same on every PC (lockstep).
//
// In lockstep the world's lists are the same on every PC: an object travels as
// its place in its list and a check. Vehicles (world +12810) and buildings
// (world +11b08) are checked by their ids (vehicle +4, building +0), lines of
// the lines manager [world +12800] (+0 and +18) and signal nodes (networks
// world +f908 / +fa28) by a hash of their words.
#pragma once

#include <stddef.h>
#include "tesmio_plugin.h"

// Shared upper-bound constants for mod-heavy Workshop catalogs and rail block subblocks.
#ifndef MAX_BUILD_MENU_ENTRIES
#define MAX_BUILD_MENU_ENTRIES      65536u
#endif
#ifndef MAX_VEHICLE_TYPE_ENTRIES
#define MAX_VEHICLE_TYPE_ENTRIES    65536u
#endif
#ifndef MAX_WORLD_TAG_ENTRIES
#define MAX_WORLD_TAG_ENTRIES       65536u
#endif
#ifndef MAX_WORLD_RESOURCE_ENTRIES
#define MAX_WORLD_RESOURCE_ENTRIES  65536u
#endif
#ifndef MAX_RAIL_BLOCK_SUBBLOCKS
#define MAX_RAIL_BLOCK_SUBBLOCKS    65536u
#endif

void WorldRefs_Bind(const TsmHost* host);

typedef unsigned __int64 U64;

#pragma pack(push, 1)
struct RouteRef {
    unsigned list;  // a line: 0 or 1 (the manager's +0 / +18); a node: the network's field
    int place;      // -1: none
    unsigned check; // a building's or vehicle's id, a hash of a line's or node's words
};
#pragma pack(pop)

extern const RouteRef kNoRef;

// Main or render thread; they read the world without a guard (callers use __try).
bool Ref_Vehicle(U64 vehicle, RouteRef& r);
U64 Ref_VehicleAt(const RouteRef& r);
bool Ref_Building(U64 building, RouteRef& r);
U64 Ref_BuildingAt(const RouteRef& r);
bool Ref_Line(U64 line, RouteRef& r);
U64 Ref_LineAt(const RouteRef& r);
bool Ref_Node(U64 node, RouteRef& r);
U64 Ref_NodeAt(const RouteRef& r);

// Shared deterministic hash & vector indexing helpers for lockstep modules.
unsigned Ref_FnvWords(const unsigned* words, int n);
unsigned Ref_NodeCheck(U64 node);
unsigned Ref_IndexInVector(U64 vector, U64 p);
U64 Ref_AtVectorIndex(U64 vector, unsigned index);
void Ref_SetStandInVector(unsigned char* at, const void* begin, size_t bytes);

// Resource (world + 0xC2B0) and VehicleType (world + 0x12840) definition pointer encoding.
bool Ref_DefPtr(U64 p, unsigned char& tag, unsigned& index);
bool Ref_DefPtrAt(unsigned char tag, unsigned index, U64& p);

// Canonical Mixed-DLC-safe VehicleType scriptName resolution & wire encoding (tag == 5 carries scriptName).
void Ref_NormalizeVehicleScriptName(const char* src, char* out, size_t outSize);
bool Ref_ReadVehicleTypeScriptName(U64 vehTypePtr, char* outNorm, size_t outSize);
unsigned char* Ref_FindVehicleTypeByScriptName(unsigned char* world, const char* scriptName);
bool Ref_EncodeDefPtrBytes(U64 p, unsigned char* outBuf, size_t outCap, size_t& outLen);
bool Ref_DecodeDefPtrBytes(const unsigned char* data, size_t size, size_t& at, U64& p);

// Build-menu (world + 0xD320, stride 0x2D0) lookup by index with mixed-DLC name-scan fallback.
U64 Ref_FindBuildMenuRecord(U64 world, int place, const char* name, size_t nameBytes);

// Space Program (dlc5) shared SEH-safe object classification helpers.
bool Ref_IsSpaceVehicleType(U64 vehTypePtr);
bool Ref_IsSpaceLaunchPadBuilding(U64 building);

// Resolves world position for buildings and null-type network construction sites (+0x5D0 midpoint).
// Leaf-SEH isolated per call so a bad/unmapped +0x5D0 never unwinds an enclosing batch __try.
bool Ref_SafeReadEffectiveStructureWorldPos(const unsigned char* bld, float* outX, float* outY, float* outZ);

struct TsmRoutineSig;
bool Ref_CheckRoutineTable(int* cache, const TsmRoutineSig* table, size_t count, const char* moduleTag);

