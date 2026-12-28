// SPDX-License-Identifier: GPL-3.0-only
// See crash_upload.h.
#include "crash_upload.h"
#include "diag_log.h"
#include "plugin_conflict.h"
#include "version.h"
#include "../lockstep/lockstep_net.h"
#include "../session/save_sync.h"
#include "../session/two_states.h"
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
constexpr uint64_t kFileTime100nsPerSec = 10000000ULL;
constexpr size_t kLogCount = 5;

struct LogSpec {
    const char* fileName;
    size_t prevCrashCap;
    size_t desyncCap;
    bool allowBaseFallback;
    bool isPrevSessionLog;
};

constexpr LogSpec kLogSpecs[kLogCount] = {
    { "RepublicMP_LastCrash.log",        384u * 1024u,          0u, false, false },
    { "RepublicMP_Diagnostics.prev.log", 512u * 1024u,          0u, false, true  },
    { "RepublicMP_Diagnostics.log",      256u * 1024u, 512u * 1024u, false, false },
    { "tesmioloader.prev.log",           256u * 1024u,          0u, true,  true  },
    { "tesmioloader.log",                128u * 1024u, 256u * 1024u, true,  false }
};

volatile LONG g_uploadInFlight = 0;
volatile LONG g_prevCrashChecked = 0;
ULONGLONG g_lastDesyncUploadMs = 0;

uint64_t FileTimeToU64(const FILETIME& ft)
{
    ULARGE_INTEGER uli = {};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    return static_cast<uint64_t>(uli.QuadPart);
}

uint64_t CurrentSystemFileTime100ns()
{
    FILETIME ft = {};
    GetSystemTimeAsFileTime(&ft);
    return FileTimeToU64(ft);
}

uint64_t AbsDiffU64(uint64_t a, uint64_t b)
{
    return (a >= b) ? (a - b) : (b - a);
}

void AppendJsonEscaped(std::string& dst, const char* s)
{
    dst.push_back('"');
    if (s) {
        for (const auto* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
            const unsigned char c = *p;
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

const char* FindSubstringInRange(const char* start, const char* end, const char* needle)
{
    if (!start || !end || start >= end || !needle || !needle[0]) return nullptr;
    const size_t nlen = strlen(needle);
    for (const char* p = start; p + nlen <= end; ++p) {
        if (memcmp(p, needle, nlen) == 0) return p;
    }
    return nullptr;
}

const char* FindLineEnd(const char* p)
{
    while (*p && *p != '\r' && *p != '\n') ++p;
    return p;
}

const char* SkipHorizontalWs(const char* p, const char* end)
{
    while (p < end && (*p == ' ' || *p == '\t')) ++p;
    return p;
}

bool IsHexDigitChar(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

unsigned int HexDigitValue(char c)
{
    if (c >= '0' && c <= '9') return static_cast<unsigned int>(c - '0');
    if (c >= 'A' && c <= 'F') return static_cast<unsigned int>(c - 'A' + 10);
    return static_cast<unsigned int>(c - 'a' + 10);
}

bool IsIdentOrPlusChar(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') || c == '_' || c == '+';
}

const char* FindPlusHexInRange(const char* start, const char* end)
{
    for (const char* p = start; p < end; ++p) {
        if (*p != '+') continue;
        const char* q = SkipHorizontalWs(p + 1, end);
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
    start = SkipHorizontalWs(start, end);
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
    const char* atPos = FindSubstringInRange(hit, lineEnd, " at ");
    if (!atPos) return false;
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

bool TryParseRawHexAddressInRange(const char* start, const char* end, uint64_t* outAddr)
{
    if (outAddr) *outAddr = 0;
    const char* p = SkipHorizontalWs(start, end);
    if (p + 7 <= end && _strnicmp(p, "unknown", 7) == 0) {
        p = SkipHorizontalWs(p + 7, end);
        if (p < end && (*p == '@' || *p == '(')) {
            p = SkipHorizontalWs(p + 1, end);
        }
    }
    bool hasOxPrefix = false;
    if (p + 2 <= end && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        hasOxPrefix = true;
        p += 2;
    }
    uint64_t val = 0;
    size_t digits = 0;
    while (p < end && IsHexDigitChar(*p) && digits < 16) {
        val = (val << 4) | static_cast<uint64_t>(HexDigitValue(*p));
        ++p;
        ++digits;
    }
    if (digits == 0 || (!hasOxPrefix && digits < 8)) {
        return false;
    }
    if (p < end && IsIdentOrPlusChar(*p)) {
        return false;
    }
    if (outAddr) *outAddr = val;
    return true;
}

bool FormatUnknownRipModule(uint64_t rip, char* outModule, size_t outCap)
{
    if (!outModule || outCap == 0) return false;
    _snprintf_s(outModule, outCap, _TRUNCATE, "unknown@0x%llX", static_cast<unsigned long long>(rip));
    return outModule[0] != '\0';
}

bool TryExtractRawRipAfterTagAt(const char* text, const char* tag, char* outModule, size_t outCap)
{
    const char* hit = FindLastSubstring(text, tag);
    if (!hit) return false;
    const char* lineEnd = FindLineEnd(hit);
    const char* atPos = FindSubstringInRange(hit, lineEnd, " at ");
    if (!atPos || FindPlusHexInRange(atPos + 4, lineEnd) != nullptr) {
        return false;
    }
    uint64_t rip = 0;
    if (!TryParseRawHexAddressInRange(atPos + 4, lineEnd, &rip)) {
        return false;
    }
    return FormatUnknownRipModule(rip, outModule, outCap);
}

bool TryExtractFaultInsideModuleNextLine(const char* text, char* outModule, size_t outCap)
{
    const char* hit = FindLastSubstring(text, "FAULT ");
    if (!hit) return false;
    const char* eol = FindLineEnd(hit);
    while (*eol == '\r' || *eol == '\n') ++eol;
    if (!*eol) return false;
    const char* nextEnd = FindLineEnd(eol);
    const char* insidePos = FindSubstringInRange(eol, nextEnd, "inside ");
    if (!insidePos) return false;
    const char* modStart = SkipHorizontalWs(insidePos + 7, nextEnd);
    const char* modEnd = modStart;
    while (modEnd < nextEnd && *modEnd != ' ' && *modEnd != '\t' && *modEnd != '(') {
        ++modEnd;
    }
    return CopyTrimmedBasename(modStart, modEnd, outModule, outCap);
}

bool TryExtractTerminateRawRip(const char* text, char* outModule, size_t outCap)
{
    const char* hit = FindLastSubstring(text, "[TERMINATE]");
    if (!hit) return false;
    const char* bt = strstr(hit, "Backtrace[00] -> ");
    if (!bt) return false;
    const char* spanStart = bt + 17;
    const char* lineEnd = FindLineEnd(spanStart);
    if (TryExtractPlusOffsetFromLine(spanStart, lineEnd, outModule, outCap)) {
        return true;
    }
    uint64_t rip = 0;
    if (!TryParseRawHexAddressInRange(spanStart, lineEnd, &rip)) {
        return false;
    }
    return FormatUnknownRipModule(rip, outModule, outCap);
}

bool TryExtractCrashHeaderFaultMod(const char* text, bool* outSawUnknown, uint64_t* outUnknownRva,
                                   char* outModule, size_t outCap)
{
    if (outSawUnknown) *outSawUnknown = false;
    if (outUnknownRva) *outUnknownRva = 0;
    const char* hit = FindLastSubstring(text, "fault_mod=");
    if (!hit) return false;
    const char* lineEnd = FindLineEnd(hit);
    const char* modStart = hit + 10;
    const char* modEnd = modStart;
    while (modEnd < lineEnd && *modEnd != ' ' && *modEnd != '\t') {
        ++modEnd;
    }
    char modBuf[64] = {};
    if (!CopyTrimmedBasename(modStart, modEnd, modBuf, sizeof(modBuf))) {
        return false;
    }
    if (_stricmp(modBuf, "unknown") != 0) {
        strncpy_s(outModule, outCap, modBuf, _TRUNCATE);
        return outModule[0] != '\0';
    }
    if (outSawUnknown) *outSawUnknown = true;
    const char* rvaPos = FindSubstringInRange(modEnd, lineEnd, "fault_rva=");
    if (rvaPos && outUnknownRva) {
        (void)TryParseRawHexAddressInRange(rvaPos + 10, lineEnd, outUnknownRva);
    }
    return false;
}

bool IsVersionChar(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '-';
}

bool TryCopyVersionToken(const char* start, const char* end, char* outVer, size_t outCap)
{
    if (!outVer || outCap == 0) return false;
    outVer[0] = '\0';
    const char* p = SkipHorizontalWs(start, end);
    if (p + 1 < end && (*p == 'v' || *p == 'V') && p[1] >= '0' && p[1] <= '9') {
        ++p;
    }
    if (p >= end || *p < '0' || *p > '9') return false;
    const char* q = p;
    bool hasDot = false;
    while (q < end && IsVersionChar(*q)) {
        if (*q == '.') hasDot = true;
        ++q;
    }
    const size_t len = static_cast<size_t>(q - p);
    if (!hasDot || len < 3 || len >= outCap) return false;
    memcpy(outVer, p, len);
    outVer[len] = '\0';
    return true;
}

bool TryParseHexU32InRange(const char* start, const char* end, unsigned int* outVal)
{
    const char* p = SkipHorizontalWs(start, end);
    if (p + 2 <= end && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
    }
    unsigned int val = 0;
    size_t digits = 0;
    while (p < end && IsHexDigitChar(*p) && digits < 8) {
        val = (val << 4) | HexDigitValue(*p);
        ++p;
        ++digits;
    }
    if (digits == 0) return false;
    if (p < end && IsHexDigitChar(*p)) return false;
    if (outVal) *outVal = val;
    return true;
}

void TryExtractCrashHeaderVersionAndCrc(const char* text, char* ioVer, size_t verCap,
                                        bool& ioHasVer, unsigned int& ioCrc, bool& ioHasCrc)
{
    const char* hit = FindLastSubstring(text, "[CRASH] version=");
    if (!hit) return;
    const char* lineEnd = FindLineEnd(hit);
    if (TryCopyVersionToken(hit + 16, lineEnd, ioVer, verCap)) {
        ioHasVer = true;
    }
    const char* crcPos = FindSubstringInRange(hit, lineEnd, "crc32=");
    if (crcPos && TryParseHexU32InRange(crcPos + 6, lineEnd, &ioCrc)) {
        ioHasCrc = true;
    }
}

bool TryExtractVersionAfterMarker(const char* text, const char* marker, char* outVer, size_t verCap)
{
    const char* hit = FindLastSubstring(text, marker);
    if (!hit) return false;
    const char* valStart = hit + strlen(marker);
    return TryCopyVersionToken(valStart, FindLineEnd(valStart), outVer, verCap);
}

bool TryExtractCrcAfterMarker(const char* text, const char* marker, unsigned int* outCrc)
{
    const char* hit = FindLastSubstring(text, marker);
    if (!hit) return false;
    const char* valStart = hit + strlen(marker);
    return TryParseHexU32InRange(valStart, FindLineEnd(valStart), outCrc);
}

bool ResolveExistingLogPathAndWriteTime(const char* gameDir, const char* baseDir,
                                        const char* fileName, bool allowBaseFallback,
                                        char* outPath, size_t outPathCap, uint64_t* outWriteTime)
{
    if (outPath && outPathCap > 0) outPath[0] = '\0';
    if (outWriteTime) *outWriteTime = 0;
    if (!gameDir || !gameDir[0] || !fileName || !fileName[0]) return false;

    const bool preferBaseFirst = allowBaseFallback && baseDir && baseDir[0] &&
                                 (_stricmp(fileName, "tesmioloader.prev.log") == 0 ||
                                  _stricmp(fileName, "tesmioloader.log") == 0);
    const char* dirs[2] = {
        preferBaseFirst ? baseDir : gameDir,
        preferBaseFirst ? gameDir : ((allowBaseFallback && baseDir && baseDir[0]) ? baseDir : nullptr)
    };
    for (int i = 0; i < 2; ++i) {
        if (!dirs[i]) continue;
        if (i == 1 && dirs[0] && _stricmp(dirs[0], dirs[1]) == 0) continue;
        char candidate[MAX_PATH] = {};
        _snprintf_s(candidate, sizeof(candidate), _TRUNCATE, "%s\\%s", dirs[i], fileName);
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        if (GetFileAttributesExA(candidate, GetFileExInfoStandard, &fad) != FALSE &&
            (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
            (fad.nFileSizeHigh != 0 || fad.nFileSizeLow != 0)) {
            if (outPath && outPathCap > 0) strncpy_s(outPath, outPathCap, candidate, _TRUNCATE);
            if (outWriteTime) *outWriteTime = FileTimeToU64(fad.ftLastWriteTime);
            return true;
        }
    }
    return false;
}

bool ReadFileHeadAndTailText(const char* fullPath, size_t headBytes, size_t tailBytes, std::string& outText)
{
    outText.clear();
    if (!fullPath || !fullPath[0]) return false;
    HANDLE h = CreateFileA(fullPath, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fileSize = {};
    if (!GetFileSizeEx(h, &fileSize) || fileSize.QuadPart <= 0) {
        CloseHandle(h);
        return false;
    }

    const uint64_t total = static_cast<uint64_t>(fileSize.QuadPart);
    if (total <= static_cast<uint64_t>(headBytes + tailBytes)) {
        outText.resize(static_cast<size_t>(total));
        DWORD got = 0;
        if (ReadFile(h, outText.data(), static_cast<DWORD>(total), &got, nullptr)) {
            outText.resize(got);
        } else {
            outText.clear();
        }
        CloseHandle(h);
        return !outText.empty();
    }

    outText.resize(headBytes);
    DWORD gotHead = 0;
    if (!ReadFile(h, outText.data(), static_cast<DWORD>(headBytes), &gotHead, nullptr)) {
        outText.clear();
        CloseHandle(h);
        return false;
    }
    outText.resize(gotHead);
    outText.push_back('\n');

    LARGE_INTEGER seekPos = {};
    seekPos.QuadPart = fileSize.QuadPart - static_cast<LONGLONG>(tailBytes);
    if (SetFilePointerEx(h, seekPos, nullptr, FILE_BEGIN)) {
        const size_t prefixLen = outText.size();
        outText.resize(prefixLen + tailBytes);
        DWORD gotTail = 0;
        if (ReadFile(h, outText.data() + prefixLen, static_cast<DWORD>(tailBytes), &gotTail, nullptr)) {
            outText.resize(prefixLen + gotTail);
        } else {
            outText.resize(prefixLen);
        }
    }
    CloseHandle(h);
    return !outText.empty();
}

bool ParseFixedDigits(const char* p, int count, int* outVal)
{
    int v = 0;
    for (int i = 0; i < count; ++i) {
        if (p[i] < '0' || p[i] > '9') return false;
        v = v * 10 + (p[i] - '0');
    }
    *outVal = v;
    return true;
}

bool TryParseTimeOfDaySpan(const char* p, const char* end, int* outTodMs, const char** outAfter)
{
    if (end - p < 8 || p[2] != ':' || p[5] != ':') return false;
    int hh = 0, mm = 0, ss = 0, ms = 0;
    if (!ParseFixedDigits(p, 2, &hh) || !ParseFixedDigits(p + 3, 2, &mm) || !ParseFixedDigits(p + 6, 2, &ss)) {
        return false;
    }
    if (hh > 23 || mm > 59 || ss > 59) return false;
    const char* after = p + 8;
    if (end - after >= 4 && after[0] == '.') {
        if (!ParseFixedDigits(after + 1, 3, &ms)) return false;
        after += 4;
    }
    *outTodMs = ((hh * 60 + mm) * 60 + ss) * 1000 + ms;
    *outAfter = after;
    return true;
}

bool TryParseBracketTimestampAt(const char* p, const char* end,
                                uint64_t* outFullFt100ns, int* outTodMs)
{
    *outFullFt100ns = 0;
    *outTodMs = -1;
    if (p >= end || *p != '[') return false;

    const char* afterTod = nullptr;
    int todMs = -1;
    if (TryParseTimeOfDaySpan(p + 1, end, &todMs, &afterTod) && afterTod < end && *afterTod == ']') {
        *outTodMs = todMs;
        return true;
    }

    if (end - p < 21 || p[5] != '-' || p[8] != '-' || p[11] != ' ') return false;
    int yy = 0, mo = 0, dd = 0;
    if (!ParseFixedDigits(p + 1, 4, &yy) || !ParseFixedDigits(p + 6, 2, &mo) || !ParseFixedDigits(p + 9, 2, &dd)) {
        return false;
    }
    if (!TryParseTimeOfDaySpan(p + 12, end, &todMs, &afterTod) || afterTod >= end || *afterTod != ']') {
        return false;
    }

    SYSTEMTIME st = {};
    st.wYear = static_cast<WORD>(yy);
    st.wMonth = static_cast<WORD>(mo);
    st.wDay = static_cast<WORD>(dd);
    st.wHour = static_cast<WORD>(todMs / 3600000);
    st.wMinute = static_cast<WORD>((todMs / 60000) % 60);
    st.wSecond = static_cast<WORD>((todMs / 1000) % 60);
    st.wMilliseconds = static_cast<WORD>(todMs % 1000);
    FILETIME ft = {};
    if (!SystemTimeToFileTime(&st, &ft)) return false;
    *outFullFt100ns = FileTimeToU64(ft);
    *outTodMs = todMs;
    return true;
}

struct LogSessionInfo {
    char version[32];
    unsigned int dllCrc;
    bool hasCrc;
    unsigned long pid;
    uint64_t firstFullFt100ns;
    uint64_t lastFullFt100ns;
    int firstTodMs;
    int lastTodMs;
    uint64_t writeTime100ns;
};

void PopulateLogSessionInfoFromText(const std::string& text, LogSessionInfo& info)
{
    (void)CrashUpload_ExtractCrashVersionAndCrcFromText(
        text.c_str(), info.version, sizeof(info.version), &info.dllCrc, &info.hasCrc);

    if (const char* pidPos = strstr(text.c_str(), "Process PID: ")) {
        char* endPtr = nullptr;
        const unsigned long parsedPid = strtoul(pidPos + 13, &endPtr, 10);
        if (endPtr > pidPos + 13) {
            info.pid = parsedPid;
        }
    }

    const char* cur = text.data();
    const char* end = text.data() + text.size();
    while (cur < end) {
        const char* eol = FindLineEnd(cur);
        const char* trimmed = SkipHorizontalWs(cur, eol);
        uint64_t fullFt = 0;
        int todMs = -1;
        if (TryParseBracketTimestampAt(trimmed, eol, &fullFt, &todMs)) {
            if (info.firstTodMs < 0) info.firstTodMs = todMs;
            info.lastTodMs = todMs;
            if (fullFt != 0) {
                if (info.firstFullFt100ns == 0) info.firstFullFt100ns = fullFt;
                info.lastFullFt100ns = fullFt;
            }
        }
        while (eol < end && (*eol == '\r' || *eol == '\n')) ++eol;
        cur = eol;
    }
}

bool LoadLogSessionInfo(const char* gameDir, const char* baseDir,
                        const char* fileName, bool allowBaseFallback,
                        LogSessionInfo& outInfo)
{
    outInfo = {};
    outInfo.firstTodMs = -1;
    outInfo.lastTodMs = -1;
    char fullPath[MAX_PATH] = {};
    if (!ResolveExistingLogPathAndWriteTime(gameDir, baseDir, fileName, allowBaseFallback,
                                            fullPath, sizeof(fullPath), &outInfo.writeTime100ns)) {
        return false;
    }
    std::string text;
    if (!ReadFileHeadAndTailText(fullPath, 8u * 1024u, 64u * 1024u, text)) {
        return false;
    }
    PopulateLogSessionInfoFromText(text, outInfo);
    return true;
}

bool AreFullTimestampWindowsCompatible(const LogSessionInfo& crashInfo, const LogSessionInfo& prevInfo)
{
    if (crashInfo.firstFullFt100ns == 0 || prevInfo.firstFullFt100ns == 0) {
        return true;
    }
    constexpr uint64_t kSkewGrace = 5ULL * kFileTime100nsPerSec;
    constexpr uint64_t kEndProximityCap = 300ULL * kFileTime100nsPerSec;
    if (prevInfo.firstFullFt100ns > crashInfo.lastFullFt100ns + kSkewGrace) return false;
    if (crashInfo.firstFullFt100ns > prevInfo.lastFullFt100ns + kSkewGrace) return false;
    return AbsDiffU64(prevInfo.lastFullFt100ns, crashInfo.lastFullFt100ns) <= kEndProximityCap;
}

bool IsLoaderTimeOfDayCompatible(const LogSessionInfo& crashInfo, const LogSessionInfo& prevInfo)
{
    if (prevInfo.firstFullFt100ns != 0 || prevInfo.firstTodMs < 0 || crashInfo.lastTodMs < 0) {
        return true;
    }
    const int deltaMs = prevInfo.firstTodMs - crashInfo.lastTodMs;
    return !(deltaMs > 5000 && deltaMs < 12 * 3600 * 1000);
}

bool DoesPrevSessionMatchCrashSession(const LogSessionInfo& crashInfo, const LogSessionInfo& prevInfo)
{
    if (crashInfo.version[0] && prevInfo.version[0] &&
        _stricmp(crashInfo.version, prevInfo.version) != 0) {
        return false;
    }
    if (crashInfo.pid != 0 && prevInfo.pid != 0 && crashInfo.pid != prevInfo.pid) {
        return false;
    }
    if (!AreFullTimestampWindowsCompatible(crashInfo, prevInfo)) {
        return false;
    }
    if (!IsLoaderTimeOfDayCompatible(crashInfo, prevInfo)) {
        return false;
    }
    if (crashInfo.writeTime100ns != 0 && prevInfo.writeTime100ns != 0 &&
        AbsDiffU64(prevInfo.writeTime100ns, crashInfo.writeTime100ns) > 300ULL * kFileTime100nsPerSec) {
        return false;
    }
    return true;
}

unsigned int FilterPrevFlagsMatchingLastCrash(const char* gameDir, const char* baseDir, unsigned int flags)
{
    if ((flags & DIAG_PREV_CRASH_LAST_FILE) == 0u) {
        return flags;
    }
    if ((flags & DIAG_PREV_CRASH_DIAG_PREV) != 0u &&
        !CrashUpload_DoesPrevLogMatchLastCrash(gameDir, baseDir, "RepublicMP_Diagnostics.prev.log", false)) {
        flags &= ~DIAG_PREV_CRASH_DIAG_PREV;
    }
    if ((flags & DIAG_PREV_CRASH_LOADER_PREV) != 0u &&
        !CrashUpload_DoesPrevLogMatchLastCrash(gameDir, baseDir, "tesmioloader.prev.log", true)) {
        flags &= ~DIAG_PREV_CRASH_LOADER_PREV;
    }
    return flags;
}

bool TryExtractPrevCrashIdentityForFlags(const char* gameDir, const char* baseDir,
                                         unsigned int activeFlags,
                                         char* outVer, size_t verCap,
                                         unsigned int* outCrc, bool* outHasCrc)
{
    if (outVer && verCap > 0) outVer[0] = '\0';
    if (outCrc) *outCrc = 0;
    if (outHasCrc) *outHasCrc = false;

    struct IdentitySource {
        unsigned int flagBit;
        const char* fileName;
        bool allowBase;
    };
    static constexpr IdentitySource kSources[2] = {
        { DIAG_PREV_CRASH_LAST_FILE, "RepublicMP_LastCrash.log",        false },
        { DIAG_PREV_CRASH_DIAG_PREV, "RepublicMP_Diagnostics.prev.log", false }
    };

    for (const IdentitySource& src : kSources) {
        if ((activeFlags & src.flagBit) == 0u) continue;
        LogSessionInfo info = {};
        if (!LoadLogSessionInfo(gameDir, baseDir, src.fileName, src.allowBase, info)) continue;
        if (info.version[0] || info.hasCrc) {
            if (outVer && verCap > 0 && info.version[0]) {
                strncpy_s(outVer, verCap, info.version, _TRUNCATE);
            }
            if (outCrc && info.hasCrc) *outCrc = info.dllCrc;
            if (outHasCrc) *outHasCrc = info.hasCrc;
            return true;
        }
    }

    if (activeFlags == DIAG_PREV_CRASH_LOADER_PREV) {
        LogSessionInfo loaderInfo = {};
        const bool loaded = LoadLogSessionInfo(gameDir, baseDir, "tesmioloader.prev.log", true, loaderInfo);
        if (outVer && verCap > 0) {
            strncpy_s(outVer, verCap,
                      (loaded && loaderInfo.version[0]) ? loaderInfo.version : "unknown_prev_loader",
                      _TRUNCATE);
        }
        if (loaded && loaderInfo.hasCrc) {
            if (outCrc) *outCrc = loaderInfo.dllCrc;
            if (outHasCrc) *outHasCrc = true;
        }
        return true;
    }
    return false;
}

bool TryReadSpecTail(const char* gameDir, const char* baseDir, const LogSpec& spec,
                     size_t maxBytes, std::vector<unsigned char>& outBuf)
{
    outBuf.clear();
    const bool preferBaseFirst = spec.allowBaseFallback && baseDir && baseDir[0] &&
                                 (_stricmp(spec.fileName, "tesmioloader.prev.log") == 0 ||
                                  _stricmp(spec.fileName, "tesmioloader.log") == 0);
    const char* firstDir = preferBaseFirst ? baseDir : gameDir;
    const char* secondDir = preferBaseFirst
        ? gameDir
        : ((spec.allowBaseFallback && baseDir && baseDir[0]) ? baseDir : nullptr);

    char path[MAX_PATH] = {};
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", firstDir, spec.fileName);
    DiagLog_ReadFileTail(path, maxBytes, outBuf);
    if (outBuf.empty() && secondDir && _stricmp(firstDir, secondDir) != 0) {
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", secondDir, spec.fileName);
        DiagLog_ReadFileTail(path, maxBytes, outBuf);
    }
    return !outBuf.empty();
}

void PopulateConflictAndFaultMeta(const char* gameDir, const char* baseDir,
                                  CrashUploadMeta& meta, unsigned int activeFlags)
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

bool IsPrevOrLastCrashLogFileName(const char* name)
{
    if (!name || !name[0]) return false;
    return _stricmp(name, "RepublicMP_Diagnostics.prev.log") == 0 ||
           _stricmp(name, "tesmioloader.prev.log") == 0 ||
           _stricmp(name, "RepublicMP_LastCrash.log") == 0;
}

bool IsPackableRemoteDesyncChildFile(const WIN32_FIND_DATAA& fd)
{
    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
    if (fd.nFileSizeHigh == 0 && fd.nFileSizeLow == 0) return false;
    if (!DiagLog_IsSafeRemoteLogFileName(fd.cFileName)) return false;
    return !IsPrevOrLastCrashLogFileName(fd.cFileName);
}

bool InspectRemoteDesyncDirFiles(const char* dirPath, uint64_t* outMaxWriteTime,
                                 bool* outHasNonInfoLog, std::vector<std::string>* outFileNames)
{
    if (outMaxWriteTime) *outMaxWriteTime = 0;
    if (outHasNonInfoLog) *outHasNonInfoLog = false;
    if (outFileNames) outFileNames->clear();
    if (!dirPath || !dirPath[0]) return false;

    char pattern[MAX_PATH] = {};
    _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\*", dirPath);
    WIN32_FIND_DATAA fd = {};
    HANDLE hFind = FindFirstFileA(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return false;

    uint64_t maxWrite = 0;
    bool hasNonInfo = false;
    size_t validCount = 0;
    do {
        if (!IsPackableRemoteDesyncChildFile(fd)) continue;
        ++validCount;
        const uint64_t ft = FileTimeToU64(fd.ftLastWriteTime);
        if (ft > maxWrite) maxWrite = ft;
        if (_stricmp(fd.cFileName, "info.txt") != 0) {
            hasNonInfo = true;
        }
        if (outFileNames && outFileNames->size() < 16u) {
            outFileNames->emplace_back(fd.cFileName);
        }
    } while (FindNextFileA(hFind, &fd) != FALSE);
    FindClose(hFind);

    if (validCount == 0) return false;
    if (outFileNames) {
        std::sort(outFileNames->begin(), outFileNames->end());
    }
    if (outMaxWriteTime) *outMaxWriteTime = maxWrite;
    if (outHasNonInfoLog) *outHasNonInfoLog = hasNonInfo;
    return true;
}

bool FindFreshRemoteDesyncDirEx(const char* gameDir, uint64_t minWriteTime100ns,
                                char* outDirPath, size_t outDirCap, bool* outHasNonInfoLog)
{
    if (outDirPath && outDirCap > 0) outDirPath[0] = '\0';
    if (outHasNonInfoLog) *outHasNonInfoLog = false;
    if (!gameDir || !gameDir[0]) return false;

    char pattern[MAX_PATH] = {};
    _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\RemoteLogs\\DESYNC_*", gameDir);
    WIN32_FIND_DATAA fd = {};
    HANDLE hFind = FindFirstFileA(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return false;

    std::string bestDir;
    uint64_t bestWriteTime = 0;
    bool bestHasNonInfo = false;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        if (_strnicmp(fd.cFileName, "DESYNC_", 7) != 0) continue;

        char candidateDir[MAX_PATH] = {};
        _snprintf_s(candidateDir, sizeof(candidateDir), _TRUNCATE, "%s\\RemoteLogs\\%s", gameDir, fd.cFileName);
        uint64_t childMaxWrite = 0;
        bool hasNonInfo = false;
        if (!InspectRemoteDesyncDirFiles(candidateDir, &childMaxWrite, &hasNonInfo, nullptr)) {
            continue;
        }
        if (childMaxWrite < minWriteTime100ns) {
            continue;
        }
        if (bestDir.empty() || childMaxWrite > bestWriteTime ||
            (childMaxWrite == bestWriteTime && std::string(candidateDir) > bestDir)) {
            bestDir = candidateDir;
            bestWriteTime = childMaxWrite;
            bestHasNonInfo = hasNonInfo;
        }
    } while (FindNextFileA(hFind, &fd) != FALSE);
    FindClose(hFind);

    if (bestDir.empty()) return false;
    if (outDirPath && outDirCap > 0) {
        strncpy_s(outDirPath, outDirCap, bestDir.c_str(), _TRUNCATE);
    }
    if (outHasNonInfoLog) *outHasNonInfoLog = bestHasNonInfo;
    return true;
}

uint64_t ResolveDefaultMinRemoteDesyncTime(const char* gameDir)
{
    uint64_t diagWriteTime = 0;
    if (ResolveExistingLogPathAndWriteTime(gameDir, nullptr, "RepublicMP_Diagnostics.log",
                                           false, nullptr, 0, &diagWriteTime) &&
        diagWriteTime > 30ULL * kFileTime100nsPerSec) {
        return diagWriteTime - 30ULL * kFileTime100nsPerSec;
    }
    const uint64_t nowFt = CurrentSystemFileTime100ns();
    return (nowFt > 60ULL * kFileTime100nsPerSec) ? (nowFt - 60ULL * kFileTime100nsPerSec) : 0ULL;
}

bool AppendRemoteDesyncFilesToZip(mz_zip_archive& zip, const char* gameDir,
                                  size_t scaleDivisor, uint64_t minRemoteDesyncFileTime,
                                  int& ioLogFilesAdded)
{
    const uint64_t effMinTime = (minRemoteDesyncFileTime > 0ULL)
        ? minRemoteDesyncFileTime
        : ResolveDefaultMinRemoteDesyncTime(gameDir);

    char remoteDir[MAX_PATH] = {};
    if (!CrashUpload_FindFreshRemoteDesyncDir(gameDir, effMinTime, remoteDir, sizeof(remoteDir))) {
        return true;
    }

    std::vector<std::string> fileNames;
    if (!InspectRemoteDesyncDirFiles(remoteDir, nullptr, nullptr, &fileNames)) {
        return true;
    }

    const size_t div = (scaleDivisor > 0) ? scaleDivisor : 1u;
    const size_t perFileCap = std::max<size_t>(16u * 1024u, (256u * 1024u) / div);
    size_t remainingBudget = std::max<size_t>(64u * 1024u, (640u * 1024u) / div);

    for (const std::string& name : fileNames) {
        if (remainingBudget == 0 || !DiagLog_IsSafeRemoteLogFileName(name.c_str())) {
            continue;
        }
        const size_t readCap = std::min<size_t>(perFileCap, remainingBudget);
        char fullFilePath[MAX_PATH] = {};
        _snprintf_s(fullFilePath, sizeof(fullFilePath), _TRUNCATE, "%s\\%s", remoteDir, name.c_str());

        std::vector<unsigned char> buf;
        DiagLog_ReadFileTail(fullFilePath, readCap, buf);
        if (buf.empty()) continue;

        const std::string archiveEntryName = std::string("remote/") + name;
        if (!mz_zip_writer_add_mem(&zip, archiveEntryName.c_str(),
                                   buf.data(), buf.size(), MZ_DEFAULT_COMPRESSION)) {
            return false;
        }
        ++ioLogFilesAdded;
        remainingBudget = (buf.size() < remainingBudget) ? (remainingBudget - buf.size()) : 0u;
    }
    return true;
}

bool ShouldIncludeLocalLogSpec(const char* gameDir, const char* baseDir,
                               const LogSpec& spec, size_t specIdx,
                               bool isDesync, bool includeLastCrash)
{
    if (specIdx == 0) {
        return !isDesync && includeLastCrash;
    }
    if (!spec.isPrevSessionLog) {
        return true;
    }
    if (isDesync) {
        return false;
    }
    if (includeLastCrash) {
        return CrashUpload_DoesPrevLogMatchLastCrash(gameDir, baseDir, spec.fileName, spec.allowBaseFallback);
    }
    return true;
}

bool TryBuildZipWithScale(const char* gameDir, const char* baseDir,
                          const CrashUploadMeta& meta, size_t scaleDivisor,
                          bool includeLastCrash, uint64_t minRemoteDesyncFileTime,
                          std::vector<unsigned char>& outZip)
{
    outZip.clear();
    mz_zip_archive zip = {};
    if (!mz_zip_writer_init_heap(&zip, 0, 0)) {
        return false;
    }

    const std::string infoJson = CrashUpload_BuildReportInfoJson(meta);
    bool ok = mz_zip_writer_add_mem(&zip, "report_info.json",
                                    infoJson.data(), infoJson.size(),
                                    MZ_DEFAULT_COMPRESSION) != 0;

    const bool isDesync = (_stricmp(meta.reason, "DESYNC") == 0);
    const size_t div = (scaleDivisor > 0) ? scaleDivisor : 1u;
    int logFilesAdded = 0;
    for (size_t i = 0; ok && i < kLogCount; ++i) {
        if (!ShouldIncludeLocalLogSpec(gameDir, baseDir, kLogSpecs[i], i, isDesync, includeLastCrash)) {
            continue;
        }
        size_t cap = isDesync ? kLogSpecs[i].desyncCap : kLogSpecs[i].prevCrashCap;
        cap = std::max<size_t>(16u * 1024u, cap / div);

        std::vector<unsigned char> buf;
        if (!TryReadSpecTail(gameDir, baseDir, kLogSpecs[i], cap, buf)) {
            continue;
        }
        ok = mz_zip_writer_add_mem(&zip, kLogSpecs[i].fileName,
                                   buf.data(), buf.size(),
                                   MZ_DEFAULT_COMPRESSION) != 0;
        if (ok) ++logFilesAdded;
    }

    if (ok && isDesync) {
        ok = AppendRemoteDesyncFilesToZip(zip, gameDir, scaleDivisor, minRemoteDesyncFileTime, logFilesAdded);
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
    const DWORD n = GetEnvironmentVariableA("REPUBLICMP_DISABLE_CRASH_UPLOAD", buf, sizeof(buf));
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

bool IsHostWithConnectedPeersForDesync()
{
    if (!SaveSync_IsHostRole() && !LockstepNet_IsHost()) return false;
    int curPlayers = 0;
    SaveSync_GetPlayerCounts(&curPlayers, nullptr);
    return curPlayers > 1 || LockstepNet_HasAnyConnectedOrReapingHostPeer();
}

struct UploadWorkerJob {
    std::string gameDir;
    std::string baseDir;
    std::string uploadUrl;
    CrashUploadMeta meta;
    uint64_t prevFingerprint;
    uint64_t lastCrashOnlyFingerprint;
    uint64_t desyncMinRemoteFileTime;
    unsigned int freshFlags;
    bool hasPrevFingerprint;
    bool awaitRemoteDesyncLogs;
};

void SleepWorkerBeforePackaging(const UploadWorkerJob& job)
{
    if (job.hasPrevFingerprint) {
        for (int step = 0; step < 20 && !DiagLog_IsProcessShuttingDown(); ++step) {
            Sleep(100);
        }
        return;
    }
    if (job.awaitRemoteDesyncLogs && !job.gameDir.empty()) {
        const ULONGLONG t0 = GetTickCount64();
        (void)CrashUpload_WaitForFreshRemoteDesyncDir(
            job.gameDir.c_str(), job.desyncMinRemoteFileTime, 1800UL, 100UL, nullptr, 0);
        const ULONGLONG elapsed = GetTickCount64() - t0;
        if (elapsed < 250ULL && !DiagLog_IsProcessShuttingDown()) {
            Sleep(static_cast<DWORD>(250ULL - elapsed));
        }
        return;
    }
    Sleep(250);
}

DWORD WINAPI CrashUploadWorkerProc(LPVOID param)
{
    std::unique_ptr<UploadWorkerJob> job(static_cast<UploadWorkerJob*>(param));
    if (job) {
        SleepWorkerBeforePackaging(*job);
    }

    if (job && !DiagLog_IsProcessShuttingDown() && !job->gameDir.empty() && !job->uploadUrl.empty()) {
        std::vector<unsigned char> zipData;
        if (CrashUpload_BuildReportZip(job->gameDir.c_str(), job->baseDir.c_str(),
                                       job->meta, zipData, job->freshFlags,
                                       job->desyncMinRemoteFileTime)) {
            unsigned long status = 0;
            const bool ok = CrashUpload_PostZipToUrl(job->uploadUrl.c_str(), REPUBLICMP_CRASH_INGEST_KEY,
                                                     job->meta, zipData.data(), zipData.size(), &status);
            if (job->hasPrevFingerprint) {
                CrashUpload_CompletePrevCrashUpload(job->gameDir.c_str(), job->baseDir.c_str(),
                                                    job->prevFingerprint, job->lastCrashOnlyFingerprint, ok);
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
    if (TryExtractFaultInsideModuleNextLine(text, outModule, outCap)) return true;

    bool sawHeaderUnknown = false;
    uint64_t headerUnknownRva = 0;
    if (TryExtractCrashHeaderFaultMod(text, &sawHeaderUnknown, &headerUnknownRva, outModule, outCap)) {
        return true;
    }

    if (TryExtractRawRipAfterTagAt(text, "[UEF] EXCEPTION", outModule, outCap)) return true;
    if (TryExtractRawRipAfterTagAt(text, "[VEH] EXCEPTION", outModule, outCap)) return true;
    if (TryExtractTerminateRawRip(text, outModule, outCap)) return true;
    if (TryExtractRawRipAfterTagAt(text, "=== CRASH:", outModule, outCap)) return true;
    if (TryExtractRawRipAfterTagAt(text, "FAULT ", outModule, outCap)) return true;

    if (sawHeaderUnknown) {
        if (headerUnknownRva != 0) {
            return FormatUnknownRipModule(headerUnknownRva, outModule, outCap);
        }
        strncpy_s(outModule, outCap, "unknown", _TRUNCATE);
        return outModule[0] != '\0';
    }
    return false;
}

bool CrashUpload_ExtractCrashVersionAndCrcFromText(const char* text, char* outVersion, size_t versionCap,
                                                   unsigned int* outDllCrc, bool* outHasCrc)
{
    if (outVersion && versionCap > 0) outVersion[0] = '\0';
    if (outDllCrc) *outDllCrc = 0;
    if (outHasCrc) *outHasCrc = false;
    if (!text || !text[0]) return false;

    char parsedVer[32] = {};
    unsigned int parsedCrc = 0;
    bool hasVer = false;
    bool hasCrc = false;
    TryExtractCrashHeaderVersionAndCrc(text, parsedVer, sizeof(parsedVer), hasVer, parsedCrc, hasCrc);

    if (!hasVer) {
        hasVer = TryExtractVersionAfterMarker(text, "Version: v", parsedVer, sizeof(parsedVer)) ||
                 TryExtractVersionAfterMarker(text, "LocalVersion=", parsedVer, sizeof(parsedVer)) ||
                 TryExtractVersionAfterMarker(text, "this build: version ", parsedVer, sizeof(parsedVer)) ||
                 TryExtractVersionAfterMarker(text, "republicmp  version=", parsedVer, sizeof(parsedVer)) ||
                 TryExtractVersionAfterMarker(text, "RepublicMP.dll v", parsedVer, sizeof(parsedVer));
    }
    if (!hasCrc) {
        hasCrc = TryExtractCrcAfterMarker(text, "RepublicMP CRC32=", &parsedCrc) ||
                 TryExtractCrcAfterMarker(text, "crc32=", &parsedCrc) ||
                 TryExtractCrcAfterMarker(text, "dll crc ", &parsedCrc);
    }

    if (hasVer && outVersion && versionCap > 0) {
        strncpy_s(outVersion, versionCap, parsedVer, _TRUNCATE);
    }
    if (hasCrc && outDllCrc) {
        *outDllCrc = parsedCrc;
    }
    if (outHasCrc) {
        *outHasCrc = hasCrc;
    }
    return hasVer || hasCrc;
}

bool CrashUpload_DoesPrevLogMatchLastCrash(const char* gameDir, const char* baseDir,
                                           const char* prevFileName, bool allowBaseFallback)
{
    if (!gameDir || !gameDir[0] || !prevFileName || !prevFileName[0]) return false;
    LogSessionInfo crashInfo = {};
    if (!LoadLogSessionInfo(gameDir, baseDir, "RepublicMP_LastCrash.log", false, crashInfo)) {
        return true;
    }
    LogSessionInfo prevInfo = {};
    if (!LoadLogSessionInfo(gameDir, baseDir, prevFileName, allowBaseFallback, prevInfo)) {
        return false;
    }
    return DoesPrevSessionMatchCrashSession(crashInfo, prevInfo);
}

void CrashUpload_PopulatePrevCrashMetaForDir(const char* gameDir, const char* baseDir,
                                             unsigned int freshFlags, CrashUploadMeta& ioMeta)
{
    const unsigned int matchingFlags = FilterPrevFlagsMatchingLastCrash(
        gameDir, baseDir, freshFlags & DIAG_PREV_CRASH_ONLY_MASK);

    char crashVer[sizeof(ioMeta.version)] = {};
    unsigned int crashCrc = 0;
    bool hasCrashCrc = false;
    (void)TryExtractPrevCrashIdentityForFlags(
        gameDir, baseDir, matchingFlags, crashVer, sizeof(crashVer), &crashCrc, &hasCrashCrc);

    const bool loaderPrevOnly = (matchingFlags == DIAG_PREV_CRASH_LOADER_PREV);
    strncpy_s(ioMeta.version, sizeof(ioMeta.version),
              crashVer[0] ? crashVer : (loaderPrevOnly ? "unknown_prev_loader" : REPUBLICMP_VERSION),
              _TRUNCATE);
    if (hasCrashCrc) {
        ioMeta.dllCrc = crashCrc;
    } else if (!loaderPrevOnly && _stricmp(ioMeta.version, REPUBLICMP_VERSION) == 0) {
        ioMeta.dllCrc = SaveSync_GetLocalDllCrc();
    } else {
        ioMeta.dllCrc = 0u;
    }

    PopulateConflictAndFaultMeta(gameDir, baseDir, ioMeta, matchingFlags);
}

void CrashUpload_CompletePrevCrashUpload(const char* gameDir, const char* baseDir,
                                         uint64_t prevFingerprint, uint64_t lastCrashOnlyFingerprint,
                                         bool httpOk)
{
    if (!httpOk || !gameDir || !gameDir[0]) return;

    if (prevFingerprint != 0) {
        CrashUpload_MarkFingerprintUploaded(gameDir, prevFingerprint);
    }
    if (lastCrashOnlyFingerprint != 0 && lastCrashOnlyFingerprint != prevFingerprint) {
        CrashUpload_MarkFingerprintUploaded(gameDir, lastCrashOnlyFingerprint);
    }
    if (lastCrashOnlyFingerprint != 0) {
        const uint64_t curLastFp = CrashUpload_ComputeFingerprintForFlags(
            gameDir, baseDir, DIAG_PREV_CRASH_LAST_FILE);
        if (curLastFp == lastCrashOnlyFingerprint) {
            char lastCrashPath[MAX_PATH] = {};
            _snprintf_s(lastCrashPath, sizeof(lastCrashPath), _TRUNCATE, "%s\\RepublicMP_LastCrash.log", gameDir);
            (void)DeleteFileA(lastCrashPath);
        }
    }
}

bool CrashUpload_FindFreshRemoteDesyncDir(const char* gameDir, uint64_t minWriteTime100ns,
                                          char* outDirPath, size_t outDirCap)
{
    return FindFreshRemoteDesyncDirEx(gameDir, minWriteTime100ns, outDirPath, outDirCap, nullptr);
}

bool CrashUpload_ShouldAwaitRemoteDesyncForTest()
{
    return IsHostWithConnectedPeersForDesync();
}

bool CrashUpload_WaitForFreshRemoteDesyncDir(const char* gameDir, uint64_t minWriteTime100ns,
                                             unsigned long maxWaitMs, unsigned long pollIntervalMs,
                                             char* outDirPath, size_t outDirCap)
{
    if (outDirPath && outDirCap > 0) outDirPath[0] = '\0';
    if (!gameDir || !gameDir[0]) return false;

    const ULONGLONG stepMs = (pollIntervalMs > 0UL) ? static_cast<ULONGLONG>(pollIntervalMs) : 100ULL;
    const ULONGLONG startMs = GetTickCount64();
    int infoOnlyPolls = 0;

    for (;;) {
        bool hasNonInfo = false;
        if (FindFreshRemoteDesyncDirEx(gameDir, minWriteTime100ns, outDirPath, outDirCap, &hasNonInfo)) {
            if (!hasNonInfo) ++infoOnlyPolls;
            if (hasNonInfo || infoOnlyPolls >= 3 || maxWaitMs == 0UL) {
                if (hasNonInfo && maxWaitMs >= 25UL && !DiagLog_IsProcessShuttingDown()) {
                    Sleep(20);
                    (void)FindFreshRemoteDesyncDirEx(gameDir, minWriteTime100ns, outDirPath, outDirCap, nullptr);
                }
                return true;
            }
        } else {
            infoOnlyPolls = 0;
        }
        if (DiagLog_IsProcessShuttingDown()) return false;
        const ULONGLONG elapsed = GetTickCount64() - startMs;
        if (elapsed >= static_cast<ULONGLONG>(maxWaitMs)) break;
        const ULONGLONG rem = static_cast<ULONGLONG>(maxWaitMs) - elapsed;
        Sleep(static_cast<DWORD>(rem < stepMs ? rem : stepMs));
    }
    return FindFreshRemoteDesyncDirEx(gameDir, minWriteTime100ns, outDirPath, outDirCap, nullptr);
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
                                unsigned int freshFlags, uint64_t minRemoteDesyncFileTime)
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
        if (!TryBuildZipWithScale(gameDir, baseDir, meta, scale, includeLastCrash,
                                  minRemoteDesyncFileTime, candidate)) {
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

    const std::wstring wUrl = PluginConflict_Utf8ToWide(urlUtf8);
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
    job->desyncMinRemoteFileTime = 0ULL;
    job->freshFlags = freshFlags;
    job->hasPrevFingerprint = true;
    job->awaitRemoteDesyncLogs = false;

    strncpy_s(job->meta.reason, "PREV_CRASH", _TRUNCATE);
    strncpy_s(job->meta.role, SaveSync_IsHostRole() ? "HOST" : "MENU", _TRUNCATE);
    job->meta.tick = 0;
    job->meta.peStamp = ReadLocalPeTimestamp();
    SaveSync_GetDlcMasks(&job->meta.dlcHost, &job->meta.dlcClient, &job->meta.dlcCommon);
    job->meta.twoStatesMode = static_cast<int>(TwoStates_GetMode());
    DiagLog_FormatLocalPeerIdentity(job->meta.playerTag, sizeof(job->meta.playerTag), "Player", false);
    CrashUpload_PopulatePrevCrashMetaForDir(gameDir, baseDir, freshFlags, job->meta);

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

    const uint64_t triggerFt = CurrentSystemFileTime100ns();
    auto job = std::make_unique<UploadWorkerJob>();
    job->gameDir = gameDir;
    const char* baseDir = DiagLog_GetLoaderBaseDir();
    job->baseDir = baseDir ? baseDir : "";
    job->uploadUrl = ResolveActiveUploadUrl();
    job->prevFingerprint = 0;
    job->lastCrashOnlyFingerprint = 0;
    job->desyncMinRemoteFileTime = (triggerFt > kFileTime100nsPerSec)
        ? (triggerFt - kFileTime100nsPerSec)
        : 1ULL;
    job->freshFlags = 0u;
    job->hasPrevFingerprint = false;
    job->awaitRemoteDesyncLogs = IsHostWithConnectedPeersForDesync();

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
    DiagLog_FormatLocalPeerIdentity(job->meta.playerTag, sizeof(job->meta.playerTag), "Player", false);
    PopulateConflictAndFaultMeta(gameDir, baseDir, job->meta, 0);

    SpawnWorkerJob(std::move(job));
}
