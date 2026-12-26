// SPDX-License-Identifier: GPL-3.0-only
// See weather.h.
#include "weather.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include "../determinism/determinism.h"
#include "../world_sync/buildings/build_sync.h"
#include "../ui/sync_block.h"
#include <math.h>
#include <mutex>

#define SET_SKY_RVA RVA_SET_SKY      // SetSky(unusedWorld, targetSky, fromSky, blend) @ 0x352C50
#define SKY_BLEND 0.001f             // DAT_140951068, runtime sky switch blend timer
static constexpr float kDeterministicLoadSkyBlend = 14.999f; // DAT_140951EB0, DetWeather(init=1) blend timer

// 0x140352C50: push rbp; lea rbp,[rsp-140h]; sub rsp,240h
static const unsigned char kSetSkyPrologue[17] = {
    0x40, 0x55,
    0x48, 0x8D, 0xAC, 0x24, 0xC0, 0xFE, 0xFF, 0xFF,
    0x48, 0x81, 0xEC, 0x40, 0x02, 0x00, 0x00
};

static Weather_SetSkyTestOverrideFn g_testSetSkyOverride = nullptr;

void Weather_SetSetSkyOverrideForTest(Weather_SetSkyTestOverrideFn fn)
{
    g_testSetSkyOverride = fn;
}

void Weather_Bind(const TsmHost* host)
{
    TsmBind(host);
}

static std::mutex g_weatherMutex;
static WeatherWire g_received;
static bool g_hasReceived = false;
static ULONGLONG g_lastSendMs = 0;
static bool g_loggedFirst = false;
static int g_hostSky = -1;          // client: the host's last sky (main thread), -1 = none

static BYTE* World() { return g_exeBase + WORLD_RVA; }

static bool ReadWeather(WeatherWire* w)
{
    __try {
        BYTE* p = World();
        w->temperature = *(float*)(p + WORLD_WEATHER_TEMP_OFFSET);
        w->temperatureTarget = *(float*)(p + WORLD_WEATHER_TEMP_TARGET_OFFSET);
        w->temperatureTimer = *(float*)(p + WORLD_WEATHER_TEMP_TIMER_OFFSET);
        w->wind = *(float*)(p + WORLD_WEATHER_WIND_OFFSET);
        w->windTarget = *(float*)(p + WORLD_WEATHER_WIND_TARGET_OFFSET);
        w->windTimer = *(float*)(p + WORLD_WEATHER_WIND_TIMER_OFFSET);
        w->snowing = *(int*)(p + WORLD_WEATHER_SNOWING_OFFSET);
        w->snowTimer = *(float*)(p + WORLD_WEATHER_SNOW_TIMER_OFFSET);
        w->sky = *(int*)(p + WORLD_WEATHER_SKY_OFFSET);
        w->wetness = *(float*)(p + WORLD_WEATHER_WETNESS_OFFSET);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

typedef void (*SetSkyFn)(__int64 unused, int type, int index, float blend);

static void WriteWeather(const WeatherWire& w)
{
    __try {
        BYTE* p = World();
        *(float*)(p + WORLD_WEATHER_TEMP_OFFSET) = w.temperature;
        *(float*)(p + WORLD_WEATHER_TEMP_TARGET_OFFSET) = w.temperatureTarget;
        *(float*)(p + WORLD_WEATHER_TEMP_TIMER_OFFSET) = w.temperatureTimer;
        *(float*)(p + WORLD_WEATHER_WIND_OFFSET) = w.wind;
        *(float*)(p + WORLD_WEATHER_WIND_TARGET_OFFSET) = w.windTarget;
        *(float*)(p + WORLD_WEATHER_WIND_TIMER_OFFSET) = w.windTimer;
        *(int*)(p + WORLD_WEATHER_SNOWING_OFFSET) = w.snowing;
        *(float*)(p + WORLD_WEATHER_SNOW_TIMER_OFFSET) = w.snowTimer;
        *(float*)(p + WORLD_WEATHER_WETNESS_OFFSET) = w.wetness;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Switches the sky the way FUN_140333bd0 does (it also zeroes +0x598 on a
// switch). False if it already was `sky` or could not be read.
static bool ApplySky(int sky, int* previous)
{
    if (sky < 0 || sky > 3) return false;
    __try {
        BYTE* p = World();
        int cur = *(int*)(p + WORLD_WEATHER_SKY_OFFSET);
        if (cur == sky) return false;
        *(int*)(p + WORLD_WEATHER_SKY_OFFSET) = sky;
        *(int*)(p + WORLD_DAY_START_RESET_OFFSET) = 0;
        ((SetSkyFn)(g_exeBase + SET_SKY_RVA))(0, sky, -1, SKY_BLEND);
        *previous = cur;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool Plausible(const WeatherWire& w)
{
    return isfinite(w.temperature) && isfinite(w.temperatureTarget) && isfinite(w.temperatureTimer) &&
           isfinite(w.wind) && isfinite(w.windTarget) && isfinite(w.windTimer) && isfinite(w.snowTimer) &&
           isfinite(w.wetness) && fabsf(w.temperature) < 100.0f && w.wetness >= 0.0f && w.wetness <= 1.5f;
}

// Main thread, right after a simulation step.
//
// Only the RAIN decision is enforced on the sky, after every step. Sunrise /
// sunset (1) and night (2) are worked out by FUN_140333bd0 from the local
// clock every frame, and the player's clock is up to an hour off the host's
// between corrections: forcing the host's 0/1/2 made the two fight every
// frame at dawn and dusk. Rain (3) is the one random part - rolled at the
// start of a day - and the game keeps it once set, so the host's rain is
// re-applied right after the game's own roll (no second-long flash of the
// wrong weather), and the time-of-day sky is left to the local clock.
//
// Should the game switch it back again and again anyway, the correction
// stops for SKY_BACKOFF_MS instead of fighting.
#define SKY_FIGHT_WINDOW_MS 2000
#define SKY_FIGHT_LIMIT 4
#define SKY_BACKOFF_MS 10000

static ULONGLONG g_skyWindowStart = 0;
static int g_skyFixes = 0;
static ULONGLONG g_skyBackoffUntil = 0;

static void KeepHostRain()
{
    if (g_hostSky < 0) return;
    int cur;
    __try {
        cur = *(int*)(World() + WORLD_WEATHER_SKY_OFFSET);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    if ((cur == 3) == (g_hostSky == 3)) return; // same rain state - time of day is local
    ULONGLONG now = GetTickCount64();
    if (now < g_skyBackoffUntil) return;
    if (now - g_skyWindowStart > SKY_FIGHT_WINDOW_MS) {
        g_skyWindowStart = now;
        g_skyFixes = 0;
    }
    if (++g_skyFixes > SKY_FIGHT_LIMIT) {
        g_skyBackoffUntil = now + SKY_BACKOFF_MS;
        Logf("republicmp  WEATHER: the game keeps switching the sky back - leaving it alone for %ds",
             SKY_BACKOFF_MS / 1000);
        return;
    }
    int previous;
    if (ApplySky(g_hostSky, &previous))
        Logf("republicmp  WEATHER: sky %d -> %d (host's %s)", previous, g_hostSky,
             g_hostSky == 3 ? "rain" : "dry weather");
}

static void ClearPendingRemoteLocked()
{
    std::lock_guard<std::mutex> lock(g_weatherMutex);
    g_received = {};
    g_hasReceived = false;
}

void Weather_ClearSessionState()
{
    ClearPendingRemoteLocked();
    g_lastSendMs = 0;
    g_loggedFirst = false;
    g_hostSky = -1;
    g_skyWindowStart = 0;
    g_skyFixes = 0;
    g_skyBackoffUntil = 0;
}

static bool CanInvokeNativeSetSky(const unsigned char* base)
{
    if (!base || base != g_exeBase) return false;
    if (!SafeOriginalBytesMatch(g_exeBase + SET_SKY_RVA, kSetSkyPrologue, sizeof(kSetSkyPrologue))) {
        return false;
    }
    uintptr_t engine = 0;
    if (!SafeReadPod(base + ENGINE_RVA, &engine) || !IsPointerLikeX64(engine)) return false;
    uintptr_t activeLight = 0;
    uintptr_t terrain = 0;
    if (!SafeReadPod(reinterpret_cast<const void*>(engine + C3D_ENGINE_ACTIVE_LIGHTING_OFF), &activeLight) ||
        !IsPointerLikeX64(activeLight) ||
        !SafeReadPod(reinterpret_cast<const void*>(engine + ENGINE_TERRAIN_OFFSET), &terrain) ||
        !IsPointerLikeX64(terrain)) {
        return false;
    }
    uint8_t iniProbe = 0u;
    int32_t biomeProbe = 0;
    return SafeReadPod(reinterpret_cast<const void*>(activeLight + C3D_LIGHTING_INI_NAME_OFF), &iniProbe) &&
           SafeReadPod(reinterpret_cast<const void*>(terrain + C3D_TERRAIN_BIOME_INDEX_OFFSET), &biomeProbe);
}

static bool InvokeSetSkySeh(unsigned char* base, __int64 world, int targetSky, int fromSky, float blend)
{
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        reinterpret_cast<SetSkyFn>(base + SET_SKY_RVA)(world, targetSky, fromSky, blend);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static void ResetEngineSkyForDeterministicLoad(unsigned char* base, unsigned char* world)
{
    if (g_testSetSkyOverride != nullptr) {
        g_testSetSkyOverride(world, 0, 0, kDeterministicLoadSkyBlend);
        return;
    }
    if (!CanInvokeNativeSetSky(base)) return;
    // Pass targetSky=0 AND fromSky=0 (r8d=0) so SetSky (0x352CAF..0x352EFE) populates BOTH
    // [C3D_ENGINE+0xF60] (checked by DetRoadWeather 0x5F7C95..0x5F7CC1 against overcast1.ini)
    // and [C3D_ENGINE+0xF68] with the biome's clear-sky day1*.ini preset rather than copying
    // stale pre-load [C3D_ENGINE+0x1C0]+0x1F0 when fromSky == -1.
    Determinism_PrivateScope privateRng;
    (void)InvokeSetSkySeh(base, reinterpret_cast<__int64>(world), 0, 0, kDeterministicLoadSkyBlend);
}

void Weather_ResetForDeterministicLoad(unsigned char* exeBase)
{
    Weather_ClearSessionState();
    unsigned char* base = exeBase ? exeBase : g_exeBase;
    if (!base || !IsPointerLikeX64(reinterpret_cast<uint64_t>(base))) return;
    unsigned char* world = base + WORLD_RVA;
    float probe = 0.0f;
    if (!SafeReadPod(world + WORLD_WEATHER_WETNESS_OFFSET, &probe)) return;

    struct FloatInit { unsigned off; float val; };
    static const FloatInit kFloatResets[] = {
        { WORLD_WEATHER_SNOW_DAY_TIMER_OFFSET, 0.0f },
        { WORLD_WEATHER_SNOW_TIMER_OFFSET,     0.0f },
        { WORLD_WEATHER_TEMP_OFFSET,           24.0f },
        { WORLD_WEATHER_TEMP_TARGET_OFFSET,    24.0f },
        { WORLD_WEATHER_TEMP_TIMER_OFFSET,     0.0f },
        { WORLD_WEATHER_WIND_OFFSET,           0.0f },
        { WORLD_WEATHER_WIND_TARGET_OFFSET,    0.0f },
        { WORLD_WEATHER_WIND_TIMER_OFFSET,     0.0f },
        { WORLD_WEATHER_PRECIP_OFFSET,         0.0f },
        { WORLD_WEATHER_WETNESS_OFFSET,        1.0f },
    };
    struct IntInit { unsigned off; int val; };
    static const IntInit kIntResets[] = {
        { WORLD_WEATHER_SNOW_ACCUM_FLAG_OFFSET, 0 },
        { WORLD_WEATHER_SEASON_OFFSET,          1 },
        { WORLD_WEATHER_SNOWING_OFFSET,         0 },
        { WORLD_WEATHER_SKY_OFFSET,             0 },
    };
    for (const FloatInit& item : kFloatResets) {
        (void)SafeWritePod(world + item.off, item.val);
    }
    for (const IntInit& item : kIntResets) {
        (void)SafeWritePod(world + item.off, item.val);
    }
    ResetEngineSkyForDeterministicLoad(base, world);
}

static void OnStep()
{
    if (Determinism_IsActive()) {
        Weather_ClearSessionState();
        return;
    }
    if (BuildSync_IsHostRole() || !BuildSync_IsConnected() || SyncBlock_IsActive()) {
        g_hostSky = -1;
        ClearPendingRemoteLocked();
        return;
    }
    bool haveNew = false;
    WeatherWire w = {};
    {
        std::lock_guard<std::mutex> lock(g_weatherMutex);
        if (g_hasReceived) {
            w = g_received;
            g_hasReceived = false;
            haveNew = true;
        }
    }
    if (haveNew) {
        if (!g_loggedFirst) {
            g_loggedFirst = true;
            Logf("republicmp  WEATHER: following the host - %.1f°C, wind %.0f, sky %d, snowing %d", w.temperature,
                 w.wind, w.sky, w.snowing);
        }
        WriteWeather(w);
        g_hostSky = w.sky;
    }
    KeepHostRain();
}

void Weather_Install()
{
    Determinism_AddStepObserver(&OnStep);
}

void Weather_SyncTick()
{
    if (Determinism_IsActive()) {
        Weather_ClearSessionState();
        return;
    }
    bool syncing = BuildSync_IsConnected() && !SyncBlock_IsActive();
    if (!syncing) {
        g_loggedFirst = false;
        return;
    }
    if (!BuildSync_IsHostRole()) return;
    ULONGLONG now = GetTickCount64();
    if (now - g_lastSendMs < WEATHER_SYNC_INTERVAL_MS) return;
    g_lastSendMs = now;
    WeatherWire w;
    if (ReadWeather(&w)) BuildSync_SendWeather(w);
}

void Weather_OnRemote(const WeatherWire& w)
{
    if (Determinism_IsActive()) {
        ClearPendingRemoteLocked();
        g_hostSky = -1;
        return;
    }
    if (BuildSync_IsHostRole() || !Plausible(w)) return;
    std::lock_guard<std::mutex> lock(g_weatherMutex);
    g_received = w;
    g_hasReceived = true;
}

void Weather_RunStepForTest()
{
    OnStep();
}

bool Weather_HasPendingRemoteForTest()
{
    std::lock_guard<std::mutex> lock(g_weatherMutex);
    return g_hasReceived;
}
