// SPDX-License-Identifier: GPL-3.0-only
// See coop_plugin_sync.h.
#include "coop_plugin_sync.h"
#include "save_sync.h"
#include "two_states.h"
#include "../lockstep/lockstep_net.h"
#include "../determinism/determinism.h"
#include "../core/diag_log.h"
#include "../core/engine_rva.h"
#include "../core/plugin_conflict.h"
#include "../core/safe_mem.h"
#include "../session/money.h"
#include "../third_party/miniz/miniz.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <system_error>
#include <vector>

namespace {

constexpr uint64_t kFnv1aOffsetBasis64 = 0xCBF29CE484222325ULL;
constexpr uint64_t kFnv1aPrime64       = 0x100000001B3ULL;
constexpr uint32_t kPeerDesyncTailMagic = 0x31474C50u; // 'PLG1'
constexpr unsigned kAllowedCmdFlagsMask =
    TSM_COOP_CMD_HOST_ONLY | TSM_COOP_CMD_CHECK_TERRITORY | TSM_COOP_CMD_CHARGE_TREASURY;

struct RegisteredPluginEntry {
    char                      id[COOP_PLUGIN_ID_CAP];
    uint64_t                  idHash;
    uint32_t                  netVersion;
    TsmCoopPluginCallbacks_v1 cb;
};

INIT_ONCE                          g_coopRegistryOnce = INIT_ONCE_STATIC_INIT;
CRITICAL_SECTION                   g_coopRegistryCs;
std::vector<RegisteredPluginEntry> g_registeredPlugins;
std::atomic<uint64_t>              g_callbackFaultCount{ 0ULL };

inline void MixBytes64(uint64_t& h, const void* data, size_t len)
{
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= kFnv1aPrime64;
    }
}

bool SafeReadRawPluginId(const char* rawId, char outBuf[COOP_PLUGIN_ID_CAP])
{
    memset(outBuf, 0, COOP_PLUGIN_ID_CAP);
    if (!rawId || !IsCanonicalAlignedPtrX64(rawId, 1u)) return false;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        size_t i = 0;
        for (; i < COOP_PLUGIN_ID_CAP; ++i) {
            const char c = rawId[i];
            outBuf[i] = c;
            if (c == '\0') {
                ok = (i > 0u);
                break;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (!ok) memset(outBuf, 0, COOP_PLUGIN_ID_CAP);
    return ok;
}

bool IsReservedWindowsStem(const char* lowerStem, size_t stemLen)
{
    if (stemLen == 3u) {
        return memcmp(lowerStem, "con", 3) == 0 ||
               memcmp(lowerStem, "prn", 3) == 0 ||
               memcmp(lowerStem, "aux", 3) == 0 ||
               memcmp(lowerStem, "nul", 3) == 0;
    }
    if (stemLen == 4u &&
        (memcmp(lowerStem, "com", 3) == 0 || memcmp(lowerStem, "lpt", 3) == 0) &&
        lowerStem[3] >= '1' && lowerStem[3] <= '9') {
        return true;
    }
    return false;
}

bool IsAllowedPluginIdChar(char c)
{
    return (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '_' || c == '-' || c == '.';
}

bool EntryLessCanonical(const RegisteredPluginEntry& a, const RegisteredPluginEntry& b)
{
    if (a.idHash != b.idHash) return a.idHash < b.idHash;
    return strcmp(a.id, b.id) < 0;
}

bool IsPluginEnabledInLoader(const char* normId)
{
    if (!normId || !normId[0]) return false;
    if (!H || !H->consume) return true;

    const TsmPluginManagerApiV2* pm2 = static_cast<const TsmPluginManagerApiV2*>(
        H->consume(TSM_SERVICE_PLUGINS_V2, TSM_PLUGINS_V2_VERSION));
    if (pm2 && pm2->count && pm2->getExtInfo) {
        const int n = pm2->count();
        for (int i = 0; i < n; ++i) {
            TsmPluginExtInfo ext = {};
            ext.structSize = sizeof(ext);
            if (pm2->getExtInfo(i, &ext) != 0) {
                ext.id[sizeof(ext.id) - 1] = '\0';
                if (_stricmp(ext.id, normId) == 0) {
                    return ext.effectiveEnabled != 0;
                }
            }
        }
        return true;
    }

    const TsmPluginManagerApi* pm1 = static_cast<const TsmPluginManagerApi*>(
        H->consume(TSM_SERVICE_PLUGINS, TSM_PLUGINS_VERSION));
    if (pm1 && pm1->count && pm1->getInfo) {
        const int n = pm1->count();
        for (int i = 0; i < n; ++i) {
            char idBuf[64] = {};
            char iniBuf[260] = {};
            int localEn = 0;
            int effEn = 0;
            if (pm1->getInfo(i, idBuf, sizeof(idBuf), iniBuf, sizeof(iniBuf), &localEn, &effEn) != 0) {
                idBuf[sizeof(idBuf) - 1] = '\0';
                if (_stricmp(idBuf, normId) == 0) {
                    return effEn != 0;
                }
            }
        }
    }
    return true;
}

void SnapshotActivePlugins(std::vector<RegisteredPluginEntry>& outEntries)
{
    std::vector<RegisteredPluginEntry> copy;
    {
        TsmScopedCsLock lock(&g_coopRegistryOnce, &g_coopRegistryCs);
        copy = g_registeredPlugins;
    }
    outEntries.clear();
    outEntries.reserve(copy.size());
    for (RegisteredPluginEntry& e : copy) {
        e.cb.pluginId = e.id;
        if (IsPluginEnabledInLoader(e.id)) {
            outEntries.push_back(e);
        }
    }
}

bool FindActivePluginById(const char* rawId, RegisteredPluginEntry* outEntry)
{
    char normId[COOP_PLUGIN_ID_CAP] = {};
    uint64_t idHash = 0ULL;
    if (!CoopPluginSync_ParseAndHashPluginId(rawId, normId, &idHash)) return false;

    bool found = false;
    {
        TsmScopedCsLock lock(&g_coopRegistryOnce, &g_coopRegistryCs);
        for (const RegisteredPluginEntry& e : g_registeredPlugins) {
            if (e.idHash == idHash && strcmp(e.id, normId) == 0) {
                if (outEntry) {
                    *outEntry = e;
                    outEntry->cb.pluginId = outEntry->id;
                }
                found = true;
                break;
            }
        }
    }
    return found && IsPluginEnabledInLoader(normId);
}

bool FindActivePluginByHash(uint64_t idHash, RegisteredPluginEntry* outEntry)
{
    RegisteredPluginEntry matched = {};
    bool found = false;
    {
        TsmScopedCsLock lock(&g_coopRegistryOnce, &g_coopRegistryCs);
        for (const RegisteredPluginEntry& e : g_registeredPlugins) {
            if (e.idHash == idHash) {
                matched = e;
                matched.cb.pluginId = matched.id;
                found = true;
                break;
            }
        }
    }
    if (!found || !IsPluginEnabledInLoader(matched.id)) return false;
    if (outEntry) *outEntry = matched;
    return true;
}

// Single C2712-pure POD SEH boundary for all third-party plugin callback invocations.
typedef void (*PodCallbackThunkFn)(void* ctx);

bool InvokePluginCallbackSeh(const char* pluginId, const char* cbName,
                             PodCallbackThunkFn thunk, void* ctx)
{
    bool ok = false;
    DWORD excCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        thunk(ctx);
        ok = true;
    } __except (excCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (!ok) {
        g_callbackFaultCount.fetch_add(1ULL, std::memory_order_relaxed);
        DiagLog_Printf("ERROR", "[COOP_PLUGIN] fault=0x%08lX plugin='%s' callback='%s'",
                       static_cast<unsigned long>(excCode),
                       pluginId ? pluginId : "?",
                       cbName ? cbName : "?");
    }
    return ok;
}

struct SessionResetCallCtx {
    void (*fn)(unsigned long long, int, int);
    unsigned long long seed;
    int isCoop;
    int gameMode;
};
void ThunkSessionReset(void* p)
{
    SessionResetCallCtx* c = static_cast<SessionResetCallCtx*>(p);
    c->fn(c->seed, c->isCoop, c->gameMode);
}

struct CommandCallCtx {
    void (*fn)(int, int, unsigned short, const void*, unsigned);
    int senderRole;
    int senderStateIdx;
    unsigned short cmdId;
    const void* payload;
    unsigned payloadLen;
};
void ThunkOnCommand(void* p)
{
    CommandCallCtx* c = static_cast<CommandCallCtx*>(p);
    c->fn(c->senderRole, c->senderStateIdx, c->cmdId, c->payload, c->payloadLen);
}

struct SaveStateCallCtx {
    unsigned (*fn)(void*, unsigned);
    void* outBuf;
    unsigned maxLen;
    unsigned written;
};
void ThunkSaveState(void* p)
{
    SaveStateCallCtx* c = static_cast<SaveStateCallCtx*>(p);
    c->written = c->fn(c->outBuf, c->maxLen);
}

struct LoadStateCallCtx {
    int (*fn)(const void*, unsigned);
    const void* buf;
    unsigned len;
    int result;
};
void ThunkLoadState(void* p)
{
    LoadStateCallCtx* c = static_cast<LoadStateCallCtx*>(p);
    c->result = c->fn(c->buf, c->len);
}

struct HashStateCallCtx {
    unsigned long long (*fn)(void);
    unsigned long long result;
};
void ThunkHashState(void* p)
{
    HashStateCallCtx* c = static_cast<HashStateCallCtx*>(p);
    c->result = c->fn();
}

uint64_t SafeEvaluatePluginStateHash(const RegisteredPluginEntry& e)
{
    if (!e.cb.hashState) return 0ULL;
    HashStateCallCtx callCtx = { e.cb.hashState, 0ULL };
    return InvokePluginCallbackSeh(e.id, "hashState", &ThunkHashState, &callCtx)
               ? static_cast<uint64_t>(callCtx.result)
               : 0ULL;
}

int Api_IsCoopSessionActive(void)
{
    return (Commands_Capturing() || Determinism_SessionRunning()) ? 1 : 0;
}

int Api_RegisterPlugin(const TsmCoopPluginCallbacks_v1* cb)
{
    if (!cb || !IsCanonicalAlignedPtrX64(cb, alignof(unsigned))) return 0;
    unsigned callerSize = 0u;
    if (!SafeReadPod(&cb->structSize, &callerSize) ||
        callerSize < sizeof(TsmCoopPluginCallbacks_v1)) {
        return 0;
    }
    TsmCoopPluginCallbacks_v1 cbCopy = {};
    if (!SafeMemcpyPod(&cbCopy, cb, sizeof(cbCopy))) return 0;

    char normId[COOP_PLUGIN_ID_CAP] = {};
    uint64_t idHash = 0ULL;
    if (!CoopPluginSync_ParseAndHashPluginId(cbCopy.pluginId, normId, &idHash)) {
        DiagLog_Printf("ERROR", "[COOP_PLUGIN] registerPlugin rejected invalid pluginId");
        return 0;
    }

    TsmScopedCsLock lock(&g_coopRegistryOnce, &g_coopRegistryCs);
    for (RegisteredPluginEntry& existing : g_registeredPlugins) {
        if (existing.idHash == idHash && strcmp(existing.id, normId) == 0) {
            existing.netVersion = cbCopy.pluginNetVersion;
            existing.cb = cbCopy;
            existing.cb.pluginId = existing.id;
            return 1;
        }
        if (existing.idHash == idHash) {
            DiagLog_Printf("ERROR", "[COOP_PLUGIN] registerPlugin hash collision '%s' vs '%s'",
                           normId, existing.id);
            return 0;
        }
    }
    if (g_registeredPlugins.size() >= COOP_PLUGIN_MAX_REGISTERED) {
        DiagLog_Printf("ERROR", "[COOP_PLUGIN] registerPlugin limit (%u) reached for '%s'",
                       COOP_PLUGIN_MAX_REGISTERED, normId);
        return 0;
    }

    RegisteredPluginEntry entry = {};
    memcpy(entry.id, normId, sizeof(entry.id));
    entry.idHash = idHash;
    entry.netVersion = cbCopy.pluginNetVersion;
    entry.cb = cbCopy;
    entry.cb.pluginId = nullptr;

    auto pos = std::lower_bound(g_registeredPlugins.begin(), g_registeredPlugins.end(),
                                entry, EntryLessCanonical);
    auto inserted = g_registeredPlugins.insert(pos, entry);
    inserted->cb.pluginId = inserted->id;
    for (RegisteredPluginEntry& e : g_registeredPlugins) {
        e.cb.pluginId = e.id;
    }
    DiagLog_Printf("INIT", "[COOP_PLUGIN] registered plugin='%s' hash=0x%016llX netVer=%u",
                   normId, static_cast<unsigned long long>(idHash), cbCopy.pluginNetVersion);
    return 1;
}

int Api_UnregisterPlugin(const char* pluginId)
{
    char normId[COOP_PLUGIN_ID_CAP] = {};
    uint64_t idHash = 0ULL;
    if (!CoopPluginSync_ParseAndHashPluginId(pluginId, normId, &idHash)) return 0;

    TsmScopedCsLock lock(&g_coopRegistryOnce, &g_coopRegistryCs);
    for (size_t i = 0; i < g_registeredPlugins.size(); ++i) {
        if (g_registeredPlugins[i].idHash == idHash &&
            strcmp(g_registeredPlugins[i].id, normId) == 0) {
            g_registeredPlugins.erase(g_registeredPlugins.begin() + static_cast<ptrdiff_t>(i));
            for (RegisteredPluginEntry& e : g_registeredPlugins) {
                e.cb.pluginId = e.id;
            }
            return 1;
        }
    }
    return 0;
}

bool ReadAndValidateCmdMeta(const TsmCoopCmdMeta* meta, TsmCoopCmdMeta* outMeta)
{
    memset(outMeta, 0, sizeof(*outMeta));
    if (!meta) return true;
    if (!SafeMemcpyPod(outMeta, meta, sizeof(*outMeta))) return false;
    if ((outMeta->flags & ~kAllowedCmdFlagsMask) != 0u) return false;
    if ((outMeta->flags & TSM_COOP_CMD_CHECK_TERRITORY) != 0u) {
        if (!isfinite(outMeta->worldX) || !isfinite(outMeta->worldZ)) return false;
    }
    if ((outMeta->flags & TSM_COOP_CMD_CHARGE_TREASURY) != 0u) {
        if (!isfinite(outMeta->costRub) || !isfinite(outMeta->costUsd) ||
            outMeta->costRub < 0.0 || outMeta->costUsd < 0.0) {
            return false;
        }
    }
    return true;
}

int Api_SendCommand(const char* pluginId, unsigned short cmdId,
                    const void* payload, unsigned payloadLen,
                    const TsmCoopCmdMeta* meta)
{
    if (payloadLen > TSM_COOP_MAX_CMD_PAYLOAD) return 0;
    if (payloadLen > 0u && !payload) return 0;

    RegisteredPluginEntry entry = {};
    if (!FindActivePluginById(pluginId, &entry) || !entry.cb.onCommand) return 0;

    TsmCoopCmdMeta metaCopy = {};
    if (!ReadAndValidateCmdMeta(meta, &metaCopy)) return 0;

    uint8_t wireBuf[sizeof(LsPluginOpaqueHeader) + TSM_COOP_MAX_CMD_PAYLOAD] = {};
    uint8_t* payloadDst = wireBuf + sizeof(LsPluginOpaqueHeader);
    if (payloadLen > 0u && !SafeMemcpyPod(payloadDst, payload, payloadLen)) {
        return 0;
    }

    if (Api_IsCoopSessionActive() == 0) {
        CommandCallCtx callCtx = {
            entry.cb.onCommand, 0, 0, cmdId,
            (payloadLen > 0u) ? static_cast<const void*>(payloadDst) : nullptr,
            payloadLen
        };
        return InvokePluginCallbackSeh(entry.id, "onCommand(sp)", &ThunkOnCommand, &callCtx) ? 1 : 0;
    }

    if (!Commands_Capturing()) return 0;

    const int localPid = LockstepNet_LocalPlayerId();
    const int sessRole = Commands_GetSession();
    const bool isClient = (localPid >= 2) ||
                          (sessRole == COMMANDS_PLAYER) ||
                          (TwoStates_IsActive() && TwoStates_LocalState() == 2) ||
                          (sessRole == COMMANDS_OFF && !SaveSync_IsHostRole() &&
                           SaveSync_GetState() == SESSION_CLIENT_IN_GAME);
    const int32_t localRole = (localPid >= 2 && localPid <= LOCKSTEP_MAX_PLAYERS)
        ? static_cast<int32_t>(localPid - 1)
        : (isClient ? 1 : 0);

    LsPluginOpaqueHeader hdr = {};
    hdr.pluginIdHash   = entry.idHash;
    hdr.cmdId          = cmdId;
    hdr.flags          = static_cast<uint16_t>(metaCopy.flags & 0xFFFFu);
    hdr.senderRole     = localRole;
    hdr.senderStateIdx = (TwoStates_IsActive() && isClient) ? 1 : 0;
    hdr.worldX         = metaCopy.worldX;
    hdr.worldZ         = metaCopy.worldZ;
    hdr.costRub        = metaCopy.costRub;
    hdr.costUsd        = metaCopy.costUsd;
    hdr.payloadLen     = payloadLen;
    memcpy(wireBuf, &hdr, sizeof(hdr));

    Commands_Submit(LS_CMD_PLUGIN_OPAQUE, wireBuf, sizeof(hdr) + static_cast<size_t>(payloadLen));
    return 1;
}

unsigned Api_SimRandU32(const char* pluginId, unsigned siteTag)
{
    char normId[COOP_PLUGIN_ID_CAP] = {};
    uint64_t idHash = kFnv1aOffsetBasis64;
    (void)CoopPluginSync_ParseAndHashPluginId(pluginId, normId, &idHash);
    return Determinism_PluginSiteRand(idHash, static_cast<uint32_t>(siteTag));
}

const TsmCoopSyncApi_v1 kCoopSyncApiV1 = {
    sizeof(TsmCoopSyncApi_v1),
    &Api_RegisterPlugin,
    &Api_UnregisterPlugin,
    &Api_IsCoopSessionActive,
    &Api_SendCommand,
    &Api_SimRandU32,
};

bool CheckAndChargeCommandTreasury(const LsPluginOpaqueHeader& hdr)
{
    if ((hdr.flags & TSM_COOP_CMD_CHARGE_TREASURY) == 0u) return true;
    if (!isfinite(hdr.costRub) || !isfinite(hdr.costUsd) ||
        hdr.costRub < 0.0 || hdr.costUsd < 0.0) {
        return false;
    }
    if (hdr.costRub == 0.0 && hdr.costUsd == 0.0) return true;
    if (!g_exeBase) return false;

    int32_t noCost = 0;
    if (SafeReadPod(g_exeBase + WORLD_RVA + MONEY_NOCOST_OFFSET, &noCost) && noCost != 0) {
        return true;
    }

    double curRub = 0.0;
    double curUsd = 0.0;
    if (!SafeReadPod(g_exeBase + WORLD_RVA + MONEY_RUB_OFFSET, &curRub) ||
        !SafeReadPod(g_exeBase + WORLD_RVA + MONEY_USD_OFFSET, &curUsd)) {
        return false;
    }
    if (!isfinite(curRub) || !isfinite(curUsd) ||
        curRub < hdr.costRub || curUsd < hdr.costUsd) {
        return false;
    }
    const double nextRub = curRub - hdr.costRub;
    const double nextUsd = curUsd - hdr.costUsd;
    return SafeWritePod(g_exeBase + WORLD_RVA + MONEY_RUB_OFFSET, nextRub) &&
           SafeWritePod(g_exeBase + WORLD_RVA + MONEY_USD_OFFSET, nextUsd);
}

struct ValidatedStateChunkRef {
    RegisteredPluginEntry plugin;
    const uint8_t*        payload;
    uint32_t              byteLen;
    bool                  hasActiveTarget;
};

bool WriteFileAtomically(const std::filesystem::path& targetPath, const uint8_t* data, size_t len)
{
    std::error_code ec;
    std::filesystem::create_directories(targetPath.parent_path(), ec);
    std::filesystem::path tmpPath = targetPath;
    tmpPath += L".tmp";

    HANDLE hFile = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    bool writeOk = true;
    size_t offset = 0u;
    while (offset < len) {
        const size_t rem = len - offset;
        const DWORD chunk = static_cast<DWORD>(rem > (1u << 20) ? (1u << 20) : rem);
        DWORD written = 0u;
        if (!WriteFile(hFile, data + offset, chunk, &written, nullptr) || written != chunk) {
            writeOk = false;
            break;
        }
        offset += static_cast<size_t>(written);
    }
    if (writeOk) {
        FlushFileBuffers(hFile);
    }
    CloseHandle(hFile);
    if (!writeOk) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    if (!MoveFileExW(tmpPath.c_str(), targetPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

bool ReadWholeStateFile(const std::filesystem::path& filePath, std::vector<uint8_t>& outBytes)
{
    outBytes.clear();
    HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fileSize = {};
    constexpr LONGLONG kMaxStateFileBytes =
        static_cast<LONGLONG>(sizeof(CoopPluginStateFileHeader)) +
        static_cast<LONGLONG>(COOP_PLUGIN_MAX_REGISTERED) *
            (static_cast<LONGLONG>(sizeof(CoopPluginStateChunkHeader)) +
             static_cast<LONGLONG>(TSM_COOP_MAX_STATE_BYTES));
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart < 0 ||
        fileSize.QuadPart > kMaxStateFileBytes) {
        CloseHandle(hFile);
        return false;
    }

    const size_t totalLen = static_cast<size_t>(fileSize.QuadPart);
    outBytes.resize(totalLen);
    size_t offset = 0u;
    bool readOk = true;
    while (offset < totalLen) {
        const size_t rem = totalLen - offset;
        const DWORD chunk = static_cast<DWORD>(rem > (1u << 20) ? (1u << 20) : rem);
        DWORD got = 0u;
        if (!ReadFile(hFile, outBytes.data() + offset, chunk, &got, nullptr) || got != chunk) {
            readOk = false;
            break;
        }
        offset += static_cast<size_t>(got);
    }
    CloseHandle(hFile);
    if (!readOk) outBytes.clear();
    return readOk;
}

void EmitPluginLogLine(const char* fmt, ...)
{
    char body[512] = {};
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(body, sizeof(body), _TRUNCATE, fmt ? fmt : "", ap);
    va_end(ap);
    if (H && H->log) {
        Logf("republicmp  %s", body);
    } else {
        DiagLog_Printf("DESYNC", "%s", body);
    }
}

bool ResolvePostLoadSaveRel(const uint8_t* exeBase, char* outRel, size_t outCap)
{
    if (!exeBase || !outRel || outCap == 0u) return false;
    outRel[0] = '\0';
    uint8_t terrainFlag = 0u;
    if (!SafeReadPod(exeBase + TERRAIN_FLAG_DAT_RVA, &terrainFlag) || terrainFlag != 0u) {
        return false;
    }
    char rawRel[128] = {};
    if (!SafeMemcpyPod(rawRel, exeBase + SAVE_NAME_DAT_RVA, sizeof(rawRel) - 1u)) {
        return false;
    }
    rawRel[sizeof(rawRel) - 1u] = '\0';
    if ((_strnicmp(rawRel, "save\\", 5) != 0 && _strnicmp(rawRel, "save/", 5) != 0) || !rawRel[5]) {
        return false;
    }
    strncpy_s(outRel, outCap, rawRel + 5, _TRUNCATE);
    return outRel[0] != '\0';
}

} // namespace

void CoopPluginSync_Bind(const TsmHost* host)
{
    if (host) {
        TsmBind(host);
    }
}

bool CoopPluginSync_ProvideService(const TsmHost* host)
{
    if (host) {
        TsmBind(host);
    }
    if (!host || !host->provide) return false;
    if (host->consume && host->consume(TSM_SERVICE_COOP_SYNC, TSM_COOP_SYNC_VERSION) != nullptr) {
        return true;
    }
    return host->provide(TSM_SERVICE_COOP_SYNC, TSM_COOP_SYNC_VERSION, &kCoopSyncApiV1) != 0;
}

const TsmCoopSyncApi_v1* CoopPluginSync_GetApi(void)
{
    return &kCoopSyncApiV1;
}

bool CoopPluginSync_NormalizePluginId(const char* rawId, char outNorm[48])
{
    if (!outNorm) return false;
    char rawCopy[COOP_PLUGIN_ID_CAP] = {};
    if (!SafeReadRawPluginId(rawId, rawCopy)) {
        memset(outNorm, 0, COOP_PLUGIN_ID_CAP);
        return false;
    }

    size_t len = 0u;
    char prev = '\0';
    for (; len < COOP_PLUGIN_ID_CAP - 1u && rawCopy[len] != '\0'; ++len) {
        char c = rawCopy[len];
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
        if (!IsAllowedPluginIdChar(c)) {
            memset(outNorm, 0, COOP_PLUGIN_ID_CAP);
            return false;
        }
        if (c == '.' && prev == '.') {
            memset(outNorm, 0, COOP_PLUGIN_ID_CAP);
            return false;
        }
        outNorm[len] = c;
        prev = c;
    }
    if (len == 0u || rawCopy[len] != '\0' || outNorm[0] == '.' || outNorm[len - 1u] == '.') {
        memset(outNorm, 0, COOP_PLUGIN_ID_CAP);
        return false;
    }
    for (size_t k = len; k < COOP_PLUGIN_ID_CAP; ++k) {
        outNorm[k] = '\0';
    }

    const char* dot = strchr(outNorm, '.');
    const size_t stemLen = dot ? static_cast<size_t>(dot - outNorm) : len;
    if (IsReservedWindowsStem(outNorm, stemLen)) {
        memset(outNorm, 0, COOP_PLUGIN_ID_CAP);
        return false;
    }
    return true;
}

uint64_t CoopPluginSync_HashNormalizedId(const char* normId)
{
    uint64_t h = kFnv1aOffsetBasis64;
    if (!normId) return h;
    for (size_t i = 0u; i < COOP_PLUGIN_ID_CAP - 1u && normId[i] != '\0'; ++i) {
        h ^= static_cast<uint8_t>(normId[i]);
        h *= kFnv1aPrime64;
    }
    return h;
}

bool CoopPluginSync_ParseAndHashPluginId(const char* rawId, char outNorm[48], uint64_t* outHash)
{
    if (!CoopPluginSync_NormalizePluginId(rawId, outNorm)) {
        if (outHash) *outHash = 0ULL;
        return false;
    }
    if (outHash) *outHash = CoopPluginSync_HashNormalizedId(outNorm);
    return true;
}

size_t CoopPluginSync_GetRegisteredCount(void)
{
    TsmScopedCsLock lock(&g_coopRegistryOnce, &g_coopRegistryCs);
    return g_registeredPlugins.size();
}

size_t CoopPluginSync_GetActiveRegisteredCount(void)
{
    std::vector<RegisteredPluginEntry> active;
    SnapshotActivePlugins(active);
    return active.size();
}

bool CoopPluginSync_IsPluginRegistered(const char* pluginId)
{
    char normId[COOP_PLUGIN_ID_CAP] = {};
    uint64_t idHash = 0ULL;
    if (!CoopPluginSync_ParseAndHashPluginId(pluginId, normId, &idHash)) return false;

    TsmScopedCsLock lock(&g_coopRegistryOnce, &g_coopRegistryCs);
    for (const RegisteredPluginEntry& e : g_registeredPlugins) {
        if (e.idHash == idHash && strcmp(e.id, normId) == 0) {
            return true;
        }
    }
    return false;
}

size_t CoopPluginSync_BuildRegisteredCsv(char* outCsv, size_t maxLen)
{
    if (outCsv && maxLen > 0u) outCsv[0] = '\0';
    std::vector<RegisteredPluginEntry> copy;
    {
        TsmScopedCsLock lock(&g_coopRegistryOnce, &g_coopRegistryCs);
        copy = g_registeredPlugins;
    }
    size_t written = 0u;
    size_t count = 0u;
    for (const RegisteredPluginEntry& e : copy) {
        const size_t idLen = strlen(e.id);
        const size_t need = (count > 0u ? 1u : 0u) + idLen;
        if (outCsv && maxLen > 0u && written + need + 1u <= maxLen) {
            if (count > 0u) outCsv[written++] = ',';
            memcpy(outCsv + written, e.id, idLen);
            written += idLen;
            outCsv[written] = '\0';
        }
        ++count;
    }
    return count;
}

void CoopPluginSync_NotifySessionReset(uint64_t seed, bool isCoop, int gameMode)
{
    if (H) {
        PluginConflict_RefreshUserPluginRanges(H);
    }
    std::vector<RegisteredPluginEntry> active;
    SnapshotActivePlugins(active);
    for (const RegisteredPluginEntry& e : active) {
        if (!e.cb.onSessionReset) continue;
        SessionResetCallCtx ctx = {
            e.cb.onSessionReset,
            static_cast<unsigned long long>(seed),
            isCoop ? 1 : 0,
            gameMode
        };
        (void)InvokePluginCallbackSeh(e.id, "onSessionReset", &ThunkSessionReset, &ctx);
    }
}

static bool ResolvePluginSenderRoleAndState(int senderPlayerId, int stateOwner,
                                            int32_t hdrRole, int32_t hdrStateIdx,
                                            int32_t* outRole, int32_t* outStateIdx)
{
    const bool twoStates = TwoStates_IsActive();
    if (senderPlayerId <= 0) {
        if (hdrRole < 0 || hdrRole >= LOCKSTEP_MAX_PLAYERS ||
            (hdrStateIdx != 0 && hdrStateIdx != 1)) {
            return false;
        }
        *outRole = hdrRole;
        *outStateIdx = twoStates
            ? ((stateOwner >= 1) ? ((stateOwner == 2) ? 1 : 0) : hdrStateIdx)
            : 0;
        return true;
    }
    if (senderPlayerId < 0 || senderPlayerId > LOCKSTEP_MAX_PLAYERS) {
        return false;
    }
    const int effRole = (senderPlayerId <= 1) ? 0 : (senderPlayerId - 1);
    if (effRole < 0 || effRole >= LOCKSTEP_MAX_PLAYERS) {
        return false;
    }
    const int resolvedOwner = (stateOwner >= 1)
        ? stateOwner
        : ((twoStates && senderPlayerId >= 2) ? 2 : 1);
    *outRole = static_cast<int32_t>(effRole);
    *outStateIdx = (twoStates && resolvedOwner == 2) ? 1 : 0;
    return true;
}

bool CoopPluginSync_SanitizeRemoteOpaqueCommand(void* data, size_t size, int senderPlayerId, int stateOwner)
{
    if (!data || size < sizeof(LsPluginOpaqueHeader)) return false;
    if (senderPlayerId < 1 || senderPlayerId > LOCKSTEP_MAX_PLAYERS) return false;
    LsPluginOpaqueHeader hdr = {};
    memcpy(&hdr, data, sizeof(hdr));
    if (hdr.payloadLen > TSM_COOP_MAX_CMD_PAYLOAD ||
        size != sizeof(LsPluginOpaqueHeader) + static_cast<size_t>(hdr.payloadLen)) {
        return false;
    }
    int32_t effRole = 0;
    int32_t effStateIdx = 0;
    if (!ResolvePluginSenderRoleAndState(senderPlayerId, stateOwner, 0, 0, &effRole, &effStateIdx)) {
        return false;
    }
    hdr.senderRole     = effRole;
    hdr.senderStateIdx = effStateIdx;
    memcpy(data, &hdr, sizeof(hdr));
    return true;
}

bool CoopPluginSync_ApplyOpaqueCommand(const void* data, size_t size, int senderPlayerId, int stateOwner)
{
    if (!data || size < sizeof(LsPluginOpaqueHeader)) return false;
    LsPluginOpaqueHeader hdr = {};
    memcpy(&hdr, data, sizeof(hdr));
    if (hdr.payloadLen > TSM_COOP_MAX_CMD_PAYLOAD ||
        size != sizeof(LsPluginOpaqueHeader) + static_cast<size_t>(hdr.payloadLen)) {
        return false;
    }
    if ((static_cast<unsigned>(hdr.flags) & ~kAllowedCmdFlagsMask) != 0u) {
        return false;
    }

    int32_t effRole = 0;
    int32_t effStateIdx = 0;
    if (!ResolvePluginSenderRoleAndState(senderPlayerId, stateOwner,
                                         hdr.senderRole, hdr.senderStateIdx,
                                         &effRole, &effStateIdx)) {
        return false;
    }

    RegisteredPluginEntry entry = {};
    if (!FindActivePluginByHash(hdr.pluginIdHash, &entry) || !entry.cb.onCommand) {
        return false;
    }

    if ((hdr.flags & TSM_COOP_CMD_HOST_ONLY) != 0u && effRole != 0) {
        return false;
    }
    if ((hdr.flags & TSM_COOP_CMD_CHECK_TERRITORY) != 0u) {
        if (!isfinite(hdr.worldX) || !isfinite(hdr.worldZ)) return false;
        if (TwoStates_IsActive()) {
            const int stateOneBased = (effStateIdx == 1) ? 2 : 1;
            if (!TwoStates_CanBuildAt(hdr.worldX, hdr.worldZ, stateOneBased)) {
                return false;
            }
        }
    }

    const int mountOwner = (effStateIdx == 1) ? 2 : 1;
    const bool needMount = TwoStates_IsActive() && (TwoStates_GetCommandOwner() == 0);
    if (needMount) {
        TwoStates_BeginCommand(mountOwner);
    }

    bool ok = CheckAndChargeCommandTreasury(hdr);
    if (ok) {
        const void* payloadPtr = (hdr.payloadLen > 0u)
            ? static_cast<const void*>(static_cast<const uint8_t*>(data) + sizeof(LsPluginOpaqueHeader))
            : nullptr;
        CommandCallCtx callCtx = {
            entry.cb.onCommand,
            static_cast<int>(effRole),
            static_cast<int>(effStateIdx),
            hdr.cmdId,
            payloadPtr,
            hdr.payloadLen
        };
        ok = InvokePluginCallbackSeh(entry.id, "onCommand", &ThunkOnCommand, &callCtx);
    }

    if (needMount) {
        TwoStates_EndCommand(mountOwner);
    }
    return ok;
}

bool CoopPluginSync_SerializeStateBlob(std::vector<uint8_t>& outBlob, size_t* outChunkCount)
{
    outBlob.clear();
    if (outChunkCount) *outChunkCount = 0u;

    std::vector<RegisteredPluginEntry> active;
    SnapshotActivePlugins(active);

    CoopPluginStateFileHeader fileHdr = {};
    memcpy(fileHdr.magic, COOP_PLUGIN_STATE_MAGIC, sizeof(fileHdr.magic));
    fileHdr.formatVersion = COOP_PLUGIN_STATE_VERSION;
    fileHdr.chunkCount = 0u;
    outBlob.resize(sizeof(fileHdr));

    std::vector<uint8_t> scratch;
    for (const RegisteredPluginEntry& e : active) {
        if (!e.cb.saveState) continue;
        if (scratch.empty()) scratch.resize(TSM_COOP_MAX_STATE_BYTES);

        SaveStateCallCtx callCtx = { e.cb.saveState, scratch.data(), TSM_COOP_MAX_STATE_BYTES, 0u };
        if (!InvokePluginCallbackSeh(e.id, "saveState", &ThunkSaveState, &callCtx) ||
            callCtx.written > TSM_COOP_MAX_STATE_BYTES) {
            DiagLog_Printf("ERROR", "[COOP_PLUGIN] saveState invalid byte count (%u) for '%s'",
                           callCtx.written, e.id);
            outBlob.clear();
            return false;
        }

        CoopPluginStateChunkHeader chunkHdr = {};
        memcpy(chunkHdr.pluginId, e.id, sizeof(chunkHdr.pluginId));
        chunkHdr.pluginNetVersion = e.netVersion;
        chunkHdr.byteLen = callCtx.written;
        chunkHdr.crc32 = (callCtx.written > 0u)
            ? static_cast<uint32_t>(mz_crc32(MZ_CRC32_INIT, scratch.data(), callCtx.written))
            : static_cast<uint32_t>(MZ_CRC32_INIT);

        const size_t off = outBlob.size();
        outBlob.resize(off + sizeof(chunkHdr) + static_cast<size_t>(callCtx.written));
        memcpy(outBlob.data() + off, &chunkHdr, sizeof(chunkHdr));
        if (callCtx.written > 0u) {
            memcpy(outBlob.data() + off + sizeof(chunkHdr), scratch.data(), callCtx.written);
        }
        ++fileHdr.chunkCount;
    }

    memcpy(outBlob.data(), &fileHdr, sizeof(fileHdr));
    if (outChunkCount) *outChunkCount = static_cast<size_t>(fileHdr.chunkCount);
    return true;
}

bool CoopPluginSync_DeserializeStateBlob(const void* data, size_t len, size_t* outLoadedCount)
{
    if (outLoadedCount) *outLoadedCount = 0u;
    if (!data || len < sizeof(CoopPluginStateFileHeader)) return false;

    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    CoopPluginStateFileHeader fileHdr = {};
    memcpy(&fileHdr, bytes, sizeof(fileHdr));
    if (memcmp(fileHdr.magic, COOP_PLUGIN_STATE_MAGIC, sizeof(fileHdr.magic)) != 0 ||
        fileHdr.formatVersion != COOP_PLUGIN_STATE_VERSION ||
        fileHdr.chunkCount > COOP_PLUGIN_MAX_REGISTERED) {
        DiagLog_Printf("ERROR", "[COOP_PLUGIN] invalid RPMPPLG1 header (ver=%u chunks=%u)",
                       fileHdr.formatVersion, fileHdr.chunkCount);
        return false;
    }

    std::vector<ValidatedStateChunkRef> plan;
    plan.reserve(fileHdr.chunkCount);
    std::vector<uint64_t> seenHashes;
    seenHashes.reserve(fileHdr.chunkCount);

    size_t offset = sizeof(CoopPluginStateFileHeader);
    for (uint32_t i = 0u; i < fileHdr.chunkCount; ++i) {
        if (len - offset < sizeof(CoopPluginStateChunkHeader)) return false;
        CoopPluginStateChunkHeader chunkHdr = {};
        memcpy(&chunkHdr, bytes + offset, sizeof(chunkHdr));
        offset += sizeof(chunkHdr);

        if (chunkHdr.byteLen > TSM_COOP_MAX_STATE_BYTES ||
            len - offset < static_cast<size_t>(chunkHdr.byteLen)) {
            return false;
        }
        if (memchr(chunkHdr.pluginId, '\0', sizeof(chunkHdr.pluginId)) == nullptr) {
            return false;
        }

        char normId[COOP_PLUGIN_ID_CAP] = {};
        uint64_t idHash = 0ULL;
        if (!CoopPluginSync_ParseAndHashPluginId(chunkHdr.pluginId, normId, &idHash)) {
            return false;
        }
        if (std::find(seenHashes.begin(), seenHashes.end(), idHash) != seenHashes.end()) {
            return false;
        }
        seenHashes.push_back(idHash);

        const uint8_t* payloadPtr = bytes + offset;
        offset += static_cast<size_t>(chunkHdr.byteLen);

        const uint32_t actualCrc = (chunkHdr.byteLen > 0u)
            ? static_cast<uint32_t>(mz_crc32(MZ_CRC32_INIT, payloadPtr, chunkHdr.byteLen))
            : static_cast<uint32_t>(MZ_CRC32_INIT);
        if (actualCrc != chunkHdr.crc32) {
            DiagLog_Printf("ERROR", "[COOP_PLUGIN] CRC32 mismatch for '%s' (expected=0x%08X actual=0x%08X)",
                           normId, chunkHdr.crc32, actualCrc);
            return false;
        }

        ValidatedStateChunkRef ref = {};
        ref.payload = payloadPtr;
        ref.byteLen = chunkHdr.byteLen;
        ref.hasActiveTarget = FindActivePluginById(normId, &ref.plugin);
        if (ref.hasActiveTarget) {
            if (ref.plugin.netVersion != chunkHdr.pluginNetVersion) {
                DiagLog_Printf("ERROR", "[COOP_PLUGIN] pluginNetVersion mismatch for '%s' (save=%u local=%u)",
                               normId, chunkHdr.pluginNetVersion, ref.plugin.netVersion);
                return false;
            }
            if (!ref.plugin.cb.loadState) {
                DiagLog_Printf("ERROR", "[COOP_PLUGIN] plugin '%s' lacks loadState callback", normId);
                return false;
            }
        }
        plan.push_back(ref);
    }

    if (offset != len) return false;

    size_t loaded = 0u;
    for (const ValidatedStateChunkRef& ref : plan) {
        if (!ref.hasActiveTarget) continue;
        LoadStateCallCtx callCtx = {
            ref.plugin.cb.loadState,
            (ref.byteLen > 0u) ? static_cast<const void*>(ref.payload) : nullptr,
            ref.byteLen,
            0
        };
        if (!InvokePluginCallbackSeh(ref.plugin.id, "loadState", &ThunkLoadState, &callCtx) ||
            callCtx.result == 0) {
            DiagLog_Printf("ERROR", "[COOP_PLUGIN] loadState rejected %u bytes for '%s'",
                           ref.byteLen, ref.plugin.id);
            return false;
        }
        ++loaded;
    }
    if (outLoadedCount) *outLoadedCount = loaded;
    return true;
}

bool CoopPluginSync_HasSavedStateInDir(const char* saveDir)
{
    if (!saveDir || !saveDir[0]) return false;
    std::error_code ec;
    const std::filesystem::path p = std::filesystem::path(saveDir) / COOP_PLUGIN_STATE_FILENAME;
    return std::filesystem::exists(p, ec) && std::filesystem::is_regular_file(p, ec) && !ec;
}

bool CoopPluginSync_SaveToDir(const char* saveDir)
{
    if (!saveDir || !saveDir[0]) return false;
    const std::filesystem::path filePath = std::filesystem::path(saveDir) / COOP_PLUGIN_STATE_FILENAME;

    std::vector<RegisteredPluginEntry> active;
    SnapshotActivePlugins(active);
    bool anySaveCb = false;
    for (const RegisteredPluginEntry& e : active) {
        if (e.cb.saveState) {
            anySaveCb = true;
            break;
        }
    }
    if (!anySaveCb) {
        std::error_code ec;
        if (std::filesystem::exists(filePath, ec)) {
            std::filesystem::remove(filePath, ec);
        }
        return true;
    }

    std::vector<uint8_t> blob;
    size_t chunkCount = 0u;
    if (!CoopPluginSync_SerializeStateBlob(blob, &chunkCount)) {
        return false;
    }
    const bool ok = WriteFileAtomically(filePath, blob.data(), blob.size());
    if (ok) {
        DiagLog_Printf("INFO", "[COOP_PLUGIN] saved %s (%zu chunks, %zu bytes)",
                       COOP_PLUGIN_STATE_FILENAME, chunkCount, blob.size());
    }
    return ok;
}

bool CoopPluginSync_LoadFromDir(const char* saveDir)
{
    if (!saveDir || !saveDir[0]) return false;
    const std::filesystem::path filePath = std::filesystem::path(saveDir) / COOP_PLUGIN_STATE_FILENAME;
    std::vector<uint8_t> bytes;
    if (!ReadWholeStateFile(filePath, bytes)) {
        return false;
    }
    size_t loadedCount = 0u;
    const bool ok = CoopPluginSync_DeserializeStateBlob(bytes.data(), bytes.size(), &loadedCount);
    if (ok) {
        DiagLog_Printf("INFO", "[COOP_PLUGIN] loaded %s (%zu plugins restored, %zu bytes)",
                       COOP_PLUGIN_STATE_FILENAME, loadedCount, bytes.size());
    }
    return ok;
}

void CoopPluginSync_TryLoadPostWorldLoad(const uint8_t* exeBase)
{
    if (CoopPluginSync_GetActiveRegisteredCount() == 0u) return;
    char saveName[128] = {};
    if (!ResolvePostLoadSaveRel(exeBase, saveName, sizeof(saveName))) return;

    const char* gameDir = DiagLog_GetGameDir();
    if (!gameDir || !gameDir[0]) return;

    const std::filesystem::path mediaDir = std::filesystem::path(gameDir) / "media_soviet";
    const std::filesystem::path candidates[2] = {
        mediaDir / "save" / saveName,
        mediaDir / "save_coop" / saveName,
    };
    for (const std::filesystem::path& dir : candidates) {
        const std::string dirStr = dir.string();
        if (CoopPluginSync_HasSavedStateInDir(dirStr.c_str())) {
            (void)CoopPluginSync_LoadFromDir(dirStr.c_str());
            return;
        }
    }
}

uint64_t CoopPluginSync_ComputeCombinedStateHash(void)
{
    uint64_t combined = kFnv1aOffsetBasis64;
    std::vector<RegisteredPluginEntry> active;
    SnapshotActivePlugins(active);
    for (const RegisteredPluginEntry& e : active) {
        const uint64_t pluginHash = SafeEvaluatePluginStateHash(e);
        MixBytes64(combined, &e.idHash, sizeof(e.idHash));
        MixBytes64(combined, &e.netVersion, sizeof(e.netVersion));
        MixBytes64(combined, &pluginHash, sizeof(pluginHash));
    }
    return combined;
}

void CoopPluginSync_LogDesyncBreakdown(unsigned long long tick)
{
    std::vector<RegisteredPluginEntry> active;
    SnapshotActivePlugins(active);
    for (const RegisteredPluginEntry& e : active) {
        const uint64_t pluginHash = SafeEvaluatePluginStateHash(e);
        EmitPluginLogLine("DESYNC_DUMP[plugin:%s] tick=%llu netVer=%u hash=0x%016llX",
                          e.id, tick, e.netVersion, static_cast<unsigned long long>(pluginHash));
    }
}

void CoopPluginSync_AppendDesyncPeerTail(std::vector<uint8_t>& ioPacket)
{
    std::vector<RegisteredPluginEntry> active;
    SnapshotActivePlugins(active);
    if (active.empty()) return;

    const uint32_t magic = kPeerDesyncTailMagic;
    const uint32_t count = static_cast<uint32_t>(active.size());
    const size_t baseOff = ioPacket.size();
    ioPacket.resize(baseOff + sizeof(magic) + sizeof(count) + active.size() * sizeof(CoopPluginPeerHashEntry));
    memcpy(ioPacket.data() + baseOff, &magic, sizeof(magic));
    memcpy(ioPacket.data() + baseOff + sizeof(magic), &count, sizeof(count));

    size_t writeOff = baseOff + sizeof(magic) + sizeof(count);
    for (const RegisteredPluginEntry& e : active) {
        CoopPluginPeerHashEntry item = {};
        memcpy(item.pluginId, e.id, sizeof(item.pluginId));
        item.pluginNetVersion = e.netVersion;
        item.stateHash = SafeEvaluatePluginStateHash(e);
        memcpy(ioPacket.data() + writeOff, &item, sizeof(item));
        writeOff += sizeof(item);
    }
}

void CoopPluginSync_LogPeerDesyncComparison(unsigned long long tick, const void* tailData, size_t tailLen)
{
    if (!tailData || tailLen < sizeof(uint32_t) * 2u) return;
    const uint8_t* ptr = static_cast<const uint8_t*>(tailData);
    uint32_t magic = 0u;
    uint32_t count = 0u;
    memcpy(&magic, ptr, sizeof(magic));
    memcpy(&count, ptr + sizeof(magic), sizeof(count));
    if (magic != kPeerDesyncTailMagic || count == 0u || count > COOP_PLUGIN_MAX_REGISTERED) return;
    const size_t expectedBytes = sizeof(magic) + sizeof(count) + static_cast<size_t>(count) * sizeof(CoopPluginPeerHashEntry);
    if (tailLen < expectedBytes) return;

    size_t off = sizeof(magic) + sizeof(count);
    for (uint32_t i = 0u; i < count; ++i) {
        CoopPluginPeerHashEntry peer = {};
        memcpy(&peer, ptr + off, sizeof(peer));
        off += sizeof(peer);
        peer.pluginId[sizeof(peer.pluginId) - 1u] = '\0';

        RegisteredPluginEntry local = {};
        if (!FindActivePluginById(peer.pluginId, &local)) {
            EmitPluginLogLine("DESYNC_DUMP[plugin:%s] tick=%llu host=0x%016llX client=MISSING status=MISMATCH",
                              peer.pluginId, tick, static_cast<unsigned long long>(peer.stateHash));
            continue;
        }
        const uint64_t localHash = SafeEvaluatePluginStateHash(local);
        EmitPluginLogLine("DESYNC_DUMP[plugin:%s] tick=%llu host=0x%016llX client=0x%016llX status=%s",
                          local.id, tick,
                          static_cast<unsigned long long>(peer.stateHash),
                          static_cast<unsigned long long>(localHash),
                          (peer.stateHash == localHash) ? "MATCH" : "MISMATCH");
    }
}

void CoopPluginSync_ResetRegistryForTest(void)
{
    TsmScopedCsLock lock(&g_coopRegistryOnce, &g_coopRegistryCs);
    g_registeredPlugins.clear();
    g_callbackFaultCount.store(0ULL, std::memory_order_relaxed);
}

uint64_t CoopPluginSync_GetCallbackFaultCountForTest(void)
{
    return g_callbackFaultCount.load(std::memory_order_relaxed);
}
