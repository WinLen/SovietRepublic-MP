// SPDX-License-Identifier: GPL-3.0-only
// Adversarial Local-State Poisoner for live E2E & unit chaos verification.
// Deliberately diverges ONLY local unsaved UI/camera/input/timer globals
// between Host and Client so any isolation leak triggers an immediate desync.
#pragma once

#include <stdint.h>

uint64_t SmokePoison_NextU64(uint64_t* state);
float    SmokePoison_NextFloat(uint64_t* state, float lo, float hi);

bool     SmokePoison_IsEnabled();
uint64_t SmokePoison_GetSeed();
void     SmokePoison_InitForTest(bool enabled, uint64_t seed);

void SmokePoison_ApplyFrameDivergence(const unsigned char* exeBase, bool isHost,
                                      unsigned long long tick, unsigned long long seed,
                                      bool skipInputPoison = false);
void SmokePoison_DivergePreResyncTimers(const unsigned char* exeBase, bool isHost);
