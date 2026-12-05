// SPDX-License-Identifier: GPL-3.0-only
// See save_delta.h.
#include "save_delta.h"
#include "../third_party/miniz/miniz.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <io.h>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;

static constexpr char kManifestMagic[8] = { 'R', 'P', 'M', 'P', 'D', 'L', 'T', '1' };
static constexpr char kRecipeMagic[8]   = { 'R', 'P', 'M', 'P', 'D', 'Z', 'I', 'P' };
static constexpr const char* kDeltaRecipeEntry = "__republicmp_delta_v1.bin";
static constexpr const char* kDeltaBlocksEntry = "__republicmp_blocks.bin";
static constexpr uint32_t kMaxManifestFiles    = 4096u;
static constexpr uint32_t kMaxFileBlocks       = 65536u;
static constexpr uint64_t kMaxBlocksStreamBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
static constexpr size_t   kMinManifestEntryBytes = 27u;
static constexpr size_t   kMinRecipeEntryBytes   = 24u;
static constexpr size_t   kSerializedRunBytes    = 13u;
static constexpr uint64_t kFnv64OffsetBasis    = 14695981039346656037ULL;
static constexpr uint64_t kFnv64Prime          = 1099511628211ULL;
static constexpr uint32_t kFnv32OffsetBasis    = 2166136261u;
static constexpr uint32_t kFnv32Prime          = 16777619u;

static std::atomic<bool>     g_testBlockWriteFailOnce{ false };
static std::atomic<uint64_t> g_testInitBlockStreamOffset{ 0ULL };
static std::atomic<uint64_t> g_testMaxRecipeBytes{ 0ULL };
static std::atomic<uint64_t> g_testMaxBlocksStreamBytes{ 0ULL };

void SaveDelta_SetBlockWriteFailOnceForTest(bool enabled)
{
    g_testBlockWriteFailOnce.store(enabled, std::memory_order_release);
}

void SaveDelta_SetInitialBlockStreamOffsetForTest(uint64_t offset)
{
    g_testInitBlockStreamOffset.store(offset, std::memory_order_release);
}

void SaveDelta_SetMaxRecipeBytesForTest(uint64_t cap)
{
    g_testMaxRecipeBytes.store(cap, std::memory_order_release);
}

void SaveDelta_SetMaxBlocksStreamBytesForTest(uint64_t cap)
{
    g_testMaxBlocksStreamBytes.store(cap, std::memory_order_release);
}

static uint64_t EffectiveMaxRecipeBytes()
{
    const uint64_t ov = g_testMaxRecipeBytes.load(std::memory_order_acquire);
    return (ov > 0ULL) ? ov : SAVE_DELTA_MAX_RECIPE;
}

static uint64_t EffectiveMaxBlocksStreamBytes()
{
    const uint64_t ov = g_testMaxBlocksStreamBytes.load(std::memory_order_acquire);
    return (ov > 0ULL) ? ov : kMaxBlocksStreamBytes;
}

static bool IsDeltaCancelled(volatile bool* cancelFlag)
{
    return cancelFlag != nullptr && *cancelFlag;
}

static std::string AsciiLower(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c));
    }
    return out;
}

enum DeltaEntryOp : uint8_t {
    DELTA_OP_COPY_FULL     = 0,
    DELTA_OP_FULL_FROM_ZIP = 1,
    DELTA_OP_PATCH_BLOCKS  = 2,
};

enum DeltaRunSource : uint8_t {
    DELTA_SRC_BASE         = 0,
    DELTA_SRC_BLOCK_STREAM = 1,
};

struct DeltaPatchRun {
    uint8_t source = DELTA_SRC_BASE;
    uint64_t offset = 0;
    uint32_t length = 0;
};

struct DeltaRecipeEntry {
    uint8_t op = DELTA_OP_FULL_FROM_ZIP;
    std::string relPath;
    uint64_t expectedSize = 0;
    uint32_t expectedCrc32 = 0;
    uint64_t expectedFnv64 = 0;
    std::vector<DeltaPatchRun> runs;
};

void SaveDelta_Bind(const TsmHost* host)
{
    TsmBind(host);
}

static std::string DeltaPathToUtf8(const fs::path& p)
{
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

static std::string DeltaRelPathToUtf8(const fs::path& rel)
{
    const auto u8 = rel.generic_u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

static fs::path DeltaUtf8ToPath(const std::string& utf8)
{
    return fs::path(std::u8string_view(
        reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

static uint64_t GetFileSizeOrZero(const fs::path& p)
{
    std::error_code ec;
    const uintmax_t sz = fs::file_size(p, ec);
    return ec ? 0ULL : static_cast<uint64_t>(sz);
}

static void RemoveFileQuiet(const fs::path& p)
{
    std::error_code ec;
    fs::remove(p, ec);
}

static uint64_t ComputeExpectedBlockCount(uint64_t fileSize, uint32_t blockSize)
{
    if (fileSize == 0 || blockSize == 0) return 0ULL;
    return (fileSize - 1ULL) / static_cast<uint64_t>(blockSize) + 1ULL;
}

static uint64_t MaxChangedBlocksAllowed(uint64_t totalBlocks)
{
    return (totalBlocks / 5ULL) * 4ULL + ((totalBlocks % 5ULL) * 4ULL) / 5ULL;
}

static uint64_t UpdateFnv64(uint64_t h, const uint8_t* data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= kFnv64Prime;
    }
    return h;
}

static uint64_t ComputeBlockCompositeHash(const uint8_t* data, size_t len)
{
    const uint32_t crc = static_cast<uint32_t>(mz_crc32(MZ_CRC32_INIT, data, len));
    uint32_t fnv = kFnv32OffsetBasis;
    for (size_t i = 0; i < len; ++i) {
        fnv ^= static_cast<uint32_t>(data[i]);
        fnv *= kFnv32Prime;
    }
    return (static_cast<uint64_t>(fnv) << 32) | static_cast<uint64_t>(crc);
}

static bool IsSafeRelativeSavePath(const std::string& rel)
{
    if (rel.empty() || rel.size() > 240u) return false;
    if (rel.find('\0') != std::string::npos) return false;
    if (rel[0] == '/' || rel[0] == '\\') return false;
    if (rel.find(':') != std::string::npos || rel.find('\\') != std::string::npos) return false;
    if (rel == kDeltaRecipeEntry || rel == kDeltaBlocksEntry) return false;
    size_t pos = 0;
    while (pos <= rel.size()) {
        size_t next = rel.find('/', pos);
        if (next == std::string::npos) next = rel.size();
        const size_t segLen = next - pos;
        if (segLen == 0) return false;
        if (segLen == 1 && rel[pos] == '.') return false;
        if (segLen == 2 && rel[pos] == '.' && rel[pos + 1] == '.') return false;
        if (next == rel.size()) break;
        pos = next + 1;
    }
    return true;
}

static void ConfigureLargeStdioBuf(FILE* f)
{
    if (f) {
        setvbuf(f, nullptr, _IOFBF, 256 * 1024);
    }
}

static bool HashSingleFile(const fs::path& filePath, uint32_t blockSize, bool collectBlocks,
                           uint64_t* outSize, uint32_t* outCrc32, uint64_t* outFnv64,
                           std::vector<uint64_t>* outBlocks,
                           volatile bool* cancelFlag = nullptr, bool* outCancelled = nullptr)
{
    if (outCancelled != nullptr) *outCancelled = false;
    if (outBlocks) outBlocks->clear();
    if (IsDeltaCancelled(cancelFlag)) {
        if (outCancelled != nullptr) *outCancelled = true;
        return false;
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, filePath.c_str(), L"rb") != 0 || !f) return false;
    ConfigureLargeStdioBuf(f);

    std::error_code szEc;
    const uint64_t knownSize = fs::file_size(filePath, szEc);
    const bool wantBlocks = collectBlocks && !szEc && knownSize >= SAVE_DELTA_BLOCK_THRESHOLD &&
                            blockSize > 0 && ComputeExpectedBlockCount(knownSize, blockSize) <= kMaxFileBlocks;

    std::vector<uint8_t> buf(blockSize > 0 ? blockSize : SAVE_DELTA_BLOCK_SIZE);
    uint64_t total = 0;
    uint32_t crc = MZ_CRC32_INIT;
    uint64_t fnv = kFnv64OffsetBasis;

    for (;;) {
        if (IsDeltaCancelled(cancelFlag)) {
            fclose(f);
            if (outBlocks) outBlocks->clear();
            if (outCancelled != nullptr) *outCancelled = true;
            return false;
        }
        const size_t n = fread(buf.data(), 1, buf.size(), f);
        if (n == 0) break;
        total += static_cast<uint64_t>(n);
        crc = static_cast<uint32_t>(mz_crc32(crc, buf.data(), n));
        fnv = UpdateFnv64(fnv, buf.data(), n);
        if (wantBlocks && outBlocks && outBlocks->size() < kMaxFileBlocks) {
            outBlocks->push_back(ComputeBlockCompositeHash(buf.data(), n));
        }
    }
    const bool ioErr = (ferror(f) != 0);
    fclose(f);
    if (ioErr) return false;
    if (outBlocks && !outBlocks->empty()) {
        if (total < SAVE_DELTA_BLOCK_THRESHOLD ||
            ComputeExpectedBlockCount(total, blockSize) != static_cast<uint64_t>(outBlocks->size())) {
            outBlocks->clear();
        }
    }
    if (outSize) *outSize = total;
    if (outCrc32) *outCrc32 = crc;
    if (outFnv64) *outFnv64 = fnv;
    return true;
}

static bool CollectSortedSaveFiles(const fs::path& root,
                                   std::vector<std::pair<fs::path, std::string>>& outFiles,
                                   bool strictAllFiles,
                                   volatile bool* cancelFlag = nullptr,
                                   bool* outCancelled = nullptr,
                                   const char** outRejectReason = nullptr)
{
    outFiles.clear();
    if (outCancelled != nullptr) *outCancelled = false;
    if (outRejectReason != nullptr) *outRejectReason = "none";
    std::error_code existEc;
    if (!fs::exists(root, existEc) || existEc || !fs::is_directory(root, existEc) || existEc) {
        if (outRejectReason != nullptr) *outRejectReason = "no_dir";
        return false;
    }

    std::error_code iterEc;
    auto it = fs::recursive_directory_iterator(root, iterEc);
    if (iterEc) {
        if (outRejectReason != nullptr) *outRejectReason = "iter_init";
        return false;
    }
    for (; it != fs::recursive_directory_iterator(); it.increment(iterEc)) {
        if (IsDeltaCancelled(cancelFlag)) {
            if (outCancelled != nullptr) *outCancelled = true;
            if (outRejectReason != nullptr) *outRejectReason = "cancelled";
            return false;
        }
        if (iterEc) {
            if (outRejectReason != nullptr) *outRejectReason = "iter_step";
            return false;
        }
        std::error_code entryEc;
        const bool isReg = it->is_regular_file(entryEc);
        if (entryEc) {
            if (strictAllFiles) {
                if (outRejectReason != nullptr) *outRejectReason = "entry_stat";
                return false;
            }
            continue;
        }
        if (!isReg) continue;

        std::error_code relEc;
        const fs::path relFs = fs::relative(it->path(), root, relEc);
        if (relEc) {
            if (strictAllFiles) {
                if (outRejectReason != nullptr) *outRejectReason = "rel_path";
                return false;
            }
            continue;
        }
        std::string rel = DeltaRelPathToUtf8(relFs);
        if (!IsSafeRelativeSavePath(rel)) {
            if (strictAllFiles) {
                if (outRejectReason != nullptr) *outRejectReason = "unsafe_path";
                return false;
            }
            continue;
        }
        if (outFiles.size() >= kMaxManifestFiles) {
            if (strictAllFiles) {
                if (outRejectReason != nullptr) *outRejectReason = "file_cap";
                return false;
            }
            break;
        }
        outFiles.emplace_back(it->path(), std::move(rel));
    }
    if (iterEc) {
        if (outRejectReason != nullptr) *outRejectReason = "iter_end";
        return false;
    }

    std::sort(outFiles.begin(), outFiles.end(),
              [](const std::pair<fs::path, std::string>& a, const std::pair<fs::path, std::string>& b) {
                  return a.second < b.second;
              });
    return true;
}

struct DeltaByteWriter {
    std::vector<uint8_t> buf;
    void Raw(const void* p, size_t n)
    {
        if (n > 0) buf.insert(buf.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
    }
    void U8(uint8_t v)   { Raw(&v, 1); }
    void U16(uint16_t v) { Raw(&v, 2); }
    void U32(uint32_t v) { Raw(&v, 4); }
    void U64(uint64_t v) { Raw(&v, 8); }
};

struct DeltaByteReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
    bool ok = true;

    bool Raw(void* out, size_t n)
    {
        if (!ok || n > size - pos) { ok = false; return false; }
        if (n > 0) memcpy(out, data + pos, n);
        pos += n;
        return true;
    }
    uint8_t U8()   { uint8_t v = 0;  Raw(&v, 1); return v; }
    uint16_t U16() { uint16_t v = 0; Raw(&v, 2); return v; }
    uint32_t U32() { uint32_t v = 0; Raw(&v, 4); return v; }
    uint64_t U64() { uint64_t v = 0; Raw(&v, 8); return v; }
};

static void LogManifestBuild(const char* reason, bool dirExists, size_t files,
                             uint32_t skippedUnreadable, uint64_t blocks,
                             size_t bytes, ULONGLONG startTick)
{
    const ULONGLONG elapsedMs = GetTickCount64() - startTick;
    Logf("republicmp  [SAVE_DELTA] manifest_build role=CLIENT reason=%s dirExists=%d files=%zu skippedUnreadable=%u blocks=%llu bytes=%zu ms=%llu",
         reason, dirExists ? 1 : 0, files, skippedUnreadable,
         static_cast<unsigned long long>(blocks), bytes,
         static_cast<unsigned long long>(elapsedMs));
}

bool SaveDelta_BuildManifest(const char* baseDir, std::vector<uint8_t>& outBytes,
                             volatile bool* cancelFlag)
{
    const ULONGLONG startTick = GetTickCount64();
    outBytes.clear();
    if (IsDeltaCancelled(cancelFlag)) {
        LogManifestBuild("cancelled", false, 0u, 0u, 0ULL, 0u, startTick);
        return false;
    }
    if (!baseDir || !baseDir[0]) {
        LogManifestBuild("no_backup", false, 0u, 0u, 0ULL, 0u, startTick);
        return true;
    }

    const fs::path baseRoot(baseDir);
    std::error_code existEc;
    const bool dirExists = fs::exists(baseRoot, existEc) && !existEc &&
                           fs::is_directory(baseRoot, existEc) && !existEc;
    if (!dirExists) {
        LogManifestBuild("no_backup", false, 0u, 0u, 0ULL, 0u, startTick);
        return true; // No local base -> cold join
    }

    std::vector<std::pair<fs::path, std::string>> files;
    bool cancelled = false;
    if (!CollectSortedSaveFiles(baseRoot, files, false, cancelFlag, &cancelled)) {
        if (cancelled) {
            LogManifestBuild("cancelled", true, 0u, 0u, 0ULL, 0u, startTick);
            return false;
        }
        LogManifestBuild("io_err", true, 0u, 0u, 0ULL, 0u, startTick);
        return true;
    }
    if (files.empty()) {
        LogManifestBuild("empty", true, 0u, 0u, 0ULL, 0u, startTick);
        return true;
    }

    std::vector<SaveDeltaFileEntry> entries;
    entries.reserve(files.size());
    uint32_t skippedUnreadable = 0;
    uint64_t totalBlocks = 0;
    for (const auto& item : files) {
        if (IsDeltaCancelled(cancelFlag)) {
            LogManifestBuild("cancelled", true, 0u, skippedUnreadable, 0ULL, 0u, startTick);
            return false;
        }
        SaveDeltaFileEntry fe;
        fe.relPath = item.second;
        bool hashCancelled = false;
        if (!HashSingleFile(item.first, SAVE_DELTA_BLOCK_SIZE, true,
                            &fe.size, &fe.crc32, &fe.fnv64, &fe.blockHashes,
                            cancelFlag, &hashCancelled)) {
            if (hashCancelled) {
                LogManifestBuild("cancelled", true, 0u, skippedUnreadable, 0ULL, 0u, startTick);
                return false;
            }
            ++skippedUnreadable;
            continue;
        }
        totalBlocks += static_cast<uint64_t>(fe.blockHashes.size());
        entries.push_back(std::move(fe));
    }
    if (entries.empty()) {
        LogManifestBuild(skippedUnreadable > 0u ? "io_err" : "empty",
                         true, 0u, skippedUnreadable, 0ULL, 0u, startTick);
        return true;
    }

    DeltaByteWriter w;
    w.Raw(kManifestMagic, 8);
    w.U32(SAVE_DELTA_BLOCK_SIZE);
    w.U32(static_cast<uint32_t>(entries.size()));
    for (const SaveDeltaFileEntry& fe : entries) {
        const uint16_t pathLen = static_cast<uint16_t>(fe.relPath.size());
        w.U16(pathLen);
        w.Raw(fe.relPath.data(), pathLen);
        w.U64(fe.size);
        w.U32(fe.crc32);
        w.U64(fe.fnv64);
        const uint32_t nBlk = static_cast<uint32_t>(fe.blockHashes.size());
        w.U32(nBlk);
        if (nBlk > 0) w.Raw(fe.blockHashes.data(), static_cast<size_t>(nBlk) * sizeof(uint64_t));
        if (w.buf.size() > SAVE_DELTA_MAX_MANIFEST) {
            outBytes.clear();
            LogManifestBuild("budget_exceeded", true, 0u, skippedUnreadable, 0ULL, 0u, startTick);
            return true; // Exceeds manifest budget -> fall back cleanly to cold join
        }
    }
    outBytes = std::move(w.buf);
    LogManifestBuild("ok", true, entries.size(), skippedUnreadable, totalBlocks, outBytes.size(), startTick);
    return true;
}

bool SaveDelta_ParseManifest(const uint8_t* data, size_t size, SaveDeltaManifest* outManifest,
                             const char** outErr)
{
    if (outErr != nullptr) *outErr = "none";
    if (!outManifest) {
        if (outErr != nullptr) *outErr = "bounds";
        return false;
    }
    outManifest->blockSize = SAVE_DELTA_BLOCK_SIZE;
    outManifest->files.clear();
    if (size == 0) return true;

    auto fail = [&](const char* err) -> bool {
        outManifest->files.clear();
        if (outErr != nullptr) *outErr = err;
        Logf("republicmp  [SAVE_DELTA] manifest_parse_fail bytes=%zu err=%s", size, err);
        return false;
    };

    if (!data) return fail("bounds");
    if (size > SAVE_DELTA_MAX_MANIFEST) return fail("oversize");

    DeltaByteReader r{ data, size, 0, true };
    char magic[8] = {};
    if (!r.Raw(magic, 8)) return fail("truncated");
    if (memcmp(magic, kManifestMagic, 8) != 0) return fail("bad_magic");
    const uint32_t blkSize = r.U32();
    const uint32_t fileCount = r.U32();
    if (!r.ok) return fail("truncated");
    if (blkSize < 4096u || blkSize > 1048576u) return fail("bad_blksize");
    if (fileCount > kMaxManifestFiles) return fail("bounds");
    if (static_cast<size_t>(fileCount) > (r.size - r.pos) / kMinManifestEntryBytes) return fail("truncated");

    outManifest->blockSize = blkSize;
    outManifest->files.reserve(fileCount);
    for (uint32_t i = 0; i < fileCount; ++i) {
        const uint16_t pathLen = r.U16();
        if (!r.ok) return fail("truncated");
        if (pathLen == 0 || pathLen > 240u) return fail("path");
        if (pathLen > (r.size - r.pos)) return fail("truncated");
        SaveDeltaFileEntry fe;
        fe.relPath.resize(pathLen);
        if (!r.Raw(&fe.relPath[0], pathLen)) return fail("truncated");
        if (!IsSafeRelativeSavePath(fe.relPath)) return fail("path");
        fe.size = r.U64();
        fe.crc32 = r.U32();
        fe.fnv64 = r.U64();
        const uint32_t nBlk = r.U32();
        if (!r.ok) return fail("truncated");
        if (nBlk > kMaxFileBlocks) return fail("bounds");
        if (nBlk > 0) {
            if (fe.size == 0 || ComputeExpectedBlockCount(fe.size, blkSize) != static_cast<uint64_t>(nBlk)) {
                return fail("nblk_mismatch");
            }
            const size_t hashBytes = static_cast<size_t>(nBlk) * sizeof(uint64_t);
            if (hashBytes > (r.size - r.pos)) return fail("truncated");
            fe.blockHashes.resize(nBlk);
            if (!r.Raw(fe.blockHashes.data(), hashBytes)) return fail("truncated");
        }
        outManifest->files.push_back(std::move(fe));
    }
    if (!r.ok) return fail("truncated");
    if (r.pos != r.size) return fail("bounds");
    return true;
}

static void AppendMergedRun(std::vector<DeltaPatchRun>& runs, uint8_t source, uint64_t offset, uint32_t length)
{
    if (length == 0) return;
    if (!runs.empty()) {
        DeltaPatchRun& back = runs.back();
        const uint64_t mergedLen = static_cast<uint64_t>(back.length) + static_cast<uint64_t>(length);
        if (back.source == source && (back.offset + back.length) == offset && mergedLen <= 0x7FFFFFFFULL) {
            back.length = static_cast<uint32_t>(mergedLen);
            return;
        }
    }
    runs.push_back(DeltaPatchRun{ source, offset, length });
}

static bool RollbackBlockStream(FILE* blockStreamFile, uint64_t startStreamPos)
{
    if (!blockStreamFile || startStreamPos > static_cast<uint64_t>(INT64_MAX)) return false;
    if (fflush(blockStreamFile) != 0) return false;
    const int fd = _fileno(blockStreamFile);
    if (fd < 0) return false;
    if (_chsize_s(fd, static_cast<__int64>(startStreamPos)) != 0) return false;
    return _fseeki64(blockStreamFile, static_cast<__int64>(startStreamPos), SEEK_SET) == 0;
}

static bool CanAttemptBlockPatch(const std::string& relPath,
                                 const SaveDeltaFileEntry& baseEntry, uint64_t expectedFileSize,
                                 uint32_t blockSize, uint64_t* outExpectedBlocks,
                                 uint64_t* outMaxChanged, bool* outPreGrowthAbort)
{
    if (outPreGrowthAbort != nullptr) *outPreGrowthAbort = false;
    if (baseEntry.blockHashes.empty() || baseEntry.size == 0 || expectedFileSize == 0 ||
        expectedFileSize > static_cast<uint64_t>(INT64_MAX) || blockSize == 0) {
        return false;
    }
    if (ComputeExpectedBlockCount(baseEntry.size, blockSize) != static_cast<uint64_t>(baseEntry.blockHashes.size())) {
        return false;
    }
    const uint64_t expectedBlocks = ComputeExpectedBlockCount(expectedFileSize, blockSize);
    const uint64_t maxChanged = MaxChangedBlocksAllowed(expectedBlocks);
    const uint64_t maxMatches = std::min<uint64_t>(
        expectedBlocks, static_cast<uint64_t>(baseEntry.blockHashes.size()));
    const uint64_t minChanged = expectedBlocks - maxMatches;
    if (minChanged > maxChanged) {
        if (outPreGrowthAbort != nullptr) *outPreGrowthAbort = true;
        Logf("republicmp  [SAVE_DELTA] abort_file file=[%s] reason=pre_growth_80pct changed=%llu/%llu maxChanged=%llu fatal=0",
             relPath.c_str(),
             static_cast<unsigned long long>(minChanged),
             static_cast<unsigned long long>(expectedBlocks),
             static_cast<unsigned long long>(maxChanged));
        return false;
    }
    *outExpectedBlocks = expectedBlocks;
    *outMaxChanged = maxChanged;
    return true;
}

static bool DoesBlockMatchBase(const SaveDeltaFileEntry& baseEntry, uint32_t blockSize,
                               size_t blkIdx, const uint8_t* data, size_t n)
{
    if (blkIdx >= baseEntry.blockHashes.size()) return false;
    const uint64_t blkStart = static_cast<uint64_t>(blkIdx) * static_cast<uint64_t>(blockSize);
    if (blkStart >= baseEntry.size) return false;
    const bool isLast = (blkIdx + 1u == baseEntry.blockHashes.size());
    const size_t expectedLen = isLast
        ? static_cast<size_t>(baseEntry.size - blkStart)
        : static_cast<size_t>(blockSize);
    return (n == expectedLen) && (ComputeBlockCompositeHash(data, n) == baseEntry.blockHashes[blkIdx]);
}

static bool TryBuildBlockPatchForFile(const fs::path& filePath, const std::string& relPath,
                                      const SaveDeltaFileEntry& baseEntry,
                                      uint64_t expectedFileSize, uint32_t blockSize,
                                      FILE* blockStreamFile, uint64_t* ioBlockStreamOffset,
                                      DeltaRecipeEntry* outRecipe, uint64_t* outReusedBytes,
                                      bool* outFatalIoError, bool* outAborted80,
                                      volatile bool* cancelFlag, bool* outCancelled)
{
    if (outFatalIoError != nullptr) *outFatalIoError = false;
    if (outAborted80 != nullptr) *outAborted80 = false;
    if (outCancelled != nullptr) *outCancelled = false;
    uint64_t expectedTotalBlocks = 0;
    uint64_t maxChangedAllowed = 0;
    bool preGrowthAbort = false;
    if (!blockStreamFile || !ioBlockStreamOffset || !outRecipe ||
        !CanAttemptBlockPatch(relPath, baseEntry, expectedFileSize, blockSize,
                              &expectedTotalBlocks, &maxChangedAllowed, &preGrowthAbort)) {
        if (preGrowthAbort && outAborted80 != nullptr) *outAborted80 = true;
        return false;
    }

    FILE* f = nullptr;
    if (_wfopen_s(&f, filePath.c_str(), L"rb") != 0 || !f) return false;
    ConfigureLargeStdioBuf(f);

    std::vector<uint8_t> buf(blockSize);
    std::vector<DeltaPatchRun> runs;
    uint64_t changedCount = 0;
    uint64_t totalBlocks = 0;
    uint64_t reusedBytes = 0;
    uint64_t fileOffset = 0;
    const uint64_t startStreamPos = *ioBlockStreamOffset;
    uint64_t localStreamPos = startStreamPos;
    bool abortedEarly = false;
    bool writeErr = false;
    bool cancelled = false;
    const char* abortReason = nullptr;

    for (;;) {
        if (IsDeltaCancelled(cancelFlag)) {
            cancelled = true;
            break;
        }
        const size_t n = fread(buf.data(), 1, blockSize, f);
        if (n == 0) break;
        const size_t blkIdx = static_cast<size_t>(totalBlocks);
        if (DoesBlockMatchBase(baseEntry, blockSize, blkIdx, buf.data(), n)) {
            AppendMergedRun(runs, DELTA_SRC_BASE, fileOffset, static_cast<uint32_t>(n));
            reusedBytes += static_cast<uint64_t>(n);
        } else {
            ++changedCount;
            if (changedCount > maxChangedAllowed) {
                abortedEarly = true;
                abortReason = "exceeded_80pct";
                if (outAborted80 != nullptr) *outAborted80 = true;
                break;
            }
            if (localStreamPos > static_cast<uint64_t>(INT64_MAX) - static_cast<uint64_t>(n)) {
                abortedEarly = true;
                abortReason = "int64_cap";
                break;
            }
            if (g_testBlockWriteFailOnce.exchange(false, std::memory_order_acq_rel)) {
                const size_t partial = std::min<size_t>(n, 17u);
                (void)fwrite(buf.data(), 1, partial, blockStreamFile);
                writeErr = true;
                abortReason = "write_err";
                break;
            }
            if (fwrite(buf.data(), 1, n, blockStreamFile) != n) {
                writeErr = true;
                abortReason = "write_err";
                break;
            }
            AppendMergedRun(runs, DELTA_SRC_BLOCK_STREAM, localStreamPos, static_cast<uint32_t>(n));
            localStreamPos += static_cast<uint64_t>(n);
        }
        if (runs.size() > kMaxFileBlocks) {
            abortedEarly = true;
            abortReason = "max_runs";
            break;
        }
        fileOffset += static_cast<uint64_t>(n);
        ++totalBlocks;
    }
    const bool readErr = !cancelled && (ferror(f) != 0);
    fclose(f);
    if (readErr && !abortReason) abortReason = "read_err";

    const bool ok = !cancelled && !abortedEarly && !readErr && !writeErr &&
                    totalBlocks == expectedTotalBlocks && fileOffset == expectedFileSize &&
                    reusedBytes > 0 && changedCount <= maxChangedAllowed &&
                    !runs.empty() && runs.size() <= kMaxFileBlocks;
    if (!ok) {
        const bool needRollback = (localStreamPos != startStreamPos) || writeErr;
        bool rollbackFailed = false;
        if (needRollback && !RollbackBlockStream(blockStreamFile, startStreamPos)) {
            rollbackFailed = true;
            if (outFatalIoError != nullptr) *outFatalIoError = true;
        }
        if (writeErr && outFatalIoError != nullptr) {
            *outFatalIoError = true;
        }
        if (cancelled) {
            if (outCancelled != nullptr) *outCancelled = true;
        } else {
            const char* logReason = rollbackFailed ? "rollback_fail"
                                  : (abortReason ? abortReason : "exceeded_80pct");
            const bool isFatal = rollbackFailed || writeErr;
            Logf("republicmp  [SAVE_DELTA] abort_file file=[%s] reason=%s changed=%llu/%llu maxChanged=%llu fatal=%d",
                 relPath.c_str(), logReason,
                 static_cast<unsigned long long>(changedCount),
                 static_cast<unsigned long long>(expectedTotalBlocks),
                 static_cast<unsigned long long>(maxChangedAllowed),
                 isFatal ? 1 : 0);
        }
        return false;
    }

    *ioBlockStreamOffset = localStreamPos;
    outRecipe->op = DELTA_OP_PATCH_BLOCKS;
    outRecipe->runs = std::move(runs);
    if (outReusedBytes) *outReusedBytes = reusedBytes;
    return true;
}

static std::vector<uint8_t> SerializeRecipe(uint32_t blockSize, const std::vector<DeltaRecipeEntry>& entries)
{
    DeltaByteWriter w;
    w.Raw(kRecipeMagic, 8);
    w.U32(blockSize);
    w.U32(static_cast<uint32_t>(entries.size()));
    for (const DeltaRecipeEntry& e : entries) {
        w.U8(e.op);
        const uint16_t pathLen = static_cast<uint16_t>(e.relPath.size());
        w.U16(pathLen);
        w.Raw(e.relPath.data(), pathLen);
        w.U64(e.expectedSize);
        w.U32(e.expectedCrc32);
        w.U64(e.expectedFnv64);
        if (e.op == DELTA_OP_PATCH_BLOCKS) {
            w.U32(static_cast<uint32_t>(e.runs.size()));
            for (const DeltaPatchRun& run : e.runs) {
                w.U8(run.source);
                w.U64(run.offset);
                w.U32(run.length);
            }
        }
    }
    return w.buf;
}

static bool ParseRecipeRuns(DeltaByteReader& r, uint64_t expectedSize, std::vector<DeltaPatchRun>& outRuns)
{
    const uint32_t nRuns = r.U32();
    if (!r.ok || nRuns == 0 || nRuns > kMaxFileBlocks) return false;
    if (static_cast<size_t>(nRuns) * kSerializedRunBytes > (r.size - r.pos)) return false;

    outRuns.resize(nRuns);
    uint64_t runSum = 0;
    for (uint32_t j = 0; j < nRuns; ++j) {
        outRuns[j].source = r.U8();
        outRuns[j].offset = r.U64();
        outRuns[j].length = r.U32();
        if (!r.ok || outRuns[j].source > DELTA_SRC_BLOCK_STREAM || outRuns[j].length == 0) {
            return false;
        }
        const uint64_t runLen = static_cast<uint64_t>(outRuns[j].length);
        if (outRuns[j].offset > static_cast<uint64_t>(INT64_MAX) - runLen) return false;
        if (runLen > expectedSize - runSum) return false;
        runSum += runLen;
    }
    return runSum == expectedSize;
}

static bool ParseRecipe(const uint8_t* data, size_t size, std::vector<DeltaRecipeEntry>& outEntries)
{
    outEntries.clear();
    auto fail = [](const char* reason) -> bool {
        Logf("republicmp  [SAVE_DELTA] recipe_parse_fail reason=%s", reason);
        return false;
    };
    DeltaByteReader r{ data, size, 0, true };
    char magic[8] = {};
    if (!r.Raw(magic, 8) || memcmp(magic, kRecipeMagic, 8) != 0) return fail("bad_magic");
    const uint32_t blkSize = r.U32();
    const uint32_t count = r.U32();
    if (!r.ok || blkSize < 4096u || blkSize > 1048576u || count == 0 || count > kMaxManifestFiles) {
        return fail("bad_header");
    }
    if (static_cast<size_t>(count) > (r.size - r.pos) / kMinRecipeEntryBytes) return fail("truncated");

    outEntries.reserve(count);
    std::unordered_set<std::string> seenLower;
    seenLower.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        DeltaRecipeEntry e;
        e.op = r.U8();
        const uint16_t pathLen = r.U16();
        if (!r.ok || e.op > DELTA_OP_PATCH_BLOCKS || pathLen == 0 || pathLen > 240u || pathLen > (r.size - r.pos)) {
            return fail("bad_entry");
        }
        e.relPath.resize(pathLen);
        if (!r.Raw(&e.relPath[0], pathLen) || !IsSafeRelativeSavePath(e.relPath)) return fail("bad_path");
        if (!seenLower.insert(AsciiLower(e.relPath)).second) {
            Logf("republicmp  [SAVE_DELTA] recipe_parse_fail reason=duplicate_path file=[%s]", e.relPath.c_str());
            return false;
        }
        e.expectedSize = r.U64();
        e.expectedCrc32 = r.U32();
        e.expectedFnv64 = r.U64();
        if (!r.ok) return fail("truncated");
        if (e.op == DELTA_OP_PATCH_BLOCKS && !ParseRecipeRuns(r, e.expectedSize, e.runs)) {
            return fail("bad_runs");
        }
        outEntries.push_back(std::move(e));
    }
    if (!r.ok || r.pos != r.size) return fail("trailing");
    return true;
}

static void CountDirectoryStats(const fs::path& root, uint64_t* outRawBytes, uint32_t* outFileCount)
{
    uint64_t raw = 0;
    uint32_t count = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code fEc;
        if (it->is_regular_file(fEc) && !fEc) {
            const uintmax_t sz = it->file_size(fEc);
            if (!fEc) raw += static_cast<uint64_t>(sz);
            ++count;
        }
    }
    if (outRawBytes) *outRawBytes = raw;
    if (outFileCount) *outFileCount = count;
}

static bool PackColdFallback(const char* srcDir, const char* outZipPath, const char* reason,
                             ULONGLONG startTick, SaveDeltaStats* outStats,
                             ZipProgressFn onProgress, void* userData,
                             volatile bool* cancelFlag)
{
    if (IsDeltaCancelled(cancelFlag)) {
        if (outStats) {
            outStats->elapsedMs = GetTickCount64() - startTick;
            outStats->reason = "cancelled";
        }
        return false;
    }
    const bool ok = ZipSaveDirectory(srcDir, outZipPath, onProgress, userData);
    if (ok && IsDeltaCancelled(cancelFlag)) {
        RemoveFileQuiet(fs::path(outZipPath));
        if (outStats) {
            outStats->elapsedMs = GetTickCount64() - startTick;
            outStats->reason = "cancelled";
        }
        return false;
    }
    if (ok) {
        SaveDeltaStats stats = {};
        CountDirectoryStats(fs::path(srcDir), &stats.rawBytes, &stats.totalFiles);
        stats.fullFiles = stats.totalFiles;
        stats.archiveBytes = GetFileSizeOrZero(fs::path(outZipPath));
        stats.elapsedMs = GetTickCount64() - startTick;
        stats.reason = reason ? reason : "cold_join";
        if (outStats) *outStats = stats;
        Logf("republicmp  [SAVE_DELTA] used=0 deltaBytes=%llu rawBytes=%llu skippedFiles=0 patchedFiles=0 fullFiles=%u reusedBytes=0 aborts80=0 blkStream=0 packMs=%llu reason=%s",
             static_cast<unsigned long long>(stats.archiveBytes),
             static_cast<unsigned long long>(stats.rawBytes),
             stats.fullFiles,
             static_cast<unsigned long long>(stats.elapsedMs),
             stats.reason.c_str());
    }
    return ok;
}

static bool PackOneDeltaFile(mz_zip_archive* zip, FILE* blocksFile, uint64_t* ioBlockStreamOffset,
                             uint32_t blockSize, const fs::path& fullPath, const std::string& relPath,
                             const std::unordered_map<std::string, const SaveDeltaFileEntry*>& baseMap,
                             DeltaRecipeEntry* outRecipe, SaveDeltaStats* ioStats,
                             volatile bool* cancelFlag, bool* outCancelled)
{
    if (outCancelled != nullptr) *outCancelled = false;
    outRecipe->relPath = relPath;
    if (!HashSingleFile(fullPath, blockSize, false,
                        &outRecipe->expectedSize, &outRecipe->expectedCrc32, &outRecipe->expectedFnv64,
                        nullptr, cancelFlag, outCancelled)) {
        if (outCancelled == nullptr || !*outCancelled) {
            Logf("republicmp  [SAVE_DELTA] pack_error hash failed for [%s]", relPath.c_str());
        }
        return false;
    }
    ioStats->rawBytes += outRecipe->expectedSize;

    const auto it = baseMap.find(relPath);
    const SaveDeltaFileEntry* baseEntry = (it != baseMap.end()) ? it->second : nullptr;
    if (baseEntry && baseEntry->size == outRecipe->expectedSize &&
        baseEntry->crc32 == outRecipe->expectedCrc32 && baseEntry->fnv64 == outRecipe->expectedFnv64) {
        outRecipe->op = DELTA_OP_COPY_FULL;
        ioStats->reusedBytes += outRecipe->expectedSize;
        ++ioStats->skippedFiles;
        return true;
    }

    uint64_t reusedInFile = 0;
    bool fatalIoErr = false;
    bool aborted80 = false;
    bool patchCancelled = false;
    if (baseEntry && outRecipe->expectedSize >= SAVE_DELTA_BLOCK_THRESHOLD &&
        TryBuildBlockPatchForFile(fullPath, relPath, *baseEntry, outRecipe->expectedSize, blockSize,
                                  blocksFile, ioBlockStreamOffset, outRecipe, &reusedInFile,
                                  &fatalIoErr, &aborted80, cancelFlag, &patchCancelled)) {
        ioStats->reusedBytes += reusedInFile;
        ++ioStats->patchedFiles;
        return true;
    }
    if (aborted80) ++ioStats->aborts80;
    if (patchCancelled) {
        if (outCancelled != nullptr) *outCancelled = true;
        return false;
    }
    if (fatalIoErr) return false;
    if (IsDeltaCancelled(cancelFlag)) {
        if (outCancelled != nullptr) *outCancelled = true;
        return false;
    }

    outRecipe->op = DELTA_OP_FULL_FROM_ZIP;
    const std::string fullPathUtf8 = DeltaPathToUtf8(fullPath);
    if (!mz_zip_writer_add_file(zip, relPath.c_str(), fullPathUtf8.c_str(),
                                nullptr, 0, MZ_BEST_SPEED)) {
        Logf("republicmp  [SAVE_DELTA] pack_error mz_zip_writer_add_file failed for [%s]", relPath.c_str());
        return false;
    }
    ++ioStats->fullFiles;
    return true;
}

bool SaveDelta_PackZip(const char* srcDir, const SaveDeltaManifest* clientManifest,
                       const char* outZipPath, SaveDeltaStats* outStats,
                       ZipProgressFn onProgress, void* userData,
                       volatile bool* cancelFlag)
{
    const ULONGLONG startTick = GetTickCount64();
    SaveDeltaStats stats = {};
    if (outStats) *outStats = stats;
    if (!srcDir || !srcDir[0] || !outZipPath || !outZipPath[0]) return false;
    if (IsDeltaCancelled(cancelFlag)) return false;

    if (!clientManifest || clientManifest->files.empty() ||
        clientManifest->blockSize < 4096u || clientManifest->blockSize > 1048576u) {
        return PackColdFallback(srcDir, outZipPath, "cold_join", startTick,
                                outStats, onProgress, userData, cancelFlag);
    }

    const fs::path srcRoot(srcDir);
    std::vector<std::pair<fs::path, std::string>> files;
    bool collectCancelled = false;
    const char* collectReject = "none";
    if (!CollectSortedSaveFiles(srcRoot, files, true, cancelFlag, &collectCancelled, &collectReject) || files.empty()) {
        if (collectCancelled) return false;
        Logf("republicmp  [SAVE_DELTA] strict file collection fallback (cause=%s, files=%zu)",
             collectReject, files.size());
        return PackColdFallback(srcDir, outZipPath, "collect_fallback", startTick,
                                outStats, onProgress, userData, cancelFlag);
    }

    std::unordered_map<std::string, const SaveDeltaFileEntry*> baseMap;
    baseMap.reserve(clientManifest->files.size());
    for (const SaveDeltaFileEntry& fe : clientManifest->files) {
        baseMap[fe.relPath] = &fe;
    }

    const fs::path outZipFs(outZipPath);
    fs::path tmpBlocksFs = outZipFs;
    tmpBlocksFs += L".blocks.tmp";
    FILE* blocksFile = nullptr;
    if (_wfopen_s(&blocksFile, tmpBlocksFs.c_str(), L"wb") != 0 || !blocksFile) {
        Logf("republicmp  [SAVE_DELTA] couldn't open temp blocks file -> tmp_fallback");
        return PackColdFallback(srcDir, outZipPath, "tmp_fallback", startTick,
                                outStats, onProgress, userData, cancelFlag);
    }
    ConfigureLargeStdioBuf(blocksFile);

    RemoveFileQuiet(outZipFs);
    mz_zip_archive zip;
    memset(&zip, 0, sizeof(zip));
    const std::string outZipUtf8 = DeltaPathToUtf8(outZipFs);
    if (!mz_zip_writer_init_file_v2(&zip, outZipUtf8.c_str(), 0, MZ_ZIP_FLAG_WRITE_ZIP64)) {
        Logf("republicmp  [SAVE_DELTA] pack_error mz_zip_writer_init_file_v2 failed for [%s]", outZipPath);
        fclose(blocksFile);
        RemoveFileQuiet(tmpBlocksFs);
        return false;
    }

    std::vector<DeltaRecipeEntry> recipe;
    recipe.reserve(files.size());
    const uint64_t initialBlockStreamOffset = g_testInitBlockStreamOffset.exchange(0ULL, std::memory_order_acq_rel);
    uint64_t blockStreamOffset = initialBlockStreamOffset;
    const size_t totalFiles = files.size();
    stats.totalFiles = static_cast<uint32_t>(totalFiles);

    for (size_t i = 0; i < totalFiles; ++i) {
        DeltaRecipeEntry re;
        bool fileCancelled = false;
        if (IsDeltaCancelled(cancelFlag) ||
            !PackOneDeltaFile(&zip, blocksFile, &blockStreamOffset, clientManifest->blockSize,
                              files[i].first, files[i].second, baseMap, &re, &stats,
                              cancelFlag, &fileCancelled)) {
            mz_zip_writer_end(&zip);
            fclose(blocksFile);
            RemoveFileQuiet(tmpBlocksFs);
            RemoveFileQuiet(outZipFs);
            if (outStats && (fileCancelled || IsDeltaCancelled(cancelFlag))) {
                stats.elapsedMs = GetTickCount64() - startTick;
                stats.reason = "cancelled";
                *outStats = stats;
            }
            return false;
        }
        recipe.push_back(std::move(re));
        if (onProgress) onProgress(i + 1u, totalFiles, userData);
    }

    const bool blocksClosedOk = (fclose(blocksFile) == 0);
    if (!blocksClosedOk) {
        Logf("republicmp  [SAVE_DELTA] pack_error fclose(blocksFile) failed");
        mz_zip_writer_end(&zip);
        RemoveFileQuiet(tmpBlocksFs);
        RemoveFileQuiet(outZipFs);
        return false;
    }

    const uint64_t writtenBlockBytes =
        (blockStreamOffset > initialBlockStreamOffset)
            ? (blockStreamOffset - initialBlockStreamOffset)
            : 0ULL;
    const bool zeroReuse = (stats.skippedFiles == 0u && stats.patchedFiles == 0u);
    bool zipOk = true;
    if (!zeroReuse && writtenBlockBytes > 0ULL) {
        const std::string tmpBlocksUtf8 = DeltaPathToUtf8(tmpBlocksFs);
        zipOk = (mz_zip_writer_add_file(&zip, kDeltaBlocksEntry, tmpBlocksUtf8.c_str(),
                                        nullptr, 0, MZ_BEST_SPEED) != 0);
        if (!zipOk) {
            Logf("republicmp  [SAVE_DELTA] pack_error mz_zip_writer_add_file(%s) failed", kDeltaBlocksEntry);
        }
    }
    RemoveFileQuiet(tmpBlocksFs);

    if (zipOk && !zeroReuse) {
        const std::vector<uint8_t> recipeBytes = SerializeRecipe(clientManifest->blockSize, recipe);
        const uint64_t recipeCap = EffectiveMaxRecipeBytes();
        if (static_cast<uint64_t>(recipeBytes.size()) > recipeCap) {
            mz_zip_writer_end(&zip);
            RemoveFileQuiet(outZipFs);
            Logf("republicmp  [SAVE_DELTA] recipe size %zu exceeds cap %llu -> recipe_cap fallback",
                 recipeBytes.size(), static_cast<unsigned long long>(recipeCap));
            return PackColdFallback(srcDir, outZipPath, "recipe_cap", startTick,
                                    outStats, onProgress, userData, cancelFlag);
        }
        zipOk = (mz_zip_writer_add_mem(&zip, kDeltaRecipeEntry, recipeBytes.data(),
                                       recipeBytes.size(), MZ_BEST_SPEED) != 0);
        if (!zipOk) {
            Logf("republicmp  [SAVE_DELTA] pack_error mz_zip_writer_add_mem(%s) failed", kDeltaRecipeEntry);
        }
    }
    if (zipOk) {
        zipOk = (mz_zip_writer_finalize_archive(&zip) != 0);
        if (!zipOk) Logf("republicmp  [SAVE_DELTA] pack_error mz_zip_writer_finalize_archive failed");
    }
    mz_zip_writer_end(&zip);
    if (!zipOk) {
        RemoveFileQuiet(outZipFs);
        return false;
    }

    stats.archiveBytes = GetFileSizeOrZero(outZipFs);
    stats.usedDelta = !zeroReuse;
    stats.blockStreamBytes = zeroReuse ? 0ULL : writtenBlockBytes;
    stats.elapsedMs = GetTickCount64() - startTick;
    stats.reason = zeroReuse ? "zero_reuse" : "delta";
    if (outStats) *outStats = stats;

    Logf("republicmp  [SAVE_DELTA] used=%d deltaBytes=%llu rawBytes=%llu skippedFiles=%u patchedFiles=%u fullFiles=%u reusedBytes=%llu aborts80=%u blkStream=%llu packMs=%llu reason=%s",
         stats.usedDelta ? 1 : 0,
         static_cast<unsigned long long>(stats.archiveBytes),
         static_cast<unsigned long long>(stats.rawBytes),
         stats.skippedFiles, stats.patchedFiles, stats.fullFiles,
         static_cast<unsigned long long>(stats.reusedBytes),
         stats.aborts80,
         static_cast<unsigned long long>(stats.blockStreamBytes),
         static_cast<unsigned long long>(stats.elapsedMs),
         stats.reason.c_str());
    return true;
}

static bool CopyStreamSliceAndHash(FILE* src, uint64_t srcOffset, uint32_t length, FILE* dst,
                                   std::vector<uint8_t>& buf,
                                   uint64_t* ioTotal, uint32_t* ioCrc, uint64_t* ioFnv,
                                   volatile bool* cancelFlag, bool* outCancelled)
{
    if (!src || !dst || buf.empty()) return false;
    if (_fseeki64(src, static_cast<__int64>(srcOffset), SEEK_SET) != 0) return false;
    uint32_t remaining = length;
    while (remaining > 0) {
        if (IsDeltaCancelled(cancelFlag)) {
            if (outCancelled != nullptr) *outCancelled = true;
            return false;
        }
        const size_t chunk = std::min<size_t>(buf.size(), remaining);
        if (fread(buf.data(), 1, chunk, src) != chunk) return false;
        if (fwrite(buf.data(), 1, chunk, dst) != chunk) return false;
        *ioTotal += static_cast<uint64_t>(chunk);
        *ioCrc = static_cast<uint32_t>(mz_crc32(*ioCrc, buf.data(), chunk));
        *ioFnv = UpdateFnv64(*ioFnv, buf.data(), chunk);
        remaining -= static_cast<uint32_t>(chunk);
    }
    return true;
}

static bool ExtractAndParseRecipe(mz_zip_archive* zip, mz_uint recipeIdx,
                                  std::vector<DeltaRecipeEntry>& outRecipe)
{
    const uint64_t recipeCap = EffectiveMaxRecipeBytes();
    mz_zip_archive_file_stat recipeStat = {};
    if (!mz_zip_reader_file_stat(zip, recipeIdx, &recipeStat) ||
        recipeStat.m_uncomp_size == 0 || recipeStat.m_uncomp_size > recipeCap) {
        Logf("republicmp  [SAVE_DELTA] recipe_extract_fail reason=stat_cap size=%llu cap=%llu",
             static_cast<unsigned long long>(recipeStat.m_uncomp_size),
             static_cast<unsigned long long>(recipeCap));
        return false;
    }
    size_t recipeSize = 0;
    void* recipeMem = mz_zip_reader_extract_to_heap(zip, recipeIdx, &recipeSize, 0);
    if (!recipeMem || recipeSize == 0 || static_cast<uint64_t>(recipeSize) > recipeCap) {
        Logf("republicmp  [SAVE_DELTA] recipe_extract_fail reason=extract_heap size=%zu cap=%llu",
             recipeSize, static_cast<unsigned long long>(recipeCap));
        if (recipeMem) mz_free(recipeMem);
        return false;
    }
    const bool parsedOk = ParseRecipe(static_cast<const uint8_t*>(recipeMem), recipeSize, outRecipe);
    mz_free(recipeMem);
    return parsedOk;
}

static void LogDeltaVerifyFail(const DeltaRecipeEntry& e, bool ioErr,
                               uint64_t gotSize, uint32_t gotCrc, uint64_t gotFnv)
{
    Logf("republicmp  [SAVE_DELTA] verify_fail file=[%s] op=%u ioErr=%d size=%llu/%llu crc=%08X/%08X fnv=%016llX/%016llX",
         e.relPath.c_str(),
         static_cast<unsigned>(e.op),
         ioErr ? 1 : 0,
         static_cast<unsigned long long>(gotSize),
         static_cast<unsigned long long>(e.expectedSize),
         gotCrc, e.expectedCrc32,
         static_cast<unsigned long long>(gotFnv),
         static_cast<unsigned long long>(e.expectedFnv64));
}

static bool ReconstructOneDeltaFile(mz_zip_archive* zip, FILE* blocksFile,
                                    const fs::path& baseRoot, const fs::path& destRoot,
                                    const DeltaRecipeEntry& e, std::vector<uint8_t>& scratchBuf,
                                    volatile bool* cancelFlag, bool* outCancelled)
{
    if (outCancelled != nullptr) *outCancelled = false;
    if (IsDeltaCancelled(cancelFlag)) {
        if (outCancelled != nullptr) *outCancelled = true;
        return false;
    }
    const fs::path relFs = DeltaUtf8ToPath(e.relPath);
    const fs::path dstPath = destRoot / relFs;
    std::error_code ec;
    fs::create_directories(dstPath.parent_path(), ec);

    if (e.op == DELTA_OP_FULL_FROM_ZIP) {
        const int fileIdx = mz_zip_reader_locate_file(zip, e.relPath.c_str(), nullptr, 0);
        if (fileIdx < 0) {
            LogDeltaVerifyFail(e, true, 0ULL, 0u, 0ULL);
            return false;
        }
        mz_zip_archive_file_stat st = {};
        if (!mz_zip_reader_file_stat(zip, static_cast<mz_uint>(fileIdx), &st) ||
            st.m_uncomp_size != e.expectedSize) {
            LogDeltaVerifyFail(e, true, st.m_uncomp_size, 0u, 0ULL);
            return false;
        }
        const std::string dstPathUtf8 = DeltaPathToUtf8(dstPath);
        if (!mz_zip_reader_extract_to_file(zip, static_cast<mz_uint>(fileIdx), dstPathUtf8.c_str(), 0)) {
            LogDeltaVerifyFail(e, true, 0ULL, 0u, 0ULL);
            return false;
        }
        uint64_t sz = 0, fnv = 0;
        uint32_t crc = 0;
        bool hashCancelled = false;
        const bool hashOk = HashSingleFile(dstPath, SAVE_DELTA_BLOCK_SIZE, false,
                                           &sz, &crc, &fnv, nullptr, cancelFlag, &hashCancelled);
        if (hashCancelled) {
            if (outCancelled != nullptr) *outCancelled = true;
            return false;
        }
        if (!hashOk || sz != e.expectedSize || crc != e.expectedCrc32 || fnv != e.expectedFnv64) {
            LogDeltaVerifyFail(e, !hashOk, sz, crc, fnv);
            return false;
        }
        return true;
    }

    if (baseRoot.empty()) {
        LogDeltaVerifyFail(e, true, 0ULL, 0u, 0ULL);
        return false;
    }
    const fs::path srcBasePath = baseRoot / relFs;
    if (e.op == DELTA_OP_COPY_FULL) {
        std::error_code szEc;
        const uintmax_t baseSz = fs::file_size(srcBasePath, szEc);
        if (szEc || baseSz != e.expectedSize) {
            LogDeltaVerifyFail(e, true, szEc ? 0ULL : static_cast<uint64_t>(baseSz), 0u, 0ULL);
            return false;
        }
    }

    FILE* srcBase = nullptr;
    if (_wfopen_s(&srcBase, srcBasePath.c_str(), L"rb") != 0 || !srcBase) {
        LogDeltaVerifyFail(e, true, 0ULL, 0u, 0ULL);
        return false;
    }
    ConfigureLargeStdioBuf(srcBase);

    FILE* dst = nullptr;
    if (_wfopen_s(&dst, dstPath.c_str(), L"wb") != 0 || !dst) {
        fclose(srcBase);
        LogDeltaVerifyFail(e, true, 0ULL, 0u, 0ULL);
        return false;
    }
    ConfigureLargeStdioBuf(dst);

    uint64_t total = 0;
    uint32_t crc = MZ_CRC32_INIT;
    uint64_t fnv = kFnv64OffsetBasis;
    bool ok = true;
    bool cancelled = false;

    if (e.op == DELTA_OP_COPY_FULL) {
        for (;;) {
            if (IsDeltaCancelled(cancelFlag)) { cancelled = true; ok = false; break; }
            const size_t n = fread(scratchBuf.data(), 1, scratchBuf.size(), srcBase);
            if (n == 0) break;
            if (fwrite(scratchBuf.data(), 1, n, dst) != n) { ok = false; break; }
            total += static_cast<uint64_t>(n);
            crc = static_cast<uint32_t>(mz_crc32(crc, scratchBuf.data(), n));
            fnv = UpdateFnv64(fnv, scratchBuf.data(), n);
        }
        if (!cancelled && ferror(srcBase) != 0) ok = false;
    } else {
        for (const DeltaPatchRun& run : e.runs) {
            FILE* chosen = (run.source == DELTA_SRC_BASE) ? srcBase : blocksFile;
            if (!CopyStreamSliceAndHash(chosen, run.offset, run.length, dst, scratchBuf,
                                        &total, &crc, &fnv, cancelFlag, &cancelled)) {
                ok = false;
                break;
            }
        }
    }

    fclose(srcBase);
    if (fclose(dst) != 0) ok = false;
    if (cancelled) {
        if (outCancelled != nullptr) *outCancelled = true;
        return false;
    }
    if (!ok || total != e.expectedSize || crc != e.expectedCrc32 || fnv != e.expectedFnv64) {
        LogDeltaVerifyFail(e, !ok, total, crc, fnv);
        return false;
    }
    return true;
}

static bool IsSameDirectoryPath(const fs::path& baseRoot, const fs::path& destRoot)
{
    if (baseRoot.empty() || destRoot.empty()) return false;
    std::error_code ec1;
    std::error_code ec2;
    if (fs::exists(baseRoot, ec1) && !ec1 && fs::exists(destRoot, ec2) && !ec2) {
        std::error_code eqEc;
        if (fs::equivalent(baseRoot, destRoot, eqEc) && !eqEc) return true;
    }
    std::error_code c1;
    std::error_code c2;
    const fs::path normBase = fs::weakly_canonical(baseRoot, c1);
    const fs::path normDest = fs::weakly_canonical(destRoot, c2);
    return !c1 && !c2 && normBase == normDest;
}

static void SumZipUncompressedStats(mz_zip_archive* zip, uint64_t* outRawBytes, uint32_t* outFileCount)
{
    uint64_t raw = 0;
    uint32_t count = 0;
    const mz_uint n = mz_zip_reader_get_num_files(zip);
    for (mz_uint i = 0; i < n; ++i) {
        if (mz_zip_reader_is_file_a_directory(zip, i)) continue;
        mz_zip_archive_file_stat st = {};
        if (mz_zip_reader_file_stat(zip, i, &st)) {
            raw += st.m_uncomp_size;
            ++count;
        }
    }
    if (outRawBytes) *outRawBytes = raw;
    if (outFileCount) *outFileCount = count;
}

static void ScanRecipeBlocksRequirement(const std::vector<DeltaRecipeEntry>& recipe,
                                        bool* outNeedsBlocks, uint64_t* outMaxBlockEnd)
{
    bool needsBlocks = false;
    uint64_t maxEnd = 0;
    for (const DeltaRecipeEntry& e : recipe) {
        if (e.op != DELTA_OP_PATCH_BLOCKS) continue;
        for (const DeltaPatchRun& r : e.runs) {
            if (r.source == DELTA_SRC_BLOCK_STREAM) {
                needsBlocks = true;
                const uint64_t endPos = r.offset + static_cast<uint64_t>(r.length);
                if (endPos > maxEnd) maxEnd = endPos;
            }
        }
    }
    if (outNeedsBlocks) *outNeedsBlocks = needsBlocks;
    if (outMaxBlockEnd) *outMaxBlockEnd = maxEnd;
}

static bool OpenValidatedBlocksStream(mz_zip_archive* zip, const fs::path& tmpBlocksFs,
                                      bool needsBlocks, uint64_t maxBlockEnd,
                                      FILE** outBlocksFile, const char** outErrCode)
{
    *outBlocksFile = nullptr;
    if (outErrCode != nullptr) *outErrCode = "none";
    if (!needsBlocks) return true;

    const int blocksIdx = mz_zip_reader_locate_file(zip, kDeltaBlocksEntry, nullptr, 0);
    if (blocksIdx < 0) {
        Logf("republicmp  [SAVE_DELTA] recipe requires %s (need=%llu bytes) but entry is missing",
             kDeltaBlocksEntry, static_cast<unsigned long long>(maxBlockEnd));
        if (outErrCode != nullptr) *outErrCode = "missing_blocks";
        return false;
    }

    const uint64_t blocksCap = EffectiveMaxBlocksStreamBytes();
    mz_zip_archive_file_stat st = {};
    if (!mz_zip_reader_file_stat(zip, static_cast<mz_uint>(blocksIdx), &st) ||
        st.m_uncomp_size < maxBlockEnd || st.m_uncomp_size > blocksCap) {
        Logf("republicmp  [SAVE_DELTA] rejected %s size=%llu (need>=%llu, cap=%llu)",
             kDeltaBlocksEntry,
             static_cast<unsigned long long>(st.m_uncomp_size),
             static_cast<unsigned long long>(maxBlockEnd),
             static_cast<unsigned long long>(blocksCap));
        if (outErrCode != nullptr) *outErrCode = "blocks_size_cap";
        return false;
    }

    const std::string tmpBlocksUtf8 = DeltaPathToUtf8(tmpBlocksFs);
    FILE* f = nullptr;
    if (!mz_zip_reader_extract_to_file(zip, static_cast<mz_uint>(blocksIdx), tmpBlocksUtf8.c_str(), 0) ||
        _wfopen_s(&f, tmpBlocksFs.c_str(), L"rb") != 0 || !f) {
        Logf("republicmp  [SAVE_DELTA] failed extracting or opening %s", kDeltaBlocksEntry);
        RemoveFileQuiet(tmpBlocksFs);
        if (outErrCode != nullptr) *outErrCode = "reconstruct";
        return false;
    }
    ConfigureLargeStdioBuf(f);
    *outBlocksFile = f;
    return true;
}

bool SaveDelta_ApplyZip(const char* zipPath, const char* baseDir, const char* destDir,
                        SaveDeltaStats* outStats, ZipProgressFn onProgress, void* userData,
                        volatile bool* cancelFlag)
{
    const ULONGLONG startTick = GetTickCount64();
    SaveDeltaStats stats = {};
    if (outStats) *outStats = stats;

    auto finishFail = [&](const char* errCode, const std::string& failFile) -> bool {
        stats.elapsedMs = GetTickCount64() - startTick;
        stats.errorCode = errCode ? errCode : "reconstruct";
        stats.failFile = failFile;
        if (outStats) *outStats = stats;
        Logf("republicmp  [SAVE_DELTA] client applied delta=%d archive=%llu raw=%llu reused=%llu files=%u skipped=%u patched=%u full=%u verified=0 applyMs=%llu err=%s failFile=[%s]",
             stats.usedDelta ? 1 : 0,
             static_cast<unsigned long long>(stats.archiveBytes),
             static_cast<unsigned long long>(stats.rawBytes),
             static_cast<unsigned long long>(stats.reusedBytes),
             stats.totalFiles, stats.skippedFiles, stats.patchedFiles, stats.fullFiles,
             static_cast<unsigned long long>(stats.elapsedMs),
             stats.errorCode.c_str(), stats.failFile.c_str());
        return false;
    };

    if (!zipPath || !zipPath[0] || !destDir || !destDir[0]) {
        return finishFail("open_zip", "");
    }
    if (IsDeltaCancelled(cancelFlag)) {
        return finishFail("cancelled", "");
    }

    const fs::path zipFs(zipPath);
    const std::string zipUtf8 = DeltaPathToUtf8(zipFs);
    stats.archiveBytes = GetFileSizeOrZero(zipFs);

    mz_zip_archive zip;
    memset(&zip, 0, sizeof(zip));
    if (!mz_zip_reader_init_file(&zip, zipUtf8.c_str(), 0)) {
        Logf("republicmp  [SAVE_DELTA] mz_zip_reader_init_file failed for [%s]", zipPath);
        return finishFail("open_zip", "");
    }

    const int recipeIdx = mz_zip_reader_locate_file(&zip, kDeltaRecipeEntry, nullptr, 0);
    if (recipeIdx < 0) {
        uint64_t zipRawBytes = 0;
        uint32_t zipFiles = 0;
        SumZipUncompressedStats(&zip, &zipRawBytes, &zipFiles);
        mz_zip_reader_end(&zip);
        if (IsDeltaCancelled(cancelFlag)) {
            return finishFail("cancelled", "");
        }
        const bool ok = UnzipToDirectory(zipPath, destDir, onProgress, userData);
        if (!ok) {
            return finishFail("reconstruct", "");
        }
        if (IsDeltaCancelled(cancelFlag)) {
            std::error_code rmEc;
            fs::remove_all(fs::path(destDir), rmEc);
            return finishFail("cancelled", "");
        }
        stats.usedDelta = false;
        stats.rawBytes = zipRawBytes;
        stats.totalFiles = zipFiles;
        stats.fullFiles = zipFiles;
        stats.elapsedMs = GetTickCount64() - startTick;
        stats.errorCode = "none";
        if (outStats) *outStats = stats;
        Logf("republicmp  [SAVE_DELTA] client applied delta=0 archive=%llu raw=%llu files=%u verified=1 applyMs=%llu (standard full zip)",
             static_cast<unsigned long long>(stats.archiveBytes),
             static_cast<unsigned long long>(stats.rawBytes),
             stats.totalFiles,
             static_cast<unsigned long long>(stats.elapsedMs));
        return true;
    }

    stats.usedDelta = true;
    const fs::path baseRoot(baseDir ? baseDir : "");
    const fs::path destRoot(destDir);
    if (IsSameDirectoryPath(baseRoot, destRoot)) {
        mz_zip_reader_end(&zip);
        Logf("republicmp  [SAVE_DELTA] refusing ApplyZip because baseDir == destDir [%s]", destDir);
        return finishFail("same_dir", "");
    }

    std::vector<DeltaRecipeEntry> recipe;
    if (!ExtractAndParseRecipe(&zip, static_cast<mz_uint>(recipeIdx), recipe)) {
        mz_zip_reader_end(&zip);
        return finishFail("recipe_parse", kDeltaRecipeEntry);
    }

    bool needsBlocks = false;
    uint64_t maxBlockEnd = 0;
    ScanRecipeBlocksRequirement(recipe, &needsBlocks, &maxBlockEnd);

    fs::path tmpBlocksFs = zipFs;
    tmpBlocksFs += L".apply_blocks.tmp";
    FILE* blocksFile = nullptr;
    const char* blocksErr = "none";
    if (!OpenValidatedBlocksStream(&zip, tmpBlocksFs, needsBlocks, maxBlockEnd, &blocksFile, &blocksErr)) {
        mz_zip_reader_end(&zip);
        return finishFail(blocksErr, kDeltaBlocksEntry);
    }

    std::error_code ec;
    fs::create_directories(destRoot, ec);

    bool ok = true;
    bool cancelled = false;
    std::string failedFile;
    const size_t total = recipe.size();
    std::vector<uint8_t> scratchBuf(SAVE_DELTA_BLOCK_SIZE);
    stats.totalFiles = static_cast<uint32_t>(total);
    for (size_t i = 0; i < total; ++i) {
        if (IsDeltaCancelled(cancelFlag)) {
            cancelled = true;
            ok = false;
            break;
        }
        const DeltaRecipeEntry& e = recipe[i];
        bool fileCancelled = false;
        if (!ReconstructOneDeltaFile(&zip, blocksFile, baseRoot, destRoot, e, scratchBuf,
                                     cancelFlag, &fileCancelled)) {
            cancelled = fileCancelled;
            failedFile = e.relPath;
            ok = false;
            break;
        }
        stats.rawBytes += e.expectedSize;
        if (e.op == DELTA_OP_COPY_FULL) {
            ++stats.skippedFiles;
            stats.reusedBytes += e.expectedSize;
        } else if (e.op == DELTA_OP_PATCH_BLOCKS) {
            ++stats.patchedFiles;
            for (const DeltaPatchRun& r : e.runs) {
                if (r.source == DELTA_SRC_BASE) stats.reusedBytes += r.length;
            }
        } else {
            ++stats.fullFiles;
        }
        if (onProgress) onProgress(i + 1u, total, userData);
    }

    if (blocksFile) fclose(blocksFile);
    RemoveFileQuiet(tmpBlocksFs);
    mz_zip_reader_end(&zip);

    if (!ok) {
        fs::remove_all(destRoot, ec);
        return finishFail(cancelled ? "cancelled" : "reconstruct", cancelled ? "" : failedFile);
    }
    stats.elapsedMs = GetTickCount64() - startTick;
    stats.errorCode = "none";
    if (outStats) *outStats = stats;
    Logf("republicmp  [SAVE_DELTA] client applied delta=1 archive=%llu raw=%llu reused=%llu files=%u skipped=%u patched=%u full=%u verified=1 applyMs=%llu",
         static_cast<unsigned long long>(stats.archiveBytes),
         static_cast<unsigned long long>(stats.rawBytes),
         static_cast<unsigned long long>(stats.reusedBytes),
         stats.totalFiles, stats.skippedFiles, stats.patchedFiles, stats.fullFiles,
         static_cast<unsigned long long>(stats.elapsedMs));
    return true;
}
