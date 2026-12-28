// SPDX-License-Identifier: GPL-3.0-only
// Comprehensive diagnostic logger for RepublicMP.
// Writes <GameDir>\RepublicMP_Diagnostics.log (and backs up the previous run to
// <GameDir>\RepublicMP_Diagnostics.prev.log), captures all Logf/UiLog/DebugLog
// output, periodic session/lockstep/SteamP2P telemetry, and crash stack traces.
#pragma once

#include "tesmio_plugin.h"
#include <stdint.h>
#include <vector>

// Wraps TsmHost so every H->log (Logf) call across all modules is also written
// to RepublicMP_Diagnostics.log with millisecond timestamps and Thread IDs.
void DiagLog_CopyHostBounded(const TsmHost* origHost, TsmHost* outHost);
const TsmHost* DiagLog_InitAndWrapHost(const TsmHost* origHost);

// Logs system, module bases, PE timestamp, version, and CRC32 after hooks install.
void DiagLog_LogStartupSummary(void);

// Writes a formatted line to RepublicMP_Diagnostics.log.
void DiagLog_Printf(const char* category, const char* fmt, ...);

// Flushes any buffered diagnostic log lines to disk immediately.
void DiagLog_Flush(void);
// Crash/exit-safe flush: uses TryEnterCriticalSection to avoid blocking on a frozen or loader-locked owner.
bool DiagLog_FlushCrashSafe(void);
// Writes an idempotent "=== RepublicMP Diagnostics Shutting Down ===" marker (unless a fatal crash was logged) and flushes crash-safely.
void DiagLog_WriteCleanShutdownMarker(void);
void DiagLog_BeginProcessShutdown(void);
bool DiagLog_TryClaimPreExitTeardown(volatile LONG* gate);
bool DiagLog_IsLoaderLockHeldByCurrentThread(void);
void DiagLog_OnProcessDetach(bool dynamicUnload);
bool DiagLog_IsProcessShuttingDown(void);
bool DiagLog_IsAddressInSelfModule(const void* addr);
bool DiagLog_ShouldIgnoreShutdownException(bool shuttingDown, bool inSelfModule);

// Optional test sink observing DiagLog_Printf and DiagLog_CrashPrintf output (category, body).
typedef void (*DiagLogPrintfTestSinkFn)(const char* category, const char* body, void* ctx);
void DiagLog_SetPrintfTestSinkForTest(DiagLogPrintfTestSinkFn sink, void* ctx);
long DiagLog_GetVehLogCountForTest(void);
void DiagLog_SetFrameThreadIdForTest(unsigned long tid);
void DiagLog_ResetCrashStateForTest(void);
bool DiagLog_OpenTestFileForTest(const char* path);
void DiagLog_CloseTestFileForTest(void);
void DiagLog_GetFlushStatsForTest(uint64_t* outWriteCalls, uint64_t* outFlushCalls, size_t* outBufferedBytes);
void DiagLog_ResetFlushStatsForTest(void);
void DiagLog_SetTestTickMsForTest(uint64_t tickMs);
bool DiagLog_RunCrashFlushUnderContentionForTest(const char* body, bool* outFlushAcquired);
void DiagLog_SetCrashCopyPathsForTest(const char* gameDir, const char* diagFilePath);

// Called every frame from SaveSync_Tick() to record state transitions and
// periodic 5-second session/lockstep/SteamP2P telemetry snapshots.
void DiagLog_FrameTick(void);

// Suppresses VectoredExceptionHandler crash logging inside guarded __try/__except probes.
void DiagLog_BeginSafeSeh(void);
void DiagLog_EndSafeSeh(void);
int  DiagLog_GetSafeSehDepthForTest(void);
extern "C" __declspec(dllexport) int DiagLog_IsInSafeSeh(void);

// Lock-free, allocation-free third-party user plugin crash attribution formatter (VEH-safe).
bool DiagLog_FormatThirdPartyPluginFault(const void* exceptionAddr, char* outLine, size_t outCap);

// Lock-free positive page cache for low (<1 TB) pointer probes in IsPointerLikeX64().
bool SafeMem_IsLowPtrValidCached(uint64_t v);
void SafeMem_InvalidatePointerCache(void);

// Remote client log upload to Host (<GameDir>\RemoteLogs\<Reason>_P<Slot>_<YYYYMMDD_HHMMSS_mmm_seq>\)
void DiagLog_FormatLocalPeerIdentity(char* outTag, size_t outCap, const char* fallbackTag,
                                     bool ignoreDefaultHostLanName);
bool DiagLog_BuildClientLogBundle(std::vector<unsigned char>& outPayload, const char* reason);
bool DiagLog_BuildClientLogBundleForDir(const char* gameDir, const char* baseDir,
                                        std::vector<unsigned char>& outPayload, const char* reason);
bool DiagLog_SaveRemoteClientLogBundleToDir(const char* gameDir, const void* data, size_t size,
                                            int playerSlot, char* outSessionDir = nullptr,
                                            size_t outSessionDirCap = 0);
bool DiagLog_SaveRemoteClientLogBundleEx(const void* data, size_t size, int playerSlot);
bool DiagLog_SaveRemoteClientLogBundle(const void* data, size_t size);
bool DiagLog_IsSafeRemoteLogFileName(const char* name);
bool DiagLog_HasPrevCrashOrDesyncLog(void);
bool DiagLog_ConsumeFreshPrevCrashForPeer(const char* gameDir, const char* baseDir);
bool DiagLog_DetectPrevCrashOrDesync(void);
constexpr unsigned int DIAG_PREV_CRASH_LAST_FILE          = 1u << 0;
constexpr unsigned int DIAG_PREV_CRASH_DIAG_PREV          = 1u << 1;
constexpr unsigned int DIAG_PREV_CRASH_LOADER_PREV        = 1u << 2;
constexpr unsigned int DIAG_PREV_CRASH_SOURCE_LOADER_PREV = DIAG_PREV_CRASH_LOADER_PREV;
constexpr unsigned int DIAG_PREV_DESYNC_DIAG_PREV         = 1u << 3;
constexpr unsigned int DIAG_PREV_CRASH_ONLY_MASK   =
    DIAG_PREV_CRASH_LAST_FILE | DIAG_PREV_CRASH_DIAG_PREV | DIAG_PREV_CRASH_LOADER_PREV;
unsigned int DiagLog_DetectPrevCrashFlagsForDir(const char* gameDir, const char* baseDir);
bool DiagLog_TryStatPrevCrashFile(const char* gameDir, const char* baseDir, unsigned int flagBit,
                                  char* outPath, size_t outPathCap, uint64_t* outWriteTime);
uint64_t DiagLog_ComputePrevCrashFingerprintForFlags(const char* gameDir, const char* baseDir, unsigned int flags);
bool DiagLog_MarkerHasFingerprint(const char* markerPath, uint64_t fp);
void DiagLog_MarkerRecordFingerprint(const char* markerPath, uint64_t fp);
const char* DiagLog_GetGameDir(void);
const char* DiagLog_GetLoaderBaseDir(void);
void DiagLog_ReadFileTail(const char* fullPath, size_t maxBytes, std::vector<unsigned char>& outBuf);

// Vehicle synchronization & DLC protection telemetry
struct VehicleSyncDiagStats {
    uint64_t purchasesAttempted;
    uint64_t purchasesMade;
    uint64_t purchasesBlockedDlc;
    uint64_t purchasesBlockedMod;
    uint64_t purchasesBlockedMoneyOrDepot;
    uint64_t scriptNameRemapped;
    uint64_t scriptNameResolveFails;
    uint64_t vehiclesSold;
    uint32_t countRoad;
    uint32_t countRail;
    uint32_t countWater;
    uint32_t countAir;
    uint32_t countSpecial;
};

void Purchase_GetDiagStats(VehicleSyncDiagStats* outStats);
void Purchase_RecordDiagSale(unsigned cat);
void Purchase_ResetDiagStatsForTest();

// Lightweight lock-free QPC performance telemetry aggregated per HEARTBT window.
enum DiagPerfBucket {
    DIAG_PERF_WAIT_RENDER = 0,
    DIAG_PERF_EARLY,
    DIAG_PERF_LATE,
    DIAG_PERF_HELD,
    DIAG_PERF_STATE_HASH,
    DIAG_PERF_TS_STEP,
    DIAG_PERF_TS_ECON_HOOK,
    DIAG_PERF_UI_ROUTINE,
    DIAG_PERF_TS_UI,
    DIAG_PERF_PRESENT_HOOK,
    DIAG_PERF_PRESENT_SWAP,
    DIAG_PERF_VIRTUAL_QUERY,
    DIAG_PERF_INTERFRAME_GAP,
    DIAG_PERF_PREPARE_NATIVE,
    DIAG_PERF_PREPARE_MOD,
    DIAG_PERF_BEFORE_AFTER_EARLY,
    DIAG_PERF_PRIVATE_LATE,
    DIAG_PERF_UI_SWITCHES,
    DIAG_PERF_MALLOC_ZERO,
    DIAG_PERF_BUCKET_COUNT
};

struct DiagPerfBucketReport {
    int64_t count;
    double totalMs;
    double avgMs;
    double maxMs;
};

struct DiagPerfSnapshot {
    DiagPerfBucketReport buckets[DIAG_PERF_BUCKET_COUNT];
    int64_t mallocCalls;
    int64_t mallocBytes;
    double winTimerResMs;
    bool windowFocused;
};

int64_t DiagPerf_Now(void);
void DiagPerf_Record(DiagPerfBucket bucket, int64_t qpcDelta);
void DiagPerf_RecordBatch(DiagPerfBucket bucket, int64_t count, int64_t totalQpcTicks, int64_t maxQpcTicks);
void DiagPerf_RecordVirtualQuery(int64_t qpcDelta);
void DiagPerf_RecordMalloc(size_t bytes);
void DiagPerf_RecordMallocBatch(int64_t calls, int64_t bytes);
void DiagPerf_TakeSnapshot(DiagPerfSnapshot* out);
void DiagLog_FormatPerfMainLine(const DiagPerfSnapshot& ps, char* out, size_t outSize);
void DiagLog_FormatPerfRndLine(const DiagPerfSnapshot& ps, bool p2pConn, bool p2pRelay, int32_t p2pSendQ,
                               char* out, size_t outSize);
double DiagLog_QueryTimerResolutionMs(void);

