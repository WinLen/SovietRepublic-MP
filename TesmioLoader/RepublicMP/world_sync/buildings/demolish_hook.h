// SPDX-License-Identifier: GPL-3.0-only
// Building demolition detection: an inline hook on FUN_140168730, the
// engine's "demolish this building" function.
//
// FUN_140168730(thisPtr, building, p3, p4, p5, p6, p7) - p3/p4 in r8b/r9b,
// p5..p7 on the stack (byte flags; the callee reads only the low byte, the
// hook forwards the raw qwords). Player paths into it:
//   - terrain_demolish tool with the BUILDING_SLOW_ROTATE modifier held
//     (FUN_1403abc90, 4 call sites) - demolishes without the prompt;
//   - the "building_demolish_promt" confirmation button (FUN_1407fc880,
//     calls it with [dialog+0x240] = the building).
// Both write building+0xeb1 = 0 just before the call. It is also called from
// ~8 other places (simulation, other UI) and recursively for attached
// sub-buildings (FUN_140168730 itself).
//
// What is sent: every OUTERMOST call made by local play - not the recursive
// ones, not calls inside a building placement (the placement replay redoes
// those), not calls made while replaying remote work. The building is
// identified by position (obj+0x350) and type category (*(obj+0x318)+0x360);
// the receiver demolishes its own building there with the same flags
// (world_sync/buildings/build_sync, BUILD_SYNC_KIND_DEMOLISH). A building already gone on the
// receiver is skipped, which also makes a demolition both machines' own
// simulations decide on harmless.
#pragma once

#include "tesmio_plugin.h"

#define HOOK_DEMOLISH_RVA 0x181190

void DemolishHook_Bind(const TsmHost* host);
bool InstallDemolishHook();

// Clears pending-demolish dedup cache and legacy capture buffer on session reset.
void DemolishHook_Reset();
unsigned long long DemolishHook_GetScrubbedCitsCount();
unsigned long long DemolishHook_GetScrubbedSiteLinksCount();
size_t DemolishHook_PruneStaleSiteOfficeLinks(unsigned char* exeBase = nullptr);
void DemolishHook_InvokeDestroyBuildingForTest(void* world, unsigned char* bld,
                                               void (*mockDestroy)(void*, unsigned char*, unsigned char));
void DemolishHook_InvokeBuildingDtorForTest(unsigned char* bld, void (*mockDtor)(unsigned char*));

// Testable dedup cache probe: returns true if bldId is already pending within 350ms
// (duplicate -> caller suppresses resubmit); otherwise records (bldId, nowMs) in the
// bounded 8-entry cache and returns false.
bool DemolishHook_CheckAndRecordPendingForTest(int bldId, ULONGLONG nowMs);

// Testable caller-gating probe: Dialog 0x424 (0x83DA62) uses Commands_TakeUi();
// world tools use Commands_TakeLocal().
bool DemolishHook_CanTakeCallerForTest(unsigned long long callerRva);

// Per-frame (game thread, Present hook, after TerrainSync_Tick): sends the
// demolitions captured since the last frame.
void DemolishHook_Tick();

// True while FUN_140168730 is running (local or remote). Road commits made
// inside it are the demolition's own side effects and are not sent.
bool DemolishHook_InDemolish();

struct BuildSyncMsg;

// Temporary whole-map MGR_VIEWLIST (+0xAA0 / +0xAB8) -> MGR_SEGMENTS (+0x2B0)
// scope across all network managers so attached SECOND_ROAD / FACTORYCONN /
// footpath stub cleanup during building demolition & collapse completion is
// 100% camera-independent. Safe to nest (thread-local refcount); deletes made
// during the scope are scrubbed out of the restored camera view-lists.
bool DemolishHook_BeginWholeMapViewListScope(__int64 worldPtr);
void DemolishHook_EndWholeMapViewListScope();

// Calls the original (unhooked) function, for replaying a remote demolition.
// Applies the sender's building+0xeb1, BuildMode, dialog 0x424 settings, and
// demolition office tool assignment. Skips re-calling non-idempotent 0x181190
// when building+0xEA8 is already nonzero. Returns false if it threw.
bool DemolishHook_CallOriginal(__int64 thisPtr, __int64 building, const BuildSyncMsg& msg);
