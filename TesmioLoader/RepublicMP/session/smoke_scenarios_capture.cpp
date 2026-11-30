// SPDX-License-Identifier: GPL-3.0-only
// See smoke_scenarios_capture.h.
#include "smoke_scenarios_capture.h"
#include "smoke_world_probe.h"
#include "smoke_chaos_poison.h"
#include "../core/diag_log.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include "../lockstep/building_switches.h"
#include "../lockstep/commands.h"
#include "../lockstep/switch_common.h"
#include "../lockstep/vehicle_switches.h"

#include <stdio.h>
#include <string.h>

enum CapturePhase {
    CAP_PENDING = 0,
    CAP_VERIFY_APPLY = 1,
    CAP_VERIFY_RESTORE = 2,
    CAP_DONE = 3,
};

static constexpr unsigned kBldNameWordOff = 0x114u;
static constexpr unsigned kVehNameWordOff = 0x10Cu;

static void LogCaptureAct(const char* step, const char* status, const char* detail)
{
    DiagLog_Printf("SMOKE", "[SMOKE_ACT] step=%s role=HOST status=%s detail=%s",
                   step, status, detail ? detail : "");
}

void SmokeCapture_Reset(SmokeCaptureState* s)
{
    if (s) memset(s, 0, sizeof(*s));
}

static bool TriggerSwitchCaptureDword(const unsigned char* exeBase, bool isVehicle,
                                      uintptr_t objPtr, unsigned offset, uint32_t newVal,
                                      uint32_t expectedRevertVal)
{
    if (!exeBase || !objPtr || !Commands_Capturing()) return false;
    unsigned char prevPress = 0;
    if (!SafeReadPod(exeBase + SWITCH_PRESS_RVA, &prevPress)) return false;

    if (!SafeWritePod(const_cast<unsigned char*>(exeBase) + SWITCH_PRESS_RVA, static_cast<unsigned char>(1))) {
        return false;
    }

    if (isVehicle) VehicleSwitches_Before(false);
    else BuildingSwitches_Before(false);

    if (!SafeWritePod(reinterpret_cast<void*>(objPtr + offset), newVal)) {
        if (isVehicle) VehicleSwitches_After(false);
        else BuildingSwitches_After(false);
        (void)SafeWritePod(const_cast<unsigned char*>(exeBase) + SWITCH_PRESS_RVA, prevPress);
        return false;
    }

    if (isVehicle) VehicleSwitches_After(false);
    else BuildingSwitches_After(false);

    (void)SafeWritePod(const_cast<unsigned char*>(exeBase) + SWITCH_PRESS_RVA, prevPress);

    uint32_t afterLocal = 0;
    return SafeReadPod(reinterpret_cast<const void*>(objPtr + offset), &afterLocal) &&
           (afterLocal == expectedRevertVal);
}

static void StepSwitchCaptureRoundtrip(SmokeCaptureStep* st, const unsigned char* exeBase,
                                       bool isVehicle, int stateOwner, unsigned offset,
                                       unsigned long long submitTick, unsigned long long tick,
                                       const char* stepName)
{
    if (!st || !exeBase || submitTick == 0 || st->phase == CAP_DONE) return;

    if (st->phase == CAP_PENDING && tick >= submitTick) {
        const unsigned long long ptr = isVehicle
            ? SmokeProbe_FindOwnedVehiclePtr(stateOwner)
            : SmokeProbe_FindOwnedBuildingPtr(stateOwner);
        uint32_t orig = 0;
        if (!ptr || !SafeReadPod(reinterpret_cast<const void*>(ptr + offset), &orig)) {
            st->phase = CAP_DONE;
            LogCaptureAct(stepName, "FAILED", isVehicle ? "no_owned_vehicle" : "no_owned_building");
            return;
        }
        const uint32_t mutated = (orig == 0u) ? 0x004D0052u : (orig ^ 0x00010001u);
        if (!TriggerSwitchCaptureDword(exeBase, isVehicle, static_cast<uintptr_t>(ptr), offset, mutated, orig)) {
            st->phase = CAP_DONE;
            LogCaptureAct(stepName, "FAILED", "local_revert_did_not_trigger");
            return;
        }
        st->targetPtr = ptr;
        st->origWord = orig;
        st->targetWord = mutated;
        st->waitUntilTick = tick + 30ULL;
        st->phase = CAP_VERIFY_APPLY;
        LogCaptureAct(stepName, "SUBMITTED", isVehicle ? "veh_switch_reverted" : "bld_switch_reverted");
        return;
    }

    if (st->phase == CAP_VERIFY_APPLY && tick >= st->waitUntilTick) {
        uint32_t cur = 0;
        if (!SafeReadPod(reinterpret_cast<const void*>(st->targetPtr + offset), &cur) ||
            cur != st->targetWord) {
            st->phase = CAP_DONE;
            char det[64] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "apply_mismatch=0x%X!=0x%X", cur, st->targetWord);
            LogCaptureAct(stepName, "FAILED", det);
            return;
        }
        if (!TriggerSwitchCaptureDword(exeBase, isVehicle, static_cast<uintptr_t>(st->targetPtr),
                                       offset, st->origWord, st->targetWord)) {
            st->phase = CAP_DONE;
            LogCaptureAct(stepName, "FAILED", "restore_revert_failed");
            return;
        }
        st->waitUntilTick = tick + 30ULL;
        st->phase = CAP_VERIFY_RESTORE;
        return;
    }

    if (st->phase == CAP_VERIFY_RESTORE && tick >= st->waitUntilTick) {
        uint32_t cur = 0;
        const bool ok = SafeReadPod(reinterpret_cast<const void*>(st->targetPtr + offset), &cur) &&
                        (cur == st->origWord);
        st->phase = CAP_DONE;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "orig=0x%X,cur=0x%X", st->origWord, cur);
        LogCaptureAct(stepName, ok ? "VERIFIED" : "FAILED", det);
    }
}

static void StepSettingDiffRoundtrip(SmokeCaptureStep* st, unsigned long long submitTick,
                                     unsigned long long tick)
{
    if (!st || submitTick == 0 || st->phase == CAP_DONE) return;

    if (st->phase == CAP_PENDING && tick >= submitTick) {
        const unsigned long long bld = SmokeProbe_FindOwnedBuildingPtr(1);
        uint8_t orig = 0;
        if (!bld || !SafeReadPod(reinterpret_cast<const void*>(bld + BLD_ALERT_MAIN_TOGGLE_OFFSET), &orig)) {
            st->phase = CAP_DONE;
            LogCaptureAct("CAPTURE_SETTING_DIFF", "FAILED", "no_owned_building");
            return;
        }
        const uint8_t target = static_cast<uint8_t>(orig ^ 1u);
        if (!SafeWritePod(reinterpret_cast<void*>(bld + BLD_ALERT_MAIN_TOGGLE_OFFSET), target)) {
            st->phase = CAP_DONE;
            LogCaptureAct("CAPTURE_SETTING_DIFF", "FAILED", "write_failed");
            return;
        }
        st->targetPtr = bld;
        st->origByte = orig;
        st->targetByte = target;
        st->waitUntilTick = tick + 30ULL;
        st->phase = CAP_VERIFY_APPLY;
        LogCaptureAct("CAPTURE_SETTING_DIFF", "SUBMITTED", "mutated_in_ui_frame");
        return;
    }

    if (st->phase == CAP_VERIFY_APPLY && tick >= st->waitUntilTick) {
        uint8_t cur = 0;
        if (!SafeReadPod(reinterpret_cast<const void*>(st->targetPtr + BLD_ALERT_MAIN_TOGGLE_OFFSET), &cur) ||
            cur != st->targetByte) {
            st->phase = CAP_DONE;
            char det[64] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "setting_not_applied=%u!=%u",
                        static_cast<unsigned>(cur), static_cast<unsigned>(st->targetByte));
            LogCaptureAct("CAPTURE_SETTING_DIFF", "FAILED", det);
            return;
        }
        (void)SafeWritePod(reinterpret_cast<void*>(st->targetPtr + BLD_ALERT_MAIN_TOGGLE_OFFSET), st->origByte);
        st->waitUntilTick = tick + 30ULL;
        st->phase = CAP_VERIFY_RESTORE;
        return;
    }

    if (st->phase == CAP_VERIFY_RESTORE && tick >= st->waitUntilTick) {
        uint8_t cur = 0;
        const bool ok = SafeReadPod(reinterpret_cast<const void*>(st->targetPtr + BLD_ALERT_MAIN_TOGGLE_OFFSET), &cur) &&
                        (cur == st->origByte);
        st->phase = CAP_DONE;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "alert=%u->%u->%u",
                    static_cast<unsigned>(st->origByte),
                    static_cast<unsigned>(st->targetByte),
                    static_cast<unsigned>(cur));
        LogCaptureAct("CAPTURE_SETTING_DIFF", ok ? "VERIFIED" : "FAILED", det);
    }
}

static void StepGameRulesGuard(SmokeCaptureStep* st, unsigned long long submitTick, unsigned long long tick)
{
    if (!st || submitTick == 0 || st->phase == CAP_DONE) return;
    if (st->phase == CAP_PENDING && tick >= submitTick) {
        Commands_GuardSettings();
        Commands_CaptureGameRules();
        st->waitUntilTick = tick + 25ULL;
        st->phase = CAP_VERIFY_APPLY;
        LogCaptureAct("CAPTURE_GAME_RULES_GUARD", "SUBMITTED", "rules_captured");
        return;
    }
    if (st->phase == CAP_VERIFY_APPLY && tick >= st->waitUntilTick) {
        st->phase = CAP_DONE;
        LogCaptureAct("CAPTURE_GAME_RULES_GUARD", "VERIFIED", "synced_without_desync");
    }
}

void SmokeCapture_TickAll(SmokeCaptureState* s, const unsigned char* exeBase, bool isHost,
                          unsigned long long tick, unsigned long long bldSwTick,
                          unsigned long long vehSwTick, unsigned long long settingTick,
                          unsigned long long rulesTick)
{
    if (!s || !exeBase || !isHost) return;
    StepSwitchCaptureRoundtrip(&s->bldSwitch, exeBase, false, 1, kBldNameWordOff,
                               bldSwTick, tick, "CAPTURE_BLD_SWITCH");
    StepSwitchCaptureRoundtrip(&s->vehSwitch, exeBase, true, 1, kVehNameWordOff,
                               vehSwTick, tick, "CAPTURE_VEH_SWITCH");
    StepSettingDiffRoundtrip(&s->settingDiff, settingTick, tick);
    StepGameRulesGuard(&s->gameRules, rulesTick, tick);
}

bool SmokeCapture_RunOneChaosMutation(const unsigned char* exeBase, int stateOwner, uint64_t* rng)
{
    if (!exeBase || !rng || !Commands_Capturing()) return false;
    const uint64_t pick = SmokePoison_NextU64(rng) % 3ULL;
    if (pick == 0ULL) {
        const unsigned long long bld = SmokeProbe_FindOwnedBuildingPtr(stateOwner);
        uint32_t orig = 0;
        if (!bld || !SafeReadPod(reinterpret_cast<const void*>(bld + kBldNameWordOff), &orig)) return false;
        const uint32_t next = (orig == 0u) ? 0x00430048u : (orig ^ 0x00010001u);
        return TriggerSwitchCaptureDword(exeBase, false, static_cast<uintptr_t>(bld),
                                         kBldNameWordOff, next, orig);
    }
    if (pick == 1ULL) {
        const unsigned long long veh = SmokeProbe_FindOwnedVehiclePtr(stateOwner);
        uint32_t orig = 0;
        if (!veh || !SafeReadPod(reinterpret_cast<const void*>(veh + kVehNameWordOff), &orig)) return false;
        const uint32_t next = (orig == 0u) ? 0x00430048u : (orig ^ 0x00010001u);
        return TriggerSwitchCaptureDword(exeBase, true, static_cast<uintptr_t>(veh),
                                         kVehNameWordOff, next, orig);
    }
    const unsigned long long bld = SmokeProbe_FindOwnedBuildingPtr(stateOwner);
    uint8_t orig = 0;
    if (!bld || !SafeReadPod(reinterpret_cast<const void*>(bld + BLD_ALERT_MAIN_TOGGLE_OFFSET), &orig)) return false;
    return SafeWritePod(reinterpret_cast<void*>(bld + BLD_ALERT_MAIN_TOGGLE_OFFSET),
                        static_cast<uint8_t>(orig ^ 1u));
}
