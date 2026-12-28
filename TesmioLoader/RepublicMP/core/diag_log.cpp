// SPDX-License-Identifier: GPL-3.0-only
// See diag_log.h.
#include "diag_log.h"
#include "plugin_conflict.h"
#include "safe_mem.h"
#include "version.h"
#include "../session/save_sync.h"
#include "../session/two_states.h"
#include "../session/mod_sync.h"
#include "../session/updater.h"
#include "../determinism/determinism.h"
#include "../determinism/held_frame.h"
#include "../determinism/state_hash.h"
#include "../lockstep/lockstep_net.h"
#include "../transport/lan_discovery.h"
#include "../transport/steam_p2p.h"
#include "../world_sync/buildings/build_sync.h"
#include "../world_sync/networks/road_sync.h"
#include "../world_sync/terrain/terrain_sync.h"
#include "../world_sync/vehicles/vehicle_soft_sync.h"
#include "../third_party/miniz/miniz.h"
#include "../ui/lang.h"
#include "../game/window_focus.h"

#include <windows.h>
#include <intrin.h>
#include <atomic>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

static INIT_ONCE g_diagLockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_diagLock;
static HANDLE g_hDiagFile = INVALID_HANDLE_VALUE;
static char g_diagFilePath[MAX_PATH] = "";
static char g_gameDir[MAX_PATH] = "";
static const TsmHost* g_origHost = nullptr;
static TsmHost g_wrappedHost = {};
static PVOID g_vehHandle = nullptr;
static LPTOP_LEVEL_EXCEPTION_FILTER g_prevUef = nullptr;
static std::terminate_handler g_prevTerminate = nullptr;
static volatile LONG g_fatalHooksInstalled = 0;
static volatile LONG g_inProcessDetach = 0;
static thread_local int t_safeSehDepth = 0;

static_assert(sizeof(LPTOP_LEVEL_EXCEPTION_FILTER) == sizeof(PVOID) &&
              sizeof(std::terminate_handler) == sizeof(PVOID),
              "Crash handler pointers must fit in atomic PVOID slots on x64");

void DiagLog_BeginSafeSeh(void)
{
    ++t_safeSehDepth;
}

void DiagLog_EndSafeSeh(void)
{
    if (t_safeSehDepth > 0) --t_safeSehDepth;
}

int DiagLog_GetSafeSehDepthForTest(void)
{
    return t_safeSehDepth;
}

extern "C" __declspec(dllexport) int DiagLog_IsInSafeSeh(void)
{
    return t_safeSehDepth > 0 ? 1 : 0;
}

static void EnsureDiagLock()
{
    TsmEnsureCriticalSection(&g_diagLockOnce, &g_diagLock);
}

struct DiagPerfBucketCounters {
    volatile LONG64 totalTicks;
    volatile LONG64 count;
    volatile LONG64 maxTicks;
};

static DiagPerfBucketCounters g_perfBuckets[DIAG_PERF_BUCKET_COUNT] = {};
static volatile LONG64 g_perfMallocCalls = 0;
static volatile LONG64 g_perfMallocBytes = 0;
static LARGE_INTEGER g_perfFreq = {};

static double GetPerfFreqHz()
{
    if (g_perfFreq.QuadPart <= 0) {
        QueryPerformanceFrequency(&g_perfFreq);
    }
    return g_perfFreq.QuadPart > 0 ? (double)g_perfFreq.QuadPart : 10000000.0;
}

static void AtomicMax64(volatile LONG64* target, LONG64 val)
{
    LONG64 cur = *target;
    while (val > cur) {
        LONG64 prev = InterlockedCompareExchange64(target, val, cur);
        if (prev == cur) break;
        cur = prev;
    }
}

int64_t DiagPerf_Now(void)
{
    LARGE_INTEGER li = {};
    QueryPerformanceCounter(&li);
    return (int64_t)li.QuadPart;
}

void DiagPerf_RecordBatch(DiagPerfBucket bucket, int64_t count, int64_t totalQpcTicks, int64_t maxQpcTicks)
{
    const int idx = (int)bucket;
    if (idx < 0 || idx >= DIAG_PERF_BUCKET_COUNT || count <= 0) return;
    if (totalQpcTicks < 0) totalQpcTicks = 0;
    if (maxQpcTicks < 0) maxQpcTicks = 0;
    DiagPerfBucketCounters& b = g_perfBuckets[idx];
    InterlockedAdd64(&b.totalTicks, (LONG64)totalQpcTicks);
    InterlockedAdd64(&b.count, (LONG64)count);
    AtomicMax64(&b.maxTicks, (LONG64)maxQpcTicks);
}

void DiagPerf_Record(DiagPerfBucket bucket, int64_t qpcDelta)
{
    DiagPerf_RecordBatch(bucket, 1, qpcDelta, qpcDelta);
}

void DiagPerf_RecordVirtualQuery(int64_t qpcDelta)
{
    DiagPerf_Record(DIAG_PERF_VIRTUAL_QUERY, qpcDelta);
}

static volatile LONG64 g_ptrValidPageCache[4096] = {};
static volatile LONG g_ptrCacheGen = 1;

void SafeMem_InvalidatePointerCache(void)
{
    const LONG nextGen = InterlockedIncrement(&g_ptrCacheGen);
    if (nextGen <= 0) {
        InterlockedExchange(&g_ptrCacheGen, 1);
        for (int i = 0; i < 4096; ++i) {
            InterlockedExchange64(&g_ptrValidPageCache[i], 0);
        }
    }
}

bool SafeMem_IsLowPtrValidCached(uint64_t v)
{
    if (v < 0x00100000ULL || (v & 7u) != 0u) {
        return false;
    }
    const uint32_t pageKey = static_cast<uint32_t>(v >> 12);
    const uint32_t slot = ((pageKey * 2654435761u) >> 20) & 4095u;
    const LONG gen = InterlockedCompareExchange(&g_ptrCacheGen, 0, 0);
    const LONG64 entry = (static_cast<LONG64>(gen) << 32) | static_cast<LONG64>(pageKey);
    if (gen > 0 && InterlockedCompareExchange64(&g_ptrValidPageCache[slot], 0, 0) == entry) {
        return true;
    }

    const int64_t vqT0 = DiagPerf_Now();
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(v)), &mbi, sizeof(mbi)) != sizeof(mbi) ||
        mbi.State != MEM_COMMIT) {
        DiagPerf_RecordVirtualQuery(DiagPerf_Now() - vqT0);
        return false;
    }
    constexpr DWORD badProt = PAGE_NOACCESS | PAGE_GUARD;
    constexpr DWORD readProt = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                               PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & badProt) != 0 || (mbi.Protect & readProt) == 0) {
        DiagPerf_RecordVirtualQuery(DiagPerf_Now() - vqT0);
        return false;
    }
    uint8_t probe = 0;
    const bool ok = SafeMemcpyPod(&probe, reinterpret_cast<const void*>(static_cast<uintptr_t>(v)), sizeof(probe));
    DiagPerf_RecordVirtualQuery(DiagPerf_Now() - vqT0);
    if (ok && gen > 0 && InterlockedCompareExchange(&g_ptrCacheGen, 0, 0) == gen) {
        InterlockedExchange64(&g_ptrValidPageCache[slot], entry);
    }
    return ok;
}

void DiagPerf_RecordMallocBatch(int64_t calls, int64_t bytes)
{
    if (calls > 0) InterlockedAdd64(&g_perfMallocCalls, (LONG64)calls);
    if (bytes > 0) InterlockedAdd64(&g_perfMallocBytes, (LONG64)bytes);
}

void DiagPerf_RecordMalloc(size_t bytes)
{
    DiagPerf_RecordMallocBatch(1, (int64_t)bytes);
}

double DiagLog_QueryTimerResolutionMs(void)
{
    typedef LONG (NTAPI* NtQueryTimerResolutionFn)(ULONG*, ULONG*, ULONG*);
    HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
    if (!hNtdll) return 0.0;
    auto pQuery = reinterpret_cast<NtQueryTimerResolutionFn>(
        reinterpret_cast<void*>(GetProcAddress(hNtdll, "NtQueryTimerResolution")));
    if (!pQuery) return 0.0;
    ULONG minRes = 0, maxRes = 0, curRes = 0;
    if (pQuery(&minRes, &maxRes, &curRes) != 0) return 0.0;
    return (double)curRes / 10000.0;
}

void DiagPerf_TakeSnapshot(DiagPerfSnapshot* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    const double freq = GetPerfFreqHz();
    for (int i = 0; i < DIAG_PERF_BUCKET_COUNT; ++i) {
        LONG64 cnt = InterlockedExchange64(&g_perfBuckets[i].count, 0);
        LONG64 tot = InterlockedExchange64(&g_perfBuckets[i].totalTicks, 0);
        LONG64 mx  = InterlockedExchange64(&g_perfBuckets[i].maxTicks, 0);
        out->buckets[i].count = (int64_t)cnt;
        out->buckets[i].totalMs = (double)tot * 1000.0 / freq;
        out->buckets[i].avgMs = (cnt > 0) ? (out->buckets[i].totalMs / (double)cnt) : 0.0;
        out->buckets[i].maxMs = (double)mx * 1000.0 / freq;
    }
    out->mallocCalls = (int64_t)InterlockedExchange64(&g_perfMallocCalls, 0);
    out->mallocBytes = (int64_t)InterlockedExchange64(&g_perfMallocBytes, 0);
    out->winTimerResMs = DiagLog_QueryTimerResolutionMs();
    out->windowFocused = IsGameWindowFocused();
    SafeMem_InvalidatePointerCache();
}

static constexpr size_t kDiagBufCap = 16384u;
static constexpr ULONGLONG kDiagFlushIntervalMs = 200ULL;
static char g_diagBuf[kDiagBufCap] = {};
static size_t g_diagBufUsed = 0;
static ULONGLONG g_diagLastFlushMs = 0;
static std::atomic<bool> g_diagHasBuffered{ false };
static std::atomic<uint64_t> g_diagTestTickMs{ 0ULL };
static uint64_t g_diagWriteFileCallsForTest = 0;
static uint64_t g_diagFlushBuffersCallsForTest = 0;

static ULONGLONG DiagCurrentTickMs()
{
    const uint64_t ov = g_diagTestTickMs.load(std::memory_order_acquire);
    return (ov > 0ULL) ? static_cast<ULONGLONG>(ov) : GetTickCount64();
}

static void FlushDiagBufferLocked(bool syncBuffers)
{
    if (g_hDiagFile != INVALID_HANDLE_VALUE) {
        if (g_diagBufUsed > 0) {
            DWORD written = 0;
            WriteFile(g_hDiagFile, g_diagBuf, static_cast<DWORD>(g_diagBufUsed), &written, nullptr);
            ++g_diagWriteFileCallsForTest;
            g_diagBufUsed = 0;
            g_diagHasBuffered.store(false, std::memory_order_release);
        }
        if (syncBuffers) {
            FlushFileBuffers(g_hDiagFile);
            ++g_diagFlushBuffersCallsForTest;
            g_diagLastFlushMs = DiagCurrentTickMs();
        }
    } else {
        g_diagBufUsed = 0;
        g_diagHasBuffered.store(false, std::memory_order_release);
    }
}

bool DiagLog_FlushCrashSafe(void)
{
    EnsureDiagLock();
    if (TryEnterCriticalSection(&g_diagLock)) {
        FlushDiagBufferLocked(true);
        LeaveCriticalSection(&g_diagLock);
        return true;
    }
    HANDLE hFile = g_hDiagFile;
    if (hFile != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(hFile);
    }
    return false;
}

void DiagLog_Flush(void)
{
    EnsureDiagLock();
    EnterCriticalSection(&g_diagLock);
    FlushDiagBufferLocked(true);
    LeaveCriticalSection(&g_diagLock);
}

struct DiagExitFlushGuard {
    ~DiagExitFlushGuard()
    {
        DiagLog_WriteCleanShutdownMarker();
    }
};
static DiagExitFlushGuard s_diagExitFlushGuard;

static bool WriteRawBlockCrashSafe(const char* data, size_t len)
{
    if (!data || len == 0) return true;
    EnsureDiagLock();
    if (TryEnterCriticalSection(&g_diagLock)) {
        if (g_hDiagFile != INVALID_HANDLE_VALUE) {
            FlushDiagBufferLocked(false);
            DWORD written = 0;
            WriteFile(g_hDiagFile, data, static_cast<DWORD>(len), &written, nullptr);
            ++g_diagWriteFileCallsForTest;
            FlushDiagBufferLocked(true);
        } else {
            g_diagBufUsed = 0;
            g_diagHasBuffered.store(false, std::memory_order_release);
        }
        LeaveCriticalSection(&g_diagLock);
        return true;
    }
    HANDLE hFile = g_hDiagFile;
    if (hFile != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(hFile, data, static_cast<DWORD>(len), &written, nullptr);
        FlushFileBuffers(hFile);
    }
    return false;
}

static void WriteRawBlock(const char* data, size_t len, bool flush)
{
    if (!data || len == 0) return;
    EnsureDiagLock();
    EnterCriticalSection(&g_diagLock);
    if (g_hDiagFile == INVALID_HANDLE_VALUE) {
        g_diagBufUsed = 0;
        g_diagHasBuffered.store(false, std::memory_order_release);
        LeaveCriticalSection(&g_diagLock);
        return;
    }

    const ULONGLONG now = DiagCurrentTickMs();
    if (g_diagLastFlushMs == 0ULL) g_diagLastFlushMs = now;
    const bool intervalDue = (now >= g_diagLastFlushMs) && ((now - g_diagLastFlushMs) >= kDiagFlushIntervalMs);

    if (len >= kDiagBufCap) {
        FlushDiagBufferLocked(false);
        DWORD written = 0;
        WriteFile(g_hDiagFile, data, static_cast<DWORD>(len), &written, nullptr);
        ++g_diagWriteFileCallsForTest;
        FlushDiagBufferLocked(true);
    } else if (g_diagBufUsed + len >= kDiagBufCap) {
        if (flush || intervalDue) {
            FlushDiagBufferLocked(false);
            memcpy(g_diagBuf, data, len);
            g_diagBufUsed = len;
            FlushDiagBufferLocked(true);
        } else {
            FlushDiagBufferLocked(true);
            memcpy(g_diagBuf, data, len);
            g_diagBufUsed = len;
            g_diagHasBuffered.store(true, std::memory_order_release);
        }
    } else {
        memcpy(g_diagBuf + g_diagBufUsed, data, len);
        g_diagBufUsed += len;
        g_diagHasBuffered.store(true, std::memory_order_release);
        if (flush || intervalDue) {
            FlushDiagBufferLocked(true);
        }
    }
    LeaveCriticalSection(&g_diagLock);
}

static bool ShouldImmediateFlushDiagLine(const char* category, const char* body)
{
    if (category != nullptr) {
        if (strcmp(category, "CRASH") == 0 || strcmp(category, "CONFLICT") == 0 ||
            strcmp(category, "ERROR") == 0 || strcmp(category, "STATE") == 0 ||
            strcmp(category, "LOGSEND") == 0 || strcmp(category, "STARTUP") == 0 ||
            strcmp(category, "INIT") == 0 || strcmp(category, "SHUTDOWN") == 0 ||
            strcmp(category, "SHUTDWN") == 0) {
            return true;
        }
    }
    if (body != nullptr) {
        if (strstr(body, "[CRASH]") != nullptr || strstr(body, "[ERROR]") != nullptr ||
            strstr(body, "DESYNC") != nullptr || strstr(body, "DISCONNECT") != nullptr ||
            strstr(body, "disconnect") != nullptr || strstr(body, "connection is lost") != nullptr ||
            strstr(body, "connection is closed") != nullptr || strstr(body, "other player left") != nullptr ||
            strstr(body, "Shutting Down") != nullptr || strstr(body, "UNSUPPORTED GAME BUILD") != nullptr ||
            strstr(body, "CRITICAL HOOK FAILED") != nullptr) {
            return true;
        }
    }
    return false;
}

static void FormatDiagLinePrefixBody(char* out, size_t outSize, const char* category, const char* body)
{
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    DWORD tid = GetCurrentThreadId();
    _snprintf_s(out, outSize, _TRUNCATE,
                "[%04d-%02d-%02d %02d:%02d:%02d.%03d] [TID:%05lu] [%-7s] %s\r\n",
                st.wYear, st.wMonth, st.wDay,
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                (unsigned long)tid, category ? category : "INFO", body ? body : "");
}

static DiagLogPrintfTestSinkFn g_printfTestSink = nullptr;
static void* g_printfTestSinkCtx = nullptr;

void DiagLog_SetPrintfTestSinkForTest(DiagLogPrintfTestSinkFn sink, void* ctx)
{
    g_printfTestSink = sink;
    g_printfTestSinkCtx = ctx;
}

static void NotifyPrintfTestSink(const char* category, const char* body)
{
    DiagLogPrintfTestSinkFn sink = g_printfTestSink;
    void* ctx = g_printfTestSinkCtx;
    if (sink) {
        sink(category ? category : "INFO", body ? body : "", ctx);
    }
}

static void WriteRawLine(const char* category, const char* body)
{
    char line[4600];
    FormatDiagLinePrefixBody(line, sizeof(line), category, body);
    const bool urgent = ShouldImmediateFlushDiagLine(category, body);
    WriteRawBlock(line, strlen(line), urgent);
    NotifyPrintfTestSink(category, body);
}

static void FormatDiagLineVa(char* body, size_t bodySize, char* line, size_t lineSize,
                             const char* category, const char* fmt, va_list ap)
{
    _vsnprintf_s(body, bodySize, _TRUNCATE, fmt ? fmt : "", ap);
    FormatDiagLinePrefixBody(line, lineSize, category, body);
}

static void AppendDiagLine(std::string& batch, const char* category, const char* fmt, ...)
{
    char body[4096], line[4600];
    va_list ap;
    va_start(ap, fmt);
    FormatDiagLineVa(body, sizeof(body), line, sizeof(line), category, fmt, ap);
    va_end(ap);
    batch.append(line);
}

static void DiagLog_CrashPrintfCat(const char* category, const char* fmt, va_list ap)
{
    // Small stack footprint (~1.2 KB) so crash lines stay safe on EXCEPTION_STACK_OVERFLOW.
    char body[512], line[640];
    FormatDiagLineVa(body, sizeof(body), line, sizeof(line), category ? category : "CRASH", fmt, ap);
    (void)WriteRawBlockCrashSafe(line, strlen(line));
    NotifyPrintfTestSink(category ? category : "CRASH", body);
}

static void DiagLog_CrashPrintf(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    DiagLog_CrashPrintfCat("CRASH", fmt, ap);
    va_end(ap);
}

static void DiagLog_ConflictCrashPrintf(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    DiagLog_CrashPrintfCat("CONFLICT", fmt, ap);
    va_end(ap);
}

void DiagLog_Printf(const char* category, const char* fmt, ...)
{
    char body[4096];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(body, sizeof(body), _TRUNCATE, fmt, ap);
    va_end(ap);
    WriteRawLine(category, body);
}

static void HookedHostLogf(const char* fmt, ...)
{
    char body[4096];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(body, sizeof(body), _TRUNCATE, fmt, ap);
    va_end(ap);

    WriteRawLine("PLUGIN", body);
    if (g_origHost && g_origHost->log) {
        g_origHost->log("%s", body);
    }
}

static bool ReadPeNtHeaders(HMODULE hMod, IMAGE_NT_HEADERS* outNt)
{
    if (!hMod || !outNt) return false;
    IMAGE_DOS_HEADER dos = {};
    if (!SafeMemcpyPod(&dos, hMod, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
        dos.e_lfanew <= 0 || dos.e_lfanew >= 0x1000) {
        return false;
    }
    IMAGE_NT_HEADERS nt = {};
    if (!SafeMemcpyPod(&nt, reinterpret_cast<const BYTE*>(hMod) + dos.e_lfanew, sizeof(nt)) ||
        nt.Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    *outNt = nt;
    return true;
}

static unsigned ReadPeTimeDateStamp(HMODULE hMod)
{
    IMAGE_NT_HEADERS nt = {};
    return ReadPeNtHeaders(hMod, &nt) ? nt.FileHeader.TimeDateStamp : 0u;
}

static void ResolveFaultModuleAndRva(uintptr_t addr, char* outMod, size_t outModCap, uintptr_t* outRva)
{
    if (outMod && outModCap > 0) strncpy_s(outMod, outModCap, "unknown", _TRUNCATE);
    if (outRva) *outRva = 0;
    if (!addr) return;
    HMODULE hMod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)addr, &hMod) && hMod) {
        char modPath[MAX_PATH] = {};
        GetModuleFileNameA(hMod, modPath, MAX_PATH);
        const char* s1 = strrchr(modPath, '\\');
        const char* s2 = strrchr(modPath, '/');
        const char* lastSep = (!s1) ? s2 : (!s2 ? s1 : (s1 > s2 ? s1 : s2));
        const char* baseName = lastSep ? (lastSep + 1) : modPath;
        if (outMod && outModCap > 0 && baseName && baseName[0]) {
            strncpy_s(outMod, outModCap, baseName, _TRUNCATE);
        }
        if (outRva) *outRva = addr - (uintptr_t)hMod;
    }
}

// Formats an address as "ModuleName+0xRVA (0xAddress)"
static void FormatAddressModule(uintptr_t addr, char* out, size_t outSize)
{
    char baseName[128] = {};
    uintptr_t rva = 0;
    ResolveFaultModuleAndRva(addr, baseName, sizeof(baseName), &rva);
    if (strcmp(baseName, "unknown") != 0) {
        _snprintf_s(out, outSize, _TRUNCATE, "%s+0x%llX (0x%p)",
                    baseName, (unsigned long long)rva, (void*)addr);
    } else {
        _snprintf_s(out, outSize, _TRUNCATE, "0x%p", (void*)addr);
    }
}

static void LogCrashHeaderMeta(uintptr_t addr)
{
    char faultMod[128] = {};
    uintptr_t faultRva = 0;
    ResolveFaultModuleAndRva(addr, faultMod, sizeof(faultMod), &faultRva);
    HMODULE hRmp = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&DiagLog_LogStartupSummary, &hRmp);
    HMODULE hExe = GetModuleHandleA(nullptr);
    const unsigned dllTs = ReadPeTimeDateStamp(hRmp);
    const unsigned exeTs = ReadPeTimeDateStamp(hExe);
    DiagLog_CrashPrintf("[CRASH] version=%s crc32=%08X dll_ts=0x%08X exe_ts=0x%08X fault_mod=%s fault_rva=0x%llX",
                        REPUBLICMP_VERSION, SaveSync_GetLocalDllCrc(), dllTs, exeTs,
                        faultMod, (unsigned long long)faultRva);
}

static const char* FramePhaseName(int phase)
{
    switch (phase) {
    case 0: return "OUTSIDE";
    case 1: return "PREPARE";
    case 2: return "STEP_EARLY";
    case 3: return "HELD_EARLY";
    case 4: return "AFTER_EARLY";
    case 5: return "LATE";
    case 6: return "AFTER_LATE";
    default: return "UNKNOWN";
    }
}

static volatile LONG g_frameThreadId = 0;
static volatile LONG g_crashNetSent = 0;
static volatile LONG g_vehCapLogged = 0;
static volatile LONG64 g_lastVehCrashCopyTickMs = 0;
static volatile LONG g_vehCrashCopyCount = 0;
static char g_testCrashGameDir[MAX_PATH] = "";
static char g_testCrashDiagPath[MAX_PATH] = "";

struct DeferredRemoteLogToast {
    int playerSlot;
    char reason[32];
};
static INIT_ONCE g_remLogToastLockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_remLogToastLock;
static std::vector<DeferredRemoteLogToast> g_deferredRemoteLogToasts;
static std::atomic<uint32_t> g_remoteLogBundleSeq{ 0u };

static void EmitRemoteLogToastNow(int playerSlot, const char* reasonClean)
{
    char toast[256] = {};
    if (playerSlot >= 2) {
        _snprintf_s(toast, sizeof(toast), _TRUNCATE,
                    Tr("Получены логи игрока #%d (%s) -> RemoteLogs",
                       "Received player #%d logs (%s) -> RemoteLogs"),
                    playerSlot, reasonClean ? reasonClean : "CLIENT");
    } else {
        _snprintf_s(toast, sizeof(toast), _TRUNCATE,
                    Tr("Получены логи клиента (%s) -> RemoteLogs",
                       "Received client logs (%s) -> RemoteLogs"),
                    reasonClean ? reasonClean : "CLIENT");
    }
    TwoStates_AddToast(toast, 1);
}

static void DrainDeferredRemoteLogToastsOnFrameThread()
{
    std::vector<DeferredRemoteLogToast> pending;
    {
        TsmScopedCsLock lock(&g_remLogToastLockOnce, &g_remLogToastLock);
        if (g_deferredRemoteLogToasts.empty()) return;
        pending.swap(g_deferredRemoteLogToasts);
    }
    if (DiagLog_IsProcessShuttingDown()) return;
    for (const DeferredRemoteLogToast& item : pending) {
        EmitRemoteLogToastNow(item.playerSlot, item.reason);
    }
}

static void QueueOrEmitRemoteLogToast(int playerSlot, const char* reasonClean)
{
    if (DiagLog_IsProcessShuttingDown()) return;
    const DWORD frameTid = static_cast<DWORD>(InterlockedCompareExchange(&g_frameThreadId, 0, 0));
    if (frameTid == 0u || GetCurrentThreadId() == frameTid) {
        EmitRemoteLogToastNow(playerSlot, reasonClean);
        return;
    }
    TsmScopedCsLock lock(&g_remLogToastLockOnce, &g_remLogToastLock);
    if (g_deferredRemoteLogToasts.size() < 12u) {
        DeferredRemoteLogToast item = {};
        item.playerSlot = playerSlot;
        strncpy_s(item.reason, sizeof(item.reason), reasonClean ? reasonClean : "CLIENT", _TRUNCATE);
        g_deferredRemoteLogToasts.push_back(item);
    }
}

static __declspec(noinline) bool TryCopyDiagToLastCrashFile()
{
    const char* activeGameDir = g_testCrashGameDir[0] ? g_testCrashGameDir : g_gameDir;
    const char* activeDiagPath = g_testCrashDiagPath[0] ? g_testCrashDiagPath : g_diagFilePath;
    if (!activeGameDir[0] || !activeDiagPath[0]) {
        return false;
    }
    char crashLogPath[MAX_PATH] = {};
    _snprintf_s(crashLogPath, sizeof(crashLogPath), _TRUNCATE, "%s\\RepublicMP_LastCrash.log", activeGameDir);
    return CopyFileA(activeDiagPath, crashLogPath, FALSE) != FALSE;
}

static __declspec(noinline) void FlushAndCopyLastCrashLog(DWORD code, bool isFatalPath)
{
    (void)DiagLog_FlushCrashSafe();
    if (!isFatalPath) {
        if (code != EXCEPTION_STACK_OVERFLOW) {
            const LONG64 nowMs = static_cast<LONG64>(DiagCurrentTickMs());
            const LONG64 prevMs = InterlockedCompareExchange64(&g_lastVehCrashCopyTickMs, 0, 0);
            const LONG copyCount = InterlockedCompareExchange(&g_vehCrashCopyCount, 0, 0);
            if (copyCount < 8 && (prevMs == 0 || nowMs < prevMs || (nowMs - prevMs) >= 250LL)) {
                InterlockedExchange64(&g_lastVehCrashCopyTickMs, nowMs);
                InterlockedIncrement(&g_vehCrashCopyCount);
                (void)TryCopyDiagToLastCrashFile();
            }
        }
        return;
    }

    const bool unsafeForHeapOrNet = (code == 0xC0000374UL ||
                                     code == EXCEPTION_STACK_OVERFLOW ||
                                     code == 0xC0000409UL);
    const DWORD frameTid = (DWORD)InterlockedCompareExchange(&g_frameThreadId, 0, 0);
    const bool isFrameThread = (frameTid != 0 && GetCurrentThreadId() == frameTid);

    const bool copyOk = TryCopyDiagToLastCrashFile();

    bool netSent = false;
    if (!unsafeForHeapOrNet && !SaveSync_IsHostRole() && LockstepNet_IsConnected() &&
        TwoStates_GetSendClientLogs() &&
        InterlockedCompareExchange(&g_crashNetSent, 1, 0) == 0) {
        try {
            LockstepNet_SendClientLogs("CRASH");
            netSent = true;
            if (isFrameThread) {
                for (int i = 0; i < 16; ++i) {
                    SteamP2P_FrameTick();
                    Sleep(25);
                }
            }
        } catch (...) {
        }
    }

    DiagLog_CrashPrintf("[CRASH_FLUSH] copyOk=%d netSent=%d unsafeCode=%d isFrameThread=%d code=0x%08lX",
                        copyOk ? 1 : 0, netSent ? 1 : 0, unsafeForHeapOrNet ? 1 : 0,
                        isFrameThread ? 1 : 0, (unsigned long)code);
    (void)DiagLog_FlushCrashSafe();
    if (copyOk) {
        (void)TryCopyDiagToLastCrashFile();
    }
}

static void LogCrashFrameContext()
{
    DeterminismDiagInfo dinfo = {};
    Determinism_GetDiagInfo(&dinfo);
    HeldFrameDiagStats hf = {};
    HeldFrame_GetDiagStats(&hf);
    VehicleSoftSyncDiagStats vss = {};
    VehicleSoftSync_GetDiagStats(&vss);
    DiagLog_CrashPrintf("FrameContext: SimTick=%llu | Beats=%llu | Phase=%d(%s) | StepFrame=%d | TickDebt=%.3f | SubTickAlpha=%.3f",
                        Determinism_StepCount(), dinfo.frameBeats, dinfo.framePhase, FramePhaseName(dinfo.framePhase),
                        (int)dinfo.isStepFrame, dinfo.tickDebt, dinfo.subTickAlpha);
    DiagLog_CrashPrintf("HeldFrameCtx: InHeldDraw=%d | Drawn=%llu | TrackedVeh=%u | LastTargets=%u | LastInterp=%u | LastAlpha=%.3f | Fallbacks=%llu | RestoreRefusals=%llu | ClearParkSkipped=%llu",
                        (int)hf.inHeldDraw, hf.heldFramesDrawn, hf.trackedVehicles, hf.lastTargetsCount,
                        hf.lastInterpolatedCount, hf.lastAlpha, hf.guardFallbacks, hf.restoreRefusals, hf.clearParkSkipped);
    DiagLog_CrashPrintf("SoftSyncCtx : Sent=%llu | Applied=%llu | ImmSweeps=%llu | VehSynced=%llu | Blended=%llu | Snapped=%llu | CargoFixed=%llu | BldStorageFixed=%llu | MaxDrift=%.2fm/%.2fm",
                        vss.batchesSent, vss.batchesApplied, vss.immediateSweeps, vss.vehiclesSynced,
                        vss.posBlended, vss.posSnapped, vss.cargoUpdated, vss.bldStorageUpdated, vss.lastMaxDriftM, vss.allTimeMaxDriftM);
}

typedef void (*DiagCrashTestSinkFn)(const char* sourceTag, unsigned long code, uintptr_t addr, void* ctx);
static DiagCrashTestSinkFn g_crashTestSink = nullptr;
static void* g_crashTestSinkCtx = nullptr;

bool DiagLog_FormatThirdPartyPluginFault(const void* exceptionAddr, char* outLine, size_t outCap)
{
    if (outLine && outCap > 0u) outLine[0] = '\0';
    if (!exceptionAddr || !outLine || outCap == 0u) return false;
    char pluginFile[64] = {};
    uint32_t pluginRva = 0u;
    if (!PluginConflict_FindUserPluginAtAddress(exceptionAddr, pluginFile, sizeof(pluginFile), &pluginRva) ||
        !pluginFile[0]) {
        return false;
    }
    _snprintf_s(outLine, outCap, _TRUNCATE,
                "[THIRD_PARTY_PLUGIN_FAULT] module=%s+0x%X",
                pluginFile, static_cast<unsigned>(pluginRva));
    return true;
}

static void EmitThirdPartyPluginFaultTag(const EXCEPTION_RECORD* rec, bool useFileSink)
{
    if (!rec) return;
    char tagLine[160] = {};
    if (!DiagLog_FormatThirdPartyPluginFault(rec->ExceptionAddress, tagLine, sizeof(tagLine))) {
        return;
    }
    if (useFileSink) {
        DiagLog_CrashPrintf("%s", tagLine);
    } else {
        NotifyPrintfTestSink("CRASH", tagLine);
    }
}

// Isolated noinline helper keeps stack-walk locals (mbi + sym[256]) out of the prologue on EXCEPTION_STACK_OVERFLOW.
static __declspec(noinline) void LogCrashStackWalkGuarded(uintptr_t rsp, const void* directExceptionAddr)
{
    __try {
        static constexpr DWORD kReadableProtMask =
            PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
            PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        char dummyFile[64] = {};
        uint32_t dummyRva = 0u;
        bool attributedUserPlugin = PluginConflict_FindUserPluginAtAddress(
            directExceptionAddr, dummyFile, sizeof(dummyFile), &dummyRva);
        const uintptr_t* sp = (const uintptr_t*)rsp;
        int printed = 0;
        for (int i = 0; i < 64 && printed < 16; ++i) {
            const uintptr_t addr = (uintptr_t)(sp + i);
            MEMORY_BASIC_INFORMATION mbi = {};
            if (!VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) break;
            if ((mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0 ||
                (mbi.Protect & kReadableProtMask) == 0) {
                break;
            }
            const uintptr_t regionStart = (uintptr_t)mbi.BaseAddress;
            const uintptr_t regionEnd = regionStart + mbi.RegionSize;
            if (addr < regionStart || addr + sizeof(uintptr_t) > regionEnd) break;
            uintptr_t val = 0;
            if (!SafeMemcpyPod(&val, (const void*)addr, sizeof(val))) break;
            HMODULE hMod = nullptr;
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCSTR)val, &hMod) && hMod) {
                char sym[256] = {};
                FormatAddressModule(val, sym, sizeof(sym));
                DiagLog_CrashPrintf("  Stack[%02d] RSP+0x%03X -> %s", printed, i * 8, sym);
                printed++;
            }
            if (!attributedUserPlugin) {
                char callerPlugin[64] = {};
                uint32_t callerRva = 0u;
                if (PluginConflict_FindUserPluginAtAddress(reinterpret_cast<const void*>(val),
                                                           callerPlugin, sizeof(callerPlugin), &callerRva) &&
                    callerPlugin[0]) {
                    DiagLog_CrashPrintf("[THIRD_PARTY_PLUGIN_FAULT] module=%s+0x%X (stack_caller=1)",
                                        callerPlugin, static_cast<unsigned>(callerRva));
                    attributedUserPlugin = true;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static void EmitConflictFaultTag(const EXCEPTION_RECORD* rec, bool useFileSink)
{
    if (!rec) return;
    const bool faultInForeign = PluginConflict_IsAddressInForeignMpModule(rec->ExceptionAddress);
    const int conflictCount = PluginConflict_GetCount();
    if (!faultInForeign && conflictCount <= 0) return;

    if (useFileSink) {
        DiagLog_ConflictCrashPrintf("[CONFLICT] fault_in_foreign=%d conflicts=%d",
                                    faultInForeign ? 1 : 0, conflictCount);
    } else {
        char tagBody[128] = {};
        _snprintf_s(tagBody, sizeof(tagBody), _TRUNCATE,
                    "[CONFLICT] fault_in_foreign=%d conflicts=%d",
                    faultInForeign ? 1 : 0, conflictCount);
        NotifyPrintfTestSink("CONFLICT", tagBody);
    }
}

static __declspec(noinline) void LogExceptionBodyGuarded(PEXCEPTION_POINTERS ep, const char* sourceTag)
{
    __try {
        const DWORD code = ep->ExceptionRecord->ExceptionCode;
        char faultSym[256] = {};
        FormatAddressModule((uintptr_t)ep->ExceptionRecord->ExceptionAddress, faultSym, sizeof(faultSym));

        const CONTEXT* c = ep->ContextRecord;
        DiagLog_CrashPrintf("=================================================================");
        DiagLog_CrashPrintf("[%s] EXCEPTION 0x%08lX at %s", sourceTag ? sourceTag : "VEH", (unsigned long)code, faultSym);
        LogCrashHeaderMeta((uintptr_t)ep->ExceptionRecord->ExceptionAddress);
        if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
            const char* op = (ep->ExceptionRecord->ExceptionInformation[0] == 0) ? "READ" :
                             (ep->ExceptionRecord->ExceptionInformation[0] == 1) ? "WRITE" : "EXEC";
            DiagLog_CrashPrintf("Access Violation: %s at address 0x%p",
                                op, (void*)ep->ExceptionRecord->ExceptionInformation[1]);
        }
        LogCrashFrameContext();
        DiagLog_CrashPrintf("RAX=%016llX RBX=%016llX RCX=%016llX RDX=%016llX",
                            c->Rax, c->Rbx, c->Rcx, c->Rdx);
        DiagLog_CrashPrintf("RSI=%016llX RDI=%016llX RBP=%016llX RSP=%016llX",
                            c->Rsi, c->Rdi, c->Rbp, c->Rsp);
        DiagLog_CrashPrintf("R8 =%016llX R9 =%016llX R10=%016llX R11=%016llX",
                            c->R8, c->R9, c->R10, c->R11);
        DiagLog_CrashPrintf("R12=%016llX R13=%016llX R14=%016llX R15=%016llX",
                            c->R12, c->R13, c->R14, c->R15);
        if (code != EXCEPTION_STACK_OVERFLOW) {
            LogCrashStackWalkGuarded((uintptr_t)c->Rsp, ep->ExceptionRecord->ExceptionAddress);
        }
        EmitThirdPartyPluginFaultTag(ep->ExceptionRecord, true);
        EmitConflictFaultTag(ep->ExceptionRecord, true);
        DiagLog_CrashPrintf("=================================================================");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static void LogExceptionRecordAndStack(PEXCEPTION_POINTERS ep, const char* sourceTag, bool isFatalPath)
{
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (g_crashTestSink) {
        EmitThirdPartyPluginFaultTag(ep->ExceptionRecord, false);
        EmitConflictFaultTag(ep->ExceptionRecord, false);
        g_crashTestSink(sourceTag ? sourceTag : "VEH", (unsigned long)code,
                        (uintptr_t)ep->ExceptionRecord->ExceptionAddress, g_crashTestSinkCtx);
        return;
    }

    LogExceptionBodyGuarded(ep, sourceTag);
    FlushAndCopyLastCrashLog(code, isFatalPath);
}

static bool IsFatalVehCode(DWORD code)
{
    return code == EXCEPTION_ACCESS_VIOLATION ||
           code == EXCEPTION_ILLEGAL_INSTRUCTION ||
           code == EXCEPTION_STACK_OVERFLOW ||
           code == EXCEPTION_INT_DIVIDE_BY_ZERO ||
           code == EXCEPTION_PRIV_INSTRUCTION ||
           code == EXCEPTION_IN_PAGE_ERROR ||
           code == EXCEPTION_ARRAY_BOUNDS_EXCEEDED ||
           code == 0xC0000374UL /* STATUS_HEAP_CORRUPTION */ ||
           code == 0xC0000409UL /* STATUS_STACK_BUFFER_OVERRUN */;
}

struct CrashDumpGuard {
    bool& flag;
    explicit CrashDumpGuard(bool& f) : flag(f) { flag = true; }
    ~CrashDumpGuard() { flag = false; }
    CrashDumpGuard(const CrashDumpGuard&) = delete;
    CrashDumpGuard& operator=(const CrashDumpGuard&) = delete;
};

static thread_local bool t_inCrashDump = false;
static thread_local bool t_vehLoggedValid = false;
static thread_local DWORD t_vehLoggedCode = 0;
static thread_local uintptr_t t_vehLoggedAddr = 0;
static volatile LONG g_vehLogCount = 0;
static volatile LONG g_fatalCrashLogged = 0;
static volatile LONG g_foreignVehLogged = 0;
static volatile LONG g_cleanShutdownMarkerWritten = 0;
static volatile LONG g_processShuttingDown = 0;

static INIT_ONCE s_diagSelfModOnce = INIT_ONCE_STATIC_INIT;
static uintptr_t s_diagSelfBase = 0;
static uintptr_t s_diagSelfEnd = 0;

static BOOL CALLBACK InitDiagSelfModuleBounds(PINIT_ONCE, PVOID, PVOID*)
{
    HMODULE hm = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&InitDiagSelfModuleBounds), &hm) && hm) {
        IMAGE_NT_HEADERS nt = {};
        if (ReadPeNtHeaders(hm, &nt) && nt.OptionalHeader.SizeOfImage > 0u) {
            s_diagSelfBase = reinterpret_cast<uintptr_t>(hm);
            s_diagSelfEnd = s_diagSelfBase + static_cast<uintptr_t>(nt.OptionalHeader.SizeOfImage);
        }
    }
    return TRUE;
}

bool DiagLog_IsAddressInSelfModule(const void* addr)
{
    if (!addr) return false;
    InitOnceExecuteOnce(&s_diagSelfModOnce, InitDiagSelfModuleBounds, nullptr, nullptr);
    const uintptr_t p = reinterpret_cast<uintptr_t>(addr);
    return s_diagSelfBase != 0 && s_diagSelfEnd > s_diagSelfBase &&
           p >= s_diagSelfBase && p < s_diagSelfEnd;
}

bool DiagLog_ShouldIgnoreShutdownException(bool shuttingDown, bool inSelfModule)
{
    return shuttingDown && !inSelfModule;
}

bool DiagLog_IsProcessShuttingDown(void)
{
    return InterlockedCompareExchange(&g_processShuttingDown, 0, 0) != 0;
}

void DiagLog_BeginProcessShutdown(void)
{
    (void)DiagLog_IsAddressInSelfModule(reinterpret_cast<const void*>(&DiagLog_BeginProcessShutdown));
    InterlockedExchange(&g_processShuttingDown, 1);
    DiagLog_WriteCleanShutdownMarker();
}

bool DiagLog_TryClaimPreExitTeardown(volatile LONG* gate)
{
    return gate != nullptr && InterlockedCompareExchange(gate, 1, 0) == 0;
}

typedef BOOLEAN (NTAPI* FnRtlIsCsLockedByThread)(PCRITICAL_SECTION);
static INIT_ONCE s_loaderLockProbeOnce = INIT_ONCE_STATIC_INIT;
static FnRtlIsCsLockedByThread s_rtlIsCsLockedByThread = nullptr;

static BOOL CALLBACK InitLoaderLockProbeOnce(PINIT_ONCE, PVOID, PVOID*)
{
    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    if (hNtdll) {
        s_rtlIsCsLockedByThread = reinterpret_cast<FnRtlIsCsLockedByThread>(
            reinterpret_cast<void*>(GetProcAddress(hNtdll, "RtlIsCriticalSectionLockedByThread")));
    }
    return TRUE;
}

static bool ProbePebLoaderLockHeldGuarded(FnRtlIsCsLockedByThread rtlCheckFn)
{
#if defined(_M_X64) || defined(__x86_64__)
    __try {
        const BYTE* peb = reinterpret_cast<const BYTE*>(__readgsqword(0x60));
        if (!peb) return false;
        // Windows x64 PEB+0x110 is PRTL_CRITICAL_SECTION LoaderLock (NT 6.0 through Windows 11).
        PCRITICAL_SECTION loaderLock = *reinterpret_cast<PCRITICAL_SECTION const*>(peb + 0x110);
        if (!loaderLock) return false;
        if (rtlCheckFn) {
            return rtlCheckFn(loaderLock) != 0;
        }
        const DWORD ownerTid = static_cast<DWORD>(reinterpret_cast<uintptr_t>(loaderLock->OwningThread));
        return ownerTid == GetCurrentThreadId() && loaderLock->LockCount != -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
#else
    (void)rtlCheckFn;
    return false;
#endif
}

bool DiagLog_IsLoaderLockHeldByCurrentThread(void)
{
    if (InterlockedCompareExchange(&g_inProcessDetach, 0, 0) != 0) {
        return true;
    }
    InitOnceExecuteOnce(&s_loaderLockProbeOnce, InitLoaderLockProbeOnce, nullptr, nullptr);
    return ProbePebLoaderLockHeldGuarded(s_rtlIsCsLockedByThread);
}

static LONG WINAPI DiagUnhandledExceptionFilter(PEXCEPTION_POINTERS ep);

void DiagLog_OnProcessDetach(bool dynamicUnload)
{
    InterlockedExchange(&g_inProcessDetach, 1);
    (void)DiagLog_IsAddressInSelfModule(reinterpret_cast<const void*>(&DiagLog_OnProcessDetach));
    InterlockedExchange(&g_processShuttingDown, 1);
    DiagLog_WriteCleanShutdownMarker();
    if (dynamicUnload) {
        PVOID veh = InterlockedExchangePointer(&g_vehHandle, nullptr);
        if (veh != nullptr) {
            RemoveVectoredExceptionHandler(veh);
        }
        if (InterlockedCompareExchange(&g_fatalHooksInstalled, 0, 1) == 1) {
            LPTOP_LEVEL_EXCEPTION_FILTER prevUef = reinterpret_cast<LPTOP_LEVEL_EXCEPTION_FILTER>(
                InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(&g_prevUef), nullptr));
            LPTOP_LEVEL_EXCEPTION_FILTER curUef = SetUnhandledExceptionFilter(prevUef);
            if (curUef != &DiagUnhandledExceptionFilter) {
                // Another module chained a newer filter after us; preserve it rather than clobbering it.
                SetUnhandledExceptionFilter(curUef);
            }
            std::terminate_handler prevTerm = reinterpret_cast<std::terminate_handler>(
                InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(&g_prevTerminate), nullptr));
            if (prevTerm != nullptr) {
                std::set_terminate(prevTerm);
            }
        }
        InterlockedExchange(&g_inProcessDetach, 0);
    }
}

void DiagLog_WriteCleanShutdownMarker(void)
{
    if (InterlockedCompareExchange(&g_fatalCrashLogged, 0, 0) != 0) {
        (void)DiagLog_FlushCrashSafe();
        return;
    }
    if (g_hDiagFile == INVALID_HANDLE_VALUE && g_printfTestSink == nullptr) {
        return;
    }
    if (InterlockedCompareExchange(&g_cleanShutdownMarkerWritten, 1, 0) == 0) {
        static constexpr const char* kShutdownMarker = "=== RepublicMP Diagnostics Shutting Down ===";
        char line[256] = {};
        FormatDiagLinePrefixBody(line, sizeof(line), "SHUTDWN", kShutdownMarker);
        (void)WriteRawBlockCrashSafe(line, strlen(line));
        NotifyPrintfTestSink("SHUTDWN", kShutdownMarker);
    }
    (void)DiagLog_FlushCrashSafe();
}

static __declspec(noinline) void LogForeignVehWithSymbolGuarded(DWORD code, uintptr_t addr)
{
    __try {
        char faultSym[256] = {};
        FormatAddressModule(addr, faultSym, sizeof(faultSym));
        DiagLog_ConflictCrashPrintf(
            "First-chance exception 0x%08lX inside conflicting foreign MP module %s (VEH budget preserved)",
            (unsigned long)code, faultSym);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static __declspec(noinline) void LogForeignVehOverflowGuarded(DWORD code, uintptr_t addr)
{
    __try {
        DiagLog_ConflictCrashPrintf(
            "First-chance exception 0x%08lX inside conflicting foreign MP module 0x%p (VEH budget preserved)",
            (unsigned long)code, reinterpret_cast<void*>(addr));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static void HandleForeignVehOnce(DWORD code, uintptr_t addr)
{
    CrashDumpGuard dumpGuard(t_inCrashDump);
    if (code == EXCEPTION_STACK_OVERFLOW) {
        LogForeignVehOverflowGuarded(code, addr);
    } else {
        LogForeignVehWithSymbolGuarded(code, addr);
    }
}

static void ClearVehLoggedMarker()
{
    t_vehLoggedValid = false;
    t_vehLoggedCode = 0;
    t_vehLoggedAddr = 0;
}

static bool WasExactExceptionLoggedByVeh(const EXCEPTION_RECORD* rec)
{
    if (!rec || !t_vehLoggedValid) return false;
    return t_vehLoggedCode == rec->ExceptionCode &&
           t_vehLoggedAddr == (uintptr_t)rec->ExceptionAddress;
}

static LONG WINAPI DiagVectoredExceptionHandler(PEXCEPTION_POINTERS ep)
{
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord || t_inCrashDump)
        return EXCEPTION_CONTINUE_SEARCH;

    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (!IsFatalVehCode(code))
        return EXCEPTION_CONTINUE_SEARCH;

    // Clear any prior VEH marker BEFORE skip checks so UEF never misidentifies a skipped fault as logged.
    ClearVehLoggedMarker();

    if (t_safeSehDepth > 0)
        return EXCEPTION_CONTINUE_SEARCH;
    if (DiagLog_ShouldIgnoreShutdownException(
            DiagLog_IsProcessShuttingDown(),
            DiagLog_IsAddressInSelfModule(ep->ExceptionRecord->ExceptionAddress))) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (PluginConflict_IsAddressInForeignMpModule(ep->ExceptionRecord->ExceptionAddress)) {
        if (InterlockedCompareExchange(&g_foreignVehLogged, 1, 0) == 0) {
            HandleForeignVehOnce(code, reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress));
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (InterlockedCompareExchange(&g_fatalCrashLogged, 0, 0) != 0)
        return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedCompareExchange(&g_vehLogCount, 0, 0) >= 20 || InterlockedIncrement(&g_vehLogCount) > 20) {
        if (InterlockedCompareExchange(&g_vehCapLogged, 1, 0) == 0) {
            DiagLog_CrashPrintf("[VEH] cap_reached=20 further_veh_suppressed=1");
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    CrashDumpGuard dumpGuard(t_inCrashDump);
    try {
        LogExceptionRecordAndStack(ep, "VEH", false);
        t_vehLoggedCode = code;
        t_vehLoggedAddr = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
        t_vehLoggedValid = true;
    } catch (...) {
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static LONG WINAPI DiagUnhandledExceptionFilter(PEXCEPTION_POINTERS ep)
{
    if (ep && ep->ExceptionRecord && ep->ContextRecord && !t_inCrashDump) {
        if (DiagLog_ShouldIgnoreShutdownException(
                DiagLog_IsProcessShuttingDown(),
                DiagLog_IsAddressInSelfModule(ep->ExceptionRecord->ExceptionAddress))) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        if (InterlockedCompareExchange(&g_fatalCrashLogged, 1, 0) == 0) {
            const bool alreadyLoggedByVeh = WasExactExceptionLoggedByVeh(ep->ExceptionRecord);
            ClearVehLoggedMarker();
            CrashDumpGuard dumpGuard(t_inCrashDump);
            try {
                if (!alreadyLoggedByVeh) {
                    LogExceptionRecordAndStack(ep, "UEF", true);
                } else if (!g_crashTestSink) {
                    FlushAndCopyLastCrashLog(ep->ExceptionRecord->ExceptionCode, true);
                }
            } catch (...) {
            }
        }
    }
    LPTOP_LEVEL_EXCEPTION_FILTER prevUef = reinterpret_cast<LPTOP_LEVEL_EXCEPTION_FILTER>(
        InterlockedCompareExchangePointer(reinterpret_cast<PVOID volatile*>(&g_prevUef), nullptr, nullptr));
    return (prevUef && ep) ? prevUef(ep) : EXCEPTION_CONTINUE_SEARCH;
}

static void RunTerminateDumpBody() noexcept
{
    if (t_inCrashDump || InterlockedCompareExchange(&g_fatalCrashLogged, 1, 0) != 0)
        return;
    ClearVehLoggedMarker();
    CrashDumpGuard dumpGuard(t_inCrashDump);
    try {
        if (g_crashTestSink) {
            g_crashTestSink("TERMINATE", 0xE06D7363UL, 0, g_crashTestSinkCtx);
            return;
        }
        DiagLog_CrashPrintf("=================================================================");
        DiagLog_CrashPrintf("[TERMINATE] std::terminate invoked (uncaught C++ exception or noexcept violation)");
        void* frames[20] = {};
        const USHORT nFrames = RtlCaptureStackBackTrace(0, 20, frames, nullptr);
        LogCrashHeaderMeta(nFrames > 0 ? (uintptr_t)frames[0] : 0);
        LogCrashFrameContext();
        for (USHORT i = 0; i < nFrames; ++i) {
            char sym[256] = {};
            FormatAddressModule((uintptr_t)frames[i], sym, sizeof(sym));
            DiagLog_CrashPrintf("  Backtrace[%02u] -> %s", (unsigned)i, sym);
        }
        for (USHORT i = 0; i < nFrames; ++i) {
            char pluginTag[160] = {};
            if (DiagLog_FormatThirdPartyPluginFault(frames[i], pluginTag, sizeof(pluginTag))) {
                DiagLog_CrashPrintf("%s", pluginTag);
                break;
            }
        }
        DiagLog_CrashPrintf("=================================================================");
        FlushAndCopyLastCrashLog(0xE06D7363UL, true);
    } catch (...) {
        // Never allow an exception (e.g. std::bad_alloc during OOM) to escape std::terminate.
    }
}

static void DiagTerminateHandler()
{
    RunTerminateDumpBody();
    std::terminate_handler prevTerm = reinterpret_cast<std::terminate_handler>(
        InterlockedCompareExchangePointer(reinterpret_cast<PVOID volatile*>(&g_prevTerminate), nullptr, nullptr));
    if (prevTerm) {
        prevTerm();
    }
    std::abort();
}

void DiagLog_ResetCrashHandlersForTest(void)
{
    g_crashTestSink = nullptr;
    g_crashTestSinkCtx = nullptr;
    t_inCrashDump = false;
    ClearVehLoggedMarker();
    InterlockedExchange(&g_vehLogCount, 0);
    InterlockedExchange(&g_vehCapLogged, 0);
    InterlockedExchange(&g_fatalCrashLogged, 0);
    InterlockedExchange(&g_foreignVehLogged, 0);
    InterlockedExchange(&g_cleanShutdownMarkerWritten, 0);
    InterlockedExchange(&g_processShuttingDown, 0);
    InterlockedExchange(&g_inProcessDetach, 0);
    InterlockedExchange(&g_crashNetSent, 0);
    InterlockedExchange(&g_frameThreadId, 0);
    InterlockedExchange64(&g_lastVehCrashCopyTickMs, 0);
    InterlockedExchange(&g_vehCrashCopyCount, 0);
}

void DiagLog_SetCrashCopyPathsForTest(const char* gameDir, const char* diagFilePath)
{
    strncpy_s(g_testCrashGameDir, sizeof(g_testCrashGameDir), gameDir ? gameDir : "", _TRUNCATE);
    strncpy_s(g_testCrashDiagPath, sizeof(g_testCrashDiagPath), diagFilePath ? diagFilePath : "", _TRUNCATE);
}

void DiagLog_ResetCrashStateForTest(void)
{
    DiagLog_ResetCrashHandlersForTest();
}

void DiagLog_SetCrashTestSinkForTest(DiagCrashTestSinkFn sink, void* ctx)
{
    g_crashTestSink = sink;
    g_crashTestSinkCtx = ctx;
}

void DiagLog_SetVehLogCountForTest(long count)
{
    InterlockedExchange(&g_vehLogCount, count);
    if (count < 20) {
        InterlockedExchange(&g_vehCapLogged, 0);
    }
}

long DiagLog_GetVehLogCountForTest(void)
{
    return InterlockedCompareExchange(&g_vehLogCount, 0, 0);
}

void DiagLog_SetFrameThreadIdForTest(unsigned long tid)
{
    InterlockedExchange(&g_frameThreadId, (LONG)tid);
}

long DiagLog_InvokeVehForTest(EXCEPTION_POINTERS* ep)
{
    return DiagVectoredExceptionHandler(ep);
}

long DiagLog_InvokeUefForTest(EXCEPTION_POINTERS* ep, LPTOP_LEVEL_EXCEPTION_FILTER prevUef)
{
    LPTOP_LEVEL_EXCEPTION_FILTER savedPrev = reinterpret_cast<LPTOP_LEVEL_EXCEPTION_FILTER>(
        InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(&g_prevUef), reinterpret_cast<PVOID>(prevUef)));
    const LONG ret = DiagUnhandledExceptionFilter(ep);
    InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(&g_prevUef), reinterpret_cast<PVOID>(savedPrev));
    return ret;
}

void DiagLog_InvokeTerminateBodyForTest(void)
{
    RunTerminateDumpBody();
}

long DiagLog_GetFatalCrashLoggedForTest(void)
{
    return InterlockedCompareExchange(&g_fatalCrashLogged, 0, 0);
}

void DiagLog_CopyHostBounded(const TsmHost* origHost, TsmHost* outHost)
{
    if (!outHost) return;
    memset(outHost, 0, sizeof(*outHost));
    if (!origHost) return;

    const size_t v3Size = offsetof(TsmHost, vfsRoot);
    size_t copyBytes = v3Size;
    if (origHost->structSize >= v3Size) {
        copyBytes = (origHost->structSize < sizeof(TsmHost))
            ? static_cast<size_t>(origHost->structSize)
            : sizeof(TsmHost);
    } else if (origHost->structSize > 0u) {
        copyBytes = static_cast<size_t>(origHost->structSize);
    }
    memcpy(outHost, origHost, copyBytes);
    outHost->structSize = static_cast<unsigned>(copyBytes);
}

const TsmHost* DiagLog_InitAndWrapHost(const TsmHost* origHost)
{
    EnsureDiagLock();
    g_origHost = origHost;
    DiagLog_CopyHostBounded(origHost, &g_wrappedHost);
    g_wrappedHost.log = &HookedHostLogf;

    char exePath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    strncpy_s(g_gameDir, exePath, _TRUNCATE);
    if (char* s = strrchr(g_gameDir, '\\')) *s = '\0';

    _snprintf_s(g_diagFilePath, sizeof(g_diagFilePath), _TRUNCATE, "%s\\RepublicMP_Diagnostics.log", g_gameDir);
    char prevPath[MAX_PATH] = {};
    _snprintf_s(prevPath, sizeof(prevPath), _TRUNCATE, "%s\\RepublicMP_Diagnostics.prev.log", g_gameDir);

    // If dinput8.dll did not already rotate the log in this process, rotate it only if it is
    // both older than 3 seconds AND larger than 4 KB (so dinput8.dll's 220-byte [BOOT] stub
    // written a few seconds earlier never overwrites the previous session's .prev.log).
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (GetFileAttributesExA(g_diagFilePath, GetFileExInfoStandard, &fad)) {
        FILETIME nowFt = {};
        GetSystemTimeAsFileTime(&nowFt);
        ULARGE_INTEGER uNow, uFile;
        uNow.LowPart = nowFt.dwLowDateTime; uNow.HighPart = nowFt.dwHighDateTime;
        uFile.LowPart = fad.ftLastWriteTime.dwLowDateTime; uFile.HighPart = fad.ftLastWriteTime.dwHighDateTime;
        if (uNow.QuadPart > uFile.QuadPart && (uNow.QuadPart - uFile.QuadPart) > 30000000ULL &&
            (fad.nFileSizeHigh > 0 || fad.nFileSizeLow > 4096)) {
            CopyFileA(g_diagFilePath, prevPath, FALSE);
            DeleteFileA(g_diagFilePath);
        }
    }

    HANDLE hNewFile = CreateFileA(g_diagFilePath, FILE_APPEND_DATA,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    EnterCriticalSection(&g_diagLock);
    if (g_hDiagFile != INVALID_HANDLE_VALUE) {
        FlushDiagBufferLocked(true);
        CloseHandle(g_hDiagFile);
        g_hDiagFile = INVALID_HANDLE_VALUE;
    }
    g_hDiagFile = hNewFile;
    InterlockedExchange(&g_cleanShutdownMarkerWritten, 0);
    LeaveCriticalSection(&g_diagLock);

    (void)DiagLog_IsAddressInSelfModule(reinterpret_cast<const void*>(&DiagLog_InitAndWrapHost));
    (void)DiagLog_IsLoaderLockHeldByCurrentThread();
    if (InterlockedCompareExchangePointer(&g_vehHandle, nullptr, nullptr) == nullptr) {
        PVOID newVeh = AddVectoredExceptionHandler(1, DiagVectoredExceptionHandler);
        if (InterlockedCompareExchangePointer(&g_vehHandle, newVeh, nullptr) != nullptr && newVeh != nullptr) {
            RemoveVectoredExceptionHandler(newVeh);
        }
    }
    if (InterlockedCompareExchange(&g_fatalHooksInstalled, 1, 0) == 0) {
        LPTOP_LEVEL_EXCEPTION_FILTER prevFilter = SetUnhandledExceptionFilter(DiagUnhandledExceptionFilter);
        InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(&g_prevUef), reinterpret_cast<PVOID>(prevFilter));
        // Note: MSVC static CRT (/MT) stores std::set_terminate per-thread; uncaught C++
        // exceptions on worker threads still reach process-wide DiagUnhandledExceptionFilter (0xE06D7363).
        std::terminate_handler prevTerm = std::set_terminate(DiagTerminateHandler);
        InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(&g_prevTerminate), reinterpret_cast<PVOID>(prevTerm));
    }

    DiagLog_Printf("INIT", "=================================================================");
    DiagLog_Printf("INIT", "RepublicMP Diagnostic Log Initialized");
    DiagLog_Printf("INIT", "Version: v%s (Protocol %d) | GitHub Repo: %s",
                   REPUBLICMP_VERSION, REPUBLICMP_PROTOCOL, REPUBLICMP_GITHUB_REPO);
    DiagLog_Printf("INIT", "Process PID: %lu | Game EXE: %s",
                   (unsigned long)GetCurrentProcessId(), exePath);
    DiagLog_Printf("INIT", "Loader baseDir: %s", origHost && origHost->baseDir ? origHost->baseDir : "(null)");
    const bool hasOrigCode = origHost && origHost->consume &&
        origHost->consume(TSM_SERVICE_ORIGINAL_CODE, TSM_ORIGINAL_CODE_VERSION) != nullptr;
    const bool hasPlugV1 = origHost && origHost->consume &&
        origHost->consume(TSM_SERVICE_PLUGINS, TSM_PLUGINS_VERSION) != nullptr;
    const bool hasPlugV2 = origHost && origHost->consume &&
        origHost->consume(TSM_SERVICE_PLUGINS_V2, TSM_PLUGINS_V2_VERSION) != nullptr;
    const bool hasConflicts = origHost && origHost->consume &&
        origHost->consume(TSM_SERVICE_CONFLICTS, TSM_CONFLICTS_VERSION) != nullptr;
    const bool hasSandbox = origHost && origHost->consume &&
        origHost->consume(TSM_SERVICE_DET_SANDBOX, TSM_DET_SANDBOX_VERSION) != nullptr;
    DiagLog_Printf("INIT", "Loader API: v%u (structSize=%u, services: origCode=%d plugV1=%d plugV2=%d conflicts=%d detSandbox=%d)",
                   origHost ? origHost->apiVersion : 0u,
                   origHost ? origHost->structSize : 0u,
                   (int)hasOrigCode, (int)hasPlugV1, (int)hasPlugV2, (int)hasConflicts, (int)hasSandbox);
    const bool hooksInstalled = InterlockedCompareExchange(&g_fatalHooksInstalled, 0, 0) != 0;
    const PVOID loggedVeh = InterlockedCompareExchangePointer(&g_vehHandle, nullptr, nullptr);
    const PVOID loggedPrevUef = InterlockedCompareExchangePointer(reinterpret_cast<PVOID volatile*>(&g_prevUef), nullptr, nullptr);
    DiagLog_Printf("INIT", "Crash hooks installed: veh=%d uef=%d terminate=%d prevUef=0x%p tid=%lu",
                   loggedVeh != nullptr ? 1 : 0,
                   hooksInstalled ? 1 : 0,
                   hooksInstalled ? 1 : 0,
                   loggedPrevUef,
                   (unsigned long)GetCurrentThreadId());
    return &g_wrappedHost;
}

static const char* SessionStateName(SessionState st)
{
    switch (st) {
    case SESSION_IDLE:           return "IDLE";
    case SESSION_HOST_LISTENING: return "HOST_LISTENING";
    case SESSION_HOST_JOINING:   return "HOST_JOINING";
    case SESSION_HOST_IN_GAME:   return "HOST_IN_GAME";
    case SESSION_CLIENT_JOINING: return "CLIENT_JOINING";
    case SESSION_CLIENT_IN_GAME: return "CLIENT_IN_GAME";
    default:                     return "UNKNOWN";
    }
}

static void LogGameConfigSummary(void)
{
    if (!g_gameDir[0]) return;
    char cfgPath[MAX_PATH] = {};
    _snprintf_s(cfgPath, sizeof(cfgPath), _TRUNCATE, "%s\\media_soviet\\config.ini", g_gameDir);
    FILE* f = nullptr;
    if (fopen_s(&f, cfgPath, "r") != 0 || !f) {
        DiagLog_Printf("CONFIG", "config.ini not found (%s) | WinTimer=%.2fms",
                       cfgPath, DiagLog_QueryTimerResolutionMs());
        return;
    }
    int resX = -1, resY = -1, windowed = -1, vsync = -1, drawDist = -1, citizens = -1;
    char line[256] = {};
    while (fgets(line, sizeof(line), f)) {
        int val = 0;
        if (sscanf_s(line, "$INT RESOLUTIONX %d", &val) == 1) resX = val;
        else if (sscanf_s(line, "$INT RESOLUTIONY %d", &val) == 1) resY = val;
        else if (sscanf_s(line, "$INT WINDOWED %d", &val) == 1) windowed = val;
        else if (sscanf_s(line, "$INT GRAPHIC_VSYNC %d", &val) == 1) vsync = val;
        else if (sscanf_s(line, "$INT GRAPHIC_DRAWDISTANCE %d", &val) == 1) drawDist = val;
        else if (sscanf_s(line, "$INT GRAPHIC_CITIZENS %d", &val) == 1) citizens = val;
    }
    fclose(f);
    DiagLog_Printf("CONFIG", "Res=%dx%d | Windowed=%d | VSync=%d | DrawDist=%d | Citizens=%d | WinTimer=%.2fms",
                   resX, resY, windowed, vsync, drawDist, citizens, DiagLog_QueryTimerResolutionMs());
}

void DiagLog_LogStartupSummary(void)
{
    HMODULE hExe = GetModuleHandleA(nullptr);
    HMODULE hEng = GetModuleHandleA("C3DDLL64.dll");
    HMODULE hStm = GetModuleHandleA("steam_api64.dll");
    HMODULE hDin = GetModuleHandleA("dinput8.dll");
    HMODULE hLdr = GetModuleHandleA("tesmioloader.dll");
    HMODULE hRmp = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&DiagLog_LogStartupSummary, &hRmp);

    const unsigned peStamp = ReadPeTimeDateStamp(hExe);

    char rmpPath[MAX_PATH] = {};
    if (hRmp) GetModuleFileNameA(hRmp, rmpPath, MAX_PATH);
    char ldrPath[MAX_PATH] = {};
    if (hLdr) GetModuleFileNameA(hLdr, ldrPath, MAX_PATH);

    DiagLog_Printf("MODULES", "SOVIET64.exe=%p (PE TimeDateStamp=0x%08X) | C3DDLL64.dll=%p | steam_api64.dll=%p",
                   (void*)hExe, peStamp, (void*)hEng, (void*)hStm);
    DiagLog_Printf("MODULES", "dinput8.dll=%p | tesmioloader.dll=%p (%s) | RepublicMP.dll=%p (%s)",
                   (void*)hDin, (void*)hLdr, ldrPath[0] ? ldrPath : "?", (void*)hRmp, rmpPath);
    DiagLog_Printf("MODULES", "RepublicMP CRC32=%08X | LocalVersion=%s",
                   SaveSync_GetLocalDllCrc(), SaveSync_GetLocalVersion());
    LogGameConfigSummary();
    DiagLog_Flush();
}

void DiagLog_FormatPerfMainLine(const DiagPerfSnapshot& ps, char* out, size_t outSize)
{
    if (!out || outSize == 0) return;
    const auto& wr = ps.buckets[DIAG_PERF_WAIT_RENDER];
    const auto& ea = ps.buckets[DIAG_PERF_EARLY];
    const auto& la = ps.buckets[DIAG_PERF_LATE];
    const auto& he = ps.buckets[DIAG_PERF_HELD];
    const auto& ha = ps.buckets[DIAG_PERF_STATE_HASH];
    const auto& ts = ps.buckets[DIAG_PERF_TS_STEP];
    const auto& th = ps.buckets[DIAG_PERF_TS_ECON_HOOK];
    const double thAvgUs = (th.count > 0) ? (th.totalMs * 1000.0 / (double)th.count) : 0.0;
    _snprintf_s(out, outSize, _TRUNCATE,
                "PerfMain: waitRnd=%.2f/%.2f(n=%lld) early=%.2f/%.2f(n=%lld) late=%.2f/%.2f(n=%lld) held=%.2f/%.2f(n=%lld) hash=%.2f/%.2f(n=%lld) tsStep=%.2f/%.2f(n=%lld) tsHook=%.1fms/%.2fus(n=%lld)",
                wr.avgMs, wr.maxMs, (long long)wr.count,
                ea.avgMs, ea.maxMs, (long long)ea.count,
                la.avgMs, la.maxMs, (long long)la.count,
                he.avgMs, he.maxMs, (long long)he.count,
                ha.avgMs, ha.maxMs, (long long)ha.count,
                ts.avgMs, ts.maxMs, (long long)ts.count,
                th.totalMs, thAvgUs, (long long)th.count);
}

void DiagLog_FormatPerfRndLine(const DiagPerfSnapshot& ps, bool p2pConn, bool p2pRelay, int32_t p2pSendQ,
                               char* out, size_t outSize)
{
    if (!out || outSize == 0) return;
    const auto& ui  = ps.buckets[DIAG_PERF_UI_ROUTINE];
    const auto& tu  = ps.buckets[DIAG_PERF_TS_UI];
    const auto& ph  = ps.buckets[DIAG_PERF_PRESENT_HOOK];
    const auto& pw  = ps.buckets[DIAG_PERF_PRESENT_SWAP];
    const auto& vq  = ps.buckets[DIAG_PERF_VIRTUAL_QUERY];
    const auto& gap = ps.buckets[DIAG_PERF_INTERFRAME_GAP];
    const auto& pn  = ps.buckets[DIAG_PERF_PREPARE_NATIVE];
    const auto& pm  = ps.buckets[DIAG_PERF_PREPARE_MOD];
    const auto& ba  = ps.buckets[DIAG_PERF_BEFORE_AFTER_EARLY];
    const auto& pl  = ps.buckets[DIAG_PERF_PRIVATE_LATE];
    const auto& usw = ps.buckets[DIAG_PERF_UI_SWITCHES];
    const auto& mz  = ps.buckets[DIAG_PERF_MALLOC_ZERO];
    const double mallocMb = (double)ps.mallocBytes / (1024.0 * 1024.0);
    const double mzAvgUs = (mz.count > 0) ? (mz.totalMs * 1000.0 / (double)mz.count) : 0.0;
    _snprintf_s(out, outSize, _TRUNCATE,
                "PerfRnd: fg=%d ui=%.2f/%.2f(n=%lld) tsUi=%.2f/%.2f(n=%lld) uiSw=%.2f/%.2f(n=%lld) presHook=%.2f/%.2f(n=%lld) presSwap=%.2f/%.2f(n=%lld) | gap=%.2f/%.2f(n=%lld) prepNat=%.2f/%.2f(n=%lld) prepMod=%.2f/%.2f(n=%lld) baEarly=%.2f/%.2f(n=%lld) privLate=%.2f/%.2f(n=%lld) | VQ=%lld(%.2fms max=%.3f) Malloc=%lld(%.1fMB) mzEst=%.1fms/%.2fus(max=%.3f n=%lld) | WinTimer=%.2fms | P2P(conn=%d relay=%d sendQ=%dB)",
                ps.windowFocused ? 1 : 0,
                ui.avgMs, ui.maxMs, (long long)ui.count,
                tu.avgMs, tu.maxMs, (long long)tu.count,
                usw.avgMs, usw.maxMs, (long long)usw.count,
                ph.avgMs, ph.maxMs, (long long)ph.count,
                pw.avgMs, pw.maxMs, (long long)pw.count,
                gap.avgMs, gap.maxMs, (long long)gap.count,
                pn.avgMs, pn.maxMs, (long long)pn.count,
                pm.avgMs, pm.maxMs, (long long)pm.count,
                ba.avgMs, ba.maxMs, (long long)ba.count,
                pl.avgMs, pl.maxMs, (long long)pl.count,
                (long long)vq.count, vq.totalMs, vq.maxMs,
                (long long)ps.mallocCalls, mallocMb,
                mz.totalMs, mzAvgUs, mz.maxMs, (long long)mz.count,
                ps.winTimerResMs, (int)p2pConn, (int)p2pRelay, (int)p2pSendQ);
}

static void AppendPerfSnapshotLines(std::string& batch, const char* tag)
{
    DiagPerfSnapshot ps = {};
    DiagPerf_TakeSnapshot(&ps);
    bool p2pConn = false, p2pRelay = false;
    int32_t p2pSendQ = 0;
    SteamP2P_GetPerfStats(&p2pConn, &p2pRelay, &p2pSendQ);

    char lineBuf[2048];
    DiagLog_FormatPerfMainLine(ps, lineBuf, sizeof(lineBuf));
    AppendDiagLine(batch, tag, "%s", lineBuf);
    DiagLog_FormatPerfRndLine(ps, p2pConn, p2pRelay, p2pSendQ, lineBuf, sizeof(lineBuf));
    AppendDiagLine(batch, tag, "%s", lineBuf);
}

static void DumpLiveSnapshot(const char* tag)
{
    SessionState st = SaveSync_GetState();
    bool world = SaveSync_IsWorldLoaded();
    bool host = SaveSync_IsHostRole();
    bool lockstep = SaveSync_IsLockstepSession();
    const char* peer = SaveSync_GetPeerIp();
    const char* lastErr = SaveSync_GetLastError();

    const bool isHeartbeat = (tag && strcmp(tag, "HEARTBT") == 0);
    std::string batch;
    batch.reserve(4096);

    AppendDiagLine(batch, tag, "State=%s | Role=%s | WorldLoaded=%d | Lockstep=%d | Peer='%s' | LastErr='%s'",
                   SessionStateName(st), host ? "HOST" : "CLIENT", (int)world, (int)lockstep,
                   peer ? peer : "", lastErr ? lastErr : "");

    // Steam P2P & local LAN display identity
    bool stmAvail = SteamP2P_IsAvailable();
    uint64_t mySteamId = SteamP2P_GetLocalSteamId();
    std::string myName = SteamP2P_GetLocalPersonaNameCopy();
    std::string localDisplay = LanDiscovery_GetLocalDisplayName();
    AppendDiagLine(batch, tag, "SteamP2P: Available=%d | LocalSteamID=%llu ('%s') | DisplayName='%s'",
                   (int)stmAvail, (unsigned long long)mySteamId, myName.c_str(),
                   localDisplay.c_str());

    // Two States & Map Expansion status
    double westDebtRub = 0.0, westDebtUsd = 0.0, eastDebtRub = 0.0, eastDebtUsd = 0.0;
    int westLoans = 0, eastLoans = 0;
    TwoStates_GetLoanDebt(1, &westDebtRub, &westDebtUsd, &westLoans);
    TwoStates_GetLoanDebt(2, &eastDebtRub, &eastDebtUsd, &eastLoans);
    const char* borderOrientTag = (TwoStates_GetBorderOrientation() == COOP_BORDER_DIAGONAL) ? "Diag" : "X=0";
    AppendDiagLine(batch, tag, "TwoStates: Mode=%d | LocalState=%d | BorderHalf=%.0fm | BorderOrient=%s | ExpandBorders=%d | West(RUB=%.0f, USD=%.0f, Loans=%d:%.0fR/%.0f$) | East(RUB=%.0f, USD=%.0f, Loans=%d:%.0fR/%.0f$)",
                   (int)TwoStates_GetMode(), TwoStates_LocalState(),
                   TwoStates_GetBorderHalfWidth(), borderOrientTag, (int)TwoStates_GetExpandBorders(),
                   TwoStates_GetRubles(1), TwoStates_GetDollars(1), westLoans, westDebtRub, westDebtUsd,
                   TwoStates_GetRubles(2), TwoStates_GetDollars(2), eastLoans, eastDebtRub, eastDebtUsd);

    // ModSync status
    AppendDiagLine(batch, tag, "ModSync: PackMode=%d | CatalogMods=%d | ActiveServerMods=%d",
                   (int)ModSync_GetPackMode(), ModSync_GetModCount(),
                   ModSync_GetActiveServerModCount());

    // DLC status
    uint32_t hostMask = 0, clientMask = 0, commonMask = 0;
    SaveSync_GetDlcMasks(&hostMask, &clientMask, &commonMask);
    char commonNames[128] = {};
    SaveSync_FormatDlcNames(commonMask, commonNames, sizeof(commonNames));
    uint32_t disabledMask = (hostMask | clientMask) & ~commonMask;
    AppendDiagLine(batch, tag, "DlcSync: Host=0x%04X | Client=0x%04X | Common=0x%04X | Disabled=0x%04X | Active='%s'",
                   hostMask, clientMask, commonMask, disabledMask, commonNames[0] ? commonNames : "None");

    // Vehicle Sync telemetry
    VehicleSyncDiagStats vs = {};
    Purchase_GetDiagStats(&vs);
    AppendDiagLine(batch, tag, "VehSync: Attempt=%llu | Made=%llu | BlockDlc=%llu | BlockMod=%llu | Remapped=%llu | Fails=%llu | Sold=%llu | [Road=%u Rail=%u Water=%u Air=%u Spec=%u]",
                   (unsigned long long)vs.purchasesAttempted, (unsigned long long)vs.purchasesMade,
                   (unsigned long long)vs.purchasesBlockedDlc, (unsigned long long)vs.purchasesBlockedMod,
                   (unsigned long long)vs.scriptNameRemapped, (unsigned long long)vs.scriptNameResolveFails,
                   (unsigned long long)vs.vehiclesSold,
                   vs.countRoad, vs.countRail, vs.countWater, vs.countAir, vs.countSpecial);

    // Lockstep metrics if active
    if (lockstep || st == SESSION_HOST_IN_GAME || st == SESSION_CLIENT_IN_GAME) {
        bool paused = true;
        int speed = 1;
        Determinism_SessionSpeed(&paused, &speed);
        unsigned long long tick = Determinism_StepCount();
        unsigned long long rtt = 0;
        bool hasRtt = LockstepNet_RoundTrip(&rtt);
        LockstepFlow fl = LockstepNet_Flow();
        const char* desync = LockstepNet_Desync();
        unsigned long long lastMatched = LockstepNet_LastMatchedTick();
        AppendDiagLine(batch, tag, "Lockstep: Tick=%llu | MatchedTick=%llu | Paused=%d | Speed=%d | Ping=%llums(valid=%d) | Behind=%llu | Stalls=%ds | msSinceStall=%llu | Desync='%s'",
                       tick, lastMatched, (int)paused, speed, rtt, (int)hasRtt,
                       fl.behind, fl.stalls, fl.msSinceStall, desync ? desync : "");

        DeterminismDiagInfo dinfo = {};
        Determinism_GetDiagInfo(&dinfo);
        HeldFrameDiagStats hf = {};
        HeldFrame_GetDiagStats(&hf);
        VehicleSoftSyncDiagStats vss = {};
        VehicleSoftSync_GetDiagStats(&vss);
        AppendDiagLine(batch, tag, "HeldFrame: Beats=%llu | Phase=%d(%s) | TickDebt=%.3f | SubTickAlpha=%.3f | Drawn=%llu | TrackedVeh=%u | LastTargets=%u | LastInterp=%u | Fallbacks=%llu | RestoreRefusals=%llu | ClearParkSkipped=%llu",
                       dinfo.frameBeats, dinfo.framePhase, FramePhaseName(dinfo.framePhase), dinfo.tickDebt, dinfo.subTickAlpha,
                       hf.heldFramesDrawn, hf.trackedVehicles, hf.lastTargetsCount, hf.lastInterpolatedCount,
                       hf.guardFallbacks, hf.restoreRefusals, hf.clearParkSkipped);
        AppendDiagLine(batch, tag, "SoftSync: Sent=%llu | Applied=%llu | ImmSweeps=%llu | VehSynced=%llu | Blended=%llu | Snapped=%llu | CargoFixed=%llu | BldStorageFixed=%llu | MaxDrift=%.2fm (AllTime=%.2fm)",
                       vss.batchesSent, vss.batchesApplied, vss.immediateSweeps, vss.vehiclesSynced,
                       vss.posBlended, vss.posSnapped, vss.cargoUpdated, vss.bldStorageUpdated, vss.lastMaxDriftM, vss.allTimeMaxDriftM);
    }

    if (isHeartbeat) {
        AppendPerfSnapshotLines(batch, tag);
    }

    WriteRawBlock(batch.data(), batch.size(), !isHeartbeat);
}

void DiagLog_FrameTick(void)
{
    InterlockedExchange(&g_frameThreadId, (LONG)GetCurrentThreadId());
    DrainDeferredRemoteLogToastsOnFrameThread();
    static SessionState s_lastState = SESSION_IDLE;
    static bool s_lastWorld = false;
    static std::string s_lastErr;
    static ULONGLONG s_lastHeartbeat = 0;

    SessionState st = SaveSync_GetState();
    bool world = SaveSync_IsWorldLoaded();
    const char* err = SaveSync_GetLastError();

    bool stateChanged = (st != s_lastState) || (world != s_lastWorld);
    bool errChanged = (err && err[0] && s_lastErr != err);

    if (stateChanged || errChanged) {
        s_lastState = st;
        s_lastWorld = world;
        s_lastErr = err ? err : "";
        DumpLiveSnapshot("STATE");
    }

    ULONGLONG now = DiagCurrentTickMs();
    // Periodic heartbeat every 5 seconds while in a session (or every 30s when idle)
    ULONGLONG interval = (st != SESSION_IDLE) ? 5000ULL : 30000ULL;
    if (now - s_lastHeartbeat >= interval) {
        s_lastHeartbeat = now;
        DumpLiveSnapshot("HEARTBT");
    }
    if (g_diagHasBuffered.load(std::memory_order_acquire)) {
        EnsureDiagLock();
        EnterCriticalSection(&g_diagLock);
        if (g_diagBufUsed > 0 && now >= g_diagLastFlushMs &&
            (now - g_diagLastFlushMs) >= kDiagFlushIntervalMs) {
            FlushDiagBufferLocked(true);
        }
        LeaveCriticalSection(&g_diagLock);
    }
}

bool DiagLog_OpenTestFileForTest(const char* path)
{
    if (!path || !path[0]) return false;
    EnsureDiagLock();
    EnterCriticalSection(&g_diagLock);
    FlushDiagBufferLocked(true);
    if (g_hDiagFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_hDiagFile);
        g_hDiagFile = INVALID_HANDLE_VALUE;
    }
    g_hDiagFile = CreateFileA(path, FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    g_diagWriteFileCallsForTest = 0;
    g_diagFlushBuffersCallsForTest = 0;
    g_diagLastFlushMs = DiagCurrentTickMs();
    InterlockedExchange(&g_cleanShutdownMarkerWritten, 0);
    const bool ok = (g_hDiagFile != INVALID_HANDLE_VALUE);
    LeaveCriticalSection(&g_diagLock);
    return ok;
}

void DiagLog_CloseTestFileForTest(void)
{
    g_diagTestTickMs.store(0ULL, std::memory_order_release);
    g_testCrashGameDir[0] = '\0';
    g_testCrashDiagPath[0] = '\0';
    EnsureDiagLock();
    EnterCriticalSection(&g_diagLock);
    FlushDiagBufferLocked(true);
    if (g_hDiagFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_hDiagFile);
        g_hDiagFile = INVALID_HANDLE_VALUE;
    }
    LeaveCriticalSection(&g_diagLock);
}

void DiagLog_GetFlushStatsForTest(uint64_t* outWriteCalls, uint64_t* outFlushCalls, size_t* outBufferedBytes)
{
    EnsureDiagLock();
    EnterCriticalSection(&g_diagLock);
    if (outWriteCalls) *outWriteCalls = g_diagWriteFileCallsForTest;
    if (outFlushCalls) *outFlushCalls = g_diagFlushBuffersCallsForTest;
    if (outBufferedBytes) *outBufferedBytes = g_diagBufUsed;
    LeaveCriticalSection(&g_diagLock);
}

void DiagLog_ResetFlushStatsForTest(void)
{
    EnsureDiagLock();
    EnterCriticalSection(&g_diagLock);
    g_diagWriteFileCallsForTest = 0;
    g_diagFlushBuffersCallsForTest = 0;
    g_diagLastFlushMs = DiagCurrentTickMs();
    LeaveCriticalSection(&g_diagLock);
}

void DiagLog_SetTestTickMsForTest(uint64_t tickMs)
{
    g_diagTestTickMs.store(tickMs, std::memory_order_release);
}

struct DiagLockContentionCtx {
    HANDLE readyEvent;
    HANDLE releaseEvent;
};

static DWORD WINAPI HoldDiagLockThreadProc(LPVOID param)
{
    auto* ctx = static_cast<DiagLockContentionCtx*>(param);
    EnsureDiagLock();
    EnterCriticalSection(&g_diagLock);
    SetEvent(ctx->readyEvent);
    WaitForSingleObject(ctx->releaseEvent, 5000);
    LeaveCriticalSection(&g_diagLock);
    return 0;
}

bool DiagLog_RunCrashFlushUnderContentionForTest(const char* body, bool* outFlushAcquired)
{
    if (outFlushAcquired) *outFlushAcquired = true;
    DiagLockContentionCtx ctx = {
        CreateEventA(nullptr, TRUE, FALSE, nullptr),
        CreateEventA(nullptr, TRUE, FALSE, nullptr)
    };
    if (!ctx.readyEvent || !ctx.releaseEvent) {
        if (ctx.readyEvent) CloseHandle(ctx.readyEvent);
        if (ctx.releaseEvent) CloseHandle(ctx.releaseEvent);
        return false;
    }
    HANDLE hThread = CreateThread(nullptr, 0, HoldDiagLockThreadProc, &ctx, 0, nullptr);
    if (!hThread) {
        CloseHandle(ctx.readyEvent);
        CloseHandle(ctx.releaseEvent);
        return false;
    }
    bool ok = false;
    if (WaitForSingleObject(ctx.readyEvent, 2000) == WAIT_OBJECT_0) {
        if (body && body[0]) {
            DiagLog_CrashPrintf("%s", body);
        }
        const bool acquired = DiagLog_FlushCrashSafe();
        if (outFlushAcquired) *outFlushAcquired = acquired;
        ok = true;
    }
    SetEvent(ctx.releaseEvent);
    WaitForSingleObject(hThread, 5000);
    CloseHandle(hThread);
    CloseHandle(ctx.readyEvent);
    CloseHandle(ctx.releaseEvent);
    return ok;
}

// ---------------------------------------------------------------------------
// Remote Client Log Bundle Packaging & Saving
// ---------------------------------------------------------------------------

#pragma pack(push, 1)
struct RemoteLogBundleHeader {
    char magic[8];        // "RPMPLOG1"
    char reason[32];      // e.g. "DESYNC", "DISCONNECT", "CRASH", "PREV_SESSION"
    char peerName[64];    // Steam persona name or IP
    unsigned int rawSize; // uncompressed size of entries
    unsigned int compSize; // compressed size (0 = uncompressed)
};
struct RemoteLogFileEntry {
    char fileName[48];
    unsigned int size;
};
#pragma pack(pop)

void DiagLog_ReadFileTail(const char* fullPath, size_t maxBytes, std::vector<unsigned char>& outBuf)
{
    outBuf.clear();
    if (!fullPath || !fullPath[0] || maxBytes == 0) return;
    HANDLE h = CreateFileA(fullPath, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    LARGE_INTEGER fileSize = {};
    if (GetFileSizeEx(h, &fileSize) && fileSize.QuadPart > 0) {
        LONGLONG toRead = fileSize.QuadPart;
        if (toRead > (LONGLONG)maxBytes) {
            LARGE_INTEGER seekPos = {};
            seekPos.QuadPart = fileSize.QuadPart - (LONGLONG)maxBytes;
            SetFilePointerEx(h, seekPos, nullptr, FILE_BEGIN);
            toRead = (LONGLONG)maxBytes;
        }
        outBuf.resize((size_t)toRead);
        DWORD bytesRead = 0;
        if (ReadFile(h, outBuf.data(), (DWORD)toRead, &bytesRead, nullptr)) {
            outBuf.resize(bytesRead);
        } else {
            outBuf.clear();
        }
    }
    CloseHandle(h);
}

const char* DiagLog_GetGameDir(void)
{
    return g_gameDir;
}

const char* DiagLog_GetLoaderBaseDir(void)
{
    return (g_origHost && g_origHost->baseDir) ? g_origHost->baseDir : "";
}

static bool TryStatNonEmptyFileTimeU64(const char* fullPath, uint64_t* outWriteTime)
{
    if (outWriteTime) *outWriteTime = 0;
    if (!fullPath || !fullPath[0]) return false;
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (GetFileAttributesExA(fullPath, GetFileExInfoStandard, &fad) == FALSE ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        (fad.nFileSizeHigh == 0 && fad.nFileSizeLow == 0)) {
        return false;
    }
    if (outWriteTime) {
        ULARGE_INTEGER uli = {};
        uli.LowPart = fad.ftLastWriteTime.dwLowDateTime;
        uli.HighPart = fad.ftLastWriteTime.dwHighDateTime;
        *outWriteTime = static_cast<uint64_t>(uli.QuadPart);
    }
    return true;
}

static bool HasAnyCleanMarkerWithoutCrashMarkers(const char* text,
                                                 const char* const* crashMarkers,
                                                 size_t crashCount,
                                                 const char* const* cleanMarkers,
                                                 size_t cleanCount)
{
    if (!text || !text[0]) return false;
    for (size_t i = 0; i < crashCount; ++i) {
        if (crashMarkers[i] && strstr(text, crashMarkers[i]) != nullptr) {
            return false;
        }
    }
    for (size_t i = 0; i < cleanCount; ++i) {
        if (cleanMarkers[i] && strstr(text, cleanMarkers[i]) != nullptr) {
            return true;
        }
    }
    return false;
}

static bool IsLoaderPrevSupersededByNewerCleanRun(const char* gameDir,
                                                  const char* loaderPrevPath,
                                                  bool isGameDirFallback)
{
    static const char* const kLoaderCrashMarkers[2] = { "=== CRASH:", "FAULT " };
    static const char* const kLoaderCleanMarkers[2] = { "--- shutdown:", "Plugin_Shutdown complete" };
    static const char* const kDiagCrashMarkers[1] = { "[CRASH  ]" };
    static const char* const kDiagCleanMarkers[3] = {
        "=== RepublicMP Diagnostics Shutting Down ===",
        "Plugin_Shutdown complete",
        "Session ended cleanly"
    };

    uint64_t loaderPrevFt = 0;
    if (!TryStatNonEmptyFileTimeU64(loaderPrevPath, &loaderPrevFt)) {
        return false;
    }

    char gameLoaderPath[MAX_PATH] = {};
    _snprintf_s(gameLoaderPath, sizeof(gameLoaderPath), _TRUNCATE, "%s\\tesmioloader.log", gameDir);
    uint64_t gameLoaderFt = 0;
    if (TryStatNonEmptyFileTimeU64(gameLoaderPath, &gameLoaderFt) && gameLoaderFt > loaderPrevFt) {
        std::vector<unsigned char> gameLoaderTail;
        DiagLog_ReadFileTail(gameLoaderPath, 64 * 1024, gameLoaderTail);
        if (!gameLoaderTail.empty()) {
            gameLoaderTail.push_back(0);
            if (HasAnyCleanMarkerWithoutCrashMarkers(
                    reinterpret_cast<const char*>(gameLoaderTail.data()),
                    kLoaderCrashMarkers, 2u, kLoaderCleanMarkers, 2u)) {
                return true;
            }
        }
    }

    if (!isGameDirFallback) {
        return false;
    }

    char diagPrevPath[MAX_PATH] = {};
    _snprintf_s(diagPrevPath, sizeof(diagPrevPath), _TRUNCATE, "%s\\RepublicMP_Diagnostics.prev.log", gameDir);
    uint64_t diagPrevFt = 0;
    if (TryStatNonEmptyFileTimeU64(diagPrevPath, &diagPrevFt) && diagPrevFt > loaderPrevFt) {
        std::vector<unsigned char> diagTail;
        DiagLog_ReadFileTail(diagPrevPath, 128 * 1024, diagTail);
        if (!diagTail.empty()) {
            diagTail.push_back(0);
            if (HasAnyCleanMarkerWithoutCrashMarkers(
                    reinterpret_cast<const char*>(diagTail.data()),
                    kDiagCrashMarkers, 1u, kDiagCleanMarkers, 3u)) {
                return true;
            }
        }
    }
    return false;
}

unsigned int DiagLog_DetectPrevCrashFlagsForDir(const char* gameDir, const char* baseDir)
{
    if (!gameDir || !gameDir[0]) return 0;

    unsigned int flags = 0;
    bool loaderPrevCleanShutdown = false;
    const bool hasDistinctBaseDir = (baseDir && baseDir[0] && _stricmp(baseDir, gameDir) != 0);
    const char* loaderDirs[2] = { (baseDir && baseDir[0]) ? baseDir : nullptr, gameDir };
    for (int i = 0; i < 2; ++i) {
        if (!loaderDirs[i]) continue;
        if (i == 1 && loaderDirs[0] && _stricmp(loaderDirs[0], loaderDirs[1]) == 0) continue;
        char loaderLogPath[MAX_PATH] = {};
        _snprintf_s(loaderLogPath, sizeof(loaderLogPath), _TRUNCATE, "%s\\tesmioloader.prev.log", loaderDirs[i]);
        std::vector<unsigned char> loaderTail;
        DiagLog_ReadFileTail(loaderLogPath, 64 * 1024, loaderTail);
        if (loaderTail.empty()) continue;
        loaderTail.push_back(0);
        const char* loaderText = reinterpret_cast<const char*>(loaderTail.data());
        const bool isGameDirFallback = (i == 1 && hasDistinctBaseDir);
        if (strstr(loaderText, "=== CRASH:") != nullptr ||
            strstr(loaderText, "FAULT ") != nullptr) {
            if (!IsLoaderPrevSupersededByNewerCleanRun(gameDir, loaderLogPath, isGameDirFallback)) {
                flags |= DIAG_PREV_CRASH_LOADER_PREV;
            }
        } else if (strstr(loaderText, "--- shutdown:") != nullptr) {
            loaderPrevCleanShutdown = true;
        }
        break;
    }

    char crashLogPath[MAX_PATH] = {};
    _snprintf_s(crashLogPath, sizeof(crashLogPath), _TRUNCATE, "%s\\RepublicMP_LastCrash.log", gameDir);
    WIN32_FILE_ATTRIBUTE_DATA crashAttr = {};
    if (GetFileAttributesExA(crashLogPath, GetFileExInfoStandard, &crashAttr) != FALSE &&
        (crashAttr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
        (crashAttr.nFileSizeHigh != 0 || crashAttr.nFileSizeLow != 0)) {
        flags |= DIAG_PREV_CRASH_LAST_FILE;
    }

    char prevPath[MAX_PATH] = {};
    _snprintf_s(prevPath, sizeof(prevPath), _TRUNCATE, "%s\\RepublicMP_Diagnostics.prev.log", gameDir);
    std::vector<unsigned char> tail;
    DiagLog_ReadFileTail(prevPath, 128 * 1024, tail);
    if (!tail.empty()) {
        tail.push_back(0);
        const char* text = reinterpret_cast<const char*>(tail.data());
        const bool hadCrashInDiagPrev = (strstr(text, "[CRASH  ]") != nullptr);
        const bool hadDesyncInDiagPrev = (strstr(text, "DESYNC - ") != nullptr);
        const char* lastState = nullptr;
        for (const char* p = strstr(text, "State="); p != nullptr; p = strstr(p + 6, "State=")) {
            lastState = p;
        }
        const bool endedInGame = (lastState != nullptr) &&
            (strncmp(lastState, "State=CLIENT_IN_GAME", 20) == 0 ||
             strncmp(lastState, "State=HOST_IN_GAME", 18) == 0);
        const bool hasCleanShutdown =
            loaderPrevCleanShutdown ||
            (strstr(text, "=== RepublicMP Diagnostics Shutting Down ===") != nullptr);
        const bool abnormalInGameExit = endedInGame && !hasCleanShutdown;
        if (hadCrashInDiagPrev || abnormalInGameExit) {
            flags |= DIAG_PREV_CRASH_DIAG_PREV;
        }
        if (hadDesyncInDiagPrev) {
            flags |= DIAG_PREV_DESYNC_DIAG_PREV;
        }
    }

    return flags;
}

struct PrevCrashSpec {
    unsigned int flagMask;
    const char*  fileName;
    bool         useLoaderDir;
};

static const PrevCrashSpec kPrevCrashSpecs[3] = {
    { DIAG_PREV_CRASH_LAST_FILE,                                 "RepublicMP_LastCrash.log",        false },
    { DIAG_PREV_CRASH_DIAG_PREV | DIAG_PREV_DESYNC_DIAG_PREV,    "RepublicMP_Diagnostics.prev.log", false },
    { DIAG_PREV_CRASH_LOADER_PREV,                               "tesmioloader.prev.log",           true  }
};

static bool TryGetNonEmptyFileAttr(const char* fullPath, WIN32_FILE_ATTRIBUTE_DATA& outAttr)
{
    if (!fullPath || !fullPath[0]) return false;
    return GetFileAttributesExA(fullPath, GetFileExInfoStandard, &outAttr) != FALSE &&
           (outAttr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
           (outAttr.nFileSizeHigh != 0 || outAttr.nFileSizeLow != 0);
}

static bool TryStatPrevCrashSpec(const char* gameDir, const char* baseDir, const PrevCrashSpec& spec,
                                 char* outPath, size_t outPathCap, WIN32_FILE_ATTRIBUTE_DATA& outAttr)
{
    if (!gameDir || !gameDir[0]) return false;
    const char* primaryDir = (spec.useLoaderDir && baseDir && baseDir[0]) ? baseDir : gameDir;
    char full[MAX_PATH] = {};
    _snprintf_s(full, sizeof(full), _TRUNCATE, "%s\\%s", primaryDir, spec.fileName);
    bool found = TryGetNonEmptyFileAttr(full, outAttr);
    if (!found && spec.useLoaderDir && _stricmp(primaryDir, gameDir) != 0) {
        _snprintf_s(full, sizeof(full), _TRUNCATE, "%s\\%s", gameDir, spec.fileName);
        found = TryGetNonEmptyFileAttr(full, outAttr);
    }
    if (found && outPath && outPathCap > 0) {
        strncpy_s(outPath, outPathCap, full, _TRUNCATE);
    }
    return found;
}

static void Fnv1aMixBytes(uint64_t& h, const void* ptr, size_t len)
{
    const unsigned char* p = static_cast<const unsigned char*>(ptr);
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= 1099511628211ULL;
    }
}

bool DiagLog_TryStatPrevCrashFile(const char* gameDir, const char* baseDir, unsigned int flagBit,
                                  char* outPath, size_t outPathCap, uint64_t* outWriteTime)
{
    if (outPath && outPathCap > 0) outPath[0] = '\0';
    if (outWriteTime) *outWriteTime = 0;
    if (!gameDir || !gameDir[0] || flagBit == 0) return false;

    for (const PrevCrashSpec& spec : kPrevCrashSpecs) {
        if ((spec.flagMask & flagBit) != flagBit) continue;
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        if (!TryStatPrevCrashSpec(gameDir, baseDir, spec, outPath, outPathCap, fad)) {
            return false;
        }
        if (outWriteTime) {
            ULARGE_INTEGER uli = {};
            uli.LowPart = fad.ftLastWriteTime.dwLowDateTime;
            uli.HighPart = fad.ftLastWriteTime.dwHighDateTime;
            *outWriteTime = static_cast<uint64_t>(uli.QuadPart);
        }
        return true;
    }
    return false;
}

uint64_t DiagLog_ComputePrevCrashFingerprintForFlags(const char* gameDir, const char* baseDir, unsigned int flags)
{
    if (!gameDir || !gameDir[0] || flags == 0) return 0;

    uint64_t h = 14695981039346656037ULL;
    bool anyFound = false;
    for (const PrevCrashSpec& spec : kPrevCrashSpecs) {
        if ((flags & spec.flagMask) == 0) continue;
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        if (!TryStatPrevCrashSpec(gameDir, baseDir, spec, nullptr, 0, fad)) continue;
        anyFound = true;
        Fnv1aMixBytes(h, spec.fileName, strlen(spec.fileName));
        Fnv1aMixBytes(h, &fad.nFileSizeHigh, sizeof(fad.nFileSizeHigh));
        Fnv1aMixBytes(h, &fad.nFileSizeLow, sizeof(fad.nFileSizeLow));
        Fnv1aMixBytes(h, &fad.ftLastWriteTime, sizeof(fad.ftLastWriteTime));
    }
    if (!anyFound) return 0;
    return h != 0 ? h : 1ULL;
}

bool DiagLog_MarkerHasFingerprint(const char* markerPath, uint64_t fp)
{
    if (!markerPath || !markerPath[0] || fp == 0) return false;
    FILE* f = nullptr;
    if (fopen_s(&f, markerPath, "r") != 0 || !f) return false;
    char line[64] = {};
    bool matched = false;
    for (int i = 0; i < 8 && fgets(line, sizeof(line), f); ++i) {
        const uint64_t saved = static_cast<uint64_t>(_strtoui64(line, nullptr, 16));
        if (saved != 0 && saved == fp) {
            matched = true;
            break;
        }
    }
    fclose(f);
    return matched;
}

void DiagLog_MarkerRecordFingerprint(const char* markerPath, uint64_t fp)
{
    if (!markerPath || !markerPath[0] || fp == 0) return;
    std::vector<uint64_t> history;
    FILE* rf = nullptr;
    if (fopen_s(&rf, markerPath, "r") == 0 && rf) {
        char line[64] = {};
        for (int i = 0; i < 8 && fgets(line, sizeof(line), rf); ++i) {
            const uint64_t saved = static_cast<uint64_t>(_strtoui64(line, nullptr, 16));
            if (saved != 0 && saved != fp) {
                history.push_back(saved);
            }
        }
        fclose(rf);
    }
    while (history.size() > 3) {
        history.erase(history.begin());
    }
    history.push_back(fp);

    FILE* f = nullptr;
    if (fopen_s(&f, markerPath, "w") != 0 || !f) return;
    for (uint64_t v : history) {
        fprintf(f, "%016llX\n", static_cast<unsigned long long>(v));
    }
    fclose(f);
}

bool DiagLog_DetectPrevCrashOrDesync(void)
{
    return DiagLog_DetectPrevCrashFlagsForDir(g_gameDir, DiagLog_GetLoaderBaseDir()) != 0;
}

bool DiagLog_ConsumeFreshPrevCrashForPeer(const char* gameDir, const char* baseDir)
{
    if (!gameDir || !gameDir[0]) return false;

    const unsigned int rawFlags = DiagLog_DetectPrevCrashFlagsForDir(gameDir, baseDir);
    if (rawFlags == 0) return false;

    char markerPath[MAX_PATH] = {};
    _snprintf_s(markerPath, sizeof(markerPath), _TRUNCATE, "%s\\RepublicMP_PrevCrashSent.marker", gameDir);

    unsigned int freshFlags = rawFlags;
    uint64_t lastOnlyFp = 0;
    if ((freshFlags & DIAG_PREV_CRASH_LAST_FILE) != 0) {
        lastOnlyFp = DiagLog_ComputePrevCrashFingerprintForFlags(gameDir, baseDir, DIAG_PREV_CRASH_LAST_FILE);
        if (lastOnlyFp != 0 && DiagLog_MarkerHasFingerprint(markerPath, lastOnlyFp)) {
            freshFlags &= ~DIAG_PREV_CRASH_LAST_FILE;
        }
    }
    if (freshFlags == 0) return false;

    const uint64_t freshFp = DiagLog_ComputePrevCrashFingerprintForFlags(gameDir, baseDir, freshFlags);
    if (freshFp != 0 && DiagLog_MarkerHasFingerprint(markerPath, freshFp)) {
        return false;
    }

    if (freshFp != 0) {
        DiagLog_MarkerRecordFingerprint(markerPath, freshFp);
    }
    if ((freshFlags & DIAG_PREV_CRASH_LAST_FILE) != 0 &&
        lastOnlyFp != 0 && lastOnlyFp != freshFp) {
        DiagLog_MarkerRecordFingerprint(markerPath, lastOnlyFp);
    }
    return true;
}

bool DiagLog_HasPrevCrashOrDesyncLog(void)
{
    static bool s_checkedAndSent = false;
    if (s_checkedAndSent || !g_gameDir[0]) return false;
    if (DiagLog_ConsumeFreshPrevCrashForPeer(g_gameDir, DiagLog_GetLoaderBaseDir())) {
        s_checkedAndSent = true;
        return true;
    }
    return false;
}

struct ClientLogBundleSpec {
    const char* fileName;
    bool allowBaseFallback;
    bool excludeOnDesync;
};

static constexpr ClientLogBundleSpec kClientBundleSpecs[5] = {
    { "tesmioloader.log",                true,  false },
    { "tesmioloader.prev.log",           true,  true  },
    { "RepublicMP_Diagnostics.log",      false, false },
    { "RepublicMP_Diagnostics.prev.log", false, true  },
    { "RepublicMP_LastCrash.log",        false, true  }
};

static void CollectClientLogBundleEntries(const char* gameDir, const char* baseDir,
                                          bool isDesync, std::vector<unsigned char>& outRawEntries)
{
    static constexpr size_t kMaxTailPerFile = 256u * 1024u;
    outRawEntries.clear();
    outRawEntries.reserve(512u * 1024u);

    for (const ClientLogBundleSpec& spec : kClientBundleSpecs) {
        if (isDesync && spec.excludeOnDesync) {
            continue;
        }
        char path[MAX_PATH] = {};
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", gameDir, spec.fileName);
        std::vector<unsigned char> content;
        DiagLog_ReadFileTail(path, kMaxTailPerFile, content);
        if (content.empty() && spec.allowBaseFallback && baseDir && baseDir[0]) {
            _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", baseDir, spec.fileName);
            DiagLog_ReadFileTail(path, kMaxTailPerFile, content);
        }
        if (content.empty()) {
            continue;
        }

        RemoteLogFileEntry entry = {};
        strncpy_s(entry.fileName, spec.fileName, _TRUNCATE);
        entry.size = static_cast<unsigned int>(content.size());
        const size_t off = outRawEntries.size();
        outRawEntries.resize(off + sizeof(entry) + content.size());
        memcpy(outRawEntries.data() + off, &entry, sizeof(entry));
        memcpy(outRawEntries.data() + off + sizeof(entry), content.data(), content.size());
    }
}

void DiagLog_FormatLocalPeerIdentity(char* outTag, size_t outCap, const char* fallbackTag,
                                     bool ignoreDefaultHostLanName)
{
    if (!outTag || outCap == 0) return;
    const std::string stmName = SteamP2P_GetLocalPersonaNameCopy();
    const uint64_t stmId = SteamP2P_GetLocalSteamId();
    if (!stmName.empty() && stmId != 0) {
        _snprintf_s(outTag, outCap, _TRUNCATE, "%s (%llu)",
                    stmName.c_str(), static_cast<unsigned long long>(stmId));
        return;
    }
    const std::string localName = LanDiscovery_GetLocalDisplayName();
    if (!localName.empty() && (!ignoreDefaultHostLanName || localName != "Host")) {
        _snprintf_s(outTag, outCap, _TRUNCATE, "%s (LAN)", localName.c_str());
        return;
    }
    strncpy_s(outTag, outCap, (fallbackTag && fallbackTag[0]) ? fallbackTag : "Player", _TRUNCATE);
}

bool DiagLog_BuildClientLogBundleForDir(const char* gameDir, const char* baseDir,
                                        std::vector<unsigned char>& outPayload, const char* reason)
{
    outPayload.clear();
    if (!gameDir || !gameDir[0]) return false;

    const bool isDesync = (reason != nullptr && _stricmp(reason, "DESYNC") == 0);
    std::vector<unsigned char> rawEntries;
    CollectClientLogBundleEntries(gameDir, baseDir, isDesync, rawEntries);
    if (rawEntries.empty()) return false;

    RemoteLogBundleHeader hdr = {};
    memcpy(hdr.magic, "RPMPLOG1", 8);
    strncpy_s(hdr.reason, (reason && reason[0]) ? reason : "SESSION", _TRUNCATE);
    DiagLog_FormatLocalPeerIdentity(hdr.peerName, sizeof(hdr.peerName), "Client", true);
    hdr.rawSize = static_cast<unsigned int>(rawEntries.size());

    static constexpr size_t kMaxWireBytes = 900u * 1024u;
    const mz_ulong rawLen = static_cast<mz_ulong>(rawEntries.size());
    const mz_ulong compBound = mz_compressBound(rawLen);
    std::vector<unsigned char> compBuf(compBound);
    mz_ulong compLen = compBound;
    if (mz_compress2(compBuf.data(), &compLen, rawEntries.data(), rawLen, MZ_DEFAULT_COMPRESSION) == MZ_OK &&
        compLen < rawLen && sizeof(hdr) + compLen <= kMaxWireBytes) {
        hdr.compSize = static_cast<unsigned int>(compLen);
        outPayload.resize(sizeof(hdr) + compLen);
        memcpy(outPayload.data(), &hdr, sizeof(hdr));
        memcpy(outPayload.data() + sizeof(hdr), compBuf.data(), compLen);
    } else if (sizeof(hdr) + rawEntries.size() <= kMaxWireBytes) {
        hdr.compSize = 0;
        outPayload.resize(sizeof(hdr) + rawEntries.size());
        memcpy(outPayload.data(), &hdr, sizeof(hdr));
        memcpy(outPayload.data() + sizeof(hdr), rawEntries.data(), rawEntries.size());
    } else {
        return false;
    }

    DiagLog_Printf("REMLOG", "Packaged client log bundle (reason='%s', raw=%u B, wire=%u B)",
                   hdr.reason, hdr.rawSize, static_cast<unsigned int>(outPayload.size()));
    return true;
}

bool DiagLog_BuildClientLogBundle(std::vector<unsigned char>& outPayload, const char* reason)
{
    outPayload.clear();
    if (!TwoStates_GetSendClientLogs() || !g_gameDir[0]) return false;

    DiagLog_Flush();
    DumpLiveSnapshot("LOGSEND");
    return DiagLog_BuildClientLogBundleForDir(g_gameDir, DiagLog_GetLoaderBaseDir(), outPayload, reason);
}

bool DiagLog_IsSafeRemoteLogFileName(const char* name)
{
    if (!name || !name[0]) return false;
    const size_t len = strnlen(name, 48);
    if (len == 0 || len >= 48) return false;
    if (name[0] == '.' || name[0] == ' ' || name[len - 1] == '.' || name[len - 1] == ' ') {
        return false;
    }
    if (strstr(name, "..") != nullptr) return false;
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = (unsigned char)name[i];
        if (c < 0x20u || c == 0x7Fu) return false;
        switch (c) {
            case '<': case '>': case ':': case '"':
            case '/': case '\\': case '|': case '?': case '*':
                return false;
            default:
                break;
        }
    }
    char stem[48] = {};
    size_t stemLen = 0;
    while (stemLen < len && name[stemLen] != '.') {
        stem[stemLen] = name[stemLen];
        ++stemLen;
    }
    stem[stemLen] = '\0';
    static const char* const kReservedNames[] = {
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
    };
    for (const char* reserved : kReservedNames) {
        if (_stricmp(stem, reserved) == 0) return false;
    }
    return true;
}

static bool DecompressRemoteLogBundlePayload(const RemoteLogBundleHeader& hdr,
                                             const unsigned char* body, size_t bodySize,
                                             std::vector<unsigned char>& outRawBuf)
{
    outRawBuf.clear();
    if (hdr.compSize > 0) {
        if (bodySize < hdr.compSize) return false;
        outRawBuf.resize(hdr.rawSize);
        mz_ulong destLen = static_cast<mz_ulong>(hdr.rawSize);
        if (mz_uncompress(outRawBuf.data(), &destLen, body, static_cast<mz_ulong>(hdr.compSize)) != MZ_OK ||
            destLen != hdr.rawSize) {
            DiagLog_Printf("REMLOG", "Failed to decompress remote client log bundle");
            outRawBuf.clear();
            return false;
        }
        return true;
    }
    if (bodySize < hdr.rawSize) return false;
    outRawBuf.assign(body, body + hdr.rawSize);
    return true;
}

static void SanitizeRemoteLogReasonToken(const char* rawReason, size_t rawCap,
                                         char* outClean, size_t outCap)
{
    if (!outClean || outCap == 0) return;
    memset(outClean, 0, outCap);
    const size_t copyCap = (rawCap < outCap - 1) ? rawCap : (outCap - 1);
    memcpy(outClean, rawReason, copyCap);
    for (char* p = outClean; *p; ++p) {
        const char c = *p;
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || (c == '_');
        if (!ok) *p = '_';
    }
    if (!outClean[0]) {
        strncpy_s(outClean, outCap, "CLIENT", _TRUNCATE);
    }
}

static bool IsDisallowedDesyncRemoteFile(const char* fileName)
{
    if (!fileName || !fileName[0]) return true;
    if (_stricmp(fileName, "RepublicMP_LastCrash.log") == 0) return true;
    const size_t len = strlen(fileName);
    constexpr size_t kPrevSuffixLen = 9u; // ".prev.log"
    return len >= kPrevSuffixLen && _stricmp(fileName + (len - kPrevSuffixLen), ".prev.log") == 0;
}

static int UnpackRemoteLogEntriesToDir(const std::vector<unsigned char>& rawBuf,
                                       const char* sessionDir, bool skipPrevAndCrash)
{
    size_t pos = 0;
    int filesSaved = 0;
    while (pos + sizeof(RemoteLogFileEntry) <= rawBuf.size()) {
        RemoteLogFileEntry entry = {};
        memcpy(&entry, rawBuf.data() + pos, sizeof(entry));
        entry.fileName[sizeof(entry.fileName) - 1] = '\0';
        pos += sizeof(RemoteLogFileEntry);
        if (pos + entry.size > rawBuf.size()) break;

        if (DiagLog_IsSafeRemoteLogFileName(entry.fileName) &&
            (!skipPrevAndCrash || !IsDisallowedDesyncRemoteFile(entry.fileName))) {
            char outPath[MAX_PATH] = {};
            _snprintf_s(outPath, sizeof(outPath), _TRUNCATE, "%s\\%s", sessionDir, entry.fileName);
            FILE* fOut = nullptr;
            if (fopen_s(&fOut, outPath, "wb") == 0 && fOut) {
                fwrite(rawBuf.data() + pos, 1, entry.size, fOut);
                fclose(fOut);
                ++filesSaved;
            }
        }
        pos += entry.size;
    }
    return filesSaved;
}

bool DiagLog_SaveRemoteClientLogBundleToDir(const char* gameDir, const void* data, size_t size,
                                            int playerSlot, char* outSessionDir, size_t outSessionDirCap)
{
    if (outSessionDir && outSessionDirCap > 0) outSessionDir[0] = '\0';
    if (!data || size < sizeof(RemoteLogBundleHeader) || !gameDir || !gameDir[0]) return false;
    const auto* hdr = static_cast<const RemoteLogBundleHeader*>(data);
    if (memcmp(hdr->magic, "RPMPLOG1", 8) != 0) return false;
    if (hdr->rawSize == 0 || hdr->rawSize > (4u << 20)) return false;

    const auto* body = static_cast<const unsigned char*>(data) + sizeof(RemoteLogBundleHeader);
    const size_t bodySize = size - sizeof(RemoteLogBundleHeader);
    std::vector<unsigned char> rawBuf;
    if (!DecompressRemoteLogBundlePayload(*hdr, body, bodySize, rawBuf)) {
        return false;
    }

    char reasonClean[32] = {};
    SanitizeRemoteLogReasonToken(hdr->reason, sizeof(hdr->reason) - 1, reasonClean, sizeof(reasonClean));
    char peerSafe[64] = {};
    memcpy(peerSafe, hdr->peerName, sizeof(peerSafe) - 1);

    char baseRemoteDir[MAX_PATH] = {};
    _snprintf_s(baseRemoteDir, sizeof(baseRemoteDir), _TRUNCATE, "%s\\RemoteLogs", gameDir);
    CreateDirectoryA(baseRemoteDir, nullptr);

    const int cleanSlot = (playerSlot > 0) ? playerSlot : 0;
    const unsigned int seq = static_cast<unsigned int>(
        g_remoteLogBundleSeq.fetch_add(1u, std::memory_order_relaxed) + 1u);

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    char sessionDir[MAX_PATH] = {};
    _snprintf_s(sessionDir, sizeof(sessionDir), _TRUNCATE,
                "%s\\%s_P%d_%04d%02d%02d_%02d%02d%02d_%03d_%u",
                baseRemoteDir, reasonClean, cleanSlot,
                st.wYear, st.wMonth, st.wDay,
                st.wHour, st.wMinute, st.wSecond,
                st.wMilliseconds, seq);
    CreateDirectoryA(sessionDir, nullptr);

    char infoPath[MAX_PATH] = {};
    _snprintf_s(infoPath, sizeof(infoPath), _TRUNCATE, "%s\\info.txt", sessionDir);
    FILE* fInfo = nullptr;
    if (fopen_s(&fInfo, infoPath, "wb") == 0 && fInfo) {
        fprintf(fInfo, "Reason: %s\r\nPlayerSlot: %d\r\nPeer: %s\r\nReceived: %04d-%02d-%02d %02d:%02d:%02d.%03d\r\n",
                reasonClean, cleanSlot, peerSafe,
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        fclose(fInfo);
    }

    const bool skipPrevAndCrash = (_stricmp(reasonClean, "DESYNC") == 0);
    const int filesSaved = UnpackRemoteLogEntriesToDir(rawBuf, sessionDir, skipPrevAndCrash);
    if (filesSaved == 0) {
        DeleteFileA(infoPath);
        RemoveDirectoryA(sessionDir);
        return false;
    }

    if (outSessionDir && outSessionDirCap > 0) {
        strncpy_s(outSessionDir, outSessionDirCap, sessionDir, _TRUNCATE);
    }
    DiagLog_Printf("REMLOG", "Saved %d remote client log file(s) from '%s' (slot=%d, reason=%s) to %s",
                   filesSaved, peerSafe, cleanSlot, reasonClean, sessionDir);
    QueueOrEmitRemoteLogToast(cleanSlot, reasonClean);
    return true;
}

bool DiagLog_SaveRemoteClientLogBundleEx(const void* data, size_t size, int playerSlot)
{
    return DiagLog_SaveRemoteClientLogBundleToDir(g_gameDir, data, size, playerSlot, nullptr, 0);
}

bool DiagLog_SaveRemoteClientLogBundle(const void* data, size_t size)
{
    return DiagLog_SaveRemoteClientLogBundleEx(data, size, 0);
}

