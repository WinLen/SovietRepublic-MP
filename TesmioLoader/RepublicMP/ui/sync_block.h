// SPDX-License-Identifier: GPL-3.0-only
// In-game Soviet Co-op Waiting Lobby, 10-player Mode=0 Gosplan Roster,
// non-blocking Mid-Game Hot-Join top banner & Save-Sync overlay.
// Shown while the Host is waiting in the lobby (2-player Two-States or 2..10-player
// One-State mode) and while save transfer / hot-join barrier / world load
// synchronization is in progress.
#pragma once

#include <stdint.h>

// Raises/lowers the active sync progress state. reason (if given) becomes the stage text. Any thread.
void SyncBlock_SetActive(bool active, const char* reason);

// Current join step, shown on the lobby card. percent < 0 shows an indeterminate bar. Any thread.
void SyncBlock_SetStep(int step, int totalSteps, const char* text, int percent = -1);

// Updates only the progress bar of the current step. Any thread.
void SyncBlock_SetPercent(int percent);
void SyncBlock_SetPercentEx(int percent, int64_t queuedBytes, int64_t totalBytes, float speedMbSec);
void SyncBlock_SetPercentEx(int percent, int queuedBytes, int totalBytes, float speedMbSec);
void SyncBlock_GetTransferStats(int* outPercent, int64_t* outQueuedBytes, int64_t* outTotalBytes, float* outSpeedMbSec);
void SyncBlock_GetTransferStats(int* outPercent, int* outQueuedBytes, int* outTotalBytes, float* outSpeedMbSec);

// Milliseconds elapsed since the current join step began (0 when inactive).
unsigned long long SyncBlock_GetCurrentStepElapsedMs();

// Pure formatter for the join progress caption ("Этап N/M: ..."), appending live elapsed
// seconds on final Step 7/7 whenever `text` does not already embed a live "(X с)"/"(Xs)" timer.
void SyncBlock_FormatStepLine(int step, int totalSteps, const char* text,
                              unsigned long long stepElapsedSec, bool russian,
                              char* outBuf, size_t outCap);

bool SyncBlock_IsActive();

// Map Inspection Mode ([Tab] while Host is waiting in SESSION_HOST_LISTENING):
// collapses the center modal into a top banner so the Host can pan/rotate/zoom
// the camera while simulation remains paused and building/terrain/demolition stay locked.
bool SyncBlock_IsMapInspectMode();
void SyncBlock_SetMapInspectMode(bool inspect);

// True when full world mouse/keyboard camera & click input should be blocked
// (true during active sync or when the full Waiting Lobby window is open;
// false when the Waiting Lobby is collapsed into [Tab] Map Inspection Mode).
bool SyncBlock_BlocksWorldInput();

// Updates and normalizes Map Inspection state for the given SessionState and sync flag.
// Automatically exits Map Inspection mode (returns false) when a partner begins joining
// or when no longer in SESSION_HOST_LISTENING.
bool SyncBlock_UpdateMapInspectState(int sessionState, bool syncActive);

// Lightweight non-ImGui state/pause update for minimized frames.
void SyncBlock_TickNonUi();

// Called every frame from ImGuiHook_NewFrameAndRender.
void SyncBlock_Draw();

// Returns ImGuiWindowFlags used for modal dimmers (non-interactive, never steals focus/clicks).
int SyncBlock_GetDimmerWindowFlags();
