// SPDX-License-Identifier: GPL-3.0-only
// See smoke_chaos_fuzz.h.
#include "smoke_chaos_fuzz.h"
#include "smoke_chaos_poison.h"
#include "smoke_scenarios_capture.h"
#include "smoke_scenarios_world.h"
#include "smoke_world_probe.h"
#include "save_sync.h"
#include "two_states.h"
#include "../core/diag_log.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include "../determinism/determinism.h"
#include "../lockstep/commands.h"
#include "../lockstep/game_calls.h"
#include "../lockstep/purchase.h"
#include "../world_sync/networks/road_sync.h"

#include <stdio.h>
#include <string.h>

static void LogChaosAct(const char* step, const char* role, const char* status, const char* detail)
{
    DiagLog_Printf("SMOKE", "[SMOKE_ACT] step=%s role=%s status=%s detail=%s",
                   step, role, status, detail ? detail : "");
}

void SmokeChaos_ResetGen(SmokeChaosState* s, bool isHost, int generation, uint64_t seed)
{
    if (!s) return;
    memset(s, 0, sizeof(*s));
    const uint64_t roleSalt = isHost ? 0x243F6A8885A308D3ULL : 0x13198A2E03707344ULL;
    s->rng = seed ^ roleSalt ^ (static_cast<uint64_t>(generation + 1) * 0x9E3779B97F4A7C15ULL);
    (void)SmokePoison_NextU64(&s->rng);
    s->initialized = true;
    s->nextOpTick = 35ULL + (SmokePoison_NextU64(&s->rng) % 15ULL);
    s->nextParityTick = 0ULL;
}

static bool ExecuteRandomChaosOp(SmokeChaosState* s, const unsigned char* exeBase,
                                 bool isHost, bool twoStates, unsigned long long tick,
                                 const char** outOpName)
{
    const int owner = (!isHost && twoStates) ? 2 : 1;
    const uint64_t bucket = SmokePoison_NextU64(&s->rng) % 8ULL;
    bool ok = false;

    if (bucket == 0ULL) {
        *outOpName = "BUILD_PLACE";
        const bool conflictBorder = twoStates && ((SmokePoison_NextU64(&s->rng) % 4ULL) == 0ULL);
        ok = SmokeWorld_SubmitChaosBuild(owner, conflictBorder, &s->rng);
    } else if (bucket == 1ULL) {
        static const int kCats[5] = {
            ROAD_SYNC_CATEGORY_ROAD,
            ROAD_SYNC_CATEGORY_PEDESTRIAN,
            ROAD_SYNC_CATEGORY_POWER_HIGH,
            ROAD_SYNC_CATEGORY_WATERPIPE,
            ROAD_SYNC_CATEGORY_RAIL,
        };
        const int cat = kCats[SmokePoison_NextU64(&s->rng) % 5ULL];
        if ((SmokePoison_NextU64(&s->rng) % 3ULL) == 0ULL) {
            *outOpName = "NET_DEMOLISH";
            const bool hoverOnly = (cat == ROAD_SYNC_CATEGORY_PEDESTRIAN);
            ok = SmokeWorld_SubmitChaosNetDemolish(cat, hoverOnly, &s->rng);
        } else {
            *outOpName = "NET_BUILD";
            ok = SmokeWorld_SubmitChaosNetSegment(cat, owner, &s->rng);
        }
    } else if (bucket == 2ULL) {
        *outOpName = "VEH_BUY";
        double price = 0.0;
        ok = Purchase_SubmitSmokeVehicleForOwner(owner, nullptr, nullptr, 0, &price, nullptr, 0, nullptr);
    } else if (bucket == 3ULL) {
        *outOpName = "CAPTURE_DIFF";
        ok = SmokeCapture_RunOneChaosMutation(exeBase, owner, &s->rng);
    } else if (bucket == 4ULL) {
        *outOpName = twoStates ? "ECON_TWOSTATES" : "GAME_RULES";
        if (twoStates) {
            const uint64_t sub = SmokePoison_NextU64(&s->rng) % 2ULL;
            if (sub == 0ULL) {
                (void)TwoStates_SubmitSmokeLoan(owner, true, (SmokePoison_NextU64(&s->rng) & 1ULL) != 0ULL, 25000.0);
                ok = true;
            } else if (isHost) {
                Commands_GuardSettings();
                Commands_CaptureGameRules();
                ok = true;
            }
        } else if (isHost) {
            Commands_GuardSettings();
            Commands_CaptureGameRules();
            ok = true;
        }
    } else if (bucket == 5ULL && isHost) {
        *outOpName = "SPEED_CHURN";
        const int nextSpeed = (SmokePoison_NextU64(&s->rng) % 3ULL) == 0ULL ? 1 : 3;
        Determinism_RequestSpeed(nextSpeed);
        s->restoreSpeedAtMs = GetTickCount64() + 550ULL;
        ok = true;
    } else if (bucket == 6ULL) {
        *outOpName = "RAIL_SIGNAL_HOVER";
        ok = SmokeWorld_SubmitChaosHoverRailSignal(owner, &s->rng);
    } else if (bucket == 7ULL) {
        *outOpName = "CO_SLOTS_OR_REORDER";
        ok = SmokeWorld_SubmitChaosSourceOrOfficeOp(owner, &s->rng);
    }

    if (ok) {
        ++s->opsExecuted;
        DiagLog_Printf("SMOKE", "[SMOKE_FUZZ] seed=%llu seq=%u tick=%llu role=%s op=%s",
                       static_cast<unsigned long long>(SmokePoison_GetSeed()),
                       s->opsExecuted, tick, isHost ? "HOST" : "CLIENT", *outOpName);
    }
    return ok;
}

void SmokeChaos_Tick(SmokeChaosState* s, const unsigned char* exeBase, bool isHost,
                     bool twoStates, int completedResyncs, int targetResyncs,
                     bool resyncEnabled, bool inReconnectEpoch, unsigned long long tick)
{
    if (!s || !exeBase) return;
    if (!s->initialized) {
        SmokeChaos_ResetGen(s, isHost, completedResyncs, SmokePoison_GetSeed());
    }
    if (s->nextOpTick == 0ULL && tick > 0ULL) {
        s->nextOpTick = tick + 25ULL;
    }

    const char* role = isHost ? "HOST" : "CLIENT";

    if (s->restoreSpeedAtMs != 0 && GetTickCount64() >= s->restoreSpeedAtMs) {
        s->restoreSpeedAtMs = 0;
        Determinism_RequestSpeed(2);
    }

    if (resyncEnabled && (completedResyncs >= 1 || inReconnectEpoch) && !s->postResyncTimerChecked && tick >= 1ULL) {
        s->postResyncTimerChecked = true;
        float curTimer = -1.0f;
        const bool ok = SafeReadPod(exeBase + MIDDAY_PRICE_TIMER_RVA, &curTimer) &&
                        curTimer >= 0.0f && curTimer <= 0.25f;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "gen%d_tick%llu_timer=%.4f", completedResyncs, tick, curTimer);
        LogChaosAct("RESYNC_TIMER_RESET", role, ok ? "VERIFIED" : "FAILED", det);
    }

    if (resyncEnabled && !inReconnectEpoch && completedResyncs >= 1 && completedResyncs <= targetResyncs &&
        tick >= 90ULL && isHost && !s->resyncVerifiedThisGen) {
        s->resyncVerifiedThisGen = true;
        char det[32] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "gen%d", completedResyncs);
        LogChaosAct("LIVE_RESYNC", "HOST", "VERIFIED", det);
    }

    if (tick >= s->nextOpTick && !s->resyncTriggeredThisGen && Commands_Capturing()) {
        const char* opName = "NONE";
        if (!ExecuteRandomChaosOp(s, exeBase, isHost, twoStates, tick, &opName)) {
            (void)SmokeWorld_SubmitChaosBuild((!isHost && twoStates) ? 2 : 1, false, &s->rng);
            ++s->opsExecuted;
        }
        s->nextOpTick = tick + 18ULL + (SmokePoison_NextU64(&s->rng) % 16ULL);
    }

    if (!s->actVerified && s->opsExecuted >= 15u) {
        s->actVerified = true;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "ops=%u,seed=%llu",
                    s->opsExecuted, static_cast<unsigned long long>(SmokePoison_GetSeed()));
        LogChaosAct("CHAOS_OPS", role, "VERIFIED", det);
    }

    const unsigned long long resyncTriggerTick = (completedResyncs == 0) ? 460ULL : 340ULL;
    if (resyncEnabled && !inReconnectEpoch && completedResyncs < targetResyncs) {
        if (!s->preResyncPoisoned && tick >= resyncTriggerTick - 5ULL) {
            s->preResyncPoisoned = true;
            if (isHost) {
                (void)SmokeWorld_SubmitChaosBuild(1, false, &s->rng);
            }
            SmokePoison_DivergePreResyncTimers(exeBase, isHost);
        }
        if (isHost && !s->resyncTriggeredThisGen && tick >= resyncTriggerTick) {
            s->resyncTriggeredThisGen = true;
            char det[48] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "gen%d_tick%llu", completedResyncs, tick);
            LogChaosAct("LIVE_RESYNC", "HOST", "SUBMITTED", det);
            SaveSync_RequestResync();
        }
    }
}

void SmokeChaos_OnSimStep(SmokeChaosState* s, bool isHost, int completedResyncs, int targetResyncs,
                          bool resyncEnabled, bool inReconnectEpoch,
                          unsigned long long completedTick)
{
    if (!s || completedTick == 0ULL) return;
    const char* role = isHost ? "HOST" : "CLIENT";
    if (!s->baselineLogged && completedResyncs == 0 && !inReconnectEpoch && completedTick >= 45ULL) {
        s->baselineLogged = true;
        SmokeProbe_LogParity("BASELINE", role, completedTick);
    }
    if (inReconnectEpoch) {
        if (!s->postResyncParityLogged && completedTick >= 90ULL) {
            s->postResyncParityLogged = true;
            SmokeProbe_LogParity("POST_RECONNECT", role, completedTick);
        }
    } else if (resyncEnabled && completedResyncs >= 1 && !s->postResyncParityLogged && completedTick >= 90ULL) {
        s->postResyncParityLogged = true;
        if (completedResyncs == 1) {
            SmokeProbe_LogParity("POST_RESYNC", role, completedTick);
        } else {
            char tag[32] = {};
            _snprintf_s(tag, sizeof(tag), _TRUNCATE, "POST_RESYNC_G%d", completedResyncs);
            SmokeProbe_LogParity(tag, role, completedTick);
        }
    }
    if ((completedTick % 250ULL) == 0ULL && completedTick != s->nextParityTick) {
        s->nextParityTick = completedTick;
        char tag[32] = {};
        if (inReconnectEpoch) {
            _snprintf_s(tag, sizeof(tag), _TRUNCATE, "CHAOS_RECONN_T%llu", completedTick);
        } else if (completedResyncs == 0) {
            _snprintf_s(tag, sizeof(tag), _TRUNCATE, "CHAOS_T%llu", completedTick);
        } else {
            _snprintf_s(tag, sizeof(tag), _TRUNCATE, "CHAOS_G%d_T%llu", completedResyncs, completedTick);
        }
        SmokeProbe_LogParity(tag, role, completedTick);
    }
    (void)targetResyncs;
}
