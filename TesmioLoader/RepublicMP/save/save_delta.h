// SPDX-License-Identifier: GPL-3.0-only
// File + 64 KB block-level delta save sync over vendored miniz ZIP.
// Reuses the client's preserved coop_client_backup directory across resyncs and
// rejoins, verifying exact file size + CRC32 + FNV1a-64 for every output file.
#pragma once

#include "tesmio_plugin.h"
#include "save_zip.h"
#include <stdint.h>
#include <stddef.h>
#include <string>
#include <vector>

static constexpr uint32_t SAVE_DELTA_BLOCK_SIZE      = 65536u;
static constexpr uint64_t SAVE_DELTA_BLOCK_THRESHOLD = 262144ULL;
static constexpr size_t   SAVE_DELTA_MAX_MANIFEST    = 1024u * 1024u;
static constexpr uint64_t SAVE_DELTA_MAX_RECIPE      = 16ULL * 1024ULL * 1024ULL;

struct SaveDeltaFileEntry {
    std::string relPath;
    uint64_t size = 0;
    uint32_t crc32 = 0;
    uint64_t fnv64 = 0;
    std::vector<uint64_t> blockHashes;
};

struct SaveDeltaManifest {
    uint32_t blockSize = SAVE_DELTA_BLOCK_SIZE;
    std::vector<SaveDeltaFileEntry> files;
};

struct SaveDeltaStats {
    bool usedDelta = false;
    uint64_t rawBytes = 0;
    uint64_t archiveBytes = 0;
    uint64_t reusedBytes = 0;
    uint32_t totalFiles = 0;
    uint32_t skippedFiles = 0;
    uint32_t patchedFiles = 0;
    uint32_t fullFiles = 0;
    uint32_t aborts80 = 0;
    uint64_t blockStreamBytes = 0;
    uint64_t elapsedMs = 0;
    std::string reason;
    std::string errorCode;
    std::string failFile;
};

void SaveDelta_Bind(const TsmHost* host);

// Scans baseDir (e.g., coop_client_backup) and produces a compact serialized manifest.
// Returns true even if baseDir does not exist (outBytes will be empty -> cold join).
// Returns false if cancelled via *cancelFlag.
bool SaveDelta_BuildManifest(const char* baseDir, std::vector<uint8_t>& outBytes,
                             volatile bool* cancelFlag = nullptr);

// Parses a serialized client manifest. Empty payload yields an empty manifest and returns true.
bool SaveDelta_ParseManifest(const uint8_t* data, size_t size, SaveDeltaManifest* outManifest,
                             const char** outErr = nullptr);

// Packs srcDir into outZipPath, emitting a delta archive whenever clientManifest matches
// files or 64 KB blocks, or transparently falling back to ZipSaveDirectory on cold join.
bool SaveDelta_PackZip(const char* srcDir, const SaveDeltaManifest* clientManifest,
                       const char* outZipPath, SaveDeltaStats* outStats = nullptr,
                       ZipProgressFn onProgress = nullptr, void* userData = nullptr,
                       volatile bool* cancelFlag = nullptr);

// Unpacks zipPath into destDir, reconstructing delta recipes from baseDir and strictly
// verifying size + CRC32 + FNV1a-64 for every output file. Falls back to UnzipToDirectory
// if zipPath is a standard non-delta save archive.
bool SaveDelta_ApplyZip(const char* zipPath, const char* baseDir, const char* destDir,
                        SaveDeltaStats* outStats = nullptr,
                        ZipProgressFn onProgress = nullptr, void* userData = nullptr,
                        volatile bool* cancelFlag = nullptr);

// Test-only fault-injection and boundary seams for unit tests.
void SaveDelta_SetBlockWriteFailOnceForTest(bool enabled);
void SaveDelta_SetInitialBlockStreamOffsetForTest(uint64_t offset);
void SaveDelta_SetMaxRecipeBytesForTest(uint64_t cap);
void SaveDelta_SetMaxBlocksStreamBytesForTest(uint64_t cap);
