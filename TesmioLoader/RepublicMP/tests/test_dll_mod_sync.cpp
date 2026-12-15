// SPDX-License-Identifier: GPL-3.0-only
// Comprehensive Behavioral, Property/Fuzz, x64 ABI, Crypto & Security Test Suites
// for TesmioLoader v5 + RepublicMP Third-Party DLL Mod Auto-Sync (Tiers 1, 2, and 3):
//   Suite 1: Test_DllSync_OriginalCodeAndHookChainPermutations
//   Suite 2: Test_DllSync_RawTextPatchTrackingAndRollback
//   Suite 3: Test_DllSync_CryptoSha256AndEcdsaSignatureSecurity
//   Suite 4: Test_DllSync_RpmpMod4FuzzAntiRceAndVirtualIni
//   Suite 5: Test_DllSync_IatDeterminismSandboxAndEngineIsolation
//   Suite 6: Test_DllSync_CoopSdkTwoStatesSaveDeltaAndDesyncAttribution
//   Suite 7: Test_DllSync_FrontlineMultiRootWipAndCustomResources

#include "test_harness.h"
#include "../../src/tesmio_api.h"
#include "../../src/tesmio_coop_api.h"
#include "../../src/tesmio_crypto.h"
#include "../../plugins/test_probes/test_probes_abi.h"
#include "../core/plugin_conflict.h"
#include "../session/coop_plugin_sync.h"
#include "../session/money.h"
#include "../ui/native_menu.h"

#include <bcrypt.h>
#include <stdarg.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// C2712-Clean Pure-POD SEH Helper (zero C++ destructors inside SEH function)
// ---------------------------------------------------------------------------

static bool TryWriteByteUnderSeh(void* addr, unsigned char value)
{
    bool wrote = false;
    DiagLog_BeginSafeSeh();
    __try {
        *static_cast<volatile unsigned char*>(addr) = value;
        wrote = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        wrote = false;
    }
    DiagLog_EndSafeSeh();
    return wrote;
}

// ---------------------------------------------------------------------------
// RAII Harnesses for Executable Mock .text, tesmioloader.dll & Temp Staging
// ---------------------------------------------------------------------------

struct ScopedExecCodeArena {
    unsigned char* base = nullptr;
    size_t         size = 0u;

    explicit ScopedExecCodeArena(size_t bytes = 65536u)
    {
        base = static_cast<unsigned char*>(
            VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (base) {
            size = bytes;
            memset(base, 0xCC, bytes);
            FlushInstructionCache(GetCurrentProcess(), base, bytes);
        }
    }
    ~ScopedExecCodeArena()
    {
        if (base) {
            VirtualFree(base, 0u, MEM_RELEASE);
            base = nullptr;
            size = 0u;
        }
    }
    ScopedExecCodeArena(const ScopedExecCodeArena&) = delete;
    ScopedExecCodeArena& operator=(const ScopedExecCodeArena&) = delete;
};

// Flushes a freshly written fixture (prologue + its RIP-relative target) inside an exec arena.
// Kept out of line so /analyze does not bound the flush by the prologue memcpy size.
static void FlushFixtureCode(const unsigned char* fn, size_t bytes)
{
    FlushInstructionCache(GetCurrentProcess(), fn, bytes);
}

static std::filesystem::path ResolveBuildArtifactDir()
{
    char exePath[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    if (n > 0u && n < MAX_PATH) {
        return std::filesystem::path(exePath).parent_path();
    }
    return std::filesystem::current_path();
}

static std::filesystem::path ResolveTestProbeDllPath(const char* dllFileName)
{
    const std::filesystem::path buildDir = ResolveBuildArtifactDir();
    const std::filesystem::path cand1 = buildDir / "test_plugins" / dllFileName;
    if (std::filesystem::is_regular_file(cand1)) return cand1;
    const std::filesystem::path cand2 = buildDir.parent_path() / "build" / "test_plugins" / dllFileName;
    return cand2;
}

struct ScopedTesmioLoaderRuntime {
    HMODULE                                 hMod = nullptr;
    TsmLoaderTestInitStandaloneFn           initStandalone = nullptr;
    TsmLoaderTestShutdownStandaloneFn       shutdownStandalone = nullptr;
    TsmLoaderTestGetHostFn                  getHost = nullptr;
    TsmLoaderTestGetSnapshotAddressFn       getSnapshotAddress = nullptr;
    TsmLoaderTestRegisterSyntheticPluginFn  registerSyntheticPlugin = nullptr;
    TsmLoaderTestInstallInlineHookAsFn      installInlineHookAs = nullptr;
    TsmLoaderTestSetPluginHooksActiveFn     setPluginHooksActive = nullptr;
    TsmLoaderTestSetTrustedPubKeyFn         setTrustedPubKey = nullptr;
    TsmLoaderTestLoadPluginsFn              loadPlugins = nullptr;
    TsmLoaderTestSetExternalGameDirFn       setExternalGameDir = nullptr;
    TsmLoaderTestAddExternalPluginDirFn     addExternalPluginDir = nullptr;
    TsmLoaderTestPluginUcrtMallocFn         pluginUcrtMalloc = nullptr;
    bool                                    initialized = false;

    bool Load()
    {
        const std::filesystem::path dllPath = ResolveBuildArtifactDir() / "tesmioloader.dll";
        hMod = LoadLibraryW(dllPath.wstring().c_str());
        if (!hMod) return false;

        initStandalone = reinterpret_cast<TsmLoaderTestInitStandaloneFn>(
            GetProcAddress(hMod, "TsmLoader_TestInitStandalone"));
        shutdownStandalone = reinterpret_cast<TsmLoaderTestShutdownStandaloneFn>(
            GetProcAddress(hMod, "TsmLoader_TestShutdownStandalone"));
        getHost = reinterpret_cast<TsmLoaderTestGetHostFn>(
            GetProcAddress(hMod, "TsmLoader_TestGetHost"));
        getSnapshotAddress = reinterpret_cast<TsmLoaderTestGetSnapshotAddressFn>(
            GetProcAddress(hMod, "TsmLoader_TestGetSnapshotAddress"));
        registerSyntheticPlugin = reinterpret_cast<TsmLoaderTestRegisterSyntheticPluginFn>(
            GetProcAddress(hMod, "TsmLoader_TestRegisterSyntheticPlugin"));
        installInlineHookAs = reinterpret_cast<TsmLoaderTestInstallInlineHookAsFn>(
            GetProcAddress(hMod, "TsmLoader_TestInstallInlineHookAs"));
        setPluginHooksActive = reinterpret_cast<TsmLoaderTestSetPluginHooksActiveFn>(
            GetProcAddress(hMod, "TsmLoader_TestSetPluginHooksActive"));
        setTrustedPubKey = reinterpret_cast<TsmLoaderTestSetTrustedPubKeyFn>(
            GetProcAddress(hMod, "TsmLoader_TestSetTrustedPubKey"));
        loadPlugins = reinterpret_cast<TsmLoaderTestLoadPluginsFn>(
            GetProcAddress(hMod, "TsmLoader_TestLoadPlugins"));
        setExternalGameDir = reinterpret_cast<TsmLoaderTestSetExternalGameDirFn>(
            GetProcAddress(hMod, "TsmLoader_TestSetExternalGameDir"));
        addExternalPluginDir = reinterpret_cast<TsmLoaderTestAddExternalPluginDirFn>(
            GetProcAddress(hMod, "TsmLoader_TestAddExternalPluginDir"));
        pluginUcrtMalloc = reinterpret_cast<TsmLoaderTestPluginUcrtMallocFn>(
            GetProcAddress(hMod, "TsmLoader_TestPluginUcrtMalloc"));

        return initStandalone && shutdownStandalone && getHost && getSnapshotAddress &&
               registerSyntheticPlugin && installInlineHookAs && setPluginHooksActive &&
               setTrustedPubKey && loadPlugins && setExternalGameDir &&
               addExternalPluginDir && pluginUcrtMalloc;
    }

    bool Init(const std::filesystem::path& baseDir, void* codeRegion, size_t codeSize)
    {
        if (!initStandalone) return false;
        if (initialized && shutdownStandalone) {
            shutdownStandalone();
            initialized = false;
        }
        const std::string baseStr = baseDir.string();
        if (initStandalone(baseStr.c_str(), codeRegion, codeSize) == 0) return false;
        initialized = true;
        return true;
    }

    void Shutdown()
    {
        if (setExternalGameDir) {
            setExternalGameDir(nullptr);
        }
        if (initialized && shutdownStandalone) {
            shutdownStandalone();
            initialized = false;
        }
    }

    ~ScopedTesmioLoaderRuntime()
    {
        Shutdown();
        if (hMod) {
            FreeLibrary(hMod);
            hMod = nullptr;
        }
    }
    ScopedTesmioLoaderRuntime() = default;
    ScopedTesmioLoaderRuntime(const ScopedTesmioLoaderRuntime&) = delete;
    ScopedTesmioLoaderRuntime& operator=(const ScopedTesmioLoaderRuntime&) = delete;
};

struct ScopedDllSyncGlobalRestore {
    ~ScopedDllSyncGlobalRestore()
    {
        DiagLog_SetPrintfTestSinkForTest(nullptr, nullptr);
        CoopPluginSync_ResetRegistryForTest();
        CoopPluginSync_Bind(&g_mockHost);
        ModSync_ClearAllowedGeneratedWipFolders();
        ModSync_SetCoopRegisteredCsvProviderForTest(nullptr);
        ModSync_EndSession();
        ModSync_Bind(&g_mockHost);
        SafeMem_BindOriginalCode(&g_mockHost);
        Determinism_SetSimRngWindowForTest(0, false, false, false, 0);
        Determinism_SetActiveForTest(false);
        Determinism_Bind(&g_mockHost);
        Commands_SetSession(COMMANDS_OFF);
        Commands_Bind(&g_mockHost);
        TwoStates_OnSessionEnded();
        TwoStates_Bind(&g_mockHost);
        StateHash_Bind(&g_mockHost);
        LockstepNet_ResetCompareForTest();
        PluginConflict_ResetForTest();
        TsmBind(&g_mockHost);
    }
};

struct ScopedTempBaseDir {
    std::filesystem::path root;
    std::filesystem::path pluginsDir;

    explicit ScopedTempBaseDir(const char* suffix)
    {
        static std::atomic<unsigned> s_seq{ 1u };
        const unsigned id = s_seq.fetch_add(1u);
        char folder[128] = {};
        _snprintf_s(folder, sizeof(folder), _TRUNCATE, "dll_sync_%s_%lu_%u",
                    suffix ? suffix : "tmp", static_cast<unsigned long>(GetCurrentProcessId()), id);
        root = std::filesystem::path(g_mockBaseDir) / folder;
        pluginsDir = root / "plugins";
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        std::filesystem::create_directories(pluginsDir, ec);
    }
    ~ScopedTempBaseDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    ScopedTempBaseDir(const ScopedTempBaseDir&) = delete;
    ScopedTempBaseDir& operator=(const ScopedTempBaseDir&) = delete;
};

static bool WriteAsciiFile(const std::filesystem::path& path, const std::string& content)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    return ofs.good();
}

static bool ReadWholeFileBytes(const std::filesystem::path& path, std::string& out)
{
    out.clear();
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return false;
    out.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    return true;
}

static void WriteLittleI32(unsigned char* dst, int32_t v)
{
    memcpy(dst, &v, sizeof(v));
}

static void WriteLittleU64(unsigned char* dst, uint64_t v)
{
    memcpy(dst, &v, sizeof(v));
}

// ===========================================================================
// SUITE 1: OriginalCodeSnapshot, RIP Relocator, 6-Arg Chain & Toggle Fuzz
// ===========================================================================

static bool SubTest_Suite1_SnapshotReadOnlyAndRoutineCheck()
{
    ScopedDllSyncGlobalRestore restore;
    ScopedTempBaseDir tmp("s1_snap");
    TEST_CHECK(WriteAsciiFile(tmp.root / "tesmioloader.ini",
                              "[tesmioloader]\nplugins=0\nversion_check=0\nmenu_patch=0\n"));

    ScopedExecCodeArena arena(65536u);
    TEST_CHECK(arena.base != nullptr);
    static const unsigned char kCleanPrologue[16] = {
        0x48, 0x89, 0x5C, 0x24, 0x08,
        0x48, 0x89, 0x74, 0x24, 0x10,
        0x57,
        0x48, 0x83, 0xEC, 0x30,
        0x90
    };
    memcpy(arena.base + 0x100u, kCleanPrologue, sizeof(kCleanPrologue));

    ScopedTesmioLoaderRuntime loader;
    TEST_CHECK(loader.Load());
    TEST_CHECK(loader.Init(tmp.root, arena.base, arena.size));
    const TsmHost* host = loader.getHost();
    TEST_CHECK(host != nullptr && host->apiVersion == TSM_API_VERSION);

    const void* snapAddr = loader.getSnapshotAddress(arena.base + 0x100u);
    TEST_CHECK(snapAddr != nullptr && snapAddr != (arena.base + 0x100u));

    MEMORY_BASIC_INFORMATION mbi = {};
    TEST_CHECK(VirtualQuery(snapAddr, &mbi, sizeof(mbi)) == sizeof(mbi));
    TEST_CHECK((mbi.Protect & 0xFFu) == PAGE_READONLY);
    TEST_CHECK(!TryWriteByteUnderSeh(const_cast<void*>(snapAddr), 0xCCu));
    TEST_CHECK(memcmp(snapAddr, kCleanPrologue, sizeof(kCleanPrologue)) == 0);

    const auto* origApi = static_cast<const TsmOriginalCodeApi*>(
        host->consume(TSM_SERVICE_ORIGINAL_CODE, TSM_ORIGINAL_CODE_VERSION));
    TEST_CHECK(origApi != nullptr);
    SafeMem_BindOriginalCode(host);

    // Stamp a simulated FF 25 00 00 00 00 <addr64> hook directly into live .text:
    unsigned char fakeHook[14] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
    WriteLittleU64(fakeHook + 6, 0x1122334455667788ULL);
    memcpy(arena.base + 0x100u, fakeHook, sizeof(fakeHook));

    TEST_CHECK(!SafeBytesMatch(arena.base + 0x100u, kCleanPrologue, sizeof(kCleanPrologue)));
    TEST_CHECK(SafeOriginalBytesMatch(arena.base + 0x100u, kCleanPrologue, sizeof(kCleanPrologue)));

    TsmRoutineSig sigOk = {};
    sigOk.rva = 0x100u;
    memcpy(sigOk.entry, kCleanPrologue, 16u);
    sigOk.size = 16u;
    int readyOk = -1;
    unsigned failedRva = 0u;
    TEST_CHECK(TsmCheckRoutineTable(arena.base, &readyOk, &sigOk, 1u, &failedRva));
    TEST_CHECK(readyOk == 1);

    TsmRoutineSig sigBad = sigOk;
    sigBad.entry[4] ^= 0xFFu;
    int readyBad = -1;
    failedRva = 0u;
    TEST_CHECK(!TsmCheckRoutineTable(arena.base, &readyBad, &sigBad, 1u, &failedRva));
    TEST_CHECK(readyBad == 0 && failedRva == 0x100u);
    return true;
}

typedef int64_t (__fastcall* FnNoArgI64)(void);
typedef int64_t (__fastcall* FnOneArgI64)(int64_t a);
typedef float   (__fastcall* FnNoArgF32)(void);
typedef int     (__fastcall* FnDoubleCmp)(double x);

static FnNoArgI64  s_trampNoArg  = nullptr;
static FnOneArgI64 s_trampOneArg = nullptr;
static FnNoArgF32  s_trampF32    = nullptr;
static FnDoubleCmp s_trampDblCmp = nullptr;

static int64_t __fastcall DetourAdd1000NoArg(void) { return s_trampNoArg() + 1000LL; }
static int64_t __fastcall DetourAdd1000OneArg(int64_t a) { return s_trampOneArg(a) + 1000LL; }
static float   __fastcall DetourAdd10F32(void) { return s_trampF32() + 10.0f; }
static int     __fastcall DetourAdd100DblCmp(double x) { return s_trampDblCmp(x) + 100; }

static bool SubTest_Suite1_RipPrologueRelocatorControlFlow(ScopedTesmioLoaderRuntime& loader,
                                                           unsigned char* code)
{
    // 1. E8 CALL rel32 -> callee at +0x400 returning 42
    {
        unsigned char* fn = code + 0x0200u;
        unsigned char* callee = fn + 0x400u;
        const unsigned char kCallee[6] = { 0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3 };
        memcpy(callee, kCallee, sizeof(kCallee));
        unsigned char pro[15] = {
            0x48, 0x83, 0xEC, 0x28,
            0xE8, 0, 0, 0, 0,
            0x48, 0x83, 0xC4, 0x28,
            0x90, 0xC3
        };
        WriteLittleI32(pro + 5, static_cast<int32_t>(callee - (fn + 9)));
        memcpy(fn, pro, sizeof(pro));
        FlushFixtureCode(fn, 0x410u);

        s_trampNoArg = nullptr;
        TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", fn, reinterpret_cast<void*>(&DetourAdd1000NoArg),
                                              reinterpret_cast<void**>(&s_trampNoArg), pro, 14u, "rip_e8") != 0);
        TEST_CHECK(reinterpret_cast<FnNoArgI64>(fn)() == 1042LL);
    }

    // 2. E9 JMP rel32 -> landing pad at +0x400 returning 77
    {
        unsigned char* fn = code + 0x0800u;
        unsigned char* land = fn + 0x400u;
        const unsigned char kLand[6] = { 0xB8, 0x4D, 0x00, 0x00, 0x00, 0xC3 };
        memcpy(land, kLand, sizeof(kLand));
        unsigned char pro[20] = {
            0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
            0xE9, 0, 0, 0, 0,
            0xB8, 0xFF, 0x00, 0x00, 0x00, 0xC3
        };
        WriteLittleI32(pro + 10, static_cast<int32_t>(land - (fn + 14)));
        memcpy(fn, pro, sizeof(pro));
        FlushFixtureCode(fn, 0x410u);

        s_trampNoArg = nullptr;
        TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", fn, reinterpret_cast<void*>(&DetourAdd1000NoArg),
                                              reinterpret_cast<void**>(&s_trampNoArg), pro, 14u, "rip_e9") != 0);
        TEST_CHECK(reinterpret_cast<FnNoArgI64>(fn)() == 1077LL);
    }

    // 3. 0F 84 (JE) & 0F 85 (JNE) near Jcc
    for (int isJne = 0; isJne < 2; ++isJne) {
        unsigned char* fn = code + (isJne ? 0x1400u : 0x0E00u);
        unsigned char* taken = fn + 0x400u;
        const unsigned char kTaken[6] = { 0xB8, 0x58, 0x00, 0x00, 0x00, 0xC3 }; // 88
        memcpy(taken, kTaken, sizeof(kTaken));
        unsigned char pro[20] = {
            0x48, 0x85, 0xC9,
            0x0F, static_cast<unsigned char>(isJne ? 0x85u : 0x84u), 0, 0, 0, 0,
            0x90, 0x90, 0x90, 0x90, 0x90,
            0xB8, 0x11, 0x00, 0x00, 0x00, 0xC3 // 17
        };
        WriteLittleI32(pro + 5, static_cast<int32_t>(taken - (fn + 9)));
        memcpy(fn, pro, sizeof(pro));
        FlushFixtureCode(fn, 0x410u);

        s_trampOneArg = nullptr;
        TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", fn, reinterpret_cast<void*>(&DetourAdd1000OneArg),
                                              reinterpret_cast<void**>(&s_trampOneArg), pro, 14u, "rip_jcc") != 0);
        const auto callFn = reinterpret_cast<FnOneArgI64>(fn);
        TEST_CHECK(callFn(0) == (isJne ? 1017LL : 1088LL));
        TEST_CHECK(callFn(5) == (isJne ? 1088LL : 1017LL));
    }

    // 4. Short 74 (JE rel8) and EB (JMP rel8) branching past stolen (widened in trampoline)
    {
        unsigned char* fn = code + 0x1A00u;
        unsigned char buf[36] = {};
        memset(buf, 0x90, sizeof(buf));
        buf[0] = 0x85; buf[1] = 0xC9;       // test ecx, ecx
        buf[2] = 0x74; buf[3] = 0x18;       // je +0x18 -> target at +28 (past stolen=14)
        buf[14] = 0xB8; WriteLittleI32(buf + 15, 33); buf[19] = 0xC3;
        buf[28] = 0xB8; WriteLittleI32(buf + 29, 99); buf[33] = 0xC3;
        memcpy(fn, buf, sizeof(buf));
        FlushInstructionCache(GetCurrentProcess(), fn, sizeof(buf));

        s_trampOneArg = nullptr;
        TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", fn, reinterpret_cast<void*>(&DetourAdd1000OneArg),
                                              reinterpret_cast<void**>(&s_trampOneArg), buf, 14u, "rip_short_74") != 0);
        TEST_CHECK(reinterpret_cast<FnOneArgI64>(fn)(0) == 1099LL);
        TEST_CHECK(reinterpret_cast<FnOneArgI64>(fn)(7) == 1033LL);

        unsigned char* fnEb = code + 0x1C00u;
        memset(buf, 0x90, sizeof(buf));
        buf[0] = 0xEB; buf[1] = 0x1A;       // jmp +0x1A -> target at +28
        buf[14] = 0xB8; WriteLittleI32(buf + 15, 33); buf[19] = 0xC3;
        buf[28] = 0xB8; WriteLittleI32(buf + 29, 91); buf[33] = 0xC3;
        memcpy(fnEb, buf, sizeof(buf));
        FlushInstructionCache(GetCurrentProcess(), fnEb, sizeof(buf));

        s_trampNoArg = nullptr;
        TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", fnEb, reinterpret_cast<void*>(&DetourAdd1000NoArg),
                                              reinterpret_cast<void**>(&s_trampNoArg), buf, 14u, "rip_short_eb") != 0);
        TEST_CHECK(reinterpret_cast<FnNoArgI64>(fnEb)() == 1091LL);
    }
    return true;
}

static bool SubTest_Suite1_RipPrologueRelocatorMemoryAndRefusals(ScopedTesmioLoaderRuntime& loader,
                                                                 unsigned char* code)
{
    // 5. 48 8B 05 disp32 (MOV rax, [rip+disp32])
    {
        unsigned char* fn = code + 0x2000u;
        uint64_t* slot = reinterpret_cast<uint64_t*>(fn + 0x400u);
        *slot = 0x1234567800ABCDEFULL;
        unsigned char pro[15] = {
            0x48, 0x8B, 0x05, 0, 0, 0, 0,
            0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
            0xC3
        };
        WriteLittleI32(pro + 3, static_cast<int32_t>(reinterpret_cast<unsigned char*>(slot) - (fn + 7)));
        memcpy(fn, pro, sizeof(pro));
        FlushFixtureCode(fn, 0x410u);

        s_trampNoArg = nullptr;
        TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", fn, reinterpret_cast<void*>(&DetourAdd1000NoArg),
                                              reinterpret_cast<void**>(&s_trampNoArg), pro, 14u, "rip_mov64") != 0);
        TEST_CHECK(reinterpret_cast<FnNoArgI64>(fn)() == static_cast<int64_t>(0x1234567800ABCDEFULL) + 1000LL);
    }

    // 6. 48 8D 0D disp32 (LEA rcx, [rip+disp32]; mov rax, rcx)
    {
        unsigned char* fn = code + 0x2600u;
        unsigned char* targetObj = fn + 0x420u;
        unsigned char pro[15] = {
            0x48, 0x8D, 0x0D, 0, 0, 0, 0,
            0x48, 0x8B, 0xC1,
            0x90, 0x90, 0x90, 0x90,
            0xC3
        };
        WriteLittleI32(pro + 3, static_cast<int32_t>(targetObj - (fn + 7)));
        memcpy(fn, pro, sizeof(pro));
        FlushFixtureCode(fn, 0x430u);

        s_trampNoArg = nullptr;
        TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", fn, reinterpret_cast<void*>(&DetourAdd1000NoArg),
                                              reinterpret_cast<void**>(&s_trampNoArg), pro, 14u, "rip_lea") != 0);
        TEST_CHECK(reinterpret_cast<FnNoArgI64>(fn)() == static_cast<int64_t>(reinterpret_cast<uintptr_t>(targetObj)) + 1000LL);
    }

    // 7. 83 3D disp32 imm8 (CMP dword ptr [rip+disp32], 0x2A — 1-byte immediate tail!)
    {
        unsigned char* fn = code + 0x2C00u;
        uint32_t* slot = reinterpret_cast<uint32_t*>(fn + 0x400u);
        *slot = 0x2Au;
        unsigned char pro[15] = {
            0x33, 0xC0,
            0x83, 0x3D, 0, 0, 0, 0, 0x2A,
            0x0F, 0x94, 0xC0,
            0x90, 0x90,
            0xC3
        };
        WriteLittleI32(pro + 4, static_cast<int32_t>(reinterpret_cast<unsigned char*>(slot) - (fn + 9)));
        memcpy(fn, pro, sizeof(pro));
        FlushFixtureCode(fn, 0x410u);

        s_trampNoArg = nullptr;
        TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", fn, reinterpret_cast<void*>(&DetourAdd1000NoArg),
                                              reinterpret_cast<void**>(&s_trampNoArg), pro, 14u, "rip_cmp_imm8") != 0);
        TEST_CHECK(reinterpret_cast<FnNoArgI64>(fn)() == 1001LL);
        *slot = 0x7Fu;
        TEST_CHECK(reinterpret_cast<FnNoArgI64>(fn)() == 1000LL);
    }

    // 8. C7 05 disp32 imm32 (MOV dword ptr [rip+disp32], 0x13572468 — 4-byte immediate tail!)
    {
        unsigned char* fn = code + 0x3200u;
        uint32_t* slot = reinterpret_cast<uint32_t*>(fn + 0x400u);
        *slot = 0u;
        unsigned char pro[20] = {
            0xC7, 0x05, 0, 0, 0, 0, 0x68, 0x24, 0x57, 0x13,
            0x90, 0x90, 0x90, 0x90,
            0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3
        };
        WriteLittleI32(pro + 2, static_cast<int32_t>(reinterpret_cast<unsigned char*>(slot) - (fn + 10)));
        memcpy(fn, pro, sizeof(pro));
        FlushFixtureCode(fn, 0x410u);

        s_trampNoArg = nullptr;
        TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", fn, reinterpret_cast<void*>(&DetourAdd1000NoArg),
                                              reinterpret_cast<void**>(&s_trampNoArg), pro, 14u, "rip_mov_imm32") != 0);
        TEST_CHECK(reinterpret_cast<FnNoArgI64>(fn)() == 1007LL);
        TEST_CHECK(*slot == 0x13572468u);
    }

    // 9. F3 0F 10 05 disp32 (MOVSS xmm0, [rip+disp32])
    {
        unsigned char* fn = code + 0x3800u;
        float* fslot = reinterpret_cast<float*>(fn + 0x400u);
        *fslot = 3.5f;
        unsigned char pro[15] = {
            0xF3, 0x0F, 0x10, 0x05, 0, 0, 0, 0,
            0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
            0xC3
        };
        WriteLittleI32(pro + 4, static_cast<int32_t>(reinterpret_cast<unsigned char*>(fslot) - (fn + 8)));
        memcpy(fn, pro, sizeof(pro));
        FlushFixtureCode(fn, 0x410u);

        s_trampF32 = nullptr;
        TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", fn, reinterpret_cast<void*>(&DetourAdd10F32),
                                              reinterpret_cast<void**>(&s_trampF32), pro, 14u, "rip_movss") != 0);
        TEST_CHECK_NEAR(reinterpret_cast<FnNoArgF32>(fn)(), 13.5f, 1e-5);
    }

    // 10. 66 0F 2E 05 disp32 (UCOMISD xmm0, [rip+disp32])
    {
        unsigned char* fn = code + 0x3E00u;
        double* dslot = reinterpret_cast<double*>(fn + 0x400u);
        *dslot = 12.25;
        unsigned char pro[15] = {
            0x33, 0xC0,
            0x66, 0x0F, 0x2E, 0x05, 0, 0, 0, 0,
            0x0F, 0x94, 0xC0,
            0x90,
            0xC3
        };
        WriteLittleI32(pro + 6, static_cast<int32_t>(reinterpret_cast<unsigned char*>(dslot) - (fn + 10)));
        memcpy(fn, pro, sizeof(pro));
        FlushFixtureCode(fn, 0x410u);

        s_trampDblCmp = nullptr;
        TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", fn, reinterpret_cast<void*>(&DetourAdd100DblCmp),
                                              reinterpret_cast<void**>(&s_trampDblCmp), pro, 14u, "rip_ucomisd") != 0);
        TEST_CHECK(reinterpret_cast<FnDoubleCmp>(fn)(12.25) == 101);
        TEST_CHECK(reinterpret_cast<FnDoubleCmp>(fn)(9.50) == 100);
    }

    // 11. Refusal on stolen < 14 bytes and refusal on prologue mismatch
    {
        unsigned char* fn = code + 0x4400u;
        unsigned char clean[16];
        memset(clean, 0x90, 15u);
        clean[15] = 0xC3;
        memcpy(fn, clean, sizeof(clean));
        FlushInstructionCache(GetCurrentProcess(), fn, sizeof(clean));

        void* dummyTramp = nullptr;
        TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", fn, reinterpret_cast<void*>(&DetourAdd1000NoArg),
                                              &dummyTramp, clean, 13u, "refuse_short") == 0);
        TEST_CHECK(memcmp(fn, clean, sizeof(clean)) == 0);

        unsigned char wrongExpect[16];
        memcpy(wrongExpect, clean, sizeof(clean));
        wrongExpect[3] = 0xCCu;
        TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", fn, reinterpret_cast<void*>(&DetourAdd1000NoArg),
                                              &dummyTramp, wrongExpect, 14u, "refuse_mismatch") == 0);
        TEST_CHECK(memcmp(fn, clean, sizeof(clean)) == 0);
    }
    return true;
}

typedef double (__fastcall* SixArgFastcallFloatFn)(int64_t a, double b, int64_t c,
                                                   float d, int64_t stack5, double stack6);

static char                  s_chainTrace[32] = {};
static int                   s_chainTraceLen  = 0;
static bool                  s_chainArgsValid = true;
static SixArgFastcallFloatFn s_trampR = nullptr;
static SixArgFastcallFloatFn s_trampA = nullptr;
static SixArgFastcallFloatFn s_trampB = nullptr;
static SixArgFastcallFloatFn s_trampC = nullptr;

static void RecordChainStep(char tag, int64_t a, double b, int64_t c,
                            float d, int64_t stack5, double stack6)
{
    if (s_chainTraceLen < static_cast<int>(sizeof(s_chainTrace)) - 1) {
        s_chainTrace[s_chainTraceLen++] = tag;
        s_chainTrace[s_chainTraceLen] = '\0';
    }
    if (a != 11LL || fabs(b - 22.5) > 1e-6 || c != 33LL ||
        fabsf(d - 44.25f) > 1e-4f || stack5 != 0x555566667777LL ||
        fabs(stack6 - 125.75) > 1e-6) {
        s_chainArgsValid = false;
    }
}

static double __fastcall OriginalSixArgBody(int64_t a, double b, int64_t c,
                                            float d, int64_t stack5, double stack6)
{
    RecordChainStep('O', a, b, c, d, stack5, stack6);
    return static_cast<double>(a) + b + static_cast<double>(c) +
           static_cast<double>(d) + static_cast<double>(stack5 & 0xFFFFLL) + stack6;
}

static double __fastcall DetourChainR(int64_t a, double b, int64_t c, float d, int64_t s5, double s6)
{
    RecordChainStep('R', a, b, c, d, s5, s6);
    return s_trampR(a, b, c, d, s5, s6) + 1000.0;
}
static double __fastcall DetourChainA(int64_t a, double b, int64_t c, float d, int64_t s5, double s6)
{
    RecordChainStep('A', a, b, c, d, s5, s6);
    return s_trampA(a, b, c, d, s5, s6) + 2000.0;
}
static double __fastcall DetourChainB(int64_t a, double b, int64_t c, float d, int64_t s5, double s6)
{
    RecordChainStep('B', a, b, c, d, s5, s6);
    return s_trampB(a, b, c, d, s5, s6) + 4000.0;
}
static double __fastcall DetourChainC(int64_t a, double b, int64_t c, float d, int64_t s5, double s6)
{
    RecordChainStep('C', a, b, c, d, s5, s6);
    return s_trampC(a, b, c, d, s5, s6) + 8000.0;
}

static void EmitSixArgStub(unsigned char* dst, unsigned char outPrologue[16])
{
    // 16-byte RIP-free prologue storing into legal x64 shadow space without shifting RSP:
    //   48 89 4C 24 08       mov [rsp+08h], rcx  (5)
    //   4C 89 44 24 18       mov [rsp+18h], r8   (5)
    //   F2 0F 11 4C 24 10    movsd [rsp+10h], xmm1 (6) -> 16 bytes
    // Followed by tail jump `mov rax, &OriginalSixArgBody; jmp rax` (RSP shift == 0!).
    static const unsigned char kPro[16] = {
        0x48, 0x89, 0x4C, 0x24, 0x08,
        0x4C, 0x89, 0x44, 0x24, 0x18,
        0xF2, 0x0F, 0x11, 0x4C, 0x24, 0x10
    };
    memcpy(outPrologue, kPro, 16u);
    memcpy(dst, kPro, 16u);
    dst[16] = 0x48;
    dst[17] = 0xB8;
    const uint64_t targetAddr = reinterpret_cast<uint64_t>(&OriginalSixArgBody);
    WriteLittleU64(dst + 18, targetAddr);
    dst[26] = 0xFF;
    dst[27] = 0xE0;
    FlushFixtureCode(dst, 32u);
}

static bool SubTest_Suite1_SixArgPermutationsAndToggleFuzz()
{
    ScopedDllSyncGlobalRestore restore;
    ScopedTempBaseDir tmp("s1_perm");
    TEST_CHECK(WriteAsciiFile(tmp.root / "tesmioloader.ini",
                              "[tesmioloader]\nplugins=0\nversion_check=0\nmenu_patch=0\n"));

    static const int kPerms[6][3] = {
        { 0, 1, 2 }, { 0, 2, 1 }, { 1, 0, 2 },
        { 1, 2, 0 }, { 2, 0, 1 }, { 2, 1, 0 }
    };
    const char* const kFiles[3] = { "z_first_sha.dll", "m_second_sha.dll", "a_third_sha.dll" };
    // Deliberately choose filenames in REVERSE alphabetical order of SHA-256 so sorting
    // by SHA-256 (0x10 < 0x50 < 0x90) proves ordering is by SHA-256, NOT filename!
    unsigned char sha[3][32] = {};
    memset(sha[0], 0x10, 32u);
    memset(sha[1], 0x50, 32u);
    memset(sha[2], 0x90, 32u);

    const double baseExpected = OriginalSixArgBody(11LL, 22.5, 33LL, 44.25f, 0x555566667777LL, 125.75);

    for (int p = 0; p < 6; ++p) {
        ScopedExecCodeArena arena(16384u);
        TEST_CHECK(arena.base != nullptr);
        unsigned char cleanPro[16] = {};
        unsigned char* fnAddr = arena.base + 0x200u;
        EmitSixArgStub(fnAddr, cleanPro);

        ScopedTesmioLoaderRuntime loader;
        TEST_CHECK(loader.Load());
        TEST_CHECK(loader.Init(tmp.root, arena.base, arena.size));

        unsigned char rmpSha[32] = {};
        memset(rmpSha, 0xFF, 32u); // Even with 0xFF SHA-256, RepublicMP.dll MUST stay Priority 0!
        TEST_CHECK(loader.registerSyntheticPlugin("RepublicMP.dll", rmpSha, 1) != 0);
        for (int i = 0; i < 3; ++i) {
            const int idx = kPerms[p][i];
            TEST_CHECK(loader.registerSyntheticPlugin(kFiles[idx], sha[idx], 1) != 0);
        }

        void* detours[3] = {
            reinterpret_cast<void*>(&DetourChainA),
            reinterpret_cast<void*>(&DetourChainB),
            reinterpret_cast<void*>(&DetourChainC)
        };
        void** tramps[3] = {
            reinterpret_cast<void**>(&s_trampA),
            reinterpret_cast<void**>(&s_trampB),
            reinterpret_cast<void**>(&s_trampC)
        };
        const double weights[3] = { 2000.0, 4000.0, 8000.0 };

        s_trampR = s_trampA = s_trampB = s_trampC = nullptr;
        const auto invoke = reinterpret_cast<SixArgFastcallFloatFn>(fnAddr);

        // Register user plugins in permutation order first, checking 1-, 2-, 3-plugin chain:
        double runningBonus = 0.0;
        for (int step = 0; step < 3; ++step) {
            const int idx = kPerms[p][step];
            TEST_CHECK(loader.installInlineHookAs(kFiles[idx], fnAddr, detours[idx], tramps[idx],
                                                  cleanPro, 16u, kFiles[idx]) != 0);
            runningBonus += weights[idx];
            s_chainTraceLen = 0; s_chainTrace[0] = '\0'; s_chainArgsValid = true;
            const double got = invoke(11LL, 22.5, 33LL, 44.25f, 0x555566667777LL, 125.75);
            TEST_CHECK(s_chainArgsValid);
            TEST_CHECK_NEAR(got, baseExpected + runningBonus, 1e-5);
        }

        // Now register RepublicMP.dll LAST (4-plugin chain) -> must jump to front ("RABCO")!
        TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", fnAddr,
                                              reinterpret_cast<void*>(&DetourChainR),
                                              reinterpret_cast<void**>(&s_trampR),
                                              cleanPro, 16u, "rmp_hook") != 0);
        s_chainTraceLen = 0; s_chainTrace[0] = '\0'; s_chainArgsValid = true;
        const double got4 = invoke(11LL, 22.5, 33LL, 44.25f, 0x555566667777LL, 125.75);
        TEST_CHECK(s_chainArgsValid);
        TEST_CHECK(strcmp(s_chainTrace, "RABCO") == 0);
        TEST_CHECK_NEAR(got4, baseExpected + 15000.0, 1e-5);

        // On the final permutation, run 200-iteration randomized mid-chain toggle fuzz!
        if (p == 5) {
            uint32_t rng = 0xC0FFEE77u;
            bool active[4] = { true, true, true, true };
            const char* const allNames[4] = { "RepublicMP.dll", kFiles[0], kFiles[1], kFiles[2] };
            const char allTags[4] = { 'R', 'A', 'B', 'C' };
            const double allWeights[4] = { 1000.0, 2000.0, 4000.0, 8000.0 };

            for (int iter = 0; iter < 200; ++iter) {
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                if (iter == 99 || iter == 199) {
                    for (int k = 0; k < 4; ++k) {
                        active[k] = false;
                        loader.setPluginHooksActive(allNames[k], 0);
                    }
                } else {
                    const int slot = static_cast<int>(rng & 3u);
                    active[slot] = !active[slot];
                    loader.setPluginHooksActive(allNames[slot], active[slot] ? 1 : 0);
                }

                char expTrace[8] = {};
                int expLen = 0;
                double expBonus = 0.0;
                for (int k = 0; k < 4; ++k) {
                    if (active[k]) {
                        expTrace[expLen++] = allTags[k];
                        expBonus += allWeights[k];
                    }
                }
                expTrace[expLen++] = 'O';
                expTrace[expLen] = '\0';

                s_chainTraceLen = 0; s_chainTrace[0] = '\0'; s_chainArgsValid = true;
                const double val = invoke(11LL, 22.5, 33LL, 44.25f, 0x555566667777LL, 125.75);
                TEST_CHECK(s_chainArgsValid);
                TEST_CHECK(strcmp(s_chainTrace, expTrace) == 0);
                TEST_CHECK_NEAR(val, baseExpected + expBonus, 1e-5);

                if (!active[0] && !active[1] && !active[2] && !active[3]) {
                    TEST_CHECK(memcmp(fnAddr, cleanPro, 16u) == 0);
                }
            }
        }
    }
    return true;
}

// ===========================================================================
// SUITE 2: Raw VirtualProtect .text Patch Tracking, Rollback & Coexistence
// ===========================================================================

static bool FindExtPluginById(const TsmPluginManagerApiV2* pm, const char* id, TsmPluginExtInfo* out)
{
    if (!pm || !id || !out) return false;
    const int n = pm->count();
    for (int i = 0; i < n; ++i) {
        TsmPluginExtInfo info = {};
        info.structSize = sizeof(info);
        if (pm->getExtInfo(i, &info) != 0 && _stricmp(info.id, id) == 0) {
            *out = info;
            return true;
        }
    }
    return false;
}

static bool SubTest_Suite2_RawVirtualProtectRollbackAndHookOverlap()
{
    ScopedDllSyncGlobalRestore restore;
    ScopedTempBaseDir tmp("s2_raw");
    const std::filesystem::path bbSrc = ResolveTestProbeDllPath("blackbox_probe.dll");
    TEST_CHECK(std::filesystem::is_regular_file(bbSrc));
    std::filesystem::copy_file(bbSrc, tmp.pluginsDir / "blackbox_probe.dll",
                               std::filesystem::copy_options::overwrite_existing);
    TEST_CHECK(WriteAsciiFile(tmp.pluginsDir / "blackbox_probe.ini",
                              "[blackbox_probe]\npatch_byte = 144\nhook_engine = 0\n"));
    TEST_CHECK(WriteAsciiFile(tmp.root / "tesmioloader.ini",
                              "[tesmioloader]\nplugins=1\nversion_check=0\nmenu_patch=0\n\n"
                              "[plugins]\nblackbox_probe=1\n"));

    ScopedExecCodeArena arena(16384u);
    TEST_CHECK(arena.base != nullptr);
    unsigned char cleanPro[16] = {};
    EmitSixArgStub(arena.base + 0x300u, cleanPro);

    ScopedTesmioLoaderRuntime loader;
    TEST_CHECK(loader.Load());
    TEST_CHECK(loader.Init(tmp.root, arena.base, arena.size));
    const TsmHost* host = loader.getHost();
    TEST_CHECK(host != nullptr);

    const auto* pmV2 = static_cast<const TsmPluginManagerApiV2*>(
        host->consume(TSM_SERVICE_PLUGINS_V2, TSM_PLUGINS_V2_VERSION));
    TEST_CHECK(pmV2 != nullptr);

    TsmPluginExtInfo bbInfo = {};
    TEST_CHECK(FindExtPluginById(pmV2, "blackbox_probe", &bbInfo));
    TEST_CHECK((bbInfo.riskFlags & TSM_PLUGIN_RISK_BG_THREAD) != 0u);
    TEST_CHECK((bbInfo.riskFlags & TSM_PLUGIN_RISK_WNDPROC_INPUT) != 0u);

    HMODULE hBb = reinterpret_cast<HMODULE>(const_cast<void*>(bbInfo.moduleBase));
    TEST_CHECK(hBb != nullptr);
    const auto applyRaw = reinterpret_cast<BlackboxProbeApplyRawPatchFn>(
        GetProcAddress(hBb, "BlackboxProbe_ApplyRawPatchToBuffer"));
    TEST_CHECK(applyRaw != nullptr);

    // 1. Standalone raw VirtualProtect + memset patch on [0x120..0x12C)
    unsigned char* rawSite = arena.base + 0x120u;
    for (unsigned i = 0u; i < 12u; ++i) TEST_CHECK(rawSite[i] == 0xCCu);
    TEST_CHECK(applyRaw(rawSite, 12u, 0x90u) != 0);
    for (unsigned i = 0u; i < 12u; ++i) TEST_CHECK(rawSite[i] == 0x90u);

    TEST_CHECK(FindExtPluginById(pmV2, "blackbox_probe", &bbInfo));
    TEST_CHECK(bbInfo.rawPatchCount >= 1);
    TEST_CHECK((bbInfo.riskFlags & TSM_PLUGIN_RISK_RAW_TEXT_PATCH) != 0u);

    const std::filesystem::path sessIniDir = tmp.pluginsDir / ".mp_session_ini";
    std::filesystem::create_directories(sessIniDir);

    // Disable via setSessionOverrideV2 -> byte-exact rollback to 0xCC
    TEST_CHECK(pmV2->setSessionOverrideV2(sessIniDir.string().c_str(), "") != 0);
    for (unsigned i = 0u; i < 12u; ++i) TEST_CHECK(rawSite[i] == 0xCCu);

    // Clear session override -> byte-exact re-application to 0x90
    pmV2->clearSessionOverrideV2();
    for (unsigned i = 0u; i < 12u; ++i) TEST_CHECK(rawSite[i] == 0x90u);

    // Quarantine non-Co-op plugins -> byte-exact rollback to 0xCC
    TEST_CHECK(pmV2->quarantineNonCoopPlugins("coop_probe") >= 1);
    TEST_CHECK(FindExtPluginById(pmV2, "blackbox_probe", &bbInfo));
    TEST_CHECK(bbInfo.effectiveEnabled == 0);
    for (unsigned i = 0u; i < 12u; ++i) TEST_CHECK(rawSite[i] == 0xCCu);
    pmV2->clearSessionOverrideV2();
    for (unsigned i = 0u; i < 12u; ++i) TEST_CHECK(rawSite[i] == 0x90u);

    // 2. Coexistence when RepublicMP inline hook [0x300..0x30E) and raw patch [0x30E..0x314) are adjacent/overlapping
    unsigned char rmpSha[32] = {};
    TEST_CHECK(loader.registerSyntheticPlugin("RepublicMP.dll", rmpSha, 1) != 0);
    s_trampR = nullptr;
    TEST_CHECK(loader.installInlineHookAs("RepublicMP.dll", arena.base + 0x300u,
                                          reinterpret_cast<void*>(&DetourChainR),
                                          reinterpret_cast<void**>(&s_trampR),
                                          cleanPro, 16u, "rmp_coexist") != 0);
    // Patch trailing bytes right adjacent to the 14-byte FF 25 jump ([0x30E..0x310) inside 16B prologue, not reached)
    const unsigned char origAdj0 = arena.base[0x30Eu];
    const unsigned char origAdj1 = arena.base[0x30Fu];
    TEST_CHECK(applyRaw(arena.base + 0x30Eu, 2u, 0x90u) != 0);
    TEST_CHECK(arena.base[0x30Eu] == 0x90u && arena.base[0x30Fu] == 0x90u);

    TEST_CHECK(pmV2->quarantineNonCoopPlugins("") >= 1);
    TEST_CHECK(arena.base[0x30Eu] == origAdj0 && arena.base[0x30Fu] == origAdj1);
    TEST_CHECK(arena.base[0x300u] == 0xFFu && arena.base[0x301u] == 0x25u);

    const double baseExpected = OriginalSixArgBody(11LL, 22.5, 33LL, 44.25f, 0x555566667777LL, 125.75);
    s_chainTraceLen = 0; s_chainTrace[0] = '\0'; s_chainArgsValid = true;
    const double res = reinterpret_cast<SixArgFastcallFloatFn>(arena.base + 0x300u)(
        11LL, 22.5, 33LL, 44.25f, 0x555566667777LL, 125.75);
    TEST_CHECK(s_chainArgsValid);
    TEST_CHECK(strcmp(s_chainTrace, "RO") == 0);
    TEST_CHECK_NEAR(res, baseExpected + 1000.0, 1e-5);
    return true;
}

// ===========================================================================
// SUITE 3: NIST FIPS 180-4 SHA-256 & CNG ECDSA P-256 Signature Security
// ===========================================================================

static bool CheckSha256Vector(const void* data, size_t len, const char* expectedHex)
{
    unsigned char sha[32] = {};
    char hex[65] = {};
    if (TsmCrypto_Sha256Buffer(data, len, sha) == 0) return false;
    if (TsmCrypto_FormatSha256Hex(sha, hex, sizeof(hex)) == 0) return false;
    return strcmp(hex, expectedHex) == 0;
}

static bool SubTest_Suite3_NistSha256AndCngEcdsaSecurity()
{
    // 1. NIST FIPS 180-4 test vectors
    TEST_CHECK(CheckSha256Vector("", 0u,
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    TEST_CHECK(CheckSha256Vector("abc", 3u,
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    const char* kNist448 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    TEST_CHECK(CheckSha256Vector(kNist448, strlen(kNist448),
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));

    // Multi-chunk streaming file > 128 KB (200,000 bytes across 4 x 64 KB chunks)
    ScopedTempBaseDir tmp("s3_crypto");
    std::string bigPayload(200000u, 'a');
    for (size_t i = 0u; i < bigPayload.size(); i += 997u) {
        bigPayload[i] = static_cast<char>('A' + (i % 26u));
    }
    const std::filesystem::path dllFile = tmp.pluginsDir / "signed_test.dll";
    const std::filesystem::path sigFile = tmp.pluginsDir / "signed_test.dll.sig";
    TEST_CHECK(WriteAsciiFile(dllFile, bigPayload));

    unsigned char memSha[32] = {};
    unsigned char fileShaA[32] = {};
    unsigned char fileShaW[32] = {};
    TEST_CHECK(TsmCrypto_Sha256Buffer(bigPayload.data(), bigPayload.size(), memSha) != 0);
    TEST_CHECK(TsmCrypto_Sha256FileA(dllFile.string().c_str(), fileShaA) != 0);
    TEST_CHECK(TsmCrypto_Sha256FileW(dllFile.wstring().c_str(), fileShaW) != 0);
    TEST_CHECK(memcmp(memSha, fileShaA, 32u) == 0);
    TEST_CHECK(memcmp(memSha, fileShaW, 32u) == 0);

    // 2. CNG ECDSA P-256 keygen, sign, verify & negative tamper matrix
    unsigned char pubXY[64] = {};
    unsigned char sigRS[64] = {};
    TEST_CHECK(TsmCrypto_GenerateTestKeyAndSignSha256(memSha, pubXY, sigRS) != 0);
    TEST_CHECK(TsmCrypto_VerifyEcdsaP256Sha256(pubXY, memSha, sigRS) == 1);

    // Missing .sig sidecar -> reject
    TEST_CHECK(TsmCrypto_VerifyFileSigSidecarA(dllFile.string().c_str(), pubXY) == 0);

    // Raw 64B R||S sidecar -> pass
    TEST_CHECK(WriteAsciiFile(sigFile, std::string(reinterpret_cast<const char*>(sigRS), 64u)));
    TEST_CHECK(TsmCrypto_VerifyFileSigSidecarA(dllFile.string().c_str(), pubXY) == 1);

    // TSMSIG1\0 + 64B R||S (72B) sidecar -> pass
    std::string hdrSig("TSMSIG1\0", 8u);
    hdrSig.append(reinterpret_cast<const char*>(sigRS), 64u);
    TEST_CHECK(WriteAsciiFile(sigFile, hdrSig));
    TEST_CHECK(TsmCrypto_VerifyFileSigSidecarA(dllFile.string().c_str(), pubXY) == 1);

    // 1-bit payload tamper -> reject
    unsigned char tamperedSha[32];
    memcpy(tamperedSha, memSha, 32u);
    tamperedSha[15] ^= 0x01u;
    TEST_CHECK(TsmCrypto_VerifyEcdsaP256Sha256(pubXY, tamperedSha, sigRS) == 0);

    std::string tamperedPayload = bigPayload;
    tamperedPayload[131073] ^= 0x01;
    TEST_CHECK(WriteAsciiFile(dllFile, tamperedPayload));
    TEST_CHECK(TsmCrypto_VerifyFileSigSidecarA(dllFile.string().c_str(), pubXY) == 0);
    TEST_CHECK(WriteAsciiFile(dllFile, bigPayload));
    TEST_CHECK(TsmCrypto_VerifyFileSigSidecarA(dllFile.string().c_str(), pubXY) == 1);

    // 1-bit signature tamper in R and in S -> reject
    for (size_t idx : { static_cast<size_t>(7u), static_cast<size_t>(49u) }) {
        unsigned char badSig[64];
        memcpy(badSig, sigRS, 64u);
        badSig[idx] ^= 0x80u;
        TEST_CHECK(TsmCrypto_VerifyEcdsaP256Sha256(pubXY, memSha, badSig) == 0);
    }

    // Wrong public key -> reject
    unsigned char otherPub[64] = {};
    unsigned char otherSig[64] = {};
    TEST_CHECK(TsmCrypto_GenerateTestKeyAndSignSha256(tamperedSha, otherPub, otherSig) != 0);
    TEST_CHECK(TsmCrypto_VerifyEcdsaP256Sha256(otherPub, memSha, sigRS) == 0);
    TEST_CHECK(TsmCrypto_VerifyFileSigSidecarA(dllFile.string().c_str(), otherPub) == 0);

    // Truncated .sig (63B, 16B, 0B) -> reject
    TEST_CHECK(WriteAsciiFile(sigFile, std::string(reinterpret_cast<const char*>(sigRS), 63u)));
    TEST_CHECK(TsmCrypto_VerifyFileSigSidecarA(dllFile.string().c_str(), pubXY) == 0);
    TEST_CHECK(WriteAsciiFile(sigFile, std::string(reinterpret_cast<const char*>(sigRS), 16u)));
    TEST_CHECK(TsmCrypto_VerifyFileSigSidecarA(dllFile.string().c_str(), pubXY) == 0);
    TEST_CHECK(WriteAsciiFile(sigFile, ""));
    TEST_CHECK(TsmCrypto_VerifyFileSigSidecarA(dllFile.string().c_str(), pubXY) == 0);
    return true;
}

// ===========================================================================
// SUITE 4: RPMPMOD4 500+ Fuzz, Anti-RCE, SHA-256 & Dual-Layer Virtual .ini
// ===========================================================================

static bool SubTest_Suite4_RpmpMod4AdversarialFuzz500()
{
    ScopedDllSyncGlobalRestore restore;

    // 1. Safe plugin ID validator negative corpus
    static const char* const kEvilIds[] = {
        nullptr, "", ".", "..", "..\\evil", "../evil", "a/b", "a\\b", "C:\\x", "C:x",
        ".hidden", "trailing.", "a..b", "CON", "con", "PRN", "AUX", "NUL",
        "COM1", "COM9", "com4", "LPT1", "LPT9", "lpt2", "bad space", "semi;id",
        "comma,id", "wild*id", "quest?id", "quote\"id", "pipe|id", "lt<id", "gt>id",
        "this_plugin_identifier_is_forty_eight_chars_long"
    };
    for (const char* bad : kEvilIds) {
        TEST_CHECK(!ModSync_IsSafePluginId(bad));
    }
    for (int c = 1; c < 0x20; ++c) {
        char ctrlId[4] = { 'a', static_cast<char>(c), 'b', '\0' };
        TEST_CHECK(!ModSync_IsSafePluginId(ctrlId));
    }
    for (int c = 0x80; c <= 0xFF; ++c) {
        char hiId[4] = { 'p', static_cast<char>(c), 'q', '\0' };
        TEST_CHECK(!ModSync_IsSafePluginId(hiId));
    }
    TEST_CHECK(ModSync_IsSafePluginId("coop_probe"));
    TEST_CHECK(ModSync_IsSafePluginId("frontline-v2_1"));

    // 2. Build a valid 2-mod + 2-plugin RPMPMOD4 frame (~500 bytes)
    WireModEntry mods[2] = {};
    mods[0].id = 3100000001ULL; mods[0].itemType = WORKSHOP_ITEMTYPE_BUILDING;
    strncpy_s(mods[0].title, "Factory A", _TRUNCATE);
    mods[1].id = 3100000002ULL; mods[1].itemType = WORKSHOP_ITEMTYPE_VEHICLE;
    strncpy_s(mods[1].title, "Truck B", _TRUNCATE);

    ModSyncPluginManifestItem plugs[2] = {};
    strncpy_s(plugs[0].entry.id, "coop_probe", _TRUNCATE);
    memset(plugs[0].entry.dllSha256, 0xA1, 32u);
    plugs[0].entry.tesmioApiVersion = TSM_API_VERSION;
    const char kIni0[] = "[coop_probe]\nmultiplier=77\n";
    plugs[0].iniBytes.assign(kIni0, kIni0 + sizeof(kIni0) - 1u);
    plugs[0].entry.iniByteSize = static_cast<uint32_t>(plugs[0].iniBytes.size());

    strncpy_s(plugs[1].entry.id, "walking", _TRUNCATE);
    memset(plugs[1].entry.dllSha256, 0xB2, 32u);
    plugs[1].entry.tesmioApiVersion = TSM_API_VERSION;
    const char kIni1[] = "[walking]\nrange=450\n";
    plugs[1].iniBytes.assign(kIni1, kIni1 + sizeof(kIni1) - 1u);
    plugs[1].entry.iniByteSize = static_cast<uint32_t>(plugs[1].iniBytes.size());

    std::vector<uint8_t> validFrame;
    char err[256] = {};
    TEST_CHECK(ModSync_SerializeRpmpMod4PluginsForTest(
        MOD_PACK_HOST_ONLY, mods, 2u, plugs, 2u, validFrame, err, sizeof(err)));
    TEST_CHECK(validFrame.size() > sizeof(WireModManifestHeader) + 2u * sizeof(WirePluginEntryV4));

    WireModManifestHeader parsedHdr = {};
    std::vector<WireModEntry> parsedMods;
    std::vector<ModSyncPluginManifestItem> parsedPlugs;
    TEST_CHECK(ModSync_ParseAndValidateRpmpMod4PluginsForTest(
        validFrame.data(), validFrame.size(), &parsedHdr, &parsedMods, parsedPlugs, err, sizeof(err)));
    TEST_CHECK(parsedMods.size() == 2u && parsedPlugs.size() == 2u);

    // 3. Truncation at EVERY byte offset 0 .. validFrame.size() - 1 (~650 cases!)
    int fuzzCases = 0;
    for (size_t cut = 0u; cut < validFrame.size(); ++cut) {
        ++fuzzCases;
        TEST_CHECK(!ModSync_ParseAndValidateRpmpMod4PluginsForTest(
            validFrame.data(), cut, &parsedHdr, &parsedMods, parsedPlugs, err, sizeof(err)));
    }

    // 4. Wrong magic ("RPMPMOD3", garbage), count overflows, ini size overflows & duplicate plugin IDs
    {
        std::vector<uint8_t> badMagic = validFrame;
        memcpy(badMagic.data(), "RPMPMOD3", 8u);
        err[0] = '\0';
        TEST_CHECK(!ModSync_ParseAndValidateRpmpMod4PluginsForTest(
            badMagic.data(), badMagic.size(), &parsedHdr, &parsedMods, parsedPlugs, err, sizeof(err)));
        TEST_CHECK(strstr(err, "RPMPMOD4") != nullptr);

        memcpy(badMagic.data(), "GARBAGE!", 8u);
        TEST_CHECK(!ModSync_ParseAndValidateRpmpMod4PluginsForTest(
            badMagic.data(), badMagic.size(), &parsedHdr, &parsedMods, parsedPlugs, err, sizeof(err)));
    }
    {
        std::vector<uint8_t> tooManyPlugs = validFrame;
        auto* h = reinterpret_cast<WireModManifestHeader*>(tooManyPlugs.data());
        h->pluginCount = 33u;
        TEST_CHECK(!ModSync_ParseAndValidateRpmpMod4PluginsForTest(
            tooManyPlugs.data(), tooManyPlugs.size(), &parsedHdr, &parsedMods, parsedPlugs, err, sizeof(err)));

        h->pluginCount = 2u;
        h->modCount = 4097u;
        TEST_CHECK(!ModSync_ParseAndValidateRpmpMod4PluginsForTest(
            tooManyPlugs.data(), tooManyPlugs.size(), &parsedHdr, &parsedMods, parsedPlugs, err, sizeof(err)));
    }
    {
        ModSyncPluginManifestItem hugeIni = plugs[0];
        hugeIni.iniBytes.assign(65537u, 'x');
        hugeIni.entry.iniByteSize = 65537u;
        std::vector<uint8_t> tmpFrame;
        if (ModSync_SerializeRpmpMod4PluginsForTest(0u, nullptr, 0u, &hugeIni, 1u, tmpFrame)) {
            TEST_CHECK(!ModSync_ParseAndValidateRpmpMod4PluginsForTest(
                tmpFrame.data(), tmpFrame.size(), &parsedHdr, &parsedMods, parsedPlugs, err, sizeof(err)));
        }
    }
    {
        // Duplicate case-insensitive plugin IDs ("coop_probe" and "COOP_PROBE")
        ModSyncPluginManifestItem dup[2] = { plugs[0], plugs[0] };
        strncpy_s(dup[1].entry.id, "COOP_PROBE", _TRUNCATE);
        std::vector<uint8_t> dupFrame;
        if (ModSync_SerializeRpmpMod4PluginsForTest(0u, nullptr, 0u, dup, 2u, dupFrame)) {
            TEST_CHECK(!ModSync_ParseAndValidateRpmpMod4PluginsForTest(
                dupFrame.data(), dupFrame.size(), &parsedHdr, &parsedMods, parsedPlugs, err, sizeof(err)));
        }
    }

    // 5. 150 deterministic header/entry mutation fuzz cases
    uint32_t seed = 0x9E3779B9u;
    for (int iter = 0; iter < 150; ++iter) {
        ++fuzzCases;
        seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
        std::vector<uint8_t> mut = validFrame;
        const size_t pos = seed % mut.size();
        mut[pos] ^= static_cast<uint8_t>((seed >> 8) | 1u);
        // Must never crash or read OOB under ASan regardless of arbitrary byte corruption
        (void)ModSync_ParseAndValidateRpmpMod4PluginsForTest(
            mut.data(), mut.size(), &parsedHdr, &parsedMods, parsedPlugs, err, sizeof(err));
    }
    TEST_CHECK(fuzzCases >= 500);
    return true;
}

static bool SubTest_Suite4_AntiRceSha256AndRealCoopProbeVirtualIni()
{
    ScopedDllSyncGlobalRestore restore;
    ScopedTempBaseDir tmp("s4_vfs");

    const std::filesystem::path coopSrc = ResolveTestProbeDllPath("coop_probe.dll");
    const std::filesystem::path bbSrc   = ResolveTestProbeDllPath("blackbox_probe.dll");
    TEST_CHECK(std::filesystem::is_regular_file(coopSrc));
    TEST_CHECK(std::filesystem::is_regular_file(bbSrc));

    const std::filesystem::path cliCoopDll = tmp.pluginsDir / "coop_probe.dll";
    const std::filesystem::path cliCoopIni = tmp.pluginsDir / "coop_probe.ini";
    const std::filesystem::path cliBbDll   = tmp.pluginsDir / "blackbox_probe.dll";
    const std::filesystem::path cliBbIni   = tmp.pluginsDir / "blackbox_probe.ini";

    std::filesystem::copy_file(coopSrc, cliCoopDll, std::filesystem::copy_options::overwrite_existing);
    std::filesystem::copy_file(bbSrc, cliBbDll, std::filesystem::copy_options::overwrite_existing);
    TEST_CHECK(WriteAsciiFile(cliCoopIni, "[coop_probe]\nmultiplier = 13\nhook_engine = 0\n"));
    TEST_CHECK(WriteAsciiFile(cliBbIni, "[blackbox_probe]\npatch_byte = 144\nhook_engine = 0\n"));
    TEST_CHECK(WriteAsciiFile(tmp.root / "tesmioloader.ini",
                              "[tesmioloader]\nplugins=1\nversion_check=0\nmenu_patch=0\n\n"
                              "[plugins]\ncoop_probe=1\nblackbox_probe=1\n"));

    unsigned char coopSha[32] = {};
    TEST_CHECK(TsmCrypto_Sha256FileA(cliCoopDll.string().c_str(), coopSha) != 0);

    // 1. Tampered Workshop-downloaded DLL SHA-256 rejection + exact match acceptance
    const std::filesystem::path wsFolder = tmp.root / "workshop_mod_123";
    const std::filesystem::path wsDll    = wsFolder / "coop_probe.dll";
    std::filesystem::create_directories(wsFolder);
    std::filesystem::copy_file(coopSrc, wsDll, std::filesystem::copy_options::overwrite_existing);
    char resolvedWsDll[MAX_PATH] = {};
    char err[256] = {};
    TEST_CHECK(ModSync_VerifyWorkshopPluginDllSha256(
        wsFolder.string().c_str(), "coop_probe", coopSha, resolvedWsDll, sizeof(resolvedWsDll), err, sizeof(err)));
    unsigned char wrongSha[32];
    memcpy(wrongSha, coopSha, 32u);
    wrongSha[0] ^= 0xFFu;
    TEST_CHECK(!ModSync_VerifyWorkshopPluginDllSha256(
        wsFolder.string().c_str(), "coop_probe", wrongSha, resolvedWsDll, sizeof(resolvedWsDll), err, sizeof(err)));

    // 2. Generated workshop_wip whitelist
    ModSync_ClearAllowedGeneratedWipFolders();
    TEST_CHECK(!ModSync_IsGeneratedWipFolderAllowed("tesmio_gen_buildings"));
    TEST_CHECK(ModSync_RegisterAllowedGeneratedWipFolder("tesmio_gen_buildings"));
    TEST_CHECK(ModSync_IsGeneratedWipFolderAllowed("tesmio_gen_buildings"));
    TEST_CHECK(!ModSync_IsGeneratedWipFolderAllowed("untrusted_wip_pack"));
    ModSync_ClearAllowedGeneratedWipFolders();
    TEST_CHECK(!ModSync_IsGeneratedWipFolderAllowed("tesmio_gen_buildings"));

    // 3. Real tesmioloader.dll + coop_probe.dll + blackbox_probe.dll session lifecycle & virtual .ini
    ScopedExecCodeArena arena(16384u);
    ScopedTesmioLoaderRuntime loader;
    // Declared after `loader` so it runs first: ModSync must end its session and drop cached
    // tesmioloader service pointers BEFORE tesmioloader.dll is unloaded.
    ScopedDllSyncGlobalRestore rebindBeforeLoaderUnload;
    TEST_CHECK(loader.Load());
    TEST_CHECK(loader.Init(tmp.root, arena.base, arena.size));
    const TsmHost* host = loader.getHost();
    TEST_CHECK(host != nullptr);
    ModSync_Bind(host);

    const auto* pmV2 = static_cast<const TsmPluginManagerApiV2*>(
        host->consume(TSM_SERVICE_PLUGINS_V2, TSM_PLUGINS_V2_VERSION));
    TEST_CHECK(pmV2 != nullptr);

    TsmPluginExtInfo coopExt = {};
    TsmPluginExtInfo bbExt   = {};
    TEST_CHECK(FindExtPluginById(pmV2, "coop_probe", &coopExt));
    TEST_CHECK(FindExtPluginById(pmV2, "blackbox_probe", &bbExt));
    TEST_CHECK(coopExt.effectiveEnabled == 1 && bbExt.effectiveEnabled == 1);

    HMODULE hCoop = reinterpret_cast<HMODULE>(const_cast<void*>(coopExt.moduleBase));
    const auto getSnap = reinterpret_cast<CoopProbeGetDiagSnapshotFn>(
        GetProcAddress(hCoop, "CoopProbe_GetDiagSnapshot"));
    TEST_CHECK(getSnap != nullptr);

    CoopProbeDiagSnapshot snapBefore = {};
    snapBefore.structSize = sizeof(snapBefore);
    TEST_CHECK(getSnap(&snapBefore) != 0);
    TEST_CHECK(snapBefore.iniHostConfigVal == 13);
    TEST_CHECK(snapBefore.iniCreateFileAVal == 13);
    TEST_CHECK(snapBefore.iniCreateFileWVal == 13);
    TEST_CHECK(snapBefore.iniFopenVal == 13);
    TEST_CHECK(snapBefore.iniAbsCreateFileAVal == 13);
    TEST_CHECK(snapBefore.iniProfileApiVal == 13);

    // 3a. Local SHA-256 mismatch -> REJECT
    ModSyncPluginManifestItem reqItem = {};
    strncpy_s(reqItem.entry.id, "coop_probe", _TRUNCATE);
    memcpy(reqItem.entry.dllSha256, wrongSha, 32u);
    reqItem.entry.tesmioApiVersion = TSM_API_VERSION;
    err[0] = '\0';
    TEST_CHECK(ModSync_VerifyClientPluginManifestForTest(
        &reqItem, 1u, tmp.root.string().c_str(), err, sizeof(err), false) == MOD_SYNC_CLIENT_ERROR);
    TEST_CHECK(err[0] != '\0');

    // 3b. Missing unsubscribed workshopFileId == 0 DLL -> Anti-RCE REJECT (0 raw DLL bytes accepted!)
    ModSyncPluginManifestItem missingLocal = {};
    strncpy_s(missingLocal.entry.id, "unsubscribed_secret_mod", _TRUNCATE);
    memset(missingLocal.entry.dllSha256, 0xCC, 32u);
    missingLocal.entry.workshopFileId = 0ULL;
    missingLocal.entry.tesmioApiVersion = TSM_API_VERSION;
    err[0] = '\0';
    TEST_CHECK(ModSync_VerifyClientPluginManifestForTest(
        &missingLocal, 1u, tmp.root.string().c_str(), err, sizeof(err), false) == MOD_SYNC_CLIENT_ERROR);
    TEST_CHECK(strstr(err, "unsubscribed_secret_mod") != nullptr);

    // 3c. Matching SHA-256 + Host's multiplier=77 .ini + disabling extra Client blackbox_probe!
    memcpy(reqItem.entry.dllSha256, coopSha, 32u);
    const char kHostIni[] = "[coop_probe]\nmultiplier = 77\nhook_engine = 0\n";
    reqItem.iniBytes.assign(kHostIni, kHostIni + sizeof(kHostIni) - 1u);
    reqItem.entry.iniByteSize = static_cast<uint32_t>(reqItem.iniBytes.size());
    TEST_CHECK(ModSync_VerifyClientPluginManifestForTest(
        &reqItem, 1u, tmp.root.string().c_str(), err, sizeof(err), true) == MOD_SYNC_CLIENT_OK);

    CoopProbeDiagSnapshot snapSession = {};
    snapSession.structSize = sizeof(snapSession);
    TEST_CHECK(getSnap(&snapSession) != 0);
    TEST_CHECK(snapSession.iniHostConfigVal == 77);
    TEST_CHECK(snapSession.iniCreateFileAVal == 77);
    TEST_CHECK(snapSession.iniCreateFileWVal == 77);
    TEST_CHECK(snapSession.iniFopenVal == 77);
    TEST_CHECK(snapSession.iniAbsCreateFileAVal == 77);
    TEST_CHECK(snapSession.iniProfileApiVal == 77);

    // Client's on-disk plugins\coop_probe.ini MUST still hold 13!
    std::string onDiskText;
    TEST_CHECK(ReadWholeFileBytes(cliCoopIni, onDiskText));
    TEST_CHECK(onDiskText.find("multiplier = 13") != std::string::npos);
    TEST_CHECK(onDiskText.find("77") == std::string::npos);

    // Extra Client plugin blackbox_probe MUST be disabled during session!
    TEST_CHECK(FindExtPluginById(pmV2, "blackbox_probe", &bbExt));
    TEST_CHECK(bbExt.effectiveEnabled == 0 && bbExt.localEnabled == 1);

    // EndSession -> restores Client's disk multiplier=13 and re-enables blackbox_probe!
    ModSync_EndSession();
    (void)pmV2->reloadActiveSessionPlugins();

    CoopProbeDiagSnapshot snapRestored = {};
    snapRestored.structSize = sizeof(snapRestored);
    TEST_CHECK(getSnap(&snapRestored) != 0);
    TEST_CHECK(snapRestored.iniHostConfigVal == 13);
    TEST_CHECK(snapRestored.iniCreateFileAVal == 13);
    TEST_CHECK(snapRestored.iniCreateFileWVal == 13);
    TEST_CHECK(snapRestored.iniFopenVal == 13);
    TEST_CHECK(snapRestored.iniAbsCreateFileAVal == 13);
    TEST_CHECK(snapRestored.iniProfileApiVal == 13);

    TEST_CHECK(FindExtPluginById(pmV2, "blackbox_probe", &bbExt));
    TEST_CHECK(bbExt.effectiveEnabled == 1);
    return true;
}

// ===========================================================================
// SUITE 5: IAT Determinism-Sandbox Across ASLR Bases & Zero SiteRand Drift
// ===========================================================================

static bool RunAslrShiftedBlackboxSandboxTicks(const std::filesystem::path& baseDir,
                                               uint64_t seed,
                                               size_t tickCount,
                                               std::vector<BlackboxSandboxSample>& outSamples,
                                               uintptr_t* outModBase,
                                               size_t* outModSize)
{
    ScopedExecCodeArena arena(16384u);
    ScopedTesmioLoaderRuntime loader;
    if (!loader.Load() || !loader.Init(baseDir, arena.base, arena.size)) return false;
    const TsmHost* host = loader.getHost();
    if (!host) return false;
    if (!Determinism_BindSandboxToHost(host)) return false;

    const auto* pmV2 = static_cast<const TsmPluginManagerApiV2*>(
        host->consume(TSM_SERVICE_PLUGINS_V2, TSM_PLUGINS_V2_VERSION));
    TsmPluginExtInfo bbExt = {};
    if (!FindExtPluginById(pmV2, "blackbox_probe", &bbExt) || !bbExt.moduleBase) return false;
    *outModBase = reinterpret_cast<uintptr_t>(bbExt.moduleBase);
    *outModSize = bbExt.moduleSize;

    HMODULE hBb = reinterpret_cast<HMODULE>(const_cast<void*>(bbExt.moduleBase));
    const auto sampleFn = reinterpret_cast<BlackboxProbeSampleAllSandboxApisFn>(
        GetProcAddress(hBb, "BlackboxProbe_SampleAllSandboxApis"));
    if (!sampleFn) return false;

    Determinism_SetActiveForTest(true);
    Determinism_SetSeedForTest(seed);
    Determinism_SetSimRngWindowForTest(GetCurrentThreadId(), true, false, false, 0);

    outSamples.resize(tickCount);
    for (size_t t = 0u; t < tickCount; ++t) {
        Determinism_SetStepCountForTest(static_cast<unsigned long long>(t));
        memset(&outSamples[t], 0, sizeof(BlackboxSandboxSample));
        if (sampleFn(&outSamples[t]) == 0) return false;
    }

    Determinism_SetSimRngWindowForTest(0, false, false, false, 0);
    Determinism_SetActiveForTest(false);
    return true;
}

static bool SubTest_Suite5_AslrInvarianceEngineIsolationAndOutsideWindow()
{
    ScopedDllSyncGlobalRestore restore;
    const std::filesystem::path bbSrc = ResolveTestProbeDllPath("blackbox_probe.dll");
    TEST_CHECK(std::filesystem::is_regular_file(bbSrc));

    ScopedTempBaseDir dirA("s5_aslr_a");
    ScopedTempBaseDir dirB("s5_aslr_b");
    for (const ScopedTempBaseDir* d : { &dirA, &dirB }) {
        std::filesystem::copy_file(bbSrc, d->pluginsDir / "blackbox_probe.dll",
                                   std::filesystem::copy_options::overwrite_existing);
        TEST_CHECK(WriteAsciiFile(d->pluginsDir / "blackbox_probe.ini",
                                  "[blackbox_probe]\npatch_byte = 144\nhook_engine = 0\n"));
        TEST_CHECK(WriteAsciiFile(d->root / "tesmioloader.ini",
                                  "[tesmioloader]\nplugins=1\nversion_check=0\nmenu_patch=0\n\n"
                                  "[plugins]\nblackbox_probe=1\n"));
    }

    // 1. Run 1,000 ticks at virtual base address A, then pin baseA with VirtualAlloc(MEM_RESERVE)
    //    so Windows loader MUST relocate blackbox_probe.dll to a different virtual baseB != baseA!
    constexpr uint64_t kSeed = 0xD115EC00A512BEEFULL;
    constexpr size_t   kTicks = 1000u;
    std::vector<BlackboxSandboxSample> samplesA;
    std::vector<BlackboxSandboxSample> samplesB;
    uintptr_t baseA = 0u;
    size_t    sizeA = 0u;
    uintptr_t baseB = 0u;
    size_t    sizeB = 0u;

    TEST_CHECK(RunAslrShiftedBlackboxSandboxTicks(dirA.root, kSeed, kTicks, samplesA, &baseA, &sizeA));
    TEST_CHECK(baseA != 0u && sizeA > 0u);

    void* blocker = VirtualAlloc(reinterpret_cast<void*>(baseA), sizeA, MEM_RESERVE, PAGE_NOACCESS);
    const bool okB = RunAslrShiftedBlackboxSandboxTicks(dirB.root, kSeed, kTicks, samplesB, &baseB, &sizeB);
    if (blocker) {
        VirtualFree(blocker, 0u, MEM_RELEASE);
    }
    TEST_CHECK(okB);
    TEST_CHECK(baseB != 0u && baseA != baseB);
    TEST_CHECK(samplesA.size() == kTicks && samplesB.size() == kTicks);
    TEST_CHECK(memcmp(samplesA.data(), samplesB.data(), kTicks * sizeof(BlackboxSandboxSample)) == 0);

    // Also confirm simultaneous dual-load of two copies (`bb_aslr_a.dll` & `bb_aslr_b.dll`) at different bases
    // and check outside-sim-window real entropy + advancing QPC!
    ScopedTempBaseDir dirDual("s5_dual");
    std::filesystem::copy_file(bbSrc, dirDual.pluginsDir / "bb_aslr_a.dll",
                               std::filesystem::copy_options::overwrite_existing);
    std::filesystem::copy_file(bbSrc, dirDual.pluginsDir / "bb_aslr_b.dll",
                               std::filesystem::copy_options::overwrite_existing);
    TEST_CHECK(WriteAsciiFile(dirDual.root / "tesmioloader.ini",
                              "[tesmioloader]\nplugins=1\nversion_check=0\nmenu_patch=0\n\n"
                              "[plugins]\nbb_aslr_a=1\nbb_aslr_b=1\n"));
    ScopedExecCodeArena arena(16384u);
    ScopedTesmioLoaderRuntime loader;
    TEST_CHECK(loader.Load() && loader.Init(dirDual.root, arena.base, arena.size));
    const TsmHost* host = loader.getHost();
    TEST_CHECK(Determinism_BindSandboxToHost(host));
    const auto* pmV2 = static_cast<const TsmPluginManagerApiV2*>(
        host->consume(TSM_SERVICE_PLUGINS_V2, TSM_PLUGINS_V2_VERSION));
    TsmPluginExtInfo extA = {}, extB = {};
    TEST_CHECK(FindExtPluginById(pmV2, "bb_aslr_a", &extA));
    TEST_CHECK(FindExtPluginById(pmV2, "bb_aslr_b", &extB));
    TEST_CHECK(extA.moduleBase != nullptr && extB.moduleBase != nullptr && extA.moduleBase != extB.moduleBase);

    const auto sampleDualA = reinterpret_cast<BlackboxProbeSampleAllSandboxApisFn>(
        GetProcAddress(reinterpret_cast<HMODULE>(const_cast<void*>(extA.moduleBase)),
                       "BlackboxProbe_SampleAllSandboxApis"));
    const auto sampleDualB = reinterpret_cast<BlackboxProbeSampleAllSandboxApisFn>(
        GetProcAddress(reinterpret_cast<HMODULE>(const_cast<void*>(extB.moduleBase)),
                       "BlackboxProbe_SampleAllSandboxApis"));
    TEST_CHECK(sampleDualA != nullptr && sampleDualB != nullptr);

    // Simultaneous in-process dual-ASLR 1,000-tick bit-equality check (bb_aslr_a vs bb_aslr_b):
    {
        std::vector<BlackboxSandboxSample> simDualA(kTicks), simDualB(kTicks);
        Determinism_SetActiveForTest(true);
        Determinism_SetSeedForTest(kSeed);
        Determinism_SetSimRngWindowForTest(GetCurrentThreadId(), true, false, false, 0);
        for (size_t t = 0u; t < kTicks; ++t) {
            Determinism_SetStepCountForTest(static_cast<unsigned long long>(t));
            TEST_CHECK(sampleDualA(&simDualA[t]) != 0);
        }
        Determinism_SetSeedForTest(kSeed);
        Determinism_SetSimRngWindowForTest(GetCurrentThreadId(), true, false, false, 0);
        for (size_t t = 0u; t < kTicks; ++t) {
            Determinism_SetStepCountForTest(static_cast<unsigned long long>(t));
            TEST_CHECK(sampleDualB(&simDualB[t]) != 0);
        }
        TEST_CHECK(memcmp(simDualA.data(), simDualB.data(), kTicks * sizeof(BlackboxSandboxSample)) == 0);
    }

    // 2. Zero Engine SiteRand Drift Proof: 500 engine SiteRand draws across 5 RVAs vs 20,000+ plugin RNG draws!
    static const unsigned kEngineRvas[5] = { 0x155700u, 0x243200u, 0x32AF10u, 0x6BDEE0u, 0x87BE20u };
    std::vector<int> baselineEngineDraws(500u, 0);
    Determinism_SetActiveForTest(true);
    Determinism_SetSeedForTest(0x778899AABBCCDDEEULL);
    Determinism_SetSimRngWindowForTest(GetCurrentThreadId(), true, false, false, 0);
    for (size_t i = 0u; i < 500u; ++i) {
        baselineEngineDraws[i] = Determinism_RuntimeSiteRandForTest(kEngineRvas[i % 5u]);
    }

    Determinism_SetSeedForTest(0x778899AABBCCDDEEULL);
    Determinism_SetSimRngWindowForTest(GetCurrentThreadId(), true, false, false, 0);
    BlackboxSandboxSample scratch = {};
    int totalPluginCalls = 0;
    for (size_t i = 0u; i < 500u; ++i) {
        for (int p = 0; p < 10; ++p) {
            TEST_CHECK(sampleDualA(&scratch) != 0); // 4 RNG draws per call => 40 RNG draws per i => 20,000 draws!
            (void)Determinism_PluginSiteRand(0x12345678ULL, static_cast<uint32_t>(p));
            totalPluginCalls += 5;
        }
        const int drawWithPluginNoise = Determinism_RuntimeSiteRandForTest(kEngineRvas[i % 5u]);
        TEST_CHECK(drawWithPluginNoise == baselineEngineDraws[i]);
    }
    TEST_CHECK(totalPluginCalls >= 20000);

    // 3. Outside sim window: real OS BCryptGenRandom entropy & monotonic real QPC advancement
    Determinism_SetSimRngWindowForTest(0, false, false, false, 0);
    Determinism_SetActiveForTest(false);
    BlackboxSandboxSample out1 = {}, out2 = {}, out3 = {};
    TEST_CHECK(sampleDualA(&out1) != 0);
    Sleep(2);
    TEST_CHECK(sampleDualA(&out2) != 0);
    TEST_CHECK(sampleDualA(&out3) != 0);
    TEST_CHECK(out2.qpc > out1.qpc);
    // At least one of two consecutive 32-bit OS CSPRNG draws must differ (p_collision = 2^-64):
    TEST_CHECK(out1.bcryptU32 != out2.bcryptU32 || out2.bcryptU32 != out3.bcryptU32);
    return true;
}

// ===========================================================================
// SUITE 6: Tier-2 Co-op SDK, TwoStates Policies, SaveDelta & Desync Attribution
// ===========================================================================

struct CapturedDiagLogs {
    std::vector<std::string> lines;
    static void Sink(const char* category, const char* body, void* ctx)
    {
        auto* self = static_cast<CapturedDiagLogs*>(ctx);
        if (!self) return;
        std::string entry = category ? category : "";
        entry += ": ";
        entry += body ? body : "";
        self->lines.push_back(entry);
    }
    bool Contains(const char* needle) const
    {
        for (const std::string& s : lines) {
            if (s.find(needle) != std::string::npos) return true;
        }
        return false;
    }
};

static bool SubTest_Suite6_CoopSdkTwoStatesSaveDeltaAndAttribution()
{
    ScopedDllSyncGlobalRestore restore;
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();

    ScopedTempBaseDir tmp("s6_sdk");
    const std::filesystem::path coopSrc = ResolveTestProbeDllPath("coop_probe.dll");
    const std::filesystem::path bbSrc   = ResolveTestProbeDllPath("blackbox_probe.dll");
    TEST_CHECK(std::filesystem::is_regular_file(coopSrc));
    TEST_CHECK(std::filesystem::is_regular_file(bbSrc));

    std::filesystem::copy_file(coopSrc, tmp.pluginsDir / "coop_probe.dll",
                               std::filesystem::copy_options::overwrite_existing);
    std::filesystem::copy_file(bbSrc, tmp.pluginsDir / "blackbox_probe.dll",
                               std::filesystem::copy_options::overwrite_existing);
    TEST_CHECK(WriteAsciiFile(tmp.pluginsDir / "coop_probe.ini",
                              "[coop_probe]\nmultiplier = 77\nhook_engine = 0\n"));
    TEST_CHECK(WriteAsciiFile(tmp.pluginsDir / "blackbox_probe.ini",
                              "[blackbox_probe]\npatch_byte = 144\nhook_engine = 0\n"));
    TEST_CHECK(WriteAsciiFile(tmp.root / "tesmioloader.ini",
                              "[tesmioloader]\nplugins=1\nversion_check=0\nmenu_patch=0\n\n"
                              "[plugins]\ncoop_probe=1\nblackbox_probe=1\n"));

    ScopedExecCodeArena arena(16384u);
    ScopedTesmioLoaderRuntime loader;
    // Declared after `loader` so it runs first: ModSync/CoopPluginSync must end their session and
    // drop cached tesmioloader service pointers BEFORE tesmioloader.dll is unloaded.
    ScopedDllSyncGlobalRestore rebindBeforeLoaderUnload;
    TEST_CHECK(loader.Load() && loader.Init(tmp.root, arena.base, arena.size));
    const TsmHost* loaderHost = loader.getHost();
    TEST_CHECK(loaderHost != nullptr);

    // Provide TSM_SERVICE_COOP_SYNC into loaderHost while keeping g_mockHost (16 MB world) bound for TwoStates/World!
    TEST_CHECK(Determinism_BindSandboxToHost(loaderHost));
    TEST_CHECK(CoopPluginSync_ProvideService(loaderHost));
    CoopPluginSync_Bind(&g_mockHost);
    ModSync_Bind(loaderHost);
    TwoStates_Bind(&g_mockHost);
    StateHash_Bind(&g_mockHost);
    Commands_Bind(&g_mockHost);

    const auto* pmV2 = static_cast<const TsmPluginManagerApiV2*>(
        loaderHost->consume(TSM_SERVICE_PLUGINS_V2, TSM_PLUGINS_V2_VERSION));
    TEST_CHECK(pmV2 != nullptr);

    TsmPluginExtInfo coopExt = {}, bbExt = {};
    TEST_CHECK(FindExtPluginById(pmV2, "coop_probe", &coopExt));
    TEST_CHECK(FindExtPluginById(pmV2, "blackbox_probe", &bbExt));

    HMODULE hCoop = reinterpret_cast<HMODULE>(const_cast<void*>(coopExt.moduleBase));
    HMODULE hBb   = reinterpret_cast<HMODULE>(const_cast<void*>(bbExt.moduleBase));
    if (!hCoop || !hBb) {
        TEST_CHECK(hCoop != nullptr && hBb != nullptr);
        return false;
    }
    const auto bindCoop  = reinterpret_cast<CoopProbeBindCoopSyncNowFn>(GetProcAddress(hCoop, "CoopProbe_BindCoopSyncNow"));
    const auto getSnap   = reinterpret_cast<CoopProbeGetDiagSnapshotFn>(GetProcAddress(hCoop, "CoopProbe_GetDiagSnapshot"));
    const auto trigCmd   = reinterpret_cast<CoopProbeTriggerCommandFn>(GetProcAddress(hCoop, "CoopProbe_TriggerCommand"));
    const auto setDiverg = reinterpret_cast<CoopProbeSetDeliberateHashDivergenceFn>(
        GetProcAddress(hCoop, "CoopProbe_SetDeliberateHashDivergence"));
    const auto getBbSnap = reinterpret_cast<BlackboxProbeGetDiagSnapshotFn>(
        GetProcAddress(hBb, "BlackboxProbe_GetDiagSnapshot"));
    TEST_CHECK(bindCoop && getSnap && trigCmd && setDiverg && getBbSnap);
    TEST_CHECK(bindCoop() == 1);
    TEST_CHECK(CoopPluginSync_IsPluginRegistered("coop_probe"));

    // 1. Singleplayer immediate execution (COMMANDS_OFF / isCoopSessionActive == 0)
    Commands_SetSession(COMMANDS_OFF);
    Determinism_SetActiveForTest(false);
    CoopPluginSync_NotifySessionReset(0x1122334455667788ULL, false, 0);
    CoopProbeDiagSnapshot snap = {};
    snap.structSize = sizeof(snap);
    TEST_CHECK(getSnap(&snap) != 0 && snap.appliedCmdCount == 0u && snap.resetCount >= 1);
    TEST_CHECK(trigCmd(COOP_PROBE_CMD_ACCUMULATE, 42, 7u, nullptr) != 0);
    TEST_CHECK(getSnap(&snap) != 0 && snap.appliedCmdCount == 1u);

    // 2. Co-op LS_CMD_PLUGIN_OPAQUE tick-boundary execution + >4096B & unknown-plugin rejection
    const TsmCoopSyncApi_v1* coopApi = CoopPluginSync_GetApi();
    TEST_CHECK(coopApi != nullptr);
    Commands_SetSession(COMMANDS_HOST);
    Determinism_SetActiveForTest(true);
    Determinism_SetSeedForTest(0x55AA55AA12345678ULL);
    CoopPluginSync_NotifySessionReset(0x55AA55AA12345678ULL, true, 0);
    TEST_CHECK(getSnap(&snap) != 0 && snap.appliedCmdCount == 0u);

    // Oversized payload (> 4096 B) and unregistered plugin must fail immediately
    std::vector<uint8_t> oversized(TSM_COOP_MAX_CMD_PAYLOAD + 1u, 0x5Au);
    TEST_CHECK(coopApi->sendCommand("coop_probe", 1u, oversized.data(),
                                    static_cast<unsigned>(oversized.size()), nullptr) == 0);
    int dummyPayload = 1;
    TEST_CHECK(coopApi->sendCommand("nonexistent_plugin", 1u, &dummyPayload, sizeof(dummyPayload), nullptr) == 0);

    // Queue command during frame -> MUST NOT apply until Commands_Boundary!
    TEST_CHECK(trigCmd(COOP_PROBE_CMD_ACCUMULATE, 125, 11u, nullptr) != 0);
    TEST_CHECK(getSnap(&snap) != 0 && snap.appliedCmdCount == 0u);
    Commands_Boundary(1ULL);
    TEST_CHECK(getSnap(&snap) != 0 && snap.appliedCmdCount == 1u);

    // 3. Mode=1 TwoStates: HOST_ONLY, CHECK_TERRITORY (West x<0 vs East x>0), CHARGE_TREASURY
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    *(int32_t*)(world + MONEY_NOCOST_OFFSET) = 0;
    const double startRub[2] = { 10000.0, 8000.0 };
    const double startUsd[2] = { 5000.0, 4000.0 };
    TwoStates_SetMode(COOP_MODE_TWO_STATES);
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, startRub, startUsd);
    *(double*)(world + MONEY_RUB_OFFSET) = startRub[0];
    *(double*)(world + MONEY_USD_OFFSET) = startUsd[0];

    uint64_t coopIdHash = 0ULL;
    char normBuf[48] = {};
    TEST_CHECK(CoopPluginSync_ParseAndHashPluginId("coop_probe", normBuf, &coopIdHash));

    auto buildOpaquePacket = [&](int32_t role, int32_t stateIdx, unsigned flags,
                                 float wx, float wz, double rub, double usd, int delta) {
        std::vector<uint8_t> pkt(sizeof(LsPluginOpaqueHeader) + sizeof(CoopProbeCmdPayload), 0u);
        LsPluginOpaqueHeader hdr = {};
        hdr.pluginIdHash   = coopIdHash;
        hdr.cmdId          = COOP_PROBE_CMD_ACCUMULATE;
        hdr.flags          = static_cast<uint16_t>(flags);
        hdr.senderRole     = role;
        hdr.senderStateIdx = stateIdx;
        hdr.worldX         = wx;
        hdr.worldZ         = wz;
        hdr.costRub        = rub;
        hdr.costUsd        = usd;
        hdr.payloadLen     = sizeof(CoopProbeCmdPayload);
        CoopProbeCmdPayload body = { delta, 33u };
        memcpy(pkt.data(), &hdr, sizeof(hdr));
        memcpy(pkt.data() + sizeof(hdr), &body, sizeof(body));
        return pkt;
    };

    // Anti-spoof: remote Client packet spoofing senderRole=0 / senderStateIdx=0 is rewritten to (1, 1)
    {
        auto spoofPkt = buildOpaquePacket(0, 0, TSM_COOP_CMD_HOST_ONLY, 0.0f, 0.0f, 0.0, 0.0, 50);
        TEST_CHECK(CoopPluginSync_SanitizeRemoteOpaqueCommand(spoofPkt.data(), spoofPkt.size(), 2));
        TEST_CHECK(!CoopPluginSync_ApplyOpaqueCommand(spoofPkt.data(), spoofPkt.size(), 2));
    }
    // HOST_ONLY: Host allowed, Client rejected
    {
        auto hostPkt = buildOpaquePacket(0, 0, TSM_COOP_CMD_HOST_ONLY, 0.0f, 0.0f, 0.0, 0.0, 50);
        TEST_CHECK(CoopPluginSync_ApplyOpaqueCommand(hostPkt.data(), hostPkt.size(), 1));
        TEST_CHECK(getSnap(&snap) != 0 && snap.appliedCmdCount == 2u);
    }
    // CHECK_TERRITORY: West (owner 1) allowed at x=-1000 & rejected at x=+1000; East (owner 2) symmetric
    {
        auto westOnWest = buildOpaquePacket(0, 0, TSM_COOP_CMD_CHECK_TERRITORY, -1000.0f, 0.0f, 0.0, 0.0, 10);
        auto westOnEast = buildOpaquePacket(0, 0, TSM_COOP_CMD_CHECK_TERRITORY, +1000.0f, 0.0f, 0.0, 0.0, 10);
        auto eastOnEast = buildOpaquePacket(1, 1, TSM_COOP_CMD_CHECK_TERRITORY, +1000.0f, 0.0f, 0.0, 0.0, 20);
        auto eastOnWest = buildOpaquePacket(1, 1, TSM_COOP_CMD_CHECK_TERRITORY, -1000.0f, 0.0f, 0.0, 0.0, 20);
        TEST_CHECK(CoopPluginSync_ApplyOpaqueCommand(westOnWest.data(), westOnWest.size(), 1));
        TEST_CHECK(!CoopPluginSync_ApplyOpaqueCommand(westOnEast.data(), westOnEast.size(), 1));
        TEST_CHECK(CoopPluginSync_ApplyOpaqueCommand(eastOnEast.data(), eastOnEast.size(), 2));
        TEST_CHECK(!CoopPluginSync_ApplyOpaqueCommand(eastOnWest.data(), eastOnWest.size(), 2));
        TEST_CHECK(getSnap(&snap) != 0 && snap.appliedCmdCount == 4u);
    }
    // CHARGE_TREASURY: insufficient funds rejected with 0 mutation; sufficient funds deduct East ONLY!
    {
        auto eastTooExpensive = buildOpaquePacket(1, 1, TSM_COOP_CMD_CHARGE_TREASURY, 0.0f, 0.0f, 50000.0, 0.0, 99);
        TEST_CHECK(!CoopPluginSync_ApplyOpaqueCommand(eastTooExpensive.data(), eastTooExpensive.size(), 2));
        TEST_CHECK(getSnap(&snap) != 0 && snap.appliedCmdCount == 4u);
        TEST_CHECK_NEAR(TwoStates_GetRubles(1), 10000.0, 1e-3);
        TEST_CHECK_NEAR(TwoStates_GetRubles(2), 8000.0, 1e-3);

        auto eastChargeOk = buildOpaquePacket(1, 1, TSM_COOP_CMD_CHARGE_TREASURY, 0.0f, 0.0f, 1500.0, 250.0, 77);
        TEST_CHECK(CoopPluginSync_ApplyOpaqueCommand(eastChargeOk.data(), eastChargeOk.size(), 2));
        TEST_CHECK(getSnap(&snap) != 0 && snap.appliedCmdCount == 5u && snap.lastSenderStateIdx == 1);
        TEST_CHECK_NEAR(TwoStates_GetRubles(1), 10000.0, 1e-3);
        TEST_CHECK_NEAR(TwoStates_GetDollars(1), 5000.0, 1e-3);
        TEST_CHECK_NEAR(TwoStates_GetRubles(2), 6500.0, 1e-3);
        TEST_CHECK_NEAR(TwoStates_GetDollars(2), 3750.0, 1e-3);
    }

    // 4. tesmio_plugins_state.bin (RPMPPLG1) -> SaveZip & SaveDelta -> load roundtrip + CRC32/netVer checks
    const std::filesystem::path hostSaveDir = tmp.root / "host_save";
    const std::filesystem::path cliBaseDir  = tmp.root / "cli_backup";
    const std::filesystem::path cliDestDir  = tmp.root / "cli_dest";
    const std::filesystem::path coldZip     = tmp.root / "cold.zip";
    const std::filesystem::path deltaZip    = tmp.root / "delta.zip";
    TEST_CHECK(WriteAsciiFile(hostSaveDir / "header.bin", std::string(1024u, 'H')));
    TEST_CHECK(CoopPluginSync_SaveToDir(hostSaveDir.string().c_str()));
    TEST_CHECK(CoopPluginSync_HasSavedStateInDir(hostSaveDir.string().c_str()));

    // Cold SaveZip roundtrip into cliBaseDir
    TEST_CHECK(ZipSaveDirectory(hostSaveDir.string().c_str(), coldZip.string().c_str()));
    TEST_CHECK(UnzipToDirectory(coldZip.string().c_str(), cliBaseDir.string().c_str()));
    TEST_CHECK(CoopPluginSync_HasSavedStateInDir(cliBaseDir.string().c_str()));

    // Mutate plugin state on Host, re-save, and transfer via warm SaveDelta!
    auto hostPostSaveCmd = buildOpaquePacket(0, 0, TSM_COOP_CMD_DEFAULT, 0.0f, 0.0f, 0.0, 0.0, 888);
    TEST_CHECK(CoopPluginSync_ApplyOpaqueCommand(hostPostSaveCmd.data(), hostPostSaveCmd.size(), 1));
    TEST_CHECK(getSnap(&snap) != 0 && snap.appliedCmdCount == 6u);
    const unsigned long long expectedAccum = snap.accumulator;
    TEST_CHECK(CoopPluginSync_SaveToDir(hostSaveDir.string().c_str()));

    std::vector<uint8_t> manifestBytes;
    SaveDeltaManifest cliManifest;
    SaveDeltaStats packStats, applyStats;
    TEST_CHECK(SaveDelta_BuildManifest(cliBaseDir.string().c_str(), manifestBytes));
    TEST_CHECK(SaveDelta_ParseManifest(manifestBytes.data(), manifestBytes.size(), &cliManifest));
    TEST_CHECK(SaveDelta_PackZip(hostSaveDir.string().c_str(), &cliManifest, deltaZip.string().c_str(), &packStats));
    TEST_CHECK(SaveDelta_ApplyZip(deltaZip.string().c_str(), cliBaseDir.string().c_str(), cliDestDir.string().c_str(), &applyStats));
    TEST_CHECK(packStats.usedDelta && applyStats.usedDelta);

    // Reset coop_probe state to 0, then load from cliDestDir -> exact bit-for-bit restoration!
    CoopPluginSync_NotifySessionReset(0ULL, true, 1);
    TEST_CHECK(getSnap(&snap) != 0 && snap.appliedCmdCount == 0u && snap.accumulator != expectedAccum);
    TEST_CHECK(CoopPluginSync_LoadFromDir(cliDestDir.string().c_str()));
    TEST_CHECK(getSnap(&snap) != 0 && snap.appliedCmdCount == 6u && snap.accumulator == expectedAccum);

    // CRC32 flip rejection & pluginNetVersion mismatch handling
    std::vector<uint8_t> rawBlob;
    size_t chunkCnt = 0u;
    TEST_CHECK(CoopPluginSync_SerializeStateBlob(rawBlob, &chunkCnt) && chunkCnt == 1u);
    std::vector<uint8_t> crcCorrupt = rawBlob;
    crcCorrupt.back() ^= 0x01u;
    size_t loadedCnt = 99u;
    TEST_CHECK(!CoopPluginSync_DeserializeStateBlob(crcCorrupt.data(), crcCorrupt.size(), &loadedCnt));

    std::vector<uint8_t> verMismatch = rawBlob;
    auto* chunkHdr = reinterpret_cast<CoopPluginStateChunkHeader*>(
        verMismatch.data() + sizeof(CoopPluginStateFileHeader));
    chunkHdr->pluginNetVersion = 999u;
    loadedCnt = 99u;
    const bool verRes = CoopPluginSync_DeserializeStateBlob(verMismatch.data(), verMismatch.size(), &loadedCnt);
    TEST_CHECK(!verRes || loadedCnt == 0u);

    // 5. StateHash hashPlugins parity, 1-bit divergence -> "plugins" + DESYNC_DUMP[plugin:coop_probe]
    *(int*)(world + WORLD_DAY_OFFSET) = 120;
    *(int*)(world + WORLD_YEAR_OFFSET) = 1975;
    // StateHash_Compute treats a world without a buildings vector as "not loaded" and returns
    // false, so give the mock world one finished building; the header is cleared on scope exit
    // (declared after the backing storage) so no later teardown walks a dangling vector.
    std::vector<BYTE> hashBld(BUILDING_STRUCT_BYTES, 0);
    *(int*)(hashBld.data() + 0x00) = 1; // building index (BLD_INDEX_OFFSET, state_hash.cpp)
    *(float*)(hashBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    std::vector<BYTE*> hashBldVec = { hashBld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, hashBldVec);
    struct ClearVecHeaderOnExit {
        BYTE* hdr;
        ~ClearVecHeaderOnExit() { memset(hdr, 0, 3u * sizeof(void*)); }
    } clearBldVec{ world + WORLD_BUILDINGS_OFFSET };
    StateSummary sumHost = {}, sumClient = {};
    TEST_CHECK(StateHash_Compute(&sumHost));
    TEST_CHECK(StateHash_Compute(&sumClient));
    TEST_CHECK(sumHost.hashPlugins != 0ULL && sumHost.hashPlugins == sumClient.hashPlugins);

    char diffWhat[256] = {};
    TEST_CHECK(!LockstepNet_CompareSummaryForTest(sumHost, sumClient, diffWhat, sizeof(diffWhat)));

    setDiverg(1ULL); // Deliberate 1-bit plugin hash divergence on Client!
    StateSummary sumDiverged = {};
    TEST_CHECK(StateHash_Compute(&sumDiverged));
    setDiverg(0ULL);
    TEST_CHECK(sumDiverged.hashPlugins != sumHost.hashPlugins);
    TEST_CHECK(StateHash_All(sumDiverged) != StateHash_All(sumHost));
    TEST_CHECK(LockstepNet_CompareSummaryForTest(sumHost, sumDiverged, diffWhat, sizeof(diffWhat)));
    TEST_CHECK(strstr(diffWhat, "plugins") != nullptr);

    CapturedDiagLogs capLogs;
    DiagLog_SetPrintfTestSinkForTest(&CapturedDiagLogs::Sink, &capLogs);
    // EmitPluginLogLine routes to DiagLog_Printf("DESYNC", ...) only when the bound host has no
    // log callback (CoopPluginSync_Bind(nullptr) is a no-op), so bind a log-less mock host copy.
    TsmHost noLogHost = g_mockHost;
    noLogHost.log = nullptr;
    CoopPluginSync_Bind(&noLogHost);
    CoopPluginSync_LogDesyncBreakdown(14820ULL);
    CoopPluginSync_Bind(&g_mockHost);
    DiagLog_SetPrintfTestSinkForTest(nullptr, nullptr);
    TEST_CHECK(capLogs.Contains("DESYNC_DUMP[plugin:coop_probe]"));

    // 6. Quarantine non-SDK plugins (blackbox_probe disabled, coop_probe kept) & VEH crash attribution
    ModSync_SetCoopRegisteredCsvProviderForTest([](char* outCsv, size_t maxLen) {
        (void)CoopPluginSync_BuildRegisteredCsv(outCsv, maxLen);
    });
    int nonSdkCount = 0;
    uint32_t combRisk = 0u;
    TEST_CHECK(ModSync_GetActiveThirdPartyPluginCount(&nonSdkCount, &combRisk) == 2);
    TEST_CHECK(nonSdkCount == 1 && (combRisk & TSM_PLUGIN_RISK_BG_THREAD) != 0u);
    TEST_CHECK(ModSync_QuarantineNonSdkSessionPlugins() >= 1);
    TEST_CHECK(FindExtPluginById(pmV2, "blackbox_probe", &bbExt) && bbExt.effectiveEnabled == 0);
    TEST_CHECK(FindExtPluginById(pmV2, "coop_probe", &coopExt) && coopExt.effectiveEnabled == 1);

    // Lock-free VEH address attribution for blackbox_probe.dll
    PluginConflict_RefreshUserPluginRanges(loaderHost);
    BlackboxProbeDiagSnapshot bbSnap = {};
    bbSnap.structSize = sizeof(bbSnap);
    TEST_CHECK(getBbSnap(&bbSnap) != 0 && bbSnap.sampleFnAddr != nullptr);
    char faultMod[64] = {};
    uint32_t faultRva = 0u;
    TEST_CHECK(PluginConflict_FindUserPluginAtAddress(bbSnap.sampleFnAddr, faultMod, sizeof(faultMod), &faultRva));
    TEST_CHECK(_stricmp(faultMod, "blackbox_probe.dll") == 0);
    TEST_CHECK(faultRva > 0u && faultRva < bbExt.moduleSize);

    char faultLine[160] = {};
    TEST_CHECK(DiagLog_FormatThirdPartyPluginFault(bbSnap.sampleFnAddr, faultLine, sizeof(faultLine)));
    TEST_CHECK(strstr(faultLine, "[THIRD_PARTY_PLUGIN_FAULT]") != nullptr);
    TEST_CHECK(strstr(faultLine, "blackbox_probe.dll+0x") != nullptr);
    return true;
}

// ---------------------------------------------------------------------------
// Suite 7: Frontline 0.6.3 Multi-Root External Plugin Discovery, .frontline-owned
//          workshop_wip (9100000001 / 9100000002), and 65+ Custom Resource Slots
// ---------------------------------------------------------------------------

static bool SubTest_Suite7a_MultiRootExternalDiscoveryAndIniFallback()
{
    ScopedTempBaseDir workshopLoaderDir("s7_ws_loader");
    ScopedTempBaseDir fakeGameDir("s7_fake_game");

    const std::filesystem::path coopSrc = ResolveTestProbeDllPath("coop_probe.dll");
    const std::filesystem::path bbSrc   = ResolveTestProbeDllPath("blackbox_probe.dll");
    TEST_CHECK(std::filesystem::is_regular_file(coopSrc));
    TEST_CHECK(std::filesystem::is_regular_file(bbSrc));

    // Loader runs from <workshopLoaderDir> (simulating Steam 3823543010\TesmioLoader\build)
    // with NO third-party DLLs in <workshopLoaderDir>\plugins and NO third-party keys in tesmioloader.ini.
    TEST_CHECK(WriteAsciiFile(workshopLoaderDir.root / "tesmioloader.ini",
                              "[tesmioloader]\nplugins=1\nversion_check=0\nmenu_patch=0\n\n"
                              "[plugins]\nRepublicMP=1\n"));

    // External plugins installed in <fakeGameDir>\FrontlineLoader\plugins & <fakeGameDir>\rml\plugins
    const std::filesystem::path flPlugins  = fakeGameDir.root / "FrontlineLoader" / "plugins";
    const std::filesystem::path rmlPlugins = fakeGameDir.root / "rml" / "plugins";
    std::filesystem::create_directories(flPlugins);
    std::filesystem::create_directories(rmlPlugins);

    std::filesystem::copy_file(coopSrc, flPlugins / "coop_probe.dll", std::filesystem::copy_options::overwrite_existing);
    TEST_CHECK(WriteAsciiFile(flPlugins / "coop_probe.ini", "[coop_probe]\nmultiplier = 91\nhook_engine = 0\n"));
    TEST_CHECK(WriteAsciiFile(flPlugins / "coop_probe.frontline-owned", "Frontline 0.6.3"));

    // Duplicate coop_probe in rml\plugins (multiplier = 5) must be deduplicated behind FrontlineLoader\plugins;
    // blackbox_probe in rml\plugins with .frontline-owned must auto-enable.
    std::filesystem::copy_file(coopSrc, rmlPlugins / "coop_probe.dll", std::filesystem::copy_options::overwrite_existing);
    TEST_CHECK(WriteAsciiFile(rmlPlugins / "coop_probe.ini", "[coop_probe]\nmultiplier = 5\nhook_engine = 0\n"));
    TEST_CHECK(WriteAsciiFile(rmlPlugins / "coop_probe.frontline-owned", "Frontline 0.6.3"));

    std::filesystem::copy_file(bbSrc, rmlPlugins / "blackbox_probe.dll", std::filesystem::copy_options::overwrite_existing);
    TEST_CHECK(WriteAsciiFile(rmlPlugins / "blackbox_probe.ini", "[blackbox_probe]\npatch_byte = 144\nhook_engine = 0\n"));
    TEST_CHECK(WriteAsciiFile(rmlPlugins / "blackbox_probe.frontline-owned", "Frontline 0.6.3"));

    ScopedExecCodeArena arena(16384u);
    ScopedTesmioLoaderRuntime loader;
    ScopedDllSyncGlobalRestore rebindBeforeLoaderUnload;
    TEST_CHECK(loader.Load());
    TEST_CHECK(loader.setExternalGameDir(fakeGameDir.root.string().c_str()) != 0);
    TEST_CHECK(loader.Init(workshopLoaderDir.root, arena.base, arena.size));

    const TsmHost* host = loader.getHost();
    TEST_CHECK(host != nullptr);
    ModSync_Bind(host);

    const auto* pmV2 = static_cast<const TsmPluginManagerApiV2*>(
        host->consume(TSM_SERVICE_PLUGINS_V2, TSM_PLUGINS_V2_VERSION));
    TEST_CHECK(pmV2 != nullptr);

    int coopCount = 0;
    for (int i = 0, n = pmV2->count(); i < n; ++i) {
        TsmPluginExtInfo info = {};
        info.structSize = sizeof(info);
        if (pmV2->getExtInfo(i, &info) && _stricmp(info.id, "coop_probe") == 0) {
            ++coopCount;
        }
    }
    TEST_CHECK(coopCount == 1);

    TsmPluginExtInfo coopExt = {}, bbExt = {};
    TEST_CHECK(FindExtPluginById(pmV2, "coop_probe", &coopExt) && coopExt.effectiveEnabled == 1);
    TEST_CHECK(FindExtPluginById(pmV2, "blackbox_probe", &bbExt) && bbExt.effectiveEnabled == 1);
    TEST_CHECK(strstr(coopExt.iniPath, "FrontlineLoader") != nullptr);
    TEST_CHECK(strstr(bbExt.iniPath, "rml") != nullptr);

    // Real .ini fallback from external FrontlineLoader\plugins\coop_probe.ini across all Win32/CRT/Host APIs
    HMODULE hCoop = reinterpret_cast<HMODULE>(const_cast<void*>(coopExt.moduleBase));
    const auto getSnap = reinterpret_cast<CoopProbeGetDiagSnapshotFn>(
        GetProcAddress(hCoop, "CoopProbe_GetDiagSnapshot"));
    TEST_CHECK(getSnap != nullptr);
    CoopProbeDiagSnapshot snap = {};
    snap.structSize = sizeof(snap);
    TEST_CHECK(getSnap(&snap) != 0);
    TEST_CHECK(snap.iniHostConfigVal == 91);
    TEST_CHECK(snap.iniCreateFileAVal == 91);
    TEST_CHECK(snap.iniCreateFileWVal == 91);
    TEST_CHECK(snap.iniFopenVal == 91);
    TEST_CHECK(snap.iniAbsCreateFileAVal == 91);
    TEST_CHECK(snap.iniProfileApiVal == 91);

    // Session .ini VFS override redirects external FrontlineLoader\plugins\coop_probe.ini -> 123 without disk mutation
    const std::filesystem::path sessIniDir = workshopLoaderDir.pluginsDir / ".mp_session_ini";
    TEST_CHECK(WriteAsciiFile(sessIniDir / "coop_probe.ini", "[coop_probe]\nmultiplier = 123\nhook_engine = 0\n"));
    TEST_CHECK(pmV2->setSessionOverrideV2(sessIniDir.string().c_str(), "coop_probe") != 0);
    TEST_CHECK(pmV2->reloadActiveSessionPlugins() >= 1);
    TEST_CHECK(getSnap(&snap) != 0);
    TEST_CHECK(snap.iniHostConfigVal == 123 && snap.iniCreateFileAVal == 123 &&
               snap.iniAbsCreateFileAVal == 123 && snap.iniProfileApiVal == 123);

    std::string diskIniBytes;
    TEST_CHECK(ReadWholeFileBytes(flPlugins / "coop_probe.ini", diskIniBytes));
    TEST_CHECK(diskIniBytes.find("multiplier = 91") != std::string::npos);

    // ModSync client verification locates external DLL inside <fakeGameDir>\FrontlineLoader\plugins
    ModSyncPluginManifestItem req = {};
    strncpy_s(req.entry.id, "coop_probe", _TRUNCATE);
    memcpy(req.entry.dllSha256, coopExt.dllSha256, 32u);
    req.entry.tesmioApiVersion = 5u;
    char verifyErr[256] = {};
    TEST_CHECK(ModSync_VerifyClientPluginManifestForTest(
        &req, 1u, fakeGameDir.root.string().c_str(), verifyErr, sizeof(verifyErr), false) == MOD_SYNC_CLIENT_OK);

    pmV2->clearSessionOverrideV2();
    ModSync_Bind(&g_mockHost);
    loader.Shutdown();

    // Regression (#662): when tesmioloader.dll lives directly in <gameDir> (g_baseDir == g_gameDir,
    // as in local\test-host & local\test-client) and g_gameDir is canonicalized in-place,
    // <gameDir>\FrontlineLoader\plugins and <gameDir>\rml\plugins must still be discovered cleanly.
    TEST_CHECK(WriteAsciiFile(fakeGameDir.root / "tesmioloader.ini",
                              "[tesmioloader]\nplugins=1\nversion_check=0\nmenu_patch=0\n\n"
                              "[plugins]\nRepublicMP=1\n"));
    ScopedTesmioLoaderRuntime loaderSameDir;
    TEST_CHECK(loaderSameDir.Load());
    TEST_CHECK(loaderSameDir.setExternalGameDir(fakeGameDir.root.string().c_str()) != 0);
    TEST_CHECK(loaderSameDir.Init(fakeGameDir.root, arena.base, arena.size));
    const TsmHost* sameHost = loaderSameDir.getHost();
    TEST_CHECK(sameHost != nullptr);
    const auto* samePmV2 = static_cast<const TsmPluginManagerApiV2*>(
        sameHost->consume(TSM_SERVICE_PLUGINS_V2, TSM_PLUGINS_V2_VERSION));
    TEST_CHECK(samePmV2 != nullptr);
    TsmPluginExtInfo sameCoop = {}, sameBb = {};
    TEST_CHECK(FindExtPluginById(samePmV2, "coop_probe", &sameCoop) && sameCoop.effectiveEnabled == 1);
    TEST_CHECK(FindExtPluginById(samePmV2, "blackbox_probe", &sameBb) && sameBb.effectiveEnabled == 1);

    // Regression (#665): FrontlineResources.dll dynamic ucrtbase!malloc >= 0x1000 must satisfy
    // SOVIET64.exe StdDealloc (0x001A90) 32-byte alignment + [ptr - 8] raw-pointer header ABI.
    typedef void (__cdecl* UcrtFreeFn)(void*);
    HMODULE hUcrt = GetModuleHandleA("ucrtbase.dll");
    const auto realUcrtFree = hUcrt ? reinterpret_cast<UcrtFreeFn>(GetProcAddress(hUcrt, "free")) : nullptr;
    TEST_CHECK(realUcrtFree != nullptr);
    void* smallBlk = loaderSameDir.pluginUcrtMalloc(896u);
    TEST_CHECK(smallBlk != nullptr);
    memset(smallBlk, 0x5A, 896u);
    realUcrtFree(smallBlk);

    constexpr size_t kRes65Bytes = 65u * 0x380u;
    void* bigBlk = loaderSameDir.pluginUcrtMalloc(kRes65Bytes);
    TEST_CHECK(bigBlk != nullptr);
    const uintptr_t alignedAddr = reinterpret_cast<uintptr_t>(bigBlk);
    TEST_CHECK((alignedAddr & 0x1Fu) == 0u);
    void* rawBlk = reinterpret_cast<void**>(bigBlk)[-1];
    const uintptr_t rawAddr = reinterpret_cast<uintptr_t>(rawBlk);
    TEST_CHECK(rawAddr < alignedAddr && (alignedAddr - rawAddr) >= 8u && (alignedAddr - rawAddr) <= 39u);
    memset(bigBlk, 0xA5, kRes65Bytes);
    realUcrtFree(rawBlk);
    return true;
}

static bool SubTest_Suite7b_FrontlineOwnedWipWhitelistAndClientMissingDiag()
{
    ScopedDllSyncGlobalRestore restore;
    ScopedTempBaseDir hostGame("s7_host_wip");
    ScopedTempBaseDir cliMissing("s7_cli_missing_wip");
    ScopedTempBaseDir cliComplete("s7_cli_ok_wip");

    auto writeWipPkg = [](const std::filesystem::path& gameRoot, const char* idStr,
                          const char* title, const char* markerText) -> bool {
        const std::filesystem::path dir = gameRoot / "media_soviet" / "workshop_wip" / idStr;
        std::string cfg = std::string("$ITEM_ID ") + idStr +
                          "\n$ITEM_TYPE WORKSHOP_ITEMTYPE_BUILDING\n$ITEM_NAME \"" + title + "\"\n";
        if (!WriteAsciiFile(dir / "workshopconfig.ini", cfg)) return false;
        if (markerText && !WriteAsciiFile(dir / ".frontline-owned", markerText)) return false;
        return true;
    };

    // Host has 9100000001 & 9100000002 (.frontline-owned) + an unowned 9100000099 WIP folder
    TEST_CHECK(writeWipPkg(hostGame.root, "9100000001", "SRWar: Defence", "frontline-generated-defence-v1"));
    TEST_CHECK(writeWipPkg(hostGame.root, "9100000002", "Frontline 0.6: Military Factories", "frontline-generated-factories-v1"));
    TEST_CHECK(writeWipPkg(hostGame.root, "9100000099", "Unowned Local Cheat WIP", nullptr));

    WireModEntry discovered[8] = {};
    const int discCount = ModSync_CollectPluginOwnedWipModsAtRoot(
        hostGame.root.string().c_str(), "FrontlineResources,frontline", discovered, 8, true);
    TEST_CHECK(discCount == 2);
    TEST_CHECK((discovered[0].id == 9100000001ULL && discovered[1].id == 9100000002ULL) ||
               (discovered[0].id == 9100000002ULL && discovered[1].id == 9100000001ULL));
    TEST_CHECK(discovered[0].isWip == 1u && discovered[1].isWip == 1u);

    // Layer 1: SOVIET_WORKSHOP_MANAGER filter keeps 9100000001 & 9100000002 while hiding unowned 9100000099
    auto wip9101 = MakeV1209WorkshopItem(9100000001ULL, WORKSHOP_ITEMTYPE_BUILDING, false, false, L"SRWar: Defence", 2);
    auto wip9102 = MakeV1209WorkshopItem(9100000002ULL, WORKSHOP_ITEMTYPE_BUILDING, false, false, L"Frontline Factories", 2);
    auto wipRogue = MakeV1209WorkshopItem(9100000099ULL, WORKSHOP_ITEMTYPE_BUILDING, false, false, L"Unowned WIP", 2);
    std::vector<BYTE*> mgrItems = { wipRogue.data(), wip9101.data(), wip9102.data() };
    BYTE mgrHeader[0xE8] = {};
    WriteMockVectorHeader(mgrHeader + WORKSHOP_MGR_ITEMS_BEGIN_OFF, mgrItems);
    int hiddenTail = 0;
    const int kept = ModSync_FilterAndSortWorkshopMgrForTest(mgrHeader, nullptr, 0, &hiddenTail);
    TEST_CHECK(kept == 2 && hiddenTail == 1);
    ModSync_RestoreWorkshopMgrForTest(mgrHeader, &hiddenTail);

    // Layer 2: building & vehicle guards allow 9100000001/9100000002 & srwar_fl_*, block unowned 9100000099
    ModSync_SetTestSessionFilter(true, nullptr, 0);
    TEST_CHECK(ModSync_CheckBuildingTypeAllowed("media_soviet/workshop_wip/9100000001/srwar_barracks"));
    TEST_CHECK(ModSync_CheckBuildingTypeAllowed("workshop_wip/9100000002/frontline_equipment_factory"));
    TEST_CHECK(!ModSync_CheckBuildingTypeAllowed("media_soviet/workshop_wip/9100000099/rogue_cheat_bld"));

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> vtypes(3u * WORLD_VEHICLE_TYPE_STRIDE, 0);
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 0x00) = vtypes.data();
    *(BYTE**)(world + WORLD_VEHICLE_TYPES_OFFSET + 0x08) = vtypes.data() + vtypes.size();
    struct ClearVehTypesOnExit {
        BYTE* hdr;
        ~ClearVehTypesOnExit() { memset(hdr, 0, 3u * sizeof(void*)); }
    } clearVehTypes{ world + WORLD_VEHICLE_TYPES_OFFSET };

    BYTE* vtFlStock = vtypes.data() + 0u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* vtFlWip   = vtypes.data() + 1u * WORLD_VEHICLE_TYPE_STRIDE;
    BYTE* vtRogue   = vtypes.data() + 2u * WORLD_VEHICLE_TYPE_STRIDE;
    strncpy_s(reinterpret_cast<char*>(vtFlStock + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "vehicles/srwar_fl_T55A/script.ini", _TRUNCATE);
    strncpy_s(reinterpret_cast<char*>(vtFlWip   + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "workshop_wip/9100000001/fl_hq/script.ini", _TRUNCATE);
    strncpy_s(reinterpret_cast<char*>(vtRogue   + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "workshop_wip/9100000099/rogue/script.ini", _TRUNCATE);
    TEST_CHECK(Purchase_CheckVehicleModAllowed(vtFlStock));
    TEST_CHECK(Purchase_CheckVehicleModAllowed(vtFlWip));
    TEST_CHECK(!Purchase_CheckVehicleModAllowed(vtRogue));

    // Client missing 9100000002 -> actionable error diagnostic naming 9100000002 & workshop_wip
    TEST_CHECK(writeWipPkg(cliMissing.root, "9100000001", "SRWar: Defence", "frontline-generated-defence-v1"));
    char cliErr[512] = {};
    ModSync_ClearAllowedGeneratedWipFolders();
    TEST_CHECK(!ModSync_VerifyClientRequiredPluginWipModsAtRoot(
        cliMissing.root.string().c_str(), "FrontlineResources,frontline",
        discovered, static_cast<size_t>(discCount), cliErr, sizeof(cliErr), true));
    TEST_CHECK(strstr(cliErr, "9100000002") != nullptr);
    TEST_CHECK(strstr(cliErr, "workshop_wip") != nullptr);

    // Client having both 9100000001 & 9100000002 -> passes and auto-whitelists both; EndSession clears them
    TEST_CHECK(writeWipPkg(cliComplete.root, "9100000001", "SRWar: Defence", "frontline-generated-defence-v1"));
    TEST_CHECK(writeWipPkg(cliComplete.root, "9100000002", "Frontline 0.6: Military Factories", "frontline-generated-factories-v1"));
    cliErr[0] = '\0';
    TEST_CHECK(ModSync_VerifyClientRequiredPluginWipModsAtRoot(
        cliComplete.root.string().c_str(), "FrontlineResources,frontline",
        discovered, static_cast<size_t>(discCount), cliErr, sizeof(cliErr), true));
    TEST_CHECK(ModSync_IsGeneratedWipFolderAllowed("9100000001"));
    TEST_CHECK(ModSync_IsGeneratedWipFolderAllowed("9100000002"));
    ModSync_EndSession();
    TEST_CHECK(!ModSync_IsGeneratedWipFolderAllowed("9100000001"));
    return true;
}

static std::string* g_suite7HostLogSink = nullptr;

static void __cdecl CaptureSuite7HostLog(const char* fmt, ...)
{
    if (!g_suite7HostLogSink || !fmt) return;
    char buf[1024] = {};
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    g_suite7HostLogSink->append(buf);
    g_suite7HostLogSink->push_back('\n');
}

static bool SubTest_Suite7c_CustomResources65AcrossStateHashTwoStatesSaveSync()
{
    static_assert(SETTINGS_MAX_SLOT_ENTRIES >= 65, "SETTINGS_MAX_SLOT_ENTRIES must cover 65+ resources");
    ScopedDllSyncGlobalRestore restore;
    ScopedTempBaseDir tmp("s7_res65");
    ResetMockWorldMemory();

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    *(int*)(world + WORLD_DAY_OFFSET)  = 95;
    *(int*)(world + WORLD_YEAR_OFFSET) = 1978;

    // Build 65-resource table (slots 0..60 vanilla + slots 61..64 Frontline custom resources)
    constexpr size_t kResCount = 65u;
    std::vector<BYTE> resTable(kResCount * WORLD_RESOURCE_STRIDE, 0);
    static const char* const kUtils[4] = { "eletric", "heating", "water", "sewage" };
    static const char* const kFlRes[4] = {
        "frontline_equipment",
        "frontline_ammo_light",
        "frontline_ammo_heavy",
        "frontline_steel_composite",
    };
    for (size_t i = 0; i < kResCount; ++i) {
        BYTE* rec = resTable.data() + i * WORLD_RESOURCE_STRIDE;
        if (i < 4u) {
            strncpy_s(reinterpret_cast<char*>(rec), 64, kUtils[i], _TRUNCATE);
        } else if (i >= 61u) {
            strncpy_s(reinterpret_cast<char*>(rec), 64, kFlRes[i - 61u], _TRUNCATE);
        } else {
            _snprintf_s(reinterpret_cast<char*>(rec), 64, _TRUNCATE, "vanilla_res_%zu", i);
        }
        *(float*)(rec + RES_PRICE_RUB_OFFSET) = 100.0f + static_cast<float>(i) * 15.0f;
        *(float*)(rec + RES_PRICE_USD_OFFSET) = 120.0f + static_cast<float>(i) * 18.0f;
    }
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 0x00) = resTable.data();
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 0x08) = resTable.data() + resTable.size();
    *(BYTE**)(world + WORLD_RESOURCES_OFFSET + 0x10) = resTable.data() + resTable.size();
    struct ClearResVecOnExit {
        BYTE* w;
        ~ClearResVecOnExit() {
            memset(w + WORLD_RESOURCES_OFFSET, 0, 3u * sizeof(void*));
            memset(w + WORLD_BUILDINGS_OFFSET, 0, 3u * sizeof(void*));
        }
    } clearWorldVecs{ world };

    const uintptr_t resEquip = reinterpret_cast<uintptr_t>(resTable.data() + 61u * WORLD_RESOURCE_STRIDE);
    const uintptr_t resAmmoL = reinterpret_cast<uintptr_t>(resTable.data() + 62u * WORLD_RESOURCE_STRIDE);
    const uintptr_t resAmmoH = reinterpret_cast<uintptr_t>(resTable.data() + 63u * WORLD_RESOURCE_STRIDE);
    const uintptr_t resSteelC = reinterpret_cast<uintptr_t>(resTable.data() + 64u * WORLD_RESOURCE_STRIDE);

    // 1. WorldRefs tag=1 encode/decode parity on custom resource slots 61..64
    for (uintptr_t rp : { resEquip, resAmmoL, resAmmoH, resSteelC }) {
        BYTE enc[64] = {};
        size_t encLen = 0u, decAt = 0u;
        U64 decPtr = 0ULL;
        TEST_CHECK(Ref_EncodeDefPtrBytes(static_cast<U64>(rp), enc, sizeof(enc), encLen));
        TEST_CHECK(enc[0] == 1u);
        TEST_CHECK(Ref_DecodeDefPtrBytes(enc, encLen, decAt, decPtr) && decPtr == static_cast<U64>(rp));
    }

    // 2. StateHash building storage & custom price sensitivity on slots 61..64
    struct MockResEntry { uintptr_t resPtr; float amount; float cap; };
    static_assert(sizeof(MockResEntry) == 0x10u, "Resource entry layout");
    std::vector<MockResEntry> bldEntries(kResCount);
    for (size_t i = 0; i < kResCount; ++i) {
        bldEntries[i].resPtr = reinterpret_cast<uintptr_t>(resTable.data() + i * WORLD_RESOURCE_STRIDE);
        bldEntries[i].amount = 0.0f;
        bldEntries[i].cap    = 100.0f;
    }
    bldEntries[0].amount  = 99.0f;  // transient utility "eletric" -> filtered
    bldEntries[61].amount = 14.5f;  // frontline_equipment
    bldEntries[64].amount = 27.25f; // frontline_steel_composite

    std::vector<BYTE> fobSlot(0xE0u, 0);
    *(BYTE**)(fobSlot.data() + 0x00) = reinterpret_cast<BYTE*>(bldEntries.data());
    *(BYTE**)(fobSlot.data() + 0x08) = reinterpret_cast<BYTE*>(bldEntries.data() + bldEntries.size());
    std::vector<BYTE> fobBld(BUILDING_STRUCT_BYTES, 0);
    *(int*)(fobBld.data() + 0x00) = 1;
    *(float*)(fobBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *(BYTE**)(fobBld.data() + 0x970u + 0x00) = fobSlot.data();
    *(BYTE**)(fobBld.data() + 0x970u + 0x08) = fobSlot.data() + fobSlot.size();
    std::vector<BYTE*> bldVec = { fobBld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    StateSummary sBase = {}, sCargoMut = {};
    TEST_CHECK(StateHash_Compute(&sBase));
    TEST_CHECK_NEAR(sBase.storageTotal, 41.75, 1e-3);

    bldEntries[64].amount = 33.75f;
    TEST_CHECK(StateHash_Compute(&sCargoMut));
    TEST_CHECK(sCargoMut.hashBuildings != sBase.hashBuildings);
    TEST_CHECK(StateHash_All(sCargoMut) != StateHash_All(sBase));
    bldEntries[64].amount = 27.25f;

    // Verify DESYNC_DUMP[res_prices] covers totalRes=65 & priceH sensitivity on slot 64
    std::string logA, logB;
    TsmHost capHost = g_mockHost;
    capHost.log = &CaptureSuite7HostLog;
    StateHash_Bind(&capHost);
    g_suite7HostLogSink = &logA;
    StateHash_LogDesyncBreakdown("money", 500ULL);
    *(float*)(reinterpret_cast<BYTE*>(resSteelC) + RES_PRICE_RUB_OFFSET) += 55.0f;
    g_suite7HostLogSink = &logB;
    StateHash_LogDesyncBreakdown("money", 500ULL);
    g_suite7HostLogSink = nullptr;
    StateHash_Bind(&g_mockHost);
    TEST_CHECK(logA.find("DESYNC_DUMP[res_prices]") != std::string::npos);
    TEST_CHECK(logA.find("totalRes=65") != std::string::npos);
    TEST_CHECK(logA != logB);

    // 3. TwoStates Mode=1 ledger attribution & republicmp_coop.ini R61..R64 persistence roundtrip
    BYTE* curStat = world + WORLD_STAT_CURRENT_OFFSET;
    const double initRub[2] = { 600000.0, 500000.0 };
    const double initUsd[2] = { 250000.0, 200000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TwoStates_ResetEconStatsForTest(world);

    TwoStates_BeginCommand(1);
    {
        const SovietStatResEntry rowEq = { resEquip, 12.0f, 18400.0f };
        const SovietStatResEntry rowSc = { resSteelC, 30.0f, 29100.0f };
        TwoStates_LedgerAddForTest(world, &rowEq, curStat + STAT_RES_VEC_BASE_OFF + 0 * STAT_RES_VEC_STRIDE, 1.0f);
        TwoStates_LedgerAddForTest(world, &rowSc, curStat + STAT_RES_VEC_BASE_OFF + 0 * STAT_RES_VEC_STRIDE, 1.0f);
    }
    TwoStates_EndCommand(1);

    TwoStates_BeginCommand(2);
    {
        const SovietStatResEntry rowAl = { resAmmoL, 8.5f, 11050.0f };
        const SovietStatResEntry rowAh = { resAmmoH, 5.25f, 15750.0f };
        TwoStates_LedgerAddForTest(world, &rowAl, curStat + STAT_RES_VEC_BASE_OFF + 0 * STAT_RES_VEC_STRIDE, 1.0f);
        TwoStates_LedgerAddForTest(world, &rowAh, curStat + STAT_RES_VEC_BASE_OFF + 0 * STAT_RES_VEC_STRIDE, 1.0f);
    }
    TwoStates_EndCommand(2);

    const std::filesystem::path hostSave = tmp.root / "host_fl_save";
    const std::filesystem::path cliBase  = tmp.root / "cli_fl_base";
    const std::filesystem::path cliDest  = tmp.root / "cli_fl_dest";
    const std::filesystem::path coldZip  = tmp.root / "fl_cold.zip";
    const std::filesystem::path deltaZip = tmp.root / "fl_delta.zip";
    TEST_CHECK(WriteAsciiFile(hostSave / "header.bin", std::string(512u, 'F')));
    TEST_CHECK(WriteAsciiFile(hostSave / "srwar.ini", "[srwar]\nera=1978\nfob_ammo_heavy=42.5\n"));
    TEST_CHECK(TwoStates_WriteSaveMetaToDir(hostSave.string().c_str()));

    std::string metaText;
    TEST_CHECK(ReadWholeFileBytes(hostSave / "republicmp_coop.ini", metaText));
    TEST_CHECK(metaText.find("R61") != std::string::npos && metaText.find("R64") != std::string::npos);

    // 4. SaveSync cold SaveZip + warm SaveDelta preserving srwar.ini & R61..R64 TwoStates ledger
    TEST_CHECK(ZipSaveDirectory(hostSave.string().c_str(), coldZip.string().c_str()));
    TEST_CHECK(UnzipToDirectory(coldZip.string().c_str(), cliBase.string().c_str()));
    TEST_CHECK(WriteAsciiFile(hostSave / "srwar.ini", "[srwar]\nera=1978\nfob_ammo_heavy=88.0\nwave=2\n"));

    std::vector<uint8_t> manifestBytes;
    SaveDeltaManifest cliMan;
    SaveDeltaStats packSt, applySt;
    TEST_CHECK(SaveDelta_BuildManifest(cliBase.string().c_str(), manifestBytes));
    TEST_CHECK(SaveDelta_ParseManifest(manifestBytes.data(), manifestBytes.size(), &cliMan));
    TEST_CHECK(SaveDelta_PackZip(hostSave.string().c_str(), &cliMan, deltaZip.string().c_str(), &packSt));
    TEST_CHECK(SaveDelta_ApplyZip(deltaZip.string().c_str(), cliBase.string().c_str(), cliDest.string().c_str(), &applySt));

    std::string syncedSrwar;
    TEST_CHECK(ReadWholeFileBytes(cliDest / "srwar.ini", syncedSrwar));
    TEST_CHECK(syncedSrwar.find("fob_ammo_heavy=88.0") != std::string::npos);

    TwoStates_ResetEconStatsForTest(world);
    TEST_CHECK(TwoStates_ReadSaveMetaFromDir(cliDest.string().c_str(), true));
    float tons = 0.0f, val = 0.0f;
    TEST_CHECK(TwoStates_GetStateEconResEntry(1, 0, resEquip, &tons, &val) && fabsf(tons - 12.0f) < 1e-2f);
    TEST_CHECK(TwoStates_GetStateEconResEntry(1, 0, resSteelC, &tons, &val) && fabsf(tons - 30.0f) < 1e-2f);
    TEST_CHECK(TwoStates_GetStateEconResEntry(2, 0, resAmmoL, &tons, &val) && fabsf(tons - 8.5f) < 1e-2f);
    TwoStates_GetStateEconResEntry(2, 0, resAmmoH, &tons, &val);
    TEST_CHECK(fabsf(tons - 5.25f) < 1e-2f);
    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_Suite7d_DeferredModSidecarSavePreservation()
{
    TEST_CHECK(SaveSync_IsModSidecarSaveFile("srwar.ini", 1089u));
    TEST_CHECK(SaveSync_IsModSidecarSaveFile("sub/mod_state.json", 2048u));
    TEST_CHECK(SaveSync_IsModSidecarSaveFile("frontline_cfg.toml", 4ULL * 1024ULL * 1024ULL));

    TEST_CHECK(!SaveSync_IsModSidecarSaveFile(nullptr, 100u));
    TEST_CHECK(!SaveSync_IsModSidecarSaveFile("", 100u));
    TEST_CHECK(!SaveSync_IsModSidecarSaveFile("../srwar.ini", 100u));
    TEST_CHECK(!SaveSync_IsModSidecarSaveFile(".republicmp_coop_bank", 32u));
    TEST_CHECK(!SaveSync_IsModSidecarSaveFile("republicmp_coop.ini", 512u));
    TEST_CHECK(!SaveSync_IsModSidecarSaveFile("republicmp_plugins.bin", 512u));
    TEST_CHECK(!SaveSync_IsModSidecarSaveFile("script.ini", 2048u));
    TEST_CHECK(!SaveSync_IsModSidecarSaveFile("stats.ini", 2048u));
    TEST_CHECK(!SaveSync_IsModSidecarSaveFile("settinglock.ini", 256u));
    TEST_CHECK(!SaveSync_IsModSidecarSaveFile("city_names.txt", 1024u));
    TEST_CHECK(!SaveSync_IsModSidecarSaveFile("vehicles.bin", 1024u));
    TEST_CHECK(!SaveSync_IsModSidecarSaveFile("srwar.ini", 4ULL * 1024ULL * 1024ULL + 1ULL));

    ScopedTempBaseDir tmp("s7d_sidecars");
    const std::string srwarBody =
        "srwar 3\nsrwar_mod 0.6\nwar 1\npersonnel_barracks -1300 31.482666 0 100 0 0 0 0 0 0\n";

    // 1. Host staging prune: keeps srwar.ini (~1 KB) for deferred tick-1 load while freeing all engine bulk files
    const std::filesystem::path hostStaging = tmp.root / "mp_syncsave_0b098dbc";
    TEST_CHECK(WriteAsciiFile(hostStaging / "vehicles.bin", std::string(4096u, 'V')));
    TEST_CHECK(WriteAsciiFile(hostStaging / "buildings.bin", std::string(4096u, 'B')));
    TEST_CHECK(WriteAsciiFile(hostStaging / "script.ini", "$DATE 1970 126\n"));
    TEST_CHECK(WriteAsciiFile(hostStaging / "stats.ini", "stats=1\n"));
    TEST_CHECK(WriteAsciiFile(hostStaging / "republicmp_coop.ini", "[TwoStates]\nmode=1\n"));
    TEST_CHECK(WriteAsciiFile(hostStaging / "srwar.ini", srwarBody));

    TEST_CHECK(SaveSync_PruneStagingKeepModSidecars(hostStaging.string().c_str()) == 1u);
    TEST_CHECK(std::filesystem::is_regular_file(hostStaging / "srwar.ini"));
    TEST_CHECK(!std::filesystem::exists(hostStaging / "vehicles.bin"));
    TEST_CHECK(!std::filesystem::exists(hostStaging / "buildings.bin"));
    TEST_CHECK(!std::filesystem::exists(hostStaging / "script.ini"));
    TEST_CHECK(!std::filesystem::exists(hostStaging / "stats.ini"));
    TEST_CHECK(!std::filesystem::exists(hostStaging / "republicmp_coop.ini"));
    std::string keptHostSrwar;
    TEST_CHECK(ReadWholeFileBytes(hostStaging / "srwar.ini", keptHostSrwar) && keptHostSrwar == srwarBody);

    // Vanilla save without mod sidecars removes the staging folder completely (0 leftover directories)
    const std::filesystem::path vanillaStaging = tmp.root / "mp_syncsave_11223344";
    TEST_CHECK(WriteAsciiFile(vanillaStaging / "vehicles.bin", std::string(2048u, 'V')));
    TEST_CHECK(WriteAsciiFile(vanillaStaging / "script.ini", "$DATE 1970 126\n"));
    TEST_CHECK(WriteAsciiFile(vanillaStaging / "republicmp_coop.ini", "[TwoStates]\nmode=1\n"));
    TEST_CHECK(SaveSync_PruneStagingKeepModSidecars(vanillaStaging.string().c_str()) == 0u);
    TEST_CHECK(!std::filesystem::exists(vanillaStaging));

    // 2. Client staging restore after coop_client_backup rename: restores srwar.ini without duplicating .bin files
    const std::filesystem::path cliBackup = tmp.root / "coop_client_backup";
    const std::filesystem::path cliIncoming = tmp.root / "mp_syncsave_incoming_received";
    TEST_CHECK(WriteAsciiFile(cliBackup / "vehicles.bin", std::string(4096u, 'V')));
    TEST_CHECK(WriteAsciiFile(cliBackup / "script.ini", "$DATE 1970 126\n"));
    TEST_CHECK(WriteAsciiFile(cliBackup / "republicmp_coop.ini", "[TwoStates]\nmode=1\n"));
    TEST_CHECK(WriteAsciiFile(cliBackup / "srwar.ini", srwarBody));
    TEST_CHECK(!std::filesystem::exists(cliIncoming));

    TEST_CHECK(SaveSync_RestoreModSidecarsFromBackup(cliBackup.string().c_str(), cliIncoming.string().c_str()) == 1u);
    TEST_CHECK(std::filesystem::is_regular_file(cliIncoming / "srwar.ini"));
    TEST_CHECK(!std::filesystem::exists(cliIncoming / "vehicles.bin"));
    TEST_CHECK(!std::filesystem::exists(cliIncoming / "script.ini"));
    TEST_CHECK(!std::filesystem::exists(cliIncoming / "republicmp_coop.ini"));
    std::string restoredCliSrwar;
    TEST_CHECK(ReadWholeFileBytes(cliIncoming / "srwar.ini", restoredCliSrwar) && restoredCliSrwar == srwarBody);

    // Vanilla client backup without mod sidecars does NOT recreate mp_syncsave_incoming_received
    const std::filesystem::path vanillaBackup = tmp.root / "vanilla_backup";
    const std::filesystem::path vanillaIncoming = tmp.root / "vanilla_incoming";
    TEST_CHECK(WriteAsciiFile(vanillaBackup / "vehicles.bin", std::string(1024u, 'V')));
    TEST_CHECK(WriteAsciiFile(vanillaBackup / "script.ini", "$DATE 1970 126\n"));
    TEST_CHECK(SaveSync_RestoreModSidecarsFromBackup(vanillaBackup.string().c_str(),
                                                     vanillaIncoming.string().c_str()) == 0u);
    TEST_CHECK(!std::filesystem::exists(vanillaIncoming));
    return true;
}

static bool SubTest_Suite7d_DeferredContextAndAsyncSidecarWait()
{
    struct ContextCase {
        const char* relPath;
        uint64_t byteSize;
        bool expected;
    };
    static const ContextCase kCases[] = {
        { "script.ini", 2048ULL, true },
        { "namepoints.bin", 10752ULL, true },
        { "NAMEPOINTS.BIN", 512ULL * 1024ULL, true },
        { nullptr, 128ULL, false },
        { "", 128ULL, false },
        { "../script.ini", 128ULL, false },
        { "sub/script.ini", 128ULL, false },
        { "sub/namepoints.bin", 128ULL, false },
        { "srwar.ini", 1024ULL, false },
        { "vehicles.bin", 1024ULL, false },
        { "script.ini", 512ULL * 1024ULL + 1ULL, false },
    };
    for (const ContextCase& tc : kCases) {
        TEST_CHECK(SaveSync_IsDeferredModContextFile(tc.relPath, tc.byteSize) == tc.expected);
    }

    ScopedTempBaseDir tmp("s7d_ctx_wait");
    const std::filesystem::path ctxHost = tmp.root / "mp_syncsave_ctxhost";
    const std::filesystem::path ctxCli  = tmp.root / "mp_syncsave_ctxcli";
    TEST_CHECK(WriteAsciiFile(ctxHost / "srwar.ini", "srwar 3\nwar 1\n"));
    TEST_CHECK(WriteAsciiFile(ctxHost / "script.ini", "$CAPITAL Naranmandal\n"));
    TEST_CHECK(WriteAsciiFile(ctxHost / "namepoints.bin", "NP_CITY_TABLE_V1"));
    TEST_CHECK(WriteAsciiFile(ctxHost / "buildings.bin", std::string(2048u, 'B')));
    TEST_CHECK(WriteAsciiFile(ctxHost / "stats.ini", "stats=1\n"));

    TEST_CHECK(SaveSync_PruneStagingKeepModSidecars(ctxHost.string().c_str(), true) == 3u);
    TEST_CHECK(std::filesystem::is_regular_file(ctxHost / "srwar.ini"));
    TEST_CHECK(std::filesystem::is_regular_file(ctxHost / "script.ini"));
    TEST_CHECK(std::filesystem::is_regular_file(ctxHost / "namepoints.bin"));
    TEST_CHECK(!std::filesystem::exists(ctxHost / "buildings.bin"));
    TEST_CHECK(!std::filesystem::exists(ctxHost / "stats.ini"));

    TEST_CHECK(SaveSync_RestoreModSidecarsFromBackup(ctxHost.string().c_str(), ctxCli.string().c_str(), true) == 3u);
    TEST_CHECK(std::filesystem::is_regular_file(ctxCli / "srwar.ini"));
    TEST_CHECK(std::filesystem::is_regular_file(ctxCli / "script.ini"));
    TEST_CHECK(std::filesystem::is_regular_file(ctxCli / "namepoints.bin"));

    // Async sidecar flush wait: reject invalid target, honor cancel flag, time out when absent, succeed on async write
    const std::filesystem::path waitDir = tmp.root / "async_host_save";
    std::filesystem::create_directories(waitDir);
    TEST_CHECK(!SaveSync_WaitForDeferredModSidecarForTest(waitDir.string().c_str(), "vehicles.bin", 40u, 10u));
    TEST_CHECK(!SaveSync_WaitForDeferredModSidecarForTest(waitDir.string().c_str(), "srwar.ini", 45u, 15u));

    volatile bool cancelled = true;
    TEST_CHECK(!SaveSync_WaitForDeferredModSidecarForTest(waitDir.string().c_str(), "srwar.ini", 500u, 15u, &cancelled));

    const std::string asyncBody = "srwar 3\nsrwar_mod 0.6\nwar 0\nfob_ammo_light 15\n";
    std::thread writer([waitDir, asyncBody]() {
        Sleep(30);
        (void)WriteAsciiFile(waitDir / "srwar.ini", asyncBody);
    });
    volatile bool activeCancel = false;
    const bool ready = SaveSync_WaitForDeferredModSidecarForTest(
        waitDir.string().c_str(), "srwar.ini", 1000u, 15u, &activeCancel);
    writer.join();
    TEST_CHECK(ready);
    std::string flushed;
    TEST_CHECK(ReadWholeFileBytes(waitDir / "srwar.ini", flushed) && flushed == asyncBody);
    return true;
}

} // namespace

// ===========================================================================
// Public Suite Entrypoints Registered in test_main.cpp
// ===========================================================================

bool Test_DllSync_OriginalCodeAndHookChainPermutations()
{
    printf("    [Suite 1a: OriginalCodeSnapshot PAGE_READONLY & TsmCheckRoutineTable] ...\n");
    if (!SubTest_Suite1_SnapshotReadOnlyAndRoutineCheck()) return false;

    printf("    [Suite 1b: Exhaustive x64 RIP-Relative Prologue Relocator Matrix] ...\n");
    {
        ScopedDllSyncGlobalRestore restore;
        ScopedTempBaseDir tmp("s1_rip");
        TEST_CHECK(WriteAsciiFile(tmp.root / "tesmioloader.ini",
                                  "[tesmioloader]\nplugins=0\nversion_check=0\nmenu_patch=0\n"));
        // The mock exe region is snapshotted at Init (OriginalCodeSnapshot); prologues written
        // into it afterwards would compare against the stale snapshot. Relocator fixtures are
        // therefore emitted into a separate, never-snapshotted arena whose live bytes are clean.
        ScopedExecCodeArena exeArena(16384u);
        ScopedExecCodeArena codeArena(32768u);
        TEST_CHECK(exeArena.base != nullptr && codeArena.base != nullptr);
        ScopedTesmioLoaderRuntime loader;
        TEST_CHECK(loader.Load() && loader.Init(tmp.root, exeArena.base, exeArena.size));
        if (!SubTest_Suite1_RipPrologueRelocatorControlFlow(loader, codeArena.base)) return false;
        if (!SubTest_Suite1_RipPrologueRelocatorMemoryAndRefusals(loader, codeArena.base)) return false;
    }

    printf("    [Suite 1c: 6-Arg __fastcall+float 1..4 Chain, 3! SHA-256 Perms & 200x Toggle Fuzz] ...\n");
    if (!SubTest_Suite1_SixArgPermutationsAndToggleFuzz()) return false;
    return true;
}

bool Test_DllSync_RawTextPatchTrackingAndRollback()
{
    printf("    [Suite 2: Raw VirtualProtect .text Patch Tracking, Rollback & Hook Overlap] ...\n");
    return SubTest_Suite2_RawVirtualProtectRollbackAndHookOverlap();
}

bool Test_DllSync_CryptoSha256AndEcdsaSignatureSecurity()
{
    printf("    [Suite 3: NIST FIPS 180-4 SHA-256 & Windows CNG ECDSA P-256 Security] ...\n");
    return SubTest_Suite3_NistSha256AndCngEcdsaSecurity();
}

bool Test_DllSync_RpmpMod4FuzzAntiRceAndVirtualIni()
{
    printf("    [Suite 4a: 500+ Deterministic RPMPMOD4 Wire Fuzz & Path-Traversal Cases] ...\n");
    if (!SubTest_Suite4_RpmpMod4AdversarialFuzz500()) return false;
    printf("    [Suite 4b: Anti-RCE, SHA-256 Mismatch & Dual-Layer Virtual .ini VFS] ...\n");
    return SubTest_Suite4_AntiRceSha256AndRealCoopProbeVirtualIni();
}

bool Test_DllSync_IatDeterminismSandboxAndEngineIsolation()
{
    printf("    [Suite 5: IAT Determinism-Sandbox Across ASLR Bases & Zero SiteRand Drift] ...\n");
    return SubTest_Suite5_AslrInvarianceEngineIsolationAndOutsideWindow();
}

bool Test_DllSync_CoopSdkTwoStatesSaveDeltaAndDesyncAttribution()
{
    printf("    [Suite 6: Tier-2 Co-op SDK, TwoStates Policies, RPMPPLG1 SaveDelta & Desync Attribution] ...\n");
    return SubTest_Suite6_CoopSdkTwoStatesSaveDeltaAndAttribution();
}

bool Test_DllSync_FrontlineMultiRootWipAndCustomResources()
{
    printf("    [Suite 7a: Multi-Root External Discovery (FrontlineLoader/rml) & Real .ini Fallback] ...\n");
    if (!SubTest_Suite7a_MultiRootExternalDiscoveryAndIniFallback()) return false;
    printf("    [Suite 7b: .frontline-owned workshop_wip (9100000001/2) Layer 1/2 & Client Missing-WIP Diag] ...\n");
    if (!SubTest_Suite7b_FrontlineOwnedWipWhitelistAndClientMissingDiag()) return false;
    printf("    [Suite 7c: Custom Resource Slots >= 51 (65 Resources) Across StateHash, TwoStates & SaveSync] ...\n");
    if (!SubTest_Suite7c_CustomResources65AcrossStateHashTwoStatesSaveSync()) return false;
    printf("    [Suite 7d: Deferred Third-Party Mod Sidecar Save Preservation (srwar.ini)] ...\n");
    if (!SubTest_Suite7d_DeferredModSidecarSavePreservation()) return false;
    return SubTest_Suite7d_DeferredContextAndAsyncSidecarWait();
}

extern "C" unsigned TsmPluginApiVersion(void);
extern "C" const char TsmPluginTargetVersion[];

namespace {

struct ScopedTwoPageGuardBuffer {
    unsigned char* base = nullptr;
    size_t         pageSize = 0u;

    ScopedTwoPageGuardBuffer()
    {
        SYSTEM_INFO si = {};
        GetSystemInfo(&si);
        pageSize = si.dwPageSize ? static_cast<size_t>(si.dwPageSize) : 4096u;
        base = static_cast<unsigned char*>(
            VirtualAlloc(nullptr, pageSize * 2u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (base) {
            DWORD oldProt = 0;
            if (!VirtualProtect(base + pageSize, pageSize, PAGE_NOACCESS, &oldProt)) {
                VirtualFree(base, 0u, MEM_RELEASE);
                base = nullptr;
                pageSize = 0u;
            }
        }
    }
    ~ScopedTwoPageGuardBuffer()
    {
        if (base) {
            VirtualFree(base, 0u, MEM_RELEASE);
            base = nullptr;
            pageSize = 0u;
        }
    }
    ScopedTwoPageGuardBuffer(const ScopedTwoPageGuardBuffer&) = delete;
    ScopedTwoPageGuardBuffer& operator=(const ScopedTwoPageGuardBuffer&) = delete;
};

static bool IsValidXyzTargetVersion(const char* s)
{
    if (!s || !s[0]) return false;
    int dots = 0;
    bool hasDigit = false;
    for (size_t i = 0; i < 32u; ++i) {
        const char ch = s[i];
        if (ch == '\0') return dots == 2 && hasDigit;
        if (ch >= '0' && ch <= '9') {
            hasDigit = true;
        } else if (ch == '.' && hasDigit && dots < 2) {
            ++dots;
            hasDigit = false;
        } else {
            return false;
        }
    }
    return false;
}

static bool SubTest_Backcompat_ExportsAndV3PageGuardedHost()
{
    ScopedDllSyncGlobalRestore restore;

    const unsigned reportedApi = TsmPluginApiVersion();
    TEST_CHECK(reportedApi == TSM_API_VERSION_MIN);
    TEST_CHECK(reportedApi >= 3u && reportedApi <= 4u);
    TEST_CHECK(strcmp(TsmPluginTargetVersion, "0.4.6") == 0);
    TEST_CHECK(IsValidXyzTargetVersion(TsmPluginTargetVersion));

    ScopedTwoPageGuardBuffer guarded;
    TEST_CHECK(guarded.base != nullptr && guarded.pageSize >= sizeof(TsmHost));

    const size_t v3Size = offsetof(TsmHost, vfsRoot);
    TEST_CHECK(v3Size > 0u && v3Size < sizeof(TsmHost));

    TsmHost* v3Host = reinterpret_cast<TsmHost*>(guarded.base + guarded.pageSize - v3Size);
    memcpy(v3Host, &g_mockHost, v3Size);
    v3Host->apiVersion = 3u;
    v3Host->structSize = static_cast<unsigned>(v3Size);
    v3Host->consume = &MockHost_Consume;

    TsmHost wrappedV3 = {};
    wrappedV3.vfsRoot = "STALE_PTR";
    DiagLog_CopyHostBounded(v3Host, &wrappedV3);
    TEST_CHECK(wrappedV3.apiVersion == 3u);
    TEST_CHECK(wrappedV3.structSize == static_cast<unsigned>(v3Size));
    TEST_CHECK(wrappedV3.vfsRoot == nullptr);

    TsmBind(&g_mockHost);
    TEST_CHECK(g_vfsRoot == g_mockBaseDir);
    TsmBind(&wrappedV3);
    TEST_CHECK(g_vfsRoot == nullptr);

    SafeMem_BindOriginalCode(&wrappedV3);
    unsigned char sample[8] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83 };
    TEST_CHECK(SafeOriginalBytesMatch(sample, sample, sizeof(sample)));

    CoopPluginSync_Bind(&wrappedV3);
    (void)CoopPluginSync_ProvideService(&wrappedV3);
    TEST_CHECK(!Determinism_BindSandboxToHost(&wrappedV3));
    ModSync_Bind(&wrappedV3);
    ModSync_RefreshCatalog();
    PluginConflict_RefreshUserPluginRanges(&wrappedV3);
    return true;
}

static bool SubTest_Backcompat_V4HostAndBundledV5Interop()
{
    ScopedDllSyncGlobalRestore restore;

    TsmHost v4Host = g_mockHost;
    v4Host.apiVersion = 4u;
    v4Host.structSize = sizeof(TsmHost);
    v4Host.vfsRoot = "C:\\mock\\vfs";
    v4Host.consume = &MockHost_Consume;

    TsmHost wrappedV4 = {};
    DiagLog_CopyHostBounded(&v4Host, &wrappedV4);
    TEST_CHECK(wrappedV4.apiVersion == 4u);
    TEST_CHECK(wrappedV4.structSize == sizeof(TsmHost));
    TEST_CHECK(wrappedV4.vfsRoot != nullptr && strcmp(wrappedV4.vfsRoot, "C:\\mock\\vfs") == 0);

    TsmBind(&wrappedV4);
    TEST_CHECK(g_vfsRoot != nullptr && strcmp(g_vfsRoot, "C:\\mock\\vfs") == 0);
    SafeMem_BindOriginalCode(&wrappedV4);
    unsigned char probeBytes[6] = { 0x55, 0x48, 0x89, 0xE5, 0x90, 0xC3 };
    TEST_CHECK(SafeOriginalBytesMatch(probeBytes, probeBytes, sizeof(probeBytes)));
    TEST_CHECK(!Determinism_BindSandboxToHost(&wrappedV4));

    ScopedTempBaseDir tmp("backcompat_v5");
    TEST_CHECK(WriteAsciiFile(tmp.root / "tesmioloader.ini",
                              "[tesmioloader]\nplugins=0\nversion_check=0\nmenu_patch=0\n"));
    ScopedExecCodeArena arena(16384u);
    TEST_CHECK(arena.base != nullptr);

    ScopedTesmioLoaderRuntime loader;
    TEST_CHECK(loader.Load() && loader.Init(tmp.root, arena.base, arena.size));
    const TsmHost* v5Host = loader.getHost();
    TEST_CHECK(v5Host != nullptr && v5Host->apiVersion == TSM_API_VERSION);

    const unsigned rmpApi = TsmPluginApiVersion();
    TEST_CHECK(rmpApi >= TSM_API_VERSION_MIN && rmpApi <= v5Host->apiVersion);
    TEST_CHECK(v5Host->consume(TSM_SERVICE_ORIGINAL_CODE, TSM_ORIGINAL_CODE_VERSION) != nullptr);
    TEST_CHECK(v5Host->consume(TSM_SERVICE_PLUGINS_V2, TSM_PLUGINS_V2_VERSION) != nullptr);
    TEST_CHECK(v5Host->consume(TSM_SERVICE_DET_SANDBOX, TSM_DET_SANDBOX_VERSION) != nullptr);
    return true;
}

static bool SubTest_Backcompat_SidebarIconSelfSync()
{
    ScopedTempBaseDir tmp("backcompat_icons");
    const std::filesystem::path srcDir = tmp.root / "mod_root" / "media_soviet" / "editor";
    const std::filesystem::path dstDir = tmp.root / "game_root" / "media_soviet" / "editor";
    const std::filesystem::path missingSrc = tmp.root / "no_such_src";
    const std::filesystem::path missingDst = tmp.root / "no_such_parent" / "no_such_dst";

    TEST_CHECK(NativeMenu_SyncSidebarIconsFromDirsForTest(
        missingSrc.string().c_str(), dstDir.string().c_str()) == 0);
    TEST_CHECK(NativeMenu_SyncSidebarIconsFromDirsForTest(
        srcDir.string().c_str(), missingDst.string().c_str()) == 0);

    TEST_CHECK(WriteAsciiFile(srcDir / "mp_icon_coop.png", "ICON_COOP_NEW"));
    TEST_CHECK(WriteAsciiFile(srcDir / "mp_icon_mode.png", "ICON_MODE_NEW"));
    TEST_CHECK(WriteAsciiFile(srcDir / "other_file.png", "IGNORED"));
    TEST_CHECK(WriteAsciiFile(dstDir / "mp_icon_coop.png", "ICON_COOP_EXISTING"));

    TEST_CHECK(NativeMenu_SyncSidebarIconsFromDirsForTest(
        srcDir.string().c_str(), dstDir.string().c_str()) == 1);

    std::string coopBytes, modeBytes;
    TEST_CHECK(ReadWholeFileBytes(dstDir / "mp_icon_coop.png", coopBytes) &&
               coopBytes == "ICON_COOP_EXISTING");
    TEST_CHECK(ReadWholeFileBytes(dstDir / "mp_icon_mode.png", modeBytes) &&
               modeBytes == "ICON_MODE_NEW");
    TEST_CHECK(!std::filesystem::exists(dstDir / "other_file.png"));

    TEST_CHECK(NativeMenu_SyncSidebarIconsFromDirsForTest(
        srcDir.string().c_str(), dstDir.string().c_str()) == 0);
    return true;
}

} // namespace

bool Test_TesmioLoaderBackcompat_V3V4V5()
{
    printf("    [Backcompat 1/3: Exports v3/0.4.6 & Page-Guarded v3 TsmHost] ...\n");
    if (!SubTest_Backcompat_ExportsAndV3PageGuardedHost()) return false;
    printf("    [Backcompat 2/3: Upstream v4 Fallback & Bundled v5 Interop] ...\n");
    if (!SubTest_Backcompat_V4HostAndBundledV5Interop()) return false;
    printf("    [Backcompat 3/3: Sidebar Icon Self-Sync Idempotency] ...\n");
    return SubTest_Backcompat_SidebarIconSelfSync();
}
