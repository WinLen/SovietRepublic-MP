// SPDX-License-Identifier: GPL-3.0-only
// Real Capture-Path Roundtrip scenarios (Capture -> Local Revert -> Lockstep Wire -> Apply).
// Mutates live engine UI/setting words so the real detectors (BuildingSwitches, VehicleSwitches,
// SettingsSync_LockstepDetect, Commands_CaptureGameRules) must catch and replicate them.
#pragma once

#include <stdint.h>

struct SmokeCaptureStep {
    int phase;
    unsigned long long waitUntilTick;
    unsigned long long targetPtr;
    uint32_t origWord;
    uint32_t targetWord;
    uint8_t origByte;
    uint8_t targetByte;
};

struct SmokeCaptureState {
    SmokeCaptureStep bldSwitch;
    SmokeCaptureStep vehSwitch;
    SmokeCaptureStep settingDiff;
    SmokeCaptureStep gameRules;
};

void SmokeCapture_Reset(SmokeCaptureState* s);
void SmokeCapture_TickAll(SmokeCaptureState* s, const unsigned char* exeBase, bool isHost,
                          unsigned long long tick, unsigned long long bldSwTick,
                          unsigned long long vehSwTick, unsigned long long settingTick,
                          unsigned long long rulesTick);
bool SmokeCapture_RunOneChaosMutation(const unsigned char* exeBase, int stateOwner, uint64_t* rng);
