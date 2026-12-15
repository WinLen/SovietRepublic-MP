// SPDX-License-Identifier: GPL-3.0-only
// blackbox_probe.dll — Real compiled Tier-1 / Tier-3 Closed-Source "Black-Box" Simulator.
//
// Deliberately does NOT consume TSM_SERVICE_COOP_SYNC.
// Exercises:
//  1. Heuristic IAT risk-flag scanner detection (CreateThread, SetWindowLongPtrW,
//     and raw VirtualProtect .text modification -> TSM_PLUGIN_RISK_BG_THREAD |
//     TSM_PLUGIN_RISK_WNDPROC_INPUT | TSM_PLUGIN_RISK_RAW_TEXT_PATCH).
//  2. Raw VirtualProtect + memcpy .text patching WITHOUT H->installInlineHook,
//     proving 100% byte-exact rollback on session disable / quarantine and
//     re-application on session end.
//  3. All 11 IAT Determinism-Sandbox CRT & Win32 RNG/clock imports across
//     ASLR-shifted copies loaded at distinct virtual base addresses.

#define _CRT_RAND_S
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "test_probes_abi.h"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")

extern "C" __declspec(dllimport) unsigned char __stdcall SystemFunction036(void* buf, unsigned long len);

static const TsmHost*    g_host               = NULL;
static volatile LONG     g_initCount          = 0;
static volatile LONG     g_startCount         = 0;
static volatile LONG     g_reloadCount        = 0;
static volatile LONG     g_lastReloadEnabled  = 1;
static volatile LONG     g_inlineInstalled    = 0;
static volatile LONG     g_rawPatchApplied    = 0;
static volatile LONGLONG g_inlineHookCalls    = 0;
static int               g_iniCreateFileAVal  = -1;
static int               g_iniProfileApiVal   = -1;
static const void*       g_lastRawPatchAddr   = NULL;
static unsigned          g_lastRawPatchLen    = 0u;

// Keep CreateThread & SetWindowLongPtrW in PE IMAGE_DIRECTORY_ENTRY_IMPORT
// without ever spawning rogue background threads or hooking real game windows.
static volatile const void* g_iatRiskAnchorThread = (const void*)&CreateThread;
static volatile const void* g_iatRiskAnchorWnd    = (const void*)&SetWindowLongPtrW;

// Verified SOVIET64.exe v1.2.0.9 LivingTick (0x1D5360) 16-byte prologue:
static const unsigned char kLivingTickExpect[16] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x48,
    0x89, 0x70, 0x18, 0x48, 0x89, 0x78, 0x20, 0x55
};

typedef __int64 (__fastcall* LivingTick6ArgFn)(unsigned char* world, unsigned char* bld,
                                               ULONG_PTR a3, ULONG_PTR a4,
                                               ULONG_PTR a5, ULONG_PTR a6);
typedef __int64 (__fastcall* TestTarget6ArgFn)(__int64 a1, __int64 a2, __int64 a3,
                                               __int64 a4, __int64 a5, __int64 a6);

static LivingTick6ArgFn o_livingTick = NULL;
static TestTarget6ArgFn o_testTarget = NULL;

static int ParseBlackboxIniInt(const char* text, size_t len, const char* key, int fallback)
{
    if (!text || len == 0 || !key || !key[0]) return fallback;
    const size_t keyLen = strlen(key);
    size_t pos = 0;
    while (pos < len)
    {
        size_t lineEnd = pos;
        while (lineEnd < len && text[lineEnd] != '\n' && text[lineEnd] != '\r') ++lineEnd;
        size_t cur = pos;
        while (cur < lineEnd && (text[cur] == ' ' || text[cur] == '\t')) ++cur;
        if (cur < lineEnd && text[cur] != ';' && text[cur] != '#' && text[cur] != '[')
        {
            if (lineEnd - cur > keyLen && _strnicmp(text + cur, key, keyLen) == 0)
            {
                size_t eq = cur + keyLen;
                while (eq < lineEnd && (text[eq] == ' ' || text[eq] == '\t')) ++eq;
                if (eq < lineEnd && text[eq] == '=')
                {
                    ++eq;
                    while (eq < lineEnd && (text[eq] == ' ' || text[eq] == '\t')) ++eq;
                    char numBuf[32];
                    size_t n = (lineEnd - eq < sizeof(numBuf) - 1u) ? (lineEnd - eq) : (sizeof(numBuf) - 1u);
                    memcpy(numBuf, text + eq, n);
                    numBuf[n] = '\0';
                    return atoi(numBuf);
                }
            }
        }
        pos = lineEnd + 1u;
    }
    return fallback;
}

static void ReadBlackboxIni(void)
{
    if (!g_host) return;
    char absPath[MAX_PATH * 2];
    absPath[0] = '\0';
    if (g_host->baseDir && g_host->baseDir[0])
    {
        _snprintf_s(absPath, sizeof(absPath), _TRUNCATE, "%s\\plugins\\blackbox_probe.ini", g_host->baseDir);
    }

    HANDLE h = CreateFileA("plugins\\blackbox_probe.ini", GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE && absPath[0])
    {
        h = CreateFileA(absPath, GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    if (h != INVALID_HANDLE_VALUE)
    {
        char buf[2048];
        DWORD got = 0;
        if (ReadFile(h, buf, (DWORD)(sizeof(buf) - 1u), &got, NULL) && got > 0)
        {
            buf[got] = '\0';
            g_iniCreateFileAVal = ParseBlackboxIniInt(buf, (size_t)got, "patch_byte", -1);
        }
        CloseHandle(h);
    }
    if (absPath[0])
    {
        g_iniProfileApiVal = (int)GetPrivateProfileIntA("blackbox_probe", "patch_byte", -1, absPath);
    }
}

static int ApplyRawVirtualProtectPatch(void* targetAddr, unsigned len, unsigned char fillByte)
{
    if (!targetAddr || len == 0u || len > 4096u) return 0;
    DWORD oldProt = 0;
    if (!VirtualProtect(targetAddr, (SIZE_T)len, PAGE_EXECUTE_READWRITE, &oldProt))
    {
        return 0;
    }
    memset(targetAddr, (int)fillByte, (size_t)len);
    DWORD dummy = 0;
    (void)VirtualProtect(targetAddr, (SIZE_T)len, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), targetAddr, (SIZE_T)len);
    g_lastRawPatchAddr = targetAddr;
    g_lastRawPatchLen  = len;
    InterlockedExchange(&g_rawPatchApplied, 1);
    return 1;
}

static __int64 __fastcall H_BlackboxLivingTick(unsigned char* world, unsigned char* bld,
                                               ULONG_PTR a3, ULONG_PTR a4,
                                               ULONG_PTR a5, ULONG_PTR a6)
{
    InterlockedIncrement64(&g_inlineHookCalls);
    return o_livingTick ? o_livingTick(world, bld, a3, a4, a5, a6) : 0;
}

static __int64 __fastcall H_BlackboxTestTarget(__int64 a1, __int64 a2, __int64 a3,
                                               __int64 a4, __int64 a5, __int64 a6)
{
    InterlockedIncrement64(&g_inlineHookCalls);
    const __int64 inner = o_testTarget ? o_testTarget(a1, a2, a3, a4, a5, a6) : 0;
    return inner + 1000;
}

static void BlackboxInternalFaultTargetAnchor(void)
{
    if (g_iatRiskAnchorThread == NULL || g_iatRiskAnchorWnd == NULL)
    {
        InterlockedExchange(&g_lastReloadEnabled, 0);
    }
}

// ---- Standard TesmioLoader Plugin Exports --------------------------------

extern "C" __declspec(dllexport) unsigned TsmPluginApiVersion(void)
{
    return TSM_API_VERSION;
}

extern "C" __declspec(dllexport) int TsmPluginInit(const TsmHost* host, TsmPluginInfo* info)
{
    if (!host || !info) return 1;
    g_host = host;
    info->name    = BLACKBOX_PROBE_PLUGIN_ID;
    info->version = "1.0.0";
    InterlockedIncrement(&g_initCount);
    BlackboxInternalFaultTargetAnchor();
    ReadBlackboxIni();
    return 0;
}

extern "C" __declspec(dllexport) int TsmPluginStart(void)
{
    if (!g_host) return 1;
    InterlockedIncrement(&g_startCount);
    ReadBlackboxIni();

    const int wantEngineHooks = g_host->configInt("plugins\\blackbox_probe.ini", "blackbox_probe", "hook_engine", 1);
    if (wantEngineHooks != 0 && g_host->exeBase != NULL && g_host->exeSize >= 0x900000u)
    {
        if (InterlockedCompareExchange(&g_inlineInstalled, 0, 0) == 0)
        {
            if (g_host->installInlineHook(g_host->exeBase + BLACKBOX_PROBE_INLINE_RVA,
                                          (void*)&H_BlackboxLivingTick,
                                          (void**)&o_livingTick,
                                          kLivingTickExpect,
                                          sizeof(kLivingTickExpect),
                                          "blackbox_probe living_tick") != 0)
            {
                InterlockedExchange(&g_inlineInstalled, 1);
            }
        }

        // Verify inter-function 0xCC alignment padding at 0x0221F1 before raw patching
        unsigned char* padSite = g_host->exeBase + BLACKBOX_PROBE_RAW_PATCH_RVA;
        if (g_host->readablePtr(padSite, BLACKBOX_PROBE_RAW_PATCH_LEN))
        {
            int allCc = 1;
            for (unsigned i = 0u; i < BLACKBOX_PROBE_RAW_PATCH_LEN; ++i)
            {
                if (padSite[i] != 0xCCu && padSite[i] != 0x90u)
                {
                    allCc = 0;
                    break;
                }
            }
            if (allCc)
            {
                const unsigned char patchByte =
                    (g_iniCreateFileAVal >= 0 && g_iniCreateFileAVal <= 255)
                        ? (unsigned char)g_iniCreateFileAVal
                        : 0x90u;
                (void)ApplyRawVirtualProtectPatch(padSite, BLACKBOX_PROBE_RAW_PATCH_LEN, patchByte);
            }
        }
    }

    if (g_host->log)
    {
        g_host->log("blackbox_probe  start (inline=%ld raw=%ld patchByte=%d)",
                    (long)InterlockedCompareExchange(&g_inlineInstalled, 0, 0),
                    (long)InterlockedCompareExchange(&g_rawPatchApplied, 0, 0),
                    g_iniCreateFileAVal);
    }
    return 0;
}

extern "C" __declspec(dllexport) void TsmPluginReload(int enabled)
{
    InterlockedIncrement(&g_reloadCount);
    InterlockedExchange(&g_lastReloadEnabled, enabled);
    if (enabled != 0)
    {
        ReadBlackboxIni();
    }
}

// ---- Diagnostic & Unit/E2E Test Exports ----------------------------------

extern "C" __declspec(dllexport) void BlackboxProbe_RereadIniNow(void)
{
    ReadBlackboxIni();
}

extern "C" __declspec(dllexport) int BlackboxProbe_GetDiagSnapshot(BlackboxProbeDiagSnapshot* out)
{
    if (!out || out->structSize < sizeof(BlackboxProbeDiagSnapshot)) return 0;
    out->initCount           = (int)InterlockedCompareExchange(&g_initCount, 0, 0);
    out->startCount          = (int)InterlockedCompareExchange(&g_startCount, 0, 0);
    out->reloadCount         = (int)InterlockedCompareExchange(&g_reloadCount, 0, 0);
    out->lastReloadEnabled   = (int)InterlockedCompareExchange(&g_lastReloadEnabled, 0, 0);
    out->inlineHookInstalled = (int)InterlockedCompareExchange(&g_inlineInstalled, 0, 0);
    out->rawPatchApplied     = (int)InterlockedCompareExchange(&g_rawPatchApplied, 0, 0);
    out->inlineHookCalls     = (unsigned long long)InterlockedCompareExchange64(&g_inlineHookCalls, 0, 0);
    out->iniCreateFileAVal   = g_iniCreateFileAVal;
    out->iniProfileApiVal    = g_iniProfileApiVal;
    out->rawPatchAddr        = g_lastRawPatchAddr;
    out->rawPatchLen         = g_lastRawPatchLen;
    out->sampleFnAddr        = (const void*)&BlackboxInternalFaultTargetAnchor;
    return 1;
}

extern "C" __declspec(dllexport) int BlackboxProbe_ApplyRawPatchToBuffer(void* targetAddr,
                                                                         unsigned len,
                                                                         unsigned char fillByte)
{
    return ApplyRawVirtualProtectPatch(targetAddr, len, fillByte);
}

extern "C" __declspec(dllexport) int BlackboxProbe_InstallInlineHookOnTarget(void* targetAddr,
                                                                             const unsigned char* expect,
                                                                             unsigned stolen)
{
    if (!g_host || !targetAddr || !expect || stolen < 14u) return 0;
    if (g_host->installInlineHook(targetAddr, (void*)&H_BlackboxTestTarget, (void**)&o_testTarget,
                                  expect, (size_t)stolen, "blackbox_probe test_target") != 0)
    {
        InterlockedExchange(&g_inlineInstalled, 1);
        return 1;
    }
    return 0;
}

extern "C" __declspec(dllexport) int BlackboxProbe_SampleAllSandboxApis(BlackboxSandboxSample* out)
{
    if (!out) return 0;
    srand(12345u);
    out->randVal = rand();

    unsigned rs = 0u;
    (void)rand_s(&rs);
    out->randSVal = rs;

    unsigned bc = 0u;
    (void)BCryptGenRandom(NULL, (PUCHAR)&bc, (ULONG)sizeof(bc), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    out->bcryptU32 = bc;

    unsigned rtl = 0u;
    (void)SystemFunction036(&rtl, (unsigned long)sizeof(rtl));
    out->rtlGenU32 = rtl;

    out->tick32 = (unsigned)GetTickCount();
    out->tick64 = (unsigned long long)GetTickCount64();

    LARGE_INTEGER qpc;
    qpc.QuadPart = 0;
    (void)QueryPerformanceCounter(&qpc);
    out->qpc = qpc.QuadPart;

    out->time32Val = (long long)_time32(NULL);
    out->time64Val = (long long)_time64(NULL);

    FILETIME ft = { 0, 0 };
    GetSystemTimeAsFileTime(&ft);
    out->fileTime64 = ((unsigned long long)ft.dwHighDateTime << 32) | (unsigned long long)ft.dwLowDateTime;

    FILETIME pft = { 0, 0 };
    GetSystemTimePreciseAsFileTime(&pft);
    out->preciseFileTime64 = ((unsigned long long)pft.dwHighDateTime << 32) | (unsigned long long)pft.dwLowDateTime;
    return 1;
}
