// SPDX-License-Identifier: GPL-3.0-only
// Triggers the game's own save and load actions by writing the same memory
// its menus write; the game's main loop performs the actual I/O on its next
// frame. No engine code is called, so these are safe from any thread.
//
// Load: the Load-menu click handler (FUN_140285fc0) writes the save path and
// a trigger flag; the main loop (FUN_140430fc0) then loads it.
// Save: the per-frame dispatcher (FUN_14030d1a0) runs the master save routine
// (FUN_14042cc70) when a trigger flag inside the world object is set, and
// clears the flag when done.
#pragma once

#include "tesmio_plugin.h"
#include "../core/engine_rva.h"
#include <stdint.h>

// Load side (plain globals).
#define RETURN_MENU_DAT_RVA   0x9DDC74  // cleared together with the trigger
#define SAVE_NAME_MAX_LEN     120
#define SAVE_FOLDER_PREFIX    "save\\"

// Save side (fields of the world object at WORLD_THIS_RVA).
#define SAVE_DELAY_COUNTER_OFFSET   0x14DF0   // float: frames to wait - forced to 0
#define SAVE_NAME_FIELD_PREFIX      "save/"

enum SaveLoadWaitAction {
    SAVE_LOAD_WAIT_CONTINUE = 0, // Keep polling
    SAVE_LOAD_WAIT_REARM    = 1, // Re-arm LOAD_TRIGGER_DAT_RVA = 1 if LoadWorld has not started
    SAVE_LOAD_WAIT_DONE     = 2, // Load cycle verified started & completed
    SAVE_LOAD_WAIT_FAILED   = 3, // LoadWorld failed to start, timed out, or aborted
};

struct SaveLoadWaitInput {
    bool     triggerNonZero;
    bool     worldLoading;
    bool     inLoadWorldCall;     // true strictly while HookedLoadWorld/InitGameWorld is executing
    uint64_t loadStartedBefore;
    uint64_t loadCompletedBefore;
    uint64_t loadStartedNow;
    uint64_t loadCompletedNow;
    DWORD    stepMs;
    DWORD    totalWaitedMs;
    DWORD    timeoutMs;           // 0 = no total cap once LoadWorld has started
    DWORD    abortTimeoutMs;      // finite cap when aborted && timeoutMs == 0 (0 = disabled)
    DWORD    notStartedGraceMs;   // time elapsed since trigger/rearm with loadStartedNow == loadStartedBefore
    DWORD    graceBeforeRearmMs;  // e.g. 1500 ms
    DWORD    startTimeoutMs;      // e.g. 12000 ms (45000 ms when timeoutMs == 0)
    int      rearmCount;
    int      maxRearms;           // e.g. 2
    bool     aborted;
};

SaveLoadWaitAction SaveLoad_EvaluateWaitStep(const SaveLoadWaitInput& in, DWORD* outNextNotStartedGraceMs);

struct SaveLoadPhaseTracker {
    bool worldLoadingEntered;
    bool loadWorldEntered;
};

struct SaveLoadPhaseTransitions {
    bool enteredWorldLoading;
    bool enteredLoadWorld;
};

// Records one-shot transitions into world-loading and LoadWorld phases.
SaveLoadPhaseTransitions SaveLoad_UpdatePhaseTracker(SaveLoadPhaseTracker* tracker,
                                                       bool worldLoading,
                                                       bool loadStarted);

void SaveLoad_Bind(const TsmHost* host);

// Requests loading "save\\<saveName>".
void TriggerLoadSave(const char* saveName);

// Requests saving under "save/<saveName>". Always returns true; use
// WaitForSaveToFinish to know when the files are written.
bool TriggerSaveGame(const char* saveName);

// Polls the trigger flag until the game clears it or timeoutMs elapses
// (0 = no timeout). Returns false on timeout or when *cancelFlag becomes true
// (checked every ~100ms).
bool WaitForSaveToFinish(DWORD timeoutMs, volatile bool* cancelFlag = nullptr);
// abortCheck(abortCtx), polled with the cancel flag, ends the wait early too
// (e.g. the join connection died). The load itself is not stopped.
bool WaitForLoadToFinish(DWORD timeoutMs, volatile bool* cancelFlag = nullptr,
                         bool (*abortCheck)(void*) = nullptr, void* abortCtx = nullptr);
