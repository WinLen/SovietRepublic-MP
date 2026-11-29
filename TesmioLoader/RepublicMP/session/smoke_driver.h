// SPDX-License-Identifier: GPL-3.0-only
// Live E2E Gameplay Scenario Driver for automated dual-window smoke & full verification.
// Completely dormant unless REPUBLICMP_SMOKE_ACTIONS=1 is set in the environment.
#pragma once

void SmokeDriver_SetExeBase(const unsigned char* exeBase);
void SmokeDriver_Tick(bool worldLoaded);
void SmokeDriver_OnSimStep(unsigned long long completedTick, bool isHost);
void SmokeDriver_ResetForTest();
bool SmokeDriver_IsEnabled();
const char* SmokeDriver_GetProfile();
