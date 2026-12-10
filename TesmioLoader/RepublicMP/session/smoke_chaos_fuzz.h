// SPDX-License-Identifier: GPL-3.0-only
// Seeded Deterministic Chaos Fuzzer for live dual-window E2E & soak runs.
#pragma once

#include <stdint.h>

struct SmokeChaosState {
    uint64_t rng;
    bool initialized;
    bool baselineLogged;
    bool actVerified;
    bool preResyncPoisoned;
    bool resyncTriggeredThisGen;
    bool resyncVerifiedThisGen;
    bool postResyncTimerChecked;
    bool postResyncParityLogged;
    unsigned opsExecuted;
    unsigned long long nextOpTick;
    unsigned long long nextParityTick;
    uint64_t restoreSpeedAtMs;
};

void SmokeChaos_ResetGen(SmokeChaosState* s, bool isHost, int generation, uint64_t seed);
void SmokeChaos_Tick(SmokeChaosState* s, const unsigned char* exeBase, bool isHost,
                     bool twoStates, int completedResyncs, int targetResyncs,
                     bool resyncEnabled, bool inReconnectEpoch, unsigned long long tick);
void SmokeChaos_OnSimStep(SmokeChaosState* s, bool isHost, int completedResyncs, int targetResyncs,
                          bool resyncEnabled, bool inReconnectEpoch,
                          unsigned long long completedTick);
