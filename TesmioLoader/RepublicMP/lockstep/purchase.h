// SPDX-License-Identifier: GPL-3.0-only
// Lockstep: vehicle purchases as commands (by SoylentGreed).
//
// The purchase window's routine 84d720 (window kinds 1, 2, 5, 6, 7, 0xb; drawn and
// clicked from the interface on the render thread) buys only after its Buy
// press, read at 852b02 from C3D_INPUT::GetMouseLeftPress. In a lockstep
// session that press reads "not pressed" on the clicking PC; what the window
// had at the press (world r14, window [rsp+0x68]/rsi, type [rsp+0x70]/r12,
// another button bl, prices xmm9 rubles / xmm10 dollars, availability xmm8,
// container row [rsp+0x7c], root parent +0x6c8, used market world +0x78)
// becomes a purchase command, and at the boundary every PC replays the Buy
// branch with the game's own routines (3e3f40 depot slot, 3e4a00 vehicle,
// 3fd5d0 coupling, 33f0 slot list, 2ab810 slot done, the licence and factory
// steps, the used-vehicle market). Sounds, messages and closing the window
// stay with the clicking PC.
#pragma once

#include "tesmio_plugin.h"

#define PURCHASE_MAX_TRAILERS 16

#pragma pack(push, 1)
struct PurchaseBuildingRef {
    int place; // -1: none
    int id;
};

struct PurchaseMsg {
    unsigned kind;        // window kind 1/2 (rubles/dollars), 5/6 licence, 7 blueprint, 0xB auto-replace
    unsigned typeIndex;   // in world +12840
    unsigned typeCheck;   // FNV of the type's name
    unsigned char refill; // realistic: the window asked for its customs houses again
    unsigned char used;   // 1 = from the used-vehicle market, 2 = clear auto-replace rule (kind == 0xB)
    unsigned char pad[2];
    PurchaseBuildingRef depot;    // depot or factory
    PurchaseBuildingRef customsRub, customsUsd;
    double rubles, dollars;
    float avail;
    int variant;
    int resIndex;         // category 9 resource index in world +c2b0 (or -1, or target vehicle index for 0xB)
    unsigned trailers;
    int trailerVariant[PURCHASE_MAX_TRAILERS];
    double usedAge, usedAge2;
    char scriptName[64];
    unsigned targetTypeCheck;   // FNV of kind == 0xB target vehicle type name (mixed-DLC safe)
    char targetScriptName[64];  // canonical scriptName of kind == 0xB target vehicle type
};
#pragma pack(pop)
static_assert(sizeof(PurchaseMsg) == 284u, "PurchaseMsg wire layout size mismatch");

void Purchase_Bind(const TsmHost* host);
void Purchase_ResetDiagStats();

// The relay at 810943 (sim_patches): the press read with the caller's context
// one frame up. True: the game reads the press as it is.
bool Purchase_OnPress(bool pressed, const CONTEXT* caller);

// The command (lockstep/commands): every PC buys.
bool Purchase_ApplyCommand(const void* data, size_t size);

// Submits a lockstep clear-auto-replace command (kind == 0xB, used == 2) for targetType.
bool Purchase_SubmitAutoReplaceClear(BYTE* targetType);

// Test helper: invokes ReplayAutoReplace directly (bypasses RoutinesOk() table cache in unit tests).
bool Purchase_ApplyAutoReplaceForTest(const PurchaseMsg& m);

// Test helper: runs Capture() against a mock caller CONTEXT and stack frame (returns 0=PASS, 1=TAKE, 2=REFUSE).
int Purchase_CaptureForTest(const CONTEXT* caller, PurchaseMsg* outMsg, const char** outWhy, BYTE** outType);

// Canonical scriptName resolution: scans WORLD_VEHICLE_TYPES_OFFSET (+0x12840)
// and returns pointer to the VehicleType whose scriptName (+0x200) matches `scriptName`.
// Handles paths with or without "media_soviet/" prefix and case insensitivity.
BYTE* Purchase_FindVehicleTypeByScriptName(BYTE* world, const char* scriptName);

// Normalizes path separators to '/', converts ASCII to lowercase, and strips leading "media_soviet/".
void NormalizeVehicleScriptName(const char* src, char* out, size_t outSize);

// Authoritative co-op vehicle DLC check: validates +0x200 (with shadow_/shadow_g_/MIRRORZ_ prefix
// stripping), +0x000 folder path, +0x9CF4 engine DLC index (1..5), coupled trailers (+0x7C58),
// and rocket stage parts (+0x9F60) against the session's negotiated common DLC bitmask.
bool Purchase_CheckVehicleDlcAllowed(const void* vehicleTypePtr);

// Authoritative co-op vehicle Workshop mod check: validates DLC first, then lead +0x200,
// lead +0x000 (VEH_TYPE_PATH_OFFSET), coupled trailers (+0x7C58), and rocket stage parts (+0x9F60)
// against the session's active Workshop mod whitelist.
bool Purchase_CheckVehicleModAllowed(const void* vehicleTypePtr);

// Pure sound-key selection matching SOVIET64.exe v1.2.0.9 (0x852EE5..0x85302E).
const char* Purchase_SelectSoundKey(unsigned kind, unsigned cat, bool isElectricRail,
                                    bool isPropPlane, bool isTramTagged);

// Pure currency selector matching SOVIET64.exe purchase window kinds (kind 1 = USD, kind 2 = RUB).
const char* Purchase_FormatWindowCurrency(unsigned kind, double rubles, double dollars, double* outAmount);

// Decodes a 48-byte vehicle+joint bbox.bin (or repairs a 49-byte CRLF-corrupted bbox.bin such as
// vanilla vehicles/covered_mck/bbox.bin by stripping the spurious 0x0D before 0x0A in memory)
// into exact joint dimensions (+0x7AB0 jointLength, +0x7AB4 jointFrontZ, +0x7AB8 jointBackZ).
bool Purchase_TryRepairJointBboxBuffer(const BYTE* rawBytes, size_t rawSize, float jointOffsetZ,
                                       float* outLength, float* outFrontZ, float* outBackZ);

// Idempotent boundary sanitizer for VEHICLE_TYPE joint bounding boxes (+0x7AB0..+0x7AB8):
// repairs any type with jointMeshPath[0] != '\0' (+0x6B78) whose jointLength (+0x7AB0) is
// <= 0.0f, non-finite, or > 200.0f from <typePath>/bbox.bin (with 49-byte CRLF recovery)
// or live LoadTypeFn (0x409EB0) + GetEntireMeshBoudingBox (0x8B18C8).
int Purchase_SanitizeVehicleTypeJointBboxes(BYTE* exeBase);
int Purchase_SanitizeVehicleTypeJointBboxesForDir(BYTE* exeBase, const char* gameDirOverride);

// Test helpers: invoke PlayPurchaseSoundSafe / Replay directly in unit tests.
void Purchase_PlaySoundForTest(BYTE* world, unsigned kind, BYTE* type);
bool Purchase_ReplayForTest(const PurchaseMsg& m);

// Smoke testbed helper: finds an eligible completed depot (preferring near preferredPos)
// + road vehicle type for stateOwner and submits a lockstep vehicle purchase command.
bool Purchase_SubmitSmokeVehicleForOwner(int stateOwner, unsigned* outTypeIdx, char* outScript,
                                         size_t outScriptCap, double* outPriceRub,
                                         char* outDiag = nullptr, size_t outDiagCap = 0,
                                         const float* preferredPos = nullptr);

// Smoke testbed helper: submits a lockstep auto-replace rule set (clear=false) or clear (clear=true).
bool Purchase_SubmitSmokeAutoReplace(int stateOwner, bool clear, unsigned* outTypeIdx,
                                     char* outScript, size_t outScriptCap);

