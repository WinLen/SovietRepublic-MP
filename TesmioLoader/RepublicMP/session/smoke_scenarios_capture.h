// SPDX-License-Identifier: GPL-3.0-only
// Real Capture-Path Roundtrip scenarios (Capture -> Local Revert -> Lockstep Wire -> Apply).
// Mutates live engine UI/setting words so the real detectors (BuildingSwitches, VehicleSwitches,
// SettingsSync_LockstepDetect, Commands_CaptureGameRules) must catch and replicate them.
#pragma once

#include <stdint.h>

struct SmokeCaptureStep {
    int phase;
    int targetId;
    unsigned long long waitUntilTick;
    unsigned long long targetPtr;
    uint32_t origWord;
    uint32_t targetWord;
    uint8_t origByte;
    uint8_t targetByte;
};

struct SmokeCargoStep {
    int stage;
    int objId;
    int targetId;
    unsigned stopIdx;
    unsigned seededStopCount;
    unsigned long long waitUntilTick;
    unsigned long long objPtr;
    unsigned long long targetPtr;
    unsigned long long submitMs;
};

struct SmokeCaptureState {
    int generation;
    SmokeCaptureStep bldSwitch;
    SmokeCaptureStep vehSwitch;
    SmokeCaptureStep settingDiff;
    SmokeCaptureStep gameRules;
    SmokeCargoStep cargoLinkHost;
    SmokeCargoStep cargoStopClient;
};

void SmokeCapture_Reset(SmokeCaptureState* s);
void SmokeCapture_TickAll(SmokeCaptureState* s, const unsigned char* exeBase, bool isHost,
                          bool twoStates, unsigned long long tick,
                          unsigned long long bldSwTick, unsigned long long vehSwTick,
                          unsigned long long settingTick, unsigned long long rulesTick,
                          unsigned long long cargoLinkTick = 0ULL,
                          unsigned long long cargoStopTick = 0ULL,
                          int preferClientVehIdx = -1,
                          const float* hostLinkSrcPos = nullptr,
                          const float* hostLinkDstPos = nullptr);
bool SmokeCapture_RunOneChaosMutation(const unsigned char* exeBase, int stateOwner, uint64_t* rng);
bool SmokeCapture_SubmitRemoveBuildingLink(unsigned long long srcBld, unsigned long long dstBld);
