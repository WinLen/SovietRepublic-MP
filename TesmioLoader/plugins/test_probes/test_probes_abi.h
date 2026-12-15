// SPDX-License-Identifier: GPL-3.0-only
// Pure-C POD diagnostic and test-trigger ABI shared between coop_probe.dll,
// blackbox_probe.dll, republicmp_tests.exe, and SmokeDriver live E2E.
// Zero STL, zero CRT heap ownership across DLL boundaries.

#ifndef TESMIO_TEST_PROBES_ABI_H
#define TESMIO_TEST_PROBES_ABI_H

#include "../../src/tesmio_api.h"
#include "../../src/tesmio_coop_api.h"

#define COOP_PROBE_PLUGIN_ID           "coop_probe"
#define BLACKBOX_PROBE_PLUGIN_ID       "blackbox_probe"

// Verified SOVIET64.exe v1.2.0.9 (PE 0x6B05A574) shared hook & benign .text padding RVAs:
// - 0x32AEB0: SimStep(world) — also hooked by RepublicMP Determinism_Install() (20-byte prologue)
// - 0x1D6680: BldStepPrePost(world, bld, ...) — also hooked by RepublicMP TwoStates (17-byte prologue)
// - 0x1D5360: LivingTick(world, bld, ...) — also hooked by RepublicMP TwoStates (16-byte prologue)
// - 0x0221F1: 15-byte 0xCC INT3 inter-function alignment padding after 0x0221F0 RET inside .text
#define COOP_PROBE_SHARED_SIM_STEP_RVA 0x32AEB0u
#define COOP_PROBE_SHARED_BLD_STEP_RVA 0x1D6680u
#define BLACKBOX_PROBE_INLINE_RVA      0x1D5360u
#define BLACKBOX_PROBE_RAW_PATCH_RVA   0x0221F1u
#define BLACKBOX_PROBE_RAW_PATCH_LEN   8u

#define COOP_PROBE_CMD_ACCUMULATE         1u
#define COOP_PROBE_CMD_SANDBOX_ACCUMULATE 2u

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CoopProbeCmdPayload
{
    int      delta;
    unsigned tag;
} CoopProbeCmdPayload;

typedef struct CoopProbeSavedState
{
    unsigned           magic;
    unsigned           appliedCmdCount;
    unsigned long long accumulator;
    int                activeMultiplier;
    unsigned           reserved;
} CoopProbeSavedState;

typedef struct CoopProbeSandboxSample
{
    int                randVal;
    unsigned           bcryptU32;
    unsigned long long tick64;
    long long          qpc;
} CoopProbeSandboxSample;

typedef struct CoopProbeDiagSnapshot
{
    unsigned           structSize;
    int                initCount;
    int                startCount;
    int                reloadCount;
    int                lastReloadEnabled;
    int                coopServiceFound;
    int                coopRegistered;
    int                simStepHookInstalled;
    int                bldStepHookInstalled;
    unsigned long long simStepHookCalls;
    unsigned long long bldStepHookCalls;
    unsigned long long totalSharedHookCalls;
    int                iniHostConfigVal;
    int                iniCreateFileAVal;
    int                iniCreateFileWVal;
    int                iniFopenVal;
    int                iniAbsCreateFileAVal;
    int                iniProfileApiVal;
    int                resetCount;
    unsigned long long lastSessionSeed;
    int                lastIsCoop;
    int                lastGameMode;
    unsigned           appliedCmdCount;
    int                lastSenderRole;
    int                lastSenderStateIdx;
    unsigned           saveStateCalls;
    unsigned           loadStateCalls;
    unsigned           hashStateCalls;
    unsigned long long accumulator;
    unsigned long long currentHash;
    int                lastRandVal;
    unsigned           lastBcryptU32;
    unsigned long long lastTick64;
    long long          lastQpc;
} CoopProbeDiagSnapshot;

typedef struct BlackboxSandboxSample
{
    int                randVal;
    unsigned           randSVal;
    unsigned           bcryptU32;
    unsigned           rtlGenU32;
    unsigned           tick32;
    unsigned long long tick64;
    long long          qpc;
    long long          time32Val;
    long long          time64Val;
    unsigned long long fileTime64;
    unsigned long long preciseFileTime64;
} BlackboxSandboxSample;

typedef struct BlackboxProbeDiagSnapshot
{
    unsigned           structSize;
    int                initCount;
    int                startCount;
    int                reloadCount;
    int                lastReloadEnabled;
    int                inlineHookInstalled;
    int                rawPatchApplied;
    unsigned long long inlineHookCalls;
    int                iniCreateFileAVal;
    int                iniProfileApiVal;
    const void*        rawPatchAddr;
    unsigned           rawPatchLen;
    const void*        sampleFnAddr;
} BlackboxProbeDiagSnapshot;

typedef int  (*CoopProbeGetDiagSnapshotFn)(CoopProbeDiagSnapshot* out);
typedef void (*CoopProbeRereadIniNowFn)(void);
typedef int  (*CoopProbeBindCoopSyncNowFn)(void);
typedef int  (*CoopProbeTriggerCommandFn)(unsigned short cmdId, int delta, unsigned tag, const TsmCoopCmdMeta* meta);
typedef int  (*CoopProbeSampleSandboxApisFn)(CoopProbeSandboxSample* out);
typedef void (*CoopProbeSetDeliberateHashDivergenceFn)(unsigned long long xorMask);
typedef int  (*CoopProbeInstallTestHookFn)(void* target, const unsigned char* expect, unsigned stolen);

typedef int  (*BlackboxProbeGetDiagSnapshotFn)(BlackboxProbeDiagSnapshot* out);
typedef int  (*BlackboxProbeApplyRawPatchFn)(void* targetAddr, unsigned len, unsigned char fillByte);
typedef int  (*BlackboxProbeInstallTestHookFn)(void* targetAddr, const unsigned char* expect, unsigned stolen);
typedef int  (*BlackboxProbeSampleAllSandboxApisFn)(BlackboxSandboxSample* out);
typedef void (*BlackboxProbeRereadIniNowFn)(void);

#ifdef __cplusplus
}
#endif

#endif // TESMIO_TEST_PROBES_ABI_H
