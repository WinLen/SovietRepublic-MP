// SPDX-License-Identifier: GPL-3.0-only
// Co-op Steam Achievements eligibility ($ProgressIdent) & Mode=0 / Mode=1 (Two States) evaluation.
#pragma once

#include "tesmio_plugin.h"
#include <stddef.h>
#include <stdint.h>

enum SovietAchievementId : int {
    ACH_ID_NOVICE_PLANNED_ECONOMY    = 0,
    ACH_ID_DISCIPLE_PLANNED_ECONOMY  = 1,
    ACH_ID_REPUBLIC_FOUNDER          = 2,
    ACH_ID_REVOLUTIONARY_OF_REPUBLIC = 3,
    ACH_ID_MASTER_OF_RESEARCH        = 4,
    ACH_ID_TRABI_MAKER               = 5,
    ACH_ID_SOVIET_SOCIETY            = 6,
    ACH_ID_SOVIET_PARADISE           = 7,
    ACH_ID_CABLEWAY_LOVER            = 8,
    ACH_ID_NATURE_LOVER              = 9,
    ACH_ID_WASTE_INCINERATOR         = 10,
    ACH_ID_WRONG_COMMUNIST           = 11,
    ACH_ID_RIGHT_COMMUNIST           = 12,
    ACH_ID_VERY_IMPORTANT_SOVIETS    = 13,
    ACH_ID_SOVIET_AIRWAYS            = 14,
    ACH_ID_NUCLEAR_MANUFACTURER      = 15,
    ACH_ID_SOVIET_REPUBLIC_EXPERT    = 16,
    ACH_ID_SPACE_LAIKA               = 17,
    ACH_ID_SPACE_SPY                 = 18,
    ACH_ID_SPACE_MIR                 = 19,
    ACH_ID_TOTAL_COUNT               = 20,
};

struct AchievementEligibilityProbe {
    bool     hasAchCtrl;          // [world + 0xD450] is canonical aligned pointer
    bool     statsValid;          // [achCtrl + 0x78] != 0
    bool     progressIdentSet;    // world[0xD458] != '\0'
    bool     freeLandscapeMode;   // world[0x10C0] != 0
    bool     newGameTutorialFlag; // world[0xD498] != 0
    bool     cheatsUsed;          // world[0xD499] != 0
    bool     settingsChanged;     // world[0xD49A] != 0
    bool     canUnlockGeneral;    // hasAchCtrl && progressIdentSet && !freeLandscapeMode
    uint32_t unlockedMask;        // 20-bit mask of [achCtrl + 0x60][i].achieved (bits 0..19)
    char     progressIdent[64];   // null-terminated copy of world + 0xD458
};

struct StatsIniProgressIdentInfo {
    bool    present;
    uint8_t cheatsUsed;
    uint8_t settingsChanged;
    char    decodedSteamId[64];
};

typedef void (__fastcall* AchCtrlCheckOrTriggerFn)(BYTE* achCtrl, int achId);

void Achievements_Bind(const TsmHost* host);
bool Achievements_Install();
bool Achievements_IsInstalled();

// Lifecycle hooks called by TwoStates persistence & UI-frame boundary:
void Achievements_ResetSessionMeta();
void Achievements_SetCoopMetaHint(bool haveEligibleKey, bool eligible,
                                  int32_t trabiSold1, int32_t trabiSold2);
void Achievements_GetCoopMetaForSave(const BYTE* world, bool* outEligible,
                                     int32_t* outTrabiSold1, int32_t* outTrabiSold2);
bool Achievements_ApplyWorldLoadEligibility(BYTE* world, const StatsIniProgressIdentInfo* statsIdent,
                                            bool haveMetaEligible, bool metaEligible,
                                            bool isCoopContext,
                                            AchCtrlCheckOrTriggerFn origOverride = nullptr);
bool Achievements_OnWorldLoaded(BYTE* world, const char* fullSaveDir, bool isCoopContext);
void Achievements_TickUiPhase(BYTE* world, bool uiEconSwapped);

// Mode=1 Trabant factory-built border sale isolation helpers:
bool    Achievements_IsTrabantScriptName(const char* scriptName);
int32_t Achievements_GetStateTrabiSold(int stateOwner);
void    Achievements_SetStateTrabiSold(int stateOwner, int32_t soldCount);
void    Achievements_RecordStateTrabiSoldDelta(int stateOwner, int32_t delta);

class AchievementsVehicleSaleScope {
public:
    AchievementsVehicleSaleScope(BYTE* world, const BYTE* vehicle, int econOwner);
    ~AchievementsVehicleSaleScope();

    AchievementsVehicleSaleScope(const AchievementsVehicleSaleScope&) = delete;
    AchievementsVehicleSaleScope& operator=(const AchievementsVehicleSaleScope&) = delete;
    AchievementsVehicleSaleScope(AchievementsVehicleSaleScope&&) = delete;
    AchievementsVehicleSaleScope& operator=(AchievementsVehicleSaleScope&&) = delete;

private:
    BYTE*   m_world = nullptr;
    BYTE*   m_soldVt = nullptr;
    BYTE*   m_trabiVts[8] = {};
    int32_t m_origSold[8] = {};
    int     m_trabiCount = 0;
    int     m_owner = 0;
    int     m_prevMountedSpaceState = 0;
    int32_t m_mountedBaseSold = 0;
    bool    m_active = false;
};

// Pure & Read-Only Probe / Unit-Test Entrypoints:
bool Achievements_ParseStatsIniProgressIdent(const char* statsIniText, size_t textLen,
                                             StatsIniProgressIdentInfo* outInfo);
bool Achievements_EncodeProgressIdentToken(const char* decimalSteamId, bool cheatsUsed,
                                           bool settingsChanged, char* outToken, size_t outCap);
bool Achievements_ReadEligibilityProbe(const BYTE* world, AchievementEligibilityProbe* outProbe);
bool Achievements_ShouldAllowSimTrigger(int coopMode, bool twoStatesActive, int localState,
                                        int achId, int econOwner, bool inEconHook,
                                        int spaceActiveOwner, int orbitOwner,
                                        bool fromOrbitStepCallSite, bool* outDeferToUiPhase);

// Mock / Test harness seams:
void     Achievements_ResetForTest();
void     Achievements_SetLocalSteamIdOverrideForTest(bool active, uint64_t steamId);
void     Achievements_InvokeCheckOrTriggerForTest(BYTE* world, BYTE* achCtrl, int achId,
                                                  int callerOrbitIdx, bool fromOrbitStepCallSite,
                                                  AchCtrlCheckOrTriggerFn mockOrigFn);
void     Achievements_ForceRunUiPhaseEvalForTest(BYTE* world, bool uiEconSwapped,
                                                 AchCtrlCheckOrTriggerFn mockOrigFn);
uint32_t Achievements_GetPendingUiEvalMaskForTest();
