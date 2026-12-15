// SPDX-License-Identifier: GPL-3.0-only
// See plugin_conflict.h.
#include "plugin_conflict.h"
#include "diag_log.h"
#include "safe_mem.h"
#include "tesmio_api.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <cstdio>
#include <cstring>

namespace {

constexpr size_t kMaxForeignRanges = 8;
constexpr size_t kMaxUserPluginRanges = 32;
constexpr size_t kMaxConflictEntries = 32;

struct ForeignModuleRange {
    uintptr_t base;
    uintptr_t end;
};

struct UserPluginModuleRange {
    uintptr_t base;
    uintptr_t end;
    char      file[64];
};

struct InternalConflictRecord {
    PluginConflictEntry entry;
    std::wstring        normPathKey;
};

ForeignModuleRange    g_foreignRanges[kMaxForeignRanges] = {};
std::atomic<int>      g_foreignRangeCount{0};
UserPluginModuleRange g_userPluginRanges[kMaxUserPluginRanges] = {};
std::atomic<int>      g_userPluginRangeCount{0};
std::atomic<const TsmPluginManagerApiV2*> g_boundPluginsV2{nullptr};
std::atomic<int>      g_conflictCount{0};

INIT_ONCE                g_conflictLockOnce = INIT_ONCE_STATIC_INIT;
CRITICAL_SECTION         g_conflictLock;
std::vector<InternalConflictRecord> g_conflicts;

const char* const kForeignStems[] = {
    "multiplayer",
    "wrsr_mp",
    "wrsrmp",
    "wrsr_multiplayer",
    "soviet_mp",
    "sovietmp"
};

const wchar_t* const kWorkshopItemIds[] = {
    L"3823543010",
    L"3834234182"
};

const char* BaseFileNamePtr(const char* path)
{
    if (!path) return "";
    const char* s1 = strrchr(path, '\\');
    const char* s2 = strrchr(path, '/');
    const char* sep = (!s1) ? s2 : (!s2 ? s1 : (s1 > s2 ? s1 : s2));
    return sep ? (sep + 1) : path;
}

void CopyAsciiLockFree(char* dst, size_t dstCap, const char* src)
{
    if (!dst || dstCap == 0) return;
    size_t i = 0;
    if (src) {
        for (; src[i] != '\0' && i + 1 < dstCap; ++i) {
            dst[i] = src[i];
        }
    }
    dst[i] = '\0';
}

bool IsRepublicMpFileLockFree(const char* file)
{
    static const char kTarget[] = "republicmp.dll";
    if (!file) return false;
    for (size_t i = 0; ; ++i) {
        char c = file[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        if (c != kTarget[i]) return false;
        if (c == '\0') return true;
    }
}

std::wstring Utf8OrAcpToWide(const char* s)
{
    if (!s || !s[0]) return L"";
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, nullptr, 0);
    UINT cp = CP_UTF8;
    if (n <= 0) {
        cp = CP_ACP;
        n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    }
    if (n <= 0) return L"";
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(cp, 0, s, -1, &out[0], n);
    if (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

std::string WideToUtf8(const wchar_t* ws)
{
    if (!ws || !ws[0]) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, &out[0], n, nullptr, nullptr);
    if (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

std::wstring JoinPathW(const std::wstring& base, const wchar_t* child)
{
    if (base.empty()) return child ? std::wstring(child) : L"";
    std::wstring out = base;
    while (!out.empty() && (out.back() == L'\\' || out.back() == L'/')) {
        out.pop_back();
    }
    if (!child || !child[0]) return out;
    while (*child == L'\\' || *child == L'/') ++child;
    if (out.empty()) return std::wstring(child);
    out.push_back(L'\\');
    out.append(child);
    return out;
}

std::wstring NormalizeWidePathKey(const std::wstring& raw)
{
    if (raw.empty()) return L"";
    std::wstring norm = raw;
    DWORD cap = MAX_PATH * 2;
    for (int attempt = 0; attempt < 4; ++attempt) {
        std::vector<wchar_t> fullBuf(cap, L'\0');
        DWORD fullLen = GetFullPathNameW(raw.c_str(), cap, fullBuf.data(), nullptr);
        if (fullLen == 0) break;
        if (fullLen < cap) {
            norm.assign(fullBuf.data(), fullLen);
            break;
        }
        cap = fullLen + 1;
    }
    for (wchar_t& ch : norm) {
        if (ch == L'/') ch = L'\\';
    }
    if (norm.size() >= 8 && _wcsnicmp(norm.c_str(), L"\\\\?\\UNC\\", 8) == 0) {
        norm = L"\\\\" + norm.substr(8);
    } else if (norm.size() >= 4 && norm.compare(0, 4, L"\\\\?\\") == 0) {
        norm.erase(0, 4);
    }
    while (norm.size() > 1 && norm.back() == L'\\') {
        if (norm.size() == 3 && norm[1] == L':') break;
        if (norm == L"\\\\") break;
        norm.pop_back();
    }
    if (!norm.empty()) {
        CharLowerBuffW(&norm[0], static_cast<DWORD>(norm.size()));
    }
    return norm;
}

bool FileExistsW(const std::wstring& path)
{
    if (path.empty()) return false;
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool IsLoadedKind(PluginConflictKind k)
{
    return k == PluginConflictKind::ForeignMpLoaded || k == PluginConflictKind::DuplicateRmpLoaded;
}

int ConflictKindPriority(PluginConflictKind k)
{
    switch (k) {
    case PluginConflictKind::ForeignMpLoaded:
    case PluginConflictKind::DuplicateRmpLoaded:
        return 3;
    case PluginConflictKind::ForeignMpBlocked:
    case PluginConflictKind::DuplicateRmpBlocked:
        return 2;
    case PluginConflictKind::ForeignMpOnDisk:
    case PluginConflictKind::DuplicateRmpOnDisk:
        return 1;
    default:
        return 0;
    }
}

const char* SeverityTag(PluginConflictSeverity s)
{
    return (s == PluginConflictSeverity::CriticalLoaded) ? "CRITICAL" : "WARN";
}

void AddOrUpgradeConflictLocked(PluginConflictKind kind, PluginConflictSeverity severity,
                                const std::string& fileUtf8, const std::string& fullPathUtf8,
                                const char* reason)
{
    std::wstring widePath = Utf8OrAcpToWide(fullPathUtf8.c_str());
    std::string displayPath = widePath.empty() ? fullPathUtf8 : WideToUtf8(widePath.c_str());
    std::wstring key = NormalizeWidePathKey(widePath);
    if (key.empty()) {
        key = Utf8OrAcpToWide(fileUtf8.c_str());
        if (!key.empty()) CharLowerBuffW(&key[0], static_cast<DWORD>(key.size()));
    }

    PluginConflictEntry e = {};
    e.kind = kind;
    e.severity = severity;
    PluginConflict_CopyUtf8Truncated(e.fileName, sizeof(e.fileName), fileUtf8.c_str());
    PluginConflict_CopyUtf8Truncated(e.fullPath, sizeof(e.fullPath), displayPath.c_str());
    PluginConflict_CopyUtf8Truncated(e.reason, sizeof(e.reason), reason ? reason : "");

    for (auto& rec : g_conflicts) {
        if (rec.normPathKey == key) {
            const bool higherSev = static_cast<int>(e.severity) > static_cast<int>(rec.entry.severity);
            const bool higherKindAtSameSev =
                (e.severity == rec.entry.severity &&
                 ConflictKindPriority(e.kind) > ConflictKindPriority(rec.entry.kind));
            const bool refineLoadedDuplicate =
                (e.severity == PluginConflictSeverity::CriticalLoaded &&
                 rec.entry.kind == PluginConflictKind::ForeignMpLoaded &&
                 e.kind == PluginConflictKind::DuplicateRmpLoaded);
            if (higherSev || higherKindAtSameSev || refineLoadedDuplicate) {
                rec.entry = e;
            }
            return;
        }
    }

    if (g_conflicts.size() < kMaxConflictEntries) {
        InternalConflictRecord rec = {};
        rec.entry = e;
        rec.normPathKey = std::move(key);
        g_conflicts.push_back(std::move(rec));
    }
}

void CollectFromLoaderServiceLocked(const TsmHost* host)
{
    if (!host || !host->consume) return;
    const auto* api = static_cast<const TsmConflictApi*>(
        host->consume(TSM_SERVICE_CONFLICTS, TSM_CONFLICTS_VERSION));
    if (!api || !api->count || !api->getInfo) return;

    const int n = api->count();
    for (int i = 0; i < n; ++i) {
        int kindOut = 0;
        int wasEnabled = 0;
        char fileBuf[MAX_PATH] = {};
        char pathBuf[MAX_PATH] = {};
        if (!api->getInfo(i, &kindOut, &wasEnabled, fileBuf, sizeof(fileBuf), pathBuf, sizeof(pathBuf))) {
            continue;
        }
        const int cls = PluginConflict_ClassifyFileName(fileBuf);
        PluginConflictKind kind = PluginConflictKind::ForeignMpBlocked;
        PluginConflictSeverity sev = PluginConflictSeverity::WarningBlocked;
        const char* reason = "blocked by loader (conflicting multiplayer plugin)";

        if (kindOut == TSM_CONFLICT_CRITICAL_LOADED) {
            kind = (cls == TSM_CONFLICT_DUPLICATE_RMP)
                ? PluginConflictKind::DuplicateRmpLoaded
                : PluginConflictKind::ForeignMpLoaded;
            sev = PluginConflictSeverity::CriticalLoaded;
            reason = "loaded during Init and kept pinned without Start";
        } else if (kindOut == TSM_CONFLICT_DUPLICATE_RMP || cls == TSM_CONFLICT_DUPLICATE_RMP) {
            kind = PluginConflictKind::DuplicateRmpBlocked;
            reason = "blocked by loader (duplicate RepublicMP DLL)";
        } else if (kindOut == TSM_CONFLICT_DUPLICATE_NAME) {
            kind = PluginConflictKind::DuplicateRmpBlocked;
            reason = "blocked by loader (duplicate republicmp plugin name)";
        }

        const std::string fileUtf8 = PluginConflict_ToValidUtf8(fileBuf);
        const std::string pathUtf8 = PluginConflict_ToValidUtf8(pathBuf);
        AddOrUpgradeConflictLocked(kind, sev,
                                   fileUtf8.empty() ? std::string(fileBuf) : fileUtf8,
                                   pathUtf8.empty() ? std::string(pathBuf) : pathUtf8,
                                   reason);
    }
}

size_t QueryModuleImageSize(HMODULE mod)
{
    if (!mod) return 0;
    MODULEINFO mi = {};
    if (K32GetModuleInformation(GetCurrentProcess(), mod, &mi, sizeof(mi)) && mi.SizeOfImage > 0) {
        return static_cast<size_t>(mi.SizeOfImage);
    }
    const auto* base = reinterpret_cast<const BYTE*>(mod);
    IMAGE_DOS_HEADER dos = {};
    if (!SafeMemcpyPod(&dos, base, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE) return 0;
    if (dos.e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) || dos.e_lfanew > 0x1000) return 0;
    IMAGE_NT_HEADERS64 nt = {};
    if (!SafeMemcpyPod(&nt, base + dos.e_lfanew, sizeof(nt)) || nt.Signature != IMAGE_NT_SIGNATURE) return 0;
    return static_cast<size_t>(nt.OptionalHeader.SizeOfImage);
}

void PublishForeignRanges(const std::vector<ForeignModuleRange>& ranges)
{
    g_foreignRangeCount.store(0, std::memory_order_release);
    int count = static_cast<int>(ranges.size() < kMaxForeignRanges ? ranges.size() : kMaxForeignRanges);
    for (int i = 0; i < count; ++i) {
        g_foreignRanges[i] = ranges[static_cast<size_t>(i)];
    }
    for (int i = count; i < static_cast<int>(kMaxForeignRanges); ++i) {
        g_foreignRanges[i] = {};
    }
    g_foreignRangeCount.store(count, std::memory_order_release);
}

bool IsRecordedForeignMpPathLocked(const std::string& pathUtf8)
{
    if (pathUtf8.empty()) return false;
    const std::wstring key = NormalizeWidePathKey(Utf8OrAcpToWide(pathUtf8.c_str()));
    if (key.empty()) return false;
    for (const auto& rec : g_conflicts) {
        if (rec.entry.kind == PluginConflictKind::ForeignMpLoaded && rec.normPathKey == key) {
            return true;
        }
    }
    return false;
}

std::wstring QueryModulePathW(HMODULE mod)
{
    DWORD cap = MAX_PATH;
    for (int attempt = 0; attempt < 6; ++attempt) {
        std::vector<wchar_t> buf(cap, L'\0');
        DWORD len = GetModuleFileNameW(mod, buf.data(), cap);
        if (len == 0) return L"";
        if (len < cap - 1) {
            return std::wstring(buf.data(), len);
        }
        cap *= 2;
    }
    return L"";
}

void ScanLoadedProcessModulesLocked(std::vector<ForeignModuleRange>& outRanges)
{
    HMODULE hSelf = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&PluginConflict_RunStartupScan), &hSelf) || !hSelf) {
        hSelf = GetModuleHandleW(L"RepublicMP.dll");
    }

    std::vector<HMODULE> mods(512, nullptr);
    DWORD needed = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods.data(),
                               static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed)) {
        return;
    }
    if (needed > mods.size() * sizeof(HMODULE)) {
        mods.resize(static_cast<size_t>(needed) / sizeof(HMODULE) + 16, nullptr);
        DWORD needed2 = 0;
        if (!K32EnumProcessModules(GetCurrentProcess(), mods.data(),
                                   static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed2)) {
            return;
        }
        needed = needed2;
    }
    size_t count = static_cast<size_t>(needed) / sizeof(HMODULE);
    if (count > mods.size()) count = mods.size();

    for (size_t i = 0; i < count; ++i) {
        HMODULE m = mods[i];
        if (!m) continue;

        const std::wstring pathW = QueryModulePathW(m);
        if (pathW.empty()) continue;

        const std::string pathUtf8 = WideToUtf8(pathW.c_str());
        const std::string baseUtf8 = BaseFileNamePtr(pathUtf8.c_str());
        const int cls = PluginConflict_ClassifyFileName(baseUtf8.c_str());

        if (m != hSelf &&
            (cls == 2 ||
             _stricmp(baseUtf8.c_str(), "RepublicMP.dll") == 0 ||
             GetProcAddress(m, "DiagLog_IsInSafeSeh") != nullptr)) {
            AddOrUpgradeConflictLocked(PluginConflictKind::DuplicateRmpLoaded,
                                       PluginConflictSeverity::CriticalLoaded,
                                       baseUtf8, pathUtf8,
                                       "duplicate RepublicMP DLL loaded in process");
        } else if (cls == 1 || IsRecordedForeignMpPathLocked(pathUtf8)) {
            AddOrUpgradeConflictLocked(PluginConflictKind::ForeignMpLoaded,
                                       PluginConflictSeverity::CriticalLoaded,
                                       baseUtf8, pathUtf8,
                                       "foreign multiplayer DLL loaded in process");
            const size_t imgSize = QueryModuleImageSize(m);
            const uintptr_t base = reinterpret_cast<uintptr_t>(m);
            if (imgSize > 0 && outRanges.size() < kMaxForeignRanges) {
                const uintptr_t end = (base <= UINTPTR_MAX - imgSize) ? (base + imgSize) : UINTPTR_MAX;
                outRanges.push_back({ base, end });
            }
        }
    }
}

void CheckDiskFileLocked(const std::wstring& fullPathW, PluginConflictKind kind, const char* reason)
{
    if (!FileExistsW(fullPathW)) return;
    const std::string pathUtf8 = WideToUtf8(fullPathW.c_str());
    const std::string baseUtf8 = BaseFileNamePtr(pathUtf8.c_str());
    AddOrUpgradeConflictLocked(kind, PluginConflictSeverity::WarningBlocked, baseUtf8, pathUtf8, reason);
}

void ScanPluginDirOnDiskLocked(const std::wstring& pluginDirW)
{
    if (pluginDirW.empty()) return;
    const std::wstring pattern = JoinPathW(pluginDirW, L"*.dll");
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::string fileUtf8 = WideToUtf8(fd.cFileName);
        const int cls = PluginConflict_ClassifyFileName(fileUtf8.c_str());
        if (cls == 0) continue;

        const std::wstring fullW = JoinPathW(pluginDirW, fd.cFileName);
        const std::string fullUtf8 = WideToUtf8(fullW.c_str());
        const PluginConflictKind kind = (cls == 2)
            ? PluginConflictKind::DuplicateRmpOnDisk
            : PluginConflictKind::ForeignMpOnDisk;
        const char* reason = (cls == 2)
            ? "duplicate RepublicMP DLL in plugins folder"
            : "conflicting multiplayer DLL in plugins folder";
        AddOrUpgradeConflictLocked(kind, PluginConflictSeverity::WarningBlocked, fileUtf8, fullUtf8, reason);
    } while (FindNextFileW(h, &fd));

    FindClose(h);
}

void ScanGameAndWorkshopDiskPathsLocked(const std::wstring& gameDirW, const std::wstring& workshopRootW)
{
    if (!gameDirW.empty()) {
        CheckDiskFileLocked(JoinPathW(gameDirW, L"multiplayer.dll"),
                            PluginConflictKind::ForeignMpOnDisk,
                            "foreign multiplayer.dll in game root");
        CheckDiskFileLocked(JoinPathW(gameDirW, L"RepublicMP.dll"),
                            PluginConflictKind::DuplicateRmpOnDisk,
                            "forbidden root RepublicMP.dll in game folder");
        CheckDiskFileLocked(JoinPathW(gameDirW, L"plugins\\multiplayer.dll"),
                            PluginConflictKind::ForeignMpOnDisk,
                            "foreign multiplayer.dll in game plugins folder");
        CheckDiskFileLocked(JoinPathW(gameDirW, L"TesmioLoader\\build\\plugins\\multiplayer.dll"),
                            PluginConflictKind::ForeignMpOnDisk,
                            "foreign multiplayer.dll in local TesmioLoader plugins");
    }

    if (!workshopRootW.empty()) {
        for (const wchar_t* itemId : kWorkshopItemIds) {
            const std::wstring itemRoot = JoinPathW(workshopRootW, itemId);
            // Flag ONLY forbidden root RepublicMP.dll and multiplayer.dll in plugins;
            // never flag dual clean TesmioLoader\build\plugins\RepublicMP.dll across 3823543010/3834234182.
            CheckDiskFileLocked(JoinPathW(itemRoot, L"RepublicMP.dll"),
                                PluginConflictKind::DuplicateRmpOnDisk,
                                "forbidden root RepublicMP.dll in Workshop item");
            CheckDiskFileLocked(JoinPathW(itemRoot, L"plugins\\multiplayer.dll"),
                                PluginConflictKind::ForeignMpOnDisk,
                                "foreign multiplayer.dll in Workshop item plugins");
            CheckDiskFileLocked(JoinPathW(itemRoot, L"TesmioLoader\\build\\plugins\\multiplayer.dll"),
                                PluginConflictKind::ForeignMpOnDisk,
                                "foreign multiplayer.dll in Workshop TesmioLoader plugins");
        }
    }
}

void EmitConflictScanLogsLocked(const TsmHost* host)
{
    if (g_conflicts.empty()) {
        DiagLog_Printf("INIT", "Plugin/DLL conflict check: clean (0 conflicts)");
        if (host && host->log) {
            host->log("republicmp  CONFLICT_CHECK: clean (0 conflicts)");
        }
        return;
    }

    int loaded = 0;
    int blocked = 0;
    int disk = 0;
    for (const auto& rec : g_conflicts) {
        if (IsLoadedKind(rec.entry.kind)) ++loaded;
        else if (rec.entry.kind == PluginConflictKind::ForeignMpBlocked ||
                 rec.entry.kind == PluginConflictKind::DuplicateRmpBlocked) ++blocked;
        else ++disk;
    }

    DiagLog_Printf("CONFLICT", "Detected %d conflicting DLL(s) (loaded=%d, blocked=%d, disk=%d)",
                   static_cast<int>(g_conflicts.size()), loaded, blocked, disk);

    for (const auto& rec : g_conflicts) {
        const auto& e = rec.entry;
        const char* ktag = PluginConflict_KindTag(e.kind);
        const char* stag = SeverityTag(e.severity);
        DiagLog_Printf("CONFLICT", "%s [%s] file=%s severity=%s path=%s reason=%s",
                       stag, ktag, e.fileName, stag, e.fullPath, e.reason);
        if (host && host->log) {
            host->log("republicmp  [CONFLICT] %s %s: %s (%s)", stag, ktag, e.fileName, e.fullPath);
        }
    }
}

void RunScanInternal(const TsmHost* host, bool scanProcessModules,
                     const std::wstring& pluginDirW, const std::wstring& gameDirW,
                     const std::wstring& workshopRootW)
{
    std::vector<ForeignModuleRange> ranges;
    {
        TsmScopedCsLock lock(&g_conflictLockOnce, &g_conflictLock);
        g_conflicts.clear();
        CollectFromLoaderServiceLocked(host);
        if (scanProcessModules) {
            ScanLoadedProcessModulesLocked(ranges);
        }
        ScanPluginDirOnDiskLocked(pluginDirW);
        ScanGameAndWorkshopDiskPathsLocked(gameDirW, workshopRootW);
        if (scanProcessModules) {
            PublishForeignRanges(ranges);
        }
        g_conflictCount.store(static_cast<int>(g_conflicts.size()), std::memory_order_release);
        EmitConflictScanLogsLocked(host);
    }
    PluginConflict_RefreshUserPluginRanges(host);
}

std::wstring ResolveRuntimeGameDirW()
{
    wchar_t exeW[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, exeW, MAX_PATH)) return L"";
    std::wstring dir(exeW);
    const size_t pos = dir.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"" : dir.substr(0, pos);
}

std::wstring ResolveRuntimePluginDirW(const TsmHost* host)
{
    if (host && host->pluginDir && host->pluginDir[0]) {
        return Utf8OrAcpToWide(host->pluginDir);
    }
    if (host && host->baseDir && host->baseDir[0]) {
        return JoinPathW(Utf8OrAcpToWide(host->baseDir), L"plugins");
    }
    return L"";
}

} // namespace

const char* PluginConflict_KindTag(PluginConflictKind kind)
{
    switch (kind) {
    case PluginConflictKind::ForeignMpLoaded:     return "FOREIGN_MP_LOADED";
    case PluginConflictKind::ForeignMpBlocked:    return "FOREIGN_MP_BLOCKED";
    case PluginConflictKind::ForeignMpOnDisk:     return "FOREIGN_MP_ON_DISK";
    case PluginConflictKind::DuplicateRmpLoaded:  return "DUPLICATE_RMP_LOADED";
    case PluginConflictKind::DuplicateRmpOnDisk:  return "DUPLICATE_RMP_ON_DISK";
    case PluginConflictKind::DuplicateRmpBlocked: return "DUPLICATE_RMP_BLOCKED";
    default:                                      return "CONFLICT";
    }
}

void PluginConflict_CopyUtf8Truncated(char* dst, size_t dstCap, const char* src)
{
    if (!dst || dstCap == 0) return;
    dst[0] = '\0';
    if (!src || !src[0]) return;
    const size_t srcLen = strlen(src);
    if (srcLen < dstCap) {
        memcpy(dst, src, srcLen + 1);
        return;
    }
    size_t limit = dstCap - 1;
    // Step back while limit lands inside a UTF-8 continuation byte (10xxxxxx).
    while (limit > 0 && (static_cast<unsigned char>(src[limit]) & 0xC0u) == 0x80u) {
        --limit;
    }
    memcpy(dst, src, limit);
    dst[limit] = '\0';
}

std::string PluginConflict_ToValidUtf8(const char* s)
{
    if (!s || !s[0]) return "";
    const std::wstring wide = Utf8OrAcpToWide(s);
    return wide.empty() ? std::string(s) : WideToUtf8(wide.c_str());
}

void PluginConflict_RunStartupScan(const TsmHost* host)
{
    const std::wstring gameDirW = ResolveRuntimeGameDirW();
    const std::wstring pluginDirW = ResolveRuntimePluginDirW(host);
    const std::wstring workshopRootW = gameDirW.empty()
        ? L""
        : JoinPathW(gameDirW, L"..\\..\\workshop\\content\\784150");
    RunScanInternal(host, true, pluginDirW, gameDirW, workshopRootW);
}

bool PluginConflict_HasConflicts(void)
{
    return g_conflictCount.load(std::memory_order_acquire) > 0;
}

bool PluginConflict_HasLoadedConflict(void)
{
    TsmScopedCsLock lock(&g_conflictLockOnce, &g_conflictLock);
    for (const auto& rec : g_conflicts) {
        if (rec.entry.severity == PluginConflictSeverity::CriticalLoaded) {
            return true;
        }
    }
    return false;
}

int PluginConflict_GetCount(void)
{
    return g_conflictCount.load(std::memory_order_acquire);
}

std::vector<PluginConflictEntry> PluginConflict_GetEntries(void)
{
    TsmScopedCsLock lock(&g_conflictLockOnce, &g_conflictLock);
    std::vector<PluginConflictEntry> out;
    out.reserve(g_conflicts.size());
    for (const auto& rec : g_conflicts) {
        out.push_back(rec.entry);
    }
    return out;
}

int PluginConflict_ClassifyFileName(const char* fileName)
{
    if (!fileName || !fileName[0]) return 0;
    const char* base = BaseFileNamePtr(fileName);
    const char* dot = strrchr(base, '.');
    if (!dot || _stricmp(dot, ".dll") != 0) return 0;

    const size_t stemLen = static_cast<size_t>(dot - base);
    if (stemLen == 0) return 0;

    if (stemLen < 128) {
        char stem[128] = {};
        memcpy(stem, base, stemLen);
        stem[stemLen] = '\0';
        for (const char* blockedStem : kForeignStems) {
            if (_stricmp(stem, blockedStem) == 0) {
                return TSM_CONFLICT_FOREIGN_MP;
            }
        }
    }

    if (_strnicmp(base, "RepublicMP", 10) == 0 && _stricmp(base, "RepublicMP.dll") != 0) {
        return TSM_CONFLICT_DUPLICATE_RMP;
    }

    return 0;
}

bool PluginConflict_IsBlockedPluginId(const char* pluginId)
{
    if (!pluginId || !pluginId[0]) return false;
    for (const char* blockedStem : kForeignStems) {
        if (_stricmp(pluginId, blockedStem) == 0) return true;
    }
    if (_stricmp(pluginId, "coop") == 0) return true;
    if (_strnicmp(pluginId, "RepublicMP", 10) == 0 && _stricmp(pluginId, "RepublicMP") != 0) {
        return true;
    }
    return false;
}

bool PluginConflict_IsAddressInForeignMpModule(const void* addr)
{
    if (!addr) return false;
    const uintptr_t p = reinterpret_cast<uintptr_t>(addr);
    int n = g_foreignRangeCount.load(std::memory_order_acquire);
    if (n <= 0) return false;
    if (n > static_cast<int>(kMaxForeignRanges)) n = static_cast<int>(kMaxForeignRanges);

    for (int i = 0; i < n; ++i) {
        const uintptr_t b = g_foreignRanges[i].base;
        const uintptr_t e = g_foreignRanges[i].end;
        if (b != 0 && e > b && p >= b && p < e) {
            return true;
        }
    }
    return false;
}

void PluginConflict_RefreshUserPluginRanges(const TsmHost* host)
{
    if (host) {
        const TsmPluginManagerApiV2* api = host->consume
            ? static_cast<const TsmPluginManagerApiV2*>(
                  host->consume(TSM_SERVICE_PLUGINS_V2, TSM_PLUGINS_V2_VERSION))
            : nullptr;
        g_boundPluginsV2.store(api, std::memory_order_release);
    }

    const TsmPluginManagerApiV2* pm2 = g_boundPluginsV2.load(std::memory_order_acquire);
    if (!pm2 || !pm2->count || !pm2->getExtInfo) return;

    UserPluginModuleRange staged[kMaxUserPluginRanges] = {};
    int stagedCount = 0;
    int total = pm2->count();
    if (total > static_cast<int>(kMaxUserPluginRanges)) {
        total = static_cast<int>(kMaxUserPluginRanges);
    }
    for (int i = 0; i < total && stagedCount < static_cast<int>(kMaxUserPluginRanges); ++i) {
        TsmPluginExtInfo ext = {};
        ext.structSize = static_cast<unsigned>(sizeof(ext));
        if (!pm2->getExtInfo(i, &ext)) continue;
        if (!ext.moduleBase || ext.moduleSize == 0) continue;
        const char* baseFile = BaseFileNamePtr(ext.file[0] ? ext.file : ext.id);
        if (!baseFile[0] || IsRepublicMpFileLockFree(baseFile)) continue;

        const uintptr_t modBase = reinterpret_cast<uintptr_t>(ext.moduleBase);
        const uintptr_t modEnd = (modBase <= UINTPTR_MAX - ext.moduleSize)
            ? (modBase + ext.moduleSize)
            : UINTPTR_MAX;
        if (modEnd <= modBase) continue;

        staged[stagedCount].base = modBase;
        staged[stagedCount].end = modEnd;
        CopyAsciiLockFree(staged[stagedCount].file, sizeof(staged[stagedCount].file), baseFile);
        ++stagedCount;
    }

    g_userPluginRangeCount.store(0, std::memory_order_release);
    for (int i = 0; i < stagedCount; ++i) {
        g_userPluginRanges[i] = staged[i];
    }
    for (int i = stagedCount; i < static_cast<int>(kMaxUserPluginRanges); ++i) {
        g_userPluginRanges[i] = {};
    }
    g_userPluginRangeCount.store(stagedCount, std::memory_order_release);
}

bool PluginConflict_FindUserPluginAtAddress(const void* addr, char* outFile, size_t outFileCap, uint32_t* outRva)
{
    if (outFile && outFileCap > 0) outFile[0] = '\0';
    if (outRva) *outRva = 0;
    if (!addr) return false;

    const uintptr_t p = reinterpret_cast<uintptr_t>(addr);
    int n = g_userPluginRangeCount.load(std::memory_order_acquire);
    if (n > static_cast<int>(kMaxUserPluginRanges)) n = static_cast<int>(kMaxUserPluginRanges);
    for (int i = 0; i < n; ++i) {
        const uintptr_t b = g_userPluginRanges[i].base;
        const uintptr_t e = g_userPluginRanges[i].end;
        if (b != 0 && e > b && p >= b && p < e) {
            CopyAsciiLockFree(outFile, outFileCap, g_userPluginRanges[i].file);
            if (outRva) {
                const uintptr_t off = p - b;
                *outRva = (off <= 0xFFFFFFFFULL) ? static_cast<uint32_t>(off) : 0xFFFFFFFFu;
            }
            return true;
        }
    }

    const TsmPluginManagerApiV2* pm2 = g_boundPluginsV2.load(std::memory_order_acquire);
    if (!pm2 || !pm2->count || !pm2->getExtInfo) return false;

    int total = pm2->count();
    if (total > static_cast<int>(kMaxUserPluginRanges)) total = static_cast<int>(kMaxUserPluginRanges);
    for (int i = 0; i < total; ++i) {
        TsmPluginExtInfo ext = {};
        ext.structSize = static_cast<unsigned>(sizeof(ext));
        if (!pm2->getExtInfo(i, &ext) || !ext.moduleBase || ext.moduleSize == 0) continue;
        if (IsRepublicMpFileLockFree(ext.file)) continue;
        const uintptr_t b = reinterpret_cast<uintptr_t>(ext.moduleBase);
        const uintptr_t e = (b <= UINTPTR_MAX - ext.moduleSize) ? (b + ext.moduleSize) : UINTPTR_MAX;
        if (p >= b && p < e) {
            CopyAsciiLockFree(outFile, outFileCap, ext.file);
            if (outRva) {
                const uintptr_t off = p - b;
                *outRva = (off <= 0xFFFFFFFFULL) ? static_cast<uint32_t>(off) : 0xFFFFFFFFu;
            }
            return true;
        }
    }
    return false;
}

std::string PluginConflict_FormatSummary(size_t maxEntries)
{
    const std::vector<PluginConflictEntry> entries = PluginConflict_GetEntries();
    if (entries.empty()) return "";

    std::string out;
    const size_t limit = (maxEntries > 0 && entries.size() > maxEntries) ? maxEntries : entries.size();
    for (size_t i = 0; i < limit; ++i) {
        if (!out.empty()) out.append(", ");
        out.append(entries[i].fileName);
        out.append(entries[i].severity == PluginConflictSeverity::CriticalLoaded ? " (loaded)" : " (blocked)");
    }
    if (entries.size() > limit) {
        char more[32] = {};
        _snprintf_s(more, sizeof(more), _TRUNCATE, " (+%zu)", entries.size() - limit);
        out.append(more);
    }
    return out;
}

std::string PluginConflict_FormatBannerTitle(bool russian)
{
    if (!PluginConflict_HasConflicts()) return "";
    if (PluginConflict_HasLoadedConflict()) {
        return russian
            ? "КРИТИЧЕСКИЙ КОНФЛИКТ: загружен сторонний мультиплеер!"
            : "CRITICAL CONFLICT: Foreign multiplayer DLL is loaded!";
    }
    return russian
        ? "ПРЕДУПРЕЖДЕНИЕ: обнаружен конфликтующий плагин / DLL"
        : "WARNING: Conflicting multiplayer plugin / DLL detected";
}

std::string PluginConflict_FormatBannerBody(bool russian, size_t maxPaths)
{
    const std::vector<PluginConflictEntry> entries = PluginConflict_GetEntries();
    if (entries.empty()) return "";

    const bool hasLoaded = PluginConflict_HasLoadedConflict();
    std::string out = hasLoaded
        ? (russian
            ? "В память игры загружен конфликтующий файл — это вызывает вылеты, рассинхрон и блокирует вход друзей. Закройте игру и удалите:"
            : "A conflicting DLL is currently loaded in memory — this causes crashes, desyncs, and blocks friends from joining. Close the game and delete:")
        : (russian
            ? "RepublicMP заблокировал конфликтующий файл, чтобы предотвратить вылеты и ошибки. Рекомендуется удалить его вручную:"
            : "RepublicMP blocked a conflicting DLL to prevent crashes and join errors. Deleting it manually is recommended:");

    const size_t cap = (maxPaths > 0) ? maxPaths : 3;
    const size_t shown = entries.size() < cap ? entries.size() : cap;
    for (size_t i = 0; i < shown; ++i) {
        out.append("\n  - ");
        out.append(entries[i].fullPath[0] ? entries[i].fullPath : entries[i].fileName);
    }
    if (entries.size() > shown) {
        char more[96] = {};
        _snprintf_s(more, sizeof(more), _TRUNCATE,
                    russian ? "\n  (+ ещё %zu — см. RepublicMP_Diagnostics.log)"
                            : "\n  (+ %zu more in RepublicMP_Diagnostics.log)",
                    entries.size() - shown);
        out.append(more);
    }
    return out;
}

std::string PluginConflict_FormatToast(bool russian)
{
    const std::vector<PluginConflictEntry> entries = PluginConflict_GetEntries();
    if (entries.empty()) return "";

    const bool hasLoaded = PluginConflict_HasLoadedConflict();
    char buf[256] = {};
    if (hasLoaded) {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE,
                    russian ? "Конфликт модов: загружен %s — удалите файл (путь в меню)"
                            : "Mod conflict: %s is loaded — delete file (see banner)",
                    entries[0].fileName);
    } else {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE,
                    russian ? "Заблокирован конфликт %s (рекомендуется удалить)"
                            : "Blocked conflicting %s (recommended to delete)",
                    entries[0].fileName);
    }
    return std::string(buf);
}

std::wstring PluginConflict_Utf8ToWide(const char* s)
{
    if (!s || !s[0]) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 0) return L"";
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, &out[0], n);
    if (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

void PluginConflict_ResetForTest(void)
{
    g_foreignRangeCount.store(0, std::memory_order_release);
    g_userPluginRangeCount.store(0, std::memory_order_release);
    g_boundPluginsV2.store(nullptr, std::memory_order_release);
    g_conflictCount.store(0, std::memory_order_release);
    for (auto& r : g_foreignRanges) {
        r = {};
    }
    for (auto& ur : g_userPluginRanges) {
        ur = {};
    }
    TsmScopedCsLock lock(&g_conflictLockOnce, &g_conflictLock);
    g_conflicts.clear();
}

void PluginConflict_RegisterForeignRangeForTest(uintptr_t base, size_t size)
{
    if (base == 0 || size == 0) return;
    int cur = g_foreignRangeCount.load(std::memory_order_acquire);
    if (cur < 0) cur = 0;
    if (cur >= static_cast<int>(kMaxForeignRanges)) return;
    const uintptr_t end = (base <= UINTPTR_MAX - size) ? (base + size) : UINTPTR_MAX;
    g_foreignRanges[cur].base = base;
    g_foreignRanges[cur].end = end;
    g_foreignRangeCount.store(cur + 1, std::memory_order_release);
}

void PluginConflict_RegisterUserPluginRangeForTest(uintptr_t base, size_t size, const char* fileName)
{
    if (base == 0 || size == 0 || !fileName || !fileName[0]) return;
    const char* baseFile = BaseFileNamePtr(fileName);
    if (!baseFile[0] || IsRepublicMpFileLockFree(baseFile)) return;

    int slot = g_userPluginRangeCount.load(std::memory_order_acquire);
    if (slot < 0) slot = 0;
    if (slot >= static_cast<int>(kMaxUserPluginRanges)) return;

    UserPluginModuleRange entry = {};
    entry.base = base;
    entry.end = (base <= UINTPTR_MAX - size) ? (base + size) : UINTPTR_MAX;
    CopyAsciiLockFree(entry.file, sizeof(entry.file), baseFile);
    g_userPluginRanges[slot] = entry;
    g_userPluginRangeCount.store(slot + 1, std::memory_order_release);
}

void PluginConflict_ScanDirectoriesForTest(const char* pluginDirUtf8,
                                           const char* gameDirUtf8,
                                           const char* workshopRootUtf8,
                                           const TsmHost* hostOverride)
{
    RunScanInternal(hostOverride, false,
                    PluginConflict_Utf8ToWide(pluginDirUtf8),
                    PluginConflict_Utf8ToWide(gameDirUtf8),
                    PluginConflict_Utf8ToWide(workshopRootUtf8));
}
