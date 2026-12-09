// SPDX-License-Identifier: GPL-3.0-only
// See save_load.h.
#include "save_load.h"
#include "../determinism/determinism.h"
#include "../session/two_states.h"
#include <atomic>
#include <string.h>

static std::atomic<uint64_t> g_triggerLoadStartedBefore{0};
static std::atomic<uint64_t> g_triggerLoadCompletedBefore{0};
static std::atomic<bool>     g_hasTriggerSnapshot{false};

void SaveLoad_Bind(const TsmHost* host)
{
    TsmBind(host);
}

static char* GetSaveNamePtr()
{
    return (char*)((uintptr_t)g_exe + SAVE_NAME_DAT_RVA);
}

static volatile char* GetLoadTriggerPtr()
{
    return (volatile char*)((uintptr_t)g_exe + LOAD_TRIGGER_DAT_RVA);
}

static volatile char* GetTerrainFlagPtr()
{
    return (volatile char*)((uintptr_t)g_exe + TERRAIN_FLAG_DAT_RVA);
}

static volatile char* GetReturnMenuPtr()
{
    return (volatile char*)((uintptr_t)g_exe + RETURN_MENU_DAT_RVA);
}

void TriggerLoadSave(const char* saveName)
{
    char fullName[SAVE_NAME_MAX_LEN];
    _snprintf_s(fullName, sizeof(fullName), _TRUNCATE, "%s%s", SAVE_FOLDER_PREFIX, saveName);

    char* dst = GetSaveNamePtr();
    strncpy_s(dst, SAVE_NAME_MAX_LEN, fullName, _TRUNCATE);

    *GetTerrainFlagPtr() = 0;  // must be 0, otherwise the name above gets overwritten with a hardcoded terrain
    *GetReturnMenuPtr() = 0;

    const uint64_t startedBefore = Determinism_GetLoadStartedCount();
    const uint64_t completedBefore = Determinism_GetLoadCompletedCount();
    g_triggerLoadStartedBefore.store(startedBefore, std::memory_order_release);
    g_triggerLoadCompletedBefore.store(completedBefore, std::memory_order_release);
    g_hasTriggerSnapshot.store(true, std::memory_order_release);

    Logf("republicmp  SAVE_LOAD: triggering load of [%s] (started=%llu completed=%llu)",
         fullName,
         static_cast<unsigned long long>(startedBefore),
         static_cast<unsigned long long>(completedBefore));
    *GetLoadTriggerPtr() = 1;
}

SaveLoadWaitAction SaveLoad_EvaluateWaitStep(const SaveLoadWaitInput& in, DWORD* outNextNotStartedGraceMs)
{
    const bool loadStarted = (in.loadStartedNow > in.loadStartedBefore);
    const bool loadCompleted = (in.loadCompletedNow > in.loadCompletedBefore);
    const bool activeWorldLoad = in.inLoadWorldCall || in.worldLoading;

    if (loadCompleted && !in.triggerNonZero && !activeWorldLoad) {
        if (outNextNotStartedGraceMs) *outNextNotStartedGraceMs = 0;
        return in.aborted ? SAVE_LOAD_WAIT_FAILED : SAVE_LOAD_WAIT_DONE;
    }

    if (in.timeoutMs > 0 && in.totalWaitedMs >= in.timeoutMs) {
        if (outNextNotStartedGraceMs) *outNextNotStartedGraceMs = in.notStartedGraceMs;
        return SAVE_LOAD_WAIT_FAILED;
    }

    if (in.aborted && in.timeoutMs == 0 && in.abortTimeoutMs > 0 && in.totalWaitedMs >= in.abortTimeoutMs) {
        if (outNextNotStartedGraceMs) *outNextNotStartedGraceMs = in.notStartedGraceMs;
        return SAVE_LOAD_WAIT_FAILED;
    }

    if (loadStarted || activeWorldLoad) {
        if (outNextNotStartedGraceMs) *outNextNotStartedGraceMs = 0;
        return SAVE_LOAD_WAIT_CONTINUE;
    }

    if (in.aborted && !in.triggerNonZero && !activeWorldLoad) {
        if (outNextNotStartedGraceMs) *outNextNotStartedGraceMs = in.notStartedGraceMs;
        return SAVE_LOAD_WAIT_FAILED;
    }

    const DWORD step = (in.stepMs > 0) ? in.stepMs : 1;
    const DWORD nextGrace = in.notStartedGraceMs + step;
    if (in.startTimeoutMs > 0 && (in.totalWaitedMs + step) >= in.startTimeoutMs) {
        if (outNextNotStartedGraceMs) *outNextNotStartedGraceMs = nextGrace;
        return SAVE_LOAD_WAIT_FAILED;
    }

    if (!in.aborted && !in.triggerNonZero &&
        in.graceBeforeRearmMs > 0 && nextGrace >= in.graceBeforeRearmMs &&
        in.rearmCount < in.maxRearms) {
        if (outNextNotStartedGraceMs) *outNextNotStartedGraceMs = 0;
        return SAVE_LOAD_WAIT_REARM;
    }

    if (outNextNotStartedGraceMs) *outNextNotStartedGraceMs = nextGrace;
    return SAVE_LOAD_WAIT_CONTINUE;
}

SaveLoadPhaseTransitions SaveLoad_UpdatePhaseTracker(SaveLoadPhaseTracker* tracker,
                                                       bool worldLoading,
                                                       bool loadStarted)
{
    SaveLoadPhaseTransitions out = {};
    if (!tracker) return out;
    if (worldLoading && !tracker->worldLoadingEntered) {
        tracker->worldLoadingEntered = true;
        out.enteredWorldLoading = true;
    }
    if (loadStarted && !tracker->loadWorldEntered) {
        tracker->loadWorldEntered = true;
        out.enteredLoadWorld = true;
    }
    return out;
}

bool WaitForLoadToFinish(DWORD timeoutMs, volatile bool* cancelFlag, bool (*abortCheck)(void*), void* abortCtx)
{
    volatile char* trigger = GetLoadTriggerPtr();
    uint64_t loadStartedBefore = 0;
    uint64_t loadCompletedBefore = 0;
    if (g_hasTriggerSnapshot.exchange(false, std::memory_order_acq_rel)) {
        loadStartedBefore = g_triggerLoadStartedBefore.load(std::memory_order_acquire);
        loadCompletedBefore = g_triggerLoadCompletedBefore.load(std::memory_order_acquire);
    } else {
        loadStartedBefore = Determinism_GetLoadStartedCount();
        loadCompletedBefore = Determinism_GetLoadCompletedCount();
    }

    const DWORD stepMs = 50;
    const DWORD graceBeforeRearmMs = 1500;
    const DWORD startTimeoutMs = (timeoutMs > 0)
        ? ((timeoutMs < 12000u) ? timeoutMs : 12000u)
        : 45000u;
    const int maxRearms = 2;

    DWORD totalWaitedMs = 0;
    DWORD notStartedGraceMs = 0;
    DWORD abortedAtMs = 0;
    int rearmCount = 0;
    bool aborted = false;
    SaveLoadPhaseTracker phaseTracker = {};

    for (;;) {
        if (!aborted && ((cancelFlag && *cancelFlag) || (abortCheck && abortCheck(abortCtx)))) {
            Logf("republicmp  SAVE_LOAD: WaitForLoadToFinish aborted/cancelled; waiting for engine load cycle to safely complete...");
            aborted = true;
            abortedAtMs = totalWaitedMs;
        }

        const bool inLoadCall = Determinism_InLoadWorldCall();
        const bool activeWorldLoad = inLoadCall || Determinism_IsLoadingScreenActive();
        SaveLoadWaitInput in = {};
        in.triggerNonZero = (*trigger != 0);
        in.inLoadWorldCall = inLoadCall;
        in.worldLoading = activeWorldLoad;
        in.loadStartedBefore = loadStartedBefore;
        in.loadCompletedBefore = loadCompletedBefore;
        in.loadStartedNow = Determinism_GetLoadStartedCount();
        in.loadCompletedNow = Determinism_GetLoadCompletedCount();
        in.stepMs = stepMs;
        in.totalWaitedMs = totalWaitedMs;
        in.timeoutMs = timeoutMs;
        const bool loadStartedNow = (in.loadStartedNow > in.loadStartedBefore);
        if (aborted && timeoutMs == 0) {
            const DWORD abortWindowMs = (loadStartedNow || activeWorldLoad) ? 15000u : 1500u;
            in.abortTimeoutMs = abortedAtMs + abortWindowMs;
        }
        in.notStartedGraceMs = notStartedGraceMs;
        in.graceBeforeRearmMs = graceBeforeRearmMs;
        in.startTimeoutMs = startTimeoutMs;
        in.rearmCount = rearmCount;
        in.maxRearms = maxRearms;
        in.aborted = aborted;

        const SaveLoadPhaseTransitions phaseEvents =
            SaveLoad_UpdatePhaseTracker(&phaseTracker, activeWorldLoad, loadStartedNow);
        if (phaseEvents.enteredWorldLoading) {
            Logf("republicmp  [SAVE_LOAD] phase=world_loading_entered waitedMs=%lu",
                 static_cast<unsigned long>(totalWaitedMs));
        }
        if (phaseEvents.enteredLoadWorld) {
            Logf("republicmp  [SAVE_LOAD] phase=load_world_entered waitedMs=%lu",
                 static_cast<unsigned long>(totalWaitedMs));
        }

        const SaveLoadWaitAction act = SaveLoad_EvaluateWaitStep(in, &notStartedGraceMs);
        if (act == SAVE_LOAD_WAIT_DONE) {
            Logf("republicmp  [SAVE_LOAD] phase=completed totalMs=%lu rearms=%d",
                 static_cast<unsigned long>(totalWaitedMs), rearmCount);
            Logf("republicmp  SAVE_LOAD: WaitForLoadToFinish verified load completed (waited=%lu ms, rearms=%d)",
                 static_cast<unsigned long>(totalWaitedMs), rearmCount);
            return true;
        }
        if (act == SAVE_LOAD_WAIT_FAILED) {
            Logf("republicmp  [SAVE_LOAD] phase=failed waitedMs=%lu worldLoading=%d loadStarted=%d rearms=%d aborted=%d trig=%d",
                 static_cast<unsigned long>(totalWaitedMs),
                 activeWorldLoad ? 1 : 0,
                 loadStartedNow ? 1 : 0,
                 rearmCount,
                 aborted ? 1 : 0,
                 in.triggerNonZero ? 1 : 0);
            Logf("republicmp  SAVE_LOAD: WaitForLoadToFinish failed (waited=%lu ms, started=%llu/%llu, completed=%llu/%llu, trig=%d, worldLoading=%d, aborted=%d, rearms=%d)",
                 static_cast<unsigned long>(totalWaitedMs),
                 static_cast<unsigned long long>(in.loadStartedNow),
                 static_cast<unsigned long long>(loadStartedBefore),
                 static_cast<unsigned long long>(in.loadCompletedNow),
                 static_cast<unsigned long long>(loadCompletedBefore),
                 in.triggerNonZero ? 1 : 0,
                 activeWorldLoad ? 1 : 0,
                 aborted ? 1 : 0,
                 rearmCount);
            return false;
        }
        if (act == SAVE_LOAD_WAIT_REARM) {
            ++rearmCount;
            *GetTerrainFlagPtr() = 0;
            *GetReturnMenuPtr() = 0;
            *trigger = 1;
            Logf("republicmp  [SAVE_LOAD] LoadWorld did not start and trigger=0 after %lu ms -> re-armed LOAD_TRIGGER=1 (attempt %d/%d)",
                 static_cast<unsigned long>(totalWaitedMs), rearmCount, maxRearms);
        }

        Sleep(stepMs);
        totalWaitedMs += stepMs;
    }
}

static char* GetWorldStatePtr()
{
    return (char*)((uintptr_t)g_exe + WORLD_THIS_RVA);
}

bool TriggerSaveGame(const char* saveName)
{
    char* base = GetWorldStatePtr();

    char fullName[SAVE_NAME_FIELD_MAX_LEN];
    _snprintf_s(fullName, sizeof(fullName), _TRUNCATE, "%s%s", SAVE_NAME_FIELD_PREFIX, saveName);

    char* nameDst = base + SAVE_NAME_FIELD_OFFSET;
    strncpy_s(nameDst, SAVE_NAME_FIELD_MAX_LEN, fullName, _TRUNCATE);

    // Skip the engine's own 7z step (we zip ourselves) and fire next frame.
    *(volatile BYTE*)(base + SAVE_ZIP_AFTER_FLAG_OFFSET) = 0;
    *(volatile float*)(base + SAVE_DELAY_COUNTER_OFFSET) = 0.0f;

    Logf("republicmp  SAVE_LOAD: triggering save of [%s]", fullName);
    *(volatile BYTE*)(base + SAVE_TRIGGER_FLAG_OFFSET) = 1;
    return true;
}

bool WaitForSaveToFinish(DWORD timeoutMs, volatile bool* cancelFlag)
{
    volatile BYTE* saveTrigger = (volatile BYTE*)(GetWorldStatePtr() + SAVE_TRIGGER_FLAG_OFFSET);
    const DWORD stepMs = 100;

    if (timeoutMs == 0) {
        // No timeout: the save writes dozens of files.
        for (;;) {
            if (*saveTrigger == 0 && !TwoStates_IsSaveInProgress()) return true; // dispatcher (FUN_14030d1a0) cleared it - FUN_14042cc70 is done
            if (cancelFlag && *cancelFlag) {
                Logf("republicmp  SAVE_LOAD: WaitForSaveToFinish cancelled");
                return false;
            }
            Sleep(stepMs);
        }
    }

    for (DWORD waited = 0; waited < timeoutMs; waited += stepMs) {
        if (*saveTrigger == 0 && !TwoStates_IsSaveInProgress()) return true;
        if (cancelFlag && *cancelFlag) {
            Logf("republicmp  SAVE_LOAD: WaitForSaveToFinish cancelled");
            return false;
        }
        Sleep(stepMs);
    }
    return false;
}
