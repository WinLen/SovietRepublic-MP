// SPDX-License-Identifier: GPL-3.0-only
// See crash_upload.h.
#include "crash_upload.h"
#include "diag_log.h"
#include "plugin_conflict.h"
#include "version.h"
#include "../session/save_sync.h"
#include "../session/two_states.h"
#include "../transport/lan_discovery.h"
#include "../transport/steam_p2p.h"
#include "../third_party/miniz/miniz.h"
#include "../third_party/miniz/miniz_zip.h"

#include <windows.h>
#include <winhttp.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#pragma comment(lib, "winhttp.lib")

namespace {

constexpr ULONGLONG kDesyncCooldownMs = 300000ULL; // 5 minutes between live DESYNC uploads
constexpr size_t kLogCount = 5;

struct LogSpec {
    const char* fileName;
    size_t prevCrashCap;
    size_t desyncCap;
    bool allowBaseFallback;
};

constexpr LogSpec kLogSpecs[kLogCount] = {
    { "RepublicMP_LastCrash.log",        384u * 1024u, 256u * 1024u, false },
    { "RepublicMP_Diagnostics.prev.log", 512u * 1024u, 256u * 1024u, false },
    { "RepublicMP_Diagnostics.log",      256u * 1024u, 512u * 1024u, false },
    { "tesmioloader.prev.log",           256u * 1024u, 128u * 1024u, true  },
    { "tesmioloader.log",                128u * 1024u, 256u * 1024u, true  }
};

volatile LONG g_uploadInFlight = 0;
volatile LONG g_prevCrashChecked = 0;
ULONGLONG g_lastDesyncUploadMs = 0;

void AppendJsonEscaped(std::string& dst, const char* s)
{
    dst.push_back('"');
    if (s) {
        for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
            unsigned char c = *p;
            if (c == '"' || c == '\\') {
                dst.push_back('\\');
                dst.push_back(static_cast<char>(c));
            } else if (c == '\n') {
                dst.append("\\n");
            } else if (c == '\r') {
                dst.append("\\r");
            } else if (c == '\t') {
                dst.append("\\t");
            } else if (c >= 0x20u) {
                dst.push_back(static_cast<char>(c));
            }
        }
    }
    dst.push_back('"');
}

std::string BuildReportInfoJson(const CrashUploadMeta& meta)
{
    return CrashUpload_BuildReportInfoJson(meta);
}

const char* FindLastSubstring(const char* haystack, const char* needle)
{
    if (!haystack || !needle || !needle[0]) return nullptr;
    const char* last = nullptr;
    const size_t nlen = strlen(needle);
    for (const char* p = strstr(haystack, needle); p != nullptr; p = strstr(p + nlen, needle)) {
        last = p;
    }
    return last;
}

const char* FindLineEnd(const char* p)
{
    while (*p && *p != '\r' && *p != '\n') ++p;
    return p;
}

const char* FindPlusHexInRange(const char* start, const char* end)
{
    for (const char* p = start; p < end; ++p) {
        if (*p != '+') continue;
        const char* q = p + 1;
        while (q < end && (*q == ' ' || *q == '\t')) ++q;
        if (q + 1 < end && q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {
            return p;
        }
    }
    return nullptr;
}

bool CopyTrimmedBasename(const char* start, const char* end, char* outModule, size_t outCap)
{
    if (!outModule || outCap == 0) return false;
    outModule[0] = '\0';
    while (start < end && (*start == ' ' || *start == '\t')) ++start;
    while (end > start && (end[-1] == ' ' || end[-1] == '\t')) --end;
    if (start >= end) return false;

    const char* base = start;
    for (const char* p = start; p < end; ++p) {
        if (*p == '\\' || *p == '/') {
            base = p + 1;
        }
    }
    if (base >= end) return false;

    size_t len = static_cast<size_t>(end - base);
    if (len >= outCap) len = outCap - 1;
    memcpy(outModule, base, len);
    outModule[len] = '\0';
    return outModule[0] != '\0';
}

bool TryExtractAfterTagAt(const char* text, const char* tag, char* outModule, size_t outCap)
{
    const char* hit = FindLastSubstring(text, tag);
    if (!hit) return false;
    const char* lineEnd = FindLineEnd(hit);
    const char* atPos = strstr(hit, " at ");
    if (!atPos || atPos >= lineEnd) return false;
    const char* spanStart = atPos + 4;
    const char* plusPos = FindPlusHexInRange(spanStart, lineEnd);
    if (!plusPos) return false;
    return CopyTrimmedBasename(spanStart, plusPos, outModule, outCap);
}

bool TryExtractPlusOffsetFromLine(const char* lineStart, const char* lineEnd,
                                  char* outModule, size_t outCap)
{
    const char* plusPos = FindPlusHexInRange(lineStart, lineEnd);
    if (!plusPos) return false;

    const char* spanStart = lineStart;
    const char* lastBracket = nullptr;
    for (const char* p = lineStart; p < plusPos; ++p) {
        if (*p == ']') lastBracket = p;
    }
    if (lastBracket && lastBracket + 1 < plusPos) {
        spanStart = lastBracket + 1;
    }
    return CopyTrimmedBasename(spanStart, plusPos, outModule, outCap);
}

bool TryExtractNextLinePlusOffset(const char* hit, char* outModule, size_t outCap)
{
    const char* eol = FindLineEnd(hit);
    while (*eol == '\r' || *eol == '\n') ++eol;
    if (!*eol) return false;
    return TryExtractPlusOffsetFromLine(eol, FindLineEnd(eol), outModule, outCap);
}

bool TryExtractLoaderCrashNextLine(const char* text, char* outModule, size_t outCap)
{
    const char* hit = FindLastSubstring(text, "=== CRASH:");
    if (!hit) return false;
    if (TryExtractNextLinePlusOffset(hit, outModule, outCap)) return true;
    return TryExtractPlusOffsetFromLine(hit + 10, FindLineEnd(hit), outModule, outCap);
}

bool TryExtractFaultToken(const char* text, char* outModule, size_t outCap)
{
    const char* hit = FindLastSubstring(text, "FAULT ");
    if (!hit) return false;
    const char* lineEnd = FindLineEnd(hit);
    const char* plusPos = FindPlusHexInRange(hit + 6, lineEnd);
    if (plusPos) {
        return CopyTrimmedBasename(hit + 6, plusPos, outModule, outCap);
    }
    return TryExtractNextLinePlusOffset(hit, outModule, outCap);
}

bool TryReadSpecTail(const char* gameDir, const char* baseDir, const LogSpec& spec,
                     size_t maxBytes, std::vector<unsigned char>& outBuf)
{
    char path[MAX_PATH] = {};
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", gameDir, spec.fileName);
    DiagLog_ReadFileTail(path, maxBytes, outBuf);
    if (outBuf.empty() && spec.allowBaseFallback && baseDir && baseDir[0]) {
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", baseDir, spec.fileName);
        DiagLog_ReadFileTail(path, maxBytes, outBuf);
    }
    return !outBuf.empty();
}

void PopulateConflictAndFaultMeta(const char* gameDir, const char* baseDir, CrashUploadMeta& meta, unsigned int activeFlags)
{
    meta.conflictCount = PluginConflict_GetCount();
    const std::string summary = PluginConflict_FormatSummary(3);
    if (!summary.empty()) {
        PluginConflict_CopyUtf8Truncated(meta.conflictSummary, sizeof(meta.conflictSummary), summary.c_str());
    }
    if (activeFlags == 0 || !gameDir || !gameDir[0]) return;

    char rawFault[sizeof(meta.faultModule)] = {};
    if (CrashUpload_ExtractNewestFaultModuleForFlags(gameDir, baseDir, activeFlags, rawFault, sizeof(rawFault))) {
        const std::string faultUtf8 = PluginConflict_ToValidUtf8(rawFault);
        PluginConflict_CopyUtf8Truncated(meta.faultModule, sizeof(meta.faultModule), faultUtf8.c_str());
    }
}

bool TryBuildZipWithScale(const char* gameDir, const char* baseDir,
                          const CrashUploadMeta& meta, size_t scaleDivisor,
                          bool includeLastCrash,
                          std::vector<unsigned char>& outZip)
{
    outZip.clear();
    mz_zip_archive zip = {};
    if (!mz_zip_writer_init_heap(&zip, 0, 0)) {
        return false;
    }

    const std::string infoJson = BuildReportInfoJson(meta);
    bool ok = mz_zip_writer_add_mem(&zip, "report_info.json",
                                    infoJson.data(), infoJson.size(),
                                    MZ_DEFAULT_COMPRESSION) != 0;

    const bool isDesync = (_stricmp(meta.reason, "DESYNC") == 0);
    int logFilesAdded = 0;
    for (size_t i = 0; ok && i < kLogCount; ++i) {
        if (i == 0 && (isDesync || !includeLastCrash)) {
            continue;
        }
        size_t cap = isDesync ? kLogSpecs[i].desyncCap : kLogSpecs[i].prevCrashCap;
        cap /= (scaleDivisor > 0 ? scaleDivisor : 1);
        if (cap < 16u * 1024u) cap = 16u * 1024u;

        std::vector<unsigned char> buf;
        if (!TryReadSpecTail(gameDir, baseDir, kLogSpecs[i], cap, buf)) {
            continue;
        }
        ok = mz_zip_writer_add_mem(&zip, kLogSpecs[i].fileName,
                                   buf.data(), buf.size(),
                                   MZ_DEFAULT_COMPRESSION) != 0;
        if (ok) ++logFilesAdded;
    }

    void* pBuf = nullptr;
    size_t zipSize = 0;
    if (ok && logFilesAdded > 0 && mz_zip_writer_finalize_heap_archive(&zip, &pBuf, &zipSize)) {
        outZip.assign(static_cast<const unsigned char*>(pBuf),
                      static_cast<const unsigned char*>(pBuf) + zipSize);
    } else {
        ok = false;
    }
    if (pBuf) {
        mz_free(pBuf);
    }
    mz_zip_writer_end(&zip);
    return ok && logFilesAdded > 0 && !outZip.empty();
}

std::string ResolveMarkerPath(const char* gameDir)
{
    if (!gameDir || !gameDir[0]) return "";
    return std::string(gameDir) + "\\republicmp_crash_sent.dat";
}

bool IsCrashUploadDisabledByEnv()
{
    char buf[16] = {};
    DWORD n = GetEnvironmentVariableA("REPUBLICMP_DISABLE_CRASH_UPLOAD", buf, sizeof(buf));
    return n > 0 && buf[0] == '1';
}

const char* ResolveActiveUploadUrl()
{
    const char* custom = TwoStates_GetCrashUploadUrl();
    if (custom && custom[0]) return custom;
    return REPUBLICMP_CRASH_UPLOAD_URL;
}

unsigned int ReadLocalPeTimestamp()
{
    HMODULE hExe = GetModuleHandleA(nullptr);
    if (!hExe) return 0;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(hExe);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        reinterpret_cast<const BYTE*>(hExe) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    return nt->FileHeader.TimeDateStamp;
}

void FillPlayerTag(char* outTag, size_t outCap)
{
    std::string stmName = SteamP2P_GetLocalPersonaNameCopy();
    uint64_t stmId = SteamP2P_GetLocalSteamId();
    if (!stmName.empty() && stmId != 0) {
        _snprintf_s(outTag, outCap, _TRUNCATE, "%s (%llu)", stmName.c_str(), static_cast<unsigned long long>(stmId));
        return;
    }
    std::string localName = LanDiscovery_GetLocalDisplayName();
    if (!localName.empty()) {
        _snprintf_s(outTag, outCap, _TRUNCATE, "%s (LAN)", localName.c_str());
        return;
    }
    strncpy_s(outTag, outCap, "Player", _TRUNCATE);
}

void BuildExtraHeaders(const char* ingestKey, const CrashUploadMeta& meta, std::wstring& outHdrs)
{
    std::string raw;
    raw.reserve(256);
    raw.append("Content-Type: application/zip\r\n");
    if (ingestKey && ingestKey[0]) {
        raw.append("X-RepublicMP-Key: ").append(ingestKey).append("\r\n");
    }
    raw.append("X-RepublicMP-Reason: ").append(meta.reason[0] ? meta.reason : "OTHER").append("\r\n");
    raw.append("X-RepublicMP-Version: ").append(meta.version[0] ? meta.version : REPUBLICMP_VERSION).append("\r\n");
    raw.append("X-RepublicMP-Role: ").append(meta.role[0] ? meta.role : "UNKNOWN").append("\r\n");
    outHdrs = PluginConflict_Utf8ToWide(raw.c_str());
}

std::string FormatFaultModuleForLog(const CrashUploadMeta& meta)
{
    if (!meta.faultModule[0]) return "none";
    const std::string utf8 = PluginConflict_ToValidUtf8(meta.faultModule);
    return utf8.empty() ? std::string("none") : utf8;
}

struct UploadWorkerJob {
    std::string gameDir;
    std::string baseDir;
    std::string uploadUrl;
    CrashUploadMeta meta;
    uint64_t prevFingerprint;
    uint64_t lastCrashOnlyFingerprint;
    unsigned int freshFlags;
    bool hasPrevFingerprint;
};

DWORD WINAPI CrashUploadWorkerProc(LPVOID param)
{
    std::unique_ptr<UploadWorkerJob> job(static_cast<UploadWorkerJob*>(param));
    if (job && !job->hasPrevFingerprint) {
        Sleep(250);
    } else if (job) {
        Sleep(2000);
    }

    if (job && !job->gameDir.empty() && !job->uploadUrl.empty()) {
        std::vector<unsigned char> zipData;
        if (CrashUpload_BuildReportZip(job->gameDir.c_str(), job->baseDir.c_str(),
                                       job->meta, zipData, job->freshFlags)) {
            unsigned long status = 0;
            bool ok = CrashUpload_PostZipToUrl(job->uploadUrl.c_str(), REPUBLICMP_CRASH_INGEST_KEY,
                                               job->meta, zipData.data(), zipData.size(), &status);
            if (ok && job->hasPrevFingerprint) {
                if (job->prevFingerprint != 0) {
                    CrashUpload_MarkFingerprintUploaded(job->gameDir.c_str(), job->prevFingerprint);
                }
                if (job->lastCrashOnlyFingerprint != 0 &&
                    job->lastCrashOnlyFingerprint != job->prevFingerprint) {
                    CrashUpload_MarkFingerprintUploaded(job->gameDir.c_str(), job->lastCrashOnlyFingerprint);
                }
            }
            const std::string faultMod = FormatFaultModuleForLog(job->meta);
            DiagLog_Printf("CRASH_UP",
                           "Upload %s (reason=%s, role=%s, zip=%u B, http=%lu, fault_module=%s, conflict_count=%d)",
                           ok ? "succeeded" : "skipped/failed",
                           job->meta.reason, job->meta.role,
                           static_cast<unsigned int>(zipData.size()), status,
                           faultMod.c_str(), job->meta.conflictCount);
        }
    }

    InterlockedExchange(&g_uploadInFlight, 0);
    return 0;
}

bool SpawnWorkerJob(std::unique_ptr<UploadWorkerJob> job)
{
    if (InterlockedCompareExchange(&g_uploadInFlight, 1, 0) != 0) {
        return false;
    }
    HANDLE hThread = CreateThread(nullptr, 0, CrashUploadWorkerProc, job.get(), 0, nullptr);
    if (!hThread) {
        InterlockedExchange(&g_uploadInFlight, 0);
        return false;
    }
    job.release();
    CloseHandle(hThread);
    return true;
}

} // namespace

bool CrashUpload_ExtractFaultModuleFromText(const char* text, char* outModule, size_t outCap)
{
    if (!outModule || outCap == 0) return false;
    outModule[0] = '\0';
    if (!text || !text[0]) return false;

    if (TryExtractAfterTagAt(text, "[UEF] EXCEPTION", outModule, outCap)) return true;
    if (TryExtractAfterTagAt(text, "[VEH] EXCEPTION", outModule, outCap)) return true;
    if (TryExtractLoaderCrashNextLine(text, outModule, outCap)) return true;
    if (TryExtractFaultToken(text, outModule, outCap)) return true;
    return false;
}

std::string CrashUpload_BuildReportInfoJson(const CrashUploadMeta& meta)
{
    char numBuf[128] = {};
    std::string js;
    js.reserve(640);
    js.append("{\n  \"reason\": ");
    AppendJsonEscaped(js, meta.reason[0] ? meta.reason : "OTHER");
    js.append(",\n  \"role\": ");
    AppendJsonEscaped(js, meta.role[0] ? meta.role : "UNKNOWN");
    js.append(",\n  \"version\": ");
    AppendJsonEscaped(js, meta.version[0] ? meta.version : REPUBLICMP_VERSION);
    _snprintf_s(numBuf, sizeof(numBuf), _TRUNCATE, "%llu", meta.tick);
    js.append(",\n  \"tick\": ").append(numBuf);
    _snprintf_s(numBuf, sizeof(numBuf), _TRUNCATE, "\"%08X\"", meta.dllCrc);
    js.append(",\n  \"dll_crc\": ").append(numBuf);
    _snprintf_s(numBuf, sizeof(numBuf), _TRUNCATE, "\"0x%08X\"", meta.peStamp);
    js.append(",\n  \"pe_stamp\": ").append(numBuf);
    _snprintf_s(numBuf, sizeof(numBuf), _TRUNCATE, "\"0x%04X\"", meta.dlcHost);
    js.append(",\n  \"dlc_host\": ").append(numBuf);
    _snprintf_s(numBuf, sizeof(numBuf), _TRUNCATE, "\"0x%04X\"", meta.dlcClient);
    js.append(",\n  \"dlc_client\": ").append(numBuf);
    _snprintf_s(numBuf, sizeof(numBuf), _TRUNCATE, "\"0x%04X\"", meta.dlcCommon);
    js.append(",\n  \"dlc_common\": ").append(numBuf);
    _snprintf_s(numBuf, sizeof(numBuf), _TRUNCATE, "%d", meta.twoStatesMode);
    js.append(",\n  \"two_states_mode\": ").append(numBuf);
    js.append(",\n  \"player_tag\": ");
    AppendJsonEscaped(js, meta.playerTag);
    js.append(",\n  \"desync_msg\": ");
    AppendJsonEscaped(js, meta.desyncMsg);
    const std::string faultUtf8 = PluginConflict_ToValidUtf8(meta.faultModule);
    char faultSafe[sizeof(meta.faultModule)] = {};
    PluginConflict_CopyUtf8Truncated(faultSafe, sizeof(faultSafe), faultUtf8.c_str());
    js.append(",\n  \"fault_module\": ");
    AppendJsonEscaped(js, faultSafe);
    _snprintf_s(numBuf, sizeof(numBuf), _TRUNCATE, "%d", meta.conflictCount);
    js.append(",\n  \"conflict_count\": ").append(numBuf);
    const std::string summaryUtf8 = PluginConflict_ToValidUtf8(meta.conflictSummary);
    char summarySafe[sizeof(meta.conflictSummary)] = {};
    PluginConflict_CopyUtf8Truncated(summarySafe, sizeof(summarySafe), summaryUtf8.c_str());
    js.append(",\n  \"conflicts\": ");
    AppendJsonEscaped(js, summarySafe);
    js.append("\n}\n");
    return js;
}

bool CrashUpload_BuildReportZip(const char* gameDir, const char* baseDir,
                                const CrashUploadMeta& meta, std::vector<unsigned char>& outZip,
                                unsigned int freshFlags)
{
    outZip.clear();
    if (!gameDir || !gameDir[0]) return false;

    const bool isDesync = (_stricmp(meta.reason, "DESYNC") == 0);
    unsigned int effectiveFlags = 0u;
    if (!isDesync) {
        effectiveFlags = (freshFlags == CRASH_UPLOAD_AUTO_PREV_FLAGS)
            ? CrashUpload_FilterFreshPrevCrashFlags(
                  gameDir, baseDir, DiagLog_DetectPrevCrashFlagsForDir(gameDir, baseDir))
            : freshFlags;
    }
    const bool includeLastCrash = !isDesync && ((effectiveFlags & DIAG_PREV_CRASH_LAST_FILE) != 0u);

    for (size_t scale = 1; scale <= 8; scale *= 2) {
        std::vector<unsigned char> candidate;
        if (!TryBuildZipWithScale(gameDir, baseDir, meta, scale, includeLastCrash, candidate)) {
            return false;
        }
        if (candidate.size() <= CRASH_UPLOAD_MAX_ZIP_BYTES) {
            outZip.swap(candidate);
            const std::string faultMod = FormatFaultModuleForLog(meta);
            DiagLog_Printf("CRASH_UP",
                           "Built report zip (reason=%s, role=%s, zip=%u B, scale=%zu, fault_module=%s, conflict_count=%d)",
                           meta.reason[0] ? meta.reason : "OTHER",
                           meta.role[0] ? meta.role : "UNKNOWN",
                           static_cast<unsigned int>(outZip.size()),
                           scale,
                           faultMod.c_str(),
                           meta.conflictCount);
            return true;
        }
    }
    return false;
}

uint64_t CrashUpload_ComputeFingerprintForFlags(const char* gameDir, const char* baseDir, unsigned int flags)
{
    return DiagLog_ComputePrevCrashFingerprintForFlags(gameDir, baseDir, flags);
}

uint64_t CrashUpload_ComputePrevCrashFingerprint(const char* gameDir, const char* baseDir)
{
    const unsigned int flags = DiagLog_DetectPrevCrashFlagsForDir(gameDir, baseDir) & DIAG_PREV_CRASH_ONLY_MASK;
    if (flags == 0) return 0;
    return CrashUpload_ComputeFingerprintForFlags(gameDir, baseDir, flags);
}

bool CrashUpload_HasUploadedFingerprint(const char* gameDir, uint64_t fp)
{
    if (!gameDir || !gameDir[0] || fp == 0) return false;
    const std::string marker = ResolveMarkerPath(gameDir);
    return DiagLog_MarkerHasFingerprint(marker.c_str(), fp);
}

void CrashUpload_MarkFingerprintUploaded(const char* gameDir, uint64_t fp)
{
    if (!gameDir || !gameDir[0] || fp == 0) return;
    const std::string marker = ResolveMarkerPath(gameDir);
    DiagLog_MarkerRecordFingerprint(marker.c_str(), fp);
}

unsigned int CrashUpload_FilterFreshPrevCrashFlags(const char* gameDir, const char* baseDir, unsigned int flags)
{
    flags &= DIAG_PREV_CRASH_ONLY_MASK;
    if ((flags & DIAG_PREV_CRASH_LAST_FILE) != 0 && gameDir && gameDir[0]) {
        const uint64_t lastOnly = CrashUpload_ComputeFingerprintForFlags(gameDir, baseDir, DIAG_PREV_CRASH_LAST_FILE);
        if (lastOnly != 0 && CrashUpload_HasUploadedFingerprint(gameDir, lastOnly)) {
            flags &= ~DIAG_PREV_CRASH_LAST_FILE;
        }
    }
    return flags;
}

unsigned int CrashUpload_ResolvePendingPrevCrashFlags(const char* gameDir, const char* baseDir,
                                                      uint64_t* outFingerprint)
{
    if (outFingerprint) *outFingerprint = 0;
    if (!gameDir || !gameDir[0]) return 0;

    const unsigned int rawFlags = DiagLog_DetectPrevCrashFlagsForDir(gameDir, baseDir);
    const unsigned int freshFlags = CrashUpload_FilterFreshPrevCrashFlags(gameDir, baseDir, rawFlags);
    if (freshFlags == 0) return 0;

    const uint64_t fp = CrashUpload_ComputeFingerprintForFlags(gameDir, baseDir, freshFlags);
    if (fp != 0 && CrashUpload_HasUploadedFingerprint(gameDir, fp)) {
        return 0;
    }
    if (outFingerprint) *outFingerprint = fp;
    return freshFlags;
}

bool CrashUpload_ExtractNewestFaultModuleForFlags(const char* gameDir, const char* baseDir, unsigned int activeFlags,
                                                  char* outModule, size_t outCap)
{
    if (!outModule || outCap == 0) return false;
    outModule[0] = '\0';
    if (!gameDir || !gameDir[0] || activeFlags == 0) return false;

    struct FaultCandidate {
        uint64_t writeTime;
        int priority;
        std::string path;
    };
    struct CandidateSpec {
        unsigned int flagBit;
        int priority;
    };
    static const CandidateSpec kCandidateSpecs[3] = {
        { DIAG_PREV_CRASH_LAST_FILE,   0 },
        { DIAG_PREV_CRASH_DIAG_PREV,   1 },
        { DIAG_PREV_CRASH_LOADER_PREV, 2 }
    };

    std::vector<FaultCandidate> candidates;
    candidates.reserve(3);
    for (const CandidateSpec& cs : kCandidateSpecs) {
        if ((activeFlags & cs.flagBit) == 0) continue;
        char fullPath[MAX_PATH] = {};
        uint64_t writeTime = 0;
        if (DiagLog_TryStatPrevCrashFile(gameDir, baseDir, cs.flagBit, fullPath, sizeof(fullPath), &writeTime)) {
            candidates.push_back({ writeTime, cs.priority, fullPath });
        }
    }
    if (candidates.empty()) return false;

    std::sort(candidates.begin(), candidates.end(), [](const FaultCandidate& a, const FaultCandidate& b) {
        if (a.writeTime != b.writeTime) return a.writeTime > b.writeTime;
        return a.priority < b.priority;
    });

    for (const FaultCandidate& cand : candidates) {
        std::vector<unsigned char> buf;
        DiagLog_ReadFileTail(cand.path.c_str(), 64u * 1024u, buf);
        if (buf.empty()) continue;
        buf.push_back('\0');
        if (CrashUpload_ExtractFaultModuleFromText(reinterpret_cast<const char*>(buf.data()), outModule, outCap)) {
            return true;
        }
    }
    return false;
}

bool CrashUpload_PostZipToUrl(const char* urlUtf8, const char* ingestKey,
                              const CrashUploadMeta& meta, const unsigned char* zipData,
                              size_t zipSize, unsigned long* outHttpStatus)
{
    if (outHttpStatus) *outHttpStatus = 0;
    if (!urlUtf8 || !urlUtf8[0] || !zipData || zipSize == 0 || zipSize > CRASH_UPLOAD_MAX_ZIP_BYTES) {
        return false;
    }

    std::wstring wUrl = PluginConflict_Utf8ToWide(urlUtf8);
    if (wUrl.empty()) return false;

    URL_COMPONENTS uc = {};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    wchar_t path[512] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 512;
    if (!WinHttpCrackUrl(wUrl.c_str(), 0, 0, &uc) || host[0] == L'\0') {
        return false;
    }
    if (path[0] == L'\0') {
        wcscpy_s(path, L"/");
    }

    HINTERNET hSession = WinHttpOpen(L"RepublicMP-CrashReport/1.0",
                                     WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;
    WinHttpSetTimeouts(hSession, 3000, 4000, 8000, 8000);

    HINTERNET hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", path, nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    std::wstring hdrs;
    BuildExtraHeaders(ingestKey, meta, hdrs);

    bool ok = false;
    void* mutablePayload = const_cast<unsigned char*>(zipData);
    const DWORD bodyBytes = static_cast<DWORD>(zipSize);
    if (WinHttpSendRequest(hRequest, hdrs.c_str(), static_cast<DWORD>(hdrs.size()),
                           mutablePayload, bodyBytes, bodyBytes, 0) &&
        WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize,
                                WINHTTP_NO_HEADER_INDEX)) {
            if (outHttpStatus) *outHttpStatus = statusCode;
            ok = (statusCode >= 200 && statusCode < 300);
        }
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

void CrashUpload_InitAndCheckPrevCrashAsync(void)
{
    if (InterlockedCompareExchange(&g_prevCrashChecked, 1, 0) != 0) return;
    if (!TwoStates_GetUploadCrashReports() || IsCrashUploadDisabledByEnv()) return;

    const char* gameDir = DiagLog_GetGameDir();
    const char* baseDir = DiagLog_GetLoaderBaseDir();
    if (!gameDir || !gameDir[0]) return;

    uint64_t fp = 0;
    const unsigned int freshFlags = CrashUpload_ResolvePendingPrevCrashFlags(gameDir, baseDir, &fp);
    if (freshFlags == 0) return;

    auto job = std::make_unique<UploadWorkerJob>();
    job->gameDir = gameDir;
    job->baseDir = baseDir ? baseDir : "";
    job->uploadUrl = ResolveActiveUploadUrl();
    job->prevFingerprint = fp;
    job->lastCrashOnlyFingerprint = ((freshFlags & DIAG_PREV_CRASH_LAST_FILE) != 0)
        ? CrashUpload_ComputeFingerprintForFlags(gameDir, baseDir, DIAG_PREV_CRASH_LAST_FILE)
        : 0;
    job->freshFlags = freshFlags;
    job->hasPrevFingerprint = true;

    strncpy_s(job->meta.reason, "PREV_CRASH", _TRUNCATE);
    strncpy_s(job->meta.role, SaveSync_IsHostRole() ? "HOST" : "MENU", _TRUNCATE);
    strncpy_s(job->meta.version, REPUBLICMP_VERSION, _TRUNCATE);
    job->meta.tick = 0;
    job->meta.dllCrc = SaveSync_GetLocalDllCrc();
    job->meta.peStamp = ReadLocalPeTimestamp();
    SaveSync_GetDlcMasks(&job->meta.dlcHost, &job->meta.dlcClient, &job->meta.dlcCommon);
    job->meta.twoStatesMode = static_cast<int>(TwoStates_GetMode());
    FillPlayerTag(job->meta.playerTag, sizeof(job->meta.playerTag));
    PopulateConflictAndFaultMeta(gameDir, baseDir, job->meta, freshFlags);

    SpawnWorkerJob(std::move(job));
}

void CrashUpload_NotifyDesyncAsync(const char* desyncMsg, unsigned long long tick)
{
    if (!TwoStates_GetUploadCrashReports() || IsCrashUploadDisabledByEnv()) return;

    const char* gameDir = DiagLog_GetGameDir();
    if (!gameDir || !gameDir[0]) return;

    const ULONGLONG now = GetTickCount64();
    if (g_lastDesyncUploadMs != 0 && (now - g_lastDesyncUploadMs) < kDesyncCooldownMs) {
        return;
    }
    g_lastDesyncUploadMs = now;

    auto job = std::make_unique<UploadWorkerJob>();
    job->gameDir = gameDir;
    const char* baseDir = DiagLog_GetLoaderBaseDir();
    job->baseDir = baseDir ? baseDir : "";
    job->uploadUrl = ResolveActiveUploadUrl();
    job->prevFingerprint = 0;
    job->freshFlags = 0u;
    job->hasPrevFingerprint = false;

    strncpy_s(job->meta.reason, "DESYNC", _TRUNCATE);
    strncpy_s(job->meta.role, SaveSync_IsHostRole() ? "HOST" : "CLIENT", _TRUNCATE);
    strncpy_s(job->meta.version, REPUBLICMP_VERSION, _TRUNCATE);
    if (desyncMsg && desyncMsg[0]) {
        strncpy_s(job->meta.desyncMsg, desyncMsg, _TRUNCATE);
    }
    job->meta.tick = tick;
    job->meta.dllCrc = SaveSync_GetLocalDllCrc();
    job->meta.peStamp = ReadLocalPeTimestamp();
    SaveSync_GetDlcMasks(&job->meta.dlcHost, &job->meta.dlcClient, &job->meta.dlcCommon);
    job->meta.twoStatesMode = static_cast<int>(TwoStates_GetMode());
    FillPlayerTag(job->meta.playerTag, sizeof(job->meta.playerTag));
    PopulateConflictAndFaultMeta(gameDir, baseDir, job->meta, 0);

    SpawnWorkerJob(std::move(job));
}
