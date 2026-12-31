// SPDX-License-Identifier: GPL-3.0-only
// See determinism.h.
#include "determinism.h"
#include "state_hash.h"
#include "sim_patches.h"
#include "probe_trace.h"
#include "probe_watch.h"
#include "held_frame.h"
#include "../lockstep/commands.h"
#include "../lockstep/lockstep_net.h"
#include "../lockstep/building_switches.h"
#include "../lockstep/vehicle_switches.h"
#include "../game/save_load.h"
#include "../session/game_speed.h"
#include "../session/coop_plugin_sync.h"
#include "../session/mod_sync.h"
#include "../session/save_sync.h" // SaveSync_IsBusy - no probe during a session
#include "../session/smoke_driver.h"
#include "../session/two_states.h"
#include "../session/weather.h"
#include "../ui/native_menu.h"
#include "../ui/lang.h"
#include "../world_sync/vehicles/vehicle_soft_sync.h"
#include "../world_sync/buildings/demolish_hook.h"
#include "../core/safe_mem.h"
#include "../core/plugin_conflict.h"
#include "../core/engine_rva.h"
#include "../core/diag_log.h"
#include <intrin.h>           // _ReturnAddress
#include <math.h>
#include <stdio.h>
#include <algorithm>
#include <atomic>
#include <stdint.h>
#include <unordered_map>

#pragma intrinsic(_ReturnAddress)

#define GAME_TIMER_RVA 0xA1EEF0
#define FAST_FACTOR_RVA 0x9512F4
// The main loop's speed-2/3 factor (105d66): Hyper (left Ctrl + Numpad1, or turbo).
// Speed 4 (Plaid / LCtrl+Numpad2) is disabled in multiplayer to keep simulation drift-free.
#define HYPER_FACTOR_RVA 0x951188   // 0.05
#define DETERMINISM_MAX_TICK_SPEED 3
#define DETERMINISM_MAX_BOOST 1
#define KEYS_RVA 0xA9EC50           // C3D_INPUT key bytes
#define KEY_LCTRL 0x1D
#define KEY_NUMPAD1 0x4F
#define FAST_HELD_RVA (0xA1EF20 + 0x5CA) // the speed panel's fast button held
#define SIM_STEP_RVA 0x32AEB0   // FUN_14032ac70(world): one simulation step
#define LOAD_WORLD_RVA 0x455300 // FUN_140455050(): loads the save named in the load globals
#define START_LOADING_SCREEN_RVA 0x4D0E70 // StartLoadingScreen(a1..a4, bool showBar)
#define STOP_LOADING_SCREEN_RVA  0x4D22C0 // StopLoadingScreen(): signals, joins thread, frees panel
#define STOP_LOADING_SCREEN_CALL1_RVA 0x11D41D // load world: call StopLoadingScreen after 0x2A83E0
#define STOP_LOADING_SCREEN_CALL2_RVA 0x11D468 // new map: call StopLoadingScreen after 0x27AFB0
#define STOP_LOADING_SCREEN_CALL3_RVA 0x11D4E7 // tutorial/other: call StopLoadingScreen

#define DLL_C3D "C3DDLL64.dll"
#define DLL_CRT_UTILITY "api-ms-win-crt-utility-l1-1-0.dll"
#define DLL_CRT_MATH "api-ms-win-crt-math-l1-1-0.dll"

#define PROBE_SAVE_NAME "mp_probe"
#define PROBE_MAX_SAMPLES 4096
#define PROBE_SEED 0x5EED5EED12345678ull

// Prologues of the two inline-hooked functions (SOVIET64.exe, PE 6A3EB6AD):
// mov rax,rsp / push rdi / sub rsp,60h / mov [rax+10h],rbx / [rax+18h],rbp / [rax+20h],rsi
static const unsigned char kSimStepExpect[20] = { 0x48, 0x8B, 0xC4, 0x57, 0x48, 0x83, 0xEC, 0x60, 0x48, 0x89, 0x58, 0x10, 0x48, 0x89, 0x68, 0x18, 0x48, 0x89, 0x70, 0x20 };
// push rbp / push r12..r15 / lea rbp,[rsp-0C800h]
static const unsigned char kLoadWorldExpect[18] = { 0x40, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0xF0, 0x33, 0xFF, 0xFF };
// push rbp / lea rbp,[rsp-2730h] / mov eax,2830h
static const unsigned char kStartLoadingScreenExpect[15] = { 0x40, 0x55, 0x48, 0x8D, 0xAC, 0x24, 0xD0, 0xD8, 0xFF, 0xFF, 0xB8, 0x30, 0x28, 0x00, 0x00 };
static const unsigned char kStopLoadingCall1Expect[5] = { 0xE8, 0x9E, 0x4E, 0x3B, 0x00 };
static const unsigned char kStopLoadingCall2Expect[5] = { 0xE8, 0x53, 0x4E, 0x3B, 0x00 };
static const unsigned char kStopLoadingCall3Expect[5] = { 0xE8, 0xD4, 0x4D, 0x3B, 0x00 };
static const unsigned char kLoadingLoopExpect[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x57, 0x41, 0x54, 0x41,
    0x55, 0x41, 0x56, 0x48, 0x8D, 0x6C, 0x24, 0x80
};
static const unsigned char kLoadingLoopTimerStartCallExpect[6] = {
    0xFF, 0x15, 0x86, 0xF7, 0x3D, 0x00
};

void Determinism_Bind(const TsmHost* host)
{
    TsmBind(host);
    HeldFrame_Bind(host);
    Commands_Bind(host);
    LockstepNet_Bind(host);
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

static volatile bool g_active = false;
static volatile LONG g_epoch = 1;
static unsigned long long g_seed = 0;
static volatile unsigned long long g_stepCount = 0;
static StepObserverFn g_stepObservers[DETERMINISM_MAX_OBSERVERS] = {};
static int g_stepObserverCount = 0;
static bool g_mathRedirected = false;
// For the probe: the simulation thread's draws inside Early and Late in this epoch
// (count and a hash of site and value) - a split shows here first. The
// rest of the main thread's frame (camera, tools, interface) is left out.
static volatile DWORD g_simThread = 0;
static volatile bool g_inEarly = false;
static volatile bool g_inCommandBoundary = false;
static volatile bool g_inLoadWorldRng = false;
static unsigned long long g_simDraws = 0, g_simDrawHash = 0;
// Set while the main thread waits for the early worker inside Early: the
// worker's draws then go to the probe's ledger too.
static std::atomic<bool> g_workerPhase{ false };
static std::atomic<DWORD> g_fillingWorkerTid{ 0 };
static void LedgerDraw(unsigned site, int value, bool worker);

// Game call sites whose numbers only feed sound and visuals and run for what
// the camera sees or hears (vehicle sounds, electric wire sparks, vehicle
// animation starts, ambient sounds): each has its own stream here, so they
// shift nothing else, and the probe leaves them out of its counts.
// (by SoylentGreed)
static inline bool IsPresentationSite(unsigned site)
{
    switch (site) {
    case 0x6D7625u:
    case 0x6D8633u:
    case 0x6D8C14u:
    case 0x6DEB1Bu:
    case 0x6CD458u:
    case 0x6DB124u:
    case 0x69E84Cu:
    case 0x6A0CF6u:
    case 0x6A11C0u:
    case 0x156088u:
    case 0x15611Eu:
    case RVA_SPACE_MC_RAND1_RET:
    case RVA_SPACE_MC_RAND2_RET:
    case RVA_SPACE_EXHAUST_RAND_RET:
    case RVA_SPACE_SOUND_RAND1_RET:
    case RVA_SPACE_SOUND_RAND2_RET:
    case RVA_SPACE_SOUND_RAND3_RET:
        return true;
    default:
        return false;
    }
}
bool Determinism_IsPresentationSiteForTest(unsigned siteRva)
{
    return IsPresentationSite(siteRva);
}

// ---------------------------------------------------------------------------
// Call-site generator
// ---------------------------------------------------------------------------

static constexpr uint32_t kSiteTableSize = 2048u;
static constexpr uint32_t kSiteTableMask = kSiteTableSize - 1u;
static constexpr uint32_t kSiteEmpty = 0xFFFFFFFFu;
static constexpr uint32_t kSiteMaxLoad = 1536u;
static constexpr uint32_t kSiteProbeLimit = 64u;

struct SiteSlot {
    uint32_t site;
    uint32_t calls;
};
static_assert(sizeof(SiteSlot) * kSiteTableSize == 16384u, "SiteCounters flat table must be 16 KB");

struct SiteCounters {
    LONG epoch = 0;
    uint32_t count = 0;
    SiteSlot slots[kSiteTableSize];
    std::unordered_map<uint32_t, uint32_t> overflow;

    SiteCounters()
    {
        std::fill_n(slots, kSiteTableSize, SiteSlot{ kSiteEmpty, 0u });
    }
};
static thread_local SiteCounters* t_sites = nullptr;
static thread_local SiteCounters* t_privateSites = nullptr;
static thread_local unsigned t_privateDepth = 0;
static thread_local DWORD t_tid = 0;
static volatile LONG g_privateWorker = 0;
void Determinism_PrivateBegin() { ++t_privateDepth; }
void Determinism_PrivateEnd() { --t_privateDepth; }
void Determinism_SetPrivateWorker(DWORD thread) { InterlockedExchange(&g_privateWorker, (LONG)thread); }

static inline DWORD GetCachedThreadId()
{
    DWORD tid = t_tid;
    if (!tid) {
        tid = GetCurrentThreadId();
        t_tid = tid;
    }
    return tid;
}

static inline unsigned long long SplitMix(unsigned long long x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

static inline uint32_t HashSiteRva(uint32_t site)
{
    uint32_t h = site;
    h ^= h >> 16;
    h *= 0x85EBCA6Bu;
    h ^= h >> 13;
    return h & kSiteTableMask;
}

static uint32_t NextSiteCall(SiteCounters* counters, uint32_t site, LONG epoch)
{
    if (counters->epoch != epoch) {
        if (counters->count > 0) {
            std::fill_n(counters->slots, kSiteTableSize, SiteSlot{ kSiteEmpty, 0u });
        }
        counters->count = 0;
        counters->overflow.clear();
        counters->epoch = epoch;
    }
    if (site == kSiteEmpty) {
        return counters->overflow[site]++;
    }
    const uint32_t idx = HashSiteRva(site);
    for (uint32_t step = 0; step < kSiteProbeLimit; ++step) {
        SiteSlot& slot = counters->slots[(idx + step) & kSiteTableMask];
        if (slot.site == site) {
            return slot.calls++;
        }
        if (slot.site == kSiteEmpty) {
            if (counters->count < kSiteMaxLoad) {
                slot.site = site;
                slot.calls = 1u;
                ++counters->count;
                return 0u;
            }
            break;
        }
    }
    return counters->overflow[site]++;
}

static inline bool IsSharedSimRngWindow(DWORD tid)
{
    if (t_privateDepth != 0u || tid == static_cast<DWORD>(g_privateWorker)) {
        return false;
    }
    const DWORD simTid = g_simThread;
    if (simTid != 0u && tid == simTid) {
        return g_inEarly || g_inCommandBoundary || g_inLoadWorldRng;
    }
    if (g_workerPhase.load(std::memory_order_acquire)) {
        const DWORD workerTid = g_fillingWorkerTid.load(std::memory_order_acquire);
        return (workerTid != 0u) ? (tid == workerTid) : (tid != simTid);
    }
    return false;
}

static int SiteRandDraw(unsigned site, DWORD tid, bool sharedWindow)
{
    // Held presentation, waiting-lobby frames, UI, and loading screen threads can
    // call the same native routines as a tick. Whitelisting only deterministic
    // simulation windows keeps every non-step call out of the shared stream.
    SiteCounters*& counters = sharedWindow ? t_sites : t_privateSites;
    if (!counters) counters = new SiteCounters();
    const uint32_t n = NextSiteCall(counters, site, g_epoch);
    unsigned long long x = SplitMix(g_seed ^ ((unsigned long long)site << 32) ^ n);
    int value = (int)((x >> 33) & 0x7FFF);
    if (sharedWindow && g_inEarly && !IsPresentationSite(site)) {
        if (tid == g_simThread) {
            g_simDraws++;
            g_simDrawHash = (g_simDrawHash ^ (((unsigned long long)site << 32) | (unsigned)value)) * 1099511628211ull;
            LedgerDraw(site, value, false);
        } else if (g_workerPhase.load(std::memory_order_acquire)) {
            LedgerDraw(site, value, true);
        }
    }
    return value;
}

static INIT_ONCE s_selfDllBoundsOnce = INIT_ONCE_STATIC_INIT;
static uintptr_t s_selfDllBase = 0;
static size_t s_selfDllSize = 0;
static std::atomic<bool> s_selfDllBoundsReady{ false };

static BOOL CALLBACK InitSelfDllBoundsCallback(PINIT_ONCE, PVOID, PVOID*)
{
    HMODULE hm = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&InitSelfDllBoundsCallback), &hm) && hm) {
        IMAGE_DOS_HEADER dos = {};
        if (SafeReadPod(hm, &dos) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
            dos.e_lfanew > 0 && dos.e_lfanew < 0x1000) {
            IMAGE_NT_HEADERS nt = {};
            if (SafeReadPod(reinterpret_cast<const BYTE*>(hm) + dos.e_lfanew, &nt) &&
                nt.Signature == IMAGE_NT_SIGNATURE && nt.OptionalHeader.SizeOfImage > 0u) {
                s_selfDllBase = reinterpret_cast<uintptr_t>(hm);
                s_selfDllSize = static_cast<size_t>(nt.OptionalHeader.SizeOfImage);
            }
        }
    }
    s_selfDllBoundsReady.store(true, std::memory_order_release);
    return TRUE;
}

static inline void EnsureSelfDllBounds()
{
    if (!s_selfDllBoundsReady.load(std::memory_order_acquire)) {
        InitOnceExecuteOnce(&s_selfDllBoundsOnce, InitSelfDllBoundsCallback, nullptr, nullptr);
    }
}

static uint64_t HashUserPluginFileStem(const char* fileName)
{
    uint64_t h = 0xCBF29CE484222325ULL;
    if (!fileName) return h;
    size_t len = 0u;
    while (fileName[len] != '\0' && len < 63u) {
        ++len;
    }
    if (len > 4u &&
        (fileName[len - 4u] == '.') &&
        (fileName[len - 3u] == 'd' || fileName[len - 3u] == 'D') &&
        (fileName[len - 2u] == 'l' || fileName[len - 2u] == 'L') &&
        (fileName[len - 1u] == 'l' || fileName[len - 1u] == 'L')) {
        len -= 4u;
    }
    for (size_t i = 0u; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(fileName[i]);
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<unsigned char>(c - 'A' + 'a');
        }
        h ^= static_cast<uint64_t>(c);
        h *= 0x100000001B3ULL;
    }
    return h;
}

static unsigned NormalizeSiteRva(uintptr_t retAddr, uintptr_t exeBase, uintptr_t dllBase, size_t dllSize)
{
    if (dllBase != 0 && dllSize != 0 && retAddr >= dllBase && retAddr < (dllBase + dllSize)) {
        return 0x80000000u | static_cast<unsigned>(retAddr - dllBase);
    }
    return static_cast<unsigned>(retAddr - exeBase);
}

// 0..32767, like the CRT's rand(). site = return address RVA of caller (exe RVA, or 0x80000000 | dllRVA).
// Callers inside loaded third-party user plugin DLLs (e.g. frontline.dll / FrontlineResources.dll)
// route to Determinism_PluginSiteRand by normalized plugin stem + RVA so ASLR never shifts site keys
// and third-party draws stay 100% isolated from engine t_sites / g_simDraws.
static int SiteRand(void* returnAddress)
{
    EnsureSelfDllBounds();
    const uintptr_t retAddr = reinterpret_cast<uintptr_t>(returnAddress);
    const uintptr_t exeAddr = reinterpret_cast<uintptr_t>(g_exeBase);
    constexpr size_t kMaxExeSpanBytes = 0x04000000u; // 64 MB (> SOVIET64.exe image size)
    const bool inSelfDll = (s_selfDllBase != 0 && s_selfDllSize != 0 &&
                            retAddr >= s_selfDllBase && retAddr < (s_selfDllBase + s_selfDllSize));
    const bool inExeSpan = (exeAddr != 0 && retAddr >= exeAddr && retAddr < (exeAddr + kMaxExeSpanBytes));
    if (!inExeSpan && !inSelfDll) {
        char plugFile[64] = {};
        uint32_t plugRva = 0u;
        if (PluginConflict_FindUserPluginAtAddress(returnAddress, plugFile, sizeof(plugFile), &plugRva)) {
            return static_cast<int>(Determinism_PluginSiteRand(HashUserPluginFileStem(plugFile), plugRva) & 0x7FFFu);
        }
    }
    const unsigned site = NormalizeSiteRva(retAddr, exeAddr, s_selfDllBase, s_selfDllSize);
    const DWORD tid = GetCachedThreadId();
    return SiteRandDraw(site, tid, IsSharedSimRngWindow(tid));
}

// ---------------------------------------------------------------------------
// Isolated Per-Plugin RNG & Virtual Clocks (TSM_SERVICE_DET_SANDBOX / Co-op SDK)
// 100% disjoint from t_sites / t_privateSites / g_simDraws / LedgerDraw.
// ---------------------------------------------------------------------------

static constexpr uint32_t kPluginSiteTableSize = 2048u;
static constexpr uint32_t kPluginSiteTableMask = kPluginSiteTableSize - 1u;
static constexpr uint64_t kPluginSiteEmptyKey  = 0ULL;
static constexpr uint32_t kPluginSiteMaxLoad   = 1536u;
static constexpr uint32_t kPluginSiteProbeLim  = 32u;

struct PluginSiteSlot {
    uint64_t key;
    uint32_t calls;
    uint32_t _pad;
};

struct PluginSiteTable {
    LONG epoch = 0;
    uint32_t count = 0;
    uint32_t dirtyIndices[kPluginSiteMaxLoad] = {};
    PluginSiteSlot slots[kPluginSiteTableSize] = {};
    std::unordered_map<uint64_t, uint32_t> overflow;
};

static SRWLOCK g_sharedPluginRandLock  = SRWLOCK_INIT;
static SRWLOCK g_privatePluginRandLock = SRWLOCK_INIT;
static PluginSiteTable g_sharedPluginSites;
static PluginSiteTable g_privatePluginSites;

static uint32_t NextPluginSiteCall(PluginSiteTable* table, uint64_t streamKey, LONG epoch)
{
    if (table->epoch != epoch) {
        for (uint32_t i = 0u; i < table->count; ++i) {
            const uint32_t dirtyIdx = table->dirtyIndices[i];
            table->slots[dirtyIdx].key = kPluginSiteEmptyKey;
            table->slots[dirtyIdx].calls = 0u;
        }
        table->count = 0u;
        table->overflow.clear();
        table->epoch = epoch;
    }
    const uint32_t baseIdx = static_cast<uint32_t>(streamKey) & kPluginSiteTableMask;
    for (uint32_t step = 0u; step < kPluginSiteProbeLim; ++step) {
        const uint32_t idx = (baseIdx + step) & kPluginSiteTableMask;
        PluginSiteSlot& slot = table->slots[idx];
        if (slot.key == streamKey) {
            return slot.calls++;
        }
        if (slot.key == kPluginSiteEmptyKey) {
            if (table->count < kPluginSiteMaxLoad) {
                slot.key = streamKey;
                slot.calls = 1u;
                table->dirtyIndices[table->count++] = idx;
                return 0u;
            }
            break;
        }
    }
    return table->overflow[streamKey]++;
}

uint32_t Determinism_PluginSiteRand(uint64_t pluginIdHash, uint32_t callSiteRva)
{
    const DWORD tid = GetCachedThreadId();
    const bool inPrivate = (t_privateDepth != 0u) || (tid == static_cast<DWORD>(g_privateWorker));
    const bool useShared = !inPrivate && (!g_active || IsSharedSimRngWindow(tid) || Commands_IsApplying());

    uint64_t streamKey = SplitMix(pluginIdHash ^ (static_cast<uint64_t>(callSiteRva) * 0x9E3779B97F4A7C15ULL));
    if (streamKey == kPluginSiteEmptyKey) {
        streamKey = 0xCBF29CE484222325ULL;
    }
    const LONG curEpoch = InterlockedCompareExchange(&g_epoch, 0, 0);
    uint32_t callOrdinal = 0u;
    if (useShared) {
        AcquireSRWLockExclusive(&g_sharedPluginRandLock);
        callOrdinal = NextPluginSiteCall(&g_sharedPluginSites, streamKey, curEpoch);
        ReleaseSRWLockExclusive(&g_sharedPluginRandLock);
    } else {
        AcquireSRWLockExclusive(&g_privatePluginRandLock);
        callOrdinal = NextPluginSiteCall(&g_privatePluginSites, streamKey, curEpoch);
        ReleaseSRWLockExclusive(&g_privatePluginRandLock);
    }
    const uint64_t mixed = SplitMix(g_seed ^ streamKey ^ (static_cast<uint64_t>(callOrdinal) * 0xD6E8FEB86659FD93ULL));
    return static_cast<uint32_t>((mixed >> 32) ^ (mixed & 0xFFFFFFFFULL));
}

static unsigned Determinism_SandboxPluginRandU32(unsigned long long pluginIdHash, unsigned callSiteRva)
{
    return static_cast<unsigned>(Determinism_PluginSiteRand(static_cast<uint64_t>(pluginIdHash),
                                                            static_cast<uint32_t>(callSiteRva)));
}

int Determinism_IsPluginSimWindowActive(void)
{
    if (!g_active) return 0;
    const DWORD tid = GetCachedThreadId();
    if (IsSharedSimRngWindow(tid)) return 1;
    if (t_privateDepth == 0u && tid != static_cast<DWORD>(g_privateWorker) && Commands_IsApplying()) {
        return 1;
    }
    return 0;
}

unsigned long long Determinism_VirtualTickMs(void)
{
    const unsigned long long stepCount = static_cast<unsigned long long>(g_stepCount);
    return 1000ULL + (stepCount * 1000ULL) / 30ULL;
}

long long Determinism_VirtualQpcCounter(long long realFreq)
{
    const long long freq = (realFreq > 0LL) ? realFreq : 10000000LL;
    const unsigned long long stepCount = static_cast<unsigned long long>(g_stepCount);
    const unsigned long long wholeSec = stepCount / 30ULL;
    const unsigned long long remSteps = stepCount % 30ULL;
    return freq + static_cast<long long>(wholeSec) * freq +
           (static_cast<long long>(remSteps) * freq) / 30LL;
}

long long Determinism_VirtualUnixTimeSec(void)
{
    const unsigned long long stepCount = static_cast<unsigned long long>(g_stepCount);
    return 1704067200LL + static_cast<long long>(stepCount / 30ULL);
}

bool Determinism_BindSandboxToHost(const TsmHost* host)
{
    static const TsmDetSandboxCallbacks kSandboxCallbacks = {
        sizeof(TsmDetSandboxCallbacks),
        &Determinism_IsPluginSimWindowActive,
        &Determinism_SandboxPluginRandU32,
        &Determinism_VirtualTickMs,
        &Determinism_VirtualQpcCounter,
        &Determinism_VirtualUnixTimeSec,
    };
    if (!host || !host->consume) return false;
    const TsmDetSandboxApi* api = static_cast<const TsmDetSandboxApi*>(
        host->consume(TSM_SERVICE_DET_SANDBOX, TSM_DET_SANDBOX_VERSION));
    if (!api || !api->setCallbacks) return false;
    return api->setCallbacks(&kSandboxCallbacks) != 0;
}

typedef int (__cdecl* RandFn)(void);
typedef void (__cdecl* SrandFn)(unsigned);
typedef unsigned (__cdecl* RandIntFn)(unsigned);
typedef float (__cdecl* RandFloatFn)(float, float);
typedef double (__cdecl* RandDoubleFn)(double, double);
typedef void (__cdecl* RandStartFn)(void);
static RandFn o_rand;
static SrandFn o_srand;
static RandIntFn o_randInt;
static RandFloatFn o_randFloat;
static RandDoubleFn o_randDouble;
static RandStartFn o_randStart;

// Same arithmetic as the engine's C3DRandom_* (C3DDLL64 0x77f10..0x77f80):
// Int = rand() % n, Float = rand() / 32767.0f * (b - a) + a, Double alike.
static __declspec(noinline) int __cdecl H_rand(void)
{
    if (!g_active) return o_rand();
    return SiteRand(_ReturnAddress());
}
static __declspec(noinline) void __cdecl H_srand(unsigned seed)
{
    if (!g_active) o_srand(seed);
}
static __declspec(noinline) unsigned __cdecl H_randInt(unsigned n)
{
    if (!g_active) return o_randInt(n);
    return (unsigned)SiteRand(_ReturnAddress()) % n;
}
static __declspec(noinline) float __cdecl H_randFloat(float a, float b)
{
    if (!g_active) return o_randFloat(a, b);
    return ((float)SiteRand(_ReturnAddress()) / 32767.0f) * (b - a) + a;
}
static __declspec(noinline) double __cdecl H_randDouble(double a, double b)
{
    if (!g_active) return o_randDouble(a, b);
    return ((double)SiteRand(_ReturnAddress()) / 32767.0) * (b - a) + a;
}
static __declspec(noinline) void __cdecl H_randStart(void)
{
    if (!g_active) o_randStart();
}

// ---------------------------------------------------------------------------
// Fixed timer
// ---------------------------------------------------------------------------

typedef void (*TimerStopFn)(void* timer);
static TimerStopFn o_timerStop, o_timerStart;
static std::atomic<int64_t> g_afterLateEndQpc{0};

// The frame loop's first call (105c90): the timer is started and rescaled for
// the game speed right after. The render thread must not be reading it then.
static void H_timerStart(void* timer)
{
    if ((BYTE*)timer == g_exeBase + GAME_TIMER_RVA) {
        if (TwoStates_HasPendingSessionHooksInstall()) {
            // Frame loop start runs before DetFrameLock acquires renderer + 0x80 (avoids AB-BA with render thread).
            SimPatches_WaitRenderForHookInstall();
            TwoStates_InstallPendingSessionHooksOnMainThread();
        }
        if (ModSync_HasPendingMainThreadWork()) {
            SimPatches_WaitRenderForHookInstall();
            ModSync_TickMainThread();
        }
        if (SaveSync_HasPendingPreSaveCitizenScrub()) {
            SimPatches_WaitRenderForHookInstall();
            SaveSync_DrainPreSaveCitizenScrubOnMainThread();
        }
    }
    if (g_active && (BYTE*)timer == g_exeBase + GAME_TIMER_RVA) {
        if (!Determinism_WorldLoading()) {
            const int64_t prevAfterLate = g_afterLateEndQpc.exchange(0, std::memory_order_relaxed);
            if (prevAfterLate > 0) {
                DiagPerf_Record(DIAG_PERF_INTERFRAME_GAP, DiagPerf_Now() - prevAfterLate);
            }
        }
        SimPatches_WaitRender(true);
    }
    o_timerStart(timer);
    if (!g_active && (BYTE*)timer == g_exeBase + GAME_TIMER_RVA &&
        (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_IsWorldLoaded()))) {
        SaveSync_EnforceWaitingLobbyHold();
    }
}

static void H_timerStop(void* timer)
{
    o_timerStop(timer);
    if (g_active && (BYTE*)timer == g_exeBase + GAME_TIMER_RVA) {
        *(float*)timer = DETERMINISM_FIXED_FPS;
        *(float*)((BYTE*)timer + 4) = DETERMINISM_FIXED_FPS;
        *(int*)((BYTE*)timer + 8) = (int)DETERMINISM_FIXED_FPS;
    }
}

// ---------------------------------------------------------------------------
// Threads and local input inside the simulation
// ---------------------------------------------------------------------------

// RVA of the function containing `addr` (follows chained unwind entries back
// to the primary one); 0 if it is not in the exe.
static DWORD ExeFunctionRva(void* addr)
{
    DWORD64 imageBase = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)addr, &imageBase, nullptr);
    if (!rf || (BYTE*)imageBase != g_exeBase) return 0;
    for (int i = 0; i < 8; i++) {
        BYTE* info = (BYTE*)imageBase + rf->UnwindData;
        const BYTE kChainInfo = 0x4; // UNW_FLAG_CHAININFO
        if (!((info[0] >> 3) & kChainInfo)) break;
        BYTE codes = info[2];
        rf = (PRUNTIME_FUNCTION)(info + 4 + ((codes + 1) & ~1) * 2);
    }
    return rf->BeginAddress;
}

// FUN_140139a70 decides from a held key and the real FPS whether all objects
// update this step or a third of them with a tripled step; FUN_140699420
// also reads a key. Under the layer both see "not pressed".
#define KEY_SIM_FUNC1_RVA 0x1523B0
#define KEY_SIM_FUNC2_RVA 0x6CCDC0

typedef bool (*GetKeyDownFn)(void* input, int key);
static GetKeyDownFn o_getKeyDown;

static constexpr size_t kKeyDownCacheSize = 32u;
struct KeyDownRetCacheEntry {
    const void* retAddr;
    DWORD fnRva;
    bool valid;
};
static thread_local KeyDownRetCacheEntry t_keyDownCache[kKeyDownCacheSize] = {};
static thread_local const BYTE* t_keyDownCacheBase = nullptr;

static bool IsKeyDownSuppressedCaller(const void* retAddr, bool* outCacheHit = nullptr)
{
    if (outCacheHit) *outCacheHit = false;
    if (t_keyDownCacheBase != g_exeBase) {
        for (size_t i = 0; i < kKeyDownCacheSize; ++i) {
            t_keyDownCache[i] = {};
        }
        t_keyDownCacheBase = g_exeBase;
    }
    const uintptr_t v = (uintptr_t)retAddr;
    const size_t slot = (size_t)(((v ^ (v >> 12)) * 0x9E3779B97F4A7C15ull) >> 59) & (kKeyDownCacheSize - 1u);
    KeyDownRetCacheEntry& entry = t_keyDownCache[slot];
    DWORD fn = 0;
    if (entry.valid && entry.retAddr == retAddr) {
        if (outCacheHit) *outCacheHit = true;
        fn = entry.fnRva;
    } else {
        fn = ExeFunctionRva(const_cast<void*>(retAddr));
        entry.retAddr = retAddr;
        entry.fnRva = fn;
        entry.valid = true;
    }
    return fn == KEY_SIM_FUNC1_RVA || fn == KEY_SIM_FUNC2_RVA;
}

static __declspec(noinline) bool H_getKeyDown(void* input, int key)
{
    if (g_active && IsKeyDownSuppressedCaller(_ReturnAddress())) {
        return false;
    }
    return o_getKeyDown(input, key);
}

// The off-road pathfinder (FUN_1405d0ae0, started by FUN_1406e1930 through
// _beginthread) hands its route back on whichever step it finishes. Under the
// layer it runs to completion inside the call, so the vehicle picks the route
// up on the next step everywhere. Its only other effect is the handle the
// caller stores - a permanently signalled event stands in for it.
typedef uintptr_t (__cdecl* BeginThreadFn)(void (__cdecl*)(void*), unsigned, void*);
static BeginThreadFn o_beginThread;
static HANDLE g_doneThreadHandle = nullptr;

static uintptr_t __cdecl H_beginThread(void (__cdecl* start)(void*), unsigned stackSize, void* arg)
{
    if (!g_active) return o_beginThread(start, stackSize, arg);
    start(arg);
    return (uintptr_t)g_doneThreadHandle;
}

// The "Filling" worker (FUN_1402593d0) runs alongside the rest of the
// simulation step in FUN_14030c790 and both modify vehicles and citizens.
// Under the layer the main thread waits for the worker right after starting
// it, so the two never overlap and always run in the same order.
// Threads: see engine_rva.h for FILLING_OBJ_RVA, FILLING_QUIT_OFFSET (+0x28),
// FILLING_DONE_OFFSET (+0x59), FILLING_START_EVENT_OFFSET (+0x60), and queues.

typedef BOOL (WINAPI* SetEventFn)(HANDLE);
typedef HANDLE (WINAPI* CreateEventWFn)(LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCWSTR);
typedef BOOL (WINAPI* ClipCursorFn)(const RECT*);
static SetEventFn o_setEvent;
static CreateEventWFn o_createEventW;
static ClipCursorFn o_clipCursor;

static void ClearStdVecEndSafe(BYTE* vecHdr)
{
    if (!vecHdr || !IsPointerLikeX64((uint64_t)(uintptr_t)vecHdr)) return;
    uint64_t bounds[2] = { 0, 0 };
    if (!SafeReadPod(vecHdr, &bounds)) return;
    if (bounds[1] != bounds[0]) {
        (void)SafeWritePod(vecHdr + sizeof(uint64_t), bounds[0]);
    }
}

static std::atomic<HANDLE> g_fillingStartEvent{ nullptr };
static SRWLOCK g_fillingCacheLock = SRWLOCK_INIT;
static uint64_t g_fillingCacheEpoch = 0;
static int g_fillingCreatingCount = 0;
static HANDLE g_fillingStaleEvent = nullptr;

static inline void Determinism_InvalidateFillingEventCache()
{
    AcquireSRWLockExclusive(&g_fillingCacheLock);
    ++g_fillingCacheEpoch;
    g_fillingStaleEvent = nullptr;
    g_fillingStartEvent.store(nullptr, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_fillingCacheLock);
}

static bool SafeReadAlignedPtr(const void* addr, uintptr_t* out)
{
    if (!addr || !out) return false;
    *out = 0;
    if ((reinterpret_cast<uintptr_t>(addr) & 7u) != 0u) {
        return SafeReadPod(addr, out);
    }
    uintptr_t val = 0;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        val = *reinterpret_cast<const volatile uintptr_t*>(addr);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (ok) {
        *out = val;
    } else {
        static std::atomic<int> s_safeReadAlignedFaults{ 0 };
        if (s_safeReadAlignedFaults.fetch_add(1, std::memory_order_relaxed) < 4) {
            DiagLog_Printf("DET", "SafeReadAlignedPtr guarded invalid read addr=0x%llX",
                           static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(addr)));
        }
    }
    return ok;
}

static HANDLE ReadCurrentFillingStartEventSafe()
{
    if (g_exeBase == nullptr) return nullptr;
    uintptr_t objAddr = 0;
    if (!SafeReadAlignedPtr(g_exeBase + FILLING_OBJ_RVA, &objAddr) ||
        !IsPointerLikeX64(static_cast<uint64_t>(objAddr))) {
        return nullptr;
    }
    BYTE* obj = reinterpret_cast<BYTE*>(objAddr);
    uintptr_t evRaw = 0;
    if (!SafeReadAlignedPtr(obj + FILLING_START_EVENT_OFFSET, &evRaw)) return nullptr;
    return reinterpret_cast<HANDLE>(evRaw);
}

void Determinism_ClearFillingWorkQueues(unsigned char* exeBase)
{
    Determinism_InvalidateFillingEventCache();
    BYTE* base = exeBase ? exeBase : g_exeBase;
    if (!base) return;
    ClearStdVecEndSafe(base + VEC_FILLING_VEHICLES_BEGIN_RVA);
    uint64_t queuePtr = 0;
    if (SafeReadPod(base + FILLING_QUEUE_PTR_RVA, &queuePtr) && IsPointerLikeX64(queuePtr)) {
        ClearStdVecEndSafe(reinterpret_cast<BYTE*>(static_cast<uintptr_t>(queuePtr)) + 0x60u);
    }
    uint64_t pathsPtr = 0;
    if (SafeReadPod(base + FILLING_PATHS_PTR_RVA, &pathsPtr) && IsPointerLikeX64(pathsPtr)) {
        ClearStdVecEndSafe(reinterpret_cast<BYTE*>(static_cast<uintptr_t>(pathsPtr)) + 0x40u);
    }
}

static BOOL WINAPI H_clipCursor(const RECT* /*lpRect*/)
{
    // Never trap the mouse cursor inside a single window rectangle so the user
    // can freely move between side-by-side windows or second monitors without Alt-Tab.
    return o_clipCursor ? o_clipCursor(nullptr) : TRUE;
}

static HANDLE WINAPI H_createEventW(LPSECURITY_ATTRIBUTES attr, BOOL manualReset, BOOL initialState, LPCWSTR name)
{
    // SOVIET64.exe creates L"RenderStart", L"RenderFinished", and L"FillingrStart"
    // as named Win32 kernel events (0x47D22D, 0x47D248, 0x2592EA). When two game
    // instances run on the same PC (Dual-Window Testbed), both processes open the
    // same kernel event objects and signal/reset each other's RenderThread, MainThread,
    // and Filling worker thread! Stripping `name` makes each event anonymous and
    // strictly private to this process.
    const bool isFillingStart = (name && wcscmp(name, L"FillingrStart") == 0);
    if (isFillingStart) {
        const HANDLE prevObjEvent = ReadCurrentFillingStartEventSafe();
        AcquireSRWLockExclusive(&g_fillingCacheLock);
        ++g_fillingCacheEpoch;
        ++g_fillingCreatingCount;
        const HANDLE prevCached = g_fillingStartEvent.exchange(nullptr, std::memory_order_acq_rel);
        if (prevObjEvent != nullptr) {
            g_fillingStaleEvent = prevObjEvent;
        } else if (prevCached != nullptr) {
            g_fillingStaleEvent = prevCached;
        }
        ReleaseSRWLockExclusive(&g_fillingCacheLock);
    }
    if (name && name[0]) {
        Logf("republicmp  DETERMINISM: isolated named engine event '%ls' to process-private anonymous event", name);
    }
    HANDLE ret = o_createEventW ? o_createEventW(attr, manualReset, initialState, nullptr)
                                : CreateEventW(attr, manualReset, initialState, nullptr);
    if (isFillingStart) {
        AcquireSRWLockExclusive(&g_fillingCacheLock);
        ++g_fillingCacheEpoch;
        if (g_fillingCreatingCount > 0) --g_fillingCreatingCount;
        if (ret == nullptr || ret == g_fillingStaleEvent) {
            g_fillingStaleEvent = nullptr;
        }
        ReleaseSRWLockExclusive(&g_fillingCacheLock);
    }
    return ret;
}

static bool HandleSetEventFillingCheck(HANDLE h, bool* outMatchedFilling, bool* outUsedFastSkip, BYTE** outWaitObj)
{
    if (outMatchedFilling) *outMatchedFilling = false;
    if (outUsedFastSkip) *outUsedFastSkip = false;
    if (outWaitObj) *outWaitObj = nullptr;
    if (!h || g_exeBase == nullptr) return false;

    const HANDLE cached = g_fillingStartEvent.load(std::memory_order_acquire);
    if (cached != nullptr && h != cached) {
        if (outUsedFastSkip) *outUsedFastSkip = true;
        return false;
    }

    AcquireSRWLockExclusive(&g_fillingCacheLock);
    const uint64_t epochBefore = g_fillingCacheEpoch;
    const bool creatingNow = (g_fillingCreatingCount > 0);
    const HANDLE staleEvent = g_fillingStaleEvent;
    ReleaseSRWLockExclusive(&g_fillingCacheLock);

    uintptr_t objAddr = 0;
    if (!SafeReadAlignedPtr(g_exeBase + FILLING_OBJ_RVA, &objAddr) ||
        !IsPointerLikeX64(static_cast<uint64_t>(objAddr))) {
        Determinism_InvalidateFillingEventCache();
        return false;
    }
    BYTE* obj = reinterpret_cast<BYTE*>(objAddr);
    uintptr_t startEventRaw = 0;
    if (!SafeReadAlignedPtr(obj + FILLING_START_EVENT_OFFSET, &startEventRaw) || startEventRaw == 0u) {
        Determinism_InvalidateFillingEventCache();
        return false;
    }
    HANDLE startEvent = reinterpret_cast<HANDLE>(startEventRaw);
    BYTE quitting = 0;
    if (!SafeReadPod(obj + FILLING_QUIT_OFFSET, &quitting)) {
        Determinism_InvalidateFillingEventCache();
        return false;
    }
    if (quitting != 0) {
        // Crash B: UnloadWorld (0x294B80 -> 0x2592C0) sets quit=1 and wakes Filling
        // after Determinism_SetActive(false) may already have run. Clear any stale/freed
        // vehicle pointers from Filling's queues BEFORE waking the worker thread, and
        // never cache a dying startEvent (even on unrelated SetEvent calls).
        Determinism_InvalidateFillingEventCache();
        if (h == startEvent) {
            if (outMatchedFilling) *outMatchedFilling = true;
            Determinism_ClearFillingWorkQueues(g_exeBase);
            Logf("republicmp  CRASH_FIX_B: cleared Filling queues before worker shutdown SetEvent");
        }
        return false;
    }
    if (!creatingNow && startEvent != staleEvent) {
        AcquireSRWLockExclusive(&g_fillingCacheLock);
        if (g_fillingCacheEpoch == epochBefore && g_fillingCreatingCount == 0 &&
            startEvent != g_fillingStaleEvent) {
            g_fillingStaleEvent = nullptr;
            g_fillingStartEvent.store(startEvent, std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&g_fillingCacheLock);
    }
    if (h != startEvent) return false;

    if (outMatchedFilling) *outMatchedFilling = true;
    if (outWaitObj) *outWaitObj = obj;
    return g_active;
}

static BOOL WINAPI H_setEvent(HANDLE h)
{
    BYTE* waitObj = nullptr;
    const bool shouldWait = HandleSetEventFillingCheck(h, nullptr, nullptr, &waitObj);
    if (shouldWait && waitObj != nullptr) {
        DWORD workerTid = 0;
        (void)SafeReadPod(waitObj + FILLING_WORKER_TID_OFFSET, &workerTid);
        g_fillingWorkerTid.store(workerTid, std::memory_order_release);
        g_workerPhase.store(true, std::memory_order_release);
    }
    BOOL r = o_setEvent ? o_setEvent(h) : TRUE;
    if (shouldWait && waitObj != nullptr) {
        if (r) {
            volatile BYTE* done = waitObj + FILLING_DONE_OFFSET;
            volatile BYTE* quitPtr = waitObj + FILLING_QUIT_OFFSET;
            while (!*done && !*quitPtr) YieldProcessor();
        }
        g_workerPhase.store(false, std::memory_order_release);
    }
    return r;
}

// ---------------------------------------------------------------------------
// Math
// ---------------------------------------------------------------------------

struct MathImport { const char* name; void* impl; };

// This DLL's static CRT (/MT): identical code on every machine.
static const MathImport kMath[] = {
    { "sin",    (void*)static_cast<double (*)(double)>(&sin) },
    { "cos",    (void*)static_cast<double (*)(double)>(&cos) },
    { "acos",   (void*)static_cast<double (*)(double)>(&acos) },
    { "log",    (void*)static_cast<double (*)(double)>(&log) },
    { "floor",  (void*)static_cast<double (*)(double)>(&floor) },
    { "sqrt",   (void*)static_cast<double (*)(double)>(&sqrt) },
    { "pow",    (void*)static_cast<double (*)(double, double)>(&pow) },
    { "fmod",   (void*)static_cast<double (*)(double, double)>(&fmod) },
    { "sinf",   (void*)static_cast<float (*)(float)>(&sinf) },
    { "cosf",   (void*)static_cast<float (*)(float)>(&cosf) },
    { "tanf",   (void*)static_cast<float (*)(float)>(&tanf) },
    { "asinf",  (void*)static_cast<float (*)(float)>(&asinf) },
    { "acosf",  (void*)static_cast<float (*)(float)>(&acosf) },
    { "atanf",  (void*)static_cast<float (*)(float)>(&atanf) },
    { "sqrtf",  (void*)static_cast<float (*)(float)>(&sqrtf) },
    { "floorf", (void*)static_cast<float (*)(float)>(&floorf) },
    { "ceilf",  (void*)static_cast<float (*)(float)>(&ceilf) },
    { "expf",   (void*)static_cast<float (*)(float)>(&expf) },
    { "log10f", (void*)static_cast<float (*)(float)>(&log10f) },
    { "atan2f", (void*)static_cast<float (*)(float, float)>(&atan2f) },
    { "powf",   (void*)static_cast<float (*)(float, float)>(&powf) },
    { "fmodf",  (void*)static_cast<float (*)(float, float)>(&fmodf) },
    { "lroundf", (void*)static_cast<long (*)(float)>(&lroundf) },
};

// Once, on first activation: both machines then run the same math code.
static void RedirectMath()
{
    if (g_mathRedirected) return;
    g_mathRedirected = true;
    (void)_set_FMA3_enable(0);
    int patched = 0;
    for (const MathImport& m : kMath) {
        void* orig = nullptr;
        char label[48];
        _snprintf_s(label, sizeof(label), _TRUNCATE, "math %s", m.name);
        if (FindIatSlot(g_exe, DLL_CRT_MATH, m.name) && PatchIat(g_exe, DLL_CRT_MATH, m.name, m.impl, &orig, label))
            patched++;
        if (g_engine && FindIatSlot(g_engine, DLL_CRT_MATH, m.name) &&
            PatchIat(g_engine, DLL_CRT_MATH, m.name, m.impl, &orig, label))
            patched++;
    }
    Logf("republicmp  DETERMINISM: %d math imports redirected to the built-in CRT (FMA3 off)", patched);
}

// ---------------------------------------------------------------------------
// Step and load hooks, probe state
// ---------------------------------------------------------------------------

typedef void (*SimStepFn)(__int64 world);
typedef void (*LoadWorldFn)(void);
static SimStepFn o_simStep;
static LoadWorldFn o_loadWorld;

enum ProbeState { PROBE_IDLE = 0, PROBE_WAIT_LOAD, PROBE_RUNNING, PROBE_RUN_DONE, PROBE_FAILED };
static volatile LONG g_probeState = PROBE_IDLE;

static inline LONG GetProbeState()
{
    return InterlockedCompareExchange((volatile LONG*)&g_probeState, 0, 0);
}
static volatile bool g_probeBusy = false;
static int g_probeSteps = 0, g_probeInterval = 60, g_probeRun = 0;
static int g_probeSpeed = 1;
static bool g_probeFuzz = false;
// Lockstep session (session/save_sync): the next load starts the shared
// simulation; then ticks come from the host (lockstep/lockstep_net).
static volatile bool g_sessionLoadPending = false;
static volatile bool g_sessionRunning = false;
static volatile bool g_sessionArmed = false; // BeginSession turned the layer on for a session
static volatile bool g_postLoadInitPending = false;
static bool g_sessionHost = false;
static std::atomic<uint64_t> g_pendingHotJoinTick{ 0ULL };
#define LOCKSTEP_SEED 0x5EED10C557E90001ull
static bool g_probeRecord = false;
static size_t g_commandsRecorded = 0, g_commandsReplayed = 0;
static bool g_frameStep = false, g_frameEarly = false, g_frameFault = false, g_haveStep = false;
static bool g_framesReady = false, g_paused = false, g_buttonsArmed = false;
static int g_tickSpeed = 1, g_requestedSpeed = 1;
// Lockstep tick speeds: 1 normal, 2 fast, 3 Hyper (max allowed speed). Speeds > 3
// (Plaid / LCtrl+Numpad2) are blocked; holding the UI fast button caps at Hyper.
static int g_remoteBoost = 0;
static std::atomic<int> g_lastSentBoost{ 0 };
static std::atomic<int> g_smokeBoostOverride{ -1 };
static std::atomic<int> g_pendingPauseTarget{ -1 };
static std::atomic<ULONGLONG> g_lastBlockedSpeedToastMs{ 0ULL };
static volatile LONG g_uiButtonSpeed = -1;
static volatile LONG g_uiFastHeld = 0;

// This PC's boost from allowed inputs: 0 none, 1 Hyper (LCtrl+Numpad1 or UI fast button held).
static int LocalBoost()
{
    const int smokeBoost = g_smokeBoostOverride.load(std::memory_order_acquire);
    if (smokeBoost >= 0) return smokeBoost > 0 ? 1 : 0;
    if (!g_exeBase) return 0;
    const BYTE* keys = g_exeBase + KEYS_RVA;
    if (keys[KEY_LCTRL] && keys[KEY_NUMPAD1]) return 1;
    if (g_exeBase[FAST_HELD_RVA] || g_uiFastHeld != 0) return 1;
    return 0;
}

// The game's own speed (world +5a4) for a tick speed: Hyper runs on speed 2 with a smaller step.
static int GameSpeedOf(int tickSpeed) { return tickSpeed > 2 ? 2 : tickSpeed; }
static unsigned g_holdsLeft = 0, g_menuFrames = 0;
static unsigned long long g_holdCount[2] = {}, g_speedChanges[2] = {};
static volatile LONG g_pauseRequests = 0;
static unsigned g_tickTimer[4] = {}, g_uiTimer[4] = {};
static LARGE_INTEGER g_frameClock = {}, g_frameFrequency = {};
static constexpr double kDefaultTickIntervalSec = 1.0 / static_cast<double>(DETERMINISM_FIXED_FPS);
static double g_tickDebt = 0;
static double g_subTickAlpha = 0;
static double g_emaTickIntervalSec = kDefaultTickIntervalSec;
static double g_lastFrameDtSec = kDefaultTickIntervalSec;
static LARGE_INTEGER g_lastStepClock = {};
static bool g_haveLastStepClock = false;
static bool g_stalledSinceLastStep = false;
// For the hang report: frames started and where the current one stands
// (1 Prepare, 2 step Early, 3 held Early, 4 after Early, 5 Late, 6 after Late).
static volatile unsigned long long g_frameBeats = 0;
static volatile LONG g_framePhase = 0;
static const int kSpeedSentinel = 0x52424E53;
static void ResetFrames();
static unsigned long long g_runStep = 0;

struct ProbeSample {
    unsigned long long step;
    StateSummary s;
    unsigned long long draws, drawHash; // the simulation thread's random numbers so far
    int population;                     // world+0xc720
};
static ProbeSample g_samples[2][PROBE_MAX_SAMPLES];
static int g_sampleCount[2];

// Run 1 keeps every building and citizen at every sample (within a memory
// budget); run 2 compares its own at the same sample and logs the first
// objects that differ - which building, which field, both values.
#define PROBE_DETAIL_BUDGET (256ull << 20)
#define PROBE_DETAIL_LINES 12
static std::vector<std::vector<BuildingRecord>> g_detailBuildings;
static std::vector<std::vector<CitizenRecord>> g_detailCitizens;
static std::vector<std::vector<VehicleRecord>> g_detailVehicles;
static unsigned long long g_detailBytes = 0;
static bool g_detailFull = false, g_reportedBuildings = false, g_reportedCitizens = false, g_reportedVehicles = false;

static bool SameFloat(float a, float b) { return memcmp(&a, &b, 4) == 0; }

static void CompareBuildings(int sample, const std::vector<BuildingRecord>& a, const std::vector<BuildingRecord>& b)
{
    if (g_reportedBuildings) return;
    size_t n = a.size() < b.size() ? a.size() : b.size();
    int lines = 0;
    for (size_t i = 0; i < n && lines < PROBE_DETAIL_LINES; i++) {
        const BuildingRecord& x = a[i];
        const BuildingRecord& y = b[i];
        bool same = x.index == y.index && x.category == y.category && memcmp(x.pos, y.pos, 12) == 0 &&
                    SameFloat(x.progress, y.progress) && SameFloat(x.produced, y.produced) && x.workers == y.workers &&
                    x.storage == y.storage;
        if (same) continue;
        if (!lines)
            Logf("republicmp  PROBE: buildings first differ at step %llu (sample %d), %zu/%zu listed - run 1 / run 2:",
                 g_samples[0][sample].step, sample + 1, a.size(), b.size());
        Logf("republicmp  PROBE:   #%zu index %d/%d category %d at (%.2f,%.2f,%.2f): progress %.6f/%.6f produced %.6f/%.6f "
             "workers %d/%d storage %s", i, x.index, y.index, x.category, x.pos[0], x.pos[1], x.pos[2], x.progress,
             y.progress, x.produced, y.produced, x.workers, y.workers, x.storage == y.storage ? "same" : "DIFFERENT");
        if (x.storage != y.storage) {
            int ns = x.slots > y.slots ? x.slots : y.slots;
            for (int s = 0; s < ns && s < RECORD_SLOTS; s++)
                if (x.slotEntries[s] != y.slotEntries[s] || !SameFloat(x.slotAmount[s], y.slotAmount[s]))
                    Logf("republicmp  PROBE:     storage slot %d: %d/%d entries, amount %.6f/%.6f", s, x.slotEntries[s],
                         y.slotEntries[s], x.slotAmount[s], y.slotAmount[s]);
        }
        lines++;
    }
    if (lines || a.size() != b.size()) {
        if (!lines) Logf("republicmp  PROBE: buildings first differ at step %llu: %zu/%zu listed", g_samples[0][sample].step,
                         a.size(), b.size());
        g_reportedBuildings = true;
    }
}

template <typename RecordT, typename SameFn, typename LogFn>
static void CompareSampleRecords(const char* kindLabel, bool& reportedFlag, int sample,
                                 const std::vector<RecordT>& a, const std::vector<RecordT>& b,
                                 SameFn isSame, LogFn logDiff)
{
    if (reportedFlag) return;
    size_t n = a.size() < b.size() ? a.size() : b.size();
    int lines = 0;
    for (size_t i = 0; i < n && lines < PROBE_DETAIL_LINES; i++) {
        if (isSame(a[i], b[i])) continue;
        if (!lines) {
            Logf("republicmp  PROBE: %s first differ at step %llu (sample %d), %zu/%zu listed - run 1 / run 2:",
                 kindLabel, g_samples[0][sample].step, sample + 1, a.size(), b.size());
        }
        logDiff(i, a[i], b[i]);
        lines++;
    }
    if (lines || a.size() != b.size()) {
        if (!lines) {
            Logf("republicmp  PROBE: %s first differ at step %llu: %zu/%zu listed",
                 kindLabel, g_samples[0][sample].step, a.size(), b.size());
        }
        reportedFlag = true;
    }
}

static void CompareCitizens(int sample, const std::vector<CitizenRecord>& a, const std::vector<CitizenRecord>& b)
{
    CompareSampleRecords(
        "citizens", g_reportedCitizens, sample, a, b,
        [](const CitizenRecord& x, const CitizenRecord& y) {
            return x.home == y.home && SameFloat(x.age, y.age) && memcmp(x.pos, y.pos, 12) == 0;
        },
        [](size_t i, const CitizenRecord& x, const CitizenRecord& y) {
            Logf("republicmp  PROBE:   #%zu home %d/%d age %.6f/%.6f at (%.2f,%.2f,%.2f)/(%.2f,%.2f,%.2f)",
                 i, x.home, y.home, x.age, y.age, x.pos[0], x.pos[1], x.pos[2], y.pos[0], y.pos[1], y.pos[2]);
        });
}

static void CompareVehicles(int sample, const std::vector<VehicleRecord>& a, const std::vector<VehicleRecord>& b)
{
    CompareSampleRecords(
        "vehicles", g_reportedVehicles, sample, a, b,
        [](const VehicleRecord& x, const VehicleRecord& y) {
            return x.index == y.index && memcmp(x.pos, y.pos, 12) == 0 && x.cargo == y.cargo;
        },
        [](size_t i, const VehicleRecord& x, const VehicleRecord& y) {
            Logf("republicmp  PROBE:   #%zu vehicle %d/%d at (%.3f,%.3f,%.3f)/(%.3f,%.3f,%.3f) cargo %s",
                 i, x.index, y.index, x.pos[0], x.pos[1], x.pos[2], y.pos[0], y.pos[1], y.pos[2],
                 x.cargo == y.cargo ? "same" : "DIFFERENT");
        });
}

// Main thread, at a sample.
static void RecordDetail(int run, int sample)
{
    std::vector<BuildingRecord> buildings;
    std::vector<CitizenRecord> citizens;
    std::vector<VehicleRecord> vehicles;
    if (!StateHash_BuildingRecords(buildings) || !StateHash_CitizenRecords(citizens) ||
        !StateHash_VehicleRecords(vehicles))
        return;
    if (run == 0) {
        if (g_detailFull) return;
        g_detailBytes += buildings.size() * sizeof(BuildingRecord) + citizens.size() * sizeof(CitizenRecord) +
                         vehicles.size() * sizeof(VehicleRecord);
        if (g_detailBytes > PROBE_DETAIL_BUDGET) {
            g_detailFull = true;
            Logf("republicmp  PROBE: per-object detail kept for the first %d samples only (memory budget)", sample);
            return;
        }
        g_detailBuildings.push_back(std::move(buildings));
        g_detailCitizens.push_back(std::move(citizens));
        g_detailVehicles.push_back(std::move(vehicles));
        return;
    }
    if (sample >= (int)g_detailBuildings.size()) return;
    CompareBuildings(sample, g_detailBuildings[sample], buildings);
    CompareCitizens(sample, g_detailCitizens[sample], citizens);
    CompareVehicles(sample, g_detailVehicles[sample], vehicles);
}

// Every random number drawn inside Early (main thread and early worker), in
// order: run 1 records them, run 2 checks each against run 1's as it is
// drawn and logs the first that differs - its step, the game's call site
// (exe RVA of the return address) and the draws before it.
struct LedgerEntry {
    unsigned step;
    unsigned site;
    unsigned short value;
    unsigned char worker;
    unsigned char pad;
};
#define PROBE_LEDGER_MAX 4000000
static std::vector<LedgerEntry> g_ledger;
static size_t g_ledgerPos = 0;
static bool g_ledgerReported = false, g_ledgerFull = false;
static SRWLOCK g_ledgerLock = SRWLOCK_INIT;

static void LedgerDraw(unsigned site, int value, bool worker)
{
    if (GetProbeState() != PROBE_RUNNING) return;
    LedgerEntry e = { (unsigned)g_runStep, site, (unsigned short)value, (unsigned char)(worker ? 1 : 0), 0 };
    AcquireSRWLockExclusive(&g_ledgerLock);
    if (g_probeRun == 0) {
        if (g_ledger.size() < PROBE_LEDGER_MAX) g_ledger.push_back(e);
        else g_ledgerFull = true;
    } else if (!g_ledgerReported && g_ledgerPos < g_ledger.size()) {
        const LedgerEntry& r = g_ledger[g_ledgerPos];
        if (r.step != e.step || r.site != e.site || r.value != e.value || r.worker != e.worker) {
            g_ledgerReported = true;
            Logf("republicmp  PROBE: random numbers first differ at draw %zu: run 1 step %u site exe+0x%X value %u %s | "
                 "run 2 step %u site exe+0x%X value %u %s", g_ledgerPos, r.step, r.site, r.value, r.worker ? "worker" : "main",
                 e.step, e.site, e.value, e.worker ? "worker" : "main");
            size_t from = g_ledgerPos > 8 ? g_ledgerPos - 8 : 0;
            for (size_t i = from; i < g_ledgerPos; i++)
                Logf("republicmp  PROBE:   before it: draw %zu step %u site exe+0x%X value %u %s", i, g_ledger[i].step,
                     g_ledger[i].site, g_ledger[i].value, g_ledger[i].worker ? "worker" : "main");
        } else {
            g_ledgerPos++;
        }
    }
    ReleaseSRWLockExclusive(&g_ledgerLock);
}

static void ResetDetail()
{
    std::vector<LedgerEntry>().swap(g_ledger);
    g_ledgerPos = 0;
    g_ledgerReported = g_ledgerFull = false;
    std::vector<std::vector<BuildingRecord>>().swap(g_detailBuildings);
    std::vector<std::vector<CitizenRecord>>().swap(g_detailCitizens);
    std::vector<std::vector<VehicleRecord>>().swap(g_detailVehicles);
    g_detailBytes = 0;
    g_detailFull = g_reportedBuildings = g_reportedCitizens = g_reportedVehicles = false;
    ProbeTrace_Reset();
    ProbeWatch_Reset();
}

static INIT_ONCE g_statusLockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_statusLock;
static char g_probeStatus[320] = "not run yet";

static void SetProbeStatus(const char* fmt, ...)
{
    char body[320];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(body, sizeof(body), _TRUNCATE, fmt, ap);
    va_end(ap);
    TsmEnsureCriticalSection(&g_statusLockOnce, &g_statusLock);
    EnterCriticalSection(&g_statusLock);
    strcpy_s(g_probeStatus, body);
    LeaveCriticalSection(&g_statusLock);
    Logf("republicmp  PROBE: %s", body);
}

// Frame counters and static accumulation timers/caches outside the world/save that are never
// reset by MasterLoad: a load otherwise starts from whatever previous frames left.
// - 0x9E03B8: building pass mod-3 frame counter (0x155492 inc, 0x15651A read)
// - 0x9E0400: Early pass agent-bucket counter (0x32B43E..0x32B4D8)
// - MIDDAY_PRICE_TIMER_RVA (0x9E0828): float timer in 0x3533E0 triggering price recalc
// - 0x9E039D / 0x9E03C0 / 0x9E03C8: static target cache in 0x25DBC4 gating C3DRandom_Int draws
static const unsigned int kFrameCounters[] = { 0x9E03B8u, 0x9E0400u, MIDDAY_PRICE_TIMER_RVA };

static void ResetFrameCounters(BYTE* exeBase, bool logChanges)
{
    if (!exeBase) return;
    const uint32_t zero32 = 0u;
    for (unsigned int rva : kFrameCounters) {
        if (rva == MIDDAY_PRICE_TIMER_RVA) {
            float prev = 0.0f;
            if (SafeReadPod(exeBase + rva, &prev) && logChanges) {
                Logf("republicmp  PROBE: frame timer exe+0x%X was %.6f - set to 0.0", rva, prev);
            }
        } else {
            int prev = 0;
            if (SafeReadPod(exeBase + rva, &prev) && logChanges) {
                Logf("republicmp  PROBE: frame counter exe+0x%X was %d - set to 0", rva, prev);
            }
        }
        (void)SafeWritePod(exeBase + rva, zero32);
    }
    const uint8_t zero8 = 0u;
    const uint64_t zero64 = 0ull;
    (void)SafeWritePod(exeBase + STATIC_TARGET_CACHE_SIDE_RVA, zero8);
    (void)SafeWritePod(exeBase + STATIC_TARGET_CACHE_PTR_RVA, zero64);
    (void)SafeWritePod(exeBase + STATIC_TARGET_CACHE_IDX_RVA, zero64);
}

void Determinism_ResetFrameCountersForTest(unsigned char* exeBase)
{
    ResetFrameCounters(exeBase, false);
}

// The exe's writable section (.data), compared between the two runs right
// after the load: whatever differs there is state the save does not restore.
#define DATA_RVA 0x9DC000
#define DATA_SIZE 0xC47E8
#define DATA_DIFF_LINES 150
#define DATA_DIFF_LINES_REST 40
#define WORLD_RVA_PROBE 0xA1EF20
#define WORLD_SIZE_PROBE 0x15000 // up to +0x14d38 and a little beyond
static std::vector<BYTE> g_dataSnapshot;

// A qword that looks like a user-mode heap pointer (each load allocates anew,
// so pointers always differ - not state the simulation compares).
static bool PointerLike(unsigned long long q)
{
    unsigned hi = (unsigned)(q >> 32);
    return hi >= 0x1 && hi <= 0x7fff && (unsigned)q != 0;
}

struct DataDiffTotals {
    int ranges, pointers, lines;
    size_t bytes;
};

// Differing non-pointer qword runs of .data in [from, to), logged up to maxLines.
static void ScanData(size_t from, size_t to, int maxLines, DataDiffTotals& t)
{
    const BYTE* now = g_exeBase + DATA_RVA;
    const BYTE* was = g_dataSnapshot.data();
    int lines = 0;
    for (size_t i = from; i + 8 <= to;) {
        unsigned long long a = *(const unsigned long long*)(was + i), b = *(const unsigned long long*)(now + i);
        if (a == b) { i += 8; continue; }
        if (PointerLike(a) && PointerLike(b)) { t.pointers++; i += 8; continue; }
        size_t start = i;
        i += 8;
        while (i + 8 <= to) { // the run of differing, non-pointer qwords
            unsigned long long x = *(const unsigned long long*)(was + i), y = *(const unsigned long long*)(now + i);
            if (x == y || (PointerLike(x) && PointerLike(y))) break;
            i += 8;
        }
        size_t len = i - start;
        t.ranges++;
        t.bytes += len;
        if (lines < maxLines) {
            char ha[3 * 16 + 1] = "", hb[3 * 16 + 1] = "";
            for (size_t k = 0; k < len && k < 16; k++) {
                _snprintf_s(ha + 3 * k, 4, _TRUNCATE, "%02x ", was[start + k]);
                _snprintf_s(hb + 3 * k, 4, _TRUNCATE, "%02x ", now[start + k]);
            }
            unsigned rva = (unsigned)(DATA_RVA + start);
            char where[32];
            if (rva >= WORLD_RVA_PROBE && rva < WORLD_RVA_PROBE + WORLD_SIZE_PROBE)
                _snprintf_s(where, sizeof(where), _TRUNCATE, "world+0x%X", rva - WORLD_RVA_PROBE);
            else
                _snprintf_s(where, sizeof(where), _TRUNCATE, "exe+0x%X", rva);
            Logf("republicmp  PROBE:   .data %s (%zu bytes): run 1 %s| run 2 %s", where, len, ha, hb);
            lines++;
            t.lines++;
        }
    }
}

// The world object first (that is what the save restores), then the rest.
static void CompareData()
{
    const size_t worldFrom = WORLD_RVA_PROBE - DATA_RVA, worldTo = worldFrom + WORLD_SIZE_PROBE;
    DataDiffTotals world = {}, rest = {};
    ScanData(worldFrom, worldTo, DATA_DIFF_LINES, world);
    Logf("republicmp  PROBE: right after the load, the world object differs between the runs in %d range(s) / %zu byte(s), "
         "besides %d heap pointer(s)", world.ranges, world.bytes, world.pointers);
    ScanData(0, worldFrom, DATA_DIFF_LINES_REST, rest);
    ScanData(worldTo, DATA_SIZE, DATA_DIFF_LINES_REST - rest.lines, rest);
    Logf("republicmp  PROBE: the rest of .data differs in %d range(s) / %zu byte(s), besides %d heap pointer(s)%s",
         rest.ranges, rest.bytes, rest.pointers, rest.ranges > rest.lines ? " (first ones listed above)" : "");
}

// The game's search routine (424430) keeps its work and results in three
// vectors of the world (+14478, +14490, +144a8: 8-, 4- and 0x68-byte
// entries), and the chooser (420350) picks from the results. A load does not
// empty them, so the first choice after it saw what the earlier game last
// searched. Each probe run starts with them empty (capacity kept).
#define SEARCH_POOL_OFFSET 0x14530
static void EmptySearchPool()
{
    BYTE* pool = g_exeBase + WORLD_RVA_PROBE + SEARCH_POOL_OFFSET;
    static const size_t strides[3] = { 8, 4, 0x68 };
    long long counts[3] = {};
    for (int v = 0; v < 3; v++) {
        BYTE** header = (BYTE**)(pool + v * 0x18);
        if (header[0] && header[1] >= header[0]) counts[v] = (header[1] - header[0]) / (long long)strides[v];
        header[1] = header[0];
    }
    Logf("republicmp  PROBE: search pool after the load: %lld / %lld / %lld entries - emptied", counts[0], counts[1], counts[2]);
}

static volatile bool g_inLoadWorldCall = false;
static std::atomic<uint64_t> g_loadStartedCount{0};
static std::atomic<uint64_t> g_loadCompletedCount{0};

// Verified against SOVIET64.exe v1.2.0.9 (0x2AA161, 0x2AAA23, 0x2AAAD8, 0x88258E, 0x8829BF)
// and C3DDLL64.dll C3D_CONFIGURATOR::GetValueInteger (0x56D30):
// Global C3D_CONFIGURATOR at exe+0xA07FD0 holds std::vector<ConfigEntry> (stride 0x90):
//   +0x00 char name[0x40], +0x40 int32_t type (0 = int), +0x44 int32_t intValue.
// Missing keys return 0, so normalizing any existing integer entry for these 3 per-PC
// config.ini Workshop switches to 0 during Co-op LoadWorld guarantees identical catalog
// enumeration across Host and Client while leaving Singleplayer untouched.
static constexpr uintptr_t kConfiguratorRva = 0xA07FD0u;
static constexpr size_t    kConfiguratorEntryStride = 0x90u;
static constexpr size_t    kConfiguratorNameBytes = 0x40u;
static constexpr size_t    kConfiguratorTypeOff = 0x40u;
static constexpr size_t    kConfiguratorIntValOff = 0x44u;
static constexpr int32_t   kConfiguratorTypeInt = 0;
static constexpr size_t    kConfiguratorMaxEntries = 4096u;
static constexpr size_t    kMaxSavedWorkshopCfgSlots = 12u;

struct SavedWorkshopConfigSlot {
    const char* key;
    size_t      entryIndex;
    int32_t     origValue;
};

struct CoopWorkshopConfigGuard {
    SavedWorkshopConfigSlot slots[kMaxSavedWorkshopCfgSlots];
    size_t count;
    bool   active;
};

static const char* MatchNormalizedWorkshopConfigKey(const char* name)
{
    static const char* const kKeys[] = {
        "WORKSHOP_ENUMERATE_USED_ONLY",
        "DISABLESUBSCRIBED",
        "DISABLEWORKSHOP",
    };
    if (!name || !name[0]) return nullptr;
    for (const char* k : kKeys) {
        if (strcmp(name, k) == 0) return k;
    }
    return nullptr;
}

static bool ReadConfiguratorRange(BYTE* exeBase, BYTE** outBegin, size_t* outCount)
{
    if (!exeBase || !outBegin || !outCount) return false;
    BYTE* beginPtr = nullptr;
    BYTE* endPtr = nullptr;
    if (!SafeReadPod(exeBase + kConfiguratorRva, &beginPtr) ||
        !SafeReadPod(exeBase + kConfiguratorRva + 8u, &endPtr)) {
        return false;
    }
    if (!IsPointerLikeX64((uint64_t)(uintptr_t)beginPtr) ||
        !IsPointerLikeX64((uint64_t)(uintptr_t)endPtr) || endPtr <= beginPtr) {
        return false;
    }
    const size_t totalBytes = (size_t)(endPtr - beginPtr);
    if ((totalBytes % kConfiguratorEntryStride) != 0) return false;
    const size_t entryCount = totalBytes / kConfiguratorEntryStride;
    if (entryCount == 0 || entryCount > kConfiguratorMaxEntries) return false;
    *outBegin = beginPtr;
    *outCount = entryCount;
    return true;
}

static bool ReadConfiguratorIntEntry(const BYTE* entry, char* outName, size_t nameCap, int32_t* outValue)
{
    if (!entry || !outName || nameCap < kConfiguratorNameBytes || !outValue) return false;
    if (!SafeMemcpyPod(outName, entry, kConfiguratorNameBytes)) return false;
    outName[kConfiguratorNameBytes - 1] = '\0';
    int32_t typeVal = -1;
    if (!SafeReadPod(entry + kConfiguratorTypeOff, &typeVal) || typeVal != kConfiguratorTypeInt) {
        return false;
    }
    return SafeReadPod(entry + kConfiguratorIntValOff, outValue);
}

static int BeginCoopWorkshopConfigOverride(BYTE* exeBase, bool isCoopLoad, CoopWorkshopConfigGuard* outGuard)
{
    if (!outGuard) return 0;
    memset(outGuard, 0, sizeof(*outGuard));
    if (!isCoopLoad || !exeBase) return 0;

    BYTE* beginPtr = nullptr;
    size_t entryCount = 0;
    if (!ReadConfiguratorRange(exeBase, &beginPtr, &entryCount)) return 0;

    const int32_t zeroVal = 0;
    for (size_t i = 0; i < entryCount && outGuard->count < kMaxSavedWorkshopCfgSlots; ++i) {
        BYTE* entry = beginPtr + i * kConfiguratorEntryStride;
        char name[kConfiguratorNameBytes] = {};
        int32_t curVal = 0;
        if (!ReadConfiguratorIntEntry(entry, name, sizeof(name), &curVal)) continue;
        const char* matchedKey = MatchNormalizedWorkshopConfigKey(name);
        if (!matchedKey || curVal == 0) continue;
        if (SafeWritePod(entry + kConfiguratorIntValOff, zeroVal)) {
            SavedWorkshopConfigSlot& slot = outGuard->slots[outGuard->count++];
            slot.key = matchedKey;
            slot.entryIndex = i;
            slot.origValue = curVal;
            Logf("republicmp  MOD_SYNC: normalized config.ini [%s] %d -> 0 for Co-op LoadWorld",
                 matchedKey, curVal);
        }
    }
    outGuard->active = (outGuard->count > 0);
    return (int)outGuard->count;
}

static void EndCoopWorkshopConfigOverride(BYTE* exeBase, CoopWorkshopConfigGuard* guard)
{
    if (!guard || !guard->active || !exeBase) return;
    BYTE* beginPtr = nullptr;
    size_t entryCount = 0;
    if (ReadConfiguratorRange(exeBase, &beginPtr, &entryCount)) {
        for (size_t s = 0; s < guard->count; ++s) {
            const SavedWorkshopConfigSlot& slot = guard->slots[s];
            bool restored = false;
            if (slot.entryIndex < entryCount) {
                BYTE* entry = beginPtr + slot.entryIndex * kConfiguratorEntryStride;
                char name[kConfiguratorNameBytes] = {};
                int32_t curVal = 0;
                if (ReadConfiguratorIntEntry(entry, name, sizeof(name), &curVal) &&
                    strcmp(name, slot.key) == 0) {
                    restored = SafeWritePod(entry + kConfiguratorIntValOff, slot.origValue);
                }
            }
            if (!restored) {
                for (size_t i = 0; i < entryCount; ++i) {
                    BYTE* entry = beginPtr + i * kConfiguratorEntryStride;
                    char name[kConfiguratorNameBytes] = {};
                    int32_t curVal = 0;
                    if (ReadConfiguratorIntEntry(entry, name, sizeof(name), &curVal) &&
                        strcmp(name, slot.key) == 0) {
                        SafeWritePod(entry + kConfiguratorIntValOff, slot.origValue);
                        break;
                    }
                }
            }
        }
    }
    guard->active = false;
    guard->count = 0;
}

static INIT_ONCE g_workshopCfgGuardLockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_workshopCfgGuardLock;
static CoopWorkshopConfigGuard g_activeWorkshopCfgGuard = {};
static bool g_workshopCfgGuardArmed = false;
static std::atomic<bool> g_workshopCfgGuardArmedAtomic{false};

bool Determinism_IsCoopWorldLoadPending(void)
{
    return g_sessionLoadPending || g_sessionRunning ||
           SaveSync_GetState() != SESSION_IDLE ||
           NativeMenu_IsHostOnNextLoad() ||
           SaveSync_IsWaitingLobbyActive();
}

int Determinism_BeginCoopWorkshopConfigOverrideForLoad(unsigned char* exeBase, bool isCoopLoad)
{
    TsmScopedCsLock lock(&g_workshopCfgGuardLockOnce, &g_workshopCfgGuardLock);
    if (g_workshopCfgGuardArmed) return 0;
    const int normalized = BeginCoopWorkshopConfigOverride(exeBase, isCoopLoad, &g_activeWorkshopCfgGuard);
    if (g_activeWorkshopCfgGuard.active) {
        g_workshopCfgGuardArmed = true;
        g_workshopCfgGuardArmedAtomic.store(true, std::memory_order_release);
    }
    return normalized;
}

void Determinism_EndCoopWorkshopConfigOverrideForLoad(unsigned char* exeBase)
{
    TsmScopedCsLock lock(&g_workshopCfgGuardLockOnce, &g_workshopCfgGuardLock);
    if (!g_workshopCfgGuardArmed) return;
    EndCoopWorkshopConfigOverride(exeBase, &g_activeWorkshopCfgGuard);
    memset(&g_activeWorkshopCfgGuard, 0, sizeof(g_activeWorkshopCfgGuard));
    g_workshopCfgGuardArmed = false;
    g_workshopCfgGuardArmedAtomic.store(false, std::memory_order_release);
}

bool Determinism_IsCoopWorkshopConfigOverrideArmed(void)
{
    return g_workshopCfgGuardArmedAtomic.load(std::memory_order_acquire);
}

bool Determinism_IsCoopWorkshopConfigGuardArmedForTest(void)
{
    return Determinism_IsCoopWorkshopConfigOverrideArmed();
}

int Determinism_RunCoopWorkshopConfigGuardForTest(unsigned char* exeBase, bool isCoopLoad,
                                                  void (*onLoadFn)(void*), void* ctx)
{
    CoopWorkshopConfigGuard guard = {};
    int normalized = BeginCoopWorkshopConfigOverride(exeBase, isCoopLoad, &guard);
    if (onLoadFn) onLoadFn(ctx);
    EndCoopWorkshopConfigOverride(exeBase, &guard);
    return normalized;
}

typedef void (*StartLoadingScreenFn)(uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4, unsigned char showBar);
typedef void (__fastcall* LoadingLoopFn)(void* loadingPanel);
static StartLoadingScreenFn o_startLoadingScreen = nullptr;
static LoadingLoopFn        o_loadingLoop        = nullptr;
static std::atomic<bool> g_loadingScreenActive{ false };
static std::atomic<bool> g_loadingLoopActive{ false };
static std::atomic<bool> g_loadingRenderQuiesce{ false };
static std::atomic<bool> g_loadingWorkerParked{ false };
static HANDLE g_loadingQuiescedEvent = nullptr;
static HANDLE g_loadingResumeEvent   = nullptr;
static void (*g_stopLoadingScreenTestFn)(void) = nullptr;
static void (*g_loadingTimerStartTestFn)(void*) = nullptr;

static void HookedStartLoadingScreen(uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4, unsigned char showBar)
{
    g_loadingRenderQuiesce.store(false, std::memory_order_release);
    if (g_loadingResumeEvent) SetEvent(g_loadingResumeEvent);
    g_loadingScreenActive.store(true, std::memory_order_release);
    if (o_startLoadingScreen) o_startLoadingScreen(a1, a2, a3, a4, showBar);
}

static void __fastcall HookedLoadingLoop(void* loadingPanel)
{
    g_loadingLoopActive.store(true, std::memory_order_release);
    if (o_loadingLoop) o_loadingLoop(loadingPanel);
    g_loadingWorkerParked.store(false, std::memory_order_release);
    g_loadingLoopActive.store(false, std::memory_order_release);
    if (g_loadingQuiescedEvent) SetEvent(g_loadingQuiescedEvent);
}

static void __fastcall HookedLoadingLoopTimerStart(void* timer)
{
    if (g_loadingRenderQuiesce.load(std::memory_order_acquire)) {
        g_loadingWorkerParked.store(true, std::memory_order_release);
        if (g_loadingQuiescedEvent) SetEvent(g_loadingQuiescedEvent);
        while (g_loadingRenderQuiesce.load(std::memory_order_acquire)) {
            uint8_t stopFlag = 0;
            if (g_exeBase && SafeReadPod(g_exeBase + LOADING_STOP_FLAG_RVA, &stopFlag) && stopFlag != 0) {
                break;
            }
            if (g_loadingResumeEvent) {
                WaitForSingleObject(g_loadingResumeEvent, 50);
            } else {
                Sleep(5);
            }
        }
        g_loadingWorkerParked.store(false, std::memory_order_release);
    }
    if (g_loadingTimerStartTestFn) {
        g_loadingTimerStartTestFn(timer);
    } else if (o_timerStart) {
        o_timerStart(timer);
    } else if (g_exeBase) {
        TimerStopFn fn = nullptr;
        if (SafeReadPod(g_exeBase + IMPORT_C3D_TIMER_START_RVA, &fn) && fn) {
            fn(timer);
        }
    }
}

static void QuiesceLoadingRenderAfterLoadWorld(void)
{
    if (!g_loadingScreenActive.load(std::memory_order_acquire) &&
        !g_loadingLoopActive.load(std::memory_order_acquire)) {
        g_loadingRenderQuiesce.store(false, std::memory_order_release);
        return;
    }
    if (g_loadingResumeEvent) ResetEvent(g_loadingResumeEvent);
    if (g_loadingQuiescedEvent) ResetEvent(g_loadingQuiescedEvent);
    g_loadingRenderQuiesce.store(true, std::memory_order_release);
    if (g_loadingLoopActive.load(std::memory_order_acquire) &&
        !g_loadingWorkerParked.load(std::memory_order_acquire) &&
        g_loadingQuiescedEvent) {
        WaitForSingleObject(g_loadingQuiescedEvent, 1500);
    }
}

static void HookedStopLoadingScreen(void)
{
    g_loadingRenderQuiesce.store(false, std::memory_order_release);
    if (g_loadingResumeEvent) SetEvent(g_loadingResumeEvent);
    typedef void (*StopLoadingScreenFn)(void);
    if (g_stopLoadingScreenTestFn) {
        g_stopLoadingScreenTestFn();
    } else if (g_exeBase) {
        ((StopLoadingScreenFn)(g_exeBase + STOP_LOADING_SCREEN_RVA))();
    }
    g_loadingScreenActive.store(false, std::memory_order_release);
}

static void ResetDeterministicRngAndCounters(BYTE* exeBase, bool logCounters)
{
    Determinism_Restart();
    g_simDraws = 0;
    g_simDrawHash = 1469598103934665603ull;
    g_runStep = 0;
    ResetFrameCounters(exeBase, logCounters);
}

static void SafeCallLoadWorld()
{
    DiagLog_BeginSafeSeh();
    __try {
        if (o_loadWorld) o_loadWorld();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("republicmp  LOCKSTEP: exception caught in o_loadWorld during load/teardown - recovered cleanly");
    }
    DiagLog_EndSafeSeh();
}

static void HookedLoadWorld(void)
{
    g_loadStartedCount.fetch_add(1, std::memory_order_acq_rel);
    // A probe run starts its generator epoch at the load (so the load draws the
    // same numbers in both runs for CompareData), then resets the generator epoch,
    // static frame counters, visibility invariants, and population count right
    // after o_loadWorld() so asymmetric prior-world teardown or GRAPHIC_DRAWDISTANCE
    // differences during load never offset tick 1's shared RNG stream.
    bool session = g_sessionLoadPending;
    bool isCoopLoad = Determinism_IsCoopWorldLoadPending();
    bool deterministicLoad = false;
    Determinism_BeginCoopWorkshopConfigOverrideForLoad(g_exeBase, isCoopLoad);
    TwoStates_BeforeAnyWorldLoad();
    g_inLoadWorldCall = true;
    if (GetProbeState() == PROBE_WAIT_LOAD || session) {
        if (!SimPatches_Apply()) {
            if (session) {
                g_sessionLoadPending = false;
                Logf("republicmp  LOCKSTEP: simulation patches refused - the session cannot run in lockstep");
            } else {
                InterlockedExchange(&g_probeState, PROBE_FAILED);
            }
            Determinism_InvalidateFillingEventCache();
            SafeCallLoadWorld();
            QuiesceLoadingRenderAfterLoadWorld();
            Determinism_EndCoopWorkshopConfigOverrideForLoad(g_exeBase);
            Determinism_InvalidateFillingEventCache();
            TwoStates_OnAnyWorldLoaded(false);
            g_inLoadWorldCall = false;
            g_loadCompletedCount.fetch_add(1, std::memory_order_acq_rel);
            return;
        }
        deterministicLoad = true;
        g_simThread = GetCurrentThreadId();
        ResetDeterministicRngAndCounters(g_exeBase, true);
    }
    Determinism_InvalidateFillingEventCache();
    g_inLoadWorldRng = deterministicLoad;
    SafeCallLoadWorld();
    g_inLoadWorldRng = false;
    QuiesceLoadingRenderAfterLoadWorld();
    Determinism_EndCoopWorkshopConfigOverrideForLoad(g_exeBase);
    Determinism_InvalidateFillingEventCache();
    (void)DemolishHook_PruneStaleSiteOfficeLinks(g_exeBase);
    if (deterministicLoad || session || GetProbeState() == PROBE_WAIT_LOAD) {
        Weather_ResetForDeterministicLoad(g_exeBase);
        ResetDeterministicRngAndCounters(g_exeBase, false);
        SimPatches_NormalizeWorldAfterLoad(g_exeBase);
    }
    if (session && g_sessionArmed) {
        // The same start on both PCs as a probe run gets: the shared
        // simulation begins at this load, paused until a player resumes.
        // Keep g_sessionLoadPending / g_inLoadWorldCall true until TwoStates_OnAnyWorldLoaded
        // finishes reading republicmp_coop.ini so SaveSync never deletes staging dir early.
        const uint64_t joinTick = g_pendingHotJoinTick.exchange(0ULL, std::memory_order_acq_rel);
        EmptySearchPool();
        SimPatches_ResetSearches();
        ResetFrames();
        g_paused = true;
        g_stepCount = joinTick;
        g_postLoadInitPending = true;
        TwoStates_OnAnyWorldLoaded(true);
        CoopPluginSync_TryLoadPostWorldLoad(g_exeBase);
        Commands_SetSession(g_sessionHost ? COMMANDS_HOST : COMMANDS_PLAYER);
        g_sessionRunning = true;
        g_sessionLoadPending = false;
        g_inLoadWorldCall = false;
        g_loadCompletedCount.fetch_add(1, std::memory_order_acq_rel);
        Logf("republicmp  LOCKSTEP: shared simulation starts at this load (%s, tick=%llu)",
             g_sessionHost ? "host" : "player", static_cast<unsigned long long>(joinTick));
        return;
    }
    if (session) {
        g_sessionLoadPending = false;
        g_pendingHotJoinTick.store(0ULL, std::memory_order_release);
    }
    TwoStates_OnAnyWorldLoaded(false);
    CoopPluginSync_TryLoadPostWorldLoad(g_exeBase);
    g_inLoadWorldCall = false;
    if (NativeMenu_IsHostOnNextLoad() || SaveSync_IsWaitingLobbyActive()) {
        SaveSync_EnforceWaitingLobbyHold();
    }
    if (GetProbeState() == PROBE_WAIT_LOAD) {
        EmptySearchPool();
        SimPatches_ResetSearches();
        g_runStep = 0;
        ResetFrames();
        g_postLoadInitPending = true;
        WriteGameSpeed(g_probeSpeed); // the first step already at the probe's speed
        if (g_probeRun == 0) {
            g_dataSnapshot.assign(g_exeBase + DATA_RVA, g_exeBase + DATA_RVA + DATA_SIZE);
        } else if (g_dataSnapshot.size() == DATA_SIZE) {
            CompareData();
            std::vector<BYTE>().swap(g_dataSnapshot);
        }
        Commands_ProbeRun(g_probeRun, g_probeRecord);
        InterlockedExchange(&g_probeState, PROBE_RUNNING);
    }
    g_loadCompletedCount.fetch_add(1, std::memory_order_acq_rel);
}

void Determinism_RunHookedLoadWorldForTest(void (*mockLoadWorld)(void))
{
    LoadWorldFn prevLoadWorld = o_loadWorld;
    o_loadWorld = mockLoadWorld;
    HookedLoadWorld();
    o_loadWorld = prevLoadWorld;
}

static void NoopStartLoadingScreenForTest(uintptr_t, uintptr_t, uintptr_t, uintptr_t, unsigned char) {}
static void NoopStopLoadingScreenForTest(void) {}

void Determinism_RunLoadingScreenScopeForTest(void (*mockLoadWorld)(void), void (*onAfterLoadBeforeStop)(void))
{
    StartLoadingScreenFn prevStart = o_startLoadingScreen;
    void (*prevStop)(void) = g_stopLoadingScreenTestFn;
    o_startLoadingScreen = &NoopStartLoadingScreenForTest;
    g_stopLoadingScreenTestFn = &NoopStopLoadingScreenForTest;
    HookedStartLoadingScreen(0, 0, 0, 0, 1);
    Determinism_RunHookedLoadWorldForTest(mockLoadWorld);
    if (onAfterLoadBeforeStop) onAfterLoadBeforeStop();
    HookedStopLoadingScreen();
    o_startLoadingScreen = prevStart;
    g_stopLoadingScreenTestFn = prevStop;
}

bool Determinism_IsLoadingScreenActive(void)
{
    return g_loadingScreenActive.load(std::memory_order_acquire);
}

bool Determinism_IsLoadingScreenActiveForTest(void)
{
    return Determinism_IsLoadingScreenActive();
}

bool Determinism_IsLoadingRenderQuiescedForTest(void)
{
    return g_loadingRenderQuiesce.load(std::memory_order_acquire);
}

void Determinism_RunLoadingLoopTickForTest(void* timer, void (*mockTimerStart)(void*))
{
    void (*prev)(void*) = g_loadingTimerStartTestFn;
    g_loadingTimerStartTestFn = mockTimerStart;
    HookedLoadingLoopTimerStart(timer);
    g_loadingTimerStartTestFn = prev;
}

void Determinism_RunLoadingLoopScopeForTest(void (*mockLoopBody)(void))
{
    if (!g_loadingQuiescedEvent) g_loadingQuiescedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_loadingResumeEvent)   g_loadingResumeEvent   = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    LoadingLoopFn prevLoop = o_loadingLoop;
    o_loadingLoop = reinterpret_cast<LoadingLoopFn>(mockLoopBody);
    HookedLoadingLoop(nullptr);
    o_loadingLoop = prevLoop;
}

void Determinism_ResetLoadingScreenEventsForTest(void)
{
    if (g_loadingLoopActive.load(std::memory_order_acquire) ||
        g_loadingScreenActive.load(std::memory_order_acquire)) {
        return;
    }
    g_loadingRenderQuiesce.store(false, std::memory_order_release);
    g_loadingWorkerParked.store(false, std::memory_order_release);
    if (g_loadingQuiescedEvent) {
        CloseHandle(g_loadingQuiescedEvent);
        g_loadingQuiescedEvent = nullptr;
    }
    if (g_loadingResumeEvent) {
        CloseHandle(g_loadingResumeEvent);
        g_loadingResumeEvent = nullptr;
    }
}

static void RecordSample()
{
    int run = g_probeRun;
    if (g_sampleCount[run] >= PROBE_MAX_SAMPLES) return;
    ProbeSample& p = g_samples[run][g_sampleCount[run]];
    p.step = g_runStep;
    p.draws = g_simDraws;
    p.drawHash = g_simDrawHash;
    p.population = SimPatches_LastPopulation();
    if (!StateHash_Compute(&p.s)) return;
    RecordDetail(run, g_sampleCount[run]);
    g_sampleCount[run]++;
}

// 105e56 prepares the view at speed 0. Early (30c790) and a tick's Late raise
// the native speed; UI writes are requests and a held Late sees speed 0, with
// the admitted tick's timer restored. (by SoylentGreed)
static void ResetPacingTimingState()
{
    g_emaTickIntervalSec = kDefaultTickIntervalSec;
    g_lastFrameDtSec = kDefaultTickIntervalSec;
    g_lastStepClock = {};
    g_haveLastStepClock = false;
    g_stalledSinceLastStep = false;
}

static int g_sentPaused = -1, g_sentSpeed = -1, g_sentSpeedMode = -1;
static int64_t g_sentPeerAdmissionGen = -1;

static void ResetSentStateAndBoostTrackers()
{
    g_remoteBoost = 0;
    g_lastSentBoost.store(0, std::memory_order_release);
    g_smokeBoostOverride.store(-1, std::memory_order_release);
    g_pendingPauseTarget.store(-1, std::memory_order_release);
    g_lastBlockedSpeedToastMs.store(0ULL, std::memory_order_release);
    g_sentPaused = -1;
    g_sentSpeed = -1;
    g_sentSpeedMode = -1;
    g_sentPeerAdmissionGen = -1;
}

static void ResetFrames()
{
    g_afterLateEndQpc.store(0, std::memory_order_relaxed);
    g_framePhase = 0;
    g_frameStep = g_frameEarly = g_frameFault = g_paused = g_buttonsArmed = false;
    g_tickSpeed = g_requestedSpeed = g_probeSpeed > 1 ? 2 : 1;
    g_holdsLeft = g_menuFrames = 0;
    g_haveStep = false;
    InterlockedExchange(&g_pauseRequests, 0);
    InterlockedExchange(&g_uiButtonSpeed, -1);
    InterlockedExchange(&g_uiFastHeld, 0);
    ResetSentStateAndBoostTrackers();
    g_tickDebt = 1.0;
    g_subTickAlpha = 0.0;
    ResetPacingTimingState();
    QueryPerformanceCounter(&g_frameClock);
    QueryPerformanceFrequency(&g_frameFrequency);
    HeldFrame_Reset();
}

double Determinism_LastFrameDtSec()
{
    return g_lastFrameDtSec;
}

float Determinism_RenderAlpha()
{
    if (!g_active || !g_sessionRunning) return 0.0f;
    if (g_subTickAlpha <= 0.0) return 0.0f;
    if (g_subTickAlpha >= 0.98) return 0.98f;
    return (float)g_subTickAlpha;
}

void Determinism_GetDiagInfo(DeterminismDiagInfo* out)
{
    if (!out) return;
    out->frameBeats = g_frameBeats;
    out->framePhase = (int)g_framePhase;
    out->isStepFrame = g_frameStep;
    out->tickDebt = g_tickDebt;
    out->subTickAlpha = g_subTickAlpha;
}

bool Determinism_IsStepFrame()
{
    return g_active && g_frameStep && GetCurrentThreadId() == g_simThread;
}

int Determinism_GetFramePhase()
{
    return (int)g_framePhase;
}

static int g_toolScope = 0; // main thread only

void Determinism_ToolScopeBegin()
{
    ++g_toolScope;
    Determinism_PrivateBegin();
}

void Determinism_ToolScopeEnd()
{
    Determinism_PrivateEnd();
    --g_toolScope;
}

void Determinism_SetPendingHotJoinTick(uint64_t joinTick)
{
    g_pendingHotJoinTick.store(joinTick, std::memory_order_release);
}

bool Determinism_BeginSession(bool host)
{
    if (!g_framesReady || g_probeBusy) return false;
    ResetSentStateAndBoostTrackers();
    g_sessionHost = host;
    g_sessionRunning = false;
    g_sessionArmed = true;
    Determinism_SetActive(true, LOCKSTEP_SEED);
    g_sessionLoadPending = true;
    Logf("republicmp  LOCKSTEP: the next load starts the shared simulation (%s)", host ? "host" : "player");
    return true;
}

bool Determinism_WorldLoading()
{
    return g_inLoadWorldCall || g_sessionLoadPending ||
           g_loadingScreenActive.load(std::memory_order_acquire) ||
           GetProbeState() == PROBE_WAIT_LOAD;
}

bool Determinism_InLoadWorldCall(void)
{
    return g_inLoadWorldCall;
}

uint64_t Determinism_GetLoadStartedCount()
{
    return g_loadStartedCount.load(std::memory_order_acquire);
}

uint64_t Determinism_GetLoadCompletedCount()
{
    return g_loadCompletedCount.load(std::memory_order_acquire);
}

bool Determinism_SessionRunning()
{
    return g_sessionRunning;
}

void Determinism_EndSession()
{
    Weather_ClearSessionState();
    g_afterLateEndQpc.store(0, std::memory_order_relaxed);
    // A session whose load refused the simulation patches left the layer on
    // with nothing running: the game stayed paused (no ticks admitted).
    if (!g_sessionRunning && !g_sessionLoadPending && !g_sessionArmed) return;
    g_sessionArmed = false;
    g_sessionRunning = false;
    g_sessionLoadPending = false;
    g_sessionHost = false;
    g_postLoadInitPending = false;
    g_pendingHotJoinTick.store(0ULL, std::memory_order_release);
    g_framePhase = 0;
    ResetSentStateAndBoostTrackers();
    Commands_SetSession(COMMANDS_OFF);
    Determinism_SetActive(false, 0);
    Logf("republicmp  LOCKSTEP: session ended after %llu ticks", (unsigned long long)g_stepCount);
}

bool Determinism_InStepFrame()
{
    return g_active && g_frameStep && !(g_toolScope && GetCurrentThreadId() == g_simThread);
}

bool Determinism_RequestPauseToggle()
{
    if (!g_active) return false;
    InterlockedIncrement(&g_pauseRequests);
    return true;
}

bool Determinism_RequestSpeed(int speed)
{
    if (!g_active || speed < 0 || speed > 2) return false;
    InterlockedExchange(&g_uiButtonSpeed, (LONG)speed);
    return true;
}

static const char* FormatClientBlockedSpeedToast(int speedMode, bool isPauseAttempt, bool isBoostAttempt)
{
    if (isPauseAttempt || speedMode <= COOP_SPEED_HOST_ONLY) {
        return Tr("⏸ Паузой и скоростью управляет только Хост.",
                  "⏸ Only the Host can control pause and speed.");
    }
    if (speedMode == COOP_SPEED_CLIENT_PAUSE) {
        return Tr("⏩ Скоростью управляет Хост (вам доступна пауза).",
                  "⏩ Host controls speed (pause is available to you).");
    }
    if (isBoostAttempt) {
        return Tr("⚡ Гиперскорость (>>>) доступна только Хосту.",
                  "⚡ Hyper-speed (>>>) is Host-only.");
    }
    return Tr("⏸ Паузой и скоростью управляет только Хост.",
              "⏸ Only the Host can control pause and speed.");
}

static void ShowRateLimitedClientSpeedBlockedToast(int speedMode, bool isPauseAttempt, bool isBoostAttempt)
{
    const ULONGLONG nowMs = GetTickCount64();
    const ULONGLONG prevMs = g_lastBlockedSpeedToastMs.load(std::memory_order_acquire);
    if (prevMs != 0ULL && nowMs >= prevMs && (nowMs - prevMs) < 2500ULL) {
        return;
    }
    g_lastBlockedSpeedToastMs.store(nowMs != 0ULL ? nowMs : 1ULL, std::memory_order_release);
    TwoStates_AddToast(FormatClientBlockedSpeedToast(speedMode, isPauseAttempt, isBoostAttempt), 1);
}

static const char* FormatClientSpeedPolicyChangedToast(int mode)
{
    switch (mode) {
    case COOP_SPEED_CLIENT_PAUSE:
        return Tr("⚙ Хост обновил режим скорости: клиентам доступна пауза (Space / [||]).",
                  "⚙ Host updated speed policy: Clients can now pause/resume (Space / [||]).");
    case COOP_SPEED_CLIENT_NORMAL:
        return Tr("⚙ Хост обновил режим скорости: клиентам доступны пауза и 1x/2x.",
                  "⚙ Host updated speed policy: Clients can control pause and 1x/2x speed.");
    case COOP_SPEED_FULL_EQUAL:
        return Tr("⚙ Хост включил полное равноправие управления паузой и скоростью (включая >>>).",
                  "⚙ Host enabled full equality for pause & speed control (including >>>).");
    case COOP_SPEED_HOST_ONLY:
    default:
        return Tr("⚙ Хост переключил управление паузой и скоростью в режим «Только Хост».",
                  "⚙ Host switched pause & speed control to Host-Only.");
    }
}

static void RestoreClientSpeedTimer()
{
    if (g_exeBase && (g_haveStep || g_buttonsArmed)) {
        memcpy(g_exeBase + GAME_TIMER_RVA, g_tickTimer, 13);
    }
}

static void HandleClientSpeedInputPolicy(bool wasPaused, int wasSpeed, int* speedWord)
{
    const int speedMode = LockstepNet_GetSpeedControlMode();
    const bool pauseChanged = (g_paused != wasPaused);
    const bool speedChanged = (g_requestedSpeed != wasSpeed);
    bool notifiedBlocked = false;

    RestoreClientSpeedTimer();
    if (pauseChanged) {
        if (speedMode >= COOP_SPEED_CLIENT_PAUSE) {
            LockstepNet_SendPause(g_paused);
        } else {
            ShowRateLimitedClientSpeedBlockedToast(speedMode, true, false);
            notifiedBlocked = true;
        }
    }
    if (speedChanged) {
        if (speedMode >= COOP_SPEED_CLIENT_NORMAL) {
            LockstepNet_SendSpeed(g_requestedSpeed);
        } else if (!notifiedBlocked) {
            ShowRateLimitedClientSpeedBlockedToast(speedMode, false, false);
        }
    }
    g_paused = wasPaused;
    g_requestedSpeed = wasSpeed;
    *speedWord = 0;
    speedWord[1] = g_requestedSpeed;
    speedWord[2] = kSpeedSentinel;
}

static bool IsActiveClientForSmokeSpeedAction()
{
    if (!LockstepNet_IsConnected()) return false;
    return g_sessionRunning ? !g_sessionHost : !LockstepNet_IsHost();
}

static bool CheckSmokeSpeedActionAllowed(int speedMode, bool hasPause, bool hasSpeed, bool hasBoost)
{
    if (hasPause && speedMode < COOP_SPEED_CLIENT_PAUSE) {
        ShowRateLimitedClientSpeedBlockedToast(speedMode, true, false);
        return false;
    }
    if (hasSpeed && speedMode < COOP_SPEED_CLIENT_NORMAL) {
        ShowRateLimitedClientSpeedBlockedToast(speedMode, false, false);
        return false;
    }
    if (hasBoost && speedMode != COOP_SPEED_FULL_EQUAL) {
        ShowRateLimitedClientSpeedBlockedToast(speedMode, false, true);
        return false;
    }
    return true;
}

bool Determinism_ClientSubmitSpeedActionForSmoke(int pauseAction, int speedReq, int boostAction)
{
    if (pauseAction < -1 || pauseAction > 1) return false;
    if (speedReq < 0 || speedReq > 2) return false;
    if (boostAction < -1 || boostAction > 1) return false;

    const bool hasPause = (pauseAction >= 0);
    const bool hasSpeed = (speedReq > 0);
    const bool hasBoost = (boostAction >= 0);
    if ((!hasPause && !hasSpeed && !hasBoost) || !IsActiveClientForSmokeSpeedAction()) {
        return false;
    }
    if (boostAction == 0) {
        g_smokeBoostOverride.store(-1, std::memory_order_release);
    }
    if (!CheckSmokeSpeedActionAllowed(LockstepNet_GetSpeedControlMode(), hasPause, hasSpeed, hasBoost)) {
        return false;
    }
    if (hasSpeed) InterlockedExchange(&g_uiButtonSpeed, static_cast<LONG>(speedReq));
    if (hasPause) g_pendingPauseTarget.store(pauseAction != 0 ? 1 : 0, std::memory_order_release);
    if (boostAction > 0) g_smokeBoostOverride.store(1, std::memory_order_release);
    return true;
}

static void TakeSpeedInput()
{
    bool wasPaused = g_paused;
    int wasSpeed = g_requestedSpeed;
    int* speed = (int*)(g_exeBase + 0xA1F4EC);
    if (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_IsWorldLoaded())) {
        g_paused = true;
        InterlockedExchange(&g_pauseRequests, 0);
        g_pendingPauseTarget.store(-1, std::memory_order_release);
        InterlockedExchange(&g_uiButtonSpeed, -1);
        InterlockedExchange(&g_uiFastHeld, 0);
        *speed = 0;
        speed[1] = g_requestedSpeed;
        speed[2] = kSpeedSentinel;
        g_buttonsArmed = true;
        return;
    }
    LONG uiBtn = InterlockedExchange(&g_uiButtonSpeed, -1);
    bool button = g_buttonsArmed && (uiBtn >= 0 || speed[2] != kSpeedSentinel);
    int btnVal = (uiBtn >= 0) ? (int)uiBtn : *speed;
    // Esc's timer hold and its remembered-speed restore are not player
    // pacing requests (105a90 / 317db0). (by SoylentGreed)
    if (g_buttonsArmed && !g_menuFrames && (*speed || button)) {
        if (button) {
            g_paused = btnVal == 0;
            if (btnVal > 0) g_requestedSpeed = btnVal > 1 ? 2 : 1;
        } else g_paused = !g_paused;
    }
    LONG toggles = InterlockedExchange(&g_pauseRequests, 0);
    if (toggles & 1) g_paused = !g_paused;
    const int pauseTarget = g_pendingPauseTarget.exchange(-1, std::memory_order_acq_rel);
    if (pauseTarget == 0 || pauseTarget == 1) {
        g_paused = (pauseTarget != 0);
    }
    *speed = 0;
    speed[1] = g_requestedSpeed;
    speed[2] = kSpeedSentinel;
    g_buttonsArmed = true;
    // In a session the host owns pause and speed: the player's keys and
    // buttons become requests when permitted by CoopSpeedControlMode, and local state stays the host's.
    if (g_sessionRunning && !g_sessionHost) {
        HandleClientSpeedInputPolicy(wasPaused, wasSpeed, speed);
    }
}

// The interface (317db0, render thread) draws the speed buttons from
// world+5a4, which stays 0 outside Early: the pause button looked pressed
// while the ticks ran. It runs between Late and the next frame start (the
// render wait at timer Start), never during this frame's own speed handling.
// A button click changes +5ac and is read by TakeSpeedInput as before; a
// changed speed without it is the pause key, queued as a toggle. Speed
// restores while the Esc menu closes are not requests.
static int g_uiShown = 0;

void Determinism_UiSpeedBegin()
{
    TwoStates_UiBegin();
    if (!g_active || !g_buttonsArmed) return;
    int* speed = (int*)(g_exeBase + 0xA1F4EC);
    int shownSpeed = (g_tickSpeed > 2) ? 2 : g_requestedSpeed;
    g_uiShown = g_paused ? 0 : shownSpeed;
    *speed = g_uiShown;
    speed[1] = g_requestedSpeed;
    speed[2] = kSpeedSentinel;
}

void Determinism_UiSpeedEnd()
{
    TwoStates_UiEnd();
    if (!g_active || !g_buttonsArmed) return;
    int* speed = (int*)(g_exeBase + 0xA1F4EC);
    bool fastHeld = g_exeBase[FAST_HELD_RVA] != 0;
    LONG wasFastHeld = InterlockedExchange(&g_uiFastHeld, fastHeld ? 1 : 0);
    if (!g_menuFrames) {
        if (fastHeld) {
            const bool allowUiFastBaseSpeed =
                !(g_sessionRunning && !g_sessionHost &&
                  LockstepNet_GetSpeedControlMode() < COOP_SPEED_FULL_EQUAL);
            if (!wasFastHeld && allowUiFastBaseSpeed) {
                InterlockedExchange(&g_uiButtonSpeed, 2);
            }
        } else if (speed[2] != kSpeedSentinel) {
            InterlockedExchange(&g_uiButtonSpeed, *speed);
        } else if (*speed != g_uiShown) {
            InterlockedIncrement(&g_pauseRequests);
        }
    }
    *speed = 0;
    speed[1] = g_requestedSpeed;
    speed[2] = kSpeedSentinel;
}

// Commands (lockstep/commands) are made at the start of a frame, before its
// tick: the point after `completed` ticks, the same on every PC whatever its
// frames did meanwhile. They also arrive on held frames, so the timer reads
// the same for them either way: the fixed rate and the paused byte, as on a
// held frame (Esc menu byte cleared), put back after.
struct CommandBoundaryRngScope {
    bool prev;
    explicit CommandBoundaryRngScope(bool enable) : prev(g_inCommandBoundary)
    {
        g_inCommandBoundary = enable;
    }
    ~CommandBoundaryRngScope()
    {
        g_inCommandBoundary = prev;
    }
    CommandBoundaryRngScope(const CommandBoundaryRngScope&) = delete;
    CommandBoundaryRngScope& operator=(const CommandBoundaryRngScope&) = delete;
};

static void MakeCommands(unsigned long long completed)
{
    if (!Commands_Due(completed)) return;
    unsigned* timer = (unsigned*)(g_exeBase + GAME_TIMER_RVA);
    unsigned saved[4];
    memcpy(saved, timer, sizeof(saved));
    *(float*)&timer[0] = DETERMINISM_FIXED_FPS;
    *(float*)&timer[1] = DETERMINISM_FIXED_FPS;
    timer[2] = (unsigned)(int)DETERMINISM_FIXED_FPS;
    timer[3] = (saved[3] & 0xFFFF0000u) | 1u;
    {
        CommandBoundaryRngScope rngScope(!SaveSync_IsWaitingLobbyActive());
        Commands_Boundary(completed);
    }
    memcpy(timer, saved, sizeof(saved));
}

static void ProbeAdmission(BYTE* timer);
static void SessionAdmission(BYTE* timer);

// ---------------------------------------------------------------------------
// Money trace (see determinism.h)
// ---------------------------------------------------------------------------

struct MoneyTick {
    unsigned long long tick;
    double rub, usd;
    double progress; // construction progress (+0x604) of the sites, summed
    int sites, paid;
};
#define MONEY_TRACE_TICKS 256
#define MONEY_TRACE_DUMPED 24
static SRWLOCK g_moneyTraceLock = SRWLOCK_INIT;
static MoneyTick g_moneyTicks[MONEY_TRACE_TICKS];
static unsigned long long g_moneyTickCount = 0;
static bool g_moneyTrace = true;

void Determinism_SetMoneyTrace(bool on)
{
    AcquireSRWLockExclusive(&g_moneyTraceLock);
    g_moneyTrace = on;
    g_moneyTickCount = 0;
    ReleaseSRWLockExclusive(&g_moneyTraceLock);
}

bool Determinism_GetMoneyTrace()
{
    AcquireSRWLockShared(&g_moneyTraceLock);
    const bool on = g_moneyTrace;
    ReleaseSRWLockShared(&g_moneyTraceLock);
    return on;
}

void Determinism_RecordMoneyTickForTest(unsigned long long tick, double rub, double usd,
                                        int sites, int paid, double progress)
{
    MoneyTick t = {};
    t.tick = tick;
    t.rub = rub;
    t.usd = usd;
    t.progress = progress;
    t.sites = sites;
    t.paid = paid;
    AcquireSRWLockExclusive(&g_moneyTraceLock);
    if (g_moneyTrace) {
        g_moneyTicks[g_moneyTickCount++ % MONEY_TRACE_TICKS] = t;
    }
    ReleaseSRWLockExclusive(&g_moneyTraceLock);
}

static void RecordMoneyTick()
{
    MoneyTick t = {};
    t.tick = g_stepCount;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE* world = g_exeBase + 0xA1EF20;
        t.usd = *(double*)(world + 0x5A8);
        t.rub = *(double*)(world + 0x5B0);
        BYTE** it = *(BYTE***)(g_exeBase + 0xA30AD8);
        BYTE** end = *(BYTE***)(g_exeBase + 0xA30AE0);
        for (; it && it < end; ++it) {
            BYTE* bld = *it;
            if (!bld) continue;
            float p = *(float*)(bld + 0x604);
            if (p >= 1.0f) continue;
            t.progress += p;
            t.sites++;
            if (*(bld + 0x608) || *(bld + 0x609)) t.paid++;
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (ok) {
        AcquireSRWLockExclusive(&g_moneyTraceLock);
        if (g_moneyTrace) {
            g_moneyTicks[g_moneyTickCount++ % MONEY_TRACE_TICKS] = t;
        }
        ReleaseSRWLockExclusive(&g_moneyTraceLock);
    }
}

struct MoneyTraceEmitRow {
    MoneyTick t;
    double dRub;
    double dUsd;
};

void Determinism_DumpMoneyTrace(unsigned long long tick)
{
    MoneyTraceEmitRow rows[MONEY_TRACE_DUMPED] = {};
    unsigned shown = 0u;
    unsigned long long buffered = 0ULL;
    bool shouldEmit = false;

    AcquireSRWLockShared(&g_moneyTraceLock);
    if (g_moneyTrace && g_moneyTickCount > 0ULL) {
        shouldEmit = true;
        const unsigned long long totalCount = g_moneyTickCount;
        const unsigned long long first = (totalCount > MONEY_TRACE_TICKS) ? (totalCount - MONEY_TRACE_TICKS) : 0ULL;
        buffered = totalCount - first;
        unsigned long long selected[MONEY_TRACE_DUMPED] = {};
        unsigned eligibleCount = 0u;
        for (unsigned long long i = first; i < totalCount; ++i) {
            if (g_moneyTicks[i % MONEY_TRACE_TICKS].tick <= tick) {
                selected[eligibleCount % MONEY_TRACE_DUMPED] = i;
                ++eligibleCount;
            }
        }
        shown = (eligibleCount > MONEY_TRACE_DUMPED) ? MONEY_TRACE_DUMPED : eligibleCount;
        const unsigned ringStart = (eligibleCount > MONEY_TRACE_DUMPED) ? (eligibleCount % MONEY_TRACE_DUMPED) : 0u;
        for (unsigned k = 0u; k < shown; ++k) {
            const unsigned long long idx = selected[(ringStart + k) % MONEY_TRACE_DUMPED];
            const MoneyTick& cur = g_moneyTicks[idx % MONEY_TRACE_TICKS];
            const MoneyTick* prev = (idx > first) ? &g_moneyTicks[(idx - 1ULL) % MONEY_TRACE_TICKS] : nullptr;
            rows[k].t = cur;
            rows[k].dRub = prev ? (cur.rub - prev->rub) : 0.0;
            rows[k].dUsd = prev ? (cur.usd - prev->usd) : 0.0;
        }
    }
    ReleaseSRWLockShared(&g_moneyTraceLock);

    if (!shouldEmit) return;
    Logf("republicmp  MONEY_TRACE: the ticks before %llu on this PC (showing %u of %llu buffered)",
         tick, shown, buffered);
    for (unsigned k = 0u; k < shown; ++k) {
        const MoneyTick& t = rows[k].t;
        Logf("republicmp  MONEY_TRACE: tick %llu rubles %.6f (%+.6f) dollars %.6f (%+.6f), %d site(s) (%d paid), progress %.9g",
             t.tick, t.rub, rows[k].dRub, t.usd, rows[k].dUsd, t.sites, t.paid, t.progress);
    }
}

// Session log every 300 ticks: whether time, money and construction move -
// the sum of the construction progress (building +0x604, 0..1) of every
// building still under construction.
static void LogSessionProgress(const StateSummary& s)
{
    double progress = 0;
    int sites = 0, paid = 0, stopped = 0, free = 0;
    __try {
        free = *(int*)(g_exeBase + 0xA1EF20 + 0x5A0); // != 0: nothing is ever charged (session/money.h)
        BYTE** it = *(BYTE***)(g_exeBase + 0xA30AD8);
        BYTE** end = *(BYTE***)(g_exeBase + 0xA30AE0);
        for (; it && it < end; ++it) {
            BYTE* bld = *it;
            if (!bld) continue;
            float p = *(float*)(bld + 0x604);
            if (p < 1.0f) {
                progress += p;
                sites++;
                bool isPaid = (*(bld + 0x608) != 0) || (*(bld + 0x609) != 0);
                if (isPaid) paid++;
                else if (*(bld + 0x879) == 0) stopped++;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    Logf("republicmp  LOCKSTEP: tick %llu day %d/%d %.2f, rubles %.0f dollars %.0f%s, %d construction site(s) (%d paid with money, %d stopped), progress sum %.4f",
         (unsigned long long)g_stepCount, s.day, s.year, s.dayProgress, s.rub, s.usd, free ? " (free building)" : "", sites, paid,
         stopped, progress);
}

void Determinism_BeforePrepare()
{
    if (!g_active || g_sessionLoadPending || GetProbeState() == PROBE_WAIT_LOAD) return;
    g_simThread = GetCurrentThreadId();
    ++g_frameBeats;
    g_framePhase = 1;
    TwoStates_RestoreUiMoneySwap();
    if (g_postLoadInitPending) {
        g_postLoadInitPending = false;
        EmptySearchPool();
        SimPatches_ResetSearches();
        BuildingSwitches_Reset();
        VehicleSwitches_Reset();
        TwoStates_OnWorldLoaded();
    }
    if (g_exeBase[GAME_TIMER_RVA + 13]) g_menuFrames = 30;
    else if (g_menuFrames) --g_menuFrames;
    TakeSpeedInput();
    g_frameStep = g_frameEarly = false;
    if (GetProbeState() == PROBE_RUNNING) {
        Commands_Collect();
        MakeCommands(g_runStep);
    }
    BYTE* timer = g_exeBase + GAME_TIMER_RVA;
    if (g_sessionRunning) SessionAdmission(timer);
    else ProbeAdmission(timer);
    // Speed 2/3 scales the timer by the game's own factor (105d66 / 105dc1),
    // capped at Hyper (speed 3).
    if (g_tickSpeed > DETERMINISM_MAX_TICK_SPEED) g_tickSpeed = DETERMINISM_MAX_TICK_SPEED;
    unsigned factor = (g_tickSpeed >= 3) ? HYPER_FACTOR_RVA : FAST_FACTOR_RVA;
    *(float*)timer = DETERMINISM_FIXED_FPS * (g_tickSpeed >= 2 ? *(float*)(g_exeBase + factor) : 1.0f);
    *(float*)(timer + 4) = DETERMINISM_FIXED_FPS;
    *(int*)(timer + 8) = (int)DETERMINISM_FIXED_FPS;
    timer[12] = g_frameStep ? 0 : 1;
    memcpy(g_tickTimer, timer, sizeof(g_tickTimer));
    Commands_RecordMoney();
}

// Probe and plain layer: this PC's own clock admits the ticks.
static void ProbeAdmission(BYTE* timer)
{
    bool running = !g_probeBusy || GetProbeState() == PROBE_RUNNING;
    // Tool hold (by SoylentGreed): tools act only on held frames, so while
    // one is selected and actions become commands, no tick is admitted.
    bool toolHold = Commands_Capturing() && *(__int64*)(g_exeBase + 0xA1EF20 + 0xD4C8) != 0;
    bool paused = g_paused || timer[13] != 0 || toolHold;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double elapsed = g_frameFrequency.QuadPart ? double(now.QuadPart - g_frameClock.QuadPart) / g_frameFrequency.QuadPart : 0;
    g_frameClock = now;
    // Pausing freezes admission, including any ticks still owed after a slow
    // frame. Dropping that debt would make low-FPS pauses lose simulation time.
    if (!g_probeBusy && !paused) g_tickDebt += elapsed * DETERMINISM_FIXED_FPS;
    if (running && !paused && !g_frameFault) {
        if (g_holdsLeft) --g_holdsLeft;
        else if (g_probeBusy || g_tickDebt >= 1.0) {
            g_frameStep = true;
            if (!g_probeBusy) g_tickDebt -= 1.0;
        }
    }
    int nextSpeed = g_probeBusy ? (g_probeFuzz ? 1 + int((g_runStep / 300) & 1) : g_probeSpeed) : g_requestedSpeed;
    int boost = g_probeBusy ? 0 : LocalBoost();
    if (boost > DETERMINISM_MAX_BOOST) boost = DETERMINISM_MAX_BOOST;
    nextSpeed = (nextSpeed > 1 || boost > 0) ? 2 + boost : 1;
    if (nextSpeed > DETERMINISM_MAX_TICK_SPEED) nextSpeed = DETERMINISM_MAX_TICK_SPEED;
    if (g_frameStep && nextSpeed != g_tickSpeed && g_probeBusy) ++g_speedChanges[g_probeRun];
    if (g_frameStep) g_tickSpeed = nextSpeed;
}

// Lockstep session: what was received is handled, the commands due are made,
// then the host admits a tick by its clock - unless paused or the player is
// LOCKSTEP_WINDOW ticks behind - and grants it; the player runs a tick only
// once it was granted, at the host's speed. A selected tool does not stop the
// ticks: what it does stays on this PC (Determinism_ToolScopeBegin).
double Determinism_ComputeHostPacingRate(unsigned long long behind, int effectiveWindow)
{
    int targetLead = effectiveWindow / 2;
    if (targetLead < 2) targetLead = 2;
    if (behind <= static_cast<unsigned long long>(targetLead)) return 1.0;
    if (effectiveWindow <= targetLead || behind >= static_cast<unsigned long long>(effectiveWindow)) return 0.55;
    const double num = static_cast<double>(behind - static_cast<unsigned long long>(targetLead));
    const double den = static_cast<double>(effectiveWindow - targetLead);
    return 1.0 - 0.45 * (num / den);
}

double Determinism_ComputeClientPacingRate(int backlog)
{
    if (backlog <= 0) return 0.85;
    const double rate = 1.0 + 0.045 * static_cast<double>(backlog - 2);
    if (rate < 0.95) return 0.95;
    if (rate > 1.35) return 1.35;
    return rate;
}

static void ResetSubTickOnStepValue(double tickDebt, double& subTickAlpha)
{
    if (tickDebt <= 0.0) subTickAlpha = 0.0;
    else if (tickDebt >= 0.95) subTickAlpha = 0.95;
    else subTickAlpha = tickDebt;
}

static void AdvanceSubTickOnHold(double& subTickAlpha, double emaTickIntervalSec, double elapsedSec)
{
    const double spanSec = (emaTickIntervalSec > 0.01) ? emaTickIntervalSec : kDefaultTickIntervalSec;
    subTickAlpha += elapsedSec / spanSec;
    if (subTickAlpha > 0.98) subTickAlpha = 0.98;
}

static void UpdatePacingOnPause(double& tickDebt, double& subTickAlpha, double& emaTickIntervalSec,
                                bool& haveLastStepClock, bool& stalledSinceLastStep)
{
    tickDebt = subTickAlpha;
    haveLastStepClock = false;
    stalledSinceLastStep = false;
    emaTickIntervalSec = kDefaultTickIntervalSec;
}

static void AccumulatePacingDebt(double& tickDebt, bool& stalledSinceLastStep, double elapsedSec,
                                 double rate, bool stallCondition, double maxDebt)
{
    tickDebt += elapsedSec * static_cast<double>(DETERMINISM_FIXED_FPS) * rate;
    if (stallCondition) {
        if (tickDebt >= 0.98) {
            tickDebt = 0.98;
            stalledSinceLastStep = true;
        }
    } else if (tickDebt > maxDebt) {
        tickDebt = maxDebt;
    }
}

static void FinalizeAdmittedStep(double& tickDebt, double& subTickAlpha, double& emaTickIntervalSec,
                                 bool& haveLastStepClock, bool& stalledSinceLastStep,
                                 bool hasStepDt, double stepDtSec, bool clampCarryDebt)
{
    if (hasStepDt) {
        constexpr double kMinEmaIntervalSec = 1.0 / 45.0;
        constexpr double kMaxEmaIntervalSec = 1.0 / 6.0;
        double clamped = stepDtSec;
        if (clamped < kMinEmaIntervalSec) clamped = kMinEmaIntervalSec;
        else if (clamped > kMaxEmaIntervalSec) clamped = kMaxEmaIntervalSec;
        emaTickIntervalSec = emaTickIntervalSec * 0.85 + clamped * 0.15;
    }
    haveLastStepClock = true;
    if (stalledSinceLastStep) {
        tickDebt = 0.0;
        subTickAlpha = 0.0;
        stalledSinceLastStep = false;
    } else {
        tickDebt -= 1.0;
        if (clampCarryDebt && tickDebt > 0.95) tickDebt = 0.95;
        ResetSubTickOnStepValue(tickDebt, subTickAlpha);
    }
}

void Determinism_InitPacingTestState(DeterminismPacingTestState* state)
{
    if (!state) return;
    state->tickDebt = 1.0;
    state->subTickAlpha = 0.0;
    state->emaTickIntervalSec = kDefaultTickIntervalSec;
    state->lastFrameDtSec = kDefaultTickIntervalSec;
    state->simClockSec = 0.0;
    state->lastStepClockSec = 0.0;
    state->haveLastStepClock = false;
    state->stalledSinceLastStep = false;
}

bool Determinism_StepPacingForTest(DeterminismPacingTestState* state, double elapsedSec, bool isHost,
                                   bool paused, bool mayRunOrHasGrant, int backlog,
                                   unsigned long long behind, int effectiveWindow)
{
    if (!state) return false;
    if (elapsedSec < 0.0) elapsedSec = 0.0;
    if (elapsedSec > 0.1) elapsedSec = 0.1;
    state->simClockSec += elapsedSec;
    state->lastFrameDtSec = (elapsedSec > 0.0) ? elapsedSec : kDefaultTickIntervalSec;

    const bool hold = isHost ? paused : (paused && backlog == 0);
    if (hold) {
        if (paused) {
            UpdatePacingOnPause(state->tickDebt, state->subTickAlpha, state->emaTickIntervalSec,
                                state->haveLastStepClock, state->stalledSinceLastStep);
        }
    } else {
        const double rate = isHost
            ? Determinism_ComputeHostPacingRate(behind, effectiveWindow)
            : Determinism_ComputeClientPacingRate(backlog);
        const bool stallCond = isHost ? !mayRunOrHasGrant : (backlog == 0);
        const double maxDebt = (!isHost && backlog > 3) ? 2.0 : 1.95;
        AccumulatePacingDebt(state->tickDebt, state->stalledSinceLastStep, elapsedSec, rate, stallCond, maxDebt);
    }

    if (mayRunOrHasGrant && state->tickDebt >= 1.0) {
        const bool hadStepClock = state->haveLastStepClock;
        const double stepDt = hadStepClock ? (state->simClockSec - state->lastStepClockSec) : 0.0;
        state->lastStepClockSec = state->simClockSec;
        const bool clampCarry = isHost || (backlog <= 3);
        FinalizeAdmittedStep(state->tickDebt, state->subTickAlpha, state->emaTickIntervalSec,
                             state->haveLastStepClock, state->stalledSinceLastStep,
                             hadStepClock, stepDt, clampCarry);
        return true;
    }
    if (!hold) {
        AdvanceSubTickOnHold(state->subTickAlpha, state->emaTickIntervalSec, elapsedSec);
    }
    return false;
}

static void HandleClientBoostInAdmission(int speedMode, int boost)
{
    if (speedMode == COOP_SPEED_FULL_EQUAL) {
        const int prevBoost = g_lastSentBoost.load(std::memory_order_acquire);
        if (boost != prevBoost) {
            LockstepNet_SendSpeed(10 + boost);
            g_lastSentBoost.store(boost, std::memory_order_release);
        }
        return;
    }
    g_smokeBoostOverride.store(-1, std::memory_order_release);
    if (g_lastSentBoost.exchange(0, std::memory_order_acq_rel) != 0) {
        LockstepNet_SendSpeed(10);
    }
    if (boost > 0) {
        ShowRateLimitedClientSpeedBlockedToast(speedMode, false, true);
    }
}

static void SessionClientAdmission(BYTE* /*timer*/, double elapsed, LARGE_INTEGER now)
{
    // Opening Esc on a Client must NEVER block grant consumption or stall the session in any speed mode;
    // HookedSimStep executes the step with timer[13]=0 while Clients pause explicitly via Space / [||].
    int newPolicyMode = 0;
    if (LockstepNet_TakeClientSpeedPolicyChanged(&newPolicyMode)) {
        g_lastBlockedSpeedToastMs.store(0ULL, std::memory_order_release);
        TwoStates_AddToast(FormatClientSpeedPolicyChangedToast(newPolicyMode), 0);
    }
    bool paused;
    int speed;
    if (LockstepNet_HostState(&paused, &speed)) {
        g_paused = paused;
        g_requestedSpeed = speed;
    }
    int backlog = LockstepNet_GrantBacklog(g_stepCount + 1);
    bool hold = g_frameFault || !LockstepNet_IsConnected() || (g_paused && backlog == 0);
    if (hold) {
        if (g_paused) {
            UpdatePacingOnPause(g_tickDebt, g_subTickAlpha, g_emaTickIntervalSec,
                                g_haveLastStepClock, g_stalledSinceLastStep);
        }
    } else {
        const double rate = Determinism_ComputeClientPacingRate(backlog);
        const double maxDebt = (backlog <= 3) ? 1.95 : 2.0;
        AccumulatePacingDebt(g_tickDebt, g_stalledSinceLastStep, elapsed, rate, backlog == 0, maxDebt);
    }
    if (!g_frameFault && LockstepNet_IsConnected() &&
        g_tickDebt >= 1.0 && LockstepNet_TakeGrant(g_stepCount + 1, &speed)) {
        g_frameStep = true;
        const bool hadStepClock = g_haveLastStepClock;
        const double stepDt = (hadStepClock && g_frameFrequency.QuadPart)
            ? static_cast<double>(now.QuadPart - g_lastStepClock.QuadPart) / static_cast<double>(g_frameFrequency.QuadPart)
            : 0.0;
        g_lastStepClock = now;
        FinalizeAdmittedStep(g_tickDebt, g_subTickAlpha, g_emaTickIntervalSec,
                             g_haveLastStepClock, g_stalledSinceLastStep,
                             hadStepClock, stepDt, backlog <= 3);
        g_tickSpeed = speed < 1 ? 1 : speed > DETERMINISM_MAX_TICK_SPEED ? DETERMINISM_MAX_TICK_SPEED : speed;
    } else if (!hold) {
        AdvanceSubTickOnHold(g_subTickAlpha, g_emaTickIntervalSec, elapsed);
    }
    HandleClientBoostInAdmission(LockstepNet_GetSpeedControlMode(), LocalBoost());
}

static void ApplyHostRemoteSpeedRequests(int speedMode)
{
    if (speedMode >= COOP_SPEED_CLIENT_PAUSE) {
        bool wantPaused = false;
        if (LockstepNet_TakePauseRequest(&wantPaused)) {
            g_paused = wantPaused;
        }
        if (LockstepNet_TakePauseToggles() & 1) {
            g_paused = !g_paused;
        }
    } else {
        (void)LockstepNet_TakePauseRequest(nullptr);
        (void)LockstepNet_TakePauseToggles();
    }

    if (speedMode >= COOP_SPEED_CLIENT_NORMAL) {
        const int wanted = LockstepNet_TakeSpeedRequest();
        if (wanted == 1 || wanted == 2) {
            g_requestedSpeed = wanted;
        }
    } else {
        (void)LockstepNet_TakeSpeedRequest();
    }

    g_remoteBoost = (speedMode == COOP_SPEED_FULL_EQUAL) ? LockstepNet_MaxRemoteBoost() : 0;
}

static void SessionAdmission(BYTE* timer)
{
    LockstepNet_Poll();
    Commands_Collect();
    MakeCommands(g_stepCount);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double elapsed = g_frameFrequency.QuadPart ? double(now.QuadPart - g_frameClock.QuadPart) / g_frameFrequency.QuadPart : 0;
    g_frameClock = now;
    if (elapsed < 0.0) elapsed = 0.0;
    if (elapsed > 0.1) elapsed = 0.1;
    g_lastFrameDtSec = (elapsed > 0.0) ? elapsed : kDefaultTickIntervalSec;
    if (!g_sessionHost) {
        SessionClientAdmission(timer, elapsed, now);
        return;
    }
    const int speedMode = LockstepNet_GetSpeedControlMode();
    ApplyHostRemoteSpeedRequests(speedMode);
    bool waitingLobby = SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_IsWorldLoaded());
    if (waitingLobby) g_paused = true;
    const int activePeers = LockstepNet_ActivePeerCount();
    const int64_t peerAdmissionGen = static_cast<int64_t>(LockstepNet_GetPeerAdmissionGen());
    if (activePeers > 0 &&
        ((int)g_paused != g_sentPaused ||
         g_requestedSpeed != g_sentSpeed ||
         speedMode != g_sentSpeedMode ||
         peerAdmissionGen != g_sentPeerAdmissionGen)) {
        LockstepNet_SendState(g_paused, g_requestedSpeed);
        g_sentPaused = g_paused;
        g_sentSpeed = g_requestedSpeed;
        g_sentSpeedMode = speedMode;
        g_sentPeerAdmissionGen = peerAdmissionGen;
    }
    bool hold = g_paused || waitingLobby || timer[13] != 0 || !LockstepNet_IsConnected();
    bool mayRun = !hold && !g_frameFault && LockstepNet_MayRun(g_stepCount + 1);
    if (hold) {
        if (g_paused) {
            UpdatePacingOnPause(g_tickDebt, g_subTickAlpha, g_emaTickIntervalSec,
                                g_haveLastStepClock, g_stalledSinceLastStep);
        }
    } else {
        const double hostRate = Determinism_ComputeHostPacingRate(
            LockstepNet_Flow().behind, LockstepNet_EffectiveWindow());
        AccumulatePacingDebt(g_tickDebt, g_stalledSinceLastStep, elapsed, hostRate, !mayRun, 1.95);
    }
    if (mayRun && g_tickDebt >= 1.0) {
        g_frameStep = true;
        const bool hadStepClock = g_haveLastStepClock;
        const double stepDt = (hadStepClock && g_frameFrequency.QuadPart)
            ? static_cast<double>(now.QuadPart - g_lastStepClock.QuadPart) / static_cast<double>(g_frameFrequency.QuadPart)
            : 0.0;
        g_lastStepClock = now;
        FinalizeAdmittedStep(g_tickDebt, g_subTickAlpha, g_emaTickIntervalSec,
                             g_haveLastStepClock, g_stalledSinceLastStep,
                             hadStepClock, stepDt, true);
        int localBoost = LocalBoost();
        int boost = localBoost > g_remoteBoost ? localBoost : g_remoteBoost;
        if (boost > DETERMINISM_MAX_BOOST) boost = DETERMINISM_MAX_BOOST;
        g_tickSpeed = (g_requestedSpeed > 1 || boost > 0) ? 2 + boost : 1;
        if (g_tickSpeed > DETERMINISM_MAX_TICK_SPEED) g_tickSpeed = DETERMINISM_MAX_TICK_SPEED;
        LockstepNet_Grant(g_stepCount + 1, g_tickSpeed);
    } else if (!hold) {
        AdvanceSubTickOnHold(g_subTickAlpha, g_emaTickIntervalSec, elapsed);
    }
}

struct BuildingVisSimLockScope {
    BuildingVisSimLockScope() { SimPatches_AcquireBuildingVisSimLock(); }
    ~BuildingVisSimLockScope() { SimPatches_ReleaseBuildingVisSimLock(); }
    BuildingVisSimLockScope(const BuildingVisSimLockScope&) = delete;
    BuildingVisSimLockScope& operator=(const BuildingVisSimLockScope&) = delete;
};

static void HookedSimStep(__int64 world)
{
    if (!g_active || g_sessionLoadPending || GetProbeState() == PROBE_WAIT_LOAD) {
        Determinism_PrivateScope privateRng;
        if (!g_active && (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_IsWorldLoaded()))) {
            SaveSync_EnforceWaitingLobbyHold();
            o_simStep(world);
            return;
        }
        o_simStep(world);
        for (int i = 0; i < g_stepObserverCount; i++) g_stepObservers[i]();
        return;
    }
    // Prepare (input) may have written a speed key after the frame was
    // admitted; take it as a request before the tick raises the speed.
    TakeSpeedInput();
    Commands_CheckMoney("the view preparation");
    if (!g_frameStep) {
        g_framePhase = 3;
        if (GetProbeState() == PROBE_RUNNING) ++g_holdCount[g_probeRun];
        if (!g_frameFault && GetProbeState() != PROBE_WAIT_LOAD && !g_sessionLoadPending) {
            Determinism_PrivateScope privateRng;
            const int64_t heldT0 = DiagPerf_Now();
            bool drawn = HeldFrame_Draw(g_haveStep);
            DiagPerf_Record(DIAG_PERF_HELD, DiagPerf_Now() - heldT0);
            if (!drawn) {
                g_frameFault = true;
                Logf("republicmp  PROBE: held presentation failed - no successful result can be reported");
            }
        }
        g_framePhase = 4;
        return;
    }
    if (GetProbeState() == PROBE_RUNNING && g_runStep == 0) ProbeWatch_Step(g_probeRun, 0, false);
    g_framePhase = 2;
    BYTE* timer = g_exeBase + GAME_TIMER_RVA;
    const bool maskClientEscInStep = g_sessionRunning && !g_sessionHost;
    const BYTE savedEscMenuByte = timer[13];
    if (maskClientEscInStep && savedEscMenuByte != 0) {
        timer[13] = 0;
    }
    WriteGameSpeed(GameSpeedOf(g_tickSpeed));
    // Early keeps the tool: its one read that changed the simulation (the
    // building pass, 13cc11) is patched in sim_patches. (by SoylentGreed)
    const int64_t beforeEarlyT0 = DiagPerf_Now();
    SimPatches_BeforeEarly(world);
    int64_t beforeEarlyTicks = DiagPerf_Now() - beforeEarlyT0;
    if (beforeEarlyTicks < 0) beforeEarlyTicks = 0;
    const int64_t tsBeforeT0 = DiagPerf_Now();
    TwoStates_BeforeSubStep((BYTE*)world, true);
    DiagPerf_Record(DIAG_PERF_TS_STEP, DiagPerf_Now() - tsBeforeT0);
    g_inEarly = true;
    const int64_t earlyT0 = DiagPerf_Now();
    {
        BuildingVisSimLockScope bldVisLock;
        o_simStep(world);
    }
    DiagPerf_Record(DIAG_PERF_EARLY, DiagPerf_Now() - earlyT0);
    g_inEarly = false;
    const int64_t tsAfterT0 = DiagPerf_Now();
    TwoStates_AfterSubStep((BYTE*)world, true);
    DiagPerf_Record(DIAG_PERF_TS_STEP, DiagPerf_Now() - tsAfterT0);
    const int64_t afterEarlyT0 = DiagPerf_Now();
    SimPatches_AfterEarly();
    HeldFrame_UpdateCameraAfterSimStep();
    int64_t afterEarlyTicks = DiagPerf_Now() - afterEarlyT0;
    if (afterEarlyTicks < 0) afterEarlyTicks = 0;
    DiagPerf_Record(DIAG_PERF_BEFORE_AFTER_EARLY, beforeEarlyTicks + afterEarlyTicks);
    WriteGameSpeed(0);
    *(int*)(g_exeBase + 0xA1F4F4) = kSpeedSentinel;
    memcpy(g_tickTimer, timer, sizeof(g_tickTimer));
    if (maskClientEscInStep && savedEscMenuByte != 0) {
        reinterpret_cast<BYTE*>(g_tickTimer)[13] = 0;
        timer[13] = savedEscMenuByte;
    }
    g_frameEarly = g_haveStep = true;
    g_framePhase = 4;
}

void Determinism_BeforeLate()
{
    if (!g_active || g_sessionLoadPending || GetProbeState() == PROBE_WAIT_LOAD) {
        if (!g_active && (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_IsWorldLoaded()))) {
            SaveSync_EnforceWaitingLobbyHold();
        }
        return;
    }
    g_framePhase = 5;
    TakeSpeedInput();
    g_inEarly = (g_frameStep && g_frameEarly);
    memcpy(g_uiTimer, g_exeBase + GAME_TIMER_RVA, sizeof(g_uiTimer));
    memcpy(g_exeBase + GAME_TIMER_RVA, g_tickTimer, sizeof(g_tickTimer));
    // A tick's Late runs at the tick's speed, as the game's own running frame
    // does: at speed 0 with no time step 159070 treats the game as paused
    // (159234) and skips the building update, so construction never advanced
    // and nothing was charged for it.
    if (g_frameStep && g_frameEarly) {
        WriteGameSpeed(GameSpeedOf(g_tickSpeed));
        const int64_t tsBeforeLateT0 = DiagPerf_Now();
        TwoStates_BeforeSubStep(g_exeBase + 0xA1EF20, false);
        DiagPerf_Record(DIAG_PERF_TS_STEP, DiagPerf_Now() - tsBeforeLateT0);
    }
    if (g_sessionRunning) {
        SmokeDriver_OnBeforeLate(g_frameStep && g_frameEarly, g_paused, g_stepCount, g_sessionHost);
    }
}

void Determinism_AfterLate()
{
    if (!g_active || g_sessionLoadPending || GetProbeState() == PROBE_WAIT_LOAD) return;
    g_framePhase = 6;
    g_inEarly = false;
    if (g_frameStep && g_frameEarly) {
        // A speed the Late body changed itself stays as input for the next frame.
        int* speed = (int*)(g_exeBase + 0xA1F4EC);
        if (*speed == GameSpeedOf(g_tickSpeed)) WriteGameSpeed(0);
        ++g_stepCount;
        HeldFrame_OnSimTick(g_stepCount);
        const int64_t tsAfterLateT0 = DiagPerf_Now();
        TwoStates_AfterSubStep(g_exeBase + 0xA1EF20, false);
        DiagPerf_Record(DIAG_PERF_TS_STEP, DiagPerf_Now() - tsAfterLateT0);
        for (int i = 0; i < g_stepObserverCount; i++) g_stepObservers[i]();
        if (g_sessionRunning) {
            if (g_sessionHost) VehicleSoftSync_HostTick(g_stepCount);
            if (Determinism_GetMoneyTrace()) RecordMoneyTick();
            if (!g_sessionHost) LockstepNet_Ack(g_stepCount);
            if (g_stepCount % LOCKSTEP_HASH_TICKS == 0) {
                StateSummary s;
                const int64_t hashT0 = DiagPerf_Now();
                bool hashed = StateHash_Compute(&s);
                DiagPerf_Record(DIAG_PERF_STATE_HASH, DiagPerf_Now() - hashT0);
                if (hashed) {
                    LockstepNet_StateAfter(g_stepCount, s);
                    if (g_stepCount % (LOCKSTEP_HASH_TICKS * 5) == 0) LogSessionProgress(s);
                }
            }
            TwoStates_CheckAndTriggerAutosave(g_exeBase + WORLD_RVA, g_stepCount, g_sessionHost);
        }
        if (GetProbeState() == PROBE_RUNNING) {
            ++g_runStep;
            ProbeTrace_Step(g_probeRun, g_runStep);
            ProbeWatch_Step(g_probeRun, g_runStep, g_runStep >= (unsigned long long)g_probeSteps);
            if (g_runStep % g_probeInterval == 0) RecordSample();
            // Independent of game RNG: run 1 holds none, run 2 holds 0..3.
            if (g_probeFuzz && g_probeRun == 1) g_holdsLeft = (unsigned)(SplitMix(PROBE_SEED ^ g_runStep) & 3);
        }
    }
    const bool completedSimStep = (g_frameStep && g_frameEarly);
    Commands_AfterFrame(completedSimStep);
    memcpy(g_exeBase + GAME_TIMER_RVA, g_uiTimer, sizeof(g_uiTimer));
    g_frameStep = g_frameEarly = false;
    g_framePhase = 0;
    // Publish completion only after the final Late and all frame cleanup.
    if (GetProbeState() == PROBE_RUNNING && (g_frameFault || g_runStep >= (unsigned long long)g_probeSteps))
        InterlockedExchange(&g_probeState, PROBE_RUN_DONE);
    g_afterLateEndQpc.store(DiagPerf_Now(), std::memory_order_relaxed);
    if (g_sessionRunning) {
        SmokeDriver_OnAfterLate(completedSimStep, g_paused, g_stepCount, g_sessionHost);
    }
    if (completedSimStep && g_sessionRunning) {
        SmokeDriver_OnSimStep(g_stepCount, g_sessionHost);
    }
}

// ---------------------------------------------------------------------------
// Zeroed heap
// ---------------------------------------------------------------------------
//
// The game leaves fields of new objects unset and reads them later: a
// citizen's activity entries (+0x118, 0x80 each) are filled by the load and by
// the code that starts an activity only in part, and 83a6d0 reads the whole
// entry (need types +0x18.., effects +0x38..) when it applies the activity to
// the needs. Unset words hold whatever the heap had there: zeros in a fresh
// process, an earlier game's data after a load in the same process, something
// else on every PC. Every malloc of the exe (operator new included) returns
// zeroed memory, as a fresh process would - always, not only in a session, so
// the objects a load creates are the same everywhere.

typedef void* (*MallocFn)(size_t size);
static MallocFn o_malloc;

struct MallocPerfBatch {
    uint32_t calls;
    uint32_t _pad;
    int64_t bytes;
    int64_t sampledTicks;
    int64_t maxSampleTicks;
};
static thread_local MallocPerfBatch t_mallocBatch = {};

static void* H_malloc(size_t size)
{
    void* p = o_malloc(size);
    if (p) {
        const uint32_t callIdx = t_mallocBatch.calls;
        if ((callIdx & 63u) == 0u) {
            const int64_t zT0 = DiagPerf_Now();
            memset(p, 0, size);
            int64_t zDt = DiagPerf_Now() - zT0;
            if (zDt < 0) zDt = 0;
            t_mallocBatch.sampledTicks += zDt;
            if (zDt > t_mallocBatch.maxSampleTicks) {
                t_mallocBatch.maxSampleTicks = zDt;
            }
        } else {
            memset(p, 0, size);
        }
        t_mallocBatch.calls = callIdx + 1u;
        t_mallocBatch.bytes += (int64_t)size;
        if (t_mallocBatch.calls >= 256u) {
            const int64_t flushBytes = t_mallocBatch.bytes;
            const int64_t flushSampledTicks = t_mallocBatch.sampledTicks;
            const int64_t flushMaxTicks = t_mallocBatch.maxSampleTicks;
            t_mallocBatch.calls = 0;
            t_mallocBatch.bytes = 0;
            t_mallocBatch.sampledTicks = 0;
            t_mallocBatch.maxSampleTicks = 0;
            DiagPerf_RecordMallocBatch(256, flushBytes);
            DiagPerf_RecordBatch(DIAG_PERF_MALLOC_ZERO, 256, flushSampledTicks * 64, flushMaxTicks);
        }
    }
    return p;
}

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------

static bool InstallLoadingScreenHooks()
{
    if (!g_exeBase) return false;
    if (!SafeOriginalBytesMatch(g_exeBase + STOP_LOADING_SCREEN_CALL1_RVA, kStopLoadingCall1Expect, sizeof(kStopLoadingCall1Expect)) ||
        !SafeOriginalBytesMatch(g_exeBase + STOP_LOADING_SCREEN_CALL2_RVA, kStopLoadingCall2Expect, sizeof(kStopLoadingCall2Expect)) ||
        !SafeOriginalBytesMatch(g_exeBase + STOP_LOADING_SCREEN_CALL3_RVA, kStopLoadingCall3Expect, sizeof(kStopLoadingCall3Expect)) ||
        !SafeOriginalBytesMatch(g_exeBase + LOADING_LOOP_TIMER_START_CALL_RVA, kLoadingLoopTimerStartCallExpect, sizeof(kLoadingLoopTimerStartCallExpect))) {
        return false;
    }
    if (!g_loadingQuiescedEvent) g_loadingQuiescedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_loadingResumeEvent)   g_loadingResumeEvent   = CreateEventW(nullptr, TRUE, TRUE, nullptr);

    BYTE* relay = AllocNear(g_exeBase, 64);
    if (!relay) return false;

    const unsigned kCallSites[3] = {
        STOP_LOADING_SCREEN_CALL1_RVA,
        STOP_LOADING_SCREEN_CALL2_RVA,
        STOP_LOADING_SCREEN_CALL3_RVA,
    };
    unsigned char patches[3][5] = {};
    for (int i = 0; i < 3; ++i) {
        long long rel = (long long)relay - (long long)(g_exeBase + kCallSites[i] + 5);
        if (rel < INT_MIN || rel > INT_MAX) return false;
        int32_t rel32 = (int32_t)rel;
        patches[i][0] = 0xE8;
        memcpy(patches[i] + 1, &rel32, 4);
    }

    BYTE* timerRelay = relay + 16;
    const long long timerRel = (long long)timerRelay - (long long)(g_exeBase + LOADING_LOOP_TIMER_START_CALL_RVA + 5);
    if (timerRel < INT_MIN || timerRel > INT_MAX) return false;
    unsigned char timerPatch[6] = { 0xE8, 0, 0, 0, 0, 0x90 };
    const int32_t timerRel32 = (int32_t)timerRel;
    memcpy(timerPatch + 1, &timerRel32, 4);

    if (!InstallInlineHook(g_exeBase + START_LOADING_SCREEN_RVA, (void*)&HookedStartLoadingScreen,
                           (void**)&o_startLoadingScreen, kStartLoadingScreenExpect,
                           sizeof(kStartLoadingScreenExpect), "republicmp start loading")) {
        return false;
    }

    if (!InstallInlineHook(g_exeBase + LOADING_LOOP_RVA, (void*)&HookedLoadingLoop,
                           (void**)&o_loadingLoop, kLoadingLoopExpect,
                           sizeof(kLoadingLoopExpect), "republicmp loading loop")) {
        return false;
    }

    DWORD oldRelay = 0;
    VirtualProtect(relay, 32, PAGE_EXECUTE_READWRITE, &oldRelay);
    relay[0] = 0xFF; relay[1] = 0x25; relay[2] = relay[3] = relay[4] = relay[5] = 0x00;
    void* dst = (void*)&HookedStopLoadingScreen;
    memcpy(relay + 6, &dst, 8);
    timerRelay[0] = 0xFF; timerRelay[1] = 0x25; timerRelay[2] = timerRelay[3] = timerRelay[4] = timerRelay[5] = 0x00;
    void* timerDst = (void*)&HookedLoadingLoopTimerStart;
    memcpy(timerRelay + 6, &timerDst, 8);
    VirtualProtect(relay, 32, PAGE_EXECUTE_READ, &oldRelay);
    FlushInstructionCache(GetCurrentProcess(), relay, 32);

    for (int i = 0; i < 3; ++i) {
        BYTE* site = g_exeBase + kCallSites[i];
        DWORD oldSite = 0;
        if (VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &oldSite)) {
            memcpy(site, patches[i], 5);
            VirtualProtect(site, 5, oldSite, &oldSite);
            FlushInstructionCache(GetCurrentProcess(), site, 5);
        }
    }
    {
        BYTE* timerSite = g_exeBase + LOADING_LOOP_TIMER_START_CALL_RVA;
        DWORD oldTimerSite = 0;
        if (VirtualProtect(timerSite, 6, PAGE_EXECUTE_READWRITE, &oldTimerSite)) {
            memcpy(timerSite, timerPatch, 6);
            VirtualProtect(timerSite, 6, oldTimerSite, &oldTimerSite);
            FlushInstructionCache(GetCurrentProcess(), timerSite, 6);
        }
    }
    return true;
}

bool Determinism_Install()
{
    EnsureSelfDllBounds();
    TsmEnsureCriticalSection(&g_statusLockOnce, &g_statusLock);
    int ok = 0;
    ok += PatchIat(g_exe, DLL_CRT_UTILITY, "rand", (void*)&H_rand, (void**)&o_rand, "det rand");
    ok += PatchIat(g_exe, DLL_CRT_UTILITY, "srand", (void*)&H_srand, (void**)&o_srand, "det srand");
    ok += PatchIat(g_exe, DLL_C3D, "?C3DRandom_Int@@YAII@Z", (void*)&H_randInt, (void**)&o_randInt, "det C3DRandom_Int");
    ok += PatchIat(g_exe, DLL_C3D, "?C3DRandom_Float@@YAMMM@Z", (void*)&H_randFloat, (void**)&o_randFloat, "det C3DRandom_Float");
    ok += PatchIat(g_exe, DLL_C3D, "?C3DRandom_Double@@YANNN@Z", (void*)&H_randDouble, (void**)&o_randDouble, "det C3DRandom_Double");
    ok += PatchIat(g_exe, DLL_C3D, "?C3DRandom_Start@@YAXXZ", (void*)&H_randStart, (void**)&o_randStart, "det C3DRandom_Start");
    ok += PatchIat(g_exe, DLL_C3D, "?Stop@C3D_TIMER@@QEAAXXZ", (void*)&H_timerStop, (void**)&o_timerStop, "det timer Stop");
    ok += PatchIat(g_exe, DLL_C3D, "?Start@C3D_TIMER@@QEAAXXZ", (void*)&H_timerStart, (void**)&o_timerStart, "det timer Start");
    ok += PatchIat(g_exe, DLL_C3D, "?GetKeyDown@C3D_INPUT@@QEAA_NH@Z", (void*)&H_getKeyDown, (void**)&o_getKeyDown, "det GetKeyDown");
    g_doneThreadHandle = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    ok += PatchIat(g_exe, "api-ms-win-crt-runtime-l1-1-0.dll", "_beginthread", (void*)&H_beginThread, (void**)&o_beginThread, "det _beginthread");
    ok += PatchIat(g_exe, "KERNEL32.dll", "CreateEventW", (void*)&H_createEventW, (void**)&o_createEventW, "det CreateEventW");
    ok += PatchIat(g_exe, "KERNEL32.dll", "SetEvent", (void*)&H_setEvent, (void**)&o_setEvent, "det SetEvent");
    ok += PatchIat(g_exe, "USER32.dll", "ClipCursor", (void*)&H_clipCursor, (void**)&o_clipCursor, "det ClipCursor");
    ok += PatchIat(g_exe, "api-ms-win-crt-heap-l1-1-0.dll", "malloc", (void*)&H_malloc, (void**)&o_malloc, "det malloc");
    bool step = InstallInlineHook(g_exeBase + SIM_STEP_RVA, (void*)&HookedSimStep, (void**)&o_simStep,
                                  kSimStepExpect, sizeof(kSimStepExpect), "republicmp sim step");
    bool load = InstallInlineHook(g_exeBase + LOAD_WORLD_RVA, (void*)&HookedLoadWorld, (void**)&o_loadWorld,
                                  kLoadWorldExpect, sizeof(kLoadWorldExpect), "republicmp load world");
    bool loadScreen = InstallLoadingScreenHooks();
    Logf("republicmp  DETERMINISM: %d/14 imports redirected, sim step hook %d, load hook %d, load screen %d",
         ok, step, load, loadScreen);
    bool presentation = HeldFrame_Verify();
    bool phases = SimPatches_Install();
    g_framesReady = ok == 14 && step && load && presentation && phases;
    Logf("republicmp  DETERMINISM: frame control ready %d (presentation %d, phases %d)", g_framesReady, presentation, phases);
    return g_framesReady;
}

static void ClearSimRngWindowState()
{
    g_inEarly = false;
    g_inCommandBoundary = false;
    g_inLoadWorldRng = false;
    g_workerPhase.store(false, std::memory_order_release);
    g_fillingWorkerTid.store(0, std::memory_order_release);
}

void Determinism_SetActive(bool active, unsigned long long seed)
{
    if (active && !g_framesReady) {
        Logf("republicmp  DETERMINISM: activation refused - frame hooks are incomplete");
        return;
    }
    if (active) {
        RedirectMath();
        g_seed = seed;
        g_stepCount = 0;
        Determinism_Restart();
    }
    if (active) ResetFrames();
    else if (g_active) {
        WriteGameSpeed(0);
        *(int*)(g_exeBase + 0xA1F4F0) = g_requestedSpeed;
        *(int*)(g_exeBase + 0xA1F4F4) = 0;
        g_buttonsArmed = false;
        g_tickDebt = 1.0;
        g_subTickAlpha = 0.0;
        ResetPacingTimingState();
    }
    if (!active) ClearSimRngWindowState();
    g_active = active;
    Logf("republicmp  DETERMINISM: %s (seed %016llx)", active ? "on" : "off", seed);
}

void Determinism_SetActiveForTest(bool active)
{
    if (active) {
        ResetFrames();
        g_tickDebt = 16.0;
    } else {
        *(int*)(g_exeBase + 0xA1F4EC) = 0;
        *(int*)(g_exeBase + 0xA1F4F4) = 0;
        g_buttonsArmed = false;
        g_tickDebt = 1.0;
        g_subTickAlpha = 0.0;
        ResetPacingTimingState();
        ClearSimRngWindowState();
    }
    g_active = active;
}

void Determinism_SetSessionRunningForTest(bool running)
{
    g_sessionRunning = running;
}

static void PrepareClientTestFrameGlobals(int wantBoost, bool escOpen)
{
    if (!g_active) {
        Determinism_SetActiveForTest(true);
    }
    g_sessionRunning = true;
    g_sessionHost = false;
    g_sessionLoadPending = false;
    g_buttonsArmed = true;
    g_simThread = GetCurrentThreadId();
    if (g_tickDebt < 1.0) g_tickDebt = 1.0;
    if (*(float*)(g_exeBase + FAST_FACTOR_RVA) <= 0.0f) {
        *(float*)(g_exeBase + FAST_FACTOR_RVA) = 2.0f;
    }
    if (*(float*)(g_exeBase + HYPER_FACTOR_RVA) <= 0.0f) {
        *(float*)(g_exeBase + HYPER_FACTOR_RVA) = 5.0f;
    }
    g_exeBase[GAME_TIMER_RVA + 13] = escOpen ? 1u : 0u;
    g_menuFrames = escOpen ? 30u : 0u;
    if (wantBoost >= 0) {
        g_smokeBoostOverride.store(-1, std::memory_order_release);
        g_exeBase[FAST_HELD_RVA] = (wantBoost > 0) ? 1u : 0u;
        if (wantBoost == 0) InterlockedExchange(&g_uiFastHeld, 0);
    }
}

static void SimulateClientUiSpeedInputForTest(bool wantTogglePause, int wantUiSpeed, int wantBoost, bool escOpen)
{
    const bool hasUiSpeed = (wantUiSpeed >= 0 && wantUiSpeed <= 2);
    if (!wantTogglePause && !hasUiSpeed && wantBoost < 0) return;

    Determinism_UiSpeedBegin();
    int* speedWord = reinterpret_cast<int*>(g_exeBase + 0xA1F4EC);
    if (hasUiSpeed) {
        *speedWord = wantUiSpeed;
        speedWord[2] = 0;
    } else if (wantTogglePause) {
        *speedWord = (g_uiShown == 0) ? g_requestedSpeed : 0;
    }
    Determinism_UiSpeedEnd();

    if (!escOpen && (wantTogglePause || hasUiSpeed)) {
        BYTE* timer = g_exeBase + GAME_TIMER_RVA;
        *(float*)timer = 123.0f;
        timer[12] = timer[12] ? 0u : 1u;
    }
}

void Determinism_TestClientSpeedInputFrame(bool wantTogglePause, int wantUiSpeed, int wantBoost, bool escOpen)
{
    if (!g_exeBase) return;
    PrepareClientTestFrameGlobals(wantBoost, escOpen);
    Determinism_BeforePrepare();
    SimulateClientUiSpeedInputForTest(wantTogglePause, wantUiSpeed, wantBoost, escOpen);
    TakeSpeedInput();
    if (!g_frameStep) return;

    BYTE* timer = g_exeBase + GAME_TIMER_RVA;
    const BYTE savedEscByte = timer[13];
    if (savedEscByte != 0) timer[13] = 0;
    memcpy(g_tickTimer, timer, sizeof(g_tickTimer));
    if (savedEscByte != 0) {
        reinterpret_cast<BYTE*>(g_tickTimer)[13] = 0;
        timer[13] = savedEscByte;
    }
    g_haveStep = true;
    ++g_stepCount;
    LockstepNet_Ack(g_stepCount);
    g_frameStep = false;
}

void Determinism_SetStepCountForTest(unsigned long long stepCount)
{
    g_stepCount = stepCount;
}

void Determinism_ResetSessionTelemetry()
{
    if (!g_sessionRunning && !g_sessionLoadPending) {
        g_pendingHotJoinTick.store(0ULL, std::memory_order_release);
        g_sessionHost = false;
        ResetSentStateAndBoostTrackers();
        g_stepCount = 0;
        g_tickDebt = 1.0;
        g_subTickAlpha = 0.0;
        ResetPacingTimingState();
    }
}

void Determinism_SetSessionLoadPendingForTest(bool pending)
{
    g_sessionLoadPending = pending;
    g_sessionArmed = pending;
}

bool Determinism_IsActive() { return g_active; }
void Determinism_Restart()
{
    Determinism_InvalidateFillingEventCache();
    InterlockedIncrement(&g_epoch);
    const bool isCoop = g_sessionArmed || g_sessionLoadPending || g_sessionRunning || SaveSync_IsLockstepSession();
    CoopPluginSync_NotifySessionReset(static_cast<uint64_t>(g_seed), isCoop, TwoStates_GetMode());
}
unsigned long long Determinism_StepCount() { return g_stepCount; }
unsigned long long Determinism_GetSeed() { return g_seed; }

void Determinism_SetSeedForTest(unsigned long long seed)
{
    g_seed = seed;
    Determinism_Restart();
}

int Determinism_SiteRandForTest(unsigned siteRva)
{
    const DWORD tid = GetCachedThreadId();
    const bool sharedWindow = (t_privateDepth == 0u) && (tid != static_cast<DWORD>(g_privateWorker));
    return SiteRandDraw(siteRva, tid, sharedWindow);
}

int Determinism_RuntimeSiteRandForTest(unsigned siteRva)
{
    const DWORD tid = GetCachedThreadId();
    return SiteRandDraw(siteRva, tid, IsSharedSimRngWindow(tid));
}

bool Determinism_IsSharedSimRngWindowForTest(void)
{
    return IsSharedSimRngWindow(GetCachedThreadId());
}

void Determinism_SetSimRngWindowForTest(unsigned long simTid, bool inEarly,
                                        bool inCommandBoundary, bool workerPhase,
                                        unsigned long fillingWorkerTid)
{
    g_simThread = static_cast<DWORD>(simTid);
    g_inEarly = inEarly;
    g_inCommandBoundary = inCommandBoundary;
    g_inLoadWorldRng = false;
    g_fillingWorkerTid.store(static_cast<DWORD>(fillingWorkerTid), std::memory_order_release);
    g_workerPhase.store(workerPhase, std::memory_order_release);
}

long Determinism_GetEpochForTest(void)
{
    return static_cast<long>(InterlockedCompareExchange(&g_epoch, 0, 0));
}

void Determinism_ResetPostLoadStateForTest(unsigned char* exeBase)
{
    ResetDeterministicRngAndCounters(exeBase, false);
    SimPatches_NormalizeWorldAfterLoad(exeBase);
}

unsigned Determinism_NormalizeSiteRvaForTest(uintptr_t retAddr, uintptr_t exeBase, uintptr_t dllBase, size_t dllSize)
{
    return NormalizeSiteRva(retAddr, exeBase, dllBase, dllSize);
}

void Determinism_GetSiteTableStatsForTest(bool privateTable, unsigned* outFlatCount, size_t* outOverflowCount)
{
    SiteCounters* c = privateTable ? t_privateSites : t_sites;
    if (outFlatCount) *outFlatCount = c ? (unsigned)c->count : 0u;
    if (outOverflowCount) *outOverflowCount = c ? c->overflow.size() : 0u;
}

bool Determinism_IsKeyDownSuppressedForTest(const void* retAddr, bool* outCacheHit)
{
    return IsKeyDownSuppressedCaller(retAddr, outCacheHit);
}

bool Determinism_SetEventFastPathForTest(HANDLE h, bool* outMatchedFilling, bool* outUsedFastSkip)
{
    return HandleSetEventFillingCheck(h, outMatchedFilling, outUsedFastSkip, nullptr);
}

HANDLE Determinism_CreateEventForTest(LPCWSTR name)
{
    return H_createEventW(nullptr, FALSE, FALSE, name);
}

void Determinism_SessionSpeed(bool* paused, int* speed)
{
    *paused = g_paused;
    *speed = g_tickSpeed;
}
void Determinism_AddStepObserver(StepObserverFn fn)
{
    if (g_stepObserverCount < DETERMINISM_MAX_OBSERVERS) g_stepObservers[g_stepObserverCount++] = fn;
}

// ---------------------------------------------------------------------------
// Probe runner (worker thread)
// ---------------------------------------------------------------------------

static bool GetSaveDir(char* out, size_t outSize, const char* name)
{
    char exePath[MAX_PATH] = {};
    DWORD len = GetModuleFileNameA(g_exe, exePath, MAX_PATH);
    if (len == 0 || len == MAX_PATH) return false;
    char* slash = strrchr(exePath, '\\');
    if (!slash) return false;
    *slash = 0;
    return _snprintf_s(out, outSize, _TRUNCATE, "%s\\media_soviet\\save\\%s", exePath, name) >= 0;
}

static void WriteRunLog(int run)
{
    char dir[MAX_PATH], path[MAX_PATH];
    if (!GetSaveDir(dir, sizeof(dir), PROBE_SAVE_NAME)) return;
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\republicmp_probe_run%d.txt", dir, run + 1);
    FILE* f = nullptr;
    if (fopen_s(&f, path, "w") != 0 || !f) return;
    fprintf(f, "# complete ticks; fuzz=%d held_frames=%llu speed_changes=%llu\n", g_probeFuzz,
            g_holdCount[run], g_speedChanges[run]);
    fprintf(f, "step day year progress buildings vehicles citizens storage cargo production clock bld veh cit "
               "draws drawhash population\n");
    for (int i = 0; i < g_sampleCount[run]; i++) {
        const ProbeSample& p = g_samples[run][i];
        fprintf(f, "%llu %d %d %.6f %d %d %d %.3f %.3f %.3f %016llx %016llx %016llx %016llx %llu %016llx %d\n", p.step,
                p.s.day, p.s.year, p.s.dayProgress, p.s.buildings, p.s.vehicles, p.s.citizens, p.s.storageTotal,
                p.s.cargoTotal, p.s.productionTotal, p.s.hashClock, p.s.hashBuildings, p.s.hashVehicles,
                p.s.hashCitizens, p.draws, p.drawHash, p.population);
    }
    fclose(f);
}

static void CompareRuns()
{
    int expected = g_probeSteps / g_probeInterval;
    if (g_sampleCount[0] != expected || g_sampleCount[1] != expected) {
        SetProbeStatus("INCOMPLETE: expected %d samples, got %d/%d", expected, g_sampleCount[0], g_sampleCount[1]);
        return;
    }
    if (g_probeFuzz && !ProbeTrace_Complete(g_probeSteps)) {
        SetProbeStatus("INCOMPLETE: fuzz requires a trace of all %d ticks", g_probeSteps);
        return;
    }
    if (g_probeRecord && g_commandsReplayed != g_commandsRecorded) {
        SetProbeStatus("INCOMPLETE: %zu of %zu recorded commands made again in run 2", g_commandsReplayed, g_commandsRecorded);
        return;
    }
    if (ProbeTrace_Different()) {
        SetProbeStatus("DIFFERENT from step %llu (per-tick trace; see PROBE TRACE)", ProbeTrace_FirstDifference());
        return;
    }
    int n = g_sampleCount[0] < g_sampleCount[1] ? g_sampleCount[0] : g_sampleCount[1];
    for (int i = 0; i < n; i++) {
        const StateSummary& a = g_samples[0][i].s;
        const StateSummary& b = g_samples[1][i].s;
        const ProbeSample& pa = g_samples[0][i];
        const ProbeSample& pb = g_samples[1][i];
        bool drawsSame = pa.draws == pb.draws && pa.drawHash == pb.drawHash;
        if (StateHash_All(a) == StateHash_All(b) && drawsSame && pa.population == pb.population) continue;
        char parts[128] = "";
        if (!drawsSame) strcat_s(parts, "random numbers ");
        if (pa.population != pb.population) strcat_s(parts, "population ");
        if (a.hashClock != b.hashClock) strcat_s(parts, "clock/money ");
        if (a.hashBuildings != b.hashBuildings) strcat_s(parts, "buildings ");
        if (a.hashVehicles != b.hashVehicles) strcat_s(parts, "vehicles ");
        if (a.hashCitizens != b.hashCitizens) strcat_s(parts, "citizens ");
        if (a.hashSpace != b.hashSpace) strcat_s(parts, "space ");
        if (a.hashPlugins != b.hashPlugins) strcat_s(parts, "plugins ");
        SetProbeStatus("DIFFERENT from step %llu (sample %d/%d): %s- draws %llu/%llu, vehicles %d/%d, citizens %d/%d, "
                       "storage %.1f/%.1f", g_samples[0][i].step, i + 1, n, parts, pa.draws, pb.draws, a.vehicles,
                       b.vehicles, a.citizens, b.citizens, a.storageTotal, b.storageTotal);
        return;
    }
    if (n <= 0) SetProbeStatus("no samples recorded - was the world loaded?");
    else SetProbeStatus("IDENTICAL: both runs match at all %d samples (%llu steps)", n, g_samples[0][n - 1].step);
}

// Hang report: when the main thread has not started a frame for 10 s while
// a run simulates, the probe thread logs where the main thread and the early
// worker stand (module + offset per frame) and the frame phase. Once per hang.
static void LogThreadStack(const char* what, DWORD tid)
{
    if (!tid || tid == GetCurrentThreadId()) return;
    HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!t) return;
    char line[1024];
    int len = _snprintf_s(line, sizeof(line), _TRUNCATE, "republicmp  PROBE HANG: %s thread %lu:", what, tid);
    if (SuspendThread(t) != (DWORD)-1) {
        CONTEXT c = {};
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(t, &c)) {
            for (int i = 0; i < 24 && c.Rip && len > 0 && len < (int)sizeof(line) - 64; i++) {
                HMODULE m = nullptr;
                char name[MAX_PATH] = "?";
                if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       (LPCSTR)c.Rip, &m) && m) {
                    GetModuleFileNameA(m, name, sizeof(name));
                    const char* slash = strrchr(name, '\\');
                    if (slash) memmove(name, slash + 1, strlen(slash));
                }
                int n = _snprintf_s(line + len, sizeof(line) - len, _TRUNCATE, " %s+%llx", name,
                                    (unsigned long long)(c.Rip - (DWORD64)m));
                if (n <= 0) break;
                len += n;
                DWORD64 base = 0;
                PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
                if (!f) {
                    if (!c.Rsp) break;
                    c.Rip = *(DWORD64*)c.Rsp;
                    c.Rsp += 8;
                } else {
                    PVOID data = nullptr;
                    DWORD64 frame = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &data, &frame, nullptr);
                }
            }
        }
        ResumeThread(t);
    }
    CloseHandle(t);
    Logf("%s", line);
}

static void CheckHang(unsigned long long& lastBeat, ULONGLONG& beatAt, bool& reported)
{
    ULONGLONG now = GetTickCount64();
    if (g_frameBeats != lastBeat || GetProbeState() != PROBE_RUNNING) {
        lastBeat = g_frameBeats;
        beatAt = now;
        reported = false;
        return;
    }
    if (reported || now - beatAt < 10000) return;
    reported = true;
    BYTE* timer = g_exeBase + GAME_TIMER_RVA;
    Logf("republicmp  PROBE HANG: no frame for %llu ms - phase %ld, tick %llu, step %d, paused %d, holds %u, fault %d, timer %02x %02x",
         now - beatAt, g_framePhase, g_runStep, g_frameStep, g_paused, g_holdsLeft, g_frameFault, timer[12], timer[13]);
    LogThreadStack("main", g_simThread);
    BYTE* worker = *(BYTE**)(g_exeBase + 0x9DDC80);
    if (worker) {
        Logf("republicmp  PROBE HANG: worker stop %d done %d", worker[0x28], worker[0x59]);
        LogThreadStack("worker", *(DWORD*)(worker + 0xC8));
    }
}

static bool WaitState(LONG want, DWORD timeoutMs)
{
    ULONGLONG start = GetTickCount64();
    unsigned long long lastBeat = g_frameBeats;
    ULONGLONG beatAt = start;
    bool reported = false;
    while (GetProbeState() != want) {
        if (GetProbeState() == PROBE_FAILED) return false;
        if (GetTickCount64() - start > timeoutMs) return false;
        CheckHang(lastBeat, beatAt, reported);
        Sleep(50);
    }
    return true;
}

static DWORD WINAPI ProbeThread(LPVOID)
{
    do {
        char dir[MAX_PATH];
        if (!GetSaveDir(dir, sizeof(dir), PROBE_SAVE_NAME)) { SetProbeStatus("couldn't build the save path"); break; }
        CreateDirectoryA(dir, nullptr);
        SetProbeStatus("saving the current game as '%s'...", PROBE_SAVE_NAME);
        TriggerSaveGame(PROBE_SAVE_NAME);
        if (!WaitForSaveToFinish(120000)) { SetProbeStatus("saving timed out"); break; }

        // world+0xC turns on a pass sorted by distance to the local camera
        // (FUN_1400f7930 from FUN_140139a70) - worth knowing if runs differ.
        Logf("republicmp  PROBE: world+0xC = %d", (int)*(BYTE*)(g_exeBase + 0xA1EF20 + 0xC));
        ResetDetail();
        ProbeTrace_SetDisk(g_probeFuzz);
        Determinism_SetActive(true, PROBE_SEED);
        bool failed = false;
        for (g_probeRun = 0; g_probeRun < 2 && !failed; g_probeRun++) {
            g_sampleCount[g_probeRun] = 0;
            SetProbeStatus("run %d/2: loading '%s'...", g_probeRun + 1, PROBE_SAVE_NAME);
            InterlockedExchange(&g_probeState, PROBE_WAIT_LOAD);
            TriggerLoadSave(PROBE_SAVE_NAME);
            if (!WaitState(PROBE_RUNNING, 300000)) { SetProbeStatus("run %d: load timed out or simulation patches refused (see log)", g_probeRun + 1); failed = true; break; }
            if (g_probeRecord && g_probeRun == 0)
                SetProbeStatus("run 1/2: simulating %d ticks - build now: roads, networks, buildings, demolition (ticks wait while a tool is open)",
                               g_probeSteps);
            else
                SetProbeStatus("run %d/2: simulating %d ticks - Space/F10 may pause; avoid other actions", g_probeRun + 1, g_probeSteps);
            // Generous: the steps run at the game's own frame rate.
            if (!WaitState(PROBE_RUN_DONE, (DWORD)g_probeSteps * 1000 + 60000)) {
                SetProbeStatus("run %d: timed out after %llu steps", g_probeRun + 1, g_runStep);
                failed = true;
                break;
            }
            if (g_frameFault) { SetProbeStatus("run %d: held-frame guard failed", g_probeRun + 1); failed = true; break; }
            Logf("republicmp  PROBE: run %d complete: %llu ticks, %llu held frames, %llu speed changes, fuzz %d",
                 g_probeRun + 1, g_runStep, g_holdCount[g_probeRun], g_speedChanges[g_probeRun], g_probeFuzz);
            WriteRunLog(g_probeRun);
        }
        Commands_ProbeEnd(&g_commandsRecorded, &g_commandsReplayed);
        if (g_probeRecord)
            Logf("republicmp  PROBE: commands recorded in run 1: %zu, made again in run 2: %zu", g_commandsRecorded, g_commandsReplayed);
        InterlockedExchange(&g_probeState, PROBE_IDLE);
        Determinism_SetActive(false, 0);
        if (!failed) {
            CompareRuns();
            ProbeTrace_Finish();
            ProbeWatch_Finish();
        }
        ResetDetail();
    } while (false);
    InterlockedExchange(&g_probeState, PROBE_IDLE);
    Commands_ProbeEnd(nullptr, nullptr);
    if (g_active) Determinism_SetActive(false, 0);
    g_probeBusy = false;
    return 0;
}

bool Probe_Start(int steps, int interval, bool fuzzFrames, bool recordCommands)
{
    if (g_probeBusy || SaveSync_IsBusy()) return false;
    if (!g_framesReady) { SetProbeStatus("frame hooks unavailable - see startup log"); return false; }
    if (steps < interval || interval < 1 || steps / interval > PROBE_MAX_SAMPLES) return false;
    StateSummary s;
    if (!StateHash_Compute(&s)) {
        SetProbeStatus("load a game first");
        return false;
    }
    g_probeFuzz = fuzzFrames;
    g_probeRecord = recordCommands;
    g_commandsRecorded = g_commandsReplayed = 0;
    memset(g_holdCount, 0, sizeof(g_holdCount));
    memset(g_speedChanges, 0, sizeof(g_speedChanges));
    g_probeBusy = true;
    g_probeSteps = steps;
    g_probeInterval = interval;
    g_probeSpeed = ReadGameSpeed() > 0 ? ReadGameSpeed() : 1;
    CreateThread(nullptr, 0, ProbeThread, nullptr, 0, nullptr);
    return true;
}

bool Probe_IsRunning() { return g_probeBusy; }

const char* Probe_Status()
{
    static char copy[320];
    TsmEnsureCriticalSection(&g_statusLockOnce, &g_statusLock);
    EnterCriticalSection(&g_statusLock);
    strcpy_s(copy, g_probeStatus);
    LeaveCriticalSection(&g_statusLock);
    return copy;
}
