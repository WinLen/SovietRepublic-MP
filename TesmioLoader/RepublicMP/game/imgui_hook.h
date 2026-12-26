// SPDX-License-Identifier: GPL-3.0-only
// Dear ImGui overlay rendered from the IDXGISwapChain::Present hook.
// Used exclusively for 3D state border lines, 3D partner cursor/pings,
// the top-center Mini-HUD, the Load/New Game Co-op launch bar, and the
// world-transfer sync screen (no INSERT floating window).
#pragma once

#include "tesmio_plugin.h"
#include <dxgi.h>

void ImGuiHook_Bind(const TsmHost* host);

// Called every frame from HookedPresent; creates the ImGui context and the
// DX11/Win32 backends on first call.
void ImGuiHook_EnsureInit(IDXGISwapChain* swapChain);

// Called every frame right before the original Present.
void ImGuiHook_NewFrameAndRender();

// True when minimized in dual-testbed mode and PresentFrame should yield 10 ms outside DIAG_PERF_PRESENT_HOOK.
bool ImGuiHook_ShouldThrottleMinimizedPresent();

// Idempotent pre-Loader-Lock clean exit teardown and CRT/UCRT exit IAT hooks.
void RepublicMP_BeginCleanExitTeardown(const char* trigger);
void ImGuiHook_InstallExitProcessHooks();

// Test helpers for unit tests in tests/test_main.cpp.
bool ImGuiHook_RunExitTeardownForTest(const char* trigger, bool* outExecutedBody);
void ImGuiHook_ResetExitTeardownForTest();
const char* ImGuiHook_GetLastExitTeardownTriggerForTest();
void ImGuiHook_InvokeSteamApiShutdownForTest(void (__cdecl* mockOrigShutdown)(void));
void ImGuiHook_UpdateWindowTitleForTest(HWND hwnd);
void ImGuiHook_ResetTitleTrackingForTest();
bool ImGuiHook_ShouldFastExitOnDestroyDuringLoad(bool worldLoadPrepared, bool determinismLoading);
bool ImGuiHook_ShouldProcessWndProc(bool inSession, bool nativeMenuWantsInput, bool waitingLobby,
                                    bool syncActive, bool syncBlocksWorldInput, bool dualTestbed);
