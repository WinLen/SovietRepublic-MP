// SPDX-License-Identifier: GPL-3.0-only
// Co-op Steam Achievements eligibility ($ProgressIdent) & Mode=0 / Mode=1 (Two States) evaluation.
#include "achievements.h"
#include "two_states/two_states_internal.h"
#include <intrin.h>
#pragma intrinsic(_ReturnAddress)

static constexpr char kPlainAlphabet[63] =
    "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
static constexpr char kCipherAlphabet[63] =
    "zyxwvutsrqponmlkjihgfedcba4321098765ZYXWVUTSRQPONMLKJIHGFEDCBA";

// Verified 16-byte prologue of SOVIET64.exe v1.2.0.9 0x053860 (PE 0x6B05A574).
static const BYTE kAchCtrlCheckOrTriggerExpect[16] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60
};

static constexpr ULONGLONG kUiPhasePollIntervalMs = 1000ULL;

static AchCtrlCheckOrTriggerFn o_achCtrlCheckOrTrigger = nullptr;
static void*                   g_achRelayStub = nullptr;
static bool                    g_achInstalled = false;

static bool                    g_haveCoopMetaEligible = false;
static bool                    g_coopMetaEligible = false;
static int32_t                 g_stateTrabiSold[2] = { 0, 0 };

static std::atomic<uint32_t>   g_pendingUiEvalMask{ 0u };
static ULONGLONG               g_lastUiPhasePollMs = 0;
static thread_local bool       t_inUiPhaseEval = false;

static bool                    g_testSteamIdOverrideActive = false;
static uint64_t                g_testSteamIdOverride = 0;

void Achievements_Bind(const TsmHost* host)
{
    if (host) TsmBind(host);
}

bool Achievements_IsInstalled()
{
    return g_achInstalled;
}

// ---------------------------------------------------------------------------
// $ProgressIdent Substitution Cipher & stats.ini Parser (0x31D717 / 0x31FBBD)
// ---------------------------------------------------------------------------

static int FindAlphabetChar(const char table[63], char ch)
{
    for (int i = 0; i < 62; ++i) {
        if (table[i] == ch) return i;
    }
    return -1;
}

bool Achievements_EncodeProgressIdentToken(const char* decimalSteamId, bool cheatsUsed,
                                           bool settingsChanged, char* outToken, size_t outCap)
{
    if (outToken && outCap > 0) outToken[0] = '\0';
    if (!decimalSteamId || !decimalSteamId[0] || !outToken || outCap < 3) return false;

    const size_t len = strnlen(decimalSteamId, WORLD_PROGRESS_IDENT_BYTES);
    if (len == 0 || len + 2 > WORLD_PROGRESS_IDENT_BYTES || len + 2 > outCap) return false;

    for (size_t i = 0; i < len; ++i) {
        const int idx = FindAlphabetChar(kPlainAlphabet, decimalSteamId[i]);
        outToken[i] = (idx >= 0) ? kCipherAlphabet[idx] : decimalSteamId[i];
    }
    char suffix = 'a';
    if (cheatsUsed && settingsChanged) suffix = 'd';
    else if (cheatsUsed) suffix = 'c';
    else if (settingsChanged) suffix = 'b';

    outToken[len] = suffix;
    outToken[len + 1] = '\0';
    return true;
}

static bool DecodeProgressIdentToken(const char* token, size_t tokLen, StatsIniProgressIdentInfo* outInfo)
{
    if (!token || tokLen < 2 || tokLen >= WORLD_PROGRESS_IDENT_BYTES || !outInfo) return false;
    const char suffix = token[tokLen - 1];
    if (suffix < 'a' || suffix > 'd') return false;

    outInfo->settingsChanged = (suffix == 'b' || suffix == 'd') ? 1u : 0u;
    outInfo->cheatsUsed      = (suffix == 'c' || suffix == 'd') ? 1u : 0u;

    const size_t bodyLen = tokLen - 1;
    for (size_t i = 0; i < bodyLen; ++i) {
        const int idx = FindAlphabetChar(kCipherAlphabet, token[i]);
        const char plain = (idx >= 0) ? kPlainAlphabet[idx] : token[i];
        outInfo->decodedSteamId[i] = plain;
    }
    outInfo->decodedSteamId[bodyLen] = '\0';
    outInfo->present = (outInfo->decodedSteamId[0] != '\0');
    return outInfo->present;
}

bool Achievements_ParseStatsIniProgressIdent(const char* statsIniText, size_t textLen,
                                             StatsIniProgressIdentInfo* outInfo)
{
    if (!outInfo) return false;
    memset(outInfo, 0, sizeof(*outInfo));
    if (!statsIniText || textLen == 0) return false;

    static constexpr char kTag[] = "$ProgressIdent";
    static constexpr size_t kTagLen = sizeof(kTag) - 1;

    size_t pos = 0;
    while (pos < textLen) {
        size_t lineEnd = pos;
        while (lineEnd < textLen && statsIniText[lineEnd] != '\n' && statsIniText[lineEnd] != '\r') {
            ++lineEnd;
        }
        size_t cur = pos;
        while (cur < lineEnd && (statsIniText[cur] == ' ' || statsIniText[cur] == '\t')) {
            ++cur;
        }
        if (lineEnd - cur > kTagLen &&
            memcmp(statsIniText + cur, kTag, kTagLen) == 0 &&
            (statsIniText[cur + kTagLen] == ' ' || statsIniText[cur + kTagLen] == '\t')) {
            cur += kTagLen;
            while (cur < lineEnd && (statsIniText[cur] == ' ' || statsIniText[cur] == '\t')) {
                ++cur;
            }
            size_t tokEnd = cur;
            while (tokEnd < lineEnd && statsIniText[tokEnd] > ' ') {
                ++tokEnd;
            }
            if (DecodeProgressIdentToken(statsIniText + cur, tokEnd - cur, outInfo)) {
                return true;
            }
        }
        pos = lineEnd + 1;
    }
    return false;
}

static bool ReadStatsIniProgressIdentFromDir(const char* fullSaveDir, StatsIniProgressIdentInfo* outInfo)
{
    if (!outInfo) return false;
    memset(outInfo, 0, sizeof(*outInfo));
    if (!fullSaveDir || !fullSaveDir[0]) return false;

    char path[MAX_PATH] = {};
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\stats.ini", fullSaveDir);

    FILE* fp = nullptr;
    if (fopen_s(&fp, path, "rb") != 0 || !fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    const long sz = ftell(fp);
    if (sz <= 0 || sz > 16 * 1024 * 1024 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return false;
    }
    std::string buf(static_cast<size_t>(sz), '\0');
    const size_t rd = fread(&buf[0], 1, static_cast<size_t>(sz), fp);
    fclose(fp);
    if (rd == 0) return false;
    return Achievements_ParseStatsIniProgressIdent(buf.data(), rd, outInfo);
}

// ---------------------------------------------------------------------------
// Local SteamID & AchievementControl Boundary Readers
// ---------------------------------------------------------------------------

typedef uint64_t (__fastcall* SteamApiGetSteamIdFn)(void* steamUser);
typedef uint64_t* (__fastcall* VtblGetSteamIdFn)(void* steamUser, uint64_t* outSteamId);

static bool ReadLocalSteamIdFromVtableSeh(void* steamUser, uint64_t* outSteamId)
{
    if (!IsCanonicalAlignedPtrX64(steamUser) || !outSteamId) return false;
    bool ok = false;
    uint64_t id = 0;
    DiagLog_BeginSafeSeh();
    __try {
        void* const* vtbl = *reinterpret_cast<void* const* const*>(steamUser);
        if (IsCanonicalAlignedPtrX64(vtbl)) {
            VtblGetSteamIdFn fn = reinterpret_cast<VtblGetSteamIdFn>(vtbl[2]); // +0x10 ISteamUser::GetSteamID
            if (fn && IsPointerLikeX64(reinterpret_cast<uintptr_t>(fn))) {
                uint64_t tmp = 0;
                const uint64_t* retPtr = fn(steamUser, &tmp);
                id = retPtr ? *retPtr : tmp;
                ok = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (ok) *outSteamId = id;
    return ok;
}

static bool ReadLocalSteamIdSafe(const BYTE* world, uint64_t* outSteamId)
{
    if (!outSteamId) return false;
    *outSteamId = 0;
    if (g_testSteamIdOverrideActive) {
        *outSteamId = g_testSteamIdOverride;
        return true;
    }
    if (!world) return false;

    BYTE* achCtrl = nullptr;
    if (!SafeReadPod(reinterpret_cast<BYTE* const*>(world + WORLD_ACHIEVEMENT_CTRL_PTR_OFF), &achCtrl) ||
        !IsCanonicalAlignedPtrX64(achCtrl)) {
        return false;
    }
    void* steamUser = nullptr;
    if (!SafeReadPod(reinterpret_cast<void* const*>(achCtrl + ACH_CTRL_STEAM_USER_PTR_OFF), &steamUser) ||
        !IsCanonicalAlignedPtrX64(steamUser)) {
        return false;
    }

    HMODULE hSteam = GetModuleHandleA("steam_api64.dll");
    if (hSteam) {
        auto flatFn = reinterpret_cast<SteamApiGetSteamIdFn>(
            GetProcAddress(hSteam, "SteamAPI_ISteamUser_GetSteamID"));
        if (flatFn) {
            bool flatOk = false;
            uint64_t id = 0;
            DiagLog_BeginSafeSeh();
            __try {
                id = flatFn(steamUser);
                flatOk = true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                flatOk = false;
            }
            DiagLog_EndSafeSeh();
            if (flatOk) {
                *outSteamId = id;
                return true;
            }
        }
    }
    return ReadLocalSteamIdFromVtableSeh(steamUser, outSteamId);
}

static uint32_t ReadUnlockedMaskSafe(const BYTE* achCtrl)
{
    if (!IsCanonicalAlignedPtrX64(achCtrl)) return 0u;
    uintptr_t vecPtrs[2] = {};
    if (!SafeMemcpyPod(vecPtrs, achCtrl + ACH_CTRL_ENTRIES_BEGIN_OFF, sizeof(vecPtrs))) return 0u;
    const uintptr_t b = vecPtrs[0];
    const uintptr_t e = vecPtrs[1];
    if (!IsPointerLikeX64(b) || e <= b) return 0u;
    const uintptr_t span = e - b;
    if ((span % ACH_ENTRY_STRIDE) != 0u) return 0u;
    size_t count = static_cast<size_t>(span / ACH_ENTRY_STRIDE);
    if (count > ACH_TOTAL_COUNT) count = ACH_TOTAL_COUNT;

    uint32_t mask = 0u;
    const BYTE* entries = reinterpret_cast<const BYTE*>(b);
    for (size_t i = 0; i < count; ++i) {
        uint8_t achieved = 0;
        if (SafeReadPod(entries + i * ACH_ENTRY_STRIDE, &achieved) && achieved != 0) {
            mask |= (1u << static_cast<unsigned>(i));
        }
    }
    return mask;
}

bool Achievements_ReadEligibilityProbe(const BYTE* world, AchievementEligibilityProbe* outProbe)
{
    if (!outProbe) return false;
    memset(outProbe, 0, sizeof(*outProbe));
    if (!world && g_exeBase) world = g_exeBase + WORLD_RVA;
    if (!world) return false;

    uint8_t freeLand = 0, newGame = 0, cheats = 0, settings = 0;
    if (!SafeReadPod(world + WORLD_FREE_LANDSCAPE_OFFSET, &freeLand) ||
        !SafeReadPod(world + WORLD_PROGRESS_IDENT_NEWGAME_OFF, &newGame) ||
        !SafeReadPod(world + WORLD_CHEATS_USED_OFFSET, &cheats) ||
        !SafeReadPod(world + WORLD_SETTINGS_CHANGED_OFFSET, &settings) ||
        !SafeMemcpyPod(outProbe->progressIdent, world + WORLD_PROGRESS_IDENT_OFFSET, WORLD_PROGRESS_IDENT_BYTES)) {
        memset(outProbe, 0, sizeof(*outProbe));
        return false;
    }
    outProbe->progressIdent[WORLD_PROGRESS_IDENT_BYTES - 1] = '\0';
    outProbe->progressIdentSet    = (outProbe->progressIdent[0] != '\0');
    outProbe->freeLandscapeMode   = (freeLand != 0);
    outProbe->newGameTutorialFlag = (newGame != 0);
    outProbe->cheatsUsed          = (cheats != 0);
    outProbe->settingsChanged     = (settings != 0);

    BYTE* achCtrl = nullptr;
    if (SafeReadPod(reinterpret_cast<BYTE* const*>(world + WORLD_ACHIEVEMENT_CTRL_PTR_OFF), &achCtrl) &&
        IsCanonicalAlignedPtrX64(achCtrl)) {
        outProbe->hasAchCtrl = true;
        uint8_t valid = 0;
        if (SafeReadPod(achCtrl + ACH_CTRL_STATS_VALID_OFFSET, &valid)) {
            outProbe->statsValid = (valid != 0);
        }
        outProbe->unlockedMask = ReadUnlockedMaskSafe(achCtrl);
    }

    outProbe->canUnlockGeneral =
        outProbe->hasAchCtrl && outProbe->progressIdentSet && !outProbe->freeLandscapeMode;
    return true;
}

// ---------------------------------------------------------------------------
// Co-op Session Meta & Post-Load $ProgressIdent Restoration
// ---------------------------------------------------------------------------

void Achievements_ResetSessionMeta()
{
    g_haveCoopMetaEligible = false;
    g_coopMetaEligible = false;
    g_stateTrabiSold[0] = 0;
    g_stateTrabiSold[1] = 0;
    g_pendingUiEvalMask.store(0u, std::memory_order_relaxed);
    g_lastUiPhasePollMs = 0;
}

void Achievements_SetCoopMetaHint(bool haveEligibleKey, bool eligible,
                                  int32_t trabiSold1, int32_t trabiSold2)
{
    g_haveCoopMetaEligible = haveEligibleKey;
    g_coopMetaEligible = eligible;
    g_stateTrabiSold[0] = (trabiSold1 > 0) ? trabiSold1 : 0;
    g_stateTrabiSold[1] = (trabiSold2 > 0) ? trabiSold2 : 0;
}

void Achievements_GetCoopMetaForSave(const BYTE* world, bool* outEligible,
                                     int32_t* outTrabiSold1, int32_t* outTrabiSold2)
{
    if (!world && g_exeBase) world = g_exeBase + WORLD_RVA;
    bool eligible = false;
    if (world) {
        uint8_t firstCh = 0, freeLand = 0;
        if (SafeReadPod(world + WORLD_PROGRESS_IDENT_OFFSET, &firstCh) &&
            SafeReadPod(world + WORLD_FREE_LANDSCAPE_OFFSET, &freeLand)) {
            eligible = (firstCh != 0 && freeLand == 0);
        }
    }
    if (outEligible) *outEligible = eligible;
    if (outTrabiSold1) *outTrabiSold1 = g_stateTrabiSold[0];
    if (outTrabiSold2) *outTrabiSold2 = g_stateTrabiSold[1];
}

static void TriggerAchievementCallGuarded(AchCtrlCheckOrTriggerFn fn, BYTE* achCtrl, int achId)
{
    if (!fn || !IsCanonicalAlignedPtrX64(achCtrl)) return;
    DiagLog_BeginSafeSeh();
    __try {
        fn(achCtrl, achId);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

bool Achievements_ApplyWorldLoadEligibility(BYTE* world, const StatsIniProgressIdentInfo* statsIdent,
                                            bool haveMetaEligible, bool metaEligible,
                                            bool isCoopContext,
                                            AchCtrlCheckOrTriggerFn origOverride)
{
    g_pendingUiEvalMask.store(0u, std::memory_order_relaxed);
    g_lastUiPhasePollMs = 0;

    if (!world || !isCoopContext) return false;

    // Note: LoadWorld (0x2A19A8) sets world[0xD498] = 1 on every loaded save; AchCtrl_CheckOrTrigger
    // (0x053860) checks only world[0x10C0] == 0 and world[0xD458] != 0. Tutorial templates have
    // world[0xD458] == 0 (0x458405), no $ProgressIdent in stats.ini, and metaEligible == false.
    uint8_t freeLand = 0, curFirst = 0;
    if (!SafeReadPod(world + WORLD_FREE_LANDSCAPE_OFFSET, &freeLand) ||
        !SafeReadPod(world + WORLD_PROGRESS_IDENT_OFFSET, &curFirst)) {
        return false;
    }
    if (freeLand != 0) return false;

    const bool hasStatsIdent = (statsIdent && statsIdent->present);
    const bool eligibleByCoopMeta = (haveMetaEligible && metaEligible);
    if (curFirst == 0 && !hasStatsIdent && !eligibleByCoopMeta) {
        return false;
    }

    // Monotonically preserve cheat/settings flags decoded from stats.ini (never launder genuine cheats).
    if (hasStatsIdent) {
        uint8_t curCheats = 0, curSettings = 0;
        SafeReadPod(world + WORLD_CHEATS_USED_OFFSET, &curCheats);
        SafeReadPod(world + WORLD_SETTINGS_CHANGED_OFFSET, &curSettings);
        if (statsIdent->cheatsUsed && !curCheats) {
            uint8_t one = 1u;
            SafeWritePod(world + WORLD_CHEATS_USED_OFFSET, one);
        }
        if (statsIdent->settingsChanged && !curSettings) {
            uint8_t one = 1u;
            SafeWritePod(world + WORLD_SETTINGS_CHANGED_OFFSET, one);
        }
    }

    bool restoredIdent = false;
    if (curFirst == 0) {
        uint64_t localSteamId = 0;
        if (!ReadLocalSteamIdSafe(world, &localSteamId)) {
            return false;
        }
        char identBuf[WORLD_PROGRESS_IDENT_BYTES] = {};
        _snprintf_s(identBuf, sizeof(identBuf), _TRUNCATE, "%llu",
                    static_cast<unsigned long long>(localSteamId));
        if (!identBuf[0] || !SafeMemcpyPod(world + WORLD_PROGRESS_IDENT_OFFSET, identBuf, sizeof(identBuf))) {
            return false;
        }
        restoredIdent = true;
    }

    uint8_t verifyFirst = 0;
    if (!SafeReadPod(world + WORLD_PROGRESS_IDENT_OFFSET, &verifyFirst) || verifyFirst == 0) {
        return false;
    }

    // Ensure #0 (NoviceOfPlanedEconomy) unlocks on Client join just like native StartGame (0x45842A).
    BYTE* achCtrl = nullptr;
    AchCtrlCheckOrTriggerFn fn = origOverride ? origOverride : o_achCtrlCheckOrTrigger;
    if (fn && SafeReadPod(reinterpret_cast<BYTE* const*>(world + WORLD_ACHIEVEMENT_CTRL_PTR_OFF), &achCtrl) &&
        IsCanonicalAlignedPtrX64(achCtrl)) {
        const bool prevEval = t_inUiPhaseEval;
        t_inUiPhaseEval = true;
        TriggerAchievementCallGuarded(fn, achCtrl, ACH_ID_NOVICE_PLANNED_ECONOMY);
        t_inUiPhaseEval = prevEval;
    }

    if (restoredIdent) {
        uint8_t ch = 0, st = 0;
        SafeReadPod(world + WORLD_CHEATS_USED_OFFSET, &ch);
        SafeReadPod(world + WORLD_SETTINGS_CHANGED_OFFSET, &st);
        Logf("republicmp  ACHIEVEMENTS: restored local Steam $ProgressIdent for co-op session (cheats=%u, settingsChanged=%u)",
             static_cast<unsigned>(ch), static_cast<unsigned>(st));
    }
    return true;
}

bool Achievements_OnWorldLoaded(BYTE* world, const char* fullSaveDir, bool isCoopContext)
{
    if (!world && g_exeBase) world = g_exeBase + WORLD_RVA;
    if (!world || !isCoopContext) {
        g_pendingUiEvalMask.store(0u, std::memory_order_relaxed);
        g_lastUiPhasePollMs = 0;
        return false;
    }
    StatsIniProgressIdentInfo statsIdent = {};
    const bool parsed = ReadStatsIniProgressIdentFromDir(fullSaveDir, &statsIdent);
    return Achievements_ApplyWorldLoadEligibility(
        world, parsed ? &statsIdent : nullptr, g_haveCoopMetaEligible, g_coopMetaEligible, true, nullptr);
}

// ---------------------------------------------------------------------------
// Mode=1 Trabant Border-Sale Helpers (#5 TrabiMaker, 0x400237..0x40034D)
// ---------------------------------------------------------------------------

bool Achievements_IsTrabantScriptName(const char* scriptName)
{
    if (!scriptName || !scriptName[0]) return false;
    return _stricmp(scriptName, "personal_trabi") == 0 ||
           _stricmp(scriptName, "personal_trabicombi") == 0 ||
           _stricmp(scriptName, "personal_trabi500") == 0 ||
           _stricmp(scriptName, "personal_trabicombi500") == 0;
}

int32_t Achievements_GetStateTrabiSold(int stateOwner)
{
    if (stateOwner != 1 && stateOwner != 2) return 0;
    return g_stateTrabiSold[stateOwner - 1];
}

void Achievements_SetStateTrabiSold(int stateOwner, int32_t soldCount)
{
    if (stateOwner != 1 && stateOwner != 2) return;
    g_stateTrabiSold[stateOwner - 1] = (soldCount > 0) ? soldCount : 0;
}

void Achievements_RecordStateTrabiSoldDelta(int stateOwner, int32_t delta)
{
    if ((stateOwner != 1 && stateOwner != 2) || delta <= 0) return;
    g_stateTrabiSold[stateOwner - 1] += delta;
}

static bool ReadVehTypeIsTrabantSafe(const BYTE* vt)
{
    if (!IsCanonicalAlignedPtrX64(vt)) return false;
    char scriptName[64] = {};
    if (!SafeMemcpyPod(scriptName, vt + VEH_TYPE_SCRIPT_NAME_OFFSET, sizeof(scriptName) - 1)) {
        return false;
    }
    scriptName[sizeof(scriptName) - 1] = '\0';
    return Achievements_IsTrabantScriptName(scriptName);
}

AchievementsVehicleSaleScope::AchievementsVehicleSaleScope(BYTE* world, const BYTE* vehicle, int econOwner)
{
    if (!TwoStates_IsActive() || !world || !IsCanonicalAlignedPtrX64(vehicle)) return;

    int32_t builtInFactory = 0;
    if (!SafeReadPod(reinterpret_cast<const int32_t*>(vehicle + VEH_BUILT_IN_FACTORY_OFFSET), &builtInFactory) ||
        builtInFactory == 0) {
        return;
    }

    BYTE* soldVt = nullptr;
    if (!SafeReadPod(reinterpret_cast<BYTE* const*>(vehicle + VEH_TYPE_PTR_OFFSET), &soldVt) ||
        !ReadVehTypeIsTrabantSafe(soldVt)) {
        return;
    }

    int owner = econOwner;
    if (owner != 1 && owner != 2) {
        owner = ResolveVehicleOwnerFast(vehicle);
    }
    if (owner != 1 && owner != 2) return;

    m_world = world;
    m_soldVt = soldVt;
    m_owner = owner;
    m_prevMountedSpaceState = TwoStates_GetSpaceMilestoneMountStateForTest();
    TwoStates_MountSpaceMilestonesForState(world, owner);

    BYTE* vtBeg = nullptr;
    int vtCount = 0;
    bool foundSoldVt = false;
    if (SafeReadStridedWorldVecHeader(world, WORLD_VEHICLE_TYPES_OFFSET, WORLD_VEHICLE_TYPE_STRIDE,
                                      8192, &vtBeg, &vtCount)) {
        for (int i = 0; i < vtCount && m_trabiCount < 8; ++i) {
            BYTE* vt = vtBeg + static_cast<size_t>(i) * WORLD_VEHICLE_TYPE_STRIDE;
            if (!ReadVehTypeIsTrabantSafe(vt)) continue;
            int32_t orig = 0;
            if (!SafeReadPod(reinterpret_cast<const int32_t*>(vt + VEH_TYPE_SOLD_AT_BORDER_OFFSET), &orig)) {
                continue;
            }
            m_trabiVts[m_trabiCount] = vt;
            m_origSold[m_trabiCount] = orig;
            ++m_trabiCount;
            if (vt == soldVt) foundSoldVt = true;
        }
    }
    if (!foundSoldVt && m_trabiCount < 8) {
        int32_t orig = 0;
        if (SafeReadPod(reinterpret_cast<const int32_t*>(soldVt + VEH_TYPE_SOLD_AT_BORDER_OFFSET), &orig)) {
            m_trabiVts[m_trabiCount] = soldVt;
            m_origSold[m_trabiCount] = orig;
            ++m_trabiCount;
        }
    }

    m_mountedBaseSold = Achievements_GetStateTrabiSold(owner);
    for (int i = 0; i < m_trabiCount; ++i) {
        const int32_t val = (m_trabiVts[i] == soldVt) ? m_mountedBaseSold : 0;
        SafeWritePod(reinterpret_cast<int32_t*>(m_trabiVts[i] + VEH_TYPE_SOLD_AT_BORDER_OFFSET), val);
    }
    m_active = true;
}

AchievementsVehicleSaleScope::~AchievementsVehicleSaleScope()
{
    if (!m_active) return;

    int32_t afterSold = m_mountedBaseSold;
    if (m_soldVt) {
        SafeReadPod(reinterpret_cast<const int32_t*>(m_soldVt + VEH_TYPE_SOLD_AT_BORDER_OFFSET), &afterSold);
    }
    const int32_t delta = (afterSold > m_mountedBaseSold) ? (afterSold - m_mountedBaseSold) : 0;
    if (delta > 0) {
        Achievements_RecordStateTrabiSoldDelta(m_owner, delta);
    }

    for (int i = 0; i < m_trabiCount; ++i) {
        const int32_t restored = m_origSold[i] + ((m_trabiVts[i] == m_soldVt) ? delta : 0);
        SafeWritePod(reinterpret_cast<int32_t*>(m_trabiVts[i] + VEH_TYPE_SOLD_AT_BORDER_OFFSET), restored);
    }

    if (m_world && (m_prevMountedSpaceState == 1 || m_prevMountedSpaceState == 2) &&
        m_prevMountedSpaceState != m_owner) {
        TwoStates_MountSpaceMilestonesForState(m_world, m_prevMountedSpaceState);
    }
}

// ---------------------------------------------------------------------------
// Pure Policy & Entity Ownership Resolution for Mode=0 vs Mode=1
// ---------------------------------------------------------------------------

static bool IsUiDeferredTwoStatesAchievement(int achId)
{
    switch (achId) {
        case ACH_ID_MASTER_OF_RESEARCH:
        case ACH_ID_SOVIET_SOCIETY:
        case ACH_ID_SOVIET_PARADISE:
        case ACH_ID_CABLEWAY_LOVER:
        case ACH_ID_NATURE_LOVER:
        case ACH_ID_WASTE_INCINERATOR:
        case ACH_ID_WRONG_COMMUNIST:
        case ACH_ID_RIGHT_COMMUNIST:
        case ACH_ID_VERY_IMPORTANT_SOVIETS:
        case ACH_ID_SOVIET_AIRWAYS:
        case ACH_ID_NUCLEAR_MANUFACTURER:
        case ACH_ID_SOVIET_REPUBLIC_EXPERT:
        case ACH_ID_SPACE_MIR:
            return true;
        default:
            return false;
    }
}

bool Achievements_ShouldAllowSimTrigger(int coopMode, bool twoStatesActive, int localState,
                                        int achId, int econOwner, bool inEconHook,
                                        int spaceActiveOwner, int orbitOwner,
                                        bool fromOrbitStepCallSite, bool* outDeferToUiPhase)
{
    if (outDeferToUiPhase) *outDeferToUiPhase = false;
    if (achId < 0 || achId >= ACH_ID_TOTAL_COUNT) return false;
    if (!twoStatesActive || coopMode != COOP_MODE_TWO_STATES) return true;
    if (localState != 1 && localState != 2) localState = 1;

    if (IsUiDeferredTwoStatesAchievement(achId)) {
        if (outDeferToUiPhase) *outDeferToUiPhase = true;
        return false;
    }
    if (achId == ACH_ID_TRABI_MAKER) {
        return inEconHook && (econOwner == localState);
    }
    if (achId == ACH_ID_SPACE_LAIKA) {
        return spaceActiveOwner == localState;
    }
    if (achId == ACH_ID_SPACE_SPY) {
        return fromOrbitStepCallSite && (orbitOwner == localState);
    }
    return true;
}

static int ResolveOrbitOwnerFromWorldVehicles(const BYTE* world, int orbitIdx)
{
    int owner = 1;
    if (TwoStates_TryGetOrbitOwner(orbitIdx, &owner)) return owner;
    if (!world || orbitIdx < 0) return 1;

    BYTE* vehBeg = nullptr;
    int vehCount = 0;
    if (!SafeReadStridedWorldVecHeader(world, WORLD_VEHICLES_OFFSET, sizeof(BYTE*), 65536, &vehBeg, &vehCount)) {
        return 1;
    }
    BYTE* const* arr = reinterpret_cast<BYTE* const*>(vehBeg);
    for (int i = 0; i < vehCount; ++i) {
        BYTE* v = nullptr;
        int32_t vOrbit = -1;
        if (SafeReadPod(&arr[i], &v) && IsCanonicalAlignedPtrX64(v) &&
            SafeReadPod(reinterpret_cast<const int32_t*>(v + VEH_ORBIT_INDEX_OFFSET), &vOrbit) &&
            vOrbit == orbitIdx) {
            return ResolveVehicleOwnerFast(v);
        }
    }
    return 1;
}

static void DispatchAchCheckOrTrigger(BYTE* world, BYTE* achCtrl, int achId,
                                      int callerOrbitIdx, bool fromOrbitStepCallSite,
                                      AchCtrlCheckOrTriggerFn origFn)
{
    if (!origFn || !IsCanonicalAlignedPtrX64(achCtrl)) return;
    if (achId < 0 || achId >= ACH_ID_TOTAL_COUNT) return;

    if (t_inUiPhaseEval || !TwoStates_IsActive()) {
        origFn(achCtrl, achId);
        return;
    }

    const int orbitOwner = (achId == ACH_ID_SPACE_SPY && fromOrbitStepCallSite)
        ? ResolveOrbitOwnerFromWorldVehicles(world, callerOrbitIdx)
        : 0;

    bool deferToUi = false;
    const bool allowNow = Achievements_ShouldAllowSimTrigger(
        TwoStates_GetMode(), TwoStates_IsActive(), TwoStates_LocalState(), achId,
        TwoStates_GetEconOwner(), TwoStates_IsInEconHook(),
        TwoStates_GetSpaceActiveOwner(), orbitOwner, fromOrbitStepCallSite, &deferToUi);

    if (deferToUi) {
        g_pendingUiEvalMask.fetch_or(1u << static_cast<unsigned>(achId), std::memory_order_relaxed);
        return;
    }
    if (allowNow) {
        origFn(achCtrl, achId);
    }
}

static void __fastcall H_AchCtrlCheckOrTrigger(BYTE* achCtrl, int achId, uintptr_t callerR15)
{
    if (!o_achCtrlCheckOrTrigger) return;
    BYTE* world = g_exeBase ? (g_exeBase + WORLD_RVA) : nullptr;
    const uintptr_t retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const bool fromOrbitStep =
        (g_exeBase != nullptr) &&
        (retAddr == reinterpret_cast<uintptr_t>(g_exeBase + RVA_ACH_SPACE_SPY_CALL_RET));
    DispatchAchCheckOrTrigger(world, achCtrl, achId, static_cast<int>(callerR15),
                              fromOrbitStep, o_achCtrlCheckOrTrigger);
}

// ---------------------------------------------------------------------------
// Phase-0 Read-Only UI Periodic / Deferred Achievement Evaluation
// ---------------------------------------------------------------------------

static bool IsCustomsBorderBuildingSafe(const BYTE* bld)
{
    if (!IsCanonicalAlignedPtrX64(bld)) return false;
    const BYTE* bt = nullptr;
    if (!SafeReadPod(reinterpret_cast<const BYTE* const*>(bld + BLD_TYPE_OFFSET), &bt) ||
        !IsCanonicalAlignedPtrX64(bt)) {
        return false;
    }
    int32_t cat = 0, sub = 0;
    if (!SafeReadPod(reinterpret_cast<const int32_t*>(bt + BLD_TYPE_CAT_OFF), &cat) ||
        !SafeReadPod(reinterpret_cast<const int32_t*>(bt + BLD_TYPE_SUBTYPE_OFF), &sub)) {
        return false;
    }
    return (cat == 0x14 && sub == 0x1F);
}

static int ResolveLineOwnerForAchievement(const BYTE* line)
{
    if (!IsCanonicalAlignedPtrX64(line)) return 0;

    BYTE* vehBeg = nullptr;
    int vehCount = 0;
    if (SafeReadStridedWorldVecHeader(line, LINE_VEHICLES_VEC_BEGIN_OFF, sizeof(BYTE*), 16384, &vehBeg, &vehCount)) {
        BYTE* const* vehs = reinterpret_cast<BYTE* const*>(vehBeg);
        for (int i = 0; i < vehCount; ++i) {
            BYTE* v = nullptr;
            if (SafeReadPod(&vehs[i], &v) && IsCanonicalAlignedPtrX64(v)) {
                return ResolveVehicleOwnerFast(v);
            }
        }
    }

    BYTE* stopBeg = nullptr;
    int stopCount = 0;
    if (SafeReadStridedWorldVecHeader(line, LINE_STOPS_BLD_VEC_BEGIN_OFF, sizeof(BYTE*), 4096, &stopBeg, &stopCount)) {
        BYTE* const* stops = reinterpret_cast<BYTE* const*>(stopBeg);
        const BYTE* fallbackBld = nullptr;
        for (int i = 0; i < stopCount; ++i) {
            BYTE* b = nullptr;
            if (!SafeReadPod(&stops[i], &b) || !IsCanonicalAlignedPtrX64(b)) continue;
            if (!fallbackBld) fallbackBld = b;
            if (!IsCustomsBorderBuildingSafe(b)) {
                return ResolveBuildingOwnerFast(b);
            }
        }
        if (fallbackBld) return ResolveBuildingOwnerFast(fallbackBld);
    }
    return 0;
}

struct FilteredEvalRestoreCtx {
    BYTE*       world;
    BYTE*       achCtrl;
    BYTE*       linesMgr;
    bool        swappedBlds;
    bool        swappedVehs;
    bool        swappedLines0;
    bool        swappedLines1;
    uintptr_t   savedBlds[3];
    uintptr_t   savedVehs[3];
    uintptr_t   savedLines0[3];
    uintptr_t   savedLines1[3];
};

static void RunFilteredEntityAchievementsGuarded(const FilteredEvalRestoreCtx* ctx,
                                                 uint32_t evalMask,
                                                 AchCtrlCheckOrTriggerFn origFn)
{
    __try {
        if ((evalMask & (1u << ACH_ID_CABLEWAY_LOVER)) != 0u) {
            origFn(ctx->achCtrl, ACH_ID_CABLEWAY_LOVER);
        }
        if (ctx->linesMgr != nullptr) {
            if ((evalMask & (1u << ACH_ID_VERY_IMPORTANT_SOVIETS)) != 0u) {
                origFn(ctx->achCtrl, ACH_ID_VERY_IMPORTANT_SOVIETS);
            }
            if ((evalMask & (1u << ACH_ID_SOVIET_AIRWAYS)) != 0u) {
                origFn(ctx->achCtrl, ACH_ID_SOVIET_AIRWAYS);
            }
        }
        if ((evalMask & (1u << ACH_ID_SPACE_MIR)) != 0u) {
            origFn(ctx->achCtrl, ACH_ID_SPACE_MIR);
        }
    } __finally {
        if (ctx->swappedLines1 && ctx->linesMgr) {
            SafeMemcpyPod(ctx->linesMgr + LINES_MGR_IMPLICIT_BEGIN_OFF, ctx->savedLines1, sizeof(ctx->savedLines1));
        }
        if (ctx->swappedLines0 && ctx->linesMgr) {
            SafeMemcpyPod(ctx->linesMgr + LINES_MGR_EXPLICIT_BEGIN_OFF, ctx->savedLines0, sizeof(ctx->savedLines0));
        }
        if (ctx->swappedVehs) {
            SafeMemcpyPod(ctx->world + WORLD_VEHICLES_OFFSET, ctx->savedVehs, sizeof(ctx->savedVehs));
        }
        if (ctx->swappedBlds) {
            SafeMemcpyPod(ctx->world + WORLD_BUILDINGS_OFFSET, ctx->savedBlds, sizeof(ctx->savedBlds));
        }
    }
}

static void EvaluateFilteredEntityAchievements(BYTE* world, BYTE* achCtrl, bool twoStates,
                                               int localSt, uint32_t evalMask,
                                               AchCtrlCheckOrTriggerFn origFn)
{
    static constexpr uint32_t kEntityMask =
        (1u << ACH_ID_CABLEWAY_LOVER) |
        (1u << ACH_ID_VERY_IMPORTANT_SOVIETS) |
        (1u << ACH_ID_SOVIET_AIRWAYS) |
        (1u << ACH_ID_SPACE_MIR);
    if ((evalMask & kEntityMask) == 0u) return;

    FilteredEvalRestoreCtx ctx = {};
    ctx.world = world;
    ctx.achCtrl = achCtrl;
    BYTE* linesMgr = nullptr;
    if (SafeReadPod(reinterpret_cast<BYTE* const*>(world + WORLD_LINES_OFFSET), &linesMgr) &&
        IsCanonicalAlignedPtrX64(linesMgr)) {
        ctx.linesMgr = linesMgr;
    }

    static thread_local std::vector<BYTE*> t_achBlds;
    static thread_local std::vector<BYTE*> t_achVehs;
    static thread_local std::vector<BYTE*> t_achLines0;
    static thread_local std::vector<BYTE*> t_achLines1;

    if (twoStates) {
        if ((evalMask & (1u << ACH_ID_CABLEWAY_LOVER)) != 0u) {
            ctx.swappedBlds = SwapWorldPtrVecForState(
                world, WORLD_BUILDINGS_OFFSET, localSt, &ResolveBuildingOwnerFast,
                200000, ctx.savedBlds, t_achBlds);
        }
        if ((evalMask & (1u << ACH_ID_SPACE_MIR)) != 0u) {
            ctx.swappedVehs = SwapWorldPtrVecForState(
                world, WORLD_VEHICLES_OFFSET, localSt, &ResolveVehicleOwnerFast,
                65536, ctx.savedVehs, t_achVehs);
        }
        if (ctx.linesMgr &&
            (evalMask & ((1u << ACH_ID_VERY_IMPORTANT_SOVIETS) | (1u << ACH_ID_SOVIET_AIRWAYS))) != 0u) {
            ctx.swappedLines0 = SwapWorldPtrVecForState(
                ctx.linesMgr, LINES_MGR_EXPLICIT_BEGIN_OFF, localSt, &ResolveLineOwnerForAchievement,
                65536, ctx.savedLines0, t_achLines0);
            ctx.swappedLines1 = SwapWorldPtrVecForState(
                ctx.linesMgr, LINES_MGR_IMPLICIT_BEGIN_OFF, localSt, &ResolveLineOwnerForAchievement,
                65536, ctx.savedLines1, t_achLines1);
        }
    }

    RunFilteredEntityAchievementsGuarded(&ctx, evalMask, origFn);
}

static void RunUiPhaseEvalInternal(BYTE* world, bool uiEconSwapped, uint32_t evalMask,
                                   AchCtrlCheckOrTriggerFn origFn)
{
    if (!world || !origFn || evalMask == 0u) return;

    uint8_t freeLand = 0, identFirst = 0;
    BYTE* achCtrl = nullptr;
    if (!SafeReadPod(world + WORLD_FREE_LANDSCAPE_OFFSET, &freeLand) || freeLand != 0 ||
        !SafeReadPod(world + WORLD_PROGRESS_IDENT_OFFSET, &identFirst) || identFirst == 0 ||
        !SafeReadPod(reinterpret_cast<BYTE* const*>(world + WORLD_ACHIEVEMENT_CTRL_PTR_OFF), &achCtrl) ||
        !IsCanonicalAlignedPtrX64(achCtrl)) {
        return;
    }

    const uint32_t unlocked = ReadUnlockedMaskSafe(achCtrl);
    evalMask &= ~unlocked;
    if (evalMask == 0u) return;

    const bool twoStates = TwoStates_IsActive();
    int localSt = TwoStates_LocalState();
    if (localSt != 1 && localSt != 2) localSt = 1;

    const bool prevEval = t_inUiPhaseEval;
    t_inUiPhaseEval = true;

    if ((evalMask & (1u << ACH_ID_MASTER_OF_RESEARCH)) != 0u) {
        if (twoStates && IsTwoStatesResearchOrLicenseActive()) {
            EnsureEngineResearchInitialized(world);
            WriteSliceToWorldResearch(world, &g_engineResearch[localSt - 1]);
        }
        TriggerAchievementCallGuarded(origFn, achCtrl, ACH_ID_MASTER_OF_RESEARCH);
    }

    if (!twoStates || uiEconSwapped) {
        static constexpr int kStatAchIds[] = {
            ACH_ID_SOVIET_SOCIETY,
            ACH_ID_SOVIET_PARADISE,
            ACH_ID_NATURE_LOVER,
            ACH_ID_WASTE_INCINERATOR,
            ACH_ID_WRONG_COMMUNIST,
            ACH_ID_RIGHT_COMMUNIST,
            ACH_ID_NUCLEAR_MANUFACTURER,
            ACH_ID_SOVIET_REPUBLIC_EXPERT,
        };
        for (int id : kStatAchIds) {
            if ((evalMask & (1u << static_cast<unsigned>(id))) != 0u) {
                TriggerAchievementCallGuarded(origFn, achCtrl, id);
            }
        }
    }

    if (twoStates && (evalMask & (1u << ACH_ID_SPACE_LAIKA)) != 0u) {
        int orbitCnt = 0;
        if (TwoStates_GetSpaceMilestoneForTest(localSt, "DLC5_rocket_r7_8K71PS_Sputnik2",
                                               nullptr, &orbitCnt, nullptr) &&
            orbitCnt > 0) {
            TriggerAchievementCallGuarded(origFn, achCtrl, ACH_ID_SPACE_LAIKA);
        }
    }

    EvaluateFilteredEntityAchievements(world, achCtrl, twoStates, localSt, evalMask, origFn);
    t_inUiPhaseEval = prevEval;
}

void Achievements_TickUiPhase(BYTE* world, bool uiEconSwapped)
{
    if (!o_achCtrlCheckOrTrigger) return;
    if (!world && g_exeBase) world = g_exeBase + WORLD_RVA;
    if (!world || g_inSimStep || g_inCommand || g_beforeLoadPrepared || Determinism_WorldLoading()) {
        return;
    }
    const bool twoStates = TwoStates_IsActive();
    const bool inCoop = twoStates || Commands_Capturing() || Determinism_SessionRunning();
    if (!inCoop) return;
    if (twoStates && !uiEconSwapped) return;

    const ULONGLONG nowMs = GetTickCount64();
    const bool periodicDue = (g_lastUiPhasePollMs == 0) || (nowMs - g_lastUiPhasePollMs >= kUiPhasePollIntervalMs);
    uint32_t mask = g_pendingUiEvalMask.exchange(0u, std::memory_order_relaxed);

    if (periodicDue) {
        g_lastUiPhasePollMs = nowMs;
        // Mode=0 & Mode=1 periodic parity sweep for UI-button and state-predicate achievements.
        mask |= (1u << ACH_ID_MASTER_OF_RESEARCH) |
                (1u << ACH_ID_CABLEWAY_LOVER) |
                (1u << ACH_ID_VERY_IMPORTANT_SOVIETS) |
                (1u << ACH_ID_SOVIET_AIRWAYS) |
                (1u << ACH_ID_SPACE_MIR);
        if (twoStates) {
            mask |= (1u << ACH_ID_SOVIET_SOCIETY) |
                    (1u << ACH_ID_SOVIET_PARADISE) |
                    (1u << ACH_ID_NATURE_LOVER) |
                    (1u << ACH_ID_WASTE_INCINERATOR) |
                    (1u << ACH_ID_WRONG_COMMUNIST) |
                    (1u << ACH_ID_RIGHT_COMMUNIST) |
                    (1u << ACH_ID_NUCLEAR_MANUFACTURER) |
                    (1u << ACH_ID_SOVIET_REPUBLIC_EXPERT) |
                    (1u << ACH_ID_SPACE_LAIKA);
        }
    }

    if (mask != 0u) {
        RunUiPhaseEvalInternal(world, uiEconSwapped, mask, o_achCtrlCheckOrTrigger);
    }
}

// ---------------------------------------------------------------------------
// Hook Relay Stub & Installer
// ---------------------------------------------------------------------------

static void* BuildAchCheckRelayStub(void* targetCppFn)
{
    if (g_achRelayStub) return g_achRelayStub;
    BYTE* mem = static_cast<BYTE*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!mem) return nullptr;

    // Preserve caller's [rsp] return address and forward nonvolatile r15 (orbitIdx at 0x41D9E3) in r8:
    //   4D 8B C7                       mov r8, r15
    //   FF 25 00 00 00 00 <8B target>  jmp qword ptr [rip + 0]
    mem[0] = 0x4D; mem[1] = 0x8B; mem[2] = 0xC7;
    mem[3] = 0xFF; mem[4] = 0x25;
    mem[5] = 0x00; mem[6] = 0x00; mem[7] = 0x00; mem[8] = 0x00;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(targetCppFn);
    memcpy(mem + 9, &addr, sizeof(addr));

    DWORD oldProt = 0;
    if (!VirtualProtect(mem, 64, PAGE_EXECUTE_READ, &oldProt)) {
        VirtualFree(mem, 0, MEM_RELEASE);
        return nullptr;
    }
    FlushInstructionCache(GetCurrentProcess(), mem, 64);
    g_achRelayStub = mem;
    return mem;
}

bool Achievements_Install()
{
    if (g_achInstalled) return true;
    if (!g_exeBase) return false;
    void* stub = BuildAchCheckRelayStub(reinterpret_cast<void*>(&H_AchCtrlCheckOrTrigger));
    if (!stub) return false;

    const bool ok = InstallInlineHook(
        g_exeBase + RVA_ACH_CTRL_CHECK_OR_TRIGGER, stub,
        reinterpret_cast<void**>(&o_achCtrlCheckOrTrigger),
        kAchCtrlCheckOrTriggerExpect, sizeof(kAchCtrlCheckOrTriggerExpect),
        "republicmp ach_ctrl_check_or_trigger");
    g_achInstalled = ok;
    Logf("republicmp  achievements hook: %d", ok ? 1 : 0);
    return ok;
}

// ---------------------------------------------------------------------------
// Unit Test Seams
// ---------------------------------------------------------------------------

void Achievements_ResetForTest()
{
    Achievements_ResetSessionMeta();
    g_testSteamIdOverrideActive = false;
    g_testSteamIdOverride = 0;
    t_inUiPhaseEval = false;
}

void Achievements_SetLocalSteamIdOverrideForTest(bool active, uint64_t steamId)
{
    g_testSteamIdOverrideActive = active;
    g_testSteamIdOverride = steamId;
}

void Achievements_InvokeCheckOrTriggerForTest(BYTE* world, BYTE* achCtrl, int achId,
                                              int callerOrbitIdx, bool fromOrbitStepCallSite,
                                              AchCtrlCheckOrTriggerFn mockOrigFn)
{
    DispatchAchCheckOrTrigger(world, achCtrl, achId, callerOrbitIdx, fromOrbitStepCallSite,
                              mockOrigFn ? mockOrigFn : o_achCtrlCheckOrTrigger);
}

void Achievements_ForceRunUiPhaseEvalForTest(BYTE* world, bool uiEconSwapped,
                                             AchCtrlCheckOrTriggerFn mockOrigFn)
{
    uint32_t mask = g_pendingUiEvalMask.exchange(0u, std::memory_order_relaxed);
    mask |= 0xFFFFFu;
    RunUiPhaseEvalInternal(world, uiEconSwapped, mask,
                           mockOrigFn ? mockOrigFn : o_achCtrlCheckOrTrigger);
}

uint32_t Achievements_GetPendingUiEvalMaskForTest()
{
    return g_pendingUiEvalMask.load(std::memory_order_relaxed);
}
