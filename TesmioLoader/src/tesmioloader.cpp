// tesmioloader - mod gate for Workers & Resources: Soviet Republic
//
// This file is the host, and only the host: code execution and a virtual file
// system over the game's data, both built out of import-table swaps; the
// generic IAT and inline-hooking primitives every plugin patches through; the
// crash guard that keeps a bad offset in injected UI code from taking the game
// down silently; and the plugin loader itself, which hands each DLL in
// plugins\ a versioned table of the above (tesmio_api.h) and nothing more.
//
// It used to be more than that. The very first version of this project hooked
// the game's own resource-name resolver inline, right here, to read out the
// real resource enum and hand back a reserved slot index for names the base
// game had never heard of - the resolver found by taking the one code
// reference to "ResourceGet - not found %s" and reading the function bounds
// out of the exception table. That hook, the resource record layout behind it
// and everything deposit-shaped moved out into plugins\resources and
// plugins\deposits as the plugin architecture took shape (see
// docs/09-plugins.md); nothing resource- or deposit-specific belongs here any
// more, and none of the addresses below are resource or deposit ones. The
// per-texel deposit-map probe further down (`probe_map`, `probe_texel`) looks
// like an exception, but it is not a feature - it is a diagnostic that hooks
// raw file and texture calls no plugin API exposes, kept here because only the
// host sees those calls at all, and left off by default.

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <time.h>
#include <intrin.h>
#include <stdint.h>

#include "tesmio_api.h"
#include "tesmio_crypto.h"

#if defined(__has_include)
#  if __has_include("tesmio_pubkey.h")
#    define TSM_LOADER_HAS_EMBEDDED_PUBKEY 1
#    include "tesmio_pubkey.h"
#  endif
#endif
#ifndef TSM_LOADER_HAS_EMBEDDED_PUBKEY
#  define TSM_LOADER_HAS_EMBEDDED_PUBKEY 0
#endif

// The save-manifest warning box is the only user32 call in the DLL; a pragma
// here keeps build.bat's kernel32-only link line untouched.
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")

// ---------------------------------------------------------------- exported names

#define SYM_READ_FILE   "?C3DHelp_ReadFileIntoBuffer@@YAHPEBDPEAPEADPEAI_N@Z"
#define SYM_FILE_EXISTS "?C3DHelp_CheckIfFileExist@@YA_NPEBD_N1@Z"
#define SYM_LOG_INFO    "?C3DLog_PrintInfo@@YAXPEADZZ"
#define SYM_LOG_WARN    "?C3DLog_PrintWarning@@YAXPEADZZ"
#define SYM_LOG_ERROR   "?C3DLog_PrintError@@YAXPEADZZ"

#define DLL_ENGINE "C3DDLL64.dll"
#define DLL_STDIO  "api-ms-win-crt-stdio-l1-1-0.dll"

// ---------------------------------------------------------------- state

static HMODULE          g_self;
static HMODULE          g_exe;
static BYTE*            g_exeBase;
static char             g_baseDir[MAX_PATH];
static char             g_gameDir[MAX_PATH];
static char             g_iniPath[MAX_PATH];    // baseDir\tesmioloader.ini
static char             g_vfsRoot[MAX_PATH];
static INIT_ONCE        g_lockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_lock;
static HANDLE           g_hLog   = INVALID_HANDLE_VALUE;
static HANDLE           g_hReads = INVALID_HANDLE_VALUE;
static bool             g_gameModeInit = false;
static bool             g_standaloneTestInit = false;

static BOOL CALLBACK InitLoaderLockOnceCb(PINIT_ONCE, PVOID param, PVOID*)
{
    InitializeCriticalSection((CRITICAL_SECTION*)param);
    return TRUE;
}

static void EnsureLoaderLock()
{
    InitOnceExecuteOnce(&g_lockOnce, InitLoaderLockOnceCb, &g_lock, NULL);
}

static int  g_traceReads  = 0;
static int  g_logGame     = 1;
static int  g_vfsEnabled  = 1;
static int  g_probeMap    = 0;    // guard-page probe for the deposit map
static int  g_saveManifest = 1;   // write/check tesmioloader.save.ini in saves
static LONG g_mapSeen     = 0;    // raised the moment a deposit map is opened
static DWORD WINAPI ProbeThread(LPVOID);
static void  AddMapCopy(BYTE* start, SIZE_T len, int stride, const char* how);
// The map is opened more than once - the engine takes it as a texture and the
// game reads it for itself, back to back. Tracking a single stream meant the
// second open overwrote the first and one of the buffers was never captured.
#define MAX_MAP_STREAMS 6
static FILE* g_mapFiles[MAX_MAP_STREAMS];
static char g_traceFilter[128] = "buildings_types";

static LONG g_nRedirects = 0;

// ---------------------------------------------------------------- logging

static void WriteTo(HANDLE h, const char* s, int len)
{
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    WriteFile(h, s, (DWORD)len, &w, NULL);
}

static void Logf(const char* fmt, ...)
{
    if (g_hLog == INVALID_HANDLE_VALUE) return;

    char body[4096];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(body, sizeof(body), _TRUNCATE, fmt, ap);
    va_end(ap);

    SYSTEMTIME t;
    GetLocalTime(&t);

    char line[4200];
    int n = _snprintf_s(line, sizeof(line), _TRUNCATE, "[%02d:%02d:%02d.%03d] %s\r\n",
                        t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, body);
    if (n <= 0) return;

    EnsureLoaderLock();
    EnterCriticalSection(&g_lock);
    WriteTo(g_hLog, line, n);
    LeaveCriticalSection(&g_lock);
}

static void TraceRead(const char* kind, const char* path, const char* note)
{
    if (!g_traceReads || g_hReads == INVALID_HANDLE_VALUE || !path) return;
    if (g_traceReads == 1 && g_traceFilter[0] && !strstr(path, g_traceFilter)) return;

    char line[1200];
    int n = _snprintf_s(line, sizeof(line), _TRUNCATE, "%-10s %s%s\r\n",
                        kind, path, note ? note : "");
    if (n <= 0) return;

    EnsureLoaderLock();
    EnterCriticalSection(&g_lock);
    WriteTo(g_hReads, line, n);
    LeaveCriticalSection(&g_lock);
}

// ---------------------------------------------------------------- virtual file system

static bool VfsResolve(const char* path, char* out, size_t n)
{
    if (!g_vfsEnabled || !g_vfsRoot[0] || !path || !path[0]) return false;
    if (path[1] == ':' || path[0] == '\\' || path[0] == '/') return false;
    if (path[0] == '.' && (path[1] == '/' || path[1] == '\\')) path += 2;

    char rel[MAX_PATH * 2];
    size_t i = 0;
    for (; path[i] && i < sizeof(rel) - 1; i++)
        rel[i] = (path[i] == '/') ? '\\' : path[i];
    rel[i] = 0;

    if (_snprintf_s(out, n, _TRUNCATE, "%s\\%s", g_vfsRoot, rel) < 0) return false;
    DWORD a = GetFileAttributesA(out);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static bool VfsResolveW(const wchar_t* path, wchar_t* out, size_t n)
{
    if (!g_vfsEnabled || !g_vfsRoot[0] || !path || !path[0]) return false;
    if (path[1] == L':' || path[0] == L'\\' || path[0] == L'/') return false;
    if (path[0] == L'.' && (path[1] == L'/' || path[1] == L'\\')) path += 2;

    wchar_t rel[MAX_PATH * 2];
    size_t i = 0;
    for (; path[i] && i < (sizeof(rel) / sizeof(rel[0])) - 1; i++)
        rel[i] = (path[i] == L'/') ? L'\\' : path[i];
    rel[i] = 0;

    wchar_t rootW[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, g_vfsRoot, -1, rootW, MAX_PATH);
    if (_snwprintf_s(out, n, _TRUNCATE, L"%s\\%s", rootW, rel) < 0) return false;

    DWORD a = GetFileAttributesW(out);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// ---------------------------------------------------------------- IAT hooking

static void** FindIatSlot(HMODULE mod, const char* dll, const char* fn)
{
    BYTE* base = (BYTE*)mod;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return NULL;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return NULL;

    IMAGE_DATA_DIRECTORY* dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir->VirtualAddress) return NULL;

    IMAGE_IMPORT_DESCRIPTOR* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir->VirtualAddress);
    for (; imp->Name; imp++)
    {
        if (_stricmp((const char*)(base + imp->Name), dll) != 0) continue;
        DWORD nameRva = imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk;
        IMAGE_THUNK_DATA* oft = (IMAGE_THUNK_DATA*)(base + nameRva);
        IMAGE_THUNK_DATA* ft  = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; oft->u1.AddressOfData; oft++, ft++)
        {
            if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME* ibn = (IMAGE_IMPORT_BY_NAME*)(base + oft->u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, fn) == 0) return (void**)&ft->u1.Function;
        }
    }
    return NULL;
}

static bool PatchIat(HMODULE mod, const char* dll, const char* fn,
                     void* repl, void** origOut, const char* label)
{
    void** slot = FindIatSlot(mod, dll, fn);
    if (!slot) { Logf("hook FAILED  %-22s (no import slot)", label); return false; }

    DWORD prot = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &prot))
    { Logf("hook FAILED  %-22s (VirtualProtect %lu)", label, GetLastError()); return false; }

    *origOut = *slot;
    *slot = repl;
    VirtualProtect(slot, sizeof(void*), prot, &prot);
    Logf("hook ok      %-22s orig=%p", label, *origOut);
    return true;
}

// (Inline hooking moved to canonical multi-plugin HookChainSite manager below.)

// ---------------------------------------------------------------- small helpers & near code slabs

static void Trim(char* s)
{
    char* p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    for (char* e = s + strlen(s); e > s; e--)
    {
        char c = e[-1];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
        e[-1] = 0;
    }
}

#define MAX_NEAR_ALLOCS 128
struct NearCodeSlab
{
    BYTE*  base;
    SIZE_T cap;
    SIZE_T used;
    bool   sharedStubSlab;
    bool   standaloneOwned;
};
static NearCodeSlab g_nearSlabs[MAX_NEAR_ALLOCS] = {};
static int          g_nearSlabCount = 0;

static bool IsWithinRel32Reach(const BYTE* a, const BYTE* b)
{
    intptr_t diff = (intptr_t)(a - b);
    if (diff < 0) diff = -diff;
    return diff <= (intptr_t)0x70000000LL;
}

static BYTE* AllocNearRawRegion(BYTE* anchor, SIZE_T size)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    SIZE_T gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000u;
    uintptr_t minAddr = (uintptr_t)si.lpMinimumApplicationAddress;
    uintptr_t maxAddr = (uintptr_t)si.lpMaximumApplicationAddress;
    uintptr_t anc     = ((uintptr_t)anchor) & ~((uintptr_t)gran - 1u);
    const SIZE_T maxRadius = (SIZE_T)0x76000000ULL;

    for (int dir = 0; dir < 2; ++dir)
    {
        SIZE_T delta = gran;
        while (delta < maxRadius)
        {
            uintptr_t want = 0;
            if (dir == 0)
            {
                if (anc < minAddr + delta) break;
                want = anc - delta;
            }
            else
            {
                if (anc > maxAddr - delta || want + size > maxAddr)
                {
                    if (anc + delta > maxAddr - size) break;
                }
                want = anc + delta;
            }
            if (want < minAddr || want + size > maxAddr)
            {
                delta += gran;
                continue;
            }

            MEMORY_BASIC_INFORMATION mbi;
            if (VirtualQuery((LPCVOID)want, &mbi, sizeof(mbi)) == sizeof(mbi))
            {
                if (mbi.State != MEM_FREE)
                {
                    uintptr_t regBase = (uintptr_t)mbi.BaseAddress;
                    uintptr_t regEnd  = regBase + mbi.RegionSize;
                    if (dir == 0)
                    {
                        if (anc <= regBase) { delta += gran; continue; }
                        SIZE_T skip = (SIZE_T)((anc - regBase) + gran);
                        skip = (skip + gran - 1u) & ~(gran - 1u);
                        delta = (skip > delta) ? skip : (delta + gran);
                    }
                    else
                    {
                        if (regEnd <= anc) { delta += gran; continue; }
                        SIZE_T skip = (SIZE_T)(regEnd - anc);
                        skip = (skip + gran - 1u) & ~(gran - 1u);
                        delta = (skip > delta) ? skip : (delta + gran);
                    }
                    continue;
                }
            }

            void* got = VirtualAlloc((LPVOID)want, size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (got && IsWithinRel32Reach((const BYTE*)got, anchor))
                return (BYTE*)got;
            if (got)
                VirtualFree(got, 0, MEM_RELEASE);
            delta += gran;
        }
    }
    return NULL;
}

static BYTE* AllocNearFromSlabs(BYTE* anchor, SIZE_T size, SIZE_T align, bool sharedStub)
{
    if (size == 0) size = 16;
    SIZE_T aligned = (size + align - 1u) & ~(align - 1u);

    EnsureLoaderLock();
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_nearSlabCount; ++i)
    {
        NearCodeSlab* s = &g_nearSlabs[i];
        if (!s->base || s->sharedStubSlab != sharedStub) continue;
        SIZE_T cur = (s->used + align - 1u) & ~(align - 1u);
        if (cur + aligned <= s->cap && IsWithinRel32Reach(s->base + cur, anchor))
        {
            BYTE* out = s->base + cur;
            s->used = cur + aligned;
            LeaveCriticalSection(&g_lock);
            return out;
        }
    }

    SIZE_T allocCap = (aligned > 0x10000u) ? ((aligned + 0xFFFFu) & ~(SIZE_T)0xFFFFu) : (SIZE_T)0x10000u;
    BYTE* raw = AllocNearRawRegion(anchor, allocCap);
    if (raw && g_nearSlabCount < MAX_NEAR_ALLOCS)
    {
        NearCodeSlab* s = &g_nearSlabs[g_nearSlabCount++];
        s->base            = raw;
        s->cap             = allocCap;
        s->used            = aligned;
        s->sharedStubSlab  = sharedStub;
        s->standaloneOwned = g_standaloneTestInit;
    }
    LeaveCriticalSection(&g_lock);
    return raw;
}

// Executable memory within +-2GB of an anchor, page-aligned so callers may
// independently VirtualProtect their returned cave without disturbing siblings.
static BYTE* AllocNear(BYTE* anchor, SIZE_T size)
{
    return AllocNearFromSlabs(anchor, size, 0x1000u, false);
}

static _Ret_maybenull_ _Post_writable_byte_size_(size) BYTE* AllocNearStub(BYTE* anchor, SIZE_T size)
{
    return AllocNearFromSlabs(anchor, size, 16u, true);
}

static void FreeStandaloneNearSlabs()
{
    int keep = 0;
    for (int i = 0; i < g_nearSlabCount && i < MAX_NEAR_ALLOCS; ++i)
    {
        if (g_nearSlabs[i].standaloneOwned)
        {
            BYTE* slabBase = g_nearSlabs[i].base;
            memset(&g_nearSlabs[i], 0, sizeof(g_nearSlabs[i]));
            if (slabBase)
                VirtualFree(slabBase, 0, MEM_RELEASE);
        }
        else
        {
            if (keep != i)
                memcpy(&g_nearSlabs[keep], &g_nearSlabs[i], sizeof(NearCodeSlab));
            ++keep;
        }
    }
    for (int k = keep; k < g_nearSlabCount && k < MAX_NEAR_ALLOCS; ++k)
        memset(&g_nearSlabs[k], 0, sizeof(NearCodeSlab));
    g_nearSlabCount = keep;
}

// ---------------------------------------------------------------- OriginalCodeSnapshot (TSM_SERVICE_ORIGINAL_CODE)

#define MAX_CODE_SNAPSHOTS 12
struct CodeSnapshotRegion
{
    const BYTE* liveBase;
    size_t      byteSize;
    BYTE*       snapBuf;
};
static CodeSnapshotRegion g_codeSnapshots[MAX_CODE_SNAPSHOTS];
static int                g_codeSnapshotCount = 0;

static const BYTE* FindSnapshotBytes(const void* liveAddr, size_t len)
{
    if (!liveAddr) return NULL;
    const BYTE* p = (const BYTE*)liveAddr;
    for (int i = 0; i < g_codeSnapshotCount; ++i)
    {
        const CodeSnapshotRegion* r = &g_codeSnapshots[i];
        if (!r->snapBuf || r->byteSize == 0) continue;
        if (p >= r->liveBase && p < r->liveBase + r->byteSize)
        {
            size_t off = (size_t)(p - r->liveBase);
            if (len <= r->byteSize - off)
                return r->snapBuf + off;
            return NULL;
        }
    }
    return NULL;
}

static bool CaptureCodeSnapshotRange(const BYTE* liveBase, size_t byteSize)
{
    if (!liveBase || byteSize == 0) return false;
    for (int i = 0; i < g_codeSnapshotCount; ++i)
    {
        if (g_codeSnapshots[i].liveBase == liveBase && g_codeSnapshots[i].byteSize == byteSize)
            return true;
    }
    if (g_codeSnapshotCount >= MAX_CODE_SNAPSHOTS) return false;

    BYTE* snap = (BYTE*)VirtualAlloc(NULL, byteSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!snap) return false;

    bool copied = false;
    __try
    {
        memcpy(snap, liveBase, byteSize);
        copied = true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        copied = false;
    }
    if (!copied)
    {
        VirtualFree(snap, 0, MEM_RELEASE);
        return false;
    }

    DWORD oldProt = 0;
    if (!VirtualProtect(snap, byteSize, PAGE_READONLY, &oldProt))
    {
        VirtualFree(snap, 0, MEM_RELEASE);
        return false;
    }

    CodeSnapshotRegion* r = &g_codeSnapshots[g_codeSnapshotCount++];
    r->liveBase = liveBase;
    r->byteSize = byteSize;
    r->snapBuf  = snap;
    return true;
}

static void CaptureModuleExecutableSections(HMODULE mod)
{
    if (!mod) return;
    const BYTE* base = (const BYTE*)mod;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec)
    {
        const DWORD execFlags = IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE;
        if ((sec->Characteristics & execFlags) == 0 && memcmp(sec->Name, ".text", 5) != 0)
            continue;
        size_t sz = sec->Misc.VirtualSize ? (size_t)sec->Misc.VirtualSize : (size_t)sec->SizeOfRawData;
        if (sz == 0) continue;
        CaptureCodeSnapshotRange(base + sec->VirtualAddress, sz);
    }
}

static void FreeAllCodeSnapshots()
{
    for (int i = 0; i < g_codeSnapshotCount && i < MAX_CODE_SNAPSHOTS; ++i)
    {
        BYTE* buf = g_codeSnapshots[i].snapBuf;
        memset(&g_codeSnapshots[i], 0, sizeof(g_codeSnapshots[i]));
        if (buf)
            VirtualFree(buf, 0, MEM_RELEASE);
    }
    g_codeSnapshotCount = 0;
}

static int oc_ReadOriginalBytes(const void* liveAddr, void* outBuf, size_t len)
{
    if (len == 0) return (liveAddr && outBuf) ? 1 : 0;
    if (!liveAddr || !outBuf) return 0;
    const BYTE* snap = FindSnapshotBytes(liveAddr, len);
    if (!snap) return 0;
    memcpy(outBuf, snap, len);
    return 1;
}

static int oc_MatchOriginalBytes(const void* liveAddr, const void* expected, size_t len)
{
    if (len == 0) return (liveAddr && expected) ? 1 : 0;
    if (!liveAddr || !expected) return 0;
    const BYTE* snap = FindSnapshotBytes(liveAddr, len);
    if (!snap) return 0;
    return (memcmp(snap, expected, len) == 0) ? 1 : 0;
}

static const TsmOriginalCodeApi kOriginalCodeApi = {
    oc_ReadOriginalBytes,
    oc_MatchOriginalBytes
};

// ---------------------------------------------------------------- x64 RIP-relative prologue relocator

enum X64RelocKind
{
    X64_RELOC_NONE = 0,
    X64_RELOC_RIP_DISP32,
    X64_RELOC_CALL_REL32,
    X64_RELOC_JMP_REL32,
    X64_RELOC_JCC_REL32,
    X64_RELOC_JMP_REL8,
    X64_RELOC_JCC_REL8
};

struct DecodedX64Insn
{
    size_t       srcOff;
    size_t       srcLen;
    size_t       dstOff;
    size_t       dstLen;
    X64RelocKind kind;
    size_t       dispOff;   // offset of disp32/rel32/rel8 inside src instruction
    int32_t      dispVal;   // signed displacement read from src instruction
    BYTE         jccCode;   // condition nibble 0..15 for Jcc
    int          internalTargetIdx; // >= 0 if branch target lands inside [0..stolen)
};

static bool DecodeOneByteOpSpec(BYTE op, bool has66, bool rexW, const BYTE* nextByte, bool haveNext,
                                X64RelocKind* outKind, bool* outModRm, size_t* outImm, BYTE* outCc)
{
    *outKind  = X64_RELOC_NONE;
    *outModRm = false;
    *outImm   = 0;
    *outCc    = 0;

    if ((op >= 0x50 && op <= 0x5F) || (op >= 0x90 && op <= 0x99) ||
        op == 0x9C || op == 0x9D || op == 0xC3 || op == 0xC9 || op == 0xCC ||
        op == 0xF8 || op == 0xF9 || op == 0xFC || op == 0xFD ||
        (op >= 0xA4 && op <= 0xA7) || (op >= 0xAA && op <= 0xAF))
    {
        return true;
    }
    if ((op & 0xC4) == 0x00) // 00..3B where low 3 bits in 0..3: ALU r/m,r & r,r/m
    {
        if ((op & 0x07) <= 0x03 && op <= 0x3B) { *outModRm = true; return true; }
    }
    if (op <= 0x3D && (op & 0x07) == 0x04) { *outImm = 1; return true; }
    if (op <= 0x3D && (op & 0x07) == 0x05) { *outImm = (has66 && !rexW) ? 2u : 4u; return true; }
    if (op >= 0x70 && op <= 0x7F) { *outKind = X64_RELOC_JCC_REL8; *outCc = (BYTE)(op & 0x0Fu); *outImm = 1; return true; }
    if (op >= 0xB0 && op <= 0xB7) { *outImm = 1; return true; }
    if (op >= 0xB8 && op <= 0xBF) { *outImm = rexW ? 8u : (has66 ? 2u : 4u); return true; }
    if (op >= 0xA0 && op <= 0xA3) { *outImm = 8u; return true; }

    switch (op)
    {
        case 0x63: *outModRm = true; return true;
        case 0x68: *outImm = has66 ? 2u : 4u; return true;
        case 0x69: *outModRm = true; *outImm = (has66 && !rexW) ? 2u : 4u; return true;
        case 0x6A: *outImm = 1u; return true;
        case 0x6B: *outModRm = true; *outImm = 1u; return true;
        case 0x80: case 0x83: *outModRm = true; *outImm = 1u; return true;
        case 0x81: *outModRm = true; *outImm = (has66 && !rexW) ? 2u : 4u; return true;
        case 0x84: case 0x85: case 0x86: case 0x87:
        case 0x88: case 0x89: case 0x8A: case 0x8B:
        case 0x8D: *outModRm = true; return true;
        case 0x8F:
            if (!haveNext || (((*nextByte) >> 3) & 7u) != 0u) return false;
            *outModRm = true; return true;
        case 0xA8: *outImm = 1u; return true;
        case 0xA9: *outImm = (has66 && !rexW) ? 2u : 4u; return true;
        case 0xC0: case 0xC1: case 0xC6: *outModRm = true; *outImm = 1u; return true;
        case 0xC2: *outImm = 2u; return true;
        case 0xC7: *outModRm = true; *outImm = (has66 && !rexW) ? 2u : 4u; return true;
        case 0xC8: *outImm = 3u; return true;
        case 0xD0: case 0xD1: case 0xD2: case 0xD3: *outModRm = true; return true;
        case 0xE8: if (has66) return false; *outKind = X64_RELOC_CALL_REL32; *outImm = 4u; return true;
        case 0xE9: if (has66) return false; *outKind = X64_RELOC_JMP_REL32;  *outImm = 4u; return true;
        case 0xEB: *outKind = X64_RELOC_JMP_REL8; *outImm = 1u; return true;
        case 0xF6:
            if (!haveNext) return false;
            *outModRm = true;
            *outImm = ((((*nextByte) >> 3) & 7u) <= 1u) ? 1u : 0u;
            return true;
        case 0xF7:
            if (!haveNext) return false;
            *outModRm = true;
            *outImm = ((((*nextByte) >> 3) & 7u) <= 1u) ? ((has66 && !rexW) ? 2u : 4u) : 0u;
            return true;
        case 0xFE:
        case 0xFF:
            if (!haveNext) return false;
            if ((((*nextByte) >> 3) & 7u) == 7u) return false;
            *outModRm = true;
            return true;
        default:
            return false;
    }
}

static bool DecodeTwoByteOpSpec(BYTE op2, bool has66, X64RelocKind* outKind,
                                bool* outModRm, size_t* outImm, BYTE* outCc, int* outThreeByteMode)
{
    *outKind          = X64_RELOC_NONE;
    *outModRm         = false;
    *outImm           = 0;
    *outCc            = 0;
    *outThreeByteMode = 0;

    if (op2 == 0x38) { *outThreeByteMode = 1; *outModRm = true; *outImm = 0; return true; }
    if (op2 == 0x3A) { *outThreeByteMode = 2; *outModRm = true; *outImm = 1; return true; }
    if (op2 == 0x05 || op2 == 0x0B || op2 == 0x31 || op2 == 0xA2 || (op2 >= 0xC8 && op2 <= 0xCF))
        return true;
    if (op2 >= 0x80 && op2 <= 0x8F)
    {
        if (has66) return false;
        *outKind = X64_RELOC_JCC_REL32;
        *outCc   = (BYTE)(op2 & 0x0Fu);
        *outImm  = 4u;
        return true;
    }
    if ((op2 >= 0x10 && op2 <= 0x17) || op2 == 0x1F || (op2 >= 0x28 && op2 <= 0x2F) ||
        (op2 >= 0x40 && op2 <= 0x6F) || (op2 >= 0x74 && op2 <= 0x76) ||
        op2 == 0x7E || op2 == 0x7F || (op2 >= 0x90 && op2 <= 0x9F) ||
        op2 == 0xA3 || op2 == 0xA5 || op2 == 0xAB || op2 == 0xAD || op2 == 0xAE || op2 == 0xAF ||
        op2 == 0xB0 || op2 == 0xB1 || op2 == 0xB3 || op2 == 0xB6 || op2 == 0xB7 ||
        op2 == 0xBB || op2 == 0xBC || op2 == 0xBD || op2 == 0xBE || op2 == 0xBF ||
        op2 == 0xC0 || op2 == 0xC1 || (op2 >= 0xD0 && op2 <= 0xFE))
    {
        *outModRm = true;
        return true;
    }
    if ((op2 >= 0x70 && op2 <= 0x73) || op2 == 0xA4 || op2 == 0xAC || op2 == 0xBA ||
        op2 == 0xC2 || op2 == 0xC4 || op2 == 0xC5 || op2 == 0xC6)
    {
        *outModRm = true;
        *outImm   = 1u;
        return true;
    }
    return false;
}

static bool DecodeSingleX64Insn(const BYTE* code, size_t maxLen, size_t startOff, DecodedX64Insn* out)
{
    memset(out, 0, sizeof(*out));
    out->srcOff            = startOff;
    out->internalTargetIdx = -1;

    size_t pos    = startOff;
    bool   has66  = false;
    bool   rexW   = false;
    bool   sawRex = false;

    for (int pfx = 0; pfx < 8; ++pfx)
    {
        if (pos >= maxLen) return false;
        BYTE b = code[pos];
        if (!sawRex && (b == 0x66 || b == 0xF0 || b == 0xF2 || b == 0xF3 ||
                        b == 0x2E || b == 0x3E || b == 0x26 || b == 0x36 ||
                        b == 0x64 || b == 0x65))
        {
            if (b == 0x66) has66 = true;
            ++pos;
            continue;
        }
        if (b == 0x67) return false; // 32-bit address-size override refused in 64-bit relocator
        if (!sawRex && b >= 0x40 && b <= 0x4F)
        {
            sawRex = true;
            rexW   = (b & 0x08u) != 0;
            ++pos;
            continue;
        }
        break;
    }

    if (pos >= maxLen) return false;
    BYTE op = code[pos++];

    X64RelocKind kind    = X64_RELOC_NONE;
    bool         hasModRm = false;
    size_t       immLen   = 0;
    BYTE         cc       = 0;

    if (op == 0x0F)
    {
        if (pos >= maxLen) return false;
        BYTE op2 = code[pos++];
        int threeByte = 0;
        if (!DecodeTwoByteOpSpec(op2, has66, &kind, &hasModRm, &immLen, &cc, &threeByte))
            return false;
        if (threeByte != 0)
        {
            if (pos >= maxLen) return false;
            ++pos; // consume 3rd opcode byte of 0F 38 xx / 0F 3A xx
        }
    }
    else
    {
        if (!DecodeOneByteOpSpec(op, has66, rexW, (pos < maxLen) ? &code[pos] : NULL, pos < maxLen,
                                 &kind, &hasModRm, &immLen, &cc))
            return false;
    }

    if (hasModRm)
    {
        if (pos >= maxLen) return false;
        BYTE modrm = code[pos++];
        unsigned mod = (modrm >> 6) & 3u;
        unsigned rm  = modrm & 7u;
        if (mod != 3u)
        {
            if (mod == 0u && rm == 5u)
            {
                if (pos + 4u > maxLen) return false;
                int32_t disp = 0;
                memcpy(&disp, code + pos, 4u);
                // Refuse raw inline FF 25 00 00 00 00 <abs64> literal inside prologue
                if (op == 0xFF && modrm == 0x25 && disp == 0) return false;
                kind         = X64_RELOC_RIP_DISP32;
                out->dispOff = pos - startOff;
                out->dispVal = disp;
                pos += 4u;
            }
            else
            {
                if (rm == 4u)
                {
                    if (pos >= maxLen) return false;
                    BYTE sib = code[pos++];
                    if (mod == 0u && (sib & 7u) == 5u)
                    {
                        if (pos + 4u > maxLen) return false;
                        pos += 4u;
                    }
                }
                if (mod == 1u)
                {
                    if (pos + 1u > maxLen) return false;
                    pos += 1u;
                }
                else if (mod == 2u)
                {
                    if (pos + 4u > maxLen) return false;
                    pos += 4u;
                }
            }
        }
    }

    if (pos + immLen > maxLen) return false;
    if (kind == X64_RELOC_CALL_REL32 || kind == X64_RELOC_JMP_REL32 || kind == X64_RELOC_JCC_REL32)
    {
        int32_t rel = 0;
        memcpy(&rel, code + pos, 4u);
        out->dispOff = pos - startOff;
        out->dispVal = rel;
    }
    else if (kind == X64_RELOC_JMP_REL8 || kind == X64_RELOC_JCC_REL8)
    {
        out->dispOff = pos - startOff;
        out->dispVal = (int32_t)(int8_t)code[pos];
    }
    pos += immLen;

    out->srcLen  = pos - startOff;
    out->dstLen  = out->srcLen;
    out->kind    = kind;
    out->jccCode = cc;
    return true;
}

static bool FitSigned32(intptr_t delta, int32_t* out32)
{
    if (delta < (intptr_t)INT32_MIN || delta > (intptr_t)INT32_MAX) return false;
    *out32 = (int32_t)delta;
    return true;
}

static void WriteI32ToStub(BYTE stubBuf[256], size_t off, int32_t val)
{
    if (off + 4u <= 256u)
    {
        const BYTE* p = (const BYTE*)&val;
        stubBuf[off]      = p[0];
        stubBuf[off + 1u] = p[1];
        stubBuf[off + 2u] = p[2];
        stubBuf[off + 3u] = p[3];
    }
}

static bool EmitSingleRelocatedInsn(const DecodedX64Insn* insns, int idx,
                                    const BYTE* liveTarget, const BYTE* cleanBytes, size_t stolen,
                                    const BYTE* finalStubBase, BYTE outBuf[256])
{
    const DecodedX64Insn* in = &insns[idx];
    if (in->dstOff + in->dstLen > 240u || in->srcOff + in->srcLen > stolen) return false;

    const BYTE* srcInsn     = cleanBytes + in->srcOff;
    const BYTE* liveInsnEnd = liveTarget + in->srcOff + in->srcLen;
    const BYTE* stubInsnEnd = finalStubBase + in->dstOff + in->dstLen;

    if (in->kind == X64_RELOC_NONE)
    {
        for (size_t b = 0; b < in->srcLen; ++b)
            outBuf[in->dstOff + b] = srcInsn[b];
        return true;
    }

    if (in->kind == X64_RELOC_RIP_DISP32)
    {
        if (in->dispOff + 4u > in->dstLen) return false;
        for (size_t b = 0; b < in->srcLen; ++b)
            outBuf[in->dstOff + b] = srcInsn[b];
        const BYTE* absTarget = liveInsnEnd + (intptr_t)in->dispVal;
        int32_t newDisp = 0;
        if (!FitSigned32((intptr_t)(absTarget - stubInsnEnd), &newDisp)) return false;
        WriteI32ToStub(outBuf, in->dstOff + in->dispOff, newDisp);
        return true;
    }

    const BYTE* absBranchTarget = (in->internalTargetIdx >= 0)
        ? (finalStubBase + insns[in->internalTargetIdx].dstOff)
        : (liveInsnEnd + (intptr_t)in->dispVal);
    int32_t newRel = 0;
    if (!FitSigned32((intptr_t)(absBranchTarget - stubInsnEnd), &newRel)) return false;

    if (in->kind == X64_RELOC_JMP_REL8)
    {
        size_t pfxLen = (in->dispOff > 0) ? (in->dispOff - 1u) : 0u;
        if (pfxLen > 8u || pfxLen + 5u > in->dstLen || pfxLen > in->srcLen) return false;
        for (size_t b = 0; b < pfxLen; ++b) outBuf[in->dstOff + b] = srcInsn[b];
        outBuf[in->dstOff + pfxLen] = 0xE9;
        WriteI32ToStub(outBuf, in->dstOff + pfxLen + 1u, newRel);
        return true;
    }

    if (in->kind == X64_RELOC_JCC_REL8)
    {
        size_t pfxLen = (in->dispOff > 0) ? (in->dispOff - 1u) : 0u;
        if (pfxLen > 8u || pfxLen + 6u > in->dstLen || pfxLen > in->srcLen) return false;
        for (size_t b = 0; b < pfxLen; ++b) outBuf[in->dstOff + b] = srcInsn[b];
        outBuf[in->dstOff + pfxLen]      = 0x0F;
        outBuf[in->dstOff + pfxLen + 1u] = (BYTE)(0x80u | in->jccCode);
        WriteI32ToStub(outBuf, in->dstOff + pfxLen + 2u, newRel);
        return true;
    }

    if (in->dispOff + 4u > in->dstLen) return false;
    for (size_t b = 0; b < in->srcLen; ++b)
        outBuf[in->dstOff + b] = srcInsn[b];
    WriteI32ToStub(outBuf, in->dstOff + in->dispOff, newRel);
    return true;
}

static BYTE* BuildRelocatedPrologueStub(const BYTE* liveTarget, const BYTE* cleanBytes,
                                        size_t stolen, size_t* outStubSize)
{
    if (outStubSize) *outStubSize = 0;
    if (!liveTarget || !cleanBytes || stolen < 14u || stolen > 64u) return NULL;

    DecodedX64Insn insns[64];
    int insnCount = 0;
    size_t pos = 0;
    while (pos < stolen)
    {
        if (insnCount >= 64) return NULL;
        if (!DecodeSingleX64Insn(cleanBytes, stolen, pos, &insns[insnCount]))
            return NULL;
        pos += insns[insnCount].srcLen;
        ++insnCount;
    }
    if (pos != stolen) return NULL;

    // Classify branches: internal vs external, widening short external branches to 32-bit near forms.
    for (int i = 0; i < insnCount; ++i)
    {
        DecodedX64Insn* in = &insns[i];
        if (in->kind == X64_RELOC_JMP_REL8 || in->kind == X64_RELOC_JCC_REL8 ||
            in->kind == X64_RELOC_JMP_REL32 || in->kind == X64_RELOC_JCC_REL32 ||
            in->kind == X64_RELOC_CALL_REL32)
        {
            intptr_t relTargetOff = (intptr_t)(in->srcOff + in->srcLen) + (intptr_t)in->dispVal;
            if (relTargetOff >= 0 && (size_t)relTargetOff < stolen)
            {
                if (in->kind == X64_RELOC_CALL_REL32) return NULL;
                int foundIdx = -1;
                for (int k = 0; k < insnCount; ++k)
                {
                    if (insns[k].srcOff == (size_t)relTargetOff) { foundIdx = k; break; }
                }
                if (foundIdx < 0) return NULL; // branch into middle of stolen instruction
                in->internalTargetIdx = foundIdx;
                size_t pfxLen = (in->dispOff > 0) ? (in->dispOff - 1u) : 0u;
                if (in->kind == X64_RELOC_JMP_REL8) in->dstLen = pfxLen + 5u;
                else if (in->kind == X64_RELOC_JCC_REL8) in->dstLen = pfxLen + 6u;
            }
            else
            {
                size_t pfxLen = (in->dispOff > 0) ? (in->dispOff - 1u) : 0u;
                if (in->kind == X64_RELOC_JMP_REL8) in->dstLen = pfxLen + 5u;
                else if (in->kind == X64_RELOC_JCC_REL8) in->dstLen = pfxLen + 6u;
            }
        }
    }

    size_t dstCur = 0;
    for (int i = 0; i < insnCount; ++i)
    {
        insns[i].dstOff = dstCur;
        dstCur += insns[i].dstLen;
    }
    size_t totalStub = dstCur + 14u;
    if (dstCur > 240u || totalStub > 256u) return NULL;

    BYTE* stub = AllocNearStub((BYTE*)liveTarget, 256u);
    if (!stub) return NULL;

    BYTE tempStub[256] = {0};
    for (int i = 0; i < insnCount; ++i)
    {
        if (!EmitSingleRelocatedInsn(insns, i, liveTarget, cleanBytes, stolen, stub, tempStub))
            return NULL;
    }

    tempStub[dstCur]      = 0xFF;
    tempStub[dstCur + 1u] = 0x25;
    tempStub[dstCur + 2u] = 0;
    tempStub[dstCur + 3u] = 0;
    tempStub[dstCur + 4u] = 0;
    tempStub[dstCur + 5u] = 0;
    const void* jumpBackTarget = liveTarget + stolen;
    const BYTE* jbBytes = (const BYTE*)&jumpBackTarget;
    for (size_t b = 0; b < 8u; ++b)
        tempStub[dstCur + 6u + b] = jbBytes[b];

    for (size_t b = 0; b < totalStub; ++b)
        stub[b] = tempStub[b];
    FlushInstructionCache(GetCurrentProcess(), stub, totalStub);
    if (outStubSize) *outStubSize = totalStub;
    return stub;
}

// ---------------------------------------------------------------- hooked engine calls

typedef int  (__cdecl* t_ReadFileIntoBuffer)(const char*, char**, unsigned int*, bool);
typedef bool (__cdecl* t_CheckIfFileExist)(const char*, bool, bool);
typedef void (__cdecl* t_LogPrint)(char*, ...);

static t_ReadFileIntoBuffer o_ReadFile;
static t_CheckIfFileExist   o_FileExists;
static t_LogPrint           o_LogInfo, o_LogWarn, o_LogError;

// The guard-page probe needs a thread, and DllMain runs under the loader lock,
// where CreateThread deadlocks. The first asset read is the earliest point that
// is safely outside it - and early enough, because the deposit maps are not
// opened until a world loads. This used to hang off the resource hook, which is
// no longer in the loader.
static void StartMapProbeOnce()
{
    if (!g_probeMap) return;
    static LONG started = 0;
    if (InterlockedCompareExchange(&started, 1, 0) != 0) return;
    HANDLE h = CreateThread(NULL, 0, ProbeThread, NULL, 0, NULL);
    if (h) CloseHandle(h);
}

static int __cdecl h_ReadFileIntoBuffer(const char* path, char** buf, unsigned int* size, bool flag)
{
    StartMapProbeOnce();
    char over[MAX_PATH * 2];
    if (VfsResolve(path, over, sizeof(over)))
    {
        InterlockedIncrement(&g_nRedirects);
        Logf("vfs  read   %s", path);
        return o_ReadFile(over, buf, size, flag);
    }
    TraceRead("read", path, NULL);
    return o_ReadFile(path, buf, size, flag);
}

static bool __cdecl h_CheckIfFileExist(const char* path, bool a, bool b)
{
    char over[MAX_PATH * 2];
    if (VfsResolve(path, over, sizeof(over))) return true;
    TraceRead("exists", path, NULL);
    return o_FileExists(path, a, b);
}

#define LOG_FORWARD(HOOK, ORIG, TAG)                                  \
    static void __cdecl HOOK(char* fmt, ...)                          \
    {                                                                 \
        char body[4096];                                              \
        va_list ap;                                                   \
        va_start(ap, fmt);                                            \
        _vsnprintf_s(body, sizeof(body), _TRUNCATE, fmt, ap);         \
        va_end(ap);                                                   \
        if (g_logGame) Logf("%s %s", TAG, body);                      \
        if (ORIG) ORIG((char*)"%s", body);                            \
    }

LOG_FORWARD(h_LogInfo,  o_LogInfo,  "game.info ")
LOG_FORWARD(h_LogWarn,  o_LogWarn,  "game.WARN ")
LOG_FORWARD(h_LogError, o_LogError, "game.ERROR")


// ---------------------------------------------------------------- hooked CRT opens

// The save manifest lives with the plugin loader, far below; the open hooks
// report every stats.ini they see, and it does the rest.
static void NoteSaveOpen(const char* path, bool writing);
static void NoteSaveOpenW(const wchar_t* path, bool writing);

typedef FILE*   (__cdecl* t_fopen)(const char*, const char*);
typedef errno_t (__cdecl* t_fopen_s)(FILE**, const char*, const char*);
typedef FILE*   (__cdecl* t_wfopen)(const wchar_t*, const wchar_t*);
typedef errno_t (__cdecl* t_wfopen_s)(FILE**, const wchar_t*, const wchar_t*);

static t_fopen    o_fopen;
static t_fopen_s  o_fopen_s;
static t_wfopen   o_wfopen;
static t_wfopen_s o_wfopen_s;

static FILE* __cdecl h_fopen(const char* path, const char* mode)
{
    bool isMap = (path && strstr(path, "resourcemap") != NULL);
    if (isMap) InterlockedExchange(&g_mapSeen, 1);

    if (mode && (mode[0] == 'w' || mode[0] == 'a')) NoteSaveOpen(path, true);
    else if (mode && mode[0] == 'r') NoteSaveOpen(path, false);

    char over[MAX_PATH * 2];
    FILE* f;
    if (mode && mode[0] == 'r' && VfsResolve(path, over, sizeof(over)))
    {
        InterlockedIncrement(&g_nRedirects);
        Logf("vfs  fopen  %s", path);
        f = o_fopen(over, mode);
    }
    else
    {
        TraceRead("fopen", path, NULL);
        f = o_fopen(path, mode);
    }

    // Remembering the stream lets the fread hook hand us the destination buffer
    // outright - far better than hunting for it afterwards, which took long
    // enough that the game had already finished with it.
    if (isMap && f)
    {
        EnterCriticalSection(&g_lock);
        for (int i = 0; i < MAX_MAP_STREAMS; i++)
            if (!g_mapFiles[i]) { g_mapFiles[i] = f; break; }
        LeaveCriticalSection(&g_lock);
    }
    return f;
}

typedef size_t (__cdecl* t_fread)(void*, size_t, size_t, FILE*);
static t_fread o_fread;

static size_t __cdecl h_fread(void* buf, size_t sz, size_t cnt, FILE* f)
{
    size_t r = o_fread(buf, sz, cnt, f);

    // The stream alone is not enough to go on: the CRT recycles FILE structures,
    // so a later file can be handed the very same pointer. Demand a payload the
    // size of a 1024x1024 BGRA image, and let go of the stream once it arrives.
    size_t bytes = sz * cnt;
    if (f && buf && bytes >= 0x400000 && bytes <= 0x410000)
    {
        bool mine = false;
        EnterCriticalSection(&g_lock);
        for (int i = 0; i < MAX_MAP_STREAMS; i++)
            if (g_mapFiles[i] == f) { g_mapFiles[i] = NULL; mine = true; break; }
        LeaveCriticalSection(&g_lock);

        if (mine) AddMapCopy((BYTE*)buf, bytes, 4, "read straight from the file");
    }
    return r;
}

static errno_t __cdecl h_fopen_s(FILE** f, const char* path, const char* mode)
{
    if (mode && (mode[0] == 'w' || mode[0] == 'a')) NoteSaveOpen(path, true);
    else if (mode && mode[0] == 'r') NoteSaveOpen(path, false);

    char over[MAX_PATH * 2];
    if (mode && mode[0] == 'r' && VfsResolve(path, over, sizeof(over)))
    {
        InterlockedIncrement(&g_nRedirects);
        Logf("vfs  fopen_s %s", path);
        return o_fopen_s(f, over, mode);
    }
    TraceRead("fopen_s", path, NULL);
    return o_fopen_s(f, path, mode);
}

static FILE* __cdecl h_wfopen(const wchar_t* path, const wchar_t* mode)
{
    if (mode && (mode[0] == L'w' || mode[0] == L'a')) NoteSaveOpenW(path, true);
    else if (mode && mode[0] == L'r') NoteSaveOpenW(path, false);

    wchar_t over[MAX_PATH * 2];
    if (mode && mode[0] == L'r' && VfsResolveW(path, over, MAX_PATH * 2))
    {
        InterlockedIncrement(&g_nRedirects);
        return o_wfopen(over, mode);
    }
    return o_wfopen(path, mode);
}

static errno_t __cdecl h_wfopen_s(FILE** f, const wchar_t* path, const wchar_t* mode)
{
    if (mode && (mode[0] == L'w' || mode[0] == L'a')) NoteSaveOpenW(path, true);
    else if (mode && mode[0] == L'r') NoteSaveOpenW(path, false);

    wchar_t over[MAX_PATH * 2];
    if (mode && mode[0] == L'r' && VfsResolveW(path, over, MAX_PATH * 2))
    {
        InterlockedIncrement(&g_nRedirects);
        return o_wfopen_s(f, over, mode);
    }
    return o_wfopen_s(f, path, mode);
}

// The engine opens plenty of files itself, and some of it goes through the Win32
// API rather than the CRT - textures in particular.
typedef HANDLE (WINAPI* t_CreateFileA)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static t_CreateFileA o_CreateFileA;

static HANDLE WINAPI h_CreateFileA(LPCSTR path, DWORD access, DWORD share,
                                   LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                   DWORD flags, HANDLE tmpl)
{
    NoteSaveOpen(path, (access & GENERIC_WRITE) != 0);

    char over[MAX_PATH * 2];
    if (!(access & GENERIC_WRITE) && VfsResolve(path, over, sizeof(over)))
    {
        InterlockedIncrement(&g_nRedirects);
        Logf("vfs  CreateFileA %s", path);
        return o_CreateFileA(over, access, share, sa, disp, flags, tmpl);
    }
    TraceRead("CreateFileA", path, NULL);
    return o_CreateFileA(path, access, share, sa, disp, flags, tmpl);
}

static void TraceReadW(const char* kind, const wchar_t* path, const char* note)
{
    if (!g_traceReads || !path) return;
    char utf8[MAX_PATH * 2];
    if (!WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8, sizeof(utf8), NULL, NULL)) return;
    TraceRead(kind, utf8, note);
}

// The wide-character openers. Textures come through these, which is why the
// deposit map slipped past every hook we had.
typedef HANDLE (WINAPI* t_CreateFileW)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef HANDLE (WINAPI* t_CreateFile2)(LPCWSTR, DWORD, DWORD, DWORD, LPVOID);

static t_CreateFileW o_CreateFileW;
static t_CreateFile2 o_CreateFile2;

static HANDLE WINAPI h_CreateFileW(LPCWSTR path, DWORD access, DWORD share,
                                   LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                   DWORD flags, HANDLE tmpl)
{
    NoteSaveOpenW(path, (access & GENERIC_WRITE) != 0);

    wchar_t over[MAX_PATH * 2];
    if (!(access & GENERIC_WRITE) && VfsResolveW(path, over, MAX_PATH * 2))
    {
        InterlockedIncrement(&g_nRedirects);
        TraceReadW("CreateFileW", path, "   -> VFS");
        return o_CreateFileW(over, access, share, sa, disp, flags, tmpl);
    }
    TraceReadW("CreateFileW", path, NULL);
    return o_CreateFileW(path, access, share, sa, disp, flags, tmpl);
}

static HANDLE WINAPI h_CreateFile2(LPCWSTR path, DWORD access, DWORD share,
                                   DWORD disp, LPVOID ext)
{
    NoteSaveOpenW(path, (access & GENERIC_WRITE) != 0);

    wchar_t over[MAX_PATH * 2];
    if (!(access & GENERIC_WRITE) && VfsResolveW(path, over, MAX_PATH * 2))
    {
        InterlockedIncrement(&g_nRedirects);
        TraceReadW("CreateFile2", path, "   -> VFS");
        return o_CreateFile2(over, access, share, disp, ext);
    }
    TraceReadW("CreateFile2", path, NULL);
    return o_CreateFile2(path, access, share, disp, ext);
}

// ---------------------------------------------------------------- texture texels
//
// The deposit maps are plain textures. Nothing parses their pixels: the loader
// calls CreateManagedTexture, then TextureAccessInitTempResource to get a copy
// the CPU can reach, and the game reads individual texels through the texture's
// vtable. Virtual calls never appear in an import table, which is exactly why
// every hook we had - and the guard page - saw nothing.
//
// C3DAPI_D3D11_TEXTURE vtable, C3DDLL64.dll RVA 0x188C58 (v1.2.0.9; was 0x187BF0):
//   [ 2] +0x10  Load2DFromFile
//   [19] +0x98  TextureAccessInitTempResource
//   [20] +0xA0  TextureAccesGetTexel(x, y) -> colour
//   [23] +0xB8  TextureAccesSetTexel(x, y, colour)
//   [36] +0x120 SaveToDDS          - how depletion survives a save
#define TEX_VTABLE_RVA   0x188C58
#define TEX_SLOT_LOAD    2
#define TEX_SLOT_GETTEXEL 20

static int   g_probeTexel;

typedef int   (*t_Load2DFromFile)(void*, const char*, int, int, unsigned int, int);
typedef DWORD (*t_GetTexel)(void*, int, int);

static t_Load2DFromFile o_Load2DFromFile;
static t_GetTexel       o_GetTexel;

// Texture objects whose file name marked them as deposit maps.
static void* g_depositTex[4];
static char  g_depositName[4][64];
static int   g_depositCount;

static LONG  g_texelLogged;
static BYTE* g_texelCallers[16];
static int   g_texelCallerCount;

static int h_Load2DFromFile(void* self, const char* file, int a, int b, unsigned int c, int fmt)
{
    int r = o_Load2DFromFile(self, file, a, b, c, fmt);

    if (file && strstr(file, "resourcemap"))
    {
        EnterCriticalSection(&g_lock);
        if (g_depositCount < 4)
        {
            g_depositTex[g_depositCount] = self;
            const char* slash = strrchr(file, '/');
            strncpy_s(g_depositName[g_depositCount], 64, slash ? slash + 1 : file, _TRUNCATE);
            Logf("texel  deposit map texture %d = %p (%s)", g_depositCount, self, file);
            g_depositCount++;
        }
        LeaveCriticalSection(&g_lock);
    }
    return r;
}

static DWORD h_GetTexel(void* self, int x, int y)
{
    DWORD r = o_GetTexel(self, x, y);

    int which = -1;
    for (int i = 0; i < g_depositCount; i++)
        if (g_depositTex[i] == self) { which = i; break; }
    if (which < 0) return r;

    BYTE* ret = (BYTE*)_ReturnAddress();
    bool  fresh = true;

    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_texelCallerCount; i++)
        if (g_texelCallers[i] == ret) { fresh = false; break; }
    if (fresh && g_texelCallerCount < 16) g_texelCallers[g_texelCallerCount++] = ret;
    LONG n = ++g_texelLogged;
    LeaveCriticalSection(&g_lock);

    // Every distinct call site, plus the first handful of samples for context.
    if (fresh || n <= 24)
    {
        size_t rva = (size_t)(ret - g_exeBase);
        Logf("texel  %s (%d,%d) -> %08lX   %sfrom SOVIET64.exe + 0x%zX",
             g_depositName[which], x, y, r, fresh ? "NEW SITE " : "", rva);
    }
    return r;
}

static void HookTextureVtable(HMODULE engine)
{
    if (!g_probeTexel || !engine) return;

    void** vt = (void**)((BYTE*)engine + TEX_VTABLE_RVA);
    DWORD  prot = 0;
    if (!VirtualProtect(vt, 64 * sizeof(void*), PAGE_READWRITE, &prot))
    {
        Logf("texel  cannot write the texture vtable (%lu)", GetLastError());
        return;
    }

    o_Load2DFromFile = (t_Load2DFromFile)vt[TEX_SLOT_LOAD];
    o_GetTexel       = (t_GetTexel)vt[TEX_SLOT_GETTEXEL];
    vt[TEX_SLOT_LOAD]     = (void*)h_Load2DFromFile;
    vt[TEX_SLOT_GETTEXEL] = (void*)h_GetTexel;

    VirtualProtect(vt, 64 * sizeof(void*), prot, &prot);
    FlushInstructionCache(GetCurrentProcess(), vt, 64 * sizeof(void*));

    Logf("texel  vtable hooked: Load2DFromFile=%p GetTexel=%p", o_Load2DFromFile, o_GetTexel);
}

// ---------------------------------------------------------------- deposit map probe
//
// The function that samples the deposit map touches no string literal, so the
// xref trick that found everything else cannot find it. Instead we let the game
// point at it: locate the loaded map in memory by a marker baked into its unused
// alpha channel, turn those pages into guard pages, and note who faults on them.
// Each hit hands us the address of an instruction that reads the map.

#ifndef STATUS_GUARD_PAGE_VIOLATION
#define STATUS_GUARD_PAGE_VIOLATION ((DWORD)0x80000001L)
#endif

// Written into the alpha channel of resourcemap2.dds at a known pixel. Values
// are arbitrary but unlikely to occur together in real deposit data.
static const BYTE kMapMarker[16] = {
    0xA5, 0x5A, 0xC3, 0x3C, 0x99, 0x66, 0xF0, 0x0F,
    0x11, 0xEE, 0x77, 0x88, 0xB4, 0x4B, 0xD2, 0x2D
};
#define MAP_MARKER_PIXEL (1024 * 3 + 100)   // row 3, column 100

// The file is read into a staging buffer and then converted into whatever the
// game actually samples, so a single buffer is not enough: guard every copy of
// the marker we can find and let the hits say which one is live.
#define MAX_MAP_COPIES 8

struct MapCopy
{
    BYTE* from;      // page-aligned, strictly inside the buffer - guarding
    BYTE* to;        // outside it yields faults we cannot attribute, and an
    DWORD prot;      // unattributed guard violation kills the process
    int   stride;
    LONG  armed;
};
static MapCopy g_maps[MAX_MAP_COPIES];
static int     g_mapCount;

static BYTE*  g_probeSeen[32];
static int    g_probeSeenCount;

static SIZE_T g_exeSize;

static const char* ExceptionName(DWORD c)
{
    switch (c)
    {
        case EXCEPTION_ACCESS_VIOLATION:      return "ACCESS_VIOLATION";
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "ARRAY_BOUNDS_EXCEEDED";
        case EXCEPTION_DATATYPE_MISALIGNMENT: return "DATATYPE_MISALIGNMENT";
        case EXCEPTION_ILLEGAL_INSTRUCTION:   return "ILLEGAL_INSTRUCTION";
        case EXCEPTION_INT_DIVIDE_BY_ZERO:    return "INT_DIVIDE_BY_ZERO";
        case EXCEPTION_PRIV_INSTRUCTION:      return "PRIV_INSTRUCTION";
        case EXCEPTION_STACK_OVERFLOW:        return "STACK_OVERFLOW";
        default:                              return NULL;
    }
}

// Turns "it crashed" into an address. Passes everything through untouched -
// this only observes, it never swallows an exception.
static LONG volatile g_inCrashHandler;
static LONG          g_crashesReported;

static void ArmMapGuard();

// A guard page fires once and disarms itself, so the instruction that tripped it
// is exactly what we want to record. Returning CONTINUE_EXECUTION re-runs it,
// this time against an ordinary page, and the game carries on unaware.
static LONG OnGuardPage(PEXCEPTION_POINTERS ep)
{
    BYTE* at = (BYTE*)ep->ExceptionRecord->ExceptionInformation[1];

    int hit = -1;
    for (int i = 0; i < g_mapCount; i++)
        if (at >= g_maps[i].from && at < g_maps[i].to) { hit = i; break; }
    if (hit < 0) return EXCEPTION_CONTINUE_SEARCH;

    BYTE* rip = (BYTE*)ep->ContextRecord->Rip;

    // Our own scanner walking these pages is not a finding. Worse, every such
    // hit disarms the guard, leaving a window in which a real read goes unseen -
    // so put it straight back.
    {
        HMODULE m = NULL;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)rip, &m) && m == g_self)
        {
            InterlockedExchange(&g_maps[hit].armed, 0);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    bool fresh = true;
    for (int i = 0; i < g_probeSeenCount; i++)
        if (g_probeSeen[i] == rip) { fresh = false; break; }

    if (fresh && g_probeSeenCount < 32)
    {
        g_probeSeen[g_probeSeenCount++] = rip;

        int    st  = g_maps[hit].stride;
        size_t off = (size_t)(at - g_maps[hit].from);
        const char* where = "?";
        size_t rva = 0;
        if (rip >= g_exeBase && rip < g_exeBase + g_exeSize) { where = "SOVIET64.exe"; rva = (size_t)(rip - g_exeBase); }
        else
        {
            HMODULE m = NULL;
            char nm[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCSTR)rip, &m) && m)
            {
                GetModuleFileNameA(m, nm, MAX_PATH);
                const char* slash = strrchr(nm, '\\');
                where = slash ? slash + 1 : nm;
                rva = (size_t)(rip - (BYTE*)m);
            }
        }

        Logf("probe  copy%d read at +0x%zX (pixel %zu, channel %d) from %s + 0x%zX",
             hit, off, off / (st ? st : 1), st == 4 ? (int)(off % 4) : 0, where, rva);
    }

    InterlockedExchange(&g_maps[hit].armed, 0);
    return EXCEPTION_CONTINUE_EXECUTION;
}

static LONG CALLBACK CrashHandler(PEXCEPTION_POINTERS ep)
{
    if (ep->ExceptionRecord->ExceptionCode == STATUS_GUARD_PAGE_VIOLATION &&
        ep->ExceptionRecord->NumberParameters >= 2)
        return OnGuardPage(ep);

    const char* what = ExceptionName(ep->ExceptionRecord->ExceptionCode);
    if (!what) return EXCEPTION_CONTINUE_SEARCH;

    // Faults inside our own module or inside a RepublicMP guarded SEH probe are
    // caught by their __except handler and are not worth reporting.
    {
        HMODULE m = NULL;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)ep->ExceptionRecord->ExceptionAddress, &m) && m == g_self)
            return EXCEPTION_CONTINUE_SEARCH;

        typedef int (*IsInSafeSehFn)(void);
        static IsInSafeSehFn s_isInSafeSeh = NULL;
        static HMODULE s_repMpMod = NULL;
        HMODULE curRepMp = GetModuleHandleA("RepublicMP.dll");
        if (curRepMp != s_repMpMod) {
            s_repMpMod = curRepMp;
            s_isInSafeSeh = curRepMp ? (IsInSafeSehFn)GetProcAddress(curRepMp, "DiagLog_IsInSafeSeh") : NULL;
        }
        if (s_isInSafeSeh && s_isInSafeSeh() != 0)
            return EXCEPTION_CONTINUE_SEARCH;
    }

    // Never report from inside a report: a fault raised by this handler would
    // otherwise re-enter it and bury the original crash under its own noise.
    if (InterlockedCompareExchange(&g_inCrashHandler, 1, 0) != 0)
        return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedIncrement(&g_crashesReported) > 8)
    {
        InterlockedExchange(&g_inCrashHandler, 0);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    BYTE* addr = (BYTE*)ep->ExceptionRecord->ExceptionAddress;
    Logf("=== CRASH: %s at %p ===", what, addr);

    if (addr >= g_exeBase && addr < g_exeBase + g_exeSize)
        Logf("    SOVIET64.exe + 0x%zX", (size_t)(addr - g_exeBase));
    else
    {
        HMODULE m = NULL;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)addr, &m) && m)
        {
            GetModuleFileNameA(m, name, MAX_PATH);
            Logf("    %s + 0x%zX", name, (size_t)(addr - (BYTE*)m));
        }
    }

    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        ep->ExceptionRecord->NumberParameters >= 2)
    {
        void* bad = (void*)ep->ExceptionRecord->ExceptionInformation[1];
        Logf("    %s address %p",
             ep->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading", bad);

    }

    CONTEXT* c = ep->ContextRecord;
    Logf("    rax=%016llX rbx=%016llX rcx=%016llX rdx=%016llX",
         c->Rax, c->Rbx, c->Rcx, c->Rdx);
    Logf("    rsi=%016llX rdi=%016llX r8 =%016llX r9 =%016llX",
         c->Rsi, c->Rdi, c->R8, c->R9);
    Logf("    rsp=%016llX rbp=%016llX rip=%016llX", c->Rsp, c->Rbp, c->Rip);

    // Cheap stack walk: any qword on the stack pointing into the executable is
    // very likely a return address.
    Logf("    --- return addresses on the stack ---");
    {
        // Bound the walk by the stack's own allocation. Reading past it faults,
        // which is exactly what turned the last report into a cascade.
        MEMORY_BASIC_INFORMATION smbi;
        BYTE* limit = NULL;
        if (VirtualQuery((void*)c->Rsp, &smbi, sizeof(smbi)))
            limit = (BYTE*)smbi.BaseAddress + smbi.RegionSize;

        BYTE** sp = (BYTE**)c->Rsp;
        int shown = 0;
        for (int i = 0; i < 768 && shown < 16; i++)
        {
            if (limit && (BYTE*)(sp + i + 1) > limit) break;
            BYTE* v = sp[i];
            if (v >= g_exeBase && v < g_exeBase + g_exeSize)
            {
                Logf("      SOVIET64.exe + 0x%zX", (size_t)(v - g_exeBase));
                shown++;
            }
        }
    }

    Logf("=== end crash report ===");
    FlushFileBuffers(g_hLog);
    InterlockedExchange(&g_inCrashHandler, 0);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void ArmMapGuards()
{
    for (int i = 0; i < g_mapCount; i++)
    {
        MapCopy& m = g_maps[i];
        if (m.to <= m.from) continue;
        if (InterlockedCompareExchange(&m.armed, 1, 0) != 0) continue;

        DWORD old = 0;
        if (!VirtualProtect(m.from, (SIZE_T)(m.to - m.from), m.prot | PAGE_GUARD, &old))
            InterlockedExchange(&m.armed, 0);
    }
}

static bool AlreadyKnown(BYTE* start)
{
    for (int i = 0; i < g_mapCount; i++)
        if (start + 0x1000 >= g_maps[i].from && start <= g_maps[i].to) return true;
    return false;
}

static void AddMapCopy(BYTE* start, SIZE_T len, int stride, const char* how)
{
    if (!g_probeMap || g_mapCount >= MAX_MAP_COPIES) return;

    EnterCriticalSection(&g_lock);
    if (!AlreadyKnown(start))
    {
        const uintptr_t PG = 0xFFF;
        MapCopy& m = g_maps[g_mapCount];
        m.from   = (BYTE*)(((uintptr_t)start + PG) & ~PG);
        m.to     = (BYTE*)(((uintptr_t)(start + len)) & ~PG);
        m.stride = stride;
        m.armed  = 0;

        MEMORY_BASIC_INFORMATION b2;
        m.prot = VirtualQuery(m.from, &b2, sizeof(b2)) ? b2.Protect : PAGE_READWRITE;

        if (m.to > m.from)
        {
            Logf("probe  copy%d at %p (%zu bytes, stride %d, %s), guarding %p..%p",
                 g_mapCount, start, len, stride, how, m.from, m.to);
            g_mapCount++;

            // Armed here and not on the probe thread's next tick: the code that
            // converts the pixels runs immediately after the read returns, well
            // inside the 50 ms we would otherwise wait.
            DWORD old = 0;
            if (VirtualProtect(m.from, (SIZE_T)(m.to - m.from), m.prot | PAGE_GUARD, &old))
                InterlockedExchange(&m.armed, 1);
        }
    }
    LeaveCriticalSection(&g_lock);
}

// Records every copy of the map it can find. The marker lives in the alpha
// channel, so it shows up at stride 4 while the data is still interleaved as
// loaded, and at stride 1 once the channel is pulled into a plane of its own.
static int FindMapCopies()
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    BYTE* p   = (BYTE*)si.lpMinimumApplicationAddress;
    BYTE* top = (BYTE*)si.lpMaximumApplicationAddress;
    int added = 0;

    while (p < top && g_mapCount < MAX_MAP_COPIES)
    {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(p, &mbi, sizeof(mbi))) break;

        bool usable = mbi.State == MEM_COMMIT &&
                      mbi.RegionSize >= 0x100000 &&
                      !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
                      (mbi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_WRITECOPY));

        // Never read a region we are already guarding: that trips our own trap.
        if (usable)
            for (int i = 0; i < g_mapCount; i++)
                if ((BYTE*)mbi.BaseAddress < g_maps[i].to &&
                    (BYTE*)mbi.BaseAddress + mbi.RegionSize > g_maps[i].from)
                { usable = false; break; }

        if (usable)
        {
            BYTE*  q = (BYTE*)mbi.BaseAddress;
            SIZE_T n = mbi.RegionSize;
            // memchr rather than a byte loop, and both strides checked from one
            // position. The previous version needed 39 seconds over this
            // process's few gigabytes, by which time the map had been converted
            // and the staging buffer abandoned.
            __try
            {
                BYTE* cur = q;
                BYTE* end = q + n - 64;
                while (cur < end && g_mapCount < MAX_MAP_COPIES)
                {
                    BYTE* f = (BYTE*)memchr(cur, kMapMarker[0], (size_t)(end - cur));
                    if (!f) break;

                    for (int t = 0; t < 2; t++)
                    {
                        int st = t == 0 ? 4 : 1;
                        int k  = 1;
                        for (; k < 16; k++)
                            if (f[(SIZE_T)k * st] != kMapMarker[k]) break;
                        if (k != 16) continue;

                        // The marker lives in the alpha byte, three past the
                        // start of its pixel while the data is interleaved.
                        SIZE_T back = (SIZE_T)MAP_MARKER_PIXEL * st + (st == 4 ? 3 : 0);
                        if ((SIZE_T)(f - q) < back) continue;

                        BYTE*  start = f - back;
                        SIZE_T want  = (SIZE_T)1024 * 1024 * st;
                        SIZE_T avail = (SIZE_T)(q + n - start);
                        AddMapCopy(start, want < avail ? want : avail, st, "marker scan");
                        added++;
                    }
                    cur = f + 1;
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { }
        }
        p = (BYTE*)mbi.BaseAddress + mbi.RegionSize;
    }
    return added;
}

static DWORD WINAPI ProbeThread(LPVOID)
{
    // Wait on the file rather than on the clock. Scanning has to begin the
    // moment the map exists: last time it started half a minute late and by
    // then the pass that converts the raw pixels was long finished.
    for (int i = 0; i < 3000 && !g_mapSeen; i++) Sleep(100);
    if (!g_mapSeen)
    {
        Logf("probe  no deposit map was ever opened");
        return 0;
    }
    Logf("probe  deposit map opened - scanning for it in memory");

    for (int round = 0; round < 700 && g_probeSeenCount < 32; round++)
    {
        if (round < 30) FindMapCopies();   // early rounds only: the scan is slow
        ArmMapGuards();
        Sleep(round < 30 ? 50 : 400);
    }
    Logf("probe  finished: %d copies watched, %d distinct readers", g_mapCount, g_probeSeenCount);
    return 0;
}

// ---------------------------------------------------------------- guards for injected UI
//
// Everything below this point runs inside the game's own draw and input paths,
// reading structures this project mapped by inference. A wrong offset there is
// not a wrong pixel, it is a dead process - and the vectored crash handler
// deliberately ignores faults raised inside this module, so such a crash would
// leave nothing in the log at all.
//
// So every injected entry point runs under __try, and a fault logs where it
// happened and switches that feature off for the rest of the session. The game
// keeps running without the mod's addition instead of dying with it.

static LONG FaultFilter(const char* what, PEXCEPTION_POINTERS ep)
{
    BYTE* addr = (BYTE*)ep->ExceptionRecord->ExceptionAddress;
    Logf("FAULT    %s: code %08lX at %p", what,
         (unsigned long)ep->ExceptionRecord->ExceptionCode, addr);
    if (addr >= g_exeBase && addr < g_exeBase + g_exeSize)
        Logf("         SOVIET64.exe + 0x%zX", (size_t)(addr - g_exeBase));
    else
        Logf("         inside tesmioloader.dll (base %p)", g_self);
    if (ep->ExceptionRecord->NumberParameters >= 2)
        Logf("         %s of %p",
             ep->ExceptionRecord->ExceptionInformation[0] ? "write to" : "read from",
             (void*)ep->ExceptionRecord->ExceptionInformation[1]);
    return EXCEPTION_EXECUTE_HANDLER;
}

// True when the whole range is committed and readable. Used before following a
// pointer that came out of a game structure rather than out of a call we made:
// a stale resource record hands back a plausible-looking icon pointer, and
// dereferencing it is the difference between a missing icon and a crash.
//
// It has to **walk** the regions rather than trust one VirtualQuery, because a
// region is a run of pages sharing state and protection - not an allocation.
// The engine's big globals live in .data, which the image loader maps
// PAGE_WRITECOPY; the first write to a page turns it into a private
// PAGE_READWRITE one and splits the region there. So the reported RegionSize
// around any long-lived object shrinks as the game runs, and a single-query
// check on a 54 KB structure starts failing partway through a session even
// though every byte of it is perfectly readable.
//
// That is exactly what silently disabled the terrain-editor brushes: the panel
// hook kept drawing the buttons because it checks nothing, while the cursor and
// dispatch hooks - which asked whether all 0xD430 bytes of the editor object
// were readable before reading one pointer out of it - began answering no. The
// symptom was a tool that selected but had no brush.
static bool ReadablePtr(const void* p, size_t n)
{
    if (!p) return false;

    const BYTE* at   = (const BYTE*)p;
    const BYTE* want = at + n;
    while (at < want)
    {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(at, &mbi, sizeof(mbi))) return false;
        if (mbi.State != MEM_COMMIT) return false;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;

        const BYTE* end = (const BYTE*)mbi.BaseAddress + mbi.RegionSize;
        if (end <= at) return false;    // no progress: refuse rather than spin
        at = end;
    }
    return true;
}

// ---------------------------------------------------------------- plugins
//
// Everything above this line is compiled into the loader because it is
// infrastructure: the VFS, the log, the hooking primitives, and the crash
// guard. A *feature* does not have to be - resources, deposits and everything
// built on them are plugins, not part of this file.
//
// A plugin is an ordinary DLL in `plugins\`. The loader finds it, checks it was
// built against a compatible `tesmio_api.h`, and hands it a table of the things
// the loader already knows how to do - where the executable is, how to swap an
// import, how to splice a hook, how to log, and what deposits.ini declared. The
// plugin patches the game itself from there.
//
// The point is not isolation; a plugin is in the same address space and can
// corrupt the process exactly as easily as the loader can. The point is that a
// feature can be written, rebuilt and removed without touching this file, and
// that shipping one is copying a DLL.

#define MAX_PLUGINS 32

typedef BOOL      (WINAPI* t_VirtualProtectFn)(LPVOID, SIZE_T, DWORD, PDWORD);
typedef FARPROC   (WINAPI* t_GetProcAddressFn)(HMODULE, LPCSTR);
typedef UINT      (WINAPI* t_GetPrivateProfileIntAFn)(LPCSTR, LPCSTR, INT, LPCSTR);
typedef UINT      (WINAPI* t_GetPrivateProfileIntWFn)(LPCWSTR, LPCWSTR, INT, LPCWSTR);
typedef DWORD     (WINAPI* t_GetPrivateProfileStringAFn)(LPCSTR, LPCSTR, LPCSTR, LPSTR, DWORD, LPCSTR);
typedef DWORD     (WINAPI* t_GetPrivateProfileStringWFn)(LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, DWORD, LPCWSTR);
typedef DWORD     (WINAPI* t_GetPrivateProfileSectionAFn)(LPCSTR, LPSTR, DWORD, LPCSTR);
typedef DWORD     (WINAPI* t_GetPrivateProfileSectionNamesAFn)(LPSTR, DWORD, LPCSTR);
typedef int       (__cdecl* t_crt_rand)(void);
typedef void      (__cdecl* t_crt_srand)(unsigned int);
typedef errno_t   (__cdecl* t_crt_rand_s)(unsigned int*);
typedef LONG      (WINAPI* t_BCryptGenRandomFn)(BCRYPT_ALG_HANDLE, PUCHAR, ULONG, ULONG);
typedef BOOLEAN   (WINAPI* t_SystemFunction036Fn)(PVOID, ULONG);
typedef DWORD     (WINAPI* t_GetTickCountFn)(void);
typedef ULONGLONG (WINAPI* t_GetTickCount64Fn)(void);
typedef BOOL      (WINAPI* t_QueryPerformanceCounterFn)(LARGE_INTEGER*);
typedef long long (__cdecl* t_crt_time64)(long long*);
typedef long      (__cdecl* t_crt_time32)(long*);
typedef void      (WINAPI* t_GetSystemTimeAsFileTimeFn)(LPFILETIME);

struct PluginOrigImports
{
    t_VirtualProtectFn                  fnVirtualProtect;
    t_GetProcAddressFn                  fnGetProcAddress;
    t_CreateFileA                       fnCreateFileA;
    t_CreateFileW                       fnCreateFileW;
    t_fopen                             fnFopen;
    t_fopen_s                           fnFopenS;
    t_wfopen                            fnWfopen;
    t_wfopen_s                          fnWfopenS;
    t_GetPrivateProfileIntAFn           fnGetPrivateProfileIntA;
    t_GetPrivateProfileIntWFn           fnGetPrivateProfileIntW;
    t_GetPrivateProfileStringAFn        fnGetPrivateProfileStringA;
    t_GetPrivateProfileStringWFn        fnGetPrivateProfileStringW;
    t_GetPrivateProfileSectionAFn       fnGetPrivateProfileSectionA;
    t_GetPrivateProfileSectionNamesAFn  fnGetPrivateProfileSectionNamesA;
    t_crt_rand                          fnRand;
    t_crt_srand                         fnSrand;
    t_crt_rand_s                        fnRandS;
    t_BCryptGenRandomFn                 fnBCryptGenRandom;
    t_SystemFunction036Fn               fnSystemFunction036;
    t_GetTickCountFn                    fnGetTickCount;
    t_GetTickCount64Fn                  fnGetTickCount64;
    t_QueryPerformanceCounterFn         fnQueryPerformanceCounter;
    t_crt_time64                        fnTime64;
    t_crt_time32                        fnTime32;
    t_GetSystemTimeAsFileTimeFn         fnGetSystemTimeAsFileTime;
    t_GetSystemTimeAsFileTimeFn         fnGetSystemTimePreciseAsFileTime;
};

struct LoadedPlugin
{
    HMODULE            module;
    BYTE*              moduleBase;
    size_t             moduleSize;
    char               file[64];
    char               canonicalId[64];
    char               dirPath[MAX_PATH];
    char               dllPath[MAX_PATH];
    TsmHost            hostView;
    unsigned long long sandboxIdHash;
    unsigned char      dllSha256[32];
    unsigned           apiVersion;
    unsigned           riskFlags;
    int                hasValidSig;
    bool               synthetic;
    bool               started;
    const char*        name;
    const char*        version;
    TsmPluginStartFn   start;       // optional second phase; null when absent
    TsmPluginReloadFn  reload;      // optional hot-reload callback
    PluginOrigImports  orig;
    BYTE*              mtRandTarget;
    size_t             mtRandStolen;
    BYTE               mtRandOrigBytes[32];
    t_crt_rand         mtRandTramp;
};
static LoadedPlugin g_plugin[MAX_PLUGINS];
static int          g_pluginCount;
static int          g_plugins = 1;
static char         g_pluginDir[MAX_PATH];
static char         g_sessionIniDir[MAX_PATH] = "";
static const char*  g_currentPlugin = "?";

#define MAX_PLUGIN_ROOTS     16
#define MAX_TEST_PLUGIN_DIRS 8
struct PluginSearchRoot
{
    char path[MAX_PATH];
    bool isExternal;
};
static char g_testExtraPluginDirs[MAX_TEST_PLUGIN_DIRS][MAX_PATH];
static int  g_testExtraPluginDirCount = 0;

static unsigned char g_testTrustedPubKeyXY[64];
static bool          g_hasTestTrustedPubKey = false;

#define MAX_PLUGIN_HOOKS 512
struct PluginIatHook
{
    char   ownerFile[64];
    void** slot;
    void*  detour;
    void*  orig;
    bool   active;
};
static PluginIatHook g_pluginIatHooks[MAX_PLUGIN_HOOKS];
static int           g_pluginIatHookCount = 0;

struct KnownPluginEntry
{
    char          id[64];
    char          file[64];
    char          dirPath[MAX_PATH];
    char          dllPath[MAX_PATH];
    char          iniPath[MAX_PATH];
    unsigned char dllSha256[32];
    unsigned      apiVersion;
    bool          localEnabled;
    bool          effectiveEnabled;
    bool          isExternal;
    bool          hasOwnedMarker;
    unsigned      riskFlags;
    int           hasValidSig;
    const void*   moduleBase;
    size_t        moduleSize;
};
static KnownPluginEntry g_knownPlugins[MAX_PLUGINS];
static int              g_knownPluginCount = 0;

// ---------------------------------------------------------------- helper utilities for plugin metadata

static bool IsRegularFileA(const char* path)
{
    if (!path || !path[0]) return false;
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

static bool IsRegularFileW(const wchar_t* path)
{
    if (!path || !path[0]) return false;
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

static bool IsDirectoryA(const char* path)
{
    if (!path || !path[0]) return false;
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

static void TrimTrailingPathSlashesA(char* s)
{
    if (!s) return;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\\' || s[len - 1] == '/'))
    {
        if (len == 3 && s[1] == ':') break;
        s[--len] = '\0';
    }
}

static void TrimTrailingPathSlashesW(wchar_t* s)
{
    if (!s) return;
    size_t len = wcslen(s);
    while (len > 0 && (s[len - 1] == L'\\' || s[len - 1] == L'/'))
    {
        if (len == 3 && s[1] == L':') break;
        s[--len] = L'\0';
    }
}

static bool CanonicalizeDirPathA(const char* rawDir, char* outDir, size_t outCap)
{
    if (!outDir || outCap == 0) return false;
    if (!rawDir || !rawDir[0])
    {
        outDir[0] = '\0';
        return false;
    }

    // Snapshot rawDir first so in-place CanonicalizeDirPathA(buf, buf, sizeof(buf)) is safe.
    char rawCopy[MAX_PATH] = {0};
    strncpy_s(rawCopy, sizeof(rawCopy), rawDir, _TRUNCATE);
    outDir[0] = '\0';

    char fullBuf[MAX_PATH] = {0};
    DWORD n = GetFullPathNameA(rawCopy, MAX_PATH, fullBuf, NULL);
    if (n > 0 && n < MAX_PATH)
    {
        strncpy_s(outDir, outCap, fullBuf, _TRUNCATE);
    }
    else
    {
        strncpy_s(outDir, outCap, rawCopy, _TRUNCATE);
        for (size_t i = 0; outDir[i]; ++i)
            if (outDir[i] == '/') outDir[i] = '\\';
    }
    TrimTrailingPathSlashesA(outDir);
    return outDir[0] != '\0';
}

static void TryAppendPluginSearchRoot(PluginSearchRoot outRoots[MAX_PLUGIN_ROOTS],
                                      int* ioCount, const char* rawDir, bool isExternal)
{
    if (!outRoots || !ioCount || *ioCount >= MAX_PLUGIN_ROOTS) return;
    char canon[MAX_PATH] = {0};
    if (!CanonicalizeDirPathA(rawDir, canon, sizeof(canon)) || !IsDirectoryA(canon))
        return;
    for (int i = 0; i < *ioCount; ++i)
    {
        if (_stricmp(outRoots[i].path, canon) == 0)
            return;
    }
    strncpy_s(outRoots[*ioCount].path, sizeof(outRoots[*ioCount].path), canon, _TRUNCATE);
    outRoots[*ioCount].isExternal = isExternal;
    ++(*ioCount);
}

static int BuildPluginSearchRoots(PluginSearchRoot outRoots[MAX_PLUGIN_ROOTS])
{
    int count = 0;
    if (g_pluginDir[0])
        TryAppendPluginSearchRoot(outRoots, &count, g_pluginDir, false);

    if (g_gameDir[0])
    {
        static const char* const kExternalSubdirs[3] = {
            "FrontlineLoader\\plugins",
            "rml\\plugins",
            "plugins"
        };
        for (int i = 0; i < 3; ++i)
        {
            char cand[MAX_PATH] = {0};
            if (_snprintf_s(cand, sizeof(cand), _TRUNCATE, "%s\\%s", g_gameDir, kExternalSubdirs[i]) > 0)
                TryAppendPluginSearchRoot(outRoots, &count, cand, true);
        }
    }

    for (int i = 0; i < g_testExtraPluginDirCount && i < MAX_TEST_PLUGIN_DIRS; ++i)
    {
        if (g_testExtraPluginDirs[i][0])
            TryAppendPluginSearchRoot(outRoots, &count, g_testExtraPluginDirs[i], true);
    }
    return count;
}

static bool MatchesOwnedMarkerFileName(const char* markerFileName, const char* stem)
{
    if (!markerFileName || !markerFileName[0] || !stem || !stem[0]) return false;
    size_t fnLen = strlen(markerFileName);
    if (fnLen <= 6u || _stricmp(markerFileName + fnLen - 6u, "-owned") != 0)
        return false;

    // Folder-wide marker: ".<owner>-owned" (e.g. ".frontline-owned")
    if (markerFileName[0] == '.' && strchr(markerFileName + 1, '.') == NULL)
        return true;

    // Stem-scoped marker: "<stem>.<owner>-owned" or ".<stem>.<owner>-owned"
    const char* p = (markerFileName[0] == '.') ? (markerFileName + 1) : markerFileName;
    size_t stemLen = strlen(stem);
    if (_strnicmp(p, stem, stemLen) != 0 || p[stemLen] != '.')
        return false;
    const char* ownerPart = p + stemLen + 1u;
    return ownerPart[0] != '\0' && strchr(ownerPart, '.') == NULL;
}

static bool DetectPluginOwnedMarker(const char* dirPath, const char* stem)
{
    if (!dirPath || !dirPath[0] || !stem || !stem[0]) return false;

    char pattern[MAX_PATH] = {0};
    if (_snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\*-owned", dirPath) > 0)
    {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pattern, &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            bool matched = false;
            do
            {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                if (MatchesOwnedMarkerFileName(fd.cFileName, stem))
                {
                    matched = true;
                    break;
                }
            } while (FindNextFileA(h, &fd));
            FindClose(h);
            if (matched) return true;
        }
    }

    // Also accept parent FrontlineLoader\frontline.frontline-owned / .frontline-owned
    char parentDir[MAX_PATH] = {0};
    if (CanonicalizeDirPathA(dirPath, parentDir, sizeof(parentDir)))
    {
        char* lastSlash = strrchr(parentDir, '\\');
        if (lastSlash && _stricmp(lastSlash + 1, "plugins") == 0)
        {
            *lastSlash = '\0';
            const char* parentLeaf = strrchr(parentDir, '\\');
            parentLeaf = parentLeaf ? (parentLeaf + 1) : parentDir;
            if (_stricmp(parentLeaf, "FrontlineLoader") == 0)
            {
                char m1[MAX_PATH] = {0}, m2[MAX_PATH] = {0};
                _snprintf_s(m1, sizeof(m1), _TRUNCATE, "%s\\frontline.frontline-owned", parentDir);
                _snprintf_s(m2, sizeof(m2), _TRUNCATE, "%s\\.frontline-owned", parentDir);
                if (IsRegularFileA(m1) || IsRegularFileA(m2)) return true;
            }
        }
    }
    return false;
}

static unsigned long long ComputeFnv1aLower64(const char* s)
{
    unsigned long long h = 0xCBF29CE484222325ULL;
    if (!s) return h;
    for (size_t i = 0; s[i] != '\0'; ++i)
    {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + ('a' - 'A'));
        if (c == '.' && _stricmp(s + i, ".dll") == 0) break;
        h ^= (unsigned long long)c;
        h *= 0x100000001B3ULL;
    }
    return h;
}

static void ExtractFileStem(const char* fileName, char* outStem, size_t outCap)
{
    if (!outStem || outCap == 0) return;
    if (!fileName || !fileName[0])
    {
        outStem[0] = '\0';
        return;
    }
    char rawCopy[MAX_PATH] = {0};
    strncpy_s(rawCopy, sizeof(rawCopy), fileName, _TRUNCATE);
    const char* s1 = strrchr(rawCopy, '\\');
    const char* s2 = strrchr(rawCopy, '/');
    const char* base = (s1 > s2) ? (s1 + 1) : (s2 ? (s2 + 1) : rawCopy);
    strncpy_s(outStem, outCap, base, _TRUNCATE);
    char* dot = strrchr(outStem, '.');
    if (dot && (_stricmp(dot, ".dll") == 0 || _stricmp(dot, ".ini") == 0)) *dot = '\0';
}

static size_t GetLoadedModuleImageSize(HMODULE mod)
{
    if (!mod) return 0;
    const BYTE* base = (const BYTE*)mod;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    return (size_t)nt->OptionalHeader.SizeOfImage;
}

static int VerifyPluginSidecarSig(const char* dllFullPath)
{
    if (!dllFullPath || !dllFullPath[0]) return 0;
    if (g_hasTestTrustedPubKey)
        return TsmCrypto_VerifyFileSigSidecarA(dllFullPath, g_testTrustedPubKeyXY);
#if TSM_LOADER_HAS_EMBEDDED_PUBKEY
    if (sizeof(TSM_PUBLIC_KEY) >= 72u)
    {
        DWORD magic = 0, cbKey = 0;
        memcpy(&magic, TSM_PUBLIC_KEY, 4u);
        memcpy(&cbKey, TSM_PUBLIC_KEY + 4u, 4u);
        if (magic == BCRYPT_ECDSA_PUBLIC_P256_MAGIC && cbKey == 32u)
            return TsmCrypto_VerifyFileSigSidecarA(dllFullPath, TSM_PUBLIC_KEY + 8u);
    }
#endif
    return 0;
}

static bool MatchesPluginQuery(const char* recFile, const char* recId,
                               const char* query, const char* queryStem, bool allowFile)
{
    if (allowFile && recFile && recFile[0] && _stricmp(recFile, query) == 0)
        return true;
    return queryStem[0] != '\0' && recId && _stricmp(recId, queryStem) == 0;
}

static int FindPluginSlotByQuery(const BYTE* base, size_t stride, int count,
                                 size_t fileOff, size_t idOff,
                                 const char* query, bool allowFile)
{
    if (!base || count <= 0 || !query || !query[0]) return -1;
    char stem[64] = {0};
    if (allowFile) ExtractFileStem(query, stem, sizeof(stem));
    const char* idNeedle = allowFile ? stem : query;
    for (int i = 0; i < count; ++i)
    {
        const BYTE* rec     = base + (size_t)i * stride;
        const char* recFile = (const char*)(rec + fileOff);
        const char* recId   = (const char*)(rec + idOff);
        if (MatchesPluginQuery(recFile, recId, query, idNeedle, allowFile))
            return i;
    }
    return -1;
}

static KnownPluginEntry* FindKnownPluginQuery(const char* query, bool allowFile)
{
    int idx = FindPluginSlotByQuery((const BYTE*)g_knownPlugins, sizeof(KnownPluginEntry),
                                    g_knownPluginCount, offsetof(KnownPluginEntry, file),
                                    offsetof(KnownPluginEntry, id), query, allowFile);
    return (idx >= 0) ? &g_knownPlugins[idx] : NULL;
}

static LoadedPlugin* FindLoadedPluginQuery(const char* query, bool allowFile)
{
    int idx = FindPluginSlotByQuery((const BYTE*)g_plugin, sizeof(LoadedPlugin),
                                    g_pluginCount, offsetof(LoadedPlugin, file),
                                    offsetof(LoadedPlugin, canonicalId), query, allowFile);
    return (idx >= 0) ? &g_plugin[idx] : NULL;
}

#define FindKnownPluginById(id)     FindKnownPluginQuery((id), false)
#define FindKnownPluginByFile(file) FindKnownPluginQuery((file), true)
#define FindLoadedPluginById(id)    FindLoadedPluginQuery((id), false)
#define FindLoadedPluginByFile(f)   FindLoadedPluginQuery((f), true)

static LoadedPlugin* FindPluginByCodeAddress(const void* addr)
{
    if (!addr) return NULL;
    const BYTE* p = (const BYTE*)addr;
    for (int i = 0; i < g_pluginCount; ++i)
    {
        LoadedPlugin* lp = &g_plugin[i];
        if (!lp->moduleBase || lp->moduleSize == 0) continue;
        if (p >= lp->moduleBase && p < lp->moduleBase + lp->moduleSize)
            return lp;
    }
    return NULL;
}

static void ResolvePluginDefaultIniOnDiskA(const char* stem, const char* preferredDir,
                                           char* outPath, size_t outCap)
{
    if (!outPath || outCap == 0) return;
    outPath[0] = '\0';
    if (!stem || !stem[0]) return;

    char cand[MAX_PATH] = {0};
    if (preferredDir && preferredDir[0])
    {
        _snprintf_s(cand, sizeof(cand), _TRUNCATE, "%s\\%s.ini", preferredDir, stem);
        if (IsRegularFileA(cand)) { strncpy_s(outPath, outCap, cand, _TRUNCATE); return; }
    }
    if (g_pluginDir[0])
    {
        _snprintf_s(cand, sizeof(cand), _TRUNCATE, "%s\\%s.ini", g_pluginDir, stem);
        if (IsRegularFileA(cand)) { strncpy_s(outPath, outCap, cand, _TRUNCATE); return; }
    }

    PluginSearchRoot roots[MAX_PLUGIN_ROOTS];
    int rootCount = BuildPluginSearchRoots(roots);
    for (int i = 0; i < rootCount; ++i)
    {
        _snprintf_s(cand, sizeof(cand), _TRUNCATE, "%s\\%s.ini", roots[i].path, stem);
        if (IsRegularFileA(cand)) { strncpy_s(outPath, outCap, cand, _TRUNCATE); return; }
    }

    if (g_gameDir[0])
    {
        _snprintf_s(cand, sizeof(cand), _TRUNCATE, "%s\\plugins\\%s.ini", g_gameDir, stem);
        if (IsRegularFileA(cand)) { strncpy_s(outPath, outCap, cand, _TRUNCATE); return; }
    }

    if (preferredDir && preferredDir[0])
        _snprintf_s(outPath, outCap, _TRUNCATE, "%s\\%s.ini", preferredDir, stem);
    else if (g_pluginDir[0])
        _snprintf_s(outPath, outCap, _TRUNCATE, "%s\\%s.ini", g_pluginDir, stem);
    else if (g_baseDir[0])
        _snprintf_s(outPath, outCap, _TRUNCATE, "%s\\plugins\\%s.ini", g_baseDir, stem);
}

static KnownPluginEntry* EnsureKnownPluginRecordEx(const char* dirPath, const char* file,
                                                   bool isExternal, bool hasOwnedMarker,
                                                   bool localEn, bool effectiveEn)
{
    if (!file || !file[0] || _stricmp(file, "RepublicMP.dll") == 0) return NULL;
    char stem[64];
    ExtractFileStem(file, stem, sizeof(stem));
    if (!stem[0]) return NULL;

    KnownPluginEntry* kp = FindKnownPluginById(stem);
    if (!kp)
    {
        if (g_knownPluginCount >= MAX_PLUGINS) return NULL;
        kp = &g_knownPlugins[g_knownPluginCount++];
        memset(kp, 0, sizeof(*kp));
        strncpy_s(kp->file, sizeof(kp->file), file, _TRUNCATE);
        strncpy_s(kp->id, sizeof(kp->id), stem, _TRUNCATE);

        const char* effDir = (dirPath && dirPath[0]) ? dirPath : g_pluginDir;
        CanonicalizeDirPathA(effDir, kp->dirPath, sizeof(kp->dirPath));
        if (!kp->dirPath[0] && effDir[0])
            strncpy_s(kp->dirPath, sizeof(kp->dirPath), effDir, _TRUNCATE);

        if (kp->dirPath[0])
            _snprintf_s(kp->dllPath, sizeof(kp->dllPath), _TRUNCATE, "%s\\%s", kp->dirPath, file);
        ResolvePluginDefaultIniOnDiskA(kp->id, kp->dirPath, kp->iniPath, sizeof(kp->iniPath));

        kp->localEnabled     = localEn;
        kp->effectiveEnabled = effectiveEn;
        kp->isExternal       = isExternal;
        kp->hasOwnedMarker   = hasOwnedMarker;

        if (IsRegularFileA(kp->dllPath))
        {
            TsmCrypto_Sha256FileA(kp->dllPath, kp->dllSha256);
            kp->hasValidSig = VerifyPluginSidecarSig(kp->dllPath);
        }
    }
    return kp;
}

// ---------------------------------------------------------------- HookChainSite & Raw .text Patch Composition

#define MAX_HOOK_SITES      256
#define MAX_NODES_PER_SITE  16
#define MAX_STOLEN_PROLOGUE 64
#define MAX_RAW_PATCHES     512
#define MAX_PENDING_VP      64

struct HookChainNode
{
    char          ownerFile[64];
    unsigned char ownerSha256[32];
    int           priority;
    void*         detour;
    void**        trampolineSlot;
    size_t        requestedStolen;
    bool          active;
};

struct HookChainSite
{
    BYTE*         target;
    size_t        stolen;
    BYTE          cleanPrologue[MAX_STOLEN_PROLOGUE];
    BYTE*         relocatedPrologue;
    size_t        relocatedStubBytes;
    bool          targetCurrentlyPatched;
    int           nodeCount;
    HookChainNode nodes[MAX_NODES_PER_SITE];
};

struct PluginRawPatch
{
    char   ownerFile[64];
    BYTE*  addr;
    size_t len;
    BYTE*  cleanBytes;
    BYTE*  patchedBytes;
    bool   active;
};

struct PendingVpWindow
{
    char   ownerFile[64];
    BYTE*  addr;
    size_t len;
    BYTE*  preBytes;
};

static HookChainSite   g_hookSites[MAX_HOOK_SITES];
static int             g_hookSiteCount = 0;
static PluginRawPatch  g_rawPatches[MAX_RAW_PATCHES];
static int             g_rawPatchCount = 0;
static PendingVpWindow g_pendingVp[MAX_PENDING_VP];
static int             g_pendingVpCount = 0;

static bool RangesOverlap(const BYTE* a, size_t aLen, const BYTE* b, size_t bLen)
{
    return (a < b + bLen) && (b < a + aLen);
}

static HookChainSite* FindHookSite(const BYTE* target)
{
    for (int i = 0; i < g_hookSiteCount; ++i)
    {
        if (g_hookSites[i].target == target)
            return &g_hookSites[i];
    }
    return NULL;
}

static void ReadCleanCodeBytes(const BYTE* addr, size_t len, BYTE* outBuf)
{
    for (size_t i = 0; i < len; ++i)
    {
        const BYTE* cur  = addr + i;
        const BYTE* snap = FindSnapshotBytes(cur, 1u);
        if (snap)
        {
            outBuf[i] = *snap;
            continue;
        }
        bool foundInSite = false;
        for (int s = 0; s < g_hookSiteCount; ++s)
        {
            const HookChainSite* site = &g_hookSites[s];
            if (cur >= site->target && cur < site->target + site->stolen)
            {
                outBuf[i] = site->cleanPrologue[cur - site->target];
                foundInSite = true;
                break;
            }
        }
        if (!foundInSite)
            outBuf[i] = *cur;
    }
}

static void ComposeUnderlyingCodeBytes(const BYTE* addr, size_t len, BYTE* outBuf)
{
    ReadCleanCodeBytes(addr, len, outBuf);
    for (int i = 0; i < g_rawPatchCount; ++i)
    {
        const PluginRawPatch* rp = &g_rawPatches[i];
        if (!rp->active || !rp->patchedBytes || rp->len == 0) continue;
        if (!RangesOverlap(addr, len, rp->addr, rp->len)) continue;
        const BYTE* ovStart = (addr > rp->addr) ? addr : rp->addr;
        const BYTE* ovEnd   = (addr + len < rp->addr + rp->len) ? (addr + len) : (rp->addr + rp->len);
        size_t ovLen = (size_t)(ovEnd - ovStart);
        memcpy(outBuf + (ovStart - addr), rp->patchedBytes + (ovStart - rp->addr), ovLen);
    }
}

static int CompareHookNodes(const HookChainNode* a, const HookChainNode* b)
{
    if (a->priority != b->priority)
        return (a->priority < b->priority) ? -1 : 1;
    int shaCmp = memcmp(a->ownerSha256, b->ownerSha256, 32u);
    if (shaCmp != 0)
        return shaCmp;
    return _stricmp(a->ownerFile, b->ownerFile);
}

static bool RelinkHookChainSite(HookChainSite* site)
{
    if (!site || !site->target || site->stolen < 14u) return false;

    int activeIdx[MAX_NODES_PER_SITE];
    int activeCount = 0;
    for (int i = 0; i < site->nodeCount; ++i)
    {
        if (site->nodes[i].active)
        {
            activeIdx[activeCount++] = i;
        }
        else if (site->nodes[i].trampolineSlot)
        {
            *site->nodes[i].trampolineSlot = site->relocatedPrologue;
        }
    }

    if (activeCount == 0)
    {
        if (site->targetCurrentlyPatched)
        {
            BYTE composed[MAX_STOLEN_PROLOGUE];
            ComposeUnderlyingCodeBytes(site->target, site->stolen, composed);
            DWORD prot = 0;
            if (!VirtualProtect(site->target, site->stolen, PAGE_EXECUTE_READWRITE, &prot))
                return false;
            memcpy(site->target, composed, site->stolen);
            VirtualProtect(site->target, site->stolen, prot, &prot);
            FlushInstructionCache(GetCurrentProcess(), site->target, site->stolen);
            site->targetCurrentlyPatched = false;
        }
        return true;
    }

    // Wire zero-RSP-shift direct trampoline chain BEFORE stamping entry jump.
    for (int m = 0; m + 1 < activeCount; ++m)
    {
        HookChainNode* cur = &site->nodes[activeIdx[m]];
        HookChainNode* nxt = &site->nodes[activeIdx[m + 1]];
        if (cur->trampolineSlot)
            *cur->trampolineSlot = nxt->detour;
    }
    HookChainNode* last = &site->nodes[activeIdx[activeCount - 1]];
    if (last->trampolineSlot)
        *last->trampolineSlot = site->relocatedPrologue;
    MemoryBarrier();

    DWORD prot = 0;
    if (!VirtualProtect(site->target, site->stolen, PAGE_EXECUTE_READWRITE, &prot))
        return false;

    BYTE entryBuf[MAX_STOLEN_PROLOGUE];
    ComposeUnderlyingCodeBytes(site->target, site->stolen, entryBuf);
    entryBuf[0] = 0xFF;
    entryBuf[1] = 0x25;
    *(DWORD*)(entryBuf + 2) = 0;
    *(void**)(entryBuf + 6) = site->nodes[activeIdx[0]].detour;
    for (size_t k = 14u; k < site->stolen; ++k)
        entryBuf[k] = 0x90;

    memcpy(site->target, entryBuf, site->stolen);
    VirtualProtect(site->target, site->stolen, prot, &prot);
    FlushInstructionCache(GetCurrentProcess(), site->target, site->stolen);
    site->targetCurrentlyPatched = true;
    return true;
}

static void RefreshCodeRangeWithHooks(BYTE* addr, size_t len)
{
    if (!addr || len == 0) return;

    BYTE* composed = (BYTE*)HeapAlloc(GetProcessHeap(), 0, len);
    if (!composed) return;
    ComposeUnderlyingCodeBytes(addr, len, composed);

    DWORD prot = 0;
    if (VirtualProtect(addr, len, PAGE_EXECUTE_READWRITE, &prot))
    {
        memcpy(addr, composed, len);
        VirtualProtect(addr, len, prot, &prot);
        FlushInstructionCache(GetCurrentProcess(), addr, len);
    }
    HeapFree(GetProcessHeap(), 0, composed);

    // Re-stamp any active HookChainSites overlapping the refreshed range.
    for (int i = 0; i < g_hookSiteCount; ++i)
    {
        HookChainSite* site = &g_hookSites[i];
        if (!RangesOverlap(addr, len, site->target, site->stolen)) continue;
        site->targetCurrentlyPatched = true;
        RelinkHookChainSite(site);
    }
}

static void LookupOwnerSha256(const char* ownerFile, unsigned char outSha[32])
{
    memset(outSha, 0, 32u);
    if (!ownerFile || !ownerFile[0]) return;
    const KnownPluginEntry* kp = FindKnownPluginByFile(ownerFile);
    if (kp)
    {
        memcpy(outSha, kp->dllSha256, 32u);
        return;
    }
    const LoadedPlugin* lp = FindLoadedPluginByFile(ownerFile);
    if (lp)
    {
        memcpy(outSha, lp->dllSha256, 32u);
    }
}

static bool InstallChainedInlineHook(const char* ownerFile, void* target, void* detour,
                                     void** trampolineOut, const BYTE* expect,
                                     size_t stolen, const char* label)
{
    const char* safeLabel = label ? label : "inline_hook";
    const char* safeOwner = (ownerFile && ownerFile[0] && strcmp(ownerFile, "?") != 0)
        ? ownerFile
        : "RepublicMP.dll";

    if (!target || !detour)
    {
        Logf("hook FAILED  %-22s null target/detour", safeLabel);
        return false;
    }
    if (stolen < 14u || stolen > MAX_STOLEN_PROLOGUE)
    {
        Logf("hook FAILED  %-22s %zu bytes stolen (valid 14..%u) - refusing to patch",
             safeLabel, stolen, (unsigned)MAX_STOLEN_PROLOGUE);
        return false;
    }

    EnsureLoaderLock();
    EnterCriticalSection(&g_lock);

    HookChainSite* site = FindHookSite((const BYTE*)target);
    size_t targetStolen = site ? ((stolen > site->stolen) ? stolen : site->stolen) : stolen;

    BYTE cleanBytes[MAX_STOLEN_PROLOGUE];
    ReadCleanCodeBytes((const BYTE*)target, targetStolen, cleanBytes);

    if (expect && memcmp(cleanBytes, expect, stolen) != 0)
    {
        LeaveCriticalSection(&g_lock);
        Logf("hook FAILED  %-22s prologue mismatch - wrong game build, refusing to patch", safeLabel);
        char hex[128];
        int o = 0;
        for (size_t i = 0; i < stolen && o < 120; ++i)
            o += _snprintf_s(hex + o, sizeof(hex) - (size_t)o, _TRUNCATE, "%02X ", cleanBytes[i]);
        Logf("             found: %s", hex);
        return false;
    }

    BYTE*  newStub     = site ? site->relocatedPrologue : NULL;
    size_t newStubSize = site ? site->relocatedStubBytes : 0u;
    if (!site || targetStolen > site->stolen)
    {
        newStub = BuildRelocatedPrologueStub((const BYTE*)target, cleanBytes, targetStolen, &newStubSize);
        if (!newStub)
        {
            LeaveCriticalSection(&g_lock);
            Logf("hook FAILED  %-22s prologue relocation failed (%zu bytes at %p)",
                 safeLabel, targetStolen, target);
            return false;
        }
    }

    if (!site)
    {
        if (g_hookSiteCount >= MAX_HOOK_SITES)
        {
            LeaveCriticalSection(&g_lock);
            Logf("hook FAILED  %-22s MAX_HOOK_SITES (%d) exhausted", safeLabel, MAX_HOOK_SITES);
            return false;
        }
        site = &g_hookSites[g_hookSiteCount++];
        memset(site, 0, sizeof(*site));
        site->target = (BYTE*)target;
    }

    memcpy(site->cleanPrologue, cleanBytes, targetStolen);
    site->stolen             = targetStolen;
    site->relocatedPrologue  = newStub;
    site->relocatedStubBytes = newStubSize;

    // Idempotent update if identical (ownerFile, detour) already exists on this site.
    int existingIdx = -1;
    for (int i = 0; i < site->nodeCount; ++i)
    {
        if (_stricmp(site->nodes[i].ownerFile, safeOwner) == 0 && site->nodes[i].detour == detour)
        {
            existingIdx = i;
            break;
        }
    }

    if (existingIdx >= 0)
    {
        site->nodes[existingIdx].trampolineSlot  = trampolineOut;
        site->nodes[existingIdx].requestedStolen = stolen;
        site->nodes[existingIdx].active          = true;
    }
    else
    {
        if (site->nodeCount >= MAX_NODES_PER_SITE)
        {
            LeaveCriticalSection(&g_lock);
            Logf("hook FAILED  %-22s MAX_NODES_PER_SITE (%d) exhausted at %p",
                 safeLabel, MAX_NODES_PER_SITE, target);
            return false;
        }

        HookChainNode node;
        memset(&node, 0, sizeof(node));
        strncpy_s(node.ownerFile, sizeof(node.ownerFile), safeOwner, _TRUNCATE);
        LookupOwnerSha256(safeOwner, node.ownerSha256);
        node.priority        = (_stricmp(safeOwner, "RepublicMP.dll") == 0) ? 0 : 100;
        node.detour          = detour;
        node.trampolineSlot  = trampolineOut;
        node.requestedStolen = stolen;
        node.active          = true;

        int ins = site->nodeCount;
        while (ins > 0 && CompareHookNodes(&node, &site->nodes[ins - 1]) < 0)
        {
            site->nodes[ins] = site->nodes[ins - 1];
            --ins;
        }
        site->nodes[ins] = node;
        ++site->nodeCount;
    }

    bool ok = RelinkHookChainSite(site);
    LeaveCriticalSection(&g_lock);

    if (ok)
    {
        Logf("hook ok      %-22s owner=%s target=%p stub=%p (stolen=%zu chain=%d)",
             safeLabel, safeOwner, target, (void*)site->relocatedPrologue, site->stolen, site->nodeCount);
    }
    return ok;
}

static int CountPluginInlineHooks(const char* file)
{
    if (!file || !file[0]) return 0;
    int total = 0;
    for (int s = 0; s < g_hookSiteCount; ++s)
    {
        const HookChainSite* site = &g_hookSites[s];
        for (int n = 0; n < site->nodeCount; ++n)
        {
            if (_stricmp(site->nodes[n].ownerFile, file) == 0)
                ++total;
        }
    }
    return total;
}

static int CountPluginRawPatches(const char* file)
{
    if (!file || !file[0]) return 0;
    int total = 0;
    for (int i = 0; i < g_rawPatchCount; ++i)
    {
        if (_stricmp(g_rawPatches[i].ownerFile, file) == 0)
            ++total;
    }
    return total;
}

// ---------------------------------------------------------------- Raw .text Patch Tracker (VirtualProtect IAT Hook)

static bool IsWritablePageProtect(DWORD prot)
{
    const DWORD writeMask = PAGE_READWRITE | PAGE_WRITECOPY |
                            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (prot & writeMask) != 0;
}

static bool ClampToTrackedCodeRegion(const BYTE* addr, size_t len, BYTE** outStart, size_t* outLen)
{
    if (!addr || len == 0) return false;
    const BYTE* end = addr + len;

    for (int i = 0; i < g_codeSnapshotCount; ++i)
    {
        const CodeSnapshotRegion* r = &g_codeSnapshots[i];
        if (!r->snapBuf || r->byteSize == 0) continue;
        const BYTE* rStart = r->liveBase;
        const BYTE* rEnd   = r->liveBase + r->byteSize;
        if (addr < rEnd && rStart < end)
        {
            const BYTE* cs = (addr > rStart) ? addr : rStart;
            const BYTE* ce = (end < rEnd) ? end : rEnd;
            if (ce > cs)
            {
                *outStart = (BYTE*)cs;
                *outLen   = (size_t)(ce - cs);
                return true;
            }
        }
    }
    return false;
}

static void MarkPluginRawPatchRisk(const char* ownerFile)
{
    KnownPluginEntry* kp = FindKnownPluginByFile(ownerFile);
    if (kp) kp->riskFlags |= TSM_PLUGIN_RISK_RAW_TEXT_PATCH;
    LoadedPlugin* lp = FindLoadedPluginByFile(ownerFile);
    if (lp) lp->riskFlags |= TSM_PLUGIN_RISK_RAW_TEXT_PATCH;
}

static void RecordOrUpdateRawPatchLocked(const char* ownerFile, BYTE* addr, size_t len, const BYTE* newBytes)
{
    if (!ownerFile || !ownerFile[0] || !addr || len == 0 || !newBytes) return;

    for (int i = 0; i < g_rawPatchCount; ++i)
    {
        PluginRawPatch* rp = &g_rawPatches[i];
        if (_stricmp(rp->ownerFile, ownerFile) == 0 && rp->addr == addr && rp->len == len)
        {
            memcpy(rp->patchedBytes, newBytes, len);
            rp->active = true;
            MarkPluginRawPatchRisk(ownerFile);
            return;
        }
    }

    if (g_rawPatchCount >= MAX_RAW_PATCHES) return;

    BYTE* cleanBuf   = (BYTE*)HeapAlloc(GetProcessHeap(), 0, len);
    BYTE* patchedBuf = (BYTE*)HeapAlloc(GetProcessHeap(), 0, len);
    if (!cleanBuf || !patchedBuf)
    {
        if (cleanBuf) HeapFree(GetProcessHeap(), 0, cleanBuf);
        if (patchedBuf) HeapFree(GetProcessHeap(), 0, patchedBuf);
        return;
    }

    ReadCleanCodeBytes(addr, len, cleanBuf);
    memcpy(patchedBuf, newBytes, len);

    PluginRawPatch* rp = &g_rawPatches[g_rawPatchCount++];
    memset(rp, 0, sizeof(*rp));
    strncpy_s(rp->ownerFile, sizeof(rp->ownerFile), ownerFile, _TRUNCATE);
    rp->addr         = addr;
    rp->len          = len;
    rp->cleanBytes   = cleanBuf;
    rp->patchedBytes = patchedBuf;
    rp->active       = true;
    MarkPluginRawPatchRisk(ownerFile);
}

static void CommitPendingVpDiffLocked(PendingVpWindow* win)
{
    if (!win || !win->addr || !win->preBytes || win->len == 0) return;

    size_t i = 0;
    while (i < win->len)
    {
        if (win->addr[i] == win->preBytes[i])
        {
            ++i;
            continue;
        }
        size_t runStart = i;
        while (i < win->len && win->addr[i] != win->preBytes[i])
            ++i;
        size_t runLen = i - runStart;
        BYTE*  subAddr = win->addr + runStart;

        RecordOrUpdateRawPatchLocked(win->ownerFile, subAddr, runLen, subAddr);

        // If the raw patch overlapped an active HookChainSite, re-stamp the site's entry jump immediately.
        for (int s = 0; s < g_hookSiteCount; ++s)
        {
            HookChainSite* site = &g_hookSites[s];
            if (site->targetCurrentlyPatched && RangesOverlap(subAddr, runLen, site->target, site->stolen))
            {
                RelinkHookChainSite(site);
            }
        }
    }
}

static void FinalizePendingRawPatchesForOwner(const char* ownerFile)
{
    EnsureLoaderLock();
    EnterCriticalSection(&g_lock);
    int keep = 0;
    for (int i = 0; i < g_pendingVpCount && i < MAX_PENDING_VP; ++i)
    {
        PendingVpWindow* w = &g_pendingVp[i];
        bool match = (!ownerFile || _stricmp(w->ownerFile, ownerFile) == 0);
        if (match)
        {
            CommitPendingVpDiffLocked(w);
            BYTE* pre = w->preBytes;
            memset(w, 0, sizeof(*w));
            if (pre) HeapFree(GetProcessHeap(), 0, pre);
        }
        else
        {
            if (keep != i)
                memcpy(&g_pendingVp[keep], w, sizeof(PendingVpWindow));
            ++keep;
        }
    }
    for (int k = keep; k < g_pendingVpCount && k < MAX_PENDING_VP; ++k)
        memset(&g_pendingVp[k], 0, sizeof(PendingVpWindow));
    g_pendingVpCount = keep;
    LeaveCriticalSection(&g_lock);
}

static void FreeAllRawPatches()
{
    for (int i = 0; i < g_pendingVpCount && i < MAX_PENDING_VP; ++i)
    {
        BYTE* pre = g_pendingVp[i].preBytes;
        memset(&g_pendingVp[i], 0, sizeof(g_pendingVp[i]));
        if (pre)
            HeapFree(GetProcessHeap(), 0, pre);
    }
    g_pendingVpCount = 0;

    for (int i = 0; i < g_rawPatchCount && i < MAX_RAW_PATCHES; ++i)
    {
        BYTE* cleanP   = g_rawPatches[i].cleanBytes;
        BYTE* patchedP = g_rawPatches[i].patchedBytes;
        memset(&g_rawPatches[i], 0, sizeof(g_rawPatches[i]));
        if (cleanP)
            HeapFree(GetProcessHeap(), 0, cleanP);
        if (patchedP)
            HeapFree(GetProcessHeap(), 0, patchedP);
    }
    g_rawPatchCount = 0;
}

static BOOL WINAPI h_PluginVirtualProtect(LPVOID lpAddress, SIZE_T dwSize,
                                          DWORD flNewProtect, PDWORD lpflOldProtect)
{
    const void* retAddr = _ReturnAddress();
    LoadedPlugin* lp = FindPluginByCodeAddress(retAddr);
    t_VirtualProtectFn realVp = (lp && lp->orig.fnVirtualProtect) ? lp->orig.fnVirtualProtect : &VirtualProtect;

    const char* owner = lp ? lp->file : ((g_currentPlugin && strcmp(g_currentPlugin, "?") != 0) ? g_currentPlugin : NULL);
    if (!owner || _stricmp(owner, "RepublicMP.dll") == 0)
        return realVp(lpAddress, dwSize, flNewProtect, lpflOldProtect);

    BYTE*  trackedStart = NULL;
    size_t trackedLen   = 0;
    if (!ClampToTrackedCodeRegion((const BYTE*)lpAddress, (size_t)dwSize, &trackedStart, &trackedLen) ||
        trackedLen > 65536u)
    {
        return realVp(lpAddress, dwSize, flNewProtect, lpflOldProtect);
    }

    if (IsWritablePageProtect(flNewProtect))
    {
        BYTE* preSnap = (BYTE*)HeapAlloc(GetProcessHeap(), 0, trackedLen);
        if (preSnap && ReadablePtr(trackedStart, trackedLen))
        {
            memcpy(preSnap, trackedStart, trackedLen);
        }
        else if (preSnap)
        {
            HeapFree(GetProcessHeap(), 0, preSnap);
            preSnap = NULL;
        }

        BOOL ok = realVp(lpAddress, dwSize, flNewProtect, lpflOldProtect);
        if (ok && preSnap)
        {
            EnsureLoaderLock();
            EnterCriticalSection(&g_lock);
            // Flush any previous open window for the same owner before recording a new one.
            for (int i = 0; i < g_pendingVpCount && i < MAX_PENDING_VP; ++i)
            {
                if (_stricmp(g_pendingVp[i].ownerFile, owner) == 0 &&
                    RangesOverlap(g_pendingVp[i].addr, g_pendingVp[i].len, trackedStart, trackedLen))
                {
                    CommitPendingVpDiffLocked(&g_pendingVp[i]);
                    BYTE* oldPre = g_pendingVp[i].preBytes;
                    if (i != g_pendingVpCount - 1)
                        memcpy(&g_pendingVp[i], &g_pendingVp[g_pendingVpCount - 1], sizeof(PendingVpWindow));
                    memset(&g_pendingVp[g_pendingVpCount - 1], 0, sizeof(PendingVpWindow));
                    --g_pendingVpCount;
                    --i;
                    if (oldPre) HeapFree(GetProcessHeap(), 0, oldPre);
                }
            }
            if (g_pendingVpCount < MAX_PENDING_VP)
            {
                PendingVpWindow* w = &g_pendingVp[g_pendingVpCount++];
                strncpy_s(w->ownerFile, sizeof(w->ownerFile), owner, _TRUNCATE);
                w->addr     = trackedStart;
                w->len      = trackedLen;
                w->preBytes = preSnap;
                preSnap     = NULL;
            }
            LeaveCriticalSection(&g_lock);
        }
        if (preSnap) HeapFree(GetProcessHeap(), 0, preSnap);
        return ok;
    }

    // Restoring non-writable protection: commit the diff before locking pages back down.
    FinalizePendingRawPatchesForOwner(owner);
    return realVp(lpAddress, dwSize, flNewProtect, lpflOldProtect);
}

// ---------------------------------------------------------------- Per-Plugin IAT .ini VFS Redirection

static bool EndsWithIniI(const wchar_t* s)
{
    if (!s) return false;
    size_t n = wcslen(s);
    return n > 4u && _wcsicmp(s + n - 4u, L".ini") == 0;
}

static bool WideDirMatchesUtf8Dir(const wchar_t* fullQueryDir, const char* candDirA)
{
    if (!fullQueryDir || !fullQueryDir[0] || !candDirA || !candDirA[0]) return false;
    wchar_t candW[1024]     = {0};
    wchar_t fullCandW[1024] = {0};
    if (!TsmCrypto_PathUtf8OrAcpToWide(candDirA, candW, 1024)) return false;
    if (!GetFullPathNameW(candW, 1024, fullCandW, NULL)) return false;
    TrimTrailingPathSlashesW(fullCandW);
    return _wcsicmp(fullQueryDir, fullCandW) == 0;
}

static bool IsRegisteredPluginDirW(const wchar_t* fullQueryDir)
{
    if (!fullQueryDir || !fullQueryDir[0]) return false;
    if (WideDirMatchesUtf8Dir(fullQueryDir, g_pluginDir)) return true;

    if (g_gameDir[0])
    {
        static const char* const kExtRel[3] = {
            "FrontlineLoader\\plugins",
            "rml\\plugins",
            "plugins"
        };
        for (int i = 0; i < 3; ++i)
        {
            char cand[MAX_PATH] = {0};
            if (_snprintf_s(cand, sizeof(cand), _TRUNCATE, "%s\\%s", g_gameDir, kExtRel[i]) > 0 &&
                WideDirMatchesUtf8Dir(fullQueryDir, cand))
            {
                return true;
            }
        }
    }

    for (int i = 0; i < g_testExtraPluginDirCount && i < MAX_TEST_PLUGIN_DIRS; ++i)
    {
        if (WideDirMatchesUtf8Dir(fullQueryDir, g_testExtraPluginDirs[i]))
            return true;
    }
    for (int i = 0; i < g_knownPluginCount; ++i)
    {
        if (WideDirMatchesUtf8Dir(fullQueryDir, g_knownPlugins[i].dirPath))
            return true;
    }
    for (int i = 0; i < g_pluginCount; ++i)
    {
        if (WideDirMatchesUtf8Dir(fullQueryDir, g_plugin[i].dirPath))
            return true;
    }
    return false;
}

static bool ExtractPluginIniLeafW(const wchar_t* rawPath, bool* outWasRelative,
                                  wchar_t* outLeaf, size_t leafCap)
{
    if (outWasRelative) *outWasRelative = false;
    if (!rawPath || !rawPath[0] || !outLeaf || leafCap == 0) return false;
    outLeaf[0] = L'\0';

    wchar_t norm[1024];
    size_t j = 0;
    const wchar_t* p = rawPath;
    if (p[0] == L'.' && (p[1] == L'\\' || p[1] == L'/')) p += 2;
    for (; *p && j + 1u < 1024u; ++p, ++j)
        norm[j] = (*p == L'/') ? L'\\' : *p;
    norm[j] = L'\0';

    if (wcsstr(norm, L".mp_session_ini\\") != NULL || wcsstr(norm, L".MP_SESSION_INI\\") != NULL)
        return false;

    if (_wcsnicmp(norm, L"plugins\\", 8u) == 0)
    {
        const wchar_t* leaf = norm + 8u;
        if (!leaf[0] || wcschr(leaf, L'\\') != NULL || !EndsWithIniI(leaf))
            return false;
        if (outWasRelative) *outWasRelative = true;
        wcsncpy_s(outLeaf, leafCap, leaf, _TRUNCATE);
        return true;
    }

    // Check absolute or rooted "<anyPluginDir>\<leaf>.ini"
    const wchar_t* lastSep = wcsrchr(norm, L'\\');
    if (!lastSep || !EndsWithIniI(lastSep + 1)) return false;
    const wchar_t* leaf = lastSep + 1;

    size_t prefixLen = (size_t)(lastSep - norm);
    if (prefixLen == 0 || prefixLen >= 1024u) return false;

    wchar_t dirPart[1024];
    memcpy(dirPart, norm, prefixLen * sizeof(wchar_t));
    dirPart[prefixLen] = L'\0';

    wchar_t fullQueryDir[1024] = {0};
    if (!GetFullPathNameW(dirPart, 1024, fullQueryDir, NULL)) return false;
    TrimTrailingPathSlashesW(fullQueryDir);
    if (!IsRegisteredPluginDirW(fullQueryDir)) return false;

    wcsncpy_s(outLeaf, leafCap, leaf, _TRUNCATE);
    return true;
}

static bool TryResolveWideExistingPathFromUtf8(const char* candUtf8, wchar_t* outResolved, size_t outCap)
{
    if (!candUtf8 || !candUtf8[0] || !outResolved || outCap == 0) return false;
    wchar_t candW[1024] = {0};
    if (!TsmCrypto_PathUtf8OrAcpToWide(candUtf8, candW, 1024)) return false;
    wchar_t fullCand[1024] = {0};
    const wchar_t* checkPath = GetFullPathNameW(candW, 1024, fullCand, NULL) ? fullCand : candW;
    if (!IsRegularFileW(checkPath)) return false;
    wcsncpy_s(outResolved, outCap, checkPath, _TRUNCATE);
    return true;
}

static bool ResolvePluginIniPathW(const wchar_t* rawPath, bool isWriteAccess, bool forceAbsoluteForProfileApi,
                                  wchar_t* outResolved, size_t outCap)
{
    if (isWriteAccess || !rawPath || !outResolved || outCap == 0) return false;

    bool    wasRelative = false;
    wchar_t leaf[260];
    if (!ExtractPluginIniLeafW(rawPath, &wasRelative, leaf, 260)) return false;

    // 1. Co-op session override (.mp_session_ini\<leaf>) always takes precedence.
    if (g_sessionIniDir[0] != '\0')
    {
        wchar_t sessDirW[1024];
        if (TsmCrypto_PathUtf8OrAcpToWide(g_sessionIniDir, sessDirW, 1024))
        {
            wchar_t cand[1024];
            if (_snwprintf_s(cand, 1024, _TRUNCATE, L"%s\\%s", sessDirW, leaf) > 0)
            {
                wchar_t fullCand[1024];
                const wchar_t* checkPath = GetFullPathNameW(cand, 1024, fullCand, NULL) ? fullCand : cand;
                if (IsRegularFileW(checkPath))
                {
                    wcsncpy_s(outResolved, outCap, checkPath, _TRUNCATE);
                    return true;
                }
            }
        }
    }

    // 2. If caller already passed an existing absolute/rooted path, let it open directly.
    if (!wasRelative && IsRegularFileW(rawPath))
        return false;

    char leafA[260] = {0};
    if (WideCharToMultiByte(CP_UTF8, 0, leaf, -1, leafA, sizeof(leafA), NULL, NULL) <= 0)
        return false;
    char stemA[64] = {0};
    ExtractFileStem(leafA, stemA, sizeof(stemA));

    const KnownPluginEntry* kp = FindKnownPluginById(stemA);
    const LoadedPlugin*     lp = kp ? NULL : FindLoadedPluginById(stemA);
    const char* preferredDir   = (kp && kp->dirPath[0]) ? kp->dirPath : ((lp && lp->dirPath[0]) ? lp->dirPath : NULL);

    // 3. Prefer the owning plugin's actual directory first.
    if (preferredDir && preferredDir[0])
    {
        char prefIni[MAX_PATH] = {0};
        _snprintf_s(prefIni, sizeof(prefIni), _TRUNCATE, "%s\\%s", preferredDir, leafA);
        if (TryResolveWideExistingPathFromUtf8(prefIni, outResolved, outCap))
            return true;
    }

    // 4. For relative non-profile file opens, keep CWD hit if present.
    if (wasRelative && !forceAbsoluteForProfileApi && IsRegularFileW(rawPath))
        return false;

    // 5. Fallback across g_pluginDir and all external plugin directories (<gameDir>\FrontlineLoader\plugins, rml\plugins, plugins).
    char diskIni[MAX_PATH] = {0};
    ResolvePluginDefaultIniOnDiskA(stemA, preferredDir, diskIni, sizeof(diskIni));
    if (TryResolveWideExistingPathFromUtf8(diskIni, outResolved, outCap))
        return true;

    return false;
}

static bool ResolvePluginIniPathA(const char* rawPath, bool isWriteAccess, bool forceAbsoluteForProfileApi,
                                  char* outResolved, size_t outCap)
{
    if (isWriteAccess || !rawPath || !outResolved || outCap == 0) return false;
    wchar_t rawW[1024];
    if (!TsmCrypto_PathUtf8OrAcpToWide(rawPath, rawW, 1024)) return false;
    wchar_t resW[1024];
    if (!ResolvePluginIniPathW(rawW, isWriteAccess, forceAbsoluteForProfileApi, resW, 1024))
        return false;
    int n = WideCharToMultiByte(CP_ACP, 0, resW, -1, outResolved, (int)outCap, NULL, NULL);
    return n > 0;
}

static bool IsWin32CreateWrite(DWORD access, DWORD disp)
{
    if ((access & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE)) != 0)
        return true;
    return disp == CREATE_ALWAYS || disp == CREATE_NEW || disp == TRUNCATE_EXISTING;
}

static HANDLE WINAPI h_PluginCreateFileA(LPCSTR path, DWORD access, DWORD share,
                                         LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                         DWORD flags, HANDLE tmpl)
{
    LoadedPlugin* lp = FindPluginByCodeAddress(_ReturnAddress());
    t_CreateFileA fn = (lp && lp->orig.fnCreateFileA) ? lp->orig.fnCreateFileA : &CreateFileA;
    char redir[1024];
    if (ResolvePluginIniPathA(path, IsWin32CreateWrite(access, disp), false, redir, sizeof(redir)))
        return fn(redir, access, share, sa, disp, flags, tmpl);
    return fn(path, access, share, sa, disp, flags, tmpl);
}

static HANDLE WINAPI h_PluginCreateFileW(LPCWSTR path, DWORD access, DWORD share,
                                         LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                         DWORD flags, HANDLE tmpl)
{
    LoadedPlugin* lp = FindPluginByCodeAddress(_ReturnAddress());
    t_CreateFileW fn = (lp && lp->orig.fnCreateFileW) ? lp->orig.fnCreateFileW : &CreateFileW;
    wchar_t redir[1024];
    if (ResolvePluginIniPathW(path, IsWin32CreateWrite(access, disp), false, redir, 1024))
        return fn(redir, access, share, sa, disp, flags, tmpl);
    return fn(path, access, share, sa, disp, flags, tmpl);
}

static FILE* __cdecl h_PluginFopen(const char* path, const char* mode)
{
    LoadedPlugin* lp = FindPluginByCodeAddress(_ReturnAddress());
    t_fopen fn = (lp && lp->orig.fnFopen) ? lp->orig.fnFopen : &fopen;
    bool isWrite = !mode || mode[0] != 'r' || strchr(mode, '+') != NULL;
    char redir[1024];
    if (ResolvePluginIniPathA(path, isWrite, false, redir, sizeof(redir)))
        return fn(redir, mode);
    return fn(path, mode);
}

static errno_t __cdecl h_PluginFopenS(FILE** outF, const char* path, const char* mode)
{
    LoadedPlugin* lp = FindPluginByCodeAddress(_ReturnAddress());
    t_fopen_s fn = (lp && lp->orig.fnFopenS) ? lp->orig.fnFopenS : &fopen_s;
    bool isWrite = !mode || mode[0] != 'r' || strchr(mode, '+') != NULL;
    char redir[1024];
    if (ResolvePluginIniPathA(path, isWrite, false, redir, sizeof(redir)))
        return fn(outF, redir, mode);
    return fn(outF, path, mode);
}

static FILE* __cdecl h_PluginWfopen(const wchar_t* path, const wchar_t* mode)
{
    LoadedPlugin* lp = FindPluginByCodeAddress(_ReturnAddress());
    t_wfopen fn = (lp && lp->orig.fnWfopen) ? lp->orig.fnWfopen : &_wfopen;
    bool isWrite = !mode || mode[0] != L'r' || wcschr(mode, L'+') != NULL;
    wchar_t redir[1024];
    if (ResolvePluginIniPathW(path, isWrite, false, redir, 1024))
        return fn(redir, mode);
    return fn(path, mode);
}

static errno_t __cdecl h_PluginWfopenS(FILE** outF, const wchar_t* path, const wchar_t* mode)
{
    LoadedPlugin* lp = FindPluginByCodeAddress(_ReturnAddress());
    t_wfopen_s fn = (lp && lp->orig.fnWfopenS) ? lp->orig.fnWfopenS : &_wfopen_s;
    bool isWrite = !mode || mode[0] != L'r' || wcschr(mode, L'+') != NULL;
    wchar_t redir[1024];
    if (ResolvePluginIniPathW(path, isWrite, false, redir, 1024))
        return fn(outF, redir, mode);
    return fn(outF, path, mode);
}

static UINT WINAPI h_PluginGetPrivateProfileIntA(LPCSTR sec, LPCSTR key, INT defVal, LPCSTR file)
{
    LoadedPlugin* lp = FindPluginByCodeAddress(_ReturnAddress());
    t_GetPrivateProfileIntAFn fn = (lp && lp->orig.fnGetPrivateProfileIntA)
        ? lp->orig.fnGetPrivateProfileIntA : &GetPrivateProfileIntA;
    char redir[1024];
    if (ResolvePluginIniPathA(file, false, true, redir, sizeof(redir)))
        return fn(sec, key, defVal, redir);
    return fn(sec, key, defVal, file);
}

static UINT WINAPI h_PluginGetPrivateProfileIntW(LPCWSTR sec, LPCWSTR key, INT defVal, LPCWSTR file)
{
    LoadedPlugin* lp = FindPluginByCodeAddress(_ReturnAddress());
    t_GetPrivateProfileIntWFn fn = (lp && lp->orig.fnGetPrivateProfileIntW)
        ? lp->orig.fnGetPrivateProfileIntW : &GetPrivateProfileIntW;
    wchar_t redir[1024];
    if (ResolvePluginIniPathW(file, false, true, redir, 1024))
        return fn(sec, key, defVal, redir);
    return fn(sec, key, defVal, file);
}

static DWORD WINAPI h_PluginGetPrivateProfileStringA(LPCSTR sec, LPCSTR key, LPCSTR defVal,
                                                     LPSTR outBuf, DWORD outSize, LPCSTR file)
{
    LoadedPlugin* lp = FindPluginByCodeAddress(_ReturnAddress());
    t_GetPrivateProfileStringAFn fn = (lp && lp->orig.fnGetPrivateProfileStringA)
        ? lp->orig.fnGetPrivateProfileStringA : &GetPrivateProfileStringA;
    char redir[1024];
    if (ResolvePluginIniPathA(file, false, true, redir, sizeof(redir)))
        return fn(sec, key, defVal, outBuf, outSize, redir);
    return fn(sec, key, defVal, outBuf, outSize, file);
}

static DWORD WINAPI h_PluginGetPrivateProfileStringW(LPCWSTR sec, LPCWSTR key, LPCWSTR defVal,
                                                     LPWSTR outBuf, DWORD outSize, LPCWSTR file)
{
    LoadedPlugin* lp = FindPluginByCodeAddress(_ReturnAddress());
    t_GetPrivateProfileStringWFn fn = (lp && lp->orig.fnGetPrivateProfileStringW)
        ? lp->orig.fnGetPrivateProfileStringW : &GetPrivateProfileStringW;
    wchar_t redir[1024];
    if (ResolvePluginIniPathW(file, false, true, redir, 1024))
        return fn(sec, key, defVal, outBuf, outSize, redir);
    return fn(sec, key, defVal, outBuf, outSize, file);
}

static DWORD WINAPI h_PluginGetPrivateProfileSectionA(LPCSTR sec, LPSTR outBuf, DWORD outSize, LPCSTR file)
{
    LoadedPlugin* lp = FindPluginByCodeAddress(_ReturnAddress());
    t_GetPrivateProfileSectionAFn fn = (lp && lp->orig.fnGetPrivateProfileSectionA)
        ? lp->orig.fnGetPrivateProfileSectionA : &GetPrivateProfileSectionA;
    char redir[1024];
    if (ResolvePluginIniPathA(file, false, true, redir, sizeof(redir)))
        return fn(sec, outBuf, outSize, redir);
    return fn(sec, outBuf, outSize, file);
}

static DWORD WINAPI h_PluginGetPrivateProfileSectionNamesA(LPSTR outBuf, DWORD outSize, LPCSTR file)
{
    LoadedPlugin* lp = FindPluginByCodeAddress(_ReturnAddress());
    t_GetPrivateProfileSectionNamesAFn fn = (lp && lp->orig.fnGetPrivateProfileSectionNamesA)
        ? lp->orig.fnGetPrivateProfileSectionNamesA : &GetPrivateProfileSectionNamesA;
    char redir[1024];
    if (ResolvePluginIniPathA(file, false, true, redir, sizeof(redir)))
        return fn(outBuf, outSize, redir);
    return fn(outBuf, outSize, file);
}

// ---------------------------------------------------------------- Per-Plugin IAT Determinism-Sandbox (TSM_SERVICE_DET_SANDBOX)

static TsmDetSandboxCallbacks g_detSandboxCb = {};

static int ds_SetCallbacks(const TsmDetSandboxCallbacks* cb)
{
    if (!cb)
    {
        memset(&g_detSandboxCb, 0, sizeof(g_detSandboxCb));
        MemoryBarrier();
        return 1;
    }
    if (cb->structSize < sizeof(TsmDetSandboxCallbacks))
        return 0;
    g_detSandboxCb = *cb;
    MemoryBarrier();
    return 1;
}

static const TsmDetSandboxApi kDetSandboxApi = {
    ds_SetCallbacks
};

static bool IsDetSandboxSimActive()
{
    return g_detSandboxCb.isSimWindowActive != NULL && g_detSandboxCb.isSimWindowActive() != 0;
}

static void ResolveSandboxCallSite(const void* retAddr, LoadedPlugin** outPlugin,
                                   unsigned long long* outHash, unsigned* outRva)
{
    LoadedPlugin* lp = FindPluginByCodeAddress(retAddr);
    if (outPlugin) *outPlugin = lp;
    if (lp)
    {
        *outHash = lp->sandboxIdHash;
        *outRva  = (unsigned)((const BYTE*)retAddr - lp->moduleBase);
    }
    else
    {
        *outHash = 0xCBF29CE484222325ULL;
        *outRva  = 0u;
    }
}

static void FillBufferDeterministicRand(unsigned long long pluginHash, unsigned callRva,
                                        unsigned char* dst, ULONG byteLen)
{
    ULONG pos = 0;
    while (pos < byteLen)
    {
        unsigned w = g_detSandboxCb.pluginRandU32(pluginHash, callRva);
        ULONG chunk = (byteLen - pos >= 4u) ? 4u : (byteLen - pos);
        memcpy(dst + pos, &w, chunk);
        pos += chunk;
    }
}

static int __cdecl h_PluginRand(void)
{
    const void* retAddr = _ReturnAddress();
    LoadedPlugin* lp = NULL;
    unsigned long long pluginHash = 0;
    unsigned callRva = 0;
    ResolveSandboxCallSite(retAddr, &lp, &pluginHash, &callRva);

    if (IsDetSandboxSimActive() && g_detSandboxCb.pluginRandU32)
        return (int)(g_detSandboxCb.pluginRandU32(pluginHash, callRva) & 0x7FFFu);

    if (lp && lp->mtRandTramp) return lp->mtRandTramp();
    if (lp && lp->orig.fnRand) return lp->orig.fnRand();
    return rand();
}

static void __cdecl h_PluginSrand(unsigned int seed)
{
    const void* retAddr = _ReturnAddress();
    if (IsDetSandboxSimActive()) return;
    LoadedPlugin* lp = FindPluginByCodeAddress(retAddr);
    if (lp && lp->orig.fnSrand) { lp->orig.fnSrand(seed); return; }
    srand(seed);
}

static t_SystemFunction036Fn ResolveRealRtlGenRandom()
{
    static t_SystemFunction036Fn s_fn = NULL;
    if (!s_fn)
    {
        HMODULE adv = GetModuleHandleA("advapi32.dll");
        if (!adv) adv = LoadLibraryA("advapi32.dll");
        if (adv) s_fn = (t_SystemFunction036Fn)GetProcAddress(adv, "SystemFunction036");
    }
    return s_fn;
}

static errno_t __cdecl h_PluginRandS(unsigned int* outVal)
{
    if (!outVal) return 22;
    const void* retAddr = _ReturnAddress();
    LoadedPlugin* lp = NULL;
    unsigned long long pluginHash = 0;
    unsigned callRva = 0;
    ResolveSandboxCallSite(retAddr, &lp, &pluginHash, &callRva);

    if (IsDetSandboxSimActive() && g_detSandboxCb.pluginRandU32)
    {
        *outVal = g_detSandboxCb.pluginRandU32(pluginHash, callRva);
        return 0;
    }
    if (lp && lp->orig.fnRandS) return lp->orig.fnRandS(outVal);
    t_SystemFunction036Fn rtl = ResolveRealRtlGenRandom();
    if (rtl && rtl(outVal, (ULONG)sizeof(*outVal))) return 0;
    return 22;
}

static LONG WINAPI h_PluginBCryptGenRandom(BCRYPT_ALG_HANDLE hAlg, PUCHAR pbBuffer,
                                           ULONG cbBuffer, ULONG dwFlags)
{
    const void* retAddr = _ReturnAddress();
    LoadedPlugin* lp = NULL;
    unsigned long long pluginHash = 0;
    unsigned callRva = 0;
    ResolveSandboxCallSite(retAddr, &lp, &pluginHash, &callRva);

    if (IsDetSandboxSimActive() && g_detSandboxCb.pluginRandU32)
    {
        if (!pbBuffer && cbBuffer > 0) return (LONG)0xC000000DL;
        if (pbBuffer && cbBuffer > 0)
            FillBufferDeterministicRand(pluginHash, callRva, pbBuffer, cbBuffer);
        return 0;
    }
    t_BCryptGenRandomFn fn = (lp && lp->orig.fnBCryptGenRandom) ? lp->orig.fnBCryptGenRandom : &BCryptGenRandom;
    return fn(hAlg, pbBuffer, cbBuffer, dwFlags);
}

static BOOLEAN WINAPI h_PluginSystemFunction036(PVOID RandomBuffer, ULONG RandomBufferLength)
{
    const void* retAddr = _ReturnAddress();
    LoadedPlugin* lp = NULL;
    unsigned long long pluginHash = 0;
    unsigned callRva = 0;
    ResolveSandboxCallSite(retAddr, &lp, &pluginHash, &callRva);

    if (IsDetSandboxSimActive() && g_detSandboxCb.pluginRandU32)
    {
        if (!RandomBuffer && RandomBufferLength > 0) return FALSE;
        if (RandomBuffer && RandomBufferLength > 0)
            FillBufferDeterministicRand(pluginHash, callRva, (unsigned char*)RandomBuffer, RandomBufferLength);
        return TRUE;
    }
    t_SystemFunction036Fn fn = (lp && lp->orig.fnSystemFunction036)
        ? lp->orig.fnSystemFunction036 : ResolveRealRtlGenRandom();
    return fn ? fn(RandomBuffer, RandomBufferLength) : FALSE;
}

static DWORD WINAPI h_PluginGetTickCount(void)
{
    const void* retAddr = _ReturnAddress();
    if (IsDetSandboxSimActive() && g_detSandboxCb.virtualTickMs)
        return (DWORD)(g_detSandboxCb.virtualTickMs() & 0xFFFFFFFFULL);
    LoadedPlugin* lp = FindPluginByCodeAddress(retAddr);
    t_GetTickCountFn fn = (lp && lp->orig.fnGetTickCount) ? lp->orig.fnGetTickCount : &GetTickCount;
    return fn();
}

static ULONGLONG WINAPI h_PluginGetTickCount64(void)
{
    const void* retAddr = _ReturnAddress();
    if (IsDetSandboxSimActive() && g_detSandboxCb.virtualTickMs)
        return (ULONGLONG)g_detSandboxCb.virtualTickMs();
    LoadedPlugin* lp = FindPluginByCodeAddress(retAddr);
    t_GetTickCount64Fn fn = (lp && lp->orig.fnGetTickCount64) ? lp->orig.fnGetTickCount64 : &GetTickCount64;
    return fn();
}

static BOOL WINAPI h_PluginQueryPerformanceCounter(LARGE_INTEGER* lpCount)
{
    const void* retAddr = _ReturnAddress();
    if (IsDetSandboxSimActive() && g_detSandboxCb.virtualQpcCounter)
    {
        if (!lpCount) return FALSE;
        static LONGLONG s_realFreq = 0;
        if (s_realFreq <= 0)
        {
            LARGE_INTEGER fq;
            fq.QuadPart = 10000000LL;
            QueryPerformanceFrequency(&fq);
            s_realFreq = (fq.QuadPart > 0) ? fq.QuadPart : 10000000LL;
        }
        lpCount->QuadPart = g_detSandboxCb.virtualQpcCounter(s_realFreq);
        return TRUE;
    }
    LoadedPlugin* lp = FindPluginByCodeAddress(retAddr);
    t_QueryPerformanceCounterFn fn = (lp && lp->orig.fnQueryPerformanceCounter)
        ? lp->orig.fnQueryPerformanceCounter : &QueryPerformanceCounter;
    return fn(lpCount);
}

static long long __cdecl h_PluginTime64(long long* outTime)
{
    const void* retAddr = _ReturnAddress();
    if (IsDetSandboxSimActive() && g_detSandboxCb.virtualUnixTimeSec)
    {
        long long t = g_detSandboxCb.virtualUnixTimeSec();
        if (outTime) *outTime = t;
        return t;
    }
    LoadedPlugin* lp = FindPluginByCodeAddress(retAddr);
    if (lp && lp->orig.fnTime64) return lp->orig.fnTime64(outTime);
    __time64_t realT = _time64(NULL);
    if (outTime) *outTime = (long long)realT;
    return (long long)realT;
}

static long __cdecl h_PluginTime32(long* outTime)
{
    const void* retAddr = _ReturnAddress();
    if (IsDetSandboxSimActive() && g_detSandboxCb.virtualUnixTimeSec)
    {
        long t = (long)g_detSandboxCb.virtualUnixTimeSec();
        if (outTime) *outTime = t;
        return t;
    }
    LoadedPlugin* lp = FindPluginByCodeAddress(retAddr);
    if (lp && lp->orig.fnTime32) return lp->orig.fnTime32(outTime);
    __time32_t realT = _time32(NULL);
    if (outTime) *outTime = (long)realT;
    return (long)realT;
}

static void WriteUnixSecToFileTime(long long unixSec, LPFILETIME outFt)
{
    if (!outFt) return;
    const unsigned long long kEpochDiff100ns = 116444736000000000ULL;
    unsigned long long ft = ((unixSec >= 0) ? ((unsigned long long)unixSec * 10000000ULL) : 0ULL) + kEpochDiff100ns;
    outFt->dwLowDateTime  = (DWORD)(ft & 0xFFFFFFFFULL);
    outFt->dwHighDateTime = (DWORD)(ft >> 32);
}

static void WINAPI h_PluginGetSystemTimeAsFileTime(LPFILETIME lpFt)
{
    const void* retAddr = _ReturnAddress();
    if (IsDetSandboxSimActive() && g_detSandboxCb.virtualUnixTimeSec)
    {
        WriteUnixSecToFileTime(g_detSandboxCb.virtualUnixTimeSec(), lpFt);
        return;
    }
    LoadedPlugin* lp = FindPluginByCodeAddress(retAddr);
    t_GetSystemTimeAsFileTimeFn fn = (lp && lp->orig.fnGetSystemTimeAsFileTime)
        ? lp->orig.fnGetSystemTimeAsFileTime : &GetSystemTimeAsFileTime;
    fn(lpFt);
}

static void WINAPI h_PluginGetSystemTimePreciseAsFileTime(LPFILETIME lpFt)
{
    const void* retAddr = _ReturnAddress();
    if (IsDetSandboxSimActive() && g_detSandboxCb.virtualUnixTimeSec)
    {
        WriteUnixSecToFileTime(g_detSandboxCb.virtualUnixTimeSec(), lpFt);
        return;
    }
    LoadedPlugin* lp = FindPluginByCodeAddress(retAddr);
    if (lp && lp->orig.fnGetSystemTimePreciseAsFileTime)
    {
        lp->orig.fnGetSystemTimePreciseAsFileTime(lpFt);
        return;
    }
    GetSystemTimePreciseAsFileTime(lpFt);
}

typedef void* (__cdecl* t_ucrt_malloc)(size_t);
static t_ucrt_malloc volatile g_realUcrtMalloc = NULL;

static bool IsUcrtHeapModule(HMODULE hMod)
{
    if (!hMod) return false;
    HMODULE hUcrt = GetModuleHandleA("ucrtbase.dll");
    if (hUcrt && hMod == hUcrt) return true;
    HMODULE hApiMs = GetModuleHandleA("api-ms-win-crt-heap-l1-1-0.dll");
    if (hApiMs && hMod == hApiMs) return true;

    char modPath[MAX_PATH] = {0};
    if (GetModuleFileNameA(hMod, modPath, MAX_PATH) == 0) return false;
    const char* base = strrchr(modPath, '\\');
    base = base ? (base + 1) : modPath;
    return _stricmp(base, "ucrtbase.dll") == 0 ||
           _stricmp(base, "ucrtbased.dll") == 0 ||
           _stricmp(base, "api-ms-win-crt-heap-l1-1-0.dll") == 0;
}

static t_ucrt_malloc ResolveRealUcrtMalloc(void)
{
    t_ucrt_malloc fn = g_realUcrtMalloc;
    if (fn) return fn;

    HMODULE hUcrt = GetModuleHandleA("ucrtbase.dll");
    if (!hUcrt) hUcrt = GetModuleHandleA("api-ms-win-crt-heap-l1-1-0.dll");
    if (!hUcrt) hUcrt = LoadLibraryA("ucrtbase.dll");
    if (hUcrt)
    {
        fn = (t_ucrt_malloc)GetProcAddress(hUcrt, "malloc");
        if (fn) g_realUcrtMalloc = fn;
    }
    return fn;
}

// MSVC x64 Release std::vector::_Tidy -> std::_Deallocate<16, 0> (SOVIET64.exe + 0x001A90)
// enforces _Adjust_manually_vector_aligned for bytes >= 0x1000 (_Big_allocation_threshold):
// 32-byte alignment + ((void**)ptr)[-1] = raw with 8 <= ptr - raw <= 39 before free(raw).
static void* __cdecl h_PluginUcrtStdVectorCompatMalloc(size_t bytes)
{
    t_ucrt_malloc realMalloc = ResolveRealUcrtMalloc();
    if (!realMalloc) return NULL;
    if (bytes < 0x1000u)
        return realMalloc(bytes);
    if (bytes > ((size_t)-1) - 39u)
        return NULL;

    void* raw = realMalloc(bytes + 39u);
    if (!raw) return NULL;
    uintptr_t aligned = ((uintptr_t)raw + 39u) & ~(uintptr_t)31u;
    ((void**)aligned)[-1] = raw;
    return (void*)aligned;
}

// Intercepts dynamic GetProcAddress inside /MT plugins (e.g. static libucrt resolving
// SystemFunction036 for rand_s(), GetSystemTimePreciseAsFileTime for time(), or
// FrontlineResources.dll resolving ucrtbase!malloc for SOVIET64.exe std::vector<Resource>).
static FARPROC WINAPI h_PluginGetProcAddress(HMODULE hMod, LPCSTR procName)
{
    LoadedPlugin* lp = FindPluginByCodeAddress(_ReturnAddress());
    t_GetProcAddressFn realGpa = (lp && lp->orig.fnGetProcAddress) ? lp->orig.fnGetProcAddress : &GetProcAddress;
    FARPROC realFn = realGpa(hMod, procName);
    if (!realFn || !procName || ((uintptr_t)procName >> 16) == 0)
        return realFn;

    if (strcmp(procName, "malloc") == 0 && IsUcrtHeapModule(hMod))
    {
        if (!g_realUcrtMalloc) g_realUcrtMalloc = (t_ucrt_malloc)realFn;
        return (FARPROC)&h_PluginUcrtStdVectorCompatMalloc;
    }

    if (strcmp(procName, "SystemFunction036") == 0)
    {
        if (lp && !lp->orig.fnSystemFunction036) lp->orig.fnSystemFunction036 = (t_SystemFunction036Fn)realFn;
        return (FARPROC)&h_PluginSystemFunction036;
    }
    if (strcmp(procName, "BCryptGenRandom") == 0)
    {
        if (lp && !lp->orig.fnBCryptGenRandom) lp->orig.fnBCryptGenRandom = (t_BCryptGenRandomFn)realFn;
        return (FARPROC)&h_PluginBCryptGenRandom;
    }
    if (strcmp(procName, "GetSystemTimePreciseAsFileTime") == 0)
    {
        if (lp && !lp->orig.fnGetSystemTimePreciseAsFileTime)
            lp->orig.fnGetSystemTimePreciseAsFileTime = (t_GetSystemTimeAsFileTimeFn)realFn;
        return (FARPROC)&h_PluginGetSystemTimePreciseAsFileTime;
    }
    if (strcmp(procName, "GetSystemTimeAsFileTime") == 0)
    {
        if (lp && !lp->orig.fnGetSystemTimeAsFileTime)
            lp->orig.fnGetSystemTimeAsFileTime = (t_GetSystemTimeAsFileTimeFn)realFn;
        return (FARPROC)&h_PluginGetSystemTimeAsFileTime;
    }
    if (strcmp(procName, "GetTickCount64") == 0)
    {
        if (lp && !lp->orig.fnGetTickCount64) lp->orig.fnGetTickCount64 = (t_GetTickCount64Fn)realFn;
        return (FARPROC)&h_PluginGetTickCount64;
    }
    return realFn;
}

static bool ContainsU32Pattern(const BYTE* buf, size_t len, uint32_t needle)
{
    if (len < 4u) return false;
    for (size_t i = 0; i + 4u <= len; ++i)
    {
        uint32_t v = 0;
        memcpy(&v, buf + i, 4u);
        if (v == needle) return true;
    }
    return false;
}

// When a plugin is compiled /MT, libucrt's rand() is linked statically into its .text
// instead of appearing in the IAT. Locate it cleanly via PE .pdata bounds + LCG constants
// (214013 = 0x000343FD, 2531011 = 0x00269EC3) and splice it into h_PluginRand.
static void HookStaticMtRandIfPresent(LoadedPlugin* lp)
{
    if (!lp || !lp->module || lp->orig.fnRand != NULL) return;

    BYTE* base = (BYTE*)lp->module;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    const IMAGE_DATA_DIRECTORY* excDir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (!excDir->VirtualAddress || excDir->Size < sizeof(RUNTIME_FUNCTION)) return;

    const RUNTIME_FUNCTION* rf = (const RUNTIME_FUNCTION*)(base + excDir->VirtualAddress);
    size_t count = excDir->Size / sizeof(RUNTIME_FUNCTION);
    for (size_t i = 0; i < count; ++i)
    {
        if (rf[i].EndAddress <= rf[i].BeginAddress) continue;
        size_t fnSize = (size_t)(rf[i].EndAddress - rf[i].BeginAddress);
        if (fnSize < 20u || fnSize > 128u || rf[i].EndAddress > lp->moduleSize) continue;

        BYTE* fnStart = base + rf[i].BeginAddress;
        if (!ContainsU32Pattern(fnStart, fnSize, 0x000343FDu) ||
            !ContainsU32Pattern(fnStart, fnSize, 0x00269EC3u))
        {
            continue;
        }

        // Step instruction-by-instruction to find exact prologue boundary >= 14 bytes.
        size_t pos = 0;
        bool decodeOk = true;
        while (pos < 14u)
        {
            DecodedX64Insn insn;
            if (!DecodeSingleX64Insn(fnStart, fnSize, pos, &insn))
            {
                decodeOk = false;
                break;
            }
            pos += insn.srcLen;
        }
        if (!decodeOk || pos < 14u || pos > sizeof(lp->mtRandOrigBytes)) continue;

        size_t stubBytes = 0;
        BYTE* stub = BuildRelocatedPrologueStub(fnStart, fnStart, pos, &stubBytes);
        if (!stub) continue;

        DWORD prot = 0;
        if (VirtualProtect(fnStart, pos, PAGE_EXECUTE_READWRITE, &prot))
        {
            memcpy(lp->mtRandOrigBytes, fnStart, pos);
            lp->mtRandTarget = fnStart;
            lp->mtRandStolen = pos;
            lp->mtRandTramp  = (t_crt_rand)stub;
            MemoryBarrier();

            fnStart[0] = 0xFF;
            fnStart[1] = 0x25;
            *(DWORD*)(fnStart + 2) = 0;
            *(void**)(fnStart + 6) = (void*)&h_PluginRand;
            for (size_t k = 14u; k < pos; ++k) fnStart[k] = 0x90;

            VirtualProtect(fnStart, pos, prot, &prot);
            FlushInstructionCache(GetCurrentProcess(), fnStart, pos);
        }
        break;
    }
}

static unsigned ScanModuleImportRisks(HMODULE mod)
{
    if (!mod) return 0u;
    const BYTE* base = (const BYTE*)mod;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0u;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0u;

    const IMAGE_DATA_DIRECTORY* dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir->VirtualAddress) return 0u;

    unsigned flags = 0u;
    const IMAGE_IMPORT_DESCRIPTOR* imp = (const IMAGE_IMPORT_DESCRIPTOR*)(base + dir->VirtualAddress);
    for (; imp->Name; ++imp)
    {
        const char* dllName = (const char*)(base + imp->Name);
        if (_stricmp(dllName, "d3d11.dll") == 0 || _stricmp(dllName, "dxgi.dll") == 0 ||
            _stricmp(dllName, "d3d12.dll") == 0 || _strnicmp(dllName, "d3dcompiler", 11) == 0)
        {
            flags |= TSM_PLUGIN_RISK_D3D_RENDER;
        }

        DWORD nameRva = imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk;
        if (!nameRva) continue;
        const IMAGE_THUNK_DATA* oft = (const IMAGE_THUNK_DATA*)(base + nameRva);
        for (; oft->u1.AddressOfData; ++oft)
        {
            if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal)) continue;
            const IMAGE_IMPORT_BY_NAME* ibn = (const IMAGE_IMPORT_BY_NAME*)(base + oft->u1.AddressOfData);
            const char* fn = (const char*)ibn->Name;
            if (strcmp(fn, "CreateThread") == 0 || strcmp(fn, "CreateRemoteThread") == 0 ||
                strcmp(fn, "_beginthread") == 0 || strcmp(fn, "_beginthreadex") == 0)
            {
                flags |= TSM_PLUGIN_RISK_BG_THREAD;
            }
            else if (strcmp(fn, "SetWindowLongPtrA") == 0 || strcmp(fn, "SetWindowLongPtrW") == 0 ||
                     strcmp(fn, "SetWindowLongA") == 0 || strcmp(fn, "SetWindowLongW") == 0 ||
                     strcmp(fn, "CallWindowProcA") == 0 || strcmp(fn, "CallWindowProcW") == 0)
            {
                flags |= TSM_PLUGIN_RISK_WNDPROC_INPUT;
            }
        }
    }
    return flags;
}

static void SwapPluginIatSlot(void** slot, void* detour, void** origField)
{
    if (!slot || !detour) return;
    DWORD prot = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &prot)) return;
    if (origField && !*origField) *origField = *slot;
    *slot = detour;
    VirtualProtect(slot, sizeof(void*), prot, &prot);
}

static void InstallUserPluginInternalIatHooks(LoadedPlugin* lp)
{
    if (!lp || !lp->module || _stricmp(lp->file, "RepublicMP.dll") == 0) return;

    BYTE* base = (BYTE*)lp->module;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    const IMAGE_DATA_DIRECTORY* dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir->VirtualAddress)
    {
        IMAGE_IMPORT_DESCRIPTOR* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir->VirtualAddress);
        for (; imp->Name; ++imp)
        {
            DWORD nameRva = imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk;
            if (!nameRva || !imp->FirstThunk) continue;
            IMAGE_THUNK_DATA* oft = (IMAGE_THUNK_DATA*)(base + nameRva);
            IMAGE_THUNK_DATA* ft  = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
            for (; oft->u1.AddressOfData; ++oft, ++ft)
            {
                if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal)) continue;
                const IMAGE_IMPORT_BY_NAME* ibn = (const IMAGE_IMPORT_BY_NAME*)(base + oft->u1.AddressOfData);
                const char* fn   = (const char*)ibn->Name;
                void**      slot = (void**)&ft->u1.Function;

                if (strcmp(fn, "VirtualProtect") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginVirtualProtect, (void**)&lp->orig.fnVirtualProtect);
                else if (strcmp(fn, "GetProcAddress") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginGetProcAddress, (void**)&lp->orig.fnGetProcAddress);
                else if (strcmp(fn, "CreateFileA") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginCreateFileA, (void**)&lp->orig.fnCreateFileA);
                else if (strcmp(fn, "CreateFileW") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginCreateFileW, (void**)&lp->orig.fnCreateFileW);
                else if (strcmp(fn, "fopen") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginFopen, (void**)&lp->orig.fnFopen);
                else if (strcmp(fn, "fopen_s") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginFopenS, (void**)&lp->orig.fnFopenS);
                else if (strcmp(fn, "_wfopen") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginWfopen, (void**)&lp->orig.fnWfopen);
                else if (strcmp(fn, "_wfopen_s") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginWfopenS, (void**)&lp->orig.fnWfopenS);
                else if (strcmp(fn, "GetPrivateProfileIntA") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginGetPrivateProfileIntA, (void**)&lp->orig.fnGetPrivateProfileIntA);
                else if (strcmp(fn, "GetPrivateProfileIntW") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginGetPrivateProfileIntW, (void**)&lp->orig.fnGetPrivateProfileIntW);
                else if (strcmp(fn, "GetPrivateProfileStringA") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginGetPrivateProfileStringA, (void**)&lp->orig.fnGetPrivateProfileStringA);
                else if (strcmp(fn, "GetPrivateProfileStringW") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginGetPrivateProfileStringW, (void**)&lp->orig.fnGetPrivateProfileStringW);
                else if (strcmp(fn, "GetPrivateProfileSectionA") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginGetPrivateProfileSectionA, (void**)&lp->orig.fnGetPrivateProfileSectionA);
                else if (strcmp(fn, "GetPrivateProfileSectionNamesA") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginGetPrivateProfileSectionNamesA, (void**)&lp->orig.fnGetPrivateProfileSectionNamesA);
                else if (strcmp(fn, "rand") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginRand, (void**)&lp->orig.fnRand);
                else if (strcmp(fn, "srand") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginSrand, (void**)&lp->orig.fnSrand);
                else if (strcmp(fn, "rand_s") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginRandS, (void**)&lp->orig.fnRandS);
                else if (strcmp(fn, "BCryptGenRandom") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginBCryptGenRandom, (void**)&lp->orig.fnBCryptGenRandom);
                else if (strcmp(fn, "SystemFunction036") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginSystemFunction036, (void**)&lp->orig.fnSystemFunction036);
                else if (strcmp(fn, "GetTickCount") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginGetTickCount, (void**)&lp->orig.fnGetTickCount);
                else if (strcmp(fn, "GetTickCount64") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginGetTickCount64, (void**)&lp->orig.fnGetTickCount64);
                else if (strcmp(fn, "QueryPerformanceCounter") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginQueryPerformanceCounter, (void**)&lp->orig.fnQueryPerformanceCounter);
                else if (strcmp(fn, "time") == 0 || strcmp(fn, "_time64") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginTime64, (void**)&lp->orig.fnTime64);
                else if (strcmp(fn, "_time32") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginTime32, (void**)&lp->orig.fnTime32);
                else if (strcmp(fn, "GetSystemTimeAsFileTime") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginGetSystemTimeAsFileTime, (void**)&lp->orig.fnGetSystemTimeAsFileTime);
                else if (strcmp(fn, "GetSystemTimePreciseAsFileTime") == 0)
                    SwapPluginIatSlot(slot, (void*)&h_PluginGetSystemTimePreciseAsFileTime, (void**)&lp->orig.fnGetSystemTimePreciseAsFileTime);
            }
        }
    }

    HookStaticMtRandIfPresent(lp);
}

#define MAX_PLUGIN_CONFLICTS 16
struct BlockedPluginConflict
{
    int  kind;
    int  wasEnabled;
    char file[MAX_PATH];
    char fullPath[MAX_PATH];
};
static BlockedPluginConflict g_blockedConflicts[MAX_PLUGIN_CONFLICTS];
static int                   g_blockedConflictCount = 0;
static bool                  g_republicMpActive = false;

static int ClassifyConflictingPluginFile(const char* file)
{
    if (!file || !file[0]) return 0;
    const char* dot = strrchr(file, '.');
    if (!dot || _stricmp(dot, ".dll") != 0) return 0;

    size_t stemLen = (size_t)(dot - file);
    if (stemLen == 0) return 0;

    if (stemLen < 128)
    {
        char stem[128] = {};
        memcpy(stem, file, stemLen);
        stem[stemLen] = '\0';

        static const char* const kForeignStems[] = {
            "multiplayer", "wrsr_mp", "wrsrmp", "wrsr_multiplayer", "soviet_mp", "sovietmp"
        };
        for (int i = 0; i < (int)(sizeof(kForeignStems) / sizeof(kForeignStems[0])); i++)
        {
            if (_stricmp(stem, kForeignStems[i]) == 0)
                return TSM_CONFLICT_FOREIGN_MP;
        }
    }

    if (_strnicmp(file, "RepublicMP", 10) == 0 && _stricmp(file, "RepublicMP.dll") != 0)
        return TSM_CONFLICT_DUPLICATE_RMP;

    return 0;
}

static void RecordPluginConflict(int kind, int wasEnabled, const char* file, const char* fullPath)
{
    if (!file || !file[0]) return;
    for (int i = 0; i < g_blockedConflictCount; i++)
    {
        if (_stricmp(g_blockedConflicts[i].file, file) == 0)
        {
            if (kind == TSM_CONFLICT_CRITICAL_LOADED)
                g_blockedConflicts[i].kind = kind;
            return;
        }
    }
    if (g_blockedConflictCount >= MAX_PLUGIN_CONFLICTS) return;
    BlockedPluginConflict* c = &g_blockedConflicts[g_blockedConflictCount++];
    memset(c, 0, sizeof(*c));
    c->kind = kind;
    c->wasEnabled = wasEnabled;
    strncpy_s(c->file, sizeof(c->file), file, _TRUNCATE);
    if (fullPath && fullPath[0])
        strncpy_s(c->fullPath, sizeof(c->fullPath), fullPath, _TRUNCATE);
}

static bool IsBlockedConflictFile(const char* file)
{
    if (!file || !file[0]) return false;
    for (int i = 0; i < g_blockedConflictCount; i++)
    {
        if (_stricmp(g_blockedConflicts[i].file, file) == 0)
            return true;
    }
    return false;
}

static bool AlreadyLoadedPluginName(const char* name, int excludeSlot)
{
    if (!name || !name[0]) return false;
    for (int i = 0; i < g_pluginCount; i++)
    {
        if (i == excludeSlot) continue;
        if (g_plugin[i].name && _stricmp(g_plugin[i].name, name) == 0)
            return true;
    }
    return false;
}

static int ClassifyConflictingInitName(const char* name, int excludeSlot)
{
    if (!name || !name[0]) return 0;
    if (g_republicMpActive &&
        (_stricmp(name, "multiplayer") == 0 || _stricmp(name, "coop") == 0))
        return TSM_CONFLICT_FOREIGN_MP;
    if (_stricmp(name, "republicmp") == 0 && AlreadyLoadedPluginName("republicmp", excludeSlot))
        return TSM_CONFLICT_DUPLICATE_NAME;
    return 0;
}

static int pc_Count(void)
{
    return g_blockedConflictCount;
}

static int pc_GetInfo(int index, int* kindOut, int* wasEnabledOut,
                      char* fileOut, int fileMax, char* fullPathOut, int pathMax)
{
    if (index < 0 || index >= g_blockedConflictCount) return 0;
    const BlockedPluginConflict* c = &g_blockedConflicts[index];
    if (kindOut) *kindOut = c->kind;
    if (wasEnabledOut) *wasEnabledOut = c->wasEnabled;
    if (fileOut && fileMax > 0) strncpy_s(fileOut, (size_t)fileMax, c->file, _TRUNCATE);
    if (fullPathOut && pathMax > 0) strncpy_s(fullPathOut, (size_t)pathMax, c->fullPath, _TRUNCATE);
    return 1;
}

static const TsmConflictApi kConflictApi = {
    pc_Count,
    pc_GetInfo
};

// --- the host table -------------------------------------------------------
//
// Thin adapters rather than the internals directly: the internals use C++
// types and their signatures are free to change, while everything here is
// frozen by TSM_API_VERSION.

static void**  api_FindIatSlot(void* mod, const char* dll, const char* fn)
{
    return FindIatSlot((HMODULE)mod, dll, fn);
}

static int api_PatchIat(void* mod, const char* dll, const char* fn,
                        void* detour, void** original, const char* label)
{
    void** slot = FindIatSlot((HMODULE)mod, dll, fn);
    if (!PatchIat((HMODULE)mod, dll, fn, detour, original, label)) return 0;
    if (g_currentPlugin && strcmp(g_currentPlugin, "?") != 0 && slot && g_pluginIatHookCount < MAX_PLUGIN_HOOKS)
    {
        PluginIatHook* h = &g_pluginIatHooks[g_pluginIatHookCount++];
        strncpy_s(h->ownerFile, sizeof(h->ownerFile), g_currentPlugin, _TRUNCATE);
        h->slot   = slot;
        h->detour = detour;
        h->orig   = *original;
        h->active = true;
    }
    return 1;
}

static int api_InstallInlineHook(void* target, void* detour, void** tramp,
                                 const unsigned char* expect, size_t stolen,
                                 const char* label)
{
    const char* owner = (g_currentPlugin && strcmp(g_currentPlugin, "?") != 0)
        ? g_currentPlugin
        : "RepublicMP.dll";
    return InstallChainedInlineHook(owner, target, detour, tramp, expect, stolen, label) ? 1 : 0;
}

static unsigned char* api_AllocNear(unsigned char* anchor, size_t size)
{
    return AllocNear(anchor, size);
}

static int api_ReadablePtr(const void* p, size_t n)
{
    return ReadablePtr(p, n) ? 1 : 0;
}

static long api_FaultFilter(const char* what, void* ep)
{
    return FaultFilter(what, (PEXCEPTION_POINTERS)ep);
}

static void api_IniPath(const char* iniName, char* out, size_t n)
{
    if (!out || n == 0) return;
    out[0] = '\0';

    const char* rel = iniName ? iniName : "tesmioloader.ini";
    if (rel[0] == '.' && (rel[1] == '\\' || rel[1] == '/')) rel += 2;

    if (_strnicmp(rel, "plugins\\", 8) == 0 || _strnicmp(rel, "plugins/", 8) == 0)
    {
        const char* leaf = rel + 8;
        if (g_sessionIniDir[0] && leaf[0])
        {
            char sessCand[MAX_PATH];
            _snprintf_s(sessCand, sizeof(sessCand), _TRUNCATE, "%s\\%s", g_sessionIniDir, leaf);
            if (IsRegularFileA(sessCand))
            {
                strncpy_s(out, n, sessCand, _TRUNCATE);
                return;
            }
        }

        char stem[64];
        ExtractFileStem(leaf, stem, sizeof(stem));
        if (stem[0])
        {
            const KnownPluginEntry* kp = FindKnownPluginById(stem);
            const LoadedPlugin*     lp = kp ? NULL : FindLoadedPluginById(stem);
            const char* prefDir = (kp && kp->dirPath[0]) ? kp->dirPath : ((lp && lp->dirPath[0]) ? lp->dirPath : NULL);
            ResolvePluginDefaultIniOnDiskA(stem, prefDir, out, n);
            if (out[0]) return;
        }
    }

    _snprintf_s(out, n, _TRUNCATE, "%s\\%s", g_baseDir, rel);
    if (!IsRegularFileA(out) && g_gameDir[0])
    {
        char gameCand[MAX_PATH];
        _snprintf_s(gameCand, sizeof(gameCand), _TRUNCATE, "%s\\%s", g_gameDir, rel);
        if (IsRegularFileA(gameCand))
            strncpy_s(out, n, gameCand, _TRUNCATE);
    }
}

static int api_ConfigInt(const char* iniName, const char* section,
                         const char* key, int fallback)
{
    char ini[MAX_PATH];
    api_IniPath(iniName, ini, sizeof(ini));
    return GetPrivateProfileIntA(section, key, fallback, ini);
}

static int api_ConfigString(const char* iniName, const char* section,
                            const char* key, char* out, int outSize,
                            const char* fallback)
{
    char ini[MAX_PATH];
    api_IniPath(iniName, ini, sizeof(ini));
    DWORD n = GetPrivateProfileStringA(section, key, fallback ? fallback : "",
                                       out, (DWORD)outSize, ini);
    Trim(out);
    return (int)n;
}

// --- the service noticeboard ----------------------------------------------
//
// The host never looks inside an interface and has no opinion on what any of
// them mean. A name, a version and a pointer - that is the whole mechanism, and
// it is what lets `depletion` use `deposits` without either knowing the other
// exists at build time.
//
// Publishing is done from Init and looking up from Start, so by the time anyone
// asks, everyone has published.

#define MAX_SERVICES 64

struct Service
{
    char        name[64];
    unsigned    version;
    const void* iface;
    const char* provider;
};
static Service g_service[MAX_SERVICES];
static int     g_serviceCount;
// g_currentPlugin declared above

static int api_Provide(const char* name, unsigned version, const void* iface)
{
    if (!name || !iface) return 0;
    if (g_serviceCount >= MAX_SERVICES)
    {
        Logf("plugin   service \"%s\" refused - only %d fit", name, MAX_SERVICES);
        return 0;
    }
    for (int i = 0; i < g_serviceCount; i++)
        if (_stricmp(g_service[i].name, name) == 0 && g_service[i].version == version)
        {
            Logf("plugin   service \"%s\" v%u already provided by %s",
                 name, version, g_service[i].provider);
            return 0;
        }

    Service* s = &g_service[g_serviceCount++];
    strncpy_s(s->name, sizeof(s->name), name, _TRUNCATE);
    s->version  = version;
    s->iface    = iface;
    s->provider = g_currentPlugin;
    Logf("plugin   service \"%s\" v%u from %s", name, version, s->provider);
    return 1;
}

static const void* api_Consume(const char* name, unsigned version)
{
    if (!name) return NULL;
    for (int i = 0; i < g_serviceCount; i++)
        if (_stricmp(g_service[i].name, name) == 0 && g_service[i].version == version)
            return g_service[i].iface;
    return NULL;
}

static TsmHost g_host;

static void BuildHostTable()
{
    memset(&g_host, 0, sizeof(g_host));
    g_host.apiVersion   = TSM_API_VERSION;
    g_host.structSize   = (unsigned)sizeof(TsmHost);

    g_host.exeModule    = (void*)g_exe;
    g_host.exeBase      = g_exeBase;
    g_host.exeSize      = g_exeSize;
    g_host.engineModule = (void*)GetModuleHandleA(DLL_ENGINE);
    g_host.baseDir      = g_baseDir;
    g_host.pluginDir    = g_pluginDir;
    g_host.vfsRoot      = g_vfsRoot;

    g_host.log               = Logf;
    g_host.findIatSlot       = api_FindIatSlot;
    g_host.patchIat          = api_PatchIat;
    g_host.installInlineHook = api_InstallInlineHook;
    g_host.allocNear         = api_AllocNear;
    g_host.readablePtr       = api_ReadablePtr;
    g_host.faultFilter       = api_FaultFilter;
    g_host.configInt         = api_ConfigInt;
    g_host.configString      = api_ConfigString;
    g_host.provide           = api_Provide;
    g_host.consume           = api_Consume;
}

// --- loading --------------------------------------------------------------

// One key per DLL in the `[plugins]` section of tesmioloader.ini, keyed by the
// file name without its extension, and absent means on. That is what the
// launcher's checkboxes write, and the reason the choice is a config key rather
// than a renamed file: a plugin the user turned off is still on disk, still
// listed by the launcher, and still one keystroke from coming back.
static bool ResolvePluginLocalEnabled(const char* stem, bool hasOwnedMarker)
{
    if (!stem || !stem[0]) return false;
    int def = (_stricmp(stem, "RepublicMP") == 0 || hasOwnedMarker) ? 1 : 0;
    return GetPrivateProfileIntA("plugins", stem, def, g_iniPath) != 0;
}

// The loaded list, keyed the same way ResolvePluginLocalEnabled is - the file name
// without its extension. A DLL deleted from disk and one switched off in the
// launcher look identical from here, which is exactly right for the save
// manifest: either way the content is not in the game.
static bool PluginLoaded(const char* key)
{
    for (int i = 0; i < g_knownPluginCount; i++)
    {
        if (_stricmp(g_knownPlugins[i].id, key) == 0)
            return g_knownPlugins[i].effectiveEnabled;
    }
    for (int i = 0; i < g_pluginCount; i++)
    {
        if (_stricmp(g_plugin[i].canonicalId, key) == 0)
            return true;
    }
    return false;
}

static void RemoveKnownPluginById(const char* id)
{
    if (!id || !id[0]) return;
    for (int k = 0; k < g_knownPluginCount; ++k)
    {
        if (_stricmp(g_knownPlugins[k].id, id) == 0)
        {
            for (int m = k; m + 1 < g_knownPluginCount; ++m)
                g_knownPlugins[m] = g_knownPlugins[m + 1];
            memset(&g_knownPlugins[g_knownPluginCount - 1], 0, sizeof(KnownPluginEntry));
            --g_knownPluginCount;
            return;
        }
    }
}

static void LoadOnePluginFromDir(const char* dirPath, const char* file,
                                 bool isExternal, bool hasOwnedMarker)
{
    if (!file || !file[0]) return;
    if (FindLoadedPluginByFile(file) != NULL) return;

    if (g_pluginCount >= MAX_PLUGINS)
    {
        Logf("plugin   \"%s\" skipped - only %d fit", file, MAX_PLUGINS);
        return;
    }

    const char* effDir = (dirPath && dirPath[0]) ? dirPath : g_pluginDir;
    char canonDir[MAX_PATH] = {0};
    if (!CanonicalizeDirPathA(effDir, canonDir, sizeof(canonDir)))
        strncpy_s(canonDir, sizeof(canonDir), effDir, _TRUNCATE);

    char path[MAX_PATH];
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", canonDir, file);

    // The full path, and LOAD_WITH_ALTERED_SEARCH_PATH so a plugin's own
    // dependencies resolve next to it rather than out of the game folder.
    HMODULE mod = LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!mod)
    {
        Logf("plugin   \"%s\" failed to load from %s (%lu)", file, path, GetLastError());
        return;
    }

    if (g_republicMpActive && _stricmp(file, "RepublicMP.dll") != 0 &&
        GetProcAddress(mod, "DiagLog_IsInSafeSeh") != nullptr)
    {
        RecordPluginConflict(TSM_CONFLICT_DUPLICATE_RMP, 1, file, path);
        Logf("plugin   CONFLICT blocked renamed \"%s\" (name=republicmp, action=unloaded) at %s",
             file, path);
        FreeLibrary(mod);
        return;
    }

    TsmPluginApiVersionFn ver =
        (TsmPluginApiVersionFn)GetProcAddress(mod, TSM_EXPORT_APIVERSION);
    TsmPluginInitFn init =
        (TsmPluginInitFn)GetProcAddress(mod, TSM_EXPORT_INIT);

    if (!ver || !init)
    {
        Logf("plugin   \"%s\" is not a tesmioloader plugin - no %s/%s export",
             file, TSM_EXPORT_APIVERSION, TSM_EXPORT_INIT);
        FreeLibrary(mod);
        return;
    }

    unsigned got = 0;
    __try { got = ver(); }
    __except (FaultFilter("plugin api version", GetExceptionInformation())) { got = 0; }

    if (got < TSM_API_VERSION_MIN || got > TSM_API_VERSION)
    {
        Logf("plugin   \"%s\" reports API %u, this loader takes %u..%u - not initialised",
             file, got, TSM_API_VERSION_MIN, TSM_API_VERSION);
        FreeLibrary(mod);
        return;
    }
    if (got != TSM_API_VERSION)
        Logf("plugin   \"%s\" built against API %u, running on %u",
             file, got, TSM_API_VERSION);

    // Reserved before Init runs, so anything the plugin publishes is credited
    // to it in the log, and its SHA-256 / IAT sandbox / raw-patch tracker /
    // per-plugin TsmHost (.pluginDir = actual dir) are already live if
    // TsmPluginInit installs hooks or opens "%s\\<name>.ini" via host->pluginDir.
    KnownPluginEntry* kp = EnsureKnownPluginRecordEx(canonDir, file, isExternal, hasOwnedMarker, true, true);

    LoadedPlugin* p = &g_plugin[g_pluginCount];
    memset(p, 0, sizeof(*p));
    p->module     = mod;
    p->moduleBase = (BYTE*)mod;
    p->moduleSize = GetLoadedModuleImageSize(mod);
    p->apiVersion = got;
    strncpy_s(p->file, sizeof(p->file), file, _TRUNCATE);
    ExtractFileStem(file, p->canonicalId, sizeof(p->canonicalId));
    strncpy_s(p->dirPath, sizeof(p->dirPath), canonDir, _TRUNCATE);
    strncpy_s(p->dllPath, sizeof(p->dllPath), path, _TRUNCATE);
    p->hostView           = g_host;
    p->hostView.pluginDir = p->dirPath;
    p->sandboxIdHash      = ComputeFnv1aLower64(p->canonicalId);
    if (kp)
    {
        memcpy(p->dllSha256, kp->dllSha256, 32u);
        p->hasValidSig = kp->hasValidSig;
    }
    else
    {
        TsmCrypto_Sha256FileA(path, p->dllSha256);
        p->hasValidSig = VerifyPluginSidecarSig(path);
    }
    p->riskFlags = ScanModuleImportRisks(mod);
    p->name      = p->file;
    p->version   = "";

    // Temporarily expose in g_plugin[0..g_pluginCount] so _ReturnAddress() lookups
    // inside IAT hooks resolve this module even while TsmPluginInit is executing.
    const int slotIdx = g_pluginCount;
    g_pluginCount++;

    InstallUserPluginInternalIatHooks(p);

    if (kp)
    {
        kp->apiVersion = p->apiVersion;
        kp->riskFlags |= p->riskFlags;
        kp->moduleBase = p->moduleBase;
        kp->moduleSize = p->moduleSize;
    }

    g_currentPlugin = p->file;

    TsmPluginInfo info;
    memset(&info, 0, sizeof(info));
    const int inlineBefore = CountPluginInlineHooks(p->file);
    const int iatBefore    = g_pluginIatHookCount;
    const int svcBefore    = g_serviceCount;
    int rc = 1;
    __try { rc = init(&p->hostView, &info); }
    __except (FaultFilter("plugin init", GetExceptionInformation())) { rc = 1; }
    g_currentPlugin = "?";

    FinalizePendingRawPatchesForOwner(p->file);

    if (info.name && info.name[0])
    {
        p->name = info.name;
        p->sandboxIdHash = ComputeFnv1aLower64(info.name);
    }
    if (info.version) p->version = info.version;

    if (rc != 0)
    {
        Logf("plugin   \"%s\" declined to install (%d)", file, rc);
        g_pluginCount = slotIdx;
        if (kp)
        {
            kp->moduleBase = NULL;
            kp->moduleSize = 0;
        }
        memset(p, 0, sizeof(*p));
        FreeLibrary(mod);
        return;
    }

    int initConflict = ClassifyConflictingInitName(info.name, slotIdx);
    if (initConflict != 0)
    {
        const int addedInline = CountPluginInlineHooks(p->file) - inlineBefore;
        const int addedIat    = g_pluginIatHookCount - iatBefore;
        const int addedSvc    = g_serviceCount - svcBefore;
        RecordPluginConflict(TSM_CONFLICT_CRITICAL_LOADED, 1, file, path);
        Logf("plugin   CONFLICT critical \"%s\" (name=%s, action=pinned, inline=%d, iat=%d, svc=%d) at %s",
             file, info.name ? info.name : "?", addedInline, addedIat, addedSvc, path);
        g_pluginCount = slotIdx;
        memset(p, 0, sizeof(*p));
        return;
    }

    p->start  = (TsmPluginStartFn)GetProcAddress(mod, TSM_EXPORT_START);
    p->reload = (TsmPluginReloadFn)GetProcAddress(mod, TSM_EXPORT_RELOAD);

    if (kp)
    {
        kp->apiVersion = p->apiVersion;
        kp->riskFlags |= p->riskFlags;
        kp->moduleBase = p->moduleBase;
        kp->moduleSize = p->moduleSize;
    }

    Logf("plugin   %-16s %-8s from %s%s", p->name, p->version,
         isExternal ? path : file, hasOwnedMarker ? " [owned]" : "");
}

// Second phase. Every plugin's Init across ALL plugin roots has run, so every
// service that will ever exist is on the noticeboard and consume() can see all of it.
static void StartPlugins()
{
    for (int i = 0; i < g_pluginCount; i++)
    {
        LoadedPlugin* p = &g_plugin[i];
        if (p->started) continue;
        p->started = true;
        if (!p->start) continue;

        int rc = 0;
        g_currentPlugin = p->file;
        __try { rc = p->start(); }
        __except (FaultFilter("plugin start", GetExceptionInformation())) { rc = -1; }
        g_currentPlugin = "?";
        FinalizePendingRawPatchesForOwner(p->file);

        if (rc != 0) Logf("plugin   %s started with %d - inactive", p->name, rc);
    }
}

static void SetPluginHooksActive(const char* file, bool wantActive)
{
    if (!file || !file[0]) return;
    if (IsBlockedConflictFile(file) ||
        (g_republicMpActive && ClassifyConflictingPluginFile(file) != 0))
    {
        static LONG s_blockedHookRefusals = 0;
        if (InterlockedCompareExchange(&s_blockedHookRefusals, 0, 0) < 16 &&
            InterlockedIncrement(&s_blockedHookRefusals) <= 16)
        {
            Logf("plugin   CONFLICT refused SetPluginHooksActive(\"%s\", wantActive=%d)",
                 file, wantActive ? 1 : 0);
        }
        return;
    }

    FinalizePendingRawPatchesForOwner(NULL);

    KnownPluginEntry* kp = FindKnownPluginByFile(file);
    const char* canonicalFile = kp ? kp->file : file;

    LoadedPlugin* lp = FindLoadedPluginByFile(canonicalFile);
    if (!lp && wantActive)
    {
        const char* loadDir = (kp && kp->dirPath[0]) ? kp->dirPath : g_pluginDir;
        if (loadDir && loadDir[0])
        {
            char candPath[MAX_PATH];
            _snprintf_s(candPath, sizeof(candPath), _TRUNCATE, "%s\\%s", loadDir, canonicalFile);
            if (IsRegularFileA(candPath))
            {
                int before = g_pluginCount;
                LoadOnePluginFromDir(loadDir, canonicalFile,
                                     kp ? kp->isExternal : false,
                                     kp ? kp->hasOwnedMarker : false);
                if (g_pluginCount > before)
                {
                    lp = FindLoadedPluginByFile(canonicalFile);
                    if (lp && !lp->started)
                    {
                        lp->started = true;
                        if (lp->start)
                        {
                            int rc = 0;
                            g_currentPlugin = lp->file;
                            __try { rc = lp->start(); }
                            __except (FaultFilter("plugin dynamic start", GetExceptionInformation())) { rc = -1; }
                            g_currentPlugin = "?";
                            FinalizePendingRawPatchesForOwner(lp->file);
                            if (rc != 0) Logf("plugin   %s dynamic start returned %d", lp->name, rc);
                        }
                    }
                }
            }
        }
    }

    EnsureLoaderLock();
    EnterCriticalSection(&g_lock);

    bool touchedSites[MAX_HOOK_SITES] = {false};
    for (int s = 0; s < g_hookSiteCount; ++s)
    {
        HookChainSite* site = &g_hookSites[s];
        for (int n = 0; n < site->nodeCount; ++n)
        {
            if (_stricmp(site->nodes[n].ownerFile, canonicalFile) == 0 && site->nodes[n].active != wantActive)
            {
                site->nodes[n].active = wantActive;
                touchedSites[s] = true;
            }
        }
    }

    int touchedPatches[MAX_RAW_PATCHES];
    int touchedPatchCount = 0;
    for (int r = 0; r < g_rawPatchCount; ++r)
    {
        PluginRawPatch* rp = &g_rawPatches[r];
        if (_stricmp(rp->ownerFile, canonicalFile) == 0 && rp->active != wantActive)
        {
            rp->active = wantActive;
            touchedPatches[touchedPatchCount++] = r;
        }
    }

    for (int k = 0; k < touchedPatchCount; ++k)
    {
        PluginRawPatch* rp = &g_rawPatches[touchedPatches[k]];
        RefreshCodeRangeWithHooks(rp->addr, rp->len);
    }

    for (int s = 0; s < g_hookSiteCount; ++s)
    {
        if (touchedSites[s])
            RelinkHookChainSite(&g_hookSites[s]);
    }

    if (wantActive)
    {
        for (int i = 0; i < g_pluginIatHookCount; ++i)
        {
            PluginIatHook* h = &g_pluginIatHooks[i];
            if (_stricmp(h->ownerFile, canonicalFile) != 0 || h->active) continue;
            DWORD prot = 0;
            if (VirtualProtect(h->slot, sizeof(void*), PAGE_READWRITE, &prot))
            {
                *h->slot = h->detour;
                VirtualProtect(h->slot, sizeof(void*), prot, &prot);
                h->active = true;
            }
        }
    }
    else
    {
        for (int i = g_pluginIatHookCount - 1; i >= 0; --i)
        {
            PluginIatHook* h = &g_pluginIatHooks[i];
            if (_stricmp(h->ownerFile, canonicalFile) != 0 || !h->active) continue;
            DWORD prot = 0;
            if (VirtualProtect(h->slot, sizeof(void*), PAGE_READWRITE, &prot))
            {
                if (*h->slot == h->detour)
                    *h->slot = h->orig;
                VirtualProtect(h->slot, sizeof(void*), prot, &prot);
                h->active = false;
            }
        }
    }

    LeaveCriticalSection(&g_lock);

    if (lp && lp->reload)
    {
        g_currentPlugin = lp->file;
        __try { lp->reload(wantActive ? 1 : 0); }
        __except (FaultFilter("plugin reload", GetExceptionInformation())) {}
        g_currentPlugin = "?";
        FinalizePendingRawPatchesForOwner(lp->file);
    }
}

static void ResolveEffectivePluginIniPathA(const KnownPluginEntry* e, char* outIni, size_t outCap)
{
    if (!outIni || outCap == 0) return;
    outIni[0] = '\0';
    if (!e || !e->id[0]) return;

    if (g_sessionIniDir[0] != '\0')
    {
        char sessIni[MAX_PATH] = {0};
        _snprintf_s(sessIni, sizeof(sessIni), _TRUNCATE, "%s\\%s.ini", g_sessionIniDir, e->id);
        if (IsRegularFileA(sessIni))
        {
            strncpy_s(outIni, outCap, sessIni, _TRUNCATE);
            return;
        }
    }
    ResolvePluginDefaultIniOnDiskA(e->id, e->dirPath, outIni, outCap);
}

static int pm_Count(void)
{
    return g_knownPluginCount;
}

static int pm_GetInfo(int index, char* idOut, int idMax, char* iniPathOut, int iniMax,
                      int* localEnabledOut, int* effectiveEnabledOut)
{
    if (index < 0 || index >= g_knownPluginCount) return 0;
    const KnownPluginEntry* e = &g_knownPlugins[index];
    if (idOut && idMax > 0) strncpy_s(idOut, (size_t)idMax, e->id, _TRUNCATE);
    if (iniPathOut && iniMax > 0)
        ResolveEffectivePluginIniPathA(e, iniPathOut, (size_t)iniMax);
    if (localEnabledOut) *localEnabledOut = e->localEnabled ? 1 : 0;
    if (effectiveEnabledOut) *effectiveEnabledOut = e->effectiveEnabled ? 1 : 0;
    return 1;
}

static int pm_SetLocalEnabled(const char* id, int enabled)
{
    if (!id || !*id) return 0;
    for (int i = 0; i < g_knownPluginCount; i++)
    {
        KnownPluginEntry* e = &g_knownPlugins[i];
        if (_stricmp(e->id, id) != 0) continue;
        e->localEnabled = (enabled != 0);
        WritePrivateProfileStringA("plugins", e->id, e->localEnabled ? "1" : "0", g_iniPath);
        if (!g_sessionIniDir[0])
        {
            e->effectiveEnabled = e->localEnabled;
            SetPluginHooksActive(e->file, e->effectiveEnabled);
        }
        Logf("plugin   %s local enabled -> %d", e->id, e->localEnabled ? 1 : 0);
        return 1;
    }
    return 0;
}

static bool CsvContainsToken(const char* csv, const char* token)
{
    if (!csv || !*csv || !token || !*token) return false;
    size_t tlen = strlen(token);
    const char* p = csv;
    while (*p)
    {
        while (*p == ',' || *p == ' ' || *p == '\t') p++;
        const char* start = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t') p++;
        size_t len = (size_t)(p - start);
        if (len == tlen && _strnicmp(start, token, len) == 0) return true;
    }
    return false;
}

static int pm_SetSessionOverride(const char* sessionIniDir, const char* enabledCsv)
{
    strncpy_s(g_sessionIniDir, sizeof(g_sessionIniDir), sessionIniDir ? sessionIniDir : "", _TRUNCATE);
    for (int i = 0; i < g_knownPluginCount; i++)
    {
        KnownPluginEntry* e = &g_knownPlugins[i];
        bool want = CsvContainsToken(enabledCsv, e->id);
        e->effectiveEnabled = want;
        SetPluginHooksActive(e->file, want);
    }
    Logf("plugin   session override active (dir=\"%s\", enabled=\"%s\")",
         g_sessionIniDir, enabledCsv ? enabledCsv : "");
    return 1;
}

static void pm_ClearSessionOverride(void)
{
    if (!g_sessionIniDir[0]) return;
    g_sessionIniDir[0] = 0;
    for (int i = 0; i < g_knownPluginCount; i++)
    {
        KnownPluginEntry* e = &g_knownPlugins[i];
        e->effectiveEnabled = e->localEnabled;
        SetPluginHooksActive(e->file, e->localEnabled);
    }
    Logf("plugin   session override cleared, local singleplayer plugin states restored");
}

static const TsmPluginManagerApi kPluginMgrApi = {
    pm_Count,
    pm_GetInfo,
    pm_SetLocalEnabled,
    pm_SetSessionOverride,
    pm_ClearSessionOverride
};

static void DiscoverNewPluginsOnDisk()
{
    PluginSearchRoot roots[MAX_PLUGIN_ROOTS];
    int rootCount = BuildPluginSearchRoots(roots);
    for (int r = 0; r < rootCount; ++r)
    {
        char pattern[MAX_PATH];
        _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\*.dll", roots[r].path);
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pattern, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do
        {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (_stricmp(fd.cFileName, "RepublicMP.dll") == 0) continue;
            if (IsBlockedConflictFile(fd.cFileName)) continue;
            if (g_republicMpActive && ClassifyConflictingPluginFile(fd.cFileName) != 0) continue;

            char stem[64];
            ExtractFileStem(fd.cFileName, stem, sizeof(stem));
            if (!stem[0] || FindKnownPluginById(stem) != NULL) continue;

            bool hasMarker = DetectPluginOwnedMarker(roots[r].path, stem);
            bool en        = ResolvePluginLocalEnabled(stem, hasMarker);
            EnsureKnownPluginRecordEx(roots[r].path, fd.cFileName, roots[r].isExternal, hasMarker, en, false);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
}

static int pm2_Count(void)
{
    return g_knownPluginCount;
}

static int pm2_GetExtInfo(int index, TsmPluginExtInfo* out)
{
    if (index < 0 || index >= g_knownPluginCount || !out) return 0;
    if (out->structSize != 0 && out->structSize < sizeof(TsmPluginExtInfo)) return 0;

    const KnownPluginEntry* e = &g_knownPlugins[index];
    memset(out, 0, sizeof(*out));
    out->structSize       = (unsigned)sizeof(TsmPluginExtInfo);
    strncpy_s(out->id, sizeof(out->id), e->id, _TRUNCATE);
    strncpy_s(out->file, sizeof(out->file), e->file, _TRUNCATE);
    ResolveEffectivePluginIniPathA(e, out->iniPath, sizeof(out->iniPath));
    memcpy(out->dllSha256, e->dllSha256, 32u);
    out->apiVersion       = e->apiVersion;
    out->localEnabled     = e->localEnabled ? 1 : 0;
    out->effectiveEnabled = e->effectiveEnabled ? 1 : 0;
    out->hasValidSig      = e->hasValidSig;
    out->inlineHookCount  = CountPluginInlineHooks(e->file);
    out->rawPatchCount    = CountPluginRawPatches(e->file);
    out->riskFlags        = e->riskFlags | ((out->rawPatchCount > 0) ? TSM_PLUGIN_RISK_RAW_TEXT_PATCH : 0u);
    out->moduleBase       = e->moduleBase;
    out->moduleSize       = e->moduleSize;
    return 1;
}

static int pm2_SetSessionOverrideV2(const char* sessionIniDir, const char* enabledCsv)
{
    FinalizePendingRawPatchesForOwner(NULL);
    DiscoverNewPluginsOnDisk();
    strncpy_s(g_sessionIniDir, sizeof(g_sessionIniDir), sessionIniDir ? sessionIniDir : "", _TRUNCATE);
    for (int i = 0; i < g_knownPluginCount; ++i)
    {
        KnownPluginEntry* e = &g_knownPlugins[i];
        bool want = CsvContainsToken(enabledCsv, e->id);
        e->effectiveEnabled = want;
        SetPluginHooksActive(e->file, want);
    }
    Logf("plugin   session override v2 active (dir=\"%s\", enabled=\"%s\")",
         g_sessionIniDir, enabledCsv ? enabledCsv : "");
    return 1;
}

static void pm2_ClearSessionOverrideV2(void)
{
    FinalizePendingRawPatchesForOwner(NULL);
    g_sessionIniDir[0] = '\0';
    for (int i = 0; i < g_knownPluginCount; ++i)
    {
        KnownPluginEntry* e = &g_knownPlugins[i];
        e->effectiveEnabled = e->localEnabled;
        SetPluginHooksActive(e->file, e->localEnabled);
    }
    Logf("plugin   session override v2 cleared, local singleplayer plugin states restored");
}

static int pm2_ReloadActiveSessionPlugins(void)
{
    FinalizePendingRawPatchesForOwner(NULL);
    int reloaded = 0;
    for (int i = 0; i < g_knownPluginCount; ++i)
    {
        KnownPluginEntry* e = &g_knownPlugins[i];
        if (!e->effectiveEnabled) continue;
        SetPluginHooksActive(e->file, true);
        ++reloaded;
    }
    return reloaded;
}

static int pm2_QuarantineNonCoopPlugins(const char* coopRegisteredCsv)
{
    FinalizePendingRawPatchesForOwner(NULL);
    int quarantined = 0;
    for (int i = 0; i < g_knownPluginCount; ++i)
    {
        KnownPluginEntry* e = &g_knownPlugins[i];
        if (!e->effectiveEnabled) continue;
        LoadedPlugin* lp = FindLoadedPluginByFile(e->file);
        bool isCoopSdk = CsvContainsToken(coopRegisteredCsv, e->id) ||
                         (lp && lp->name && CsvContainsToken(coopRegisteredCsv, lp->name));
        if (!isCoopSdk)
        {
            e->effectiveEnabled = false;
            SetPluginHooksActive(e->file, false);
            ++quarantined;
            Logf("plugin   quarantined non-coop plugin \"%s\"", e->file);
        }
    }
    return quarantined;
}

static const TsmPluginManagerApiV2 kPluginMgrApiV2 = {
    pm2_Count,
    pm2_GetExtInfo,
    pm2_SetSessionOverrideV2,
    pm2_ClearSessionOverrideV2,
    pm2_ReloadActiveSessionPlugins,
    pm2_QuarantineNonCoopPlugins
};

static void RegisterCoreLoaderServices()
{
    g_currentPlugin = "tesmioloader";
    api_Provide(TSM_SERVICE_ORIGINAL_CODE, TSM_ORIGINAL_CODE_VERSION, &kOriginalCodeApi);
    api_Provide(TSM_SERVICE_PLUGINS, TSM_PLUGINS_VERSION, &kPluginMgrApi);
    api_Provide(TSM_SERVICE_PLUGINS_V2, TSM_PLUGINS_V2_VERSION, &kPluginMgrApiV2);
    api_Provide(TSM_SERVICE_CONFLICTS, TSM_CONFLICTS_VERSION, &kConflictApi);
    api_Provide(TSM_SERVICE_DET_SANDBOX, TSM_DET_SANDBOX_VERSION, &kDetSandboxApi);
    g_currentPlugin = "?";
}

static void ProbeAndLoadPrimaryRepublicMp()
{
    if (!g_pluginDir[0] || FindLoadedPluginById("RepublicMP") != NULL) return;

    char rmpPath[MAX_PATH];
    _snprintf_s(rmpPath, sizeof(rmpPath), _TRUNCATE, "%s\\RepublicMP.dll", g_pluginDir);
    bool rmpExists  = IsRegularFileA(rmpPath);
    bool rmpEnabled = rmpExists && ResolvePluginLocalEnabled("RepublicMP", false);
    if (rmpEnabled)
    {
        g_republicMpActive = true;
        LoadOnePluginFromDir(g_pluginDir, "RepublicMP.dll", false, false);
        if (!FindLoadedPluginById("RepublicMP"))
            g_republicMpActive = false;
    }
    else if (rmpExists)
    {
        Logf("plugin   %-16s off in tesmioloader.ini [plugins]", "RepublicMP.dll");
    }
}

static void ScanOnePluginRoot(const PluginSearchRoot* root)
{
    if (!root || !root->path[0]) return;

    char pattern[MAX_PATH];
    _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\*.dll", root->path);

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
    {
        if (!root->isExternal)
            Logf("plugin   no plugins in %s", root->path);
        return;
    }

    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (_stricmp(fd.cFileName, "RepublicMP.dll") == 0)
        {
            if (root->isExternal && g_republicMpActive)
            {
                char fullDup[MAX_PATH];
                _snprintf_s(fullDup, sizeof(fullDup), _TRUNCATE, "%s\\%s", root->path, fd.cFileName);
                Logf("plugin   dedup skipped external RepublicMP.dll at %s", fullDup);
            }
            continue;
        }

        char stem[64];
        ExtractFileStem(fd.cFileName, stem, sizeof(stem));
        if (!stem[0]) continue;

        const KnownPluginEntry* existingKp = FindKnownPluginById(stem);
        if (existingKp || FindLoadedPluginById(stem))
        {
            Logf("plugin   dedup skipped \"%s\" in %s (already registered from %s)",
                 fd.cFileName, root->path, existingKp ? existingKp->dirPath : g_pluginDir);
            continue;
        }

        bool hasMarker = DetectPluginOwnedMarker(root->path, stem);
        bool en        = ResolvePluginLocalEnabled(stem, hasMarker);
        if (g_republicMpActive)
        {
            int ckind = ClassifyConflictingPluginFile(fd.cFileName);
            if (ckind != 0)
            {
                char fullPath[MAX_PATH];
                _snprintf_s(fullPath, sizeof(fullPath), _TRUNCATE, "%s\\%s", root->path, fd.cFileName);
                const char* reason = (ckind == TSM_CONFLICT_DUPLICATE_RMP)
                    ? "duplicate RepublicMP DLL"
                    : "conflicting multiplayer plugin";
                RecordPluginConflict(ckind, en ? 1 : 0, fd.cFileName, fullPath);
                Logf("plugin   CONFLICT blocked \"%s\" (%s, ini_enabled=%d) at %s",
                     fd.cFileName, reason, en ? 1 : 0, fullPath);
                continue;
            }
        }

        bool effEn = (g_sessionIniDir[0] == '\0') && en;
        EnsureKnownPluginRecordEx(root->path, fd.cFileName, root->isExternal, hasMarker, en, effEn);

        if (en && !g_sessionIniDir[0])
        {
            LoadOnePluginFromDir(root->path, fd.cFileName, root->isExternal, hasMarker);
            if (IsBlockedConflictFile(fd.cFileName))
            {
                RemoveKnownPluginById(stem);
                continue;
            }
        }
        else if (!en)
        {
            Logf("plugin   %-16s off in tesmioloader.ini [plugins]", fd.cFileName);
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

static void ScanAndLoadPluginDirectories()
{
    ProbeAndLoadPrimaryRepublicMp();

    PluginSearchRoot roots[MAX_PLUGIN_ROOTS];
    int rootCount = BuildPluginSearchRoots(roots);
    if (rootCount == 0)
    {
        Logf("plugin   no plugins folder at %s", g_pluginDir);
        return;
    }

    // Phase 1: run TsmPluginInit across ALL directories first (so e.g. FrontlineResources.dll
    // provides "frontline.resources" v2 before frontline.dll consumes it in TsmPluginStart).
    for (int i = 0; i < rootCount; ++i)
        ScanOnePluginRoot(&roots[i]);

    // Phase 2: run TsmPluginStart in load order (RepublicMP.dll first, user plugins after).
    StartPlugins();

    if (g_blockedConflictCount > 0)
        Logf("plugin   %d loaded across %d root(s) (%d conflict(s) blocked)",
             g_pluginCount, rootCount, g_blockedConflictCount);
    else
        Logf("plugin   %d loaded across %d root(s)", g_pluginCount, rootCount);
}

static void LoadPlugins()
{
    _snprintf_s(g_pluginDir, sizeof(g_pluginDir), _TRUNCATE, "%s\\plugins", g_baseDir);
    BuildHostTable();
    RegisterCoreLoaderServices();
    ScanAndLoadPluginDirectories();
}

// ---------------------------------------------------------------- save manifest
//
// A save made with modded content does not load without it: the resource
// count is part of the save format, an unknown deposit type has no sampler,
// and a missing Workshop building is an id nothing declares. The game dies
// halfway through such a load without a word about why. The formats cannot be
// made compatible, but the save can say what it expects - one small ini next
// to stats.ini, written when the game saves and checked when it reads one
// back:
//
//   ...\save\<name>\tesmioloader.save.ini
//
// The check lives here in the host rather than in any plugin for the one
// reason that matters: it has to fire exactly when the plugin is OFF.

#define SAVE_MANIFEST_NAME "tesmioloader.save.ini"

// ...\save\<name>\stats.ini -> the <name> folder. Both separator styles; the
// game opens saves through relative and absolute paths alike.
static bool SaveDirOf(const char* path, char* out, size_t n)
{
    if (!path) return false;
    size_t len = strlen(path);
    if (len < 12 || len >= n) return false;
    if (_stricmp(path + len - 9, "stats.ini") != 0) return false;
    if (path[len - 10] != '\\' && path[len - 10] != '/') return false;

    memcpy(out, path, len - 10);
    out[len - 10] = 0;

    // The folder above <name> must be "save".
    char* name = out + (len - 10);
    while (name > out && name[-1] != '\\' && name[-1] != '/') name--;
    if (name - out < 6) return false;
    char* above = name - 1;                              // separator before <name>
    return _strnicmp(above - 4, "save", 4) == 0 &&
           (above - 4 == out || above[-5] == '\\' || above[-5] == '/');
}

// <game> out of ...\save\<name>, three levels up (<name>, save, media_soviet).
// The buildings check needs it because the game loads workshop_wip itself.
static bool GameDirOf(const char* saveDir, char* out, size_t n)
{
    if (_snprintf_s(out, n, _TRUNCATE, "%s", saveDir) < 0) return false;
    for (int up = 0; up < 3; up++)
    {
        char* s1 = strrchr(out, '\\');
        char* s2 = strrchr(out, '/');
        char* s  = s1 > s2 ? s1 : s2;
        if (!s || s == out) return false;
        *s = 0;
    }
    return true;
}

// True when `key` names a key of `section` in `ini`. A sentinel fallback
// rather than an empty-string test, because an empty value is still a key.
static bool IniHasKey(const char* ini, const char* section, const char* key)
{
    char buf[256];
    GetPrivateProfileStringA(section, key, "\x1", buf, sizeof(buf), ini);
    return buf[0] != '\x1';
}

// The `out` folder of plugins\buildings.ini, or the default the plugin uses.
static void BuildingsOutDir(const char* ini, char* out, size_t n)
{
    GetPrivateProfileStringA("buildings", "out", "media_soviet\\workshop_wip",
                             out, (DWORD)n, ini);
    Trim(out);
    if (!*out) _snprintf_s(out, n, _TRUNCATE, "media_soviet\\workshop_wip");
}

static bool WorkshopFolderExists(const char* gameDir, const char* outDir, const char* id)
{
    char folder[MAX_PATH * 2];
    _snprintf_s(folder, sizeof(folder), _TRUNCATE, "%s\\%s\\%s", gameDir, outDir, id);
    DWORD attr = GetFileAttributesA(folder);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

static void WriteSaveManifest(const char* saveDir)
{
    char path[MAX_PATH * 2];
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", saveDir, SAVE_MANIFEST_NAME);

    // A fresh file, so a name removed from a config does not linger from an
    // earlier save written over the same slot.
    DeleteFileA(path);
    WritePrivateProfileStringA("tesmioloader", "version", "1", path);

    // Which plugins were on. Informative only - the check below works off the
    // content sections, not this one.
    for (int i = 0; i < g_pluginCount; i++)
    {
        char key[64];
        strncpy_s(key, sizeof(key), g_plugin[i].file, _TRUNCATE);
        if (char* dot = strrchr(key, '.')) *dot = 0;
        WritePrivateProfileStringA("plugins", key, "1", path);
    }

    char secBuf[8192];

    // Mod resources. Only real when the plugin that injects them is on: a
    // save written with it off contains none of them, and writing the names
    // anyway would cry wolf on every later load.
    if (PluginLoaded("resources"))
    {
        char ini[MAX_PATH];
        api_IniPath("plugins\\resources.ini", ini, sizeof(ini));
        DWORD r = GetPrivateProfileSectionA("list", secBuf, sizeof(secBuf), ini);
        if (r && r < sizeof(secBuf) - 2)
            for (char* p = secBuf; *p; p += strlen(p) + 1)
            {
                char* eq = strchr(p, '=');
                if (eq) *eq = 0;
                Trim(p);
                if (*p) WritePrivateProfileStringA("resources", p, "1", path);
            }
    }

    // Mod deposits, by section name - the deposit type number is what the
    // save's maps and mines key on, and the name is its human spelling.
    if (PluginLoaded("deposits"))
    {
        char ini[MAX_PATH];
        api_IniPath("plugins\\deposits.ini", ini, sizeof(ini));
        DWORD r = GetPrivateProfileSectionNamesA(secBuf, sizeof(secBuf), ini);
        if (r && r < sizeof(secBuf) - 2)
            for (char* p = secBuf; *p; p += strlen(p) + 1)
                if (_stricmp(p, "deposits") != 0)
                    WritePrivateProfileStringA("deposits", p, "1", path);
    }

    // Declared buildings whose folder the game actually loads. The plugin's
    // on/off state is deliberately not asked: the folders it wrote last time
    // load either way, so the folder on disk is the only honest test.
    {
        char ini[MAX_PATH];
        api_IniPath("plugins\\buildings.ini", ini, sizeof(ini));
        DWORD r = GetPrivateProfileSectionNamesA(secBuf, sizeof(secBuf), ini);
        if (r && r < sizeof(secBuf) - 2)
        {
            char gameDir[MAX_PATH];
            bool haveGame = GameDirOf(saveDir, gameDir, sizeof(gameDir));
            char outDir[256];
            BuildingsOutDir(ini, outDir, sizeof(outDir));

            for (char* p = secBuf; *p; p += strlen(p) + 1)
            {
                if (_stricmp(p, "buildings") == 0) continue;
                char id[32];
                GetPrivateProfileStringA(p, "id", "", id, sizeof(id), ini);
                Trim(id);
                if (!*id) continue;
                if (haveGame && !WorkshopFolderExists(gameDir, outDir, id)) continue;
                WritePrivateProfileStringA("buildings", id, "1", path);
            }
        }
    }

    Logf("save   manifest written to %s", path);
}

// One check per save per session: the game reads stats.ini when a save is
// browsed as well as when it is loaded, and the warning must not repeat.
#define MAX_MANIFEST_CHECKED 16
static char g_manifestChecked[MAX_MANIFEST_CHECKED][MAX_PATH * 2];
static int  g_manifestCheckedCount;

static bool ManifestChecked(const char* saveDir)
{
    EnterCriticalSection(&g_lock);
    bool seen = false;
    for (int i = 0; i < g_manifestCheckedCount; i++)
        if (_stricmp(g_manifestChecked[i], saveDir) == 0) { seen = true; break; }
    if (!seen && g_manifestCheckedCount < MAX_MANIFEST_CHECKED)
        strncpy_s(g_manifestChecked[g_manifestCheckedCount++],
                  sizeof(g_manifestChecked[0]), saveDir, _TRUNCATE);
    LeaveCriticalSection(&g_lock);
    return seen;
}

static void AppendMissing(char* missing, size_t n, const char* what,
                          const char* name, const char* why)
{
    size_t used = strlen(missing);
    if (used + 96 >= n) return;                  // out of room; the log has all of it
    _snprintf_s(missing + used, n - used, _TRUNCATE, "- %s \"%s\": %s\r\n", what, name, why);
}

static void CheckSaveManifest(const char* saveDir)
{
    char path[MAX_PATH * 2];
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", saveDir, SAVE_MANIFEST_NAME);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) return;   // pre-manifest save
    if (ManifestChecked(saveDir)) return;

    char missing[2048];
    missing[0] = 0;
    char* secBuf = (char*)HeapAlloc(GetProcessHeap(), 0, 8192);
    if (!secBuf) return;

    // resources: every name must still be declared, and the plugin on.
    {
        DWORD r = GetPrivateProfileSectionA("resources", secBuf, 8192, path);
        if (r)
        {
            char ini[MAX_PATH];
            api_IniPath("plugins\\resources.ini", ini, sizeof(ini));
            bool on = PluginLoaded("resources");
            for (char* p = secBuf; *p; p += strlen(p) + 1)
            {
                char* eq = strchr(p, '=');
                if (eq) *eq = 0;
                Trim(p);
                if (!*p) continue;
                if (!on)
                    AppendMissing(missing, sizeof(missing), "resource", p,
                                  "resources.dll is off");
                else if (!IniHasKey(ini, "list", p))
                    AppendMissing(missing, sizeof(missing), "resource", p,
                                  "no longer in plugins\\resources.ini");
            }
        }
    }

    // deposits: the section must still exist, and the plugin on.
    {
        DWORD r = GetPrivateProfileSectionA("deposits", secBuf, 8192, path);
        if (r)
        {
            char ini[MAX_PATH];
            api_IniPath("plugins\\deposits.ini", ini, sizeof(ini));
            bool on = PluginLoaded("deposits");
            for (char* p = secBuf; *p; p += strlen(p) + 1)
            {
                char* eq = strchr(p, '=');
                if (eq) *eq = 0;
                Trim(p);
                if (!*p) continue;
                if (!on)
                    AppendMissing(missing, sizeof(missing), "deposit", p,
                                  "deposits.dll is off");
                else if (!IniHasKey(ini, p, "token"))
                    AppendMissing(missing, sizeof(missing), "deposit", p,
                                  "no longer in plugins\\deposits.ini");
            }
        }
    }

    // buildings: the workshop folder must exist, wherever the ini points now.
    {
        DWORD r = GetPrivateProfileSectionA("buildings", secBuf, 8192, path);
        if (r)
        {
            char ini[MAX_PATH];
            api_IniPath("plugins\\buildings.ini", ini, sizeof(ini));
            char gameDir[MAX_PATH];
            bool haveGame = GameDirOf(saveDir, gameDir, sizeof(gameDir));
            char outDir[256];
            BuildingsOutDir(ini, outDir, sizeof(outDir));

            for (char* p = secBuf; *p; p += strlen(p) + 1)
            {
                char* eq = strchr(p, '=');
                if (eq) *eq = 0;
                Trim(p);
                if (!*p) continue;
                // Symmetric with the write side: a game folder that cannot be
                // worked out (a relative save path) means the folder cannot be
                // verified either - and an unverifiable folder is not a missing
                // one.
                if (haveGame && !WorkshopFolderExists(gameDir, outDir, p))
                    AppendMissing(missing, sizeof(missing), "building", p,
                                  "no folder in the workshop_wip the ini names now");
            }
        }
    }
    HeapFree(GetProcessHeap(), 0, secBuf);

    if (!missing[0]) return;

    Logf("save   %s expects content that is not enabled:", saveDir);
    for (char* p = missing; *p; )
    {
        char* e = strstr(p, "\r\n");
        if (e) *e = 0;
        Logf("save     %s", p);
        if (!e) break;
        *e = '\r';
        p = e + 2;
    }

    char text[2300];
    _snprintf_s(text, sizeof(text), _TRUNCATE,
        "This save was written with tesmioloader content that is not enabled now:\r\n\r\n"
        "%s\r\nLoading it will most likely crash the game. Enable the missing items "
        "in the launcher, or load a different save.", missing);
    MessageBoxA(NULL, text, "tesmioloader - save needs mods",
                MB_ICONWARNING | MB_OK | MB_TOPMOST | MB_SETFOREGROUND);
}

static void NoteSaveOpen(const char* path, bool writing)
{
    if (!g_saveManifest) return;

    char dir[MAX_PATH * 2];
    if (!SaveDirOf(path, dir, sizeof(dir))) return;

    __try
    {
        if (writing) WriteSaveManifest(dir);
        else         CheckSaveManifest(dir);
    }
    __except (FaultFilter("save manifest", GetExceptionInformation())) {}
}

static void NoteSaveOpenW(const wchar_t* path, bool writing)
{
    if (!g_saveManifest || !path) return;

    // CP_ACP, not UTF-8: every file call the manifest makes goes through the
    // ANSI profile APIs, which decode in the system codepage. UTF-8 bytes in a
    // Cyrillic save name would reach CreateFileA as mojibake and the manifest
    // would be written next to a folder that does not exist.
    char ansi[MAX_PATH * 2];
    if (!WideCharToMultiByte(CP_ACP, 0, path, -1, ansi, sizeof(ansi), NULL, NULL)) return;
    NoteSaveOpen(ansi, writing);
}

// ---------------------------------------------------------------- main menu version line
//
// The line along the bottom of the main menu is one call at the very end of the
// menu builder at rva 0x28AEF0:
//
//   lea  rax,[rip+0x60A26D]              ; L"v%d.%d.%d.%d (64 bit DX11.1 - GPU: %ls)"
//   mov  [rsp+0x48],7 / [rsp+0x40],1 / [rsp+0x38],1 / [rsp+0x30],1
//   mov  [rsp+0x28],rax                  ; the format string argument
//   mov  [rsp+0x20],0xFFAA0000           ; colour
//   call C3D_FONTMANAGER::PrintLeftUnicode
//
// so the four version numbers are immediates on the stack and the GPU name is
// the wide string the C3D_MIDDLEPOINT call above returned. The whole line is
// decided by which string that one `lea` computes.
//
// Which is why this is a **displacement rewrite, not a hook**. Hooking
// PrintLeftUnicode through the import table would be the usual first choice,
// but it is a variadic every label in the game goes through, and a va_list
// cannot be forwarded to a variadic callee - the hook would have to re-format
// every string in the UI through its own CRT to pass anything on. Four bytes of
// operand at a single call site cost nothing at runtime and touch nothing else.
//
// The suffix is appended to the format string rather than printed separately,
// so the game does the drawing and the line stays one string with one layout.
#define P_MENU_VERSION_SITE 0x2A724C     // v1.2.0.9; was 0x28B54C. LEA RAX,[rip+disp32] - the format argument
#define MENU_LEA_LEN        7

static const BYTE kMenuLeaOrig[3] = { 0x48, 0x8D, 0x05 };   // lea rax,[rip+disp32]

// What the displacement must resolve to. Compared before anything is written:
// on any other build this is a different string and the patch refuses, which
// beats redirecting an argument whose callee expects something else.
static const wchar_t kMenuVersionFmt[] = L"v%d.%d.%d.%d (64 bit DX11.1 - GPU: %ls)";

static int     g_menuPatch = 1;

// No compiled-in default: tesmiolauncher's SaveConfig recomputes this from
// `version` before every Inject and writes it into this same [tesmioloader]
// section, so a value never reaches here except freshly derived. An empty
// read means only "never launched through tesmiolauncher yet" - which
// PatchMenuVersion already treats as "leave the line alone", rather than
// showing a number nobody chose for this run.
static wchar_t g_menuTag[96] = L"";

static void PatchMenuVersion()
{
    if (!g_menuTag[0]) { Logf("menu     tag is empty - version line left alone"); return; }

    BYTE* site = g_exeBase + P_MENU_VERSION_SITE;
    if (memcmp(site, kMenuLeaOrig, sizeof(kMenuLeaOrig)) != 0)
    {
        Logf("menu     FAILED  no LEA RAX at +0x%X - wrong game build, refusing to patch",
             P_MENU_VERSION_SITE);
        return;
    }

    int      disp = *(int*)(site + 3);
    wchar_t* fmt  = (wchar_t*)(site + MENU_LEA_LEN + disp);
    if (!ReadablePtr(fmt, sizeof(kMenuVersionFmt)) ||
        wcscmp(fmt, kMenuVersionFmt) != 0)
    {
        Logf("menu     FAILED  the LEA at +0x%X does not compute the version format string",
             P_MENU_VERSION_SITE);
        return;
    }

    // The replacement has to be reachable by a 32-bit displacement from the call
    // site, which the loader's own image is not guaranteed to be.
    size_t   chars = wcslen(kMenuVersionFmt) + 3 + wcslen(g_menuTag) + 1;
    wchar_t* mine  = (wchar_t*)AllocNear(site, chars * sizeof(wchar_t));
    if (!mine) { Logf("menu     FAILED  no allocation within reach of the call site"); return; }

    _snwprintf_s(mine, chars, _TRUNCATE, L"%s | %s", kMenuVersionFmt, g_menuTag);

    __int64 rel = (BYTE*)mine - (site + MENU_LEA_LEN);
    if (rel != (int)rel) { Logf("menu     FAILED  displacement out of range"); return; }

    DWORD prot = 0;
    if (!VirtualProtect(site, MENU_LEA_LEN, PAGE_EXECUTE_READWRITE, &prot))
    { Logf("menu     FAILED  VirtualProtect %lu", GetLastError()); return; }

    int newDisp = (int)rel;
    memcpy(site + 3, &newDisp, 4);
    VirtualProtect(site, MENU_LEA_LEN, prot, &prot);
    FlushInstructionCache(GetCurrentProcess(), site, MENU_LEA_LEN);

    Logf("menu     version line -> \"%ls\"", mine);
}

static void ReadConfig()
{
    const char* ini = g_iniPath;
    if (GetFileAttributesA(ini) == INVALID_FILE_ATTRIBUTES) return;

    g_traceReads = GetPrivateProfileIntA("tesmioloader", "trace_reads",  g_traceReads, ini);
    g_logGame    = GetPrivateProfileIntA("tesmioloader", "log_game",     g_logGame,    ini);
    g_vfsEnabled = GetPrivateProfileIntA("tesmioloader", "vfs",          g_vfsEnabled, ini);
    GetPrivateProfileStringA("tesmioloader", "trace_filter", g_traceFilter,
                             g_traceFilter, sizeof(g_traceFilter), ini);

    g_probeMap   = GetPrivateProfileIntA("tesmioloader", "probe_map", g_probeMap, ini);
    g_probeTexel = GetPrivateProfileIntA("tesmioloader", "probe_texel", g_probeTexel, ini);

    g_saveManifest = GetPrivateProfileIntA("tesmioloader", "save_manifest",
                                           g_saveManifest, ini);

    g_plugins   = GetPrivateProfileIntA("tesmioloader", "plugins", g_plugins, ini);
    g_menuPatch = GetPrivateProfileIntA("tesmioloader", "menu_patch", g_menuPatch, ini);
    {
        // Read as bytes and widened here rather than through the W profile API,
        // which would decode the file as ANSI. Keep the tag to ASCII: this is a
        // UTF-8 file and anything past 0x7F would arrive as its raw bytes.
        char tag[96] = {0};
        GetPrivateProfileStringA("tesmioloader", "menu_tag", "RepublicMP Co-op", tag, sizeof(tag), ini);
        Trim(tag);
        if (_strnicmp(tag, "tesmioloader", 12) == 0)
            strcpy_s(tag, "RepublicMP Co-op");
        if (tag[0])
            MultiByteToWideChar(CP_UTF8, 0, tag, -1, g_menuTag,
                                sizeof(g_menuTag) / sizeof(g_menuTag[0]));
    }
}

static HANDLE OpenLog(const char* name)
{
    char p[MAX_PATH];
    _snprintf_s(p, sizeof(p), _TRUNCATE, "%s\\%s", g_baseDir, name);
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (GetFileAttributesExA(p, GetFileExInfoStandard, &fad) &&
        (fad.nFileSizeHigh > 0 || fad.nFileSizeLow > 0)) {
        char prev[MAX_PATH];
        const char* dot = strrchr(name, '.');
        if (dot) {
            _snprintf_s(prev, sizeof(prev), _TRUNCATE, "%s\\%.*s.prev%s",
                        g_baseDir, (int)(dot - name), name, dot);
        } else {
            _snprintf_s(prev, sizeof(prev), _TRUNCATE, "%s\\%s.prev", g_baseDir, name);
        }
        CopyFileA(p, prev, FALSE);
    }
    return CreateFileA(p, GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

// g_baseDir is "<...>\tesmioloader\build" (the folder tesmioloader.dll lives
// in) when run from a source checkout, or wherever a distributed copy was
// unpacked to otherwise. The checked-in assets live in "<...>\tesmioloader\vfs",
// one level up from build\ - so a vfs folder is looked for there first, and
// only a plain "vfs" folder beside the dll itself (baseDir\vfs) is used as the
// fallback, for a distribution that ships build\ on its own with vfs inside
// it. No link of any kind is required between the two; whichever one exists
// is read directly, so there is nothing to fall out of sync.
static void ResolveVfsRoot()
{
    char parent[MAX_PATH];
    _snprintf_s(parent, sizeof(parent), _TRUNCATE, "%s", g_baseDir);
    char* slash = strrchr(parent, '\\');
    if (slash)
    {
        *slash = 0;
        char sibling[MAX_PATH];
        _snprintf_s(sibling, sizeof(sibling), _TRUNCATE, "%s\\vfs", parent);
        DWORD attr = GetFileAttributesA(sibling);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
        {
            _snprintf_s(g_vfsRoot, sizeof(g_vfsRoot), _TRUNCATE, "%s", sibling);
            return;
        }
    }
    _snprintf_s(g_vfsRoot, sizeof(g_vfsRoot), _TRUNCATE, "%s\\vfs", g_baseDir);
}

static void Init()
{
    char hostExePath[MAX_PATH] = {};
    if (GetModuleFileNameA(NULL, hostExePath, MAX_PATH)) {
        const char* exeName = strrchr(hostExePath, '\\');
        exeName = exeName ? (exeName + 1) : hostExePath;
        if (_stricmp(exeName, "SOVIET64.exe") != 0) {
            return;
        }
    }

    EnsureLoaderLock();
    g_gameModeInit = true;

    strncpy_s(g_gameDir, sizeof(g_gameDir), hostExePath, _TRUNCATE);
    if (char* gs = strrchr(g_gameDir, '\\')) *gs = '\0';
    CanonicalizeDirPathA(g_gameDir, g_gameDir, sizeof(g_gameDir));

    GetModuleFileNameA(g_self, g_baseDir, MAX_PATH);
    if (char* s = strrchr(g_baseDir, '\\')) *s = 0;
    ResolveVfsRoot();
    _snprintf_s(g_iniPath, sizeof(g_iniPath), _TRUNCATE, "%s\\tesmioloader.ini", g_baseDir);

    ReadConfig();

    g_hLog = OpenLog("tesmioloader.log");
    if (g_traceReads) g_hReads = OpenLog("tesmioloader.reads.log");

    g_exe     = GetModuleHandleW(NULL);
    g_exeBase = (BYTE*)g_exe;
    {
        IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)g_exeBase;
        IMAGE_NT_HEADERS* nt  = (IMAGE_NT_HEADERS*)(g_exeBase + dos->e_lfanew);
        g_exeSize = nt->OptionalHeader.SizeOfImage;
    }
    AddVectoredExceptionHandler(1, CrashHandler);
    HMODULE engine = GetModuleHandleA(DLL_ENGINE);

    // Capture immutable PAGE_READONLY .text snapshots BEFORE any vtable/menu/plugin patches!
    CaptureModuleExecutableSections(g_exe);
    if (engine) CaptureModuleExecutableSections(engine);

    Logf("tesmioloader phase B (snapshots=%d)", g_codeSnapshotCount);
    Logf("exe base  %p    engine base %p", (void*)g_exe, (void*)engine);
    Logf("game dir  %s    base dir %s", g_gameDir, g_baseDir);
    Logf("vfs root  %s (%s)", g_vfsRoot, g_vfsEnabled ? "on" : "off");
    Logf("---");

    PatchIat(g_exe, DLL_ENGINE, SYM_READ_FILE,   (void*)h_ReadFileIntoBuffer, (void**)&o_ReadFile,   "ReadFileIntoBuffer");
    PatchIat(g_exe, DLL_ENGINE, SYM_FILE_EXISTS, (void*)h_CheckIfFileExist,   (void**)&o_FileExists, "CheckIfFileExist");
    PatchIat(g_exe, DLL_ENGINE, SYM_LOG_INFO,    (void*)h_LogInfo,            (void**)&o_LogInfo,    "C3DLog_PrintInfo");
    PatchIat(g_exe, DLL_ENGINE, SYM_LOG_WARN,    (void*)h_LogWarn,            (void**)&o_LogWarn,    "C3DLog_PrintWarning");
    PatchIat(g_exe, DLL_ENGINE, SYM_LOG_ERROR,   (void*)h_LogError,           (void**)&o_LogError,   "C3DLog_PrintError");

    PatchIat(g_exe, DLL_STDIO,  "fopen",         (void*)h_fopen,              (void**)&o_fopen,      "fopen");
    PatchIat(g_exe, DLL_STDIO,  "fopen_s",       (void*)h_fopen_s,            (void**)&o_fopen_s,    "fopen_s");
    PatchIat(g_exe, DLL_STDIO,  "_wfopen",       (void*)h_wfopen,             (void**)&o_wfopen,     "_wfopen");
    PatchIat(g_exe, DLL_STDIO,  "_wfopen_s",     (void*)h_wfopen_s,           (void**)&o_wfopen_s,   "_wfopen_s");
    PatchIat(g_exe, DLL_STDIO,  "fread",         (void*)h_fread,              (void**)&o_fread,      "fread");

    // C3DDLL64.dll carries its own import table, so anything the engine opens
    // for itself - textures above all - never touches the executable's copy of
    // fopen. Patching only the exe left the whole engine side invisible.
    if (engine)
    {
        void* discard = NULL;
        PatchIat(engine, DLL_STDIO,   "fopen",       (void*)h_fopen,      &discard, "engine fopen");
        PatchIat(engine, DLL_STDIO,   "fopen_s",     (void*)h_fopen_s,    &discard, "engine fopen_s");
        PatchIat(engine, DLL_STDIO,   "_wfopen",     (void*)h_wfopen,     &discard, "engine _wfopen");
        PatchIat(engine, DLL_STDIO,   "fread",       (void*)h_fread,      (void**)&o_fread, "engine fread");
        PatchIat(engine, "KERNEL32.dll", "CreateFileA", (void*)h_CreateFileA,
                 (void**)&o_CreateFileA, "engine CreateFileA");
        PatchIat(engine, "KERNEL32.dll", "CreateFile2", (void*)h_CreateFile2,
                 (void**)&o_CreateFile2, "engine CreateFile2");
    }

    // The executable opens files through the wide API as well.
    PatchIat(g_exe, "KERNEL32.dll", "CreateFileW", (void*)h_CreateFileW,
             (void**)&o_CreateFileW, "CreateFileW");

    HookTextureVtable(engine);

    if (g_menuPatch) PatchMenuVersion();

    // Everything that is a feature rather than infrastructure lives out here
    // now - resources, deposits, depletion. They load last so each sees a fully
    // built loader: every import already swapped, the VFS live, the crash
    // handler armed.
    if (g_plugins) LoadPlugins();

    Logf("--- hooks installed ---");
}

// ---------------------------------------------------------------- standalone unit-test harness exports

extern "C" __declspec(dllexport) void TsmLoader_TestShutdownStandalone(void)
{
    if (!g_standaloneTestInit) return;

    FinalizePendingRawPatchesForOwner(NULL);

    EnsureLoaderLock();
    EnterCriticalSection(&g_lock);

    // Roll back all raw patches and inline hook sites first while target memory is still valid.
    for (int r = 0; r < g_rawPatchCount; ++r)
        g_rawPatches[r].active = false;
    for (int s = 0; s < g_hookSiteCount; ++s)
    {
        HookChainSite* site = &g_hookSites[s];
        for (int n = 0; n < site->nodeCount; ++n)
            site->nodes[n].active = false;
        if (ReadablePtr(site->target, site->stolen))
            RelinkHookChainSite(site);
    }
    for (int r = 0; r < g_rawPatchCount; ++r)
    {
        PluginRawPatch* rp = &g_rawPatches[r];
        if (rp->addr && rp->len > 0 && ReadablePtr(rp->addr, rp->len))
            RefreshCodeRangeWithHooks(rp->addr, rp->len);
    }
    for (int i = g_pluginIatHookCount - 1; i >= 0; --i)
    {
        PluginIatHook* h = &g_pluginIatHooks[i];
        if (h->active && h->slot && ReadablePtr(h->slot, sizeof(void*)))
        {
            DWORD prot = 0;
            if (VirtualProtect(h->slot, sizeof(void*), PAGE_READWRITE, &prot))
            {
                *h->slot = h->orig;
                VirtualProtect(h->slot, sizeof(void*), prot, &prot);
            }
        }
        h->active = false;
    }

    // Restore /MT static rand prologues and unload test plugin HMODULEs so temp DLL files unlock.
    for (int i = g_pluginCount - 1; i >= 0; --i)
    {
        LoadedPlugin* lp = &g_plugin[i];
        if (lp->mtRandTarget && lp->mtRandStolen > 0 && ReadablePtr(lp->mtRandTarget, lp->mtRandStolen))
        {
            DWORD prot = 0;
            if (VirtualProtect(lp->mtRandTarget, lp->mtRandStolen, PAGE_EXECUTE_READWRITE, &prot))
            {
                memcpy(lp->mtRandTarget, lp->mtRandOrigBytes, lp->mtRandStolen);
                VirtualProtect(lp->mtRandTarget, lp->mtRandStolen, prot, &prot);
                FlushInstructionCache(GetCurrentProcess(), lp->mtRandTarget, lp->mtRandStolen);
            }
        }
        if (lp->module && !lp->synthetic)
            FreeLibrary(lp->module);
        memset(lp, 0, sizeof(*lp));
    }

    g_pluginCount             = 0;
    g_knownPluginCount        = 0;
    g_serviceCount            = 0;
    g_blockedConflictCount    = 0;
    g_hookSiteCount           = 0;
    g_pluginIatHookCount      = 0;
    g_testExtraPluginDirCount = 0;
    g_gameDir[0]              = '\0';
    g_sessionIniDir[0]        = '\0';
    g_republicMpActive        = false;
    g_hasTestTrustedPubKey    = false;
    memset(g_testExtraPluginDirs, 0, sizeof(g_testExtraPluginDirs));
    memset(g_testTrustedPubKeyXY, 0, sizeof(g_testTrustedPubKeyXY));
    memset(&g_detSandboxCb, 0, sizeof(g_detSandboxCb));
    memset(g_hookSites, 0, sizeof(g_hookSites));
    memset(g_knownPlugins, 0, sizeof(g_knownPlugins));
    memset(g_service, 0, sizeof(g_service));
    memset(g_blockedConflicts, 0, sizeof(g_blockedConflicts));
    memset(g_pluginIatHooks, 0, sizeof(g_pluginIatHooks));

    FreeAllRawPatches();
    FreeAllCodeSnapshots();
    FreeStandaloneNearSlabs();

    if (g_hLog != INVALID_HANDLE_VALUE)
    {
        CloseHandle(g_hLog);
        g_hLog = INVALID_HANDLE_VALUE;
    }
    if (g_hReads != INVALID_HANDLE_VALUE)
    {
        CloseHandle(g_hReads);
        g_hReads = INVALID_HANDLE_VALUE;
    }

    g_standaloneTestInit = false;
    LeaveCriticalSection(&g_lock);
}

extern "C" __declspec(dllexport) int TsmLoader_TestInitStandalone(const char* tempBaseDir,
                                                                  void* mockCodeRegion,
                                                                  size_t mockCodeSize)
{
    if (g_gameModeInit) return 0;
    EnsureLoaderLock();
    if (g_standaloneTestInit)
        TsmLoader_TestShutdownStandalone();

    g_standaloneTestInit = true;
    if (tempBaseDir && tempBaseDir[0])
    {
        strncpy_s(g_baseDir, sizeof(g_baseDir), tempBaseDir, _TRUNCATE);
    }
    else
    {
        GetModuleFileNameA(g_self, g_baseDir, MAX_PATH);
        if (char* s = strrchr(g_baseDir, '\\')) *s = '\0';
    }
    ResolveVfsRoot();
    _snprintf_s(g_iniPath, sizeof(g_iniPath), _TRUNCATE, "%s\\tesmioloader.ini", g_baseDir);
    _snprintf_s(g_pluginDir, sizeof(g_pluginDir), _TRUNCATE, "%s\\plugins", g_baseDir);

    g_exe = GetModuleHandleW(NULL);
    if (mockCodeRegion && mockCodeSize > 0)
    {
        g_exeBase = (BYTE*)mockCodeRegion;
        g_exeSize = mockCodeSize;
        if (!CaptureCodeSnapshotRange((const BYTE*)mockCodeRegion, mockCodeSize))
        {
            g_standaloneTestInit = false;
            return 0;
        }
    }
    else
    {
        g_exeBase = (BYTE*)g_exe;
        g_exeSize = GetLoadedModuleImageSize(g_exe);
        CaptureModuleExecutableSections(g_exe);
    }

    BuildHostTable();
    RegisterCoreLoaderServices();

    int wantPlugins = GetPrivateProfileIntA("tesmioloader", "plugins", 1, g_iniPath);
    if (wantPlugins != 0)
    {
        PluginSearchRoot roots[MAX_PLUGIN_ROOTS];
        if (BuildPluginSearchRoots(roots) > 0)
            ScanAndLoadPluginDirectories();
    }
    return 1;
}

extern "C" __declspec(dllexport) const TsmHost* TsmLoader_TestGetHost(void)
{
    return (g_gameModeInit || g_standaloneTestInit) ? &g_host : NULL;
}

extern "C" __declspec(dllexport) const void* TsmLoader_TestGetSnapshotAddress(const void* liveAddr)
{
    return FindSnapshotBytes(liveAddr, 1u);
}

extern "C" __declspec(dllexport) int TsmLoader_TestRegisterSyntheticPlugin(const char* file,
                                                                           const unsigned char dllSha256[32],
                                                                           int localEnabled)
{
    if (!g_standaloneTestInit || !file || !file[0]) return 0;

    bool isRmp = (_stricmp(file, "RepublicMP.dll") == 0);
    if (!isRmp)
    {
        KnownPluginEntry* kp = FindKnownPluginByFile(file);
        if (!kp)
        {
            if (g_knownPluginCount >= MAX_PLUGINS) return 0;
            kp = &g_knownPlugins[g_knownPluginCount++];
            memset(kp, 0, sizeof(*kp));
            strncpy_s(kp->file, sizeof(kp->file), file, _TRUNCATE);
            ExtractFileStem(file, kp->id, sizeof(kp->id));
            strncpy_s(kp->dirPath, sizeof(kp->dirPath), g_pluginDir, _TRUNCATE);
            ResolvePluginDefaultIniOnDiskA(kp->id, kp->dirPath, kp->iniPath, sizeof(kp->iniPath));
        }
        if (dllSha256) memcpy(kp->dllSha256, dllSha256, 32u);
        kp->apiVersion       = TSM_API_VERSION;
        kp->localEnabled     = (localEnabled != 0);
        kp->effectiveEnabled = (localEnabled != 0);
    }

    LoadedPlugin* lp = FindLoadedPluginByFile(file);
    if (!lp)
    {
        if (g_pluginCount >= MAX_PLUGINS) return 0;
        lp = &g_plugin[g_pluginCount++];
        memset(lp, 0, sizeof(*lp));
        strncpy_s(lp->file, sizeof(lp->file), file, _TRUNCATE);
        ExtractFileStem(file, lp->canonicalId, sizeof(lp->canonicalId));
        strncpy_s(lp->dirPath, sizeof(lp->dirPath), g_pluginDir, _TRUNCATE);
        lp->hostView          = g_host;
        lp->hostView.pluginDir = lp->dirPath;
        lp->sandboxIdHash     = ComputeFnv1aLower64(lp->canonicalId);
        lp->name              = lp->file;
        lp->version           = "test";
        lp->apiVersion        = TSM_API_VERSION;
        lp->synthetic         = true;
        lp->started           = true;
    }
    if (dllSha256) memcpy(lp->dllSha256, dllSha256, 32u);
    if (isRmp) g_republicMpActive = (localEnabled != 0);
    return 1;
}

extern "C" __declspec(dllexport) int TsmLoader_TestInstallInlineHookAs(const char* ownerFile,
                                                                       void* target, void* detour,
                                                                       void** trampolineOut,
                                                                       const unsigned char* expect,
                                                                       size_t stolen, const char* label)
{
    if (!g_standaloneTestInit) return 0;
    return InstallChainedInlineHook(ownerFile, target, detour, trampolineOut, expect, stolen, label) ? 1 : 0;
}

extern "C" __declspec(dllexport) void TsmLoader_TestSetPluginHooksActive(const char* file, int wantActive)
{
    if (!g_standaloneTestInit) return;
    SetPluginHooksActive(file, wantActive != 0);
}

extern "C" __declspec(dllexport) void TsmLoader_TestSetTrustedPubKey(const unsigned char pubKeyXY64[64])
{
    if (!pubKeyXY64)
    {
        g_hasTestTrustedPubKey = false;
        memset(g_testTrustedPubKeyXY, 0, sizeof(g_testTrustedPubKeyXY));
        return;
    }
    memcpy(g_testTrustedPubKeyXY, pubKeyXY64, 64u);
    g_hasTestTrustedPubKey = true;
}

extern "C" __declspec(dllexport) int TsmLoader_TestLoadPlugins(void)
{
    if (!g_standaloneTestInit) return 0;
    ScanAndLoadPluginDirectories();
    return g_pluginCount;
}

extern "C" __declspec(dllexport) int TsmLoader_TestSetExternalGameDir(const char* fakeGameDir)
{
    if (g_gameModeInit) return 0;
    if (!fakeGameDir || !fakeGameDir[0])
    {
        g_gameDir[0] = '\0';
        return 1;
    }
    strncpy_s(g_gameDir, sizeof(g_gameDir), fakeGameDir, _TRUNCATE);
    return CanonicalizeDirPathA(g_gameDir, g_gameDir, sizeof(g_gameDir)) ? 1 : 0;
}

extern "C" __declspec(dllexport) int TsmLoader_TestAddExternalPluginDir(const char* externalPluginDir)
{
    if (g_gameModeInit || !externalPluginDir || !externalPluginDir[0]) return 0;
    if (g_testExtraPluginDirCount >= MAX_TEST_PLUGIN_DIRS) return 0;

    char canon[MAX_PATH] = {0};
    if (!CanonicalizeDirPathA(externalPluginDir, canon, sizeof(canon))) return 0;
    for (int i = 0; i < g_testExtraPluginDirCount; ++i)
    {
        if (_stricmp(g_testExtraPluginDirs[i], canon) == 0)
            return 1;
    }
    strncpy_s(g_testExtraPluginDirs[g_testExtraPluginDirCount++], MAX_PATH, canon, _TRUNCATE);
    return 1;
}

extern "C" __declspec(dllexport) void* TsmLoader_TestPluginUcrtMalloc(size_t bytes)
{
    return h_PluginUcrtStdVectorCompatMalloc(bytes);
}

BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_self = mod;
        DisableThreadLibraryCalls(mod);
        Init();
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        if (g_gameModeInit)
        {
            Logf("--- shutdown: %ld VFS redirects, %d plugin(s) ---",
                 g_nRedirects, g_pluginCount);
        }
        if (g_hLog   != INVALID_HANDLE_VALUE) CloseHandle(g_hLog);
        if (g_hReads != INVALID_HANDLE_VALUE) CloseHandle(g_hReads);
    }
    return TRUE;
}
