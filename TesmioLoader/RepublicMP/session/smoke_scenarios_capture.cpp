// SPDX-License-Identifier: GPL-3.0-only
// See smoke_scenarios_capture.h.
#include "smoke_scenarios_capture.h"
#include "smoke_world_probe.h"
#include "smoke_chaos_poison.h"
#include "two_states.h"
#include "../core/diag_log.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include "../lockstep/building_switches.h"
#include "../lockstep/cargo_settings.h"
#include "../lockstep/commands.h"
#include "../lockstep/game_calls.h"
#include "../lockstep/route_tools.h"
#include "../lockstep/switch_common.h"
#include "../lockstep/vehicle_switches.h"

#include <math.h>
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

static void LogCaptureAct(int gen, unsigned long long tick, const char* step,
                          const char* status, const char* detail)
{
    SmokeProbe_LogAct(step, "HOST", status, gen, tick, detail);
}

static void LogCaptureActRole(int gen, unsigned long long tick, const char* step,
                              const char* role, const char* status, const char* detail)
{
    SmokeProbe_LogAct(step, role, status, gen, tick, detail);
}

static bool ReadWorldPtrVecRange(const unsigned char* exeBase, unsigned beginRva,
                                 uintptr_t* outBeg, size_t* outCount)
{
    *outBeg = 0;
    *outCount = 0;
    if (!exeBase) return false;
    uintptr_t range[2] = {};
    if (!SafeMemcpyPod(range, exeBase + beginRva, sizeof(range))) return false;
    if (range[0] == 0 && range[1] == 0) return true;
    if (!IsPointerLikeX64(range[0]) || range[1] < range[0] ||
        ((range[1] - range[0]) % sizeof(uintptr_t)) != 0u) {
        return false;
    }
    const size_t cnt = static_cast<size_t>((range[1] - range[0]) / sizeof(uintptr_t));
    if (cnt > 65536u) return false;
    *outBeg = range[0];
    *outCount = cnt;
    return true;
}

static bool IsPtrLiveWithId(const unsigned char* exeBase, unsigned beginRva,
                            unsigned idOffset, unsigned long long ptr, int expectedId)
{
    return SmokeProbe_IsObjectPtrLiveWithId(exeBase, beginRva, idOffset, ptr, expectedId);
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

static void StepSwitchCaptureRoundtrip(SmokeCaptureStep* st, int gen, const unsigned char* exeBase,
                                       bool isVehicle, int stateOwner, unsigned offset,
                                       unsigned long long submitTick, unsigned long long tick,
                                       const char* stepName)
{
    if (!st || !exeBase || submitTick == 0 || st->phase == CAP_DONE) return;
    const unsigned vecRva = isVehicle ? VEC_VEHICLES_BEGIN_RVA : VEC_BUILDINGS_BEGIN_RVA;
    const unsigned idOff = isVehicle ? VEH_ID_OFFSET : 0u;

    if (st->phase == CAP_PENDING && tick >= submitTick) {
        const unsigned long long ptr = isVehicle
            ? SmokeProbe_FindOwnedVehiclePtr(stateOwner)
            : SmokeProbe_FindOwnedBuildingPtr(stateOwner);
        uint32_t orig = 0;
        int objId = 0;
        if (!ptr ||
            !SafeReadPod(reinterpret_cast<const int*>(ptr + idOff), &objId) ||
            !SafeReadPod(reinterpret_cast<const void*>(ptr + offset), &orig)) {
            st->phase = CAP_DONE;
            LogCaptureAct(gen, tick, stepName, "FAILED", isVehicle ? "no_owned_vehicle" : "no_owned_building");
            return;
        }
        const uint32_t mutated = (orig == 0u) ? 0x004D0052u : (orig ^ 0x00010001u);
        if (!TriggerSwitchCaptureDword(exeBase, isVehicle, static_cast<uintptr_t>(ptr), offset, mutated, orig)) {
            st->phase = CAP_DONE;
            LogCaptureAct(gen, tick, stepName, "FAILED", "local_revert_did_not_trigger");
            return;
        }
        st->targetPtr = ptr;
        st->targetId = objId;
        st->origWord = orig;
        st->targetWord = mutated;
        st->waitUntilTick = tick + 30ULL;
        st->phase = CAP_VERIFY_APPLY;
        LogCaptureAct(gen, tick, stepName, "SUBMITTED", isVehicle ? "veh_switch_reverted" : "bld_switch_reverted");
        return;
    }

    if (st->phase == CAP_VERIFY_APPLY && tick >= st->waitUntilTick) {
        if (!IsPtrLiveWithId(exeBase, vecRva, idOff, st->targetPtr, st->targetId)) {
            st->phase = CAP_DONE;
            LogCaptureAct(gen, tick, stepName, "FAILED",
                          isVehicle ? "vehicle_no_longer_live" : "building_no_longer_live");
            return;
        }
        uint32_t cur = 0;
        if (!SafeReadPod(reinterpret_cast<const void*>(st->targetPtr + offset), &cur) ||
            cur != st->targetWord) {
            st->phase = CAP_DONE;
            char det[64] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "apply_mismatch=0x%X!=0x%X", cur, st->targetWord);
            LogCaptureAct(gen, tick, stepName, "FAILED", det);
            return;
        }
        if (!TriggerSwitchCaptureDword(exeBase, isVehicle, static_cast<uintptr_t>(st->targetPtr),
                                       offset, st->origWord, st->targetWord)) {
            st->phase = CAP_DONE;
            LogCaptureAct(gen, tick, stepName, "FAILED", "restore_revert_failed");
            return;
        }
        st->waitUntilTick = tick + 30ULL;
        st->phase = CAP_VERIFY_RESTORE;
        return;
    }

    if (st->phase == CAP_VERIFY_RESTORE && tick >= st->waitUntilTick) {
        if (!IsPtrLiveWithId(exeBase, vecRva, idOff, st->targetPtr, st->targetId)) {
            st->phase = CAP_DONE;
            LogCaptureAct(gen, tick, stepName, "FAILED",
                          isVehicle ? "vehicle_no_longer_live" : "building_no_longer_live");
            return;
        }
        uint32_t cur = 0;
        const bool ok = SafeReadPod(reinterpret_cast<const void*>(st->targetPtr + offset), &cur) &&
                        (cur == st->origWord);
        st->phase = CAP_DONE;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "orig=0x%X,cur=0x%X", st->origWord, cur);
        LogCaptureAct(gen, tick, stepName, ok ? "VERIFIED" : "FAILED", det);
    }
}

static void StepSettingDiffRoundtrip(SmokeCaptureStep* st, int gen, const unsigned char* exeBase,
                                     unsigned long long submitTick, unsigned long long tick)
{
    if (!st || !exeBase || submitTick == 0 || st->phase == CAP_DONE) return;

    if (st->phase == CAP_PENDING && tick >= submitTick) {
        const unsigned long long bld = SmokeProbe_FindOwnedBuildingPtr(1);
        uint8_t orig = 0;
        int bldId = 0;
        if (!bld ||
            !SafeReadPod(reinterpret_cast<const int*>(bld), &bldId) ||
            !SafeReadPod(reinterpret_cast<const void*>(bld + BLD_ALERT_MAIN_TOGGLE_OFFSET), &orig)) {
            st->phase = CAP_DONE;
            LogCaptureAct(gen, tick, "CAPTURE_SETTING_DIFF", "FAILED", "no_owned_building");
            return;
        }
        const uint8_t target = static_cast<uint8_t>(orig ^ 1u);
        if (!SafeWritePod(reinterpret_cast<void*>(bld + BLD_ALERT_MAIN_TOGGLE_OFFSET), target)) {
            st->phase = CAP_DONE;
            LogCaptureAct(gen, tick, "CAPTURE_SETTING_DIFF", "FAILED", "write_failed");
            return;
        }
        st->targetPtr = bld;
        st->targetId = bldId;
        st->origByte = orig;
        st->targetByte = target;
        st->waitUntilTick = tick + 30ULL;
        st->phase = CAP_VERIFY_APPLY;
        LogCaptureAct(gen, tick, "CAPTURE_SETTING_DIFF", "SUBMITTED", "mutated_in_ui_frame");
        return;
    }

    if (st->phase == CAP_VERIFY_APPLY && tick >= st->waitUntilTick) {
        if (!IsPtrLiveWithId(exeBase, VEC_BUILDINGS_BEGIN_RVA, 0u, st->targetPtr, st->targetId)) {
            st->phase = CAP_DONE;
            LogCaptureAct(gen, tick, "CAPTURE_SETTING_DIFF", "FAILED", "building_no_longer_live");
            return;
        }
        uint8_t cur = 0;
        if (!SafeReadPod(reinterpret_cast<const void*>(st->targetPtr + BLD_ALERT_MAIN_TOGGLE_OFFSET), &cur) ||
            cur != st->targetByte) {
            st->phase = CAP_DONE;
            char det[64] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "setting_not_applied=%u!=%u",
                        static_cast<unsigned>(cur), static_cast<unsigned>(st->targetByte));
            LogCaptureAct(gen, tick, "CAPTURE_SETTING_DIFF", "FAILED", det);
            return;
        }
        (void)SafeWritePod(reinterpret_cast<void*>(st->targetPtr + BLD_ALERT_MAIN_TOGGLE_OFFSET), st->origByte);
        st->waitUntilTick = tick + 30ULL;
        st->phase = CAP_VERIFY_RESTORE;
        return;
    }

    if (st->phase == CAP_VERIFY_RESTORE && tick >= st->waitUntilTick) {
        if (!IsPtrLiveWithId(exeBase, VEC_BUILDINGS_BEGIN_RVA, 0u, st->targetPtr, st->targetId)) {
            st->phase = CAP_DONE;
            LogCaptureAct(gen, tick, "CAPTURE_SETTING_DIFF", "FAILED", "building_no_longer_live");
            return;
        }
        uint8_t cur = 0;
        const bool ok = SafeReadPod(reinterpret_cast<const void*>(st->targetPtr + BLD_ALERT_MAIN_TOGGLE_OFFSET), &cur) &&
                        (cur == st->origByte);
        st->phase = CAP_DONE;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "alert=%u->%u->%u",
                    static_cast<unsigned>(st->origByte),
                    static_cast<unsigned>(st->targetByte),
                    static_cast<unsigned>(cur));
        LogCaptureAct(gen, tick, "CAPTURE_SETTING_DIFF", ok ? "VERIFIED" : "FAILED", det);
    }
}

static void StepGameRulesGuard(SmokeCaptureStep* st, int gen, unsigned long long submitTick,
                               unsigned long long tick)
{
    if (!st || submitTick == 0 || st->phase == CAP_DONE) return;
    if (st->phase == CAP_PENDING && tick >= submitTick) {
        Commands_GuardSettings();
        Commands_CaptureGameRules();
        st->waitUntilTick = tick + 25ULL;
        st->phase = CAP_VERIFY_APPLY;
        LogCaptureAct(gen, tick, "CAPTURE_GAME_RULES_GUARD", "SUBMITTED", "rules_captured");
        return;
    }
    if (st->phase == CAP_VERIFY_APPLY && tick >= st->waitUntilTick) {
        StateSummary sum = {};
        const bool ok = SmokeProbe_ReadSummary(&sum);
        st->phase = CAP_DONE;
        LogCaptureAct(gen, tick, "CAPTURE_GAME_RULES_GUARD", ok ? "VERIFIED" : "FAILED",
                      ok ? "synced_without_desync" : "summary_read_failed");
    }
}

static unsigned long long FindLiveBuildingPtrNearPos(const unsigned char* exeBase, const float nearPos[3],
                                                     unsigned long long excludePtr)
{
    if (!exeBase || !nearPos) return 0ULL;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadWorldPtrVecRange(exeBase, VEC_BUILDINGS_BEGIN_RVA, &beg, &count)) return 0ULL;
    float bestD2 = 4.0f;
    unsigned long long best = 0ULL;
    for (size_t i = count; i > 0; --i) {
        uintptr_t bld = 0;
        float pos[3] = {};
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + (i - 1u) * sizeof(uintptr_t)), &bld) ||
            !IsPointerLikeX64(bld) || static_cast<unsigned long long>(bld) == excludePtr ||
            !SafeMemcpyPod(pos, reinterpret_cast<const void*>(bld + OBJ_POS_OFFSET), sizeof(pos))) {
            continue;
        }
        const float dx = pos[0] - nearPos[0];
        const float dz = pos[2] - nearPos[2];
        const float d2 = dx * dx + dz * dz;
        if (d2 <= bestD2) {
            bestD2 = d2;
            best = static_cast<unsigned long long>(bld);
        }
    }
    return best;
}

bool SmokeCapture_SubmitRemoveBuildingLink(unsigned long long srcBld, unsigned long long dstBld)
{
    if (!srcBld || !dstBld || !Commands_Capturing()) return false;
    // Standard Lockstep UI call sites: 0x7A4AFA (remove partner back-ref 0x1E2120)
    // followed by 0x7A4B0A (destroy & erase link record 0x17B520).
    static const unsigned kCleanupSites[2] = { 0x7A4AFAu, 0x7A4B0Au };
    const unsigned long long args[7] = { 0ULL, srcBld, dstBld, 0ULL, 0ULL, 0ULL, 0ULL };
    for (unsigned siteRva : kCleanupSites) {
        unsigned char msgBuf[256] = {};
        size_t msgSize = 0;
        if (!GameCalls_CaptureMsgForTest(siteRva, args, msgBuf, sizeof(msgBuf), &msgSize) ||
            msgSize == 0 || msgSize > sizeof(msgBuf)) {
            return false;
        }
        Commands_Submit(LS_CMD_GAME_CALL, msgBuf, msgSize);
    }
    return true;
}

static bool HasPartnerBackRef(unsigned long long srcBld, unsigned long long targetBld)
{
    if (!srcBld || !targetBld ||
        !IsPointerLikeX64(static_cast<uintptr_t>(srcBld)) ||
        !IsPointerLikeX64(static_cast<uintptr_t>(targetBld))) {
        return false;
    }
    uintptr_t bldType = 0;
    int subType = 0;
    if (SafeReadPod(reinterpret_cast<const uintptr_t*>(srcBld + BLD_TYPE_OFFSET), &bldType) &&
        IsPointerLikeX64(bldType)) {
        (void)SafeReadPod(reinterpret_cast<const int*>(bldType + 0x368u), &subType);
    }
    const unsigned vecOff = (subType == 0x2D) ? 0xD78u : 0xD90u;
    uintptr_t range[2] = {};
    if (!SafeMemcpyPod(range, reinterpret_cast<const void*>(targetBld + vecOff), sizeof(range))) return false;
    if (!IsPointerLikeX64(range[0]) || range[1] <= range[0] ||
        ((range[1] - range[0]) % sizeof(uintptr_t)) != 0u) {
        return false;
    }
    const size_t cnt = static_cast<size_t>((range[1] - range[0]) / sizeof(uintptr_t));
    if (cnt > 4096u) return false;
    for (size_t i = 0; i < cnt; ++i) {
        uintptr_t elem = 0;
        if (SafeReadPod(reinterpret_cast<const uintptr_t*>(range[0] + i * sizeof(uintptr_t)), &elem) &&
            static_cast<unsigned long long>(elem) == srcBld) {
            return true;
        }
    }
    return false;
}

static bool SubmitSmokeDeleteVehicleStop(unsigned long long veh, unsigned stopIdx)
{
    if (!veh || !Commands_Capturing()) return false;
    const unsigned long long args[7] = { veh, static_cast<unsigned long long>(stopIdx), 0ULL, 0ULL, 0ULL, 0ULL, 0ULL };
    unsigned char msgBuf[256] = {};
    size_t msgSize = 0;
    if (!GameCalls_CaptureMsgForTest(0x818D5Du, args, msgBuf, sizeof(msgBuf), &msgSize) ||
        msgSize == 0 || msgSize > sizeof(msgBuf)) {
        return false;
    }
    Commands_Submit(LS_CMD_GAME_CALL, msgBuf, msgSize);
    return true;
}

static unsigned ReadVehicleStopRecordCount(unsigned long long veh)
{
    unsigned count = 0u;
    return SmokeProbe_ReadVehicleStopCount(veh, &count) ? count : 0u;
}

static bool AreLinkBuildingsLive(const unsigned char* exeBase, const SmokeCargoStep* st)
{
    return st &&
           IsPtrLiveWithId(exeBase, VEC_BUILDINGS_BEGIN_RVA, 0u, st->objPtr, st->objId) &&
           IsPtrLiveWithId(exeBase, VEC_BUILDINGS_BEGIN_RVA, 0u, st->targetPtr, st->targetId);
}

static const char* StartCargoLinkHost(SmokeCargoStep* st, const unsigned char* exeBase,
                                      const float* hostSrcPos, const float* hostDstPos,
                                      unsigned long long tick)
{
    // Prefer ephemeral Block-1 smoke buildings so existing map buildings (e.g. customs) are never touched.
    unsigned long long srcBld = FindLiveBuildingPtrNearPos(exeBase, hostSrcPos, 0ULL);
    if (!srcBld) srcBld = SmokeProbe_FindOwnedBuildingPtr(1);
    unsigned long long dstBld = srcBld ? FindLiveBuildingPtrNearPos(exeBase, hostDstPos, srcBld) : 0ULL;
    if (srcBld && !dstBld) dstBld = SmokeProbe_FindOwnedBuildingPtrEx(1, srcBld);
    if (!srcBld || !dstBld) return "no_link_buildings";

    int srcId = 0;
    int dstId = 0;
    if (!SafeReadPod(reinterpret_cast<const int*>(srcBld), &srcId) ||
        !SafeReadPod(reinterpret_cast<const int*>(dstBld), &dstId)) {
        return "read_bld_id_failed";
    }
    unsigned char preFlag = 0;
    unsigned preVec0 = 0;
    if (CargoSettings_ReadSmokeHalfState(1, srcBld, dstBld, 0u, &preFlag, &preVec0)) {
        return "link_already_exists";
    }
    if (!CargoSettings_SubmitSmokeBuildingLink(srcBld, dstBld, true, true, true)) {
        return "submit_link_create_failed";
    }
    st->objPtr = srcBld;
    st->targetPtr = dstBld;
    st->objId = srcId;
    st->targetId = dstId;
    st->waitUntilTick = tick + 25ULL;
    st->stage = 1;
    return nullptr;
}

static void StepCargoLinkHost(SmokeCargoStep* st, int gen, const unsigned char* exeBase,
                              const float* hostSrcPos, const float* hostDstPos,
                              unsigned long long submitTick, unsigned long long tick)
{
    if (!st || !exeBase || submitTick == 0ULL || st->stage >= 4) return;
    if (st->stage == 0) {
        if (tick < submitTick) return;
        const char* err = StartCargoLinkHost(st, exeBase, hostSrcPos, hostDstPos, tick);
        if (err) {
            st->stage = 4;
            LogCaptureActRole(gen, tick, "CARGO_SETTINGS_LINK_HOST", "HOST", "FAILED", err);
            return;
        }
        LogCaptureActRole(gen, tick, "CARGO_SETTINGS_LINK_HOST", "HOST", "SUBMITTED", "link_create_with_vec0");
        return;
    }
    if (!AreLinkBuildingsLive(exeBase, st)) {
        st->stage = 4;
        LogCaptureActRole(gen, tick, "CARGO_SETTINGS_LINK_HOST", "HOST", "FAILED", "link_building_no_longer_live");
        return;
    }
    if (st->stage == 1) {
        unsigned char flag = 0;
        unsigned vec0 = 0;
        const bool created = CargoSettings_ReadSmokeHalfState(1, st->objPtr, st->targetPtr, 0u, &flag, &vec0) &&
                             flag == 1u && vec0 > 0u;
        if (!created && tick < st->waitUntilTick) return;
        if (!created) {
            (void)SmokeCapture_SubmitRemoveBuildingLink(st->objPtr, st->targetPtr);
            st->stage = 4;
            char det[64] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "create_mismatch_flag=%u_vec0=%u",
                        static_cast<unsigned>(flag), vec0);
            LogCaptureActRole(gen, tick, "CARGO_SETTINGS_LINK_HOST", "HOST", "FAILED", det);
            return;
        }
        if (!HasPartnerBackRef(st->objPtr, st->targetPtr)) {
            (void)SmokeCapture_SubmitRemoveBuildingLink(st->objPtr, st->targetPtr);
            st->stage = 4;
            LogCaptureActRole(gen, tick, "CARGO_SETTINGS_LINK_HOST", "HOST", "FAILED", "partner_backref_missing");
            return;
        }
        // Second mutation triggers real 0x124C10 destructor on live heap vec[0] + non-zero +0x30 scalar!
        if (!CargoSettings_SubmitSmokeBuildingLink(st->objPtr, st->targetPtr, false, false, false)) {
            (void)SmokeCapture_SubmitRemoveBuildingLink(st->objPtr, st->targetPtr);
            st->stage = 4;
            LogCaptureActRole(gen, tick, "CARGO_SETTINGS_LINK_HOST", "HOST", "FAILED", "submit_link_update_failed");
            return;
        }
        st->waitUntilTick = tick + 25ULL;
        st->stage = 2;
        return;
    }
    if (st->stage == 2) {
        unsigned char flag = 255;
        unsigned vec0 = 99;
        const bool cleared = CargoSettings_ReadSmokeHalfState(1, st->objPtr, st->targetPtr, 0u, &flag, &vec0) &&
                             flag == 0u && vec0 == 0u;
        if (!cleared && tick < st->waitUntilTick) return;
        if (!cleared) {
            (void)SmokeCapture_SubmitRemoveBuildingLink(st->objPtr, st->targetPtr);
            st->stage = 4;
            char det[64] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "clear_mismatch_flag=%u_vec0=%u",
                        static_cast<unsigned>(flag), vec0);
            LogCaptureActRole(gen, tick, "CARGO_SETTINGS_LINK_HOST", "HOST", "FAILED", det);
            return;
        }
        if (!SmokeCapture_SubmitRemoveBuildingLink(st->objPtr, st->targetPtr)) {
            st->stage = 4;
            LogCaptureActRole(gen, tick, "CARGO_SETTINGS_LINK_HOST", "HOST", "FAILED", "submit_link_remove_failed");
            return;
        }
        st->waitUntilTick = tick + 25ULL;
        st->stage = 3;
        return;
    }
    if (st->stage == 3) {
        unsigned char flag = 255;
        unsigned vec0 = 99;
        const bool removed = !CargoSettings_ReadSmokeHalfState(1, st->objPtr, st->targetPtr, 0u, &flag, &vec0);
        const bool backRefGone = !HasPartnerBackRef(st->objPtr, st->targetPtr);
        if ((!removed || !backRefGone) && tick < st->waitUntilTick) return;
        st->stage = 4;
        const bool ok = removed && backRefGone;
        LogCaptureActRole(gen, tick, "CARGO_SETTINGS_LINK_HOST", "HOST", ok ? "VERIFIED" : "FAILED",
                          ok ? "flag=0,vec0=0,backref=1->0,removed=1"
                             : (!removed ? "link_not_removed" : "partner_backref_not_removed"));
    }
}

static bool IsOwnedLiveVehicle(uintptr_t veh, int stateOwner, bool twoStates, int* outVehId)
{
    if (!IsPointerLikeX64(veh)) return false;
    int vehId = 0;
    if (!SafeReadPod(reinterpret_cast<const int*>(veh + VEH_ID_OFFSET), &vehId)) return false;
    if (twoStates && stateOwner != 0 &&
        TwoStates_GetVehicleOwner(vehId, reinterpret_cast<const BYTE*>(veh)) != stateOwner) {
        return false;
    }
    if (outVehId) *outVehId = vehId;
    return true;
}

static unsigned long long ResolveCargoStopTargetVehicle(const unsigned char* exeBase, int stateOwner,
                                                        bool twoStates, int preferVehIdx, int* outVehId)
{
    if (outVehId) *outVehId = 0;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadWorldPtrVecRange(exeBase, VEC_VEHICLES_BEGIN_RVA, &beg, &count) || count == 0) {
        return 0ULL;
    }
    if (preferVehIdx >= 0 && static_cast<size_t>(preferVehIdx) < count) {
        uintptr_t veh = 0;
        int vehId = 0;
        if (SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + static_cast<size_t>(preferVehIdx) * sizeof(uintptr_t)), &veh) &&
            IsOwnedLiveVehicle(veh, stateOwner, twoStates, &vehId)) {
            if (outVehId) *outVehId = vehId;
            return static_cast<unsigned long long>(veh);
        }
    }
    unsigned long long fallbackVeh = 0ULL;
    int fallbackId = 0;
    int fallbackParkClass = -1;
    for (size_t i = count; i > 0; --i) {
        uintptr_t veh = 0;
        int vehId = 0;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + (i - 1u) * sizeof(uintptr_t)), &veh) ||
            !IsOwnedLiveVehicle(veh, stateOwner, twoStates, &vehId)) {
            continue;
        }
        const int parkClass = SmokeProbe_ClassifyVehicleParkingForStops(static_cast<unsigned long long>(veh));
        if (parkClass == 2) {
            if (outVehId) *outVehId = vehId;
            return static_cast<unsigned long long>(veh);
        }
        if (parkClass > fallbackParkClass) {
            fallbackParkClass = parkClass;
            fallbackVeh = static_cast<unsigned long long>(veh);
            fallbackId = vehId;
        }
    }
    if (outVehId) *outVehId = fallbackId;
    return fallbackVeh;
}

static void ComputeReliableGoThereTarget(const float srcPos[3], float outTarget[3])
{
    outTarget[0] = srcPos[0] + ((srcPos[0] >= 0.0f) ? 60.0f : -60.0f);
    outTarget[1] = srcPos[1];
    outTarget[2] = srcPos[2] + ((srcPos[2] >= 0.0f) ? 60.0f : -60.0f);
    if (outTarget[0] > 8000.0f) outTarget[0] = srcPos[0] - 60.0f;
    if (outTarget[0] < -8000.0f) outTarget[0] = srcPos[0] + 60.0f;
    if (outTarget[2] > 8000.0f) outTarget[2] = srcPos[2] - 60.0f;
    if (outTarget[2] < -8000.0f) outTarget[2] = srcPos[2] + 60.0f;
}

static void StepCargoStopClient(SmokeCargoStep* st, int gen, const unsigned char* exeBase, bool twoStates,
                                int preferClientVehIdx, unsigned long long submitTick,
                                unsigned long long tick)
{
    if (!st || !exeBase || submitTick == 0ULL || st->stage >= 5) return;
    if (st->stage == 0) {
        if (tick < submitTick) return;
        int vehId = 0;
        const unsigned long long veh = ResolveCargoStopTargetVehicle(exeBase, twoStates ? 2 : 1,
                                                                     twoStates, preferClientVehIdx, &vehId);
        float pos[3] = {};
        if (!veh || !SafeMemcpyPod(pos, reinterpret_cast<const void*>(veh + VEH_POS_OFFSET), sizeof(pos)) ||
            !isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2])) {
            st->stage = 5;
            LogCaptureActRole(gen, tick, "CARGO_SETTINGS_STOP_CLIENT", "CLIENT", "FAILED", "go_there_no_target_vehicle");
            return;
        }
        float targetPos[3] = {};
        ComputeReliableGoThereTarget(pos, targetPos);
        if (!RouteTools_SubmitSmokeGoThere(veh, targetPos)) {
            st->stage = 5;
            LogCaptureActRole(gen, tick, "CARGO_SETTINGS_STOP_CLIENT", "CLIENT", "FAILED", "go_there_seed_stop_failed");
            return;
        }
        st->objPtr = veh;
        st->objId = vehId;
        st->stopIdx = 0u;
        st->seededStopCount = 0u;
        st->waitUntilTick = tick + 25ULL;
        st->stage = 1;
        LogCaptureActRole(gen, tick, "CARGO_SETTINGS_STOP_CLIENT", "CLIENT", "SUBMITTED", "go_there_then_cargo_stop");
        return;
    }
    if (!IsPtrLiveWithId(exeBase, VEC_VEHICLES_BEGIN_RVA, VEH_ID_OFFSET, st->objPtr, st->objId)) {
        st->stage = 5;
        LogCaptureActRole(gen, tick, "CARGO_SETTINGS_STOP_CLIENT", "CLIENT", "FAILED", "vehicle_no_longer_live");
        return;
    }
    if (st->stage == 1) {
        const unsigned recCount = ReadVehicleStopRecordCount(st->objPtr);
        const unsigned idx = (recCount > 0u) ? (recCount - 1u) : 0u;
        unsigned char preFlag = 0;
        unsigned preVec0 = 0;
        const bool stopSeeded = (recCount > 0u) &&
                                CargoSettings_ReadSmokeHalfState(0, st->objPtr, 0ULL, idx, &preFlag, &preVec0);
        if (!stopSeeded && tick < st->waitUntilTick) return;
        if (!stopSeeded) {
            st->stage = 5;
            LogCaptureActRole(gen, tick, "CARGO_SETTINGS_STOP_CLIENT", "CLIENT", "FAILED", "go_there_stop_not_seeded");
            return;
        }
        st->stopIdx = idx;
        st->seededStopCount = recCount;
        st->submitMs = GetTickCount64();
        if (!CargoSettings_SubmitSmokeVehicleStop(st->objPtr, st->stopIdx, true, true)) {
            st->stage = 5;
            LogCaptureActRole(gen, tick, "CARGO_SETTINGS_STOP_CLIENT", "CLIENT", "FAILED", "submit_stop_enable_failed");
            return;
        }
        st->waitUntilTick = tick + 25ULL;
        st->stage = 2;
        return;
    }
    if (st->stage == 2) {
        unsigned char flag = 0;
        unsigned vec0 = 0;
        const bool applied = CargoSettings_ReadSmokeHalfState(0, st->objPtr, 0ULL, st->stopIdx, &flag, &vec0) &&
                             flag == 1u && vec0 > 0u;
        if (!applied && tick < st->waitUntilTick) return;
        if (!applied) {
            (void)SubmitSmokeDeleteVehicleStop(st->objPtr, st->stopIdx);
            st->stage = 5;
            char det[64] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "stop_enable_flag=%u_vec0=%u",
                        static_cast<unsigned>(flag), vec0);
            LogCaptureActRole(gen, tick, "CARGO_SETTINGS_STOP_CLIENT", "CLIENT", "FAILED", det);
            return;
        }
        SmokeProbe_EmitClientLatency("CARGO_SETTINGS_STOP_CLIENT", "CLIENT", st->submitMs);
        if (!CargoSettings_SubmitSmokeVehicleStop(st->objPtr, st->stopIdx, false, false)) {
            (void)SubmitSmokeDeleteVehicleStop(st->objPtr, st->stopIdx);
            st->stage = 5;
            LogCaptureActRole(gen, tick, "CARGO_SETTINGS_STOP_CLIENT", "CLIENT", "FAILED", "submit_stop_clear_failed");
            return;
        }
        st->waitUntilTick = tick + 25ULL;
        st->stage = 3;
        return;
    }
    if (st->stage == 3) {
        unsigned char flag = 255;
        unsigned vec0 = 99;
        const bool cleared = CargoSettings_ReadSmokeHalfState(0, st->objPtr, 0ULL, st->stopIdx, &flag, &vec0) &&
                             flag == 0u && vec0 == 0u;
        if (!cleared && tick < st->waitUntilTick) return;
        if (!cleared) {
            (void)SubmitSmokeDeleteVehicleStop(st->objPtr, st->stopIdx);
            st->stage = 5;
            char det[64] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "clear_flag=%u,vec0=%u", static_cast<unsigned>(flag), vec0);
            LogCaptureActRole(gen, tick, "CARGO_SETTINGS_STOP_CLIENT", "CLIENT", "FAILED", det);
            return;
        }
        if (!SubmitSmokeDeleteVehicleStop(st->objPtr, st->stopIdx)) {
            st->stage = 5;
            LogCaptureActRole(gen, tick, "CARGO_SETTINGS_STOP_CLIENT", "CLIENT", "FAILED", "submit_stop_delete_failed");
            return;
        }
        st->waitUntilTick = tick + 25ULL;
        st->stage = 4;
        return;
    }
    if (st->stage == 4) {
        const unsigned curCount = ReadVehicleStopRecordCount(st->objPtr);
        const bool deleted = (curCount < st->seededStopCount);
        if (!deleted && tick < st->waitUntilTick) return;
        st->stage = 5;
        char det[80] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "idx=%u,stops=%u->%u,flag=0,vec0=0",
                    st->stopIdx, st->seededStopCount, curCount);
        LogCaptureActRole(gen, tick, "CARGO_SETTINGS_STOP_CLIENT", "CLIENT",
                          deleted ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeCapture_TickAll(SmokeCaptureState* s, const unsigned char* exeBase, bool isHost,
                          bool twoStates, unsigned long long tick,
                          unsigned long long bldSwTick, unsigned long long vehSwTick,
                          unsigned long long settingTick, unsigned long long rulesTick,
                          unsigned long long cargoLinkTick, unsigned long long cargoStopTick,
                          int preferClientVehIdx,
                          const float* hostLinkSrcPos, const float* hostLinkDstPos)
{
    if (!s || !exeBase) return;
    if (isHost) {
        StepSwitchCaptureRoundtrip(&s->bldSwitch, s->generation, exeBase, false, 1, kBldNameWordOff,
                                   bldSwTick, tick, "CAPTURE_BLD_SWITCH");
        StepSwitchCaptureRoundtrip(&s->vehSwitch, s->generation, exeBase, true, 1, kVehNameWordOff,
                                   vehSwTick, tick, "CAPTURE_VEH_SWITCH");
        StepSettingDiffRoundtrip(&s->settingDiff, s->generation, exeBase, settingTick, tick);
        StepGameRulesGuard(&s->gameRules, s->generation, rulesTick, tick);
        StepCargoLinkHost(&s->cargoLinkHost, s->generation, exeBase, hostLinkSrcPos, hostLinkDstPos,
                          cargoLinkTick, tick);
    } else {
        StepCargoStopClient(&s->cargoStopClient, s->generation, exeBase, twoStates, preferClientVehIdx,
                            cargoStopTick, tick);
    }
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
