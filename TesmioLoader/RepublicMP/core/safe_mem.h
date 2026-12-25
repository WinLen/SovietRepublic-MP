// SPDX-License-Identifier: GPL-3.0-only
// Thread-safe synchronization primitives and POD-only SEH memory helpers.
// Strictly follows AGENTS.md Rule #1 (MSVC C2712: no C++ destructors inside __try functions).
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <atomic>
#include "tesmio_api.h"
#include "diag_log.h"

// ---------------------------------------------------------------------------
// Thread-Safe Lazy CRITICAL_SECTION Initialization via Windows INIT_ONCE
// ---------------------------------------------------------------------------

inline BOOL CALLBACK TsmInitCsOnceCallback(PINIT_ONCE, PVOID param, PVOID*)
{
    InitializeCriticalSection((CRITICAL_SECTION*)param);
    return TRUE;
}

inline void TsmEnsureCriticalSection(INIT_ONCE* once, CRITICAL_SECTION* cs)
{
    InitOnceExecuteOnce(once, TsmInitCsOnceCallback, cs, nullptr);
}

// RAII Critical Section guard for use in non-SEH functions.
struct TsmScopedCsLock {
    CRITICAL_SECTION* cs;
    TsmScopedCsLock(INIT_ONCE* once, CRITICAL_SECTION* targetCs) : cs(targetCs)
    {
        TsmEnsureCriticalSection(once, cs);
        EnterCriticalSection(cs);
    }
    ~TsmScopedCsLock()
    {
        LeaveCriticalSection(cs);
    }
    TsmScopedCsLock(const TsmScopedCsLock&) = delete;
    TsmScopedCsLock& operator=(const TsmScopedCsLock&) = delete;
};

// ---------------------------------------------------------------------------
// POD-only SEH Memory Access Helpers (MSVC C2712 compliant)
// ---------------------------------------------------------------------------

inline bool SafeMemcpyPod(void* dst, const void* src, size_t bytes)
{
    if (bytes == 0) return true;
    if (!dst || !src) return false;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        memcpy(dst, src, bytes);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

inline bool SafeBytesMatch(const void* addr, const void* expected, size_t bytes)
{
    if (bytes == 0) return true;
    if (!addr || !expected) return false;
    bool match = false;
    DiagLog_BeginSafeSeh();
    __try {
        match = (memcmp(addr, expected, bytes) == 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        match = false;
    }
    DiagLog_EndSafeSeh();
    return match;
}

inline std::atomic<const TsmOriginalCodeApi*>& SafeMem_OriginalCodeApiSlot()
{
    static std::atomic<const TsmOriginalCodeApi*> s_origCodeApi{nullptr};
    return s_origCodeApi;
}

inline void SafeMem_BindOriginalCode(const TsmHost* host)
{
    const TsmOriginalCodeApi* api = nullptr;
    if (host && host->consume) {
        api = static_cast<const TsmOriginalCodeApi*>(
            host->consume(TSM_SERVICE_ORIGINAL_CODE, TSM_ORIGINAL_CODE_VERSION));
    }
    SafeMem_OriginalCodeApiSlot().store(api, std::memory_order_release);
}

inline bool SafeOriginalBytesMatch(const void* addr, const void* expected, size_t bytes)
{
    if (bytes == 0) return true;
    if (!addr || !expected) return false;
    const TsmOriginalCodeApi* origApi = SafeMem_OriginalCodeApiSlot().load(std::memory_order_acquire);
    if (origApi && origApi->matchOriginalBytes &&
        origApi->matchOriginalBytes(addr, expected, bytes) != 0) {
        return true;
    }
    return SafeBytesMatch(addr, expected, bytes);
}

struct TsmRoutineSig {
    unsigned rva;
    unsigned char entry[16];
    unsigned size; // 0 means 16
};

inline bool TsmCheckRoutineTable(const uint8_t* exeBase, int* readyState,
                                 const TsmRoutineSig* table, size_t count,
                                 unsigned* outFailedRva = nullptr)
{
    if (!exeBase || !readyState || !table) return false;
    if (*readyState < 0) {
        *readyState = 1;
        for (size_t i = 0; i < count; ++i) {
            size_t len = table[i].size ? table[i].size : 16u;
            if (!SafeOriginalBytesMatch(exeBase + table[i].rva, table[i].entry, len)) {
                if (outFailedRva) *outFailedRva = table[i].rva;
                *readyState = 0;
                break;
            }
        }
    }
    return *readyState == 1;
}

template <typename T>
inline bool SafeReadPod(const void* src, T* outVal)
{
    return SafeMemcpyPod(outVal, src, sizeof(T));
}

template <typename T>
inline bool SafeWritePod(void* dst, const T& val)
{
    return SafeMemcpyPod(dst, &val, sizeof(T));
}

inline bool SafeIsWorldLoaded(const void* exeBase)
{
    if (!exeBase) return false;
    const uint8_t* base = (const uint8_t*)exeBase;
    uintptr_t b = 0, e = 0;
    return SafeReadPod(base + 0xA30AD8, &b) && SafeReadPod(base + 0xA30AE0, &e) && b != 0 && e != 0;
}

inline bool SafeIsToolGuardBusy(uintptr_t worldThisPtr)
{
    if (!worldThisPtr) return false;
    const uint8_t* w = (const uint8_t*)worldThisPtr;
    uint8_t g1 = 0, g2 = 0, g3 = 0;
    if (!SafeReadPod(w + 0xFEC, &g1) || !SafeReadPod(w + 0xFEE, &g2) || !SafeReadPod(w + 0xFF3, &g3))
        return false;
    return (g1 != 0) || (g2 != 0) || (g3 != 0);
}

// Safely counts elements in an MSVC x64 std::vector header { begin, end, cap }.
inline long long SafeCountStdVector(const void* vecHeader, size_t elemSize, long long maxElements = 2000000LL)
{
    if (!vecHeader || elemSize == 0) return 0;
    uintptr_t ptrs[2] = { 0, 0 };
    if (!SafeMemcpyPod(ptrs, vecHeader, sizeof(ptrs))) return 0;
    if (ptrs[0] == 0 || ptrs[1] < ptrs[0]) return 0;
    uintptr_t byteDiff = ptrs[1] - ptrs[0];
    if ((byteDiff % elemSize) != 0) return 0;
    long long n = (long long)(byteDiff / elemSize);
    if (n < 0 || n > maxElements) return 0;
    return n;
}

// Invariant #12 (AGENTS.md): Detects x64 heap/module pointers in a 64-bit word,
// including low Windows x64 segment heap addresses below 4 GB (high == 0, v >= 0x00100000)
// and in the low 1 TB range (high < 0x100). All pointers require 8-byte alignment
// ((v & 7u) == 0u) and canonical user-space range (high <= 0x7FFF).
// Low addresses (high < 0x100, including < 4 GB) are pre-validated with VirtualQuery
// (MEM_COMMIT + readable non-PAGE_GUARD) + SafeMemcpyPod probe so unmapped 32-bit
// scalar/float pairs (e.g. {1.0f, 0} = 0x3F800000, {10, 0} = 0xA, 0x0000000A00000000)
// return false without raising a first-chance EXCEPTION_ACCESS_VIOLATION in VEH,
// while genuine Windows x64 sub-4 GB heap pointers (e.g. 0x000000005FED0100) return true.
inline bool IsPointerLikeX64(uint64_t v)
{
    if (v < 0x00100000ULL)
        return false;
    unsigned high = (unsigned)(v >> 32);
    if (high > 0x7FFFu)
        return false;
    if ((v & 7u) != 0u)
        return false;
    if (high >= 0x100u)
        return true;
    return SafeMem_IsLowPtrValidCached(v);
}

inline bool IsCanonicalAlignedPtrX64(const void* p, size_t align = sizeof(void*))
{
    if (!p)
        return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
    if (addr < 0x00100000ULL)
        return false;
    if ((addr >> 32) > 0x7FFFu)
        return false;
    return (align <= 1u) || ((addr & (align - 1u)) == 0u);
}

// Validates a C3D_MATERIAL pointer before SaveOriginalValues/ChangeValuesTo/RestoreOriginalValues.
inline bool SafeIsValidMaterial(const void* mat)
{
    if (!mat) return false;
    if (((uintptr_t)mat & 7u) != 0u) return false;
    uintptr_t addr = (uintptr_t)mat;
    if (!IsPointerLikeX64((uint64_t)addr)) return false;

    // std::vector<C3D_SUBMATERIAL> header at offset 0: { begin, end, cap }
    uintptr_t ptrs[2] = { 0, 0 };
    if (!SafeMemcpyPod(ptrs, mat, sizeof(ptrs))) return false;
    uintptr_t b = ptrs[0];
    uintptr_t e = ptrs[1];

    if (b == 0 && e == 0) return true;
    if (b == e) return IsPointerLikeX64((uint64_t)b);
    if (b > e) return false;

    uintptr_t diff = e - b;
    // sizeof(C3D_SUBMATERIAL) is 552 (0x228) bytes
    if ((diff % 552u) != 0) return false;
    uintptr_t count = diff / 552u;
    if (count > 1024u) return false;

    if (!IsPointerLikeX64((uint64_t)b) || !IsPointerLikeX64((uint64_t)e)) return false;

    // Probe first submaterial structure to verify readable memory
    uint8_t probe[16];
    return SafeMemcpyPod(probe, (const void*)b, sizeof(probe));
}

// Safely removes all occurrences of `targetPtr` from an MSVC x64 std::vector<uintptr_t>
// header { begin, end, cap }. If `aux4ByteVecHeader` is non-null and holds the same
// element count of 4-byte entries (e.g., BLD_ASSIGNED_SITES + BLD_ASSIGNED_DISTS),
// removes the corresponding indices in lockstep. Returns number of erased elements.
inline size_t SafeErasePtrFromVector(void* vecHeader, uintptr_t targetPtr,
                                     size_t maxElements = 65536u,
                                     void* aux4ByteVecHeader = nullptr)
{
    if (!vecHeader || !IsPointerLikeX64(reinterpret_cast<uint64_t>(vecHeader))) return 0;
    uintptr_t ptrs[2] = { 0, 0 };
    if (!SafeMemcpyPod(ptrs, vecHeader, sizeof(ptrs))) return 0;
    const uintptr_t begin = ptrs[0];
    const uintptr_t end = ptrs[1];
    if (!begin || end <= begin || ((end - begin) % sizeof(uintptr_t)) != 0) return 0;
    const size_t count = static_cast<size_t>((end - begin) / sizeof(uintptr_t));
    if (count == 0 || count > maxElements) return 0;
    if (!IsPointerLikeX64(static_cast<uint64_t>(begin)) ||
        !IsPointerLikeX64(static_cast<uint64_t>(end - sizeof(uintptr_t)))) {
        return 0;
    }

    uintptr_t auxPtrs[2] = { 0, 0 };
    bool syncAux = false;
    if (aux4ByteVecHeader && IsPointerLikeX64(reinterpret_cast<uint64_t>(aux4ByteVecHeader)) &&
        SafeMemcpyPod(auxPtrs, aux4ByteVecHeader, sizeof(auxPtrs))) {
        const uintptr_t auxB = auxPtrs[0];
        const uintptr_t auxE = auxPtrs[1];
        if (auxB && auxE > auxB && ((auxE - auxB) % sizeof(uint32_t)) == 0 &&
            static_cast<size_t>((auxE - auxB) / sizeof(uint32_t)) == count &&
            IsPointerLikeX64(static_cast<uint64_t>(auxB))) {
            const uintptr_t lastAux = auxE - sizeof(uint32_t);
            if (IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(lastAux), sizeof(uint32_t)) &&
                IsPointerLikeX64(static_cast<uint64_t>(lastAux & ~uintptr_t(7)))) {
                syncAux = true;
            }
        }
    }

    size_t erased = 0;
    DiagLog_BeginSafeSeh();
    __try {
        uintptr_t* arr = reinterpret_cast<uintptr_t*>(begin);
        uint32_t* auxArr = syncAux ? reinterpret_cast<uint32_t*>(auxPtrs[0]) : nullptr;
        size_t writeIdx = 0;
        for (size_t i = 0; i < count; ++i) {
            if (arr[i] == targetPtr) {
                ++erased;
                continue;
            }
            if (writeIdx != i) {
                arr[writeIdx] = arr[i];
                if (auxArr) auxArr[writeIdx] = auxArr[i];
            }
            ++writeIdx;
        }
        if (erased > 0) {
            *reinterpret_cast<uintptr_t*>(reinterpret_cast<uint8_t*>(vecHeader) + sizeof(uintptr_t)) =
                begin + writeIdx * sizeof(uintptr_t);
            if (auxArr) {
                *reinterpret_cast<uintptr_t*>(reinterpret_cast<uint8_t*>(aux4ByteVecHeader) + sizeof(uintptr_t)) =
                    auxPtrs[0] + writeIdx * sizeof(uint32_t);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        erased = 0;
    }
    DiagLog_EndSafeSeh();
    return erased;
}

inline bool SafeReadPtrVecBounds(const void* vecHdr, uintptr_t* outBegin, size_t* outCount,
                                 size_t maxCount = 200000u)
{
    if (outBegin) *outBegin = 0;
    if (outCount) *outCount = 0;
    if (!vecHdr || !outBegin || !outCount) return false;
    uintptr_t bounds[2] = {};
    if (!SafeMemcpyPod(bounds, vecHdr, sizeof(bounds))) return false;
    if (bounds[0] == 0 || bounds[1] <= bounds[0]) return false;
    if ((bounds[0] & 7u) != 0 || (bounds[1] & 7u) != 0 || !IsPointerLikeX64(bounds[0])) return false;
    const size_t count = static_cast<size_t>((bounds[1] - bounds[0]) / sizeof(void*));
    if (count == 0 || count > maxCount) return false;
    *outBegin = bounds[0];
    *outCount = count;
    return true;
}
