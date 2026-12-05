// SPDX-License-Identifier: GPL-3.0-only
// Lockstep: building and world settings changed in windows as commands (by SoylentGreed).
//
// Windows write their settings straight into the objects, on the clicking PC
// only: a building's own words (the house window's options and limits), its
// storage slots (+970, 0xe0 each: the storage window's amounts, percentages,
// "store this item", the auto purchase amounts - the slot's own words, its
// +00 and +18 entries of 0x10 bytes and its +30 words) and the bottom menu's
// world settings block (+af8 auto-build with rubles, +afc with dollars, +b00
// immigrant auto-invite, +b04 auto-purchase of resources or goods, +b08 the
// citizens' option, +c798). Around the interface routine, on frames with a
// click (or Enter) over the interface, they are copied and compared
// afterwards; the changed words are put back at once and one command per
// object writes them on every PC at the boundary. Words the building settings
// sync carries with its own follow-up steps (session/settings_sync) are left
// to it, heap addresses are not carried, and words the interface changes
// without a click are learned from sampled frames and left out.
#pragma once

#include "tesmio_plugin.h"

void BuildingSwitches_Bind(const TsmHost* host);
void BuildingSwitches_Reset();

// Render thread, around the interface routine. simBusy: the simulation's phase
// runs now (the comparison is skipped).
void BuildingSwitches_Before(bool simBusy);
void BuildingSwitches_After(bool simBusy);

// The command (lockstep/commands).
bool BuildingSwitches_ApplyCommand(const void* data, size_t size);

// Returns the building pointer whose +0xEB0 cancelDemolition flag was set on an
// active demolition site (+0xEA8 != 0) by the last BuildingSwitches_ApplyCommand,
// and resets the stored pointer to 0.
__int64 BuildingSwitches_TakeLastCancelDemolishTarget();

// Captures manual one-time resource purchase sliders from world + WORLD_UI_RES_SLIDERS_OFFSET.
bool BuildingSwitches_CaptureManualBuy(unsigned long long world, unsigned long long building, int currencyMode);

// Captures auto-buy / auto-export resource sliders (+0x0C) or auto-buy disable for building +0x9E8/+0x9EC.
bool BuildingSwitches_CaptureAutoBuy(unsigned long long world, unsigned long long building, int currencyMode, bool isDisable);

// Captures University (category 0x1B) research program selection and professor ratio (+0x11A8).
bool BuildingSwitches_CaptureUnivResearch(unsigned long long building, int ownerState,
                                          int oldTechIdx, int newTechIdx,
                                          unsigned oldRatioBits, unsigned newRatioBits);

// Testable predicate: true if `offset` in a BUILDING struct (0x1420 bytes) is excluded as a view/vector field.
bool BuildingSwitches_IsExcludedBuildingOffset(unsigned offset);

// Testable predicate: true if `offset` in a KIND_SLOT switch range is excluded from switch capture/revert.
bool BuildingSwitches_IsLeftOutSlotOffsetForTest(unsigned offset, bool click = false);

// Restores a building's +0x114..+0x194 name from the current frame's snapshot when Rename_Capture handles it.
void BuildingSwitches_RevertBuildingName(unsigned long long building);

bool BuildingSwitches_IsOneByteWorldSettingForTest(unsigned at);
bool BuildingSwitches_IsLocalPerStateWorldSettingForTest(unsigned at);
bool BuildingSwitches_IsNoiseEmptyForTest();
bool BuildingSwitches_ClickedForTest();
struct SwitchPerfStatsForTest;
void BuildingSwitches_GetStatsForTest(SwitchPerfStatsForTest* out);

// Tool stub target for building_copyweights (FN_TOOL_COPY_WEIGHTS_RVA) in Late tool dispatch.
unsigned long long BuildingSwitches_CopyWeightsTool(unsigned long long world, unsigned long long a2);
void BuildingSwitches_SetCopyWeightsOverrideForTest(unsigned long long (*fn)(unsigned long long world, unsigned long long a2));
bool BuildingSwitches_IsNonPointerBuildingWordForTest(unsigned offset, unsigned long long building = 0);
bool BuildingSwitches_IsNeverNoiseBuildingWordForTest(unsigned offset, unsigned long long building = 0);
