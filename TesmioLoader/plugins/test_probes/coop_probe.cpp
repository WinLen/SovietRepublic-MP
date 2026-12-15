// SPDX-License-Identifier: GPL-3.0-only
// coop_probe.dll — Real compiled v1.2.0.9 Tier-1 + Tier-2 Companion Verification Plugin.
//
// Exercises:
//  1. Multi-plugin shared-RVA inline hook chaining alongside RepublicMP:
//     - 0x32AEB0 (SimStep, shared with Determinism_Install)
//     - 0x1D6680 (BldStepPrePost, 6-arg __fastcall shared with TwoStates_InstallEconHooks)
//  2. Multi-layer .ini configuration virtualization (H->configInt, CreateFileA relative &
//     absolute, CreateFileW, CRT fopen, and Win32 GetPrivateProfileIntA).
//  3. IAT Determinism-Sandbox imports (rand, BCryptGenRandom, GetTickCount64, QPC).
//  4. Full Tier-2 TSM_SERVICE_COOP_SYNC lifecycle (onSessionReset, onCommand,
//     saveState, loadState, hashState, sendCommand, simRandU32).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_probes_abi.h"

#pragma comment(lib, "bcrypt.lib")

static const TsmHost*           g_host       = NULL;
static const TsmCoopSyncApi_v1* g_coop       = NULL;
static CRITICAL_SECTION         g_stateLock;
static volatile LONG            g_lockReady  = 0;

static volatile LONG     g_initCount            = 0;
static volatile LONG     g_startCount           = 0;
static volatile LONG     g_reloadCount          = 0;
static volatile LONG     g_lastReloadEnabled    = 1;
static volatile LONG     g_coopServiceFound     = 0;
static volatile LONG     g_coopRegistered       = 0;
static volatile LONG     g_simStepHookInstalled = 0;
static volatile LONG     g_bldStepHookInstalled = 0;
static volatile LONGLONG g_simStepHookCalls     = 0;
static volatile LONGLONG g_bldStepHookCalls     = 0;
static volatile LONGLONG g_totalSharedHookCalls = 0;

static int                g_iniHostConfigVal    = -1;
static int                g_iniCreateFileAVal   = -1;
static int                g_iniCreateFileWVal   = -1;
static int                g_iniFopenVal         = -1;
static int                g_iniAbsCreateFileA   = -1;
static int                g_iniProfileApiVal    = -1;

static int                g_resetCount          = 0;
static unsigned long long g_lastSessionSeed     = 0ULL;
static int                g_lastIsCoop          = 0;
static int                g_lastGameMode        = 0;
static unsigned           g_appliedCmdCount     = 0u;
static int                g_lastSenderRole      = -1;
static int                g_lastSenderStateIdx  = -1;
static unsigned           g_saveStateCalls      = 0u;
static unsigned           g_loadStateCalls      = 0u;
static unsigned           g_hashStateCalls      = 0u;
static unsigned long long g_accumulator         = 0xC009000000000001ULL;
static unsigned long long g_poisonHashXor       = 0ULL;

static int                g_lastRandVal         = 0;
static unsigned           g_lastBcryptU32       = 0u;
static unsigned long long g_lastTick64          = 0ULL;
static long long          g_lastQpc             = 0LL;

// Verified SOVIET64.exe v1.2.0.9 prologues (matching Determinism & TwoStates):
static const unsigned char kSimStepExpect[20] = {
    0x48, 0x8B, 0xC4, 0x57, 0x48, 0x83, 0xEC, 0x60,
    0x48, 0x89, 0x58, 0x10, 0x48, 0x89, 0x68, 0x18,
    0x48, 0x89, 0x70, 0x20
};
static const unsigned char kBldStepPrePostExpect[17] = {
    0x40, 0x53, 0x57, 0x48, 0x81, 0xEC, 0xB8, 0x00,
    0x00, 0x00, 0x83, 0xB9, 0xD8, 0x05, 0x00, 0x00,
    0x00
};

typedef void    (__fastcall* SimStepFn)(__int64 world);
typedef __int64 (__fastcall* BldStep6ArgFn)(unsigned char* world, unsigned char* bld,
                                            ULONG_PTR a3, ULONG_PTR a4,
                                            ULONG_PTR a5, ULONG_PTR a6);
typedef __int64 (__fastcall* TestTarget6ArgFn)(__int64 a1, __int64 a2, __int64 a3,
                                               __int64 a4, __int64 a5, __int64 a6);

static SimStepFn        o_simStep    = NULL;
static BldStep6ArgFn    o_bldStep    = NULL;
static TestTarget6ArgFn o_testTarget = NULL;

static void EnsureProbeLock(void)
{
    if (InterlockedCompareExchange(&g_lockReady, 0, 0) == 2) return;
    if (InterlockedCompareExchange(&g_lockReady, 1, 0) == 0)
    {
        InitializeCriticalSection(&g_stateLock);
        InterlockedExchange(&g_lockReady, 2);
    }
    else
    {
        while (InterlockedCompareExchange(&g_lockReady, 0, 0) != 2)
        {
            SwitchToThread();
        }
    }
}

static int ParseIniKeyFromBytes(const char* text, size_t len, const char* key, int fallback)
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

static int ReadIniViaCreateFileA(const char* path, const char* key, int fallback)
{
    HANDLE h = CreateFileA(path, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return fallback;
    char buf[4096];
    DWORD got = 0;
    BOOL ok = ReadFile(h, buf, (DWORD)(sizeof(buf) - 1u), &got, NULL);
    CloseHandle(h);
    if (!ok || got == 0) return fallback;
    buf[got] = '\0';
    return ParseIniKeyFromBytes(buf, (size_t)got, key, fallback);
}

static int ReadIniViaCreateFileW(const wchar_t* path, const char* key, int fallback)
{
    HANDLE h = CreateFileW(path, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return fallback;
    char buf[4096];
    DWORD got = 0;
    BOOL ok = ReadFile(h, buf, (DWORD)(sizeof(buf) - 1u), &got, NULL);
    CloseHandle(h);
    if (!ok || got == 0) return fallback;
    buf[got] = '\0';
    return ParseIniKeyFromBytes(buf, (size_t)got, key, fallback);
}

static int ReadIniViaFopen(const char* path, const char* key, int fallback)
{
    FILE* f = fopen(path, "rb");
    if (!f) return fallback;
    char buf[4096];
    size_t got = fread(buf, 1u, sizeof(buf) - 1u, f);
    fclose(f);
    if (got == 0) return fallback;
    buf[got] = '\0';
    return ParseIniKeyFromBytes(buf, got, key, fallback);
}

static void ReadAllIniLayersLocked(void)
{
    if (!g_host) return;
    g_iniHostConfigVal = g_host->configInt("plugins\\coop_probe.ini", "coop_probe", "multiplier", -1);

    char absPath[MAX_PATH * 2];
    absPath[0] = '\0';
    if (g_host->baseDir && g_host->baseDir[0])
    {
        _snprintf_s(absPath, sizeof(absPath), _TRUNCATE, "%s\\plugins\\coop_probe.ini", g_host->baseDir);
    }

    int relVal = ReadIniViaCreateFileA("plugins\\coop_probe.ini", "multiplier", -999999);
    g_iniAbsCreateFileA = absPath[0] ? ReadIniViaCreateFileA(absPath, "multiplier", -1) : -1;
    g_iniCreateFileAVal = (relVal != -999999) ? relVal : g_iniAbsCreateFileA;

    if (absPath[0])
    {
        wchar_t widePath[MAX_PATH * 2];
        widePath[0] = L'\0';
        MultiByteToWideChar(CP_UTF8, 0, absPath, -1, widePath, (int)(sizeof(widePath) / sizeof(widePath[0])));
        g_iniCreateFileWVal = ReadIniViaCreateFileW(widePath, "multiplier", -1);
        g_iniFopenVal       = ReadIniViaFopen(absPath, "multiplier", -1);
        g_iniProfileApiVal  = (int)GetPrivateProfileIntA("coop_probe", "multiplier", -1, absPath);
    }
}

static void SampleSandboxOnce(CoopProbeSandboxSample* out)
{
    int r = rand();
    unsigned bc = 0u;
    (void)BCryptGenRandom(NULL, (PUCHAR)&bc, (ULONG)sizeof(bc), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    unsigned long long t64 = GetTickCount64();
    LARGE_INTEGER qpc;
    qpc.QuadPart = 0;
    (void)QueryPerformanceCounter(&qpc);
    if (out)
    {
        out->randVal   = r;
        out->bcryptU32 = bc;
        out->tick64    = t64;
        out->qpc       = qpc.QuadPart;
    }
}

static unsigned long long ComputeInternalHashLocked(void)
{
    unsigned long long h = 14695981039346656037ULL;
    const unsigned mult = (unsigned)(g_iniCreateFileAVal > 0 ? g_iniCreateFileAVal : 0);
    h ^= g_accumulator;
    h *= 1099511628211ULL;
    h ^= (unsigned long long)g_appliedCmdCount;
    h *= 1099511628211ULL;
    h ^= (unsigned long long)mult;
    h *= 1099511628211ULL;
    h ^= g_poisonHashXor;
    return h;
}

static void __fastcall H_SharedSimStep(__int64 world)
{
    InterlockedIncrement64(&g_simStepHookCalls);
    InterlockedIncrement64(&g_totalSharedHookCalls);
    if (o_simStep) o_simStep(world);
}

static __int64 __fastcall H_SharedBldStepPrePost(unsigned char* world, unsigned char* bld,
                                                 ULONG_PTR a3, ULONG_PTR a4,
                                                 ULONG_PTR a5, ULONG_PTR a6)
{
    InterlockedIncrement64(&g_bldStepHookCalls);
    InterlockedIncrement64(&g_totalSharedHookCalls);
    return o_bldStep ? o_bldStep(world, bld, a3, a4, a5, a6) : 0;
}

static __int64 __fastcall H_TestTarget6Arg(__int64 a1, __int64 a2, __int64 a3,
                                           __int64 a4, __int64 a5, __int64 a6)
{
    InterlockedIncrement64(&g_totalSharedHookCalls);
    const int mult = (g_iniCreateFileAVal > 0) ? g_iniCreateFileAVal : 1;
    const __int64 inner = o_testTarget ? o_testTarget(a1, a2, a3, a4, a5, a6) : 0;
    return inner + (__int64)mult;
}

// ---- Tier-2 TSM_SERVICE_COOP_SYNC callbacks ------------------------------

static void CoopProbe_OnSessionReset(unsigned long long sessionSeed, int isCoop, int gameMode)
{
    EnsureProbeLock();
    EnterCriticalSection(&g_stateLock);
    ++g_resetCount;
    g_lastSessionSeed = sessionSeed;
    g_lastIsCoop      = isCoop;
    g_lastGameMode    = gameMode;
    ReadAllIniLayersLocked();
    const unsigned long long mult = (unsigned long long)(g_iniCreateFileAVal > 0 ? g_iniCreateFileAVal : 1);
    g_accumulator     = ((sessionSeed ^ 0xC00990BE5EED1234ULL) * 1315423911ULL) + mult;
    g_appliedCmdCount = 0u;
    g_poisonHashXor   = 0ULL;
    LeaveCriticalSection(&g_stateLock);
}

static void CoopProbe_OnCommand(int senderRole, int senderStateIdx, unsigned short cmdId,
                                const void* payload, unsigned payloadLen)
{
    if (!payload || payloadLen != sizeof(CoopProbeCmdPayload)) return;
    CoopProbeCmdPayload pkt;
    memcpy(&pkt, payload, sizeof(pkt));

    unsigned simDraw = 0u;
    if (g_coop && g_coop->simRandU32)
    {
        simDraw = g_coop->simRandU32(COOP_PROBE_PLUGIN_ID, pkt.tag);
    }

    CoopProbeSandboxSample sb = { 0, 0u, 0ULL, 0LL };
    SampleSandboxOnce(&sb);

    EnsureProbeLock();
    EnterCriticalSection(&g_stateLock);
    g_lastSenderRole     = senderRole;
    g_lastSenderStateIdx = senderStateIdx;
    g_lastRandVal        = sb.randVal;
    g_lastBcryptU32      = sb.bcryptU32;
    g_lastTick64         = sb.tick64;
    g_lastQpc            = sb.qpc;

    const unsigned long long factor = (unsigned long long)(g_iniCreateFileAVal > 0 ? g_iniCreateFileAVal : 1);
    const unsigned long long signedDelta = (unsigned long long)(long long)pkt.delta;
    if (cmdId == COOP_PROBE_CMD_ACCUMULATE)
    {
        g_accumulator = (g_accumulator * factor + signedDelta) ^
                        ((unsigned long long)simDraw | ((unsigned long long)(unsigned)(senderStateIdx & 0xFF) << 32));
        ++g_appliedCmdCount;
    }
    else if (cmdId == COOP_PROBE_CMD_SANDBOX_ACCUMULATE)
    {
        const unsigned long long sbFold =
            ((unsigned long long)(unsigned)sb.randVal) ^
            ((unsigned long long)sb.bcryptU32 << 17) ^
            (sb.tick64 * 2654435761ULL) ^
            ((unsigned long long)sb.qpc * 11400714819323198485ULL);
        g_accumulator = (g_accumulator * factor + signedDelta) ^ (unsigned long long)simDraw ^ sbFold;
        ++g_appliedCmdCount;
    }
    LeaveCriticalSection(&g_stateLock);
}

static unsigned CoopProbe_SaveState(void* outBuf, unsigned maxLen)
{
    EnsureProbeLock();
    EnterCriticalSection(&g_stateLock);
    ++g_saveStateCalls;
    if (!outBuf || maxLen < sizeof(CoopProbeSavedState))
    {
        LeaveCriticalSection(&g_stateLock);
        return 0u;
    }
    CoopProbeSavedState st;
    st.magic            = 0x50524231u; // "1BRP"
    st.appliedCmdCount  = g_appliedCmdCount;
    st.accumulator      = g_accumulator;
    st.activeMultiplier = g_iniCreateFileAVal;
    st.reserved         = 0u;
    memcpy(outBuf, &st, sizeof(st));
    LeaveCriticalSection(&g_stateLock);
    return (unsigned)sizeof(st);
}

static int CoopProbe_LoadState(const void* buf, unsigned len)
{
    if (!buf || len != sizeof(CoopProbeSavedState)) return 0;
    CoopProbeSavedState st;
    memcpy(&st, buf, sizeof(st));
    if (st.magic != 0x50524231u) return 0;

    EnsureProbeLock();
    EnterCriticalSection(&g_stateLock);
    ++g_loadStateCalls;
    g_appliedCmdCount = st.appliedCmdCount;
    g_accumulator     = st.accumulator;
    LeaveCriticalSection(&g_stateLock);
    return 1;
}

static unsigned long long CoopProbe_HashState(void)
{
    EnsureProbeLock();
    EnterCriticalSection(&g_stateLock);
    ++g_hashStateCalls;
    const unsigned long long h = ComputeInternalHashLocked();
    LeaveCriticalSection(&g_stateLock);
    return h;
}

static const TsmCoopPluginCallbacks_v1 kCoopCallbacks = {
    (unsigned)sizeof(TsmCoopPluginCallbacks_v1),
    COOP_PROBE_PLUGIN_ID,
    1u,
    &CoopProbe_OnSessionReset,
    &CoopProbe_OnCommand,
    &CoopProbe_SaveState,
    &CoopProbe_LoadState,
    &CoopProbe_HashState
};

// ---- Standard TesmioLoader Plugin Exports --------------------------------

extern "C" __declspec(dllexport) unsigned TsmPluginApiVersion(void)
{
    return TSM_API_VERSION;
}

extern "C" __declspec(dllexport) int TsmPluginInit(const TsmHost* host, TsmPluginInfo* info)
{
    if (!host || !info) return 1;
    EnsureProbeLock();
    g_host = host;
    info->name    = COOP_PROBE_PLUGIN_ID;
    info->version = "1.0.0";
    InterlockedIncrement(&g_initCount);

    EnterCriticalSection(&g_stateLock);
    ReadAllIniLayersLocked();
    LeaveCriticalSection(&g_stateLock);
    if (g_host->log)
    {
        g_host->log("coop_probe  init (mult cfg=%d cfA=%d prof=%d)",
                    g_iniHostConfigVal, g_iniCreateFileAVal, g_iniProfileApiVal);
    }
    return 0;
}

static int TryBindAndRegisterCoopSync(void)
{
    if (!g_host || !g_host->consume) return 0;
    if (!g_coop)
    {
        g_coop = (const TsmCoopSyncApi_v1*)g_host->consume(TSM_SERVICE_COOP_SYNC, TSM_COOP_SYNC_VERSION);
    }
    if (g_coop && g_coop->structSize >= sizeof(TsmCoopSyncApi_v1) && g_coop->registerPlugin)
    {
        InterlockedExchange(&g_coopServiceFound, 1);
        if (InterlockedCompareExchange(&g_coopRegistered, 0, 0) == 0)
        {
            if (g_coop->registerPlugin(&kCoopCallbacks) != 0)
            {
                InterlockedExchange(&g_coopRegistered, 1);
            }
        }
    }
    return (int)InterlockedCompareExchange(&g_coopRegistered, 0, 0);
}

extern "C" __declspec(dllexport) int TsmPluginStart(void)
{
    if (!g_host) return 1;
    EnsureProbeLock();
    InterlockedIncrement(&g_startCount);

    EnterCriticalSection(&g_stateLock);
    ReadAllIniLayersLocked();
    LeaveCriticalSection(&g_stateLock);

    (void)TryBindAndRegisterCoopSync();

    const int wantEngineHooks = g_host->configInt("plugins\\coop_probe.ini", "coop_probe", "hook_engine", 1);
    if (wantEngineHooks != 0 && g_host->exeBase != NULL && g_host->exeSize >= 0x900000u)
    {
        if (InterlockedCompareExchange(&g_simStepHookInstalled, 0, 0) == 0)
        {
            if (g_host->installInlineHook(g_host->exeBase + COOP_PROBE_SHARED_SIM_STEP_RVA,
                                          (void*)&H_SharedSimStep,
                                          (void**)&o_simStep,
                                          kSimStepExpect,
                                          sizeof(kSimStepExpect),
                                          "coop_probe shared sim_step") != 0)
            {
                InterlockedExchange(&g_simStepHookInstalled, 1);
            }
        }
        if (InterlockedCompareExchange(&g_bldStepHookInstalled, 0, 0) == 0)
        {
            if (g_host->installInlineHook(g_host->exeBase + COOP_PROBE_SHARED_BLD_STEP_RVA,
                                          (void*)&H_SharedBldStepPrePost,
                                          (void**)&o_bldStep,
                                          kBldStepPrePostExpect,
                                          sizeof(kBldStepPrePostExpect),
                                          "coop_probe shared bld_step_pre_post") != 0)
            {
                InterlockedExchange(&g_bldStepHookInstalled, 1);
            }
        }
    }

    if (g_host->log)
    {
        g_host->log("coop_probe  start (coopSvc=%ld reg=%ld simHook=%ld bldHook=%ld mult=%d)",
                    (long)InterlockedCompareExchange(&g_coopServiceFound, 0, 0),
                    (long)InterlockedCompareExchange(&g_coopRegistered, 0, 0),
                    (long)InterlockedCompareExchange(&g_simStepHookInstalled, 0, 0),
                    (long)InterlockedCompareExchange(&g_bldStepHookInstalled, 0, 0),
                    g_iniCreateFileAVal);
    }
    return 0;
}

extern "C" __declspec(dllexport) void TsmPluginReload(int enabled)
{
    EnsureProbeLock();
    InterlockedIncrement(&g_reloadCount);
    InterlockedExchange(&g_lastReloadEnabled, enabled);
    if (enabled != 0)
    {
        EnterCriticalSection(&g_stateLock);
        ReadAllIniLayersLocked();
        LeaveCriticalSection(&g_stateLock);
        (void)TryBindAndRegisterCoopSync();
    }
    if (g_host && g_host->log)
    {
        g_host->log("coop_probe  reload (enabled=%d mult cfg=%d cfA=%d prof=%d)",
                    enabled, g_iniHostConfigVal, g_iniCreateFileAVal, g_iniProfileApiVal);
    }
}

// ---- Diagnostic & Unit/E2E Test Exports ----------------------------------

extern "C" __declspec(dllexport) void CoopProbe_RereadIniNow(void)
{
    EnsureProbeLock();
    EnterCriticalSection(&g_stateLock);
    ReadAllIniLayersLocked();
    LeaveCriticalSection(&g_stateLock);
}

extern "C" __declspec(dllexport) int CoopProbe_BindCoopSyncNow(void)
{
    return TryBindAndRegisterCoopSync();
}

extern "C" __declspec(dllexport) int CoopProbe_GetDiagSnapshot(CoopProbeDiagSnapshot* out)
{
    if (!out || out->structSize < sizeof(CoopProbeDiagSnapshot)) return 0;
    EnsureProbeLock();
    EnterCriticalSection(&g_stateLock);
    out->initCount            = (int)InterlockedCompareExchange(&g_initCount, 0, 0);
    out->startCount           = (int)InterlockedCompareExchange(&g_startCount, 0, 0);
    out->reloadCount          = (int)InterlockedCompareExchange(&g_reloadCount, 0, 0);
    out->lastReloadEnabled    = (int)InterlockedCompareExchange(&g_lastReloadEnabled, 0, 0);
    out->coopServiceFound     = (int)InterlockedCompareExchange(&g_coopServiceFound, 0, 0);
    out->coopRegistered       = (int)InterlockedCompareExchange(&g_coopRegistered, 0, 0);
    out->simStepHookInstalled = (int)InterlockedCompareExchange(&g_simStepHookInstalled, 0, 0);
    out->bldStepHookInstalled = (int)InterlockedCompareExchange(&g_bldStepHookInstalled, 0, 0);
    out->simStepHookCalls     = (unsigned long long)InterlockedCompareExchange64(&g_simStepHookCalls, 0, 0);
    out->bldStepHookCalls     = (unsigned long long)InterlockedCompareExchange64(&g_bldStepHookCalls, 0, 0);
    out->totalSharedHookCalls = (unsigned long long)InterlockedCompareExchange64(&g_totalSharedHookCalls, 0, 0);
    out->iniHostConfigVal     = g_iniHostConfigVal;
    out->iniCreateFileAVal    = g_iniCreateFileAVal;
    out->iniCreateFileWVal    = g_iniCreateFileWVal;
    out->iniFopenVal          = g_iniFopenVal;
    out->iniAbsCreateFileAVal = g_iniAbsCreateFileA;
    out->iniProfileApiVal     = g_iniProfileApiVal;
    out->resetCount           = g_resetCount;
    out->lastSessionSeed      = g_lastSessionSeed;
    out->lastIsCoop           = g_lastIsCoop;
    out->lastGameMode         = g_lastGameMode;
    out->appliedCmdCount      = g_appliedCmdCount;
    out->lastSenderRole       = g_lastSenderRole;
    out->lastSenderStateIdx   = g_lastSenderStateIdx;
    out->saveStateCalls       = g_saveStateCalls;
    out->loadStateCalls       = g_loadStateCalls;
    out->hashStateCalls       = g_hashStateCalls;
    out->accumulator          = g_accumulator;
    out->currentHash          = ComputeInternalHashLocked();
    out->lastRandVal          = g_lastRandVal;
    out->lastBcryptU32        = g_lastBcryptU32;
    out->lastTick64           = g_lastTick64;
    out->lastQpc              = g_lastQpc;
    LeaveCriticalSection(&g_stateLock);
    return 1;
}

extern "C" __declspec(dllexport) int CoopProbe_TriggerCommand(unsigned short cmdId, int delta,
                                                              unsigned tag, const TsmCoopCmdMeta* meta)
{
    if (!g_coop) (void)TryBindAndRegisterCoopSync();
    if (!g_coop || !g_coop->sendCommand) return 0;
    CoopProbeCmdPayload pkt;
    pkt.delta = delta;
    pkt.tag   = tag;
    return g_coop->sendCommand(COOP_PROBE_PLUGIN_ID, cmdId, &pkt, (unsigned)sizeof(pkt), meta);
}

extern "C" __declspec(dllexport) int CoopProbe_SampleSandboxApis(CoopProbeSandboxSample* out)
{
    if (!out) return 0;
    SampleSandboxOnce(out);
    return 1;
}

extern "C" __declspec(dllexport) void CoopProbe_SetDeliberateHashDivergence(unsigned long long xorMask)
{
    EnsureProbeLock();
    EnterCriticalSection(&g_stateLock);
    g_poisonHashXor = xorMask;
    LeaveCriticalSection(&g_stateLock);
}

extern "C" __declspec(dllexport) int CoopProbe_InstallTestHookOnTarget(void* target,
                                                                       const unsigned char* expect,
                                                                       unsigned stolen)
{
    if (!g_host || !target || !expect || stolen < 14u) return 0;
    return g_host->installInlineHook(target, (void*)&H_TestTarget6Arg, (void**)&o_testTarget,
                                     expect, (size_t)stolen, "coop_probe test_target");
}

BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(mod);
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        if (InterlockedCompareExchange(&g_lockReady, 0, 2) == 2)
        {
            DeleteCriticalSection(&g_stateLock);
        }
    }
    return TRUE;
}
