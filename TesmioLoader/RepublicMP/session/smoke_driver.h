// SPDX-License-Identifier: GPL-3.0-only
// Isolated Live Active Scenario Driver for automated dual-window smoke verification.
// Completely dormant unless REPUBLICMP_SMOKE_ACTIONS=1 is set in the environment.
#pragma once

void SmokeDriver_SetExeBase(const unsigned char* exeBase);
void SmokeDriver_Tick(bool worldLoaded);
void SmokeDriver_ResetForTest();
bool SmokeDriver_IsEnabled();
