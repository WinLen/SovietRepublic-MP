// SPDX-License-Identifier: GPL-3.0-only
// Startup & runtime detection of conflicting multiplayer / duplicate RepublicMP DLLs.
// Pure POD header: intentionally avoids <windows.h>.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

struct TsmHost;

enum class PluginConflictSeverity : int {
    WarningBlocked = 1,
    CriticalLoaded = 2
};

enum class PluginConflictKind : int {
    ForeignMpLoaded     = 1,
    ForeignMpBlocked    = 2,
    ForeignMpOnDisk     = 3,
    DuplicateRmpLoaded  = 4,
    DuplicateRmpOnDisk  = 5,
    DuplicateRmpBlocked = 6
};

struct PluginConflictEntry {
    PluginConflictKind     kind;
    PluginConflictSeverity severity;
    char                   fileName[64];
    char                   fullPath[260];
    char                   reason[128];
};

// Scans loader conflict service, loaded process modules, and known disk paths.
void PluginConflict_RunStartupScan(const TsmHost* host);

bool PluginConflict_HasConflicts(void);
bool PluginConflict_HasLoadedConflict(void);
int  PluginConflict_GetCount(void);
std::vector<PluginConflictEntry> PluginConflict_GetEntries(void);

// Returns 0 = clean, 1 = foreign multiplayer DLL, 2 = duplicate RepublicMP DLL.
int  PluginConflict_ClassifyFileName(const char* fileName);

// True if a plugin identifier in ModSync (without .dll) belongs to a blocked conflict.
bool PluginConflict_IsBlockedPluginId(const char* pluginId);

// Lock-free, allocation-free, CRT-free check safe inside VectoredExceptionHandler.
bool PluginConflict_IsAddressInForeignMpModule(const void* addr);

// Refreshes the lock-free user plugin [moduleBase, moduleBase + moduleSize) table from TSM_SERVICE_PLUGINS_V2.
void PluginConflict_RefreshUserPluginRanges(const TsmHost* host = nullptr);

// Lock-free, allocation-free, CRT-free lookup of loaded non-RepublicMP user plugin by code/data address (VEH-safe).
bool PluginConflict_FindUserPluginAtAddress(const void* addr, char* outFile, size_t outFileCap, uint32_t* outRva);

// UI & metadata formatting helpers.
const char* PluginConflict_KindTag(PluginConflictKind kind);
void        PluginConflict_CopyUtf8Truncated(char* dst, size_t dstCap, const char* src);
std::string PluginConflict_ToValidUtf8(const char* s);
std::string PluginConflict_FormatSummary(size_t maxEntries = 3);
std::string PluginConflict_FormatBannerTitle(bool russian);
std::string PluginConflict_FormatBannerBody(bool russian, size_t maxPaths = 3);
std::string PluginConflict_FormatToast(bool russian);
std::wstring PluginConflict_Utf8ToWide(const char* s);

// Unit test seams.
void PluginConflict_ResetForTest(void);
void PluginConflict_RegisterForeignRangeForTest(uintptr_t base, size_t size);
void PluginConflict_RegisterUserPluginRangeForTest(uintptr_t base, size_t size, const char* fileName);
void PluginConflict_ScanDirectoriesForTest(const char* pluginDirUtf8,
                                           const char* gameDirUtf8,
                                           const char* workshopRootUtf8,
                                           const TsmHost* hostOverride);
