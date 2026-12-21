// SPDX-License-Identifier: GPL-3.0-only
// Lockstep: window buttons as commands (by SoylentGreed).
//
// Some window buttons change the world through one routine call: the vehicle
// window's send to depot, release, stop / start, clear line and next skin, the
// line window's launch, copy schedule and replace, the lines list's new line,
// the building windows' "call all vehicles home". Each such call site (a CALL
// rel32 in the window's handler) is pointed at a relay. While commands are
// captured the call is not made on the clicking PC: its arguments become a
// command (vehicles, buildings and lines by identity, numbers as they are) and
// every PC makes the same call at the boundary.
#pragma once

#include "tesmio_plugin.h"

void GameCalls_Bind(const TsmHost* host);

// Startup: points the call sites at their relays. Sites whose bytes differ are left alone.
bool GameCalls_Install();

// The command (lockstep/commands).
enum SpaceActionKind {
    SPACE_ACT_REENTRY_TARGETED = 1,
    SPACE_ACT_DEORBIT = 2,
    SPACE_ACT_ABORT = 3,
    SPACE_ACT_VEH_CABLEWAY_REVERSE = 4,
    SPACE_ACT_VEH_TURN_AROUND = 5,
    SPACE_ACT_TRAIN_MANUAL_STOP = 6,
    SPACE_ACT_TRAIN_IGNORE_RED = 7,
};
enum SpaceActionSiteKind {
    SPACE_SITE_REENTRY_TARGETED = 1,
    SPACE_SITE_DEORBIT_OR_ABORT = 2,
    SPACE_SITE_VEH_REVERSE_OR_TURN = 3,
    SPACE_SITE_TRAIN_MANUAL_STOP = 4,
    SPACE_SITE_TRAIN_IGNORE_RED = 5,
};

bool GameCalls_ApplyCommand(const void* data, size_t size);
bool GameCalls_ApplyOfficeReorderCommand(const void* data, size_t size);
bool GameCalls_ApplySpaceActionCommand(const void* data, size_t size);
bool GameCalls_ApplyOfficeQueuePermutation(unsigned long long* sites, float* dists, size_t count,
                                           const unsigned short* newOrder, size_t orderCount);
bool GameCalls_BuildOfficeReorderPayloadForTest(const BYTE* itemsVec, const BYTE* office,
                                                void* outBuf, size_t maxBytes, size_t* outBytes);
bool GameCalls_IsDenominationCommand(const void* data, size_t size);
void GameCalls_ResetSessionState();

// Pure helper for rail/road depot row drag-drop self-drop filtering (0x7C7E87 / 0x7C7ED8).
bool GameCalls_IsDepotRowSelfDrop(unsigned long long dragged, unsigned long long hoveredResolved,
                                  unsigned long long hoveredRaw, unsigned long long rowHead);

// Test helper for residential building invite-citizens command (0x6F8CC0 -> 0x823470).
void GameCalls_InviteCitizensForTest(unsigned long long world, unsigned long long building, unsigned mode);

// Test helpers for vehicle window schedule & launch commands (0x7D6B00).
void GameCalls_AddBorderStopForTest(unsigned long long world, unsigned long long vehicle,
                                    unsigned long long borderBld, int insertIdx);
void GameCalls_DeleteStopForTest(unsigned long long world, unsigned long long vehicle, int stopIdx);
void GameCalls_ChangeCurrentStopForTest(unsigned long long vehicle, int stopIdx);
void GameCalls_ReleaseVehicleForTest(unsigned long long vehicle);
bool GameCalls_CheckOfficeCallAllowedForTest(unsigned targetRva, const BYTE* officeBld,
                                             const BYTE* targetBld, unsigned char triggerImmediateScan);
void GameCalls_RecoverOrphanedCarrierMechanismsForTest(unsigned long long vehicle);
bool GameCalls_ShouldRecoverCarrierForSiteForTest(unsigned callAt, unsigned target, const char* schema);
bool GameCalls_HasCallSiteForTest(unsigned atSiteRva, unsigned targetRoutineRva);
const char* GameCalls_GetSiteSchemaForTest(unsigned atSiteRva);
bool GameCalls_CheckTwoStatesArgsForTest(unsigned atSiteRva, const unsigned long long* args);
bool GameCalls_CaptureAndRebuildForTest(unsigned atSiteRva, const unsigned long long* inArgs, unsigned long long* outArgs);
bool GameCalls_CaptureMsgForTest(unsigned atSiteRva, const unsigned long long* inArgs,
                                 void* outMsg, size_t maxBytes, size_t* outSize);
bool GameCalls_RunSiteForTest(unsigned atSiteRva, const unsigned long long* args, unsigned long long* outRet);
bool GameCalls_RunSiteWithRetAddrForTest(unsigned atSiteRva, const unsigned long long* args,
                                         unsigned long long* outRet, unsigned long long* inOutRetAddr);
bool GameCalls_BuildRelayStubForTest(unsigned atSiteRva, void* targetFn, BYTE outStub[32]);
bool GameCalls_CaptureSpaceActionForTest(unsigned long long veh, int siteKind, unsigned char abortVariant);
bool GameCalls_GetLastSpaceActionStationErrorForTest();
void GameCalls_SetSpaceActionFnsForTest(unsigned char (*hasReentry)(unsigned long long),
                                        void (*setupReentry)(unsigned long long),
                                        void (*setupDeorbit)(unsigned long long));
bool GameCalls_InstallSpaceActionPatchesForTest(BYTE* testSpaceRelay);
bool GameCalls_InstallVehicleInlinePatchesForTest(BYTE* testSpaceRelay);

// Smoke testbed helper: finds an owned residential building with >= 2 free flats
// and submits a lockstep CALL_INVITE_CITIZENS command for stateOwner.
bool GameCalls_SubmitSmokeInviteCitizens(int stateOwner, unsigned mode, int* outFreeFlats);
// Submits CALL_INVITE_CITIZENS targeting a specific building pointer (including under-construction negative probes).
bool GameCalls_SubmitSmokeInviteCitizensToBuilding(unsigned long long bldPtr, unsigned mode);

enum SmokeVehActionKind {
    SMOKE_VEH_NEXT_SKIN = 1,
    SMOKE_VEH_TOGGLE_STATE = 2,
    SMOKE_VEH_SEND_DEPOT = 3,
    SMOKE_VEH_SELL = 4,
};

// Smoke testbed helpers: vehicle window actions and line creation/deletion.
bool GameCalls_SubmitSmokeVehicleAction(int stateOwner, int preferVehIndex, SmokeVehActionKind kind, int* outVehIndex);
bool GameCalls_SubmitSmokeLineOp(bool deleteLast, int* outLineCountBefore);
bool GameCalls_SubmitSmokeDeleteLinePtr(unsigned long long linePtr);
bool GameCalls_SubmitSmokeAssignCo(unsigned long long officeBld, unsigned long long siteBld, bool unassign);
bool GameCalls_SubmitSmokeOfficeReorder(unsigned long long officeBld);
bool GameCalls_ReadOfficeSites(unsigned long long officeBld, unsigned long long* outSites,
                               size_t maxSites, size_t* outCount);
bool GameCalls_ReadLineManagerCounts(int* outK0Count, int* outK1Count);
bool GameCalls_ReadNewestLinePtrEx(int k0Before, int k1Before, unsigned long long* outLinePtr, int* outTotalLines);
bool GameCalls_ReadNewestLinePtr(unsigned long long* outLinePtr, int* outTotalLines);
bool GameCalls_IsLinePtrInManager(unsigned long long linePtr);
bool GameCalls_SubmitSmokeAssignVehicleToLine(unsigned long long linePtr, unsigned long long vehPtr);

