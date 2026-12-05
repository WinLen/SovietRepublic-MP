// SPDX-License-Identifier: GPL-3.0-only
// Live E2E Gameplay Scenario Driver for automated dual-window smoke & full verification.
// Completely dormant unless REPUBLICMP_SMOKE_ACTIONS=1 is set in the environment.
#pragma once

void SmokeDriver_SetExeBase(const unsigned char* exeBase);
void SmokeDriver_Tick(bool worldLoaded);
void SmokeDriver_OnBeforeLate(bool isStepFrame, bool paused, unsigned long long tick, bool isHost);
void SmokeDriver_OnAfterLate(bool isStepFrame, bool paused, unsigned long long tick, bool isHost);
void SmokeDriver_OnSimStep(unsigned long long completedTick, bool isHost);
void SmokeDriver_ResetForTest();
bool SmokeDriver_IsEnabled();
const char* SmokeDriver_GetProfile();

// Wave-2 live E2E world scenarios (implemented in smoke_scenarios_world.cpp).
bool SmokeWorld_IsF1WireframeArmed();
void SmokeWorld_TickF1WireframeGridSnap(int gen, bool isHost,
                                        unsigned long long armTick, unsigned long long restoreTick,
                                        unsigned long long tick);
void SmokeWorld_TickCoResidentialGetCitizens(int gen, bool isHost,
                                             unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickCoResidentialAutoMoveInComplete(int gen, bool isHost,
                                                   unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickConstrGuards(int gen, bool isHost, bool hasSrcBld,
                                 const float srcBldPos[3], int srcBldCat,
                                 unsigned long long tick);
void SmokeWorld_TickRealisticDemolRulePrep(int gen, bool isHost,
                                           unsigned long long prepTick, unsigned long long tick);
void SmokeWorld_TickPausedBlueprintDemolish(int gen, bool isHost, unsigned long long tick);
bool SmokeWorld_IsPausedBlueprintDemolishDone();
void SmokeWorld_TickPausedCancelDemolish(int gen, bool isHost, bool hasDepot,
                                         const float depotPos[3], int depotCat,
                                         unsigned long long tick);
bool SmokeWorld_IsPausedCancelDemolishDone();
