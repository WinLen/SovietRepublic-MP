// SPDX-License-Identifier: GPL-3.0-only
// World-introspection helpers and [SMOKE_PARITY] emitter for live E2E gameplay scenarios.
#pragma once

#include "../determinism/state_hash.h"
#include <stddef.h>

void SmokeProbe_SetExeBase(const unsigned char* exeBase);
bool SmokeProbe_ReadSummary(StateSummary* out);
void SmokeProbe_LogParity(const char* tag, const char* role, unsigned long long tick);
void SmokeProbe_EmitClientLatency(const char* step, const char* role, unsigned long long submitMs);
void SmokeProbe_ReadNetCounts(int* outRoads, int* outPaths);
int  SmokeProbe_ReadNetCategoryCount(int category);

bool SmokeProbe_FindBuildingTypeInMenu(const char* const* preferredNames, int nameCount,
                                       unsigned fallbackCategory, char* outName, size_t outCap);
bool SmokeProbe_FindResidentialTypeInMenu(char* outName, size_t outCap);

int  SmokeProbe_FindClearBuildSites(int stateOwner, bool inBorderZone, float minClearance,
                                    float outSites[][3], float outDir[3], int maxSites);

bool SmokeProbe_FindNewestBuildingNear(const float nearPos[3], float maxDistXZ,
                                       float outPos[3], int* outCategory);

bool SmokeProbe_FindOwnedBuildingForSetting(int stateOwner, float outPos[3], int* outCategory,
                                            unsigned long long* outWorkersWord);

unsigned long long SmokeProbe_FindOwnedBuildingPtr(int stateOwner);
unsigned long long SmokeProbe_FindOwnedVehiclePtr(int stateOwner);

bool SmokeProbe_ReadBuildingFieldAtPos(const float pos[3], int category, unsigned offset,
                                       unsigned size, unsigned long long* outVal);
