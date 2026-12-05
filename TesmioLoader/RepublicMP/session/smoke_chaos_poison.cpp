// SPDX-License-Identifier: GPL-3.0-only
// See smoke_chaos_poison.h.
#include "smoke_chaos_poison.h"
#include "two_states.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include "../lockstep/commands.h"
#include "../world_sync/networks/road_sync.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static INIT_ONCE s_poisonEnvOnce = INIT_ONCE_STATIC_INIT;
static bool s_poisonEnabled = false;
static uint64_t s_poisonSeed = 20261130ULL;

static BOOL CALLBACK InitPoisonEnvCallback(PINIT_ONCE, PVOID, PVOID*)
{
    char buf[64] = {};
    if (GetEnvironmentVariableA("REPUBLICMP_SMOKE_POISON", buf, sizeof(buf)) > 0 && strcmp(buf, "1") == 0) {
        s_poisonEnabled = true;
    }
    buf[0] = '\0';
    if (GetEnvironmentVariableA("REPUBLICMP_SMOKE_SEED", buf, sizeof(buf)) > 0 && buf[0] != '\0') {
        char* endPtr = nullptr;
        const unsigned long long parsed = _strtoui64(buf, &endPtr, 10);
        if (endPtr != buf && parsed > 0ULL) {
            s_poisonSeed = static_cast<uint64_t>(parsed);
        }
    }
    return TRUE;
}

static void EnsurePoisonInit()
{
    InitOnceExecuteOnce(&s_poisonEnvOnce, InitPoisonEnvCallback, nullptr, nullptr);
}

uint64_t SmokePoison_NextU64(uint64_t* state)
{
    if (!state) return 0ULL;
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

float SmokePoison_NextFloat(uint64_t* state, float lo, float hi)
{
    const uint64_t r = SmokePoison_NextU64(state);
    const double u = static_cast<double>(r >> 11) * (1.0 / 9007199254740992.0);
    return lo + static_cast<float>(u) * (hi - lo);
}

bool SmokePoison_IsEnabled()
{
    EnsurePoisonInit();
    return s_poisonEnabled;
}

uint64_t SmokePoison_GetSeed()
{
    EnsurePoisonInit();
    return s_poisonSeed;
}

void SmokePoison_InitForTest(bool enabled, uint64_t seed)
{
    EnsurePoisonInit();
    s_poisonEnabled = enabled;
    s_poisonSeed = seed ? seed : 20261130ULL;
}

static void PoisonCameraAndRay(const unsigned char* exeBase, bool isHost, uint64_t* rng)
{
    const float angle = SmokePoison_NextFloat(rng, 0.0f, 6.28318f);
    const float radius = SmokePoison_NextFloat(rng, 180.0f, 650.0f);
    const float center = isHost ? -1200.0f : 1400.0f;
    const float pos[3] = {
        center + cosf(angle) * radius,
        isHost ? SmokePoison_NextFloat(rng, 95.0f, 210.0f) : SmokePoison_NextFloat(rng, 220.0f, 380.0f),
        center + sinf(angle) * radius,
    };
    const float look[3] = {
        center * 0.85f,
        12.0f,
        center * 0.85f,
    };
    if (reinterpret_cast<uintptr_t>(exeBase) > 0x10000ULL) {
        (void)TwoStates_ApplyCameraView(pos, look);
    }

    float curRay[6] = {};
    if (SafeMemcpyPod(curRay, exeBase + WORLD_RVA + WORLD_MOUSE_RAY_OFFSET, sizeof(curRay))) {
        float dirX = look[0] - pos[0];
        float dirY = look[1] - pos[1];
        float dirZ = look[2] - pos[2];
        const float len = sqrtf(dirX * dirX + dirY * dirY + dirZ * dirZ);
        if (len > 0.01f) {
            dirX /= len;
            dirY /= len;
            dirZ /= len;
        } else {
            dirX = 0.0f;
            dirY = -1.0f;
            dirZ = 0.0f;
        }
        const float newRay[6] = { pos[0], pos[1], pos[2], dirX, dirY, dirZ };
        (void)SafeMemcpyPod(const_cast<unsigned char*>(exeBase) + WORLD_RVA + WORLD_MOUSE_RAY_OFFSET,
                            newRay, sizeof(newRay));
    }

    // Also diverge local world+0xFA8 (cursor2 raw hit point read by 0x440B90 in HoverTools_Sign)
    // so live E2E immediately catches any regression in HoverTools cursor2 replication.
    float curCursor2[3] = {};
    if (SafeMemcpyPod(curCursor2, exeBase + WORLD_RVA + 0xFA8u, sizeof(curCursor2))) {
        const float poisonedCursor2[3] = {
            isHost ? (-1800.0f - SmokePoison_NextFloat(rng, 10.0f, 120.0f))
                   : ( 1800.0f + SmokePoison_NextFloat(rng, 10.0f, 120.0f)),
            12.0f,
            isHost ? (-1800.0f - SmokePoison_NextFloat(rng, 10.0f, 120.0f))
                   : ( 1800.0f + SmokePoison_NextFloat(rng, 10.0f, 120.0f)),
        };
        (void)SafeMemcpyPod(const_cast<unsigned char*>(exeBase) + WORLD_RVA + 0xFA8u,
                            poisonedCursor2, sizeof(poisonedCursor2));
    }
}

static void PoisonInputBuffer(const unsigned char* exeBase, unsigned long long tick, uint64_t* rng)
{
    static const unsigned kSafeModKeys[] = {
        0x10u, // VK_SHIFT
        0x11u, // VK_CONTROL
        0x12u, // VK_MENU
        0x1Du, // DIK_LCONTROL
        0x2Au, // DIK_LSHIFT
        0x36u, // DIK_RSHIFT
        0xA0u, // VK_LSHIFT
        0xA2u, // VK_LCONTROL
    };
    unsigned char sample[INPUT_STATE_WITH_BUTTONS_BYTES] = {};
    if (!SafeMemcpyPod(sample, exeBase + HUD_MOUSE_STATE_RVA, sizeof(sample))) return;

    const unsigned char bit = static_cast<unsigned char>((SmokePoison_NextU64(rng) & 1ULL) ? 0x80u : 0x00u);
    for (unsigned idx : kSafeModKeys) {
        sample[idx] = static_cast<unsigned char>((SmokePoison_NextU64(rng) & 1ULL) ? 0x80u : bit);
    }
    // Keep +0x302/+0x304 poisoned continuously, and pulse +0x300 sparsely so Switch noise learning isn't flooded.
    if ((tick % 19ULL) == 0ULL) {
        sample[0x300u] = static_cast<unsigned char>(SmokePoison_NextU64(rng) & 1ULL);
    }
    sample[0x302u] = static_cast<unsigned char>(SmokePoison_NextU64(rng) & 1ULL);
    sample[0x304u] = static_cast<unsigned char>(SmokePoison_NextU64(rng) & 1ULL);

    (void)SafeMemcpyPod(const_cast<unsigned char*>(exeBase) + HUD_MOUSE_STATE_RVA, sample, sizeof(sample));
}

static void PoisonNetworkManagersAndPickModes(const unsigned char* exeBase, bool isHost, uint64_t* rng)
{
    static const unsigned kMgrOffsets[2] = { WORLD_ROAD_MANAGER_OFFSET, WORLD_PED_MANAGER_OFFSET };
    const float baseCurve = isHost ? 4.0f : 44.0f;
    const float curveVal = baseCurve + SmokePoison_NextFloat(rng, 0.0f, 16.0f);
    const float auxVal = SmokePoison_NextFloat(rng, 1.0f, 6.0f);

    for (unsigned mgrOff : kMgrOffsets) {
        uintptr_t mgrAddr = 0;
        float existing = 0.0f;
        if (SafeReadPod(exeBase + WORLD_RVA + mgrOff, &mgrAddr) &&
            IsPointerLikeX64(static_cast<uint64_t>(mgrAddr)) &&
            SafeReadPod(reinterpret_cast<const void*>(mgrAddr + NET_MGR_CURVE_OFFSET), &existing)) {
            (void)SafeWritePod(reinterpret_cast<void*>(mgrAddr + NET_MGR_CURVE_OFFSET), curveVal);
            (void)SafeWritePod(reinterpret_cast<void*>(mgrAddr + NET_MGR_CURVE_AUX_OFFSET), auxVal);
        }
    }

    unsigned char existingModeA = 0;
    unsigned char existingModeB = 0;
    if (SafeReadPod(exeBase + WORLD_RVA + WORLD_PICK_MODE_A_OFFSET, &existingModeA) &&
        SafeReadPod(exeBase + WORLD_RVA + WORLD_PICK_MODE_B_OFFSET, &existingModeB)) {
        const unsigned char modeA = static_cast<unsigned char>(SmokePoison_NextU64(rng) & 1ULL);
        const unsigned char modeB = static_cast<unsigned char>((SmokePoison_NextU64(rng) + (isHost ? 1ULL : 0ULL)) & 1ULL);
        (void)SafeWritePod(const_cast<unsigned char*>(exeBase) + WORLD_RVA + WORLD_PICK_MODE_A_OFFSET, modeA);
        (void)SafeWritePod(const_cast<unsigned char*>(exeBase) + WORLD_RVA + WORLD_PICK_MODE_B_OFFSET, modeB);
    }

    // Diverge 2-byte scratch money buffer (+0xB32) and CONTINUING_Y_OFFSET (+0xFC0)
    // between Host and Client to verify zero switch spam and placement-guard isolation under --poison.
    // (Never touch 0xA32150: that is CAMPAIGN_RVA, not PRESET_CURVE_MODE_RVA!)
    uint16_t existingScratchB32 = 0;
    if (SafeReadPod(exeBase + WORLD_RVA + WORLD_FORMAT_MONEY_BUF_OFF, &existingScratchB32)) {
        const uint16_t scratchVal = static_cast<uint16_t>(
            (isHost ? 0x1200u : 0x5600u) | (SmokePoison_NextU64(rng) & 0xFFu));
        (void)SafeWritePod(const_cast<unsigned char*>(exeBase) + WORLD_RVA + WORLD_FORMAT_MONEY_BUF_OFF, scratchVal);
    }

    float existingContY = 0.0f;
    if (SafeReadPod(exeBase + WORLD_RVA + 0xFC0u, &existingContY)) {
        const float contYVal = (isHost ? -12.5f : 18.5f) + SmokePoison_NextFloat(rng, -2.0f, 2.0f);
        (void)SafeWritePod(const_cast<unsigned char*>(exeBase) + WORLD_RVA + 0xFC0u, contYVal);
    }
}

void SmokePoison_ApplyFrameDivergence(const unsigned char* exeBase, bool isHost,
                                      unsigned long long tick, unsigned long long seed,
                                      bool skipInputPoison)
{
    if (!exeBase || !SmokePoison_IsEnabled()) return;
    if (Commands_IsApplyingRemote() || RoadSync_IsApplyingSegment()) return;

    const uint64_t effectiveSeed = seed ? static_cast<uint64_t>(seed) : SmokePoison_GetSeed();
    uint64_t rng = effectiveSeed ^
                   (isHost ? 0xA5A5A5A55A5A5A5AULL : 0x5A5A5A5AA5A5A5A5ULL) ^
                   (static_cast<uint64_t>(tick) * 0x9E3779B97F4A7C15ULL);
    (void)SmokePoison_NextU64(&rng);

    PoisonCameraAndRay(exeBase, isHost, &rng);
    if (!skipInputPoison) {
        PoisonInputBuffer(exeBase, tick, &rng);
    }
    PoisonNetworkManagersAndPickModes(exeBase, isHost, &rng);
}

void SmokePoison_DivergePreResyncTimers(const unsigned char* exeBase, bool isHost)
{
    if (!exeBase) return;
    float existingTimer = 0.0f;
    if (SafeReadPod(exeBase + MIDDAY_PRICE_TIMER_RVA, &existingTimer)) {
        (void)SafeWritePod(const_cast<unsigned char*>(exeBase) + MIDDAY_PRICE_TIMER_RVA,
                           isHost ? 1.95f : 0.05f);
    }
    int existingCounter = 0;
    if (SafeReadPod(exeBase + 0x9E03B8u, &existingCounter)) {
        (void)SafeWritePod(const_cast<unsigned char*>(exeBase) + 0x9E03B8u, isHost ? 47 : 3);
    }
    if (SafeReadPod(exeBase + 0x9E0400u, &existingCounter)) {
        (void)SafeWritePod(const_cast<unsigned char*>(exeBase) + 0x9E0400u, isHost ? 13 : 29);
    }
}
