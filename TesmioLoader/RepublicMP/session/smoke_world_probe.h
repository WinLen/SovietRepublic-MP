// SPDX-License-Identifier: GPL-3.0-only
// World-introspection helpers and [SMOKE_PARITY] emitter for live E2E gameplay scenarios.
#pragma once

#include "../determinism/state_hash.h"
#include <stddef.h>

struct SmokeRoadConstrSiteInfo {
    unsigned long long sitePtr;
    unsigned char payRub;
    unsigned char payUsd;
    unsigned char autoStop;
    int ownerSlot;
};

void SmokeProbe_SetExeBase(const unsigned char* exeBase);
bool SmokeProbe_ReadSummary(StateSummary* out);
void SmokeProbe_LogAct(const char* step, const char* role, const char* status,
                       int gen, unsigned long long tick, const char* detail);
void SmokeProbe_FormatParityLine(const char* tag, const char* role, unsigned long long tick,
                                 const StateSummary* summary, char* outBuf, size_t outCap);
void SmokeProbe_LogParity(const char* tag, const char* role, unsigned long long tick);
void SmokeProbe_EmitClientLatency(const char* step, const char* role, unsigned long long submitMs);
void SmokeProbe_ReadNetCounts(int* outRoads, int* outPaths);
int  SmokeProbe_ReadNetCategoryCount(int category);
int  SmokeProbe_CountRoadSegsNearPos(const float nearPos[3], float maxDistXZ);
bool SmokeProbe_ReadRoadConstrSiteAtPos(const float nearPos[3], float maxDistXZ,
                                        SmokeRoadConstrSiteInfo* outInfo);

bool SmokeProbe_FindBuildingTypeInMenu(const char* const* preferredNames, int nameCount,
                                       unsigned fallbackCategory, char* outName, size_t outCap);
bool SmokeProbe_FindResidentialTypeInMenu(char* outName, size_t outCap);
bool SmokeProbe_FindSmallestResidentialTypeInMenu(char* outName, size_t outCap);

int  SmokeProbe_FindClearBuildSites(int stateOwner, bool inBorderZone, float minClearance,
                                    float outSites[][3], float outDir[3], int maxSites);

bool SmokeProbe_FindNewestBuildingNear(const float nearPos[3], float maxDistXZ,
                                       float outPos[3], int* outCategory);
unsigned long long SmokeProbe_FindBuildingPtrAtPos(const float pos[3], int category);
bool SmokeProbe_ReadBuildingCitizenCount(unsigned long long bldPtr, int* outCount);

bool SmokeProbe_FindOwnedBuildingForSetting(int stateOwner, float outPos[3], int* outCategory,
                                            unsigned long long* outWorkersWord);

unsigned long long SmokeProbe_FindOwnedBuildingPtr(int stateOwner);
unsigned long long SmokeProbe_FindOwnedBuildingPtrEx(int stateOwner, unsigned long long excludePtr);
unsigned long long SmokeProbe_FindOwnedConstructionOfficePtr(int stateOwner, float outPos[3], int* outCat);
bool SmokeProbe_ReadLastCompletedBuilding(unsigned long long* outPtr, float outPos[3], int* outCat);
bool SmokeProbe_ReadLastUnfinishedBuilding(unsigned long long* outPtr, float outPos[3], int* outCat);
unsigned long long SmokeProbe_FindOwnedVehiclePtr(int stateOwner);
unsigned long long SmokeProbe_FindOwnedVehiclePtrEx(int stateOwner, unsigned long long excludePtr);
unsigned long long SmokeProbe_FindNewestOwnedRoadVehiclePtr(int stateOwner, unsigned long long excludePtr);
bool SmokeProbe_IsObjectPtrLiveWithId(const unsigned char* exeBase, unsigned beginRva,
                                      unsigned idOffset, unsigned long long ptr, int expectedId);
bool SmokeProbe_ReadVehiclePtrByIndex(int idx, unsigned long long* outPtr, int* outId);
bool SmokeProbe_ReadVehicleStopCount(unsigned long long vehPtr, unsigned* outCount);

// Classifies vehicle building parking for manual stop/cargo tests:
//   2 = parked inside a completed Road Depot (dkind == 0x0E, safe for manual stops)
//   0 = assigned/parked in an office or customs building (CO 0x1B, TS 0x2C, Customs 0x14/0x2B/0x2D,
//       or Distribution Office [bld+0xD08] != 0) whose Building::Update (0x1607DD) clears veh+0x638
//   1 = free or parked in another regular building
int SmokeProbe_ClassifyVehicleParkingForStops(unsigned long long vehPtr);

bool SmokeProbe_ReadBuildingFieldAtPos(const float pos[3], int category, unsigned offset,
                                       unsigned size, unsigned long long* outVal);

bool SmokeProbe_FindMovingActivePathVehicle(float minBldDistM, unsigned long long* outVehPtr,
                                            unsigned* outVehId, float* outMinBldDist,
                                            int* outCat = nullptr, float* outSpeed = nullptr);
bool SmokeProbe_RunUtilityHashInvarianceCheck(char* outUtilName, size_t outUtilCap,
                                              char* outCargoName, size_t outCargoCap);

struct SmokeTerrainGridSample {
    float centerH;
    float minH;
    float maxH;
    float heights[25];
    unsigned int hashQ;
    int validCount;
};

typedef bool (*SmokeTerrainSampleFn)(float x, float z, float* outY);

bool SmokeProbe_SampleTerrainGrid(float centerX, float centerZ, float stepMeters,
                                  SmokeTerrainGridSample* outSample,
                                  SmokeTerrainSampleFn customFn = nullptr);
float SmokeProbe_ComputeTerrainGridMaxDelta(const SmokeTerrainGridSample& before,
                                            const SmokeTerrainGridSample& after,
                                            int* outChangedPoints = nullptr);

struct SmokeFrontlineCatalogSnapshot {
    int resDllLoaded;
    int flDllLoaded;
    int totalResources;
    int flResourcesFound;
    int minFlResourceIdx;
    int flResourcesPriced;
    int defenceMenuCount;
    int factoryMenuCount;
    int flVehTypeCount;
    int flVehAllowedCount;
    int liveFlBldCount;
    int liveFlVehCount;
    int sessionIniPriceReport;
};

bool SmokeProbe_InspectFrontlineCatalog(SmokeFrontlineCatalogSnapshot* outSnap);
bool SmokeProbe_SubmitFrontlineVehiclePurchase(int stateOwner, const float* preferredDepotPos,
                                               unsigned* outTypeIdx, char* outScript, size_t outScriptCap,
                                               double* outPriceRub, char* outDiag, size_t outDiagCap);
