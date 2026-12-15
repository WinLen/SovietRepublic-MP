# TesmioLoader & RepublicMP — Third-Party DLL Mod Co-op Auto-Sync & SDK Guide

This guide explains how **TesmioLoader** (`TSM_API_VERSION 5`) and **RepublicMP** synchronize native x64 `.dll` plugins in multiplayer sessions for *Workers & Resources: Soviet Republic* (`SOVIET64.exe v1.2.0.9`), what works **automatically out of the box with zero code changes (Tier 1)**, how interactive/stateful mods integrate with **Lockstep, TwoStates, SaveSync/SaveDelta, and StateHash in ~30 lines of pure C (Tier 2 `tesmio_coop_api.h`)**, and how closed-source third-party plugins are sandboxed and attributed (**Tier 3**).

---

## 1. Three-Tier Compatibility Overview

| Tier | Target Mods | Changes Required in Plugin | What TesmioLoader + RepublicMP Do Automatically |
| :---: | :--- | :---: | :--- |
| **Tier 1 (Zero-Code Auto-Sync)** | Parametric, formula, economy, building/citizen rule, and deterministic simulation hook mods | **0 lines** | Immutable `OriginalCodeSnapshot`, canonical `HookChainSite` ordering (`RepublicMP -> SHA-256`), `RPMPMOD4` strict `SHA-256` manifest, in-memory/VFS `.ini` redirection (`H->config*`, `CreateFileA/W`, `fopen`, `GetPrivateProfile*`), raw `VirtualProtect` `.text` patch rollback for extra Client plugins, and per-plugin IAT `Determinism-Sandbox` (`rand`, `rand_s`, `BCryptGenRandom`, `RtlGenRandom`, `GetTickCount*`, `QueryPerformanceCounter`, `time*`, `GetSystemTimeAsFileTime*`). |
| **Tier 2 (`tesmio_coop_api.h` Mini-SDK)** | Mods with custom UI buttons/sliders, local keyboard shortcuts, or private C/C++ state outside native `SOVIET64.exe` structs | **~25–40 lines of pure C** | Single code path for Singleplayer + Co-op (`sendCommand` -> `LS_CMD_PLUGIN_OPAQUE`), automatic `Mode=1` (`TwoStates`) territory & treasury enforcement, automatic `tesmio_plugins_state.bin` (`RPMPPLG1`) packaging inside full saves & `SaveDelta` resyncs, and per-plugin `StateHash` verification (`DESYNC_DUMP[plugin:<id>]`). |
| **Tier 3 (Quarantine & Attribution)** | Unmodified closed-source "black-box" DLLs with background threads, D3D11/GPU feedback into sim, or unsynchronized local UI writes | **None (closed-source)** | Startup IAT risk-flag badges (`BG_THREAD`, `D3D_RENDER`, `WNDPROC_INPUT`, `RAW_TEXT_PATCH`), lock-free VEH crash attribution (`[THIRD_PARTY_PLUGIN_FAULT] module=<name>.dll+0x<rva>`), and one-click session quarantine with byte-exact `.text` rollback. |

---

## 2. Security & Anti-RCE Model (`RPMPMOD4`)

Native `.dll` mods execute with full user-account privileges on Windows. **RepublicMP never transmits raw `.dll` executable bytes from Host to Client over TCP or Steam P2P.**

Instead, Step 1 (`RPMPMOD4`) enforces cryptographic parity:
1. **Strict 32-Byte `SHA-256` Verification (`Windows CNG BCRYPT_SHA256_ALGORITHM`):**
   - Every active Host plugin is identified by its canonical stem (`id`) and 32-byte `dllSha256`.
   - If the Client has `<id>.dll` installed locally with a different version/build, join is refused immediately with the exact 8-char hex prefix of Host vs. Client `SHA-256`.
2. **Official Steam Workshop Delivery (`ISteamUGC` + Post-Download `SHA-256`):**
   - If a missing plugin originates from a Steam Workshop item (`workshopFileId != 0`), the Client downloads the item strictly from Valve's official Steam CDN after user consent and verifies that the downloaded `.dll` matches the Host's `dllSha256` bit-for-bit before enabling it.
3. **Detached ECDSA P-256 Signatures (`.dll.sig` via `tesmio_crypto.h`):**
   - Official ecosystem plugins carry a detached `<name>.dll.sig` verified with Windows CNG `BCRYPT_ECDSA_P256_ALGORITHM`.
   - Unsubscribed local DLLs (`workshopFileId == 0`) are never transferred over the network; the Client receives a clear localized prompt naming the missing `<id>.dll` and expected `SHA-256`.
4. **Non-Destructive Session `.ini` Virtualization:**
   - The Host's `plugins\<id>.ini` (up to 64 KB per plugin) is staged into `plugins\.mp_session_ini\<id>.ini` on the Client.
   - Both `H->configInt` / `H->configString` **and** direct Win32/CRT file reads (`CreateFileA`, `CreateFileW`, `fopen`, `GetPrivateProfileIntA`, `GetPrivateProfileStringA`) inside the plugin are transparently redirected to the session `.ini` for the duration of the match.
   - The Client's own `plugins\<id>.ini` on disk is **never overwritten**, and all singleplayer plugins, inline hooks, and raw `.text` patches are restored automatically when the session ends.

---

## 3. Tier-1 Rules for "Out-of-the-Box" Co-op Plugins

If your plugin only hooks `SOVIET64.exe` simulation functions and reads parameters from `plugins\<my_mod>.ini`:
1. **Use `H->installInlineHook` (14+ byte stolen prologue ending on an instruction boundary):**
   - Multiple plugins (including `RepublicMP` itself!) can hook the **exact same `SOVIET64.exe` RVA**.
   - `HookChainSite` validates `expect` against the clean pre-plugin `OriginalCodeSnapshot`, relocates RIP-relative instructions (`CALL E8`, `JMP E9`, `Jcc 0F 8x`, widened short branches, `[RIP+disp32]`), and chains detours with **zero `RSP` stack shift** (preserving 5th/6th stack arguments `[rsp+0x28]` and return-address checks) in deterministic order:
     $$\text{RepublicMP} \rightarrow \text{User Plugins sorted by } \text{SHA-256}(\text{dll}) \rightarrow \text{Original Function}$$
2. **Support Live `.ini` Reloading:**
   - Export `TsmPluginReload(int enabled)` so your plugin re-reads `plugins\<my_mod>.ini` when the Client applies the Host's session `.ini` before `LoadWorld`:
     ```c
     extern "C" __declspec(dllexport) void TsmPluginReload(int enabled)
     {
         if (enabled) ReadMyIniConfig();
     }
     ```
3. **Avoid Heap-Pointer Iteration Order in Simulation:**
   - Never apply simulation mutations in the iteration order of `std::unordered_map<Building*, ...>` keyed by raw heap pointers (ASLR and heap layout differ between Host and Client). Key tables by deterministic indices, IDs, or quantized `(x, z)` coordinates.
4. **Never Mutate `WORLD` from the Render Thread or Background Threads:**
   - Do not modify simulation fields from `IDXGISwapChain::Present`, `C3D_TERRAIN::Render`, or `CreateThread` workers.

---

## 4. Tier-2 Co-op Mini-SDK (`TesmioLoader/src/tesmio_coop_api.h`)

When your plugin has **interactive UI controls** (e.g., an ImGui button, native window slider, or hotkey) or **private simulation state** stored in your DLL's memory, include `tesmio_coop_api.h` and consume `TSM_SERVICE_COOP_SYNC` in `TsmPluginStart`.

### 5-Minute Copy-Pasteable Pure-C Plugin Template

```c
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string.h>
#include "../../src/tesmio_api.h"
#include "../../src/tesmio_coop_api.h"

#define MY_PLUGIN_ID      "city_radius_example"
#define MY_PLUGIN_NET_VER 1u
#define CMD_SET_RADIUS    1u

typedef struct SetRadiusCmd {
    float cityX;
    float cityZ;
    float newRadius;
} SetRadiusCmd;

typedef struct MySavedState {
    unsigned magic;
    float    globalRadiusScale;
    unsigned changeCount;
} MySavedState;

static const TsmHost*           g_host = NULL;
static const TsmCoopSyncApi_v1* g_coop = NULL;
static float                    g_radiusScale = 1.0f;
static unsigned                 g_changeCount = 0u;

static void OnSessionReset(unsigned long long sessionSeed, int isCoop, int gameMode)
{
    (void)sessionSeed; (void)isCoop; (void)gameMode;
    g_radiusScale = (float)g_host->configInt("plugins\\city_radius_example.ini",
                                             "general", "default_scale_pct", 100) / 100.0f;
    g_changeCount = 0u;
}

static void OnCommand(int senderRole, int senderStateIdx, unsigned short cmdId,
                      const void* payload, unsigned payloadLen)
{
    (void)senderRole; (void)senderStateIdx;
    if (cmdId == CMD_SET_RADIUS && payload && payloadLen == sizeof(SetRadiusCmd))
    {
        SetRadiusCmd cmd;
        memcpy(&cmd, payload, sizeof(cmd));
        // Deterministic RNG draw isolated to this plugin (0 drift on SOVIET64.exe SiteRand!):
        unsigned jitter = g_coop ? (g_coop->simRandU32(MY_PLUGIN_ID, 1u) % 5u) : 0u;
        g_radiusScale = cmd.newRadius + (float)jitter * 0.001f;
        ++g_changeCount;
    }
}

static unsigned SaveState(void* outBuf, unsigned maxLen)
{
    if (!outBuf || maxLen < sizeof(MySavedState)) return 0u;
    MySavedState st = { 0x43524144u, g_radiusScale, g_changeCount };
    memcpy(outBuf, &st, sizeof(st));
    return (unsigned)sizeof(st);
}

static int LoadState(const void* buf, unsigned len)
{
    if (!buf || len != sizeof(MySavedState)) return 0;
    MySavedState st;
    memcpy(&st, buf, sizeof(st));
    if (st.magic != 0x43524144u) return 0;
    g_radiusScale = st.globalRadiusScale;
    g_changeCount = st.changeCount;
    return 1;
}

static unsigned long long HashState(void)
{
    unsigned scaleBits = 0u;
    memcpy(&scaleBits, &g_radiusScale, sizeof(scaleBits));
    unsigned long long h = 14695981039346656037ULL;
    h = (h ^ (unsigned long long)scaleBits) * 1099511628211ULL;
    h = (h ^ (unsigned long long)g_changeCount) * 1099511628211ULL;
    return h;
}

static const TsmCoopPluginCallbacks_v1 kCallbacks = {
    (unsigned)sizeof(TsmCoopPluginCallbacks_v1),
    MY_PLUGIN_ID,
    MY_PLUGIN_NET_VER,
    &OnSessionReset,
    &OnCommand,
    &SaveState,
    &LoadState,
    &HashState
};

// Call this from your UI button/slider handler — works identically in Singleplayer & Co-op!
static void UiRequestSetCityRadius(float cityX, float cityZ, float newRadius)
{
    SetRadiusCmd cmd = { cityX, cityZ, newRadius };
    TsmCoopCmdMeta meta = {
        cityX, cityZ,
        5000.0, // Charge 5,000 RUB from the clicking player's republic
        0.0,
        TSM_COOP_CMD_CHECK_TERRITORY | TSM_COOP_CMD_CHARGE_TREASURY
    };

    if (g_coop && g_coop->sendCommand)
    {
        // In Singleplayer: executes OnCommand immediately.
        // In Co-op: packets via LS_CMD_PLUGIN_OPAQUE, validates territory & treasury
        //           in Mode=1 (TwoStates), and executes synchronously on tick boundary!
        g_coop->sendCommand(MY_PLUGIN_ID, CMD_SET_RADIUS, &cmd, sizeof(cmd), &meta);
    }
    else
    {
        // Standalone fallback when RepublicMP.dll is not installed at all:
        OnCommand(0, 0, CMD_SET_RADIUS, &cmd, sizeof(cmd));
    }
}

extern "C" __declspec(dllexport) unsigned TsmPluginApiVersion(void) { return TSM_API_VERSION; }

extern "C" __declspec(dllexport) int TsmPluginInit(const TsmHost* host, TsmPluginInfo* info)
{
    g_host = host;
    info->name    = MY_PLUGIN_ID;
    info->version = "1.0.0";
    return 0;
}

extern "C" __declspec(dllexport) int TsmPluginStart(void)
{
    g_coop = (const TsmCoopSyncApi_v1*)g_host->consume(TSM_SERVICE_COOP_SYNC, TSM_COOP_SYNC_VERSION);
    if (g_coop && g_coop->structSize >= sizeof(TsmCoopSyncApi_v1))
    {
        g_coop->registerPlugin(&kCallbacks);
    }
    return 0;
}
```

---

## 5. `TwoStates` (`Mode=1`) Command Policies & Diagnostics

- **`TSM_COOP_CMD_HOST_ONLY`:** Rejects commands submitted by non-Host peers (use for world rules / global difficulty toggles).
- **`TSM_COOP_CMD_CHECK_TERRITORY`:** In `Mode=1` (*Two States: West vs. East SSR*), verifies `TwoStates_CanBuildAt(hdr.worldX, hdr.worldZ, stateOneBased)` deterministically on both peers before applying `onCommand`.
- **`TSM_COOP_CMD_CHARGE_TREASURY`:** Verifies finite non-negative `costRub` / `costUsd` and sufficient balance in the sender's republic (or shared treasury in `Mode=0`), deducting the exact cost atomically before invoking `onCommand` inside the sender's economic attribution scope.
- **Persistence (`tesmio_plugins_state.bin`):** `saveState` chunks (`<= 256 KB` per plugin) are written into `tesmio_plugins_state.bin` (`RPMPPLG1` header + `CRC32` + `pluginNetVersion`) inside the co-op save folder, so both initial join `SaveZip` archives and warm `SaveDelta` resyncs replicate plugin state automatically. Never serialize raw memory pointers — serialize stable IDs, indices, or world `(x, z)` coordinates.
- **Desync Attribution (`DESYNC_DUMP[plugin:<id>]`):** `hashState()` feeds `StateSummary::hashPlugins`. If a plugin diverges between Host and Client, `RepublicMP_Diagnostics.log` reports `"plugins"` and prints per-plugin `DESYNC_DUMP[plugin:<id>] tick=<t> netVer=<v> hash=0x<hex16>` so the exact diverging plugin is identified immediately.
