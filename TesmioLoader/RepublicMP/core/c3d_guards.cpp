// SPDX-License-Identifier: GPL-3.0-only
#include "engine_rva.h"
#include "c3d_guards.h"
#include "diag_log.h"
#include "safe_mem.h"
#include "tesmio_plugin.h"

#include <math.h>
#include <mmsystem.h>
#include <mmreg.h>
#include <string.h>

typedef void*   (__fastcall* QuadtreeGetNodeFn)(void* qt, int idx);
typedef void*   (__fastcall* CreateDeviceFn)(void* self, int deviceType);
typedef HRESULT (__fastcall* WaveReadMmioFn)(BYTE* waveFile);
typedef void*   (__fastcall* C3dAllocFn)(size_t bytes);
typedef void    (__fastcall* RenderBmfVertexBufferFn)(BYTE* mgr, BYTE* font);

typedef bool    (__fastcall* SoundIsPlayingFn)(BYTE* sound);
typedef void    (__fastcall* SoundSetFloatFn)(BYTE* sound, float value);
typedef void    (__fastcall* SoundVoidFn)(BYTE* sound);
typedef void    (__fastcall* SoundPlayFn)(BYTE* sound, bool loop);
typedef void    (__fastcall* Sound3dRefreshFn)(BYTE* sound,
                                               const float* v0,
                                               const float* v1,
                                               const float* v2,
                                               const float* v3,
                                               float distOrScale);

struct C3dXAudio2VoiceStatePod {
    void*    currentBufferContext; // +0x00
    uint32_t buffersQueued;        // +0x08 (checked at C3DDLL64.dll+0x0E9C81: cmp [rsp+28h], 0)
    uint32_t reserved0;            // +0x0C
    uint64_t reserved1[2];         // +0x10..0x1F (safe headroom for pack(1) & pack(8) XAUDIO2_VOICE_STATE)
};
static_assert(__builtin_offsetof(C3dXAudio2VoiceStatePod, buffersQueued) == 0x08u,
              "XAUDIO2_VOICE_STATE::BuffersQueued must be at +0x08");

typedef void    (__fastcall* XAudio2GetStateFn)(void* voice, C3dXAudio2VoiceStatePod* outState, uint32_t flags);
typedef HRESULT (__fastcall* XAudio2SetFloatFn)(void* voice, float value, uint32_t operationSet);
typedef HRESULT (__fastcall* XAudio2StopFn)(void* voice, uint32_t flags, uint32_t operationSet);
typedef HRESULT (__fastcall* XAudio2FlushFn)(void* voice);

static const BYTE*             g_c3dBase             = nullptr;
static QuadtreeGetNodeFn       o_quadtreeGetNode     = nullptr;
static CreateDeviceFn          o_createDevice        = nullptr;
static WaveReadMmioFn          o_waveReadMMIO        = nullptr;
static C3dAllocFn              g_c3dOperatorNew      = nullptr;
static RenderBmfVertexBufferFn o_renderBmfVertexBuf  = nullptr;

static SoundPlayFn             o_sound3dPlayReloc    = nullptr;
static Sound3dRefreshFn        o_sound3dRefreshReloc = nullptr;
static SoundPlayFn             o_sound2dPlayReloc    = nullptr;

static void*                   g_unusedSoundTramp[11] = {};

static volatile LONG g_waveClampLogs         = 0;
static volatile LONG g_waveClampCount        = 0;
static volatile LONG g_bmfSkipLogs           = 0;
static volatile LONG g_bmfSkipCount          = 0;
static volatile LONG g_soundSkipLogs         = 0;
static volatile LONG g_soundSkipCount        = 0;
static volatile LONG g_quadtreeFallbackLogs  = 0;
static volatile LONG g_quadtreeFallbackCount = 0;
static volatile LONG g_createDeviceForcedLogs      = 0;
static volatile LONG g_createDeviceForcedDx11Count = 0;

static constexpr LONG kMaxC3dGuardDiagLogs = 16;

// C3DDLL64.dll+0x115020: WaveFile::ReadMMIO(WaveFile* this)
static const BYTE kWaveReadMmioExpect[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, // mov [rsp+10h], rbx
    0x48, 0x89, 0x74, 0x24, 0x18, // mov [rsp+18h], rsi
    0x57,                         // push rdi
    0x48, 0x83, 0xEC, 0x60        // sub rsp, 60h
};

// C3DDLL64.dll+0x0239D0: RenderBMF_VertexBuffer(C3D_BITMAP_FONTMANAGER* mgr, C3D_BITMAP_FONT* font)
static const BYTE kRenderBmfVertexBufferExpect[14] = {
    0x48, 0x89, 0x54, 0x24, 0x10, // mov [rsp+10h], rdx
    0x55,                         // push rbp
    0x41, 0x54,                   // push r12
    0x41, 0x55,                   // push r13
    0x41, 0x56,                   // push r14
    0x41, 0x57                    // push r15
};

// C3DDLL64.dll+0x0E96B0: C3D_SOUND3D::Play(bool loop)
static const BYTE kSound3dPlayExpect[16] = {
    0x40, 0x57,                                     // push rdi
    0x48, 0x83, 0xEC, 0x20,                         // sub rsp, 20h
    0x80, 0x3D, 0xBB, 0x44, 0x0F, 0x00, 0x00,       // cmp byte ptr [0x1801DDB78], 0
    0x48, 0x8B, 0xF9                                // mov rdi, rcx
};

// C3DDLL64.dll+0x0E9810: C3D_SOUND3D::Stop()
static const BYTE kSound3dStopExpect[16] = {
    0x40, 0x53,                                     // push rbx
    0x48, 0x83, 0xEC, 0x20,                         // sub rsp, 20h
    0x80, 0x3D, 0x5B, 0x43, 0x0F, 0x00, 0x00,       // cmp byte ptr [0x1801DDB78], 0
    0x48, 0x8B, 0xD9                                // mov rbx, rcx
};

// C3DDLL64.dll+0x0E9860: C3D_SOUND3D::Refresh(C3DVECTOR3, C3DVECTOR3, C3DVECTOR3, C3DVECTOR3, float)
static const BYTE kSound3dRefreshExpect[19] = {
    0x40, 0x53,                                     // push rbx
    0x56,                                           // push rsi
    0x57,                                           // push rdi
    0x41, 0x56,                                     // push r14
    0x41, 0x57,                                     // push r15
    0x48, 0x83, 0xEC, 0x60,                         // sub rsp, 60h
    0x48, 0x8B, 0x05, 0x25, 0x53, 0x0E, 0x00        // mov rax, qword ptr [0x1801CEB98]
};

// C3DDLL64.dll+0x0E9C50: C3D_SOUND3D::IsPlaying()
static const BYTE kSound3dIsPlayingExpect[15] = {
    0x48, 0x83, 0xEC, 0x48,                         // sub rsp, 48h
    0x80, 0x3D, 0x1D, 0x3F, 0x0F, 0x00, 0x00,       // cmp byte ptr [0x1801DDB78], 0
    0x75, 0x07,                                     // jne +7
    0x32, 0xC0                                      // xor al, al
};

// C3DDLL64.dll+0x0E9C90: C3D_SOUND3D::SetVolume(float volume)
static const BYTE kSound3dSetVolumeExpect[19] = {
    0x80, 0x3D, 0xE1, 0x3E, 0x0F, 0x00, 0x00,       // cmp byte ptr [0x1801DDB78], 0
    0x48, 0x8B, 0xD1,                               // mov rdx, rcx
    0x74, 0x2B,                                     // je +2Bh
    0x80, 0xB9, 0xB8, 0x00, 0x00, 0x00, 0x00        // cmp byte ptr [rcx+0B8h], 0
};

// C3DDLL64.dll+0x0E9CD0: C3D_SOUND3D::UpdateVolume()
static const BYTE kSound3dUpdateVolumeExpect[19] = {
    0x80, 0x3D, 0xA1, 0x3E, 0x0F, 0x00, 0x00,       // cmp byte ptr [0x1801DDB78], 0
    0x48, 0x8B, 0xD1,                               // mov rdx, rcx
    0x74, 0x2B,                                     // je +2Bh
    0x80, 0xB9, 0xB8, 0x00, 0x00, 0x00, 0x00        // cmp byte ptr [rcx+0B8h], 0
};

// C3DDLL64.dll+0x0E9F80: C3D_SOUND2D::Play(bool loop)
static const BYTE kSound2dPlayExpect[16] = {
    0x40, 0x53,                                     // push rbx
    0x48, 0x83, 0xEC, 0x20,                         // sub rsp, 20h
    0x80, 0x3D, 0xEB, 0x3B, 0x0F, 0x00, 0x00,       // cmp byte ptr [0x1801DDB78], 0
    0x48, 0x8B, 0xD9                                // mov rbx, rcx
};

// C3DDLL64.dll+0x0EA090: C3D_SOUND2D::Stop()
static const BYTE kSound2dStopExpect[16] = {
    0x40, 0x53,                                     // push rbx
    0x48, 0x83, 0xEC, 0x20,                         // sub rsp, 20h
    0x80, 0x3D, 0xDB, 0x3A, 0x0F, 0x00, 0x00,       // cmp byte ptr [0x1801DDB78], 0
    0x48, 0x8B, 0xD9                                // mov rbx, rcx
};

// C3DDLL64.dll+0x0EA0E0: C3D_SOUND2D::IsPlaying()
static const BYTE kSound2dIsPlayingExpect[15] = {
    0x48, 0x83, 0xEC, 0x48,                         // sub rsp, 48h
    0x80, 0x3D, 0x8D, 0x3A, 0x0F, 0x00, 0x00,       // cmp byte ptr [0x1801DDB78], 0
    0x75, 0x07,                                     // jne +7
    0x32, 0xC0                                      // xor al, al
};

// C3DDLL64.dll+0x0EA120: C3D_SOUND2D::SetVolume(float volume)
static const BYTE kSound2dSetVolumeExpect[16] = {
    0x80, 0x3D, 0x51, 0x3A, 0x0F, 0x00, 0x00,       // cmp byte ptr [0x1801DDB78], 0
    0x48, 0x8B, 0xD1,                               // mov rdx, rcx
    0x74, 0x22,                                     // je +22h
    0x80, 0x79, 0x10, 0x00                          // cmp byte ptr [rcx+10h], 0
};

// C3DDLL64.dll+0x0EA180: C3D_SOUND2D::SetFreq(float freq)
static const BYTE kSound2dSetFreqExpect[15] = {
    0x80, 0x3D, 0xF1, 0x39, 0x0F, 0x00, 0x00,       // cmp byte ptr [0x1801DDB78], 0
    0x74, 0x16,                                     // je +16h
    0x80, 0x79, 0x10, 0x00,                         // cmp byte ptr [rcx+10h], 0
    0x74, 0x10                                      // je +10h
};

// SOVIET64.exe+0x2CFE00 (7B anchor): mov rcx, qword ptr [rbx+318h]
static const BYTE kExeBldPickLoadTypeExpect[7] = {
    0x48, 0x8B, 0x8B, 0x18, 0x03, 0x00, 0x00
};

// SOVIET64.exe+0x2CFE07..0x2CFE2E (40B original):
//   8B 85 18 02 00 00        mov  eax, [rbp+218h]
//   39 81 18 04 00 00        cmp  [rcx+418h], eax
//   0F 85 C0 02 00 00        jne  0x2D00D9
//   4C 39 B3 D0 05 00 00     cmp  [rbx+5D0h], r14
//   0F 85 B3 02 00 00        jne  0x2D00D9
//   48 85 C9                 test rcx, rcx
//   0F 84 AA 02 00 00        je   0x2D00D9
static const BYTE kExeBldPickNullGuardOrig[40] = {
    0x8B, 0x85, 0x18, 0x02, 0x00, 0x00,
    0x39, 0x81, 0x18, 0x04, 0x00, 0x00,
    0x0F, 0x85, 0xC0, 0x02, 0x00, 0x00,
    0x4C, 0x39, 0xB3, 0xD0, 0x05, 0x00, 0x00,
    0x0F, 0x85, 0xB3, 0x02, 0x00, 0x00,
    0x48, 0x85, 0xC9,
    0x0F, 0x84, 0xAA, 0x02, 0x00, 0x00
};

// SOVIET64.exe+0x2CFE07..0x2CFE2E (40B patched, moving test rcx,rcx; je 0x2D00D9 before [rcx+418h]):
//   48 85 C9                 test rcx, rcx
//   0F 84 C9 02 00 00        je   0x2D00D9   (0x2CFE10 + 0x2C9 == 0x2D00D9)
//   4C 39 B3 D0 05 00 00     cmp  [rbx+5D0h], r14
//   0F 85 BC 02 00 00        jne  0x2D00D9   (0x2CFE1D + 0x2BC == 0x2D00D9)
//   8B 85 18 02 00 00        mov  eax, [rbp+218h]
//   39 81 18 04 00 00        cmp  [rcx+418h], eax
//   0F 85 AA 02 00 00        jne  0x2D00D9   (0x2CFE2F + 0x2AA == 0x2D00D9)
static const BYTE kExeBldPickNullGuardPatched[40] = {
    0x48, 0x85, 0xC9,
    0x0F, 0x84, 0xC9, 0x02, 0x00, 0x00,
    0x4C, 0x39, 0xB3, 0xD0, 0x05, 0x00, 0x00,
    0x0F, 0x85, 0xBC, 0x02, 0x00, 0x00,
    0x8B, 0x85, 0x18, 0x02, 0x00, 0x00,
    0x39, 0x81, 0x18, 0x04, 0x00, 0x00,
    0x0F, 0x85, 0xAA, 0x02, 0x00, 0x00
};

static bool TryFindFmtChunk(HMMIO hmmio, MMCKINFO* outRiff, MMCKINFO* outFmt)
{
    if (!hmmio || !outRiff || !outFmt) return false;
    memset(outRiff, 0, sizeof(*outRiff));
    memset(outFmt, 0, sizeof(*outFmt));
    if (mmioDescend(hmmio, outRiff, nullptr, 0) != MMSYSERR_NOERROR) return false;
    if (outRiff->ckid != FOURCC_RIFF || outRiff->fccType != mmioFOURCC('W', 'A', 'V', 'E')) {
        return false;
    }
    outFmt->ckid = mmioFOURCC('f', 'm', 't', ' ');
    return mmioDescend(hmmio, outFmt, outRiff, MMIO_FINDCHUNK) == MMSYSERR_NOERROR;
}

static HRESULT HandleShortNonPcmFmtChunk(BYTE* waveFile, HMMIO hmmio,
                                         const MMCKINFO& ckRiff, MMCKINFO& ckFmt,
                                         C3dAllocFn allocFn)
{
    PCMWAVEFORMAT pcm = {};
    if (mmioRead(hmmio, reinterpret_cast<HPSTR>(&pcm), sizeof(pcm)) != static_cast<LONG>(sizeof(pcm))) {
        return E_FAIL;
    }
    if (pcm.wf.wFormatTag == WAVE_FORMAT_PCM) {
        return S_FALSE; // Let original WaveFile::ReadMMIO handle standard PCM
    }
    if (!allocFn) return E_FAIL;

    WAVEFORMATEX* pwfx = static_cast<WAVEFORMATEX*>(allocFn(sizeof(WAVEFORMATEX)));
    if (!pwfx) return E_OUTOFMEMORY;
    memset(pwfx, 0, sizeof(*pwfx));
    memcpy(pwfx, &pcm, sizeof(pcm));
    pwfx->cbSize = 0;

    const uintptr_t pwfxAddr = reinterpret_cast<uintptr_t>(pwfx);
    if (!SafeWritePod(waveFile + C3D_WAVEFILE_PWFX_OFF, pwfxAddr) ||
        !SafeWritePod(waveFile + C3D_WAVEFILE_CKRIFF_OFF, ckRiff)) {
        return E_FAIL;
    }
    (void)mmioAscend(hmmio, &ckFmt, 0);

    InterlockedIncrement(&g_waveClampCount);
    if (InterlockedIncrement(&g_waveClampLogs) <= kMaxC3dGuardDiagLogs) {
        DiagLog_Printf("C3D_WAVE",
                       "Synthesized 18B WAVEFORMATEX (cbSize=0) for short fmt chunk: wFormatTag=0x%04X cksize=%lu",
                       static_cast<unsigned>(pcm.wf.wFormatTag),
                       static_cast<unsigned long>(ckFmt.cksize));
    }
    return S_OK;
}

static void ClampInvalidCbSizeAfterOrig(BYTE* waveFile, DWORD fmtCkSize)
{
    uintptr_t pwfxAddr = 0;
    if (!SafeReadPod(waveFile + C3D_WAVEFILE_PWFX_OFF, &pwfxAddr) || !pwfxAddr) return;
    WAVEFORMATEX* pwfx = reinterpret_cast<WAVEFORMATEX*>(pwfxAddr);

    WAVEFORMATEX fmtCopy = {};
    if (!SafeReadPod(pwfx, &fmtCopy)) return;
    if (fmtCopy.wFormatTag == WAVE_FORMAT_PCM) return;

    const DWORD maxAllowedCb = (fmtCkSize >= 18u) ? (fmtCkSize - 18u) : 0u;
    if (static_cast<DWORD>(fmtCopy.cbSize) <= maxAllowedCb) return;

    const WORD clampedCb = static_cast<WORD>(maxAllowedCb > 0xFFFFu ? 0xFFFFu : maxAllowedCb);
    if (SafeWritePod(&pwfx->cbSize, clampedCb)) {
        InterlockedIncrement(&g_waveClampCount);
        if (InterlockedIncrement(&g_waveClampLogs) <= kMaxC3dGuardDiagLogs) {
            DiagLog_Printf("C3D_WAVE",
                           "Clamped invalid WAVEFORMATEX cbSize %u -> %u (wFormatTag=0x%04X, fmtCkSize=%lu)",
                           static_cast<unsigned>(fmtCopy.cbSize),
                           static_cast<unsigned>(clampedCb),
                           static_cast<unsigned>(fmtCopy.wFormatTag),
                           static_cast<unsigned long>(fmtCkSize));
        }
    }
}

static HRESULT __fastcall HookedWaveFileReadMMIO(BYTE* waveFile)
{
    if (!waveFile || !IsPointerLikeX64(reinterpret_cast<uint64_t>(waveFile))) {
        return o_waveReadMMIO ? o_waveReadMMIO(waveFile) : E_POINTER;
    }

    uintptr_t hmmioAddr = 0;
    if (!SafeReadPod(waveFile + C3D_WAVEFILE_HMMIO_OFF, &hmmioAddr) || !hmmioAddr) {
        return o_waveReadMMIO ? o_waveReadMMIO(waveFile) : E_FAIL;
    }
    HMMIO hmmio = reinterpret_cast<HMMIO>(hmmioAddr);

    const LONG startPos = mmioSeek(hmmio, 0, SEEK_CUR);
    MMCKINFO ckRiff = {};
    MMCKINFO ckFmt = {};
    const bool hasFmt = TryFindFmtChunk(hmmio, &ckRiff, &ckFmt);

    if (hasFmt && ckFmt.cksize >= 16u && ckFmt.cksize < 18u) {
        const HRESULT shortHr = HandleShortNonPcmFmtChunk(waveFile, hmmio, ckRiff, ckFmt, g_c3dOperatorNew);
        if (shortHr != S_FALSE) {
            return shortHr;
        }
    }

    if (startPos >= 0) {
        (void)mmioSeek(hmmio, startPos, SEEK_SET);
    }
    const HRESULT hr = o_waveReadMMIO ? o_waveReadMMIO(waveFile) : E_FAIL;
    if (SUCCEEDED(hr) && hasFmt) {
        ClampInvalidCbSizeAfterOrig(waveFile, ckFmt.cksize);
    }
    return hr;
}

static bool SanitizeBmfGlyphPagesPod(BYTE* mgr, BYTE* font,
                                     int32_t* outNumGlyphs, int32_t* outNumPages,
                                     int* outBadFontState, int* outSkippedOob, int* outSkippedNullTex)
{
    *outNumGlyphs = 0;
    *outNumPages = 0;
    *outBadFontState = 0;
    *outSkippedOob = 0;
    *outSkippedNullTex = 0;

    bool allowCall = false;
    DiagLog_BeginSafeSeh();
    __try {
        const int32_t numGlyphs = *reinterpret_cast<const int32_t*>(mgr + C3D_BMF_MGR_NUM_GLYPHS_OFF);
        *outNumGlyphs = numGlyphs;
        if (numGlyphs <= 0) {
            allowCall = true;
        } else if (numGlyphs > 65536) {
            *outBadFontState = 1;
        } else {
            BYTE* glyphs = *reinterpret_cast<BYTE* const*>(mgr + C3D_BMF_MGR_GLYPHS_OFF);
            const int32_t numPages = *reinterpret_cast<const int32_t*>(font + C3D_BMF_FONT_NUM_PAGES_OFF);
            BYTE* pages = *reinterpret_cast<BYTE* const*>(font + C3D_BMF_FONT_PAGES_OFF);
            *outNumPages = numPages;
            if (!glyphs || !IsPointerLikeX64(reinterpret_cast<uint64_t>(glyphs)) ||
                numPages <= 0 || numPages > 256 ||
                !pages || !IsPointerLikeX64(reinterpret_cast<uint64_t>(pages))) {
                *outBadFontState = 1;
            } else {
                for (int32_t i = 0; i < numGlyphs; ++i) {
                    int8_t* pPage = reinterpret_cast<int8_t*>(
                        glyphs + static_cast<size_t>(i) * C3D_BMF_GLYPH_STRIDE + C3D_BMF_GLYPH_PAGE_OFF);
                    const int8_t pageIdx = *pPage;
                    if (pageIdx < 0) continue;
                    if (pageIdx >= numPages) {
                        *pPage = -1;
                        ++(*outSkippedOob);
                        continue;
                    }
                    const uintptr_t tex = *reinterpret_cast<const uintptr_t*>(
                        pages + static_cast<size_t>(pageIdx) * C3D_BMF_PAGE_STRIDE + C3D_BMF_PAGE_TEXTURE_OFF);
                    if (!tex || !IsPointerLikeX64(static_cast<uint64_t>(tex))) {
                        *pPage = -1;
                        ++(*outSkippedNullTex);
                    }
                }
                allowCall = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outBadFontState = 1;
        allowCall = false;
    }
    DiagLog_EndSafeSeh();
    return allowCall;
}

static void __fastcall HookedRenderBmfVertexBuffer(BYTE* mgr, BYTE* font)
{
    if (!mgr || !font ||
        !IsPointerLikeX64(reinterpret_cast<uint64_t>(mgr)) ||
        !IsPointerLikeX64(reinterpret_cast<uint64_t>(font))) {
        InterlockedIncrement(&g_bmfSkipCount);
        if (InterlockedIncrement(&g_bmfSkipLogs) <= kMaxC3dGuardDiagLogs) {
            DiagLog_Printf("C3D_BMF", "Skipped RenderBMF_VertexBuffer with invalid mgr=%p font=%p", mgr, font);
        }
        return;
    }

    int32_t numGlyphs = 0;
    int32_t numPages = 0;
    int badFontState = 0;
    int skippedOob = 0;
    int skippedNullTex = 0;
    const bool allowCall = SanitizeBmfGlyphPagesPod(
        mgr, font, &numGlyphs, &numPages, &badFontState, &skippedOob, &skippedNullTex);

    const int totalIssues = badFontState + skippedOob + skippedNullTex;
    if (totalIssues > 0) {
        InterlockedAdd(&g_bmfSkipCount, totalIssues);
        if (InterlockedIncrement(&g_bmfSkipLogs) <= kMaxC3dGuardDiagLogs) {
            DiagLog_Printf("C3D_BMF",
                           "Guarded RenderBMF_VertexBuffer: badState=%d oobPage=%d nullTex=%d numGlyphs=%d numPages=%d",
                           badFontState, skippedOob, skippedNullTex,
                           static_cast<int>(numGlyphs), static_cast<int>(numPages));
        }
    }

    if (allowCall && o_renderBmfVertexBuf) {
        o_renderBmfVertexBuf(mgr, font);
    }
}

// ---------------------------------------------------------------------------
// C3D_SOUND3D & C3D_SOUND2D Voice Lifetime / UAF Boundary Guards
// ---------------------------------------------------------------------------

namespace {

enum class SoundVoiceStatus : uint8_t {
    Inactive = 0,
    Valid    = 1,
    Corrupt  = 2,
};

struct ValidatedSoundVoice {
    void*     voice;
    uintptr_t vtableAddr;
    uintptr_t slotFns[3];
};

struct SoundVolumeOffsets {
    size_t initOff;
    size_t factorOff;
};

constexpr SoundVolumeOffsets kSound3dVolOffsets = {
    C3D_SOUND3D_INIT_FLAG_OFF,
    C3D_SOUND3D_VOL_FACTOR_OFF,
};

constexpr SoundVolumeOffsets kSound2dVolOffsets = {
    C3D_SOUND2D_INIT_FLAG_OFF,
    C3D_SOUND2D_VOL_FACTOR_OFF,
};

void RecordSoundGuardSkip(const char* methodTag, const char* reason,
                          const void* sound, uintptr_t voiceAddr, uintptr_t vtableAddr)
{
    InterlockedIncrement(&g_soundSkipCount);
    if (InterlockedIncrement(&g_soundSkipLogs) <= kMaxC3dGuardDiagLogs) {
        DiagLog_Printf("C3D_SOUND",
                       "Skipped %s (%s): sound=%p voice=0x%llX vtable=0x%llX",
                       methodTag ? methodTag : "C3D_SOUND",
                       reason ? reason : "invalid",
                       sound,
                       static_cast<unsigned long long>(voiceAddr),
                       static_cast<unsigned long long>(vtableAddr));
    }
}

bool IsXAudioGlobalInitialized()
{
    if (!g_c3dBase) return true;
    uint8_t initFlag = 0;
    return SafeReadPod(g_c3dBase + C3D_RVA_XAUDIO_INIT_FLAG, &initFlag) && (initFlag != 0u);
}

bool IsValidAlignedObjectPtr(uintptr_t addr)
{
    return IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(addr), sizeof(uintptr_t)) &&
           IsPointerLikeX64(static_cast<uint64_t>(addr));
}

bool IsValidCodeTargetPtr(uintptr_t fnAddr, bool requireExecutable)
{
    const void* fnPtr = reinterpret_cast<const void*>(fnAddr);
    if (!IsCanonicalAlignedPtrX64(fnPtr, 1u)) {
        return false;
    }
    if (requireExecutable) {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (VirtualQuery(fnPtr, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT) {
            return false;
        }
        constexpr DWORD kBadProt = PAGE_NOACCESS | PAGE_GUARD;
        constexpr DWORD kExecProt =
            PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if ((mbi.Protect & kBadProt) != 0u || (mbi.Protect & kExecProt) == 0u) {
            return false;
        }
    }
    uint8_t firstByte = 0;
    return SafeReadPod(fnPtr, &firstByte);
}

SoundVoiceStatus ValidateSoundVoiceSlots(const BYTE* sound,
                                         size_t initOff,
                                         const size_t* slotOffsets,
                                         size_t slotCount,
                                         bool requireExecutable,
                                         const char* methodTag,
                                         ValidatedSoundVoice* outVoice)
{
    memset(outVoice, 0, sizeof(*outVoice));
    if (!IsValidAlignedObjectPtr(reinterpret_cast<uintptr_t>(sound))) {
        RecordSoundGuardSkip(methodTag, "bad_sound_ptr", sound, 0, 0);
        return SoundVoiceStatus::Corrupt;
    }
    if (!IsXAudioGlobalInitialized()) {
        return SoundVoiceStatus::Inactive;
    }

    uint8_t initByte = 0;
    uintptr_t voiceAddr = 0;
    if (!SafeReadPod(sound + initOff, &initByte) ||
        !SafeReadPod(sound + C3D_SOUND_VOICE_PTR_OFF, &voiceAddr)) {
        RecordSoundGuardSkip(methodTag, "unreadable_sound", sound, 0, 0);
        return SoundVoiceStatus::Corrupt;
    }
    if (initByte == 0u) {
        return SoundVoiceStatus::Inactive;
    }
    if (!IsValidAlignedObjectPtr(voiceAddr)) {
        RecordSoundGuardSkip(methodTag, "bad_voice_ptr", sound, voiceAddr, 0);
        return SoundVoiceStatus::Corrupt;
    }

    uintptr_t vtableAddr = 0;
    if (!SafeReadPod(reinterpret_cast<const void*>(voiceAddr), &vtableAddr) ||
        !IsValidAlignedObjectPtr(vtableAddr)) {
        RecordSoundGuardSkip(methodTag, "bad_vtable_ptr", sound, voiceAddr, vtableAddr);
        return SoundVoiceStatus::Corrupt;
    }

    const BYTE* vtableBytes = reinterpret_cast<const BYTE*>(vtableAddr);
    for (size_t i = 0; i < slotCount && i < 3u; ++i) {
        uintptr_t fnAddr = 0;
        if (!SafeReadPod(vtableBytes + slotOffsets[i], &fnAddr) ||
            !IsValidCodeTargetPtr(fnAddr, requireExecutable)) {
            RecordSoundGuardSkip(methodTag, "bad_vtable_slot", sound, voiceAddr, vtableAddr);
            return SoundVoiceStatus::Corrupt;
        }
        outVoice->slotFns[i] = fnAddr;
    }

    outVoice->voice = reinterpret_cast<void*>(voiceAddr);
    outVoice->vtableAddr = vtableAddr;
    return SoundVoiceStatus::Valid;
}

bool ValidateSoundPlayBuffer(const BYTE* sound, bool is3d, bool loop, const char* methodTag)
{
    uintptr_t bufAddr = 0;
    if (!SafeReadPod(sound + C3D_SOUND_BUFFER_PTR_OFF, &bufAddr) || !IsValidAlignedObjectPtr(bufAddr)) {
        RecordSoundGuardSkip(methodTag, "bad_xaudio_buffer_ptr", sound, bufAddr, 0);
        return false;
    }
    uint8_t bufBytes[0x2Cu] = {};
    if (!SafeMemcpyPod(bufBytes, reinterpret_cast<const void*>(bufAddr), sizeof(bufBytes))) {
        RecordSoundGuardSkip(methodTag, "unreadable_xaudio_buffer", sound, bufAddr, 0);
        return false;
    }
    if (is3d && loop) {
        uint32_t audioBytes = 0;
        memcpy(&audioBytes, bufBytes + 4u, sizeof(audioBytes));
        if ((audioBytes >> 9u) == 0u) {
            RecordSoundGuardSkip(methodTag, "zero_loop_div_buffer", sound, bufAddr, 0);
            return false;
        }
    }
    return true;
}

bool IsValidVec3Ptr(const float* v)
{
    if (!IsCanonicalAlignedPtrX64(v, alignof(float))) return false;
    float tmp[3] = {};
    return SafeMemcpyPod(tmp, v, sizeof(tmp));
}

bool ValidateSound3dRefreshArgs(const BYTE* sound,
                                const float* v0, const float* v1,
                                const float* v2, const float* v3)
{
    uintptr_t emitterAddr = 0;
    if (!SafeReadPod(sound + C3D_SOUND3D_EMITTER_PTR_OFF, &emitterAddr) ||
        !IsValidAlignedObjectPtr(emitterAddr)) {
        RecordSoundGuardSkip("C3D_SOUND3D::Refresh", "bad_emitter_ptr", sound, emitterAddr, 0);
        return false;
    }
    uint8_t emitterProbe[0x38u] = {};
    if (!SafeMemcpyPod(emitterProbe, reinterpret_cast<const void*>(emitterAddr), sizeof(emitterProbe))) {
        RecordSoundGuardSkip("C3D_SOUND3D::Refresh", "unreadable_emitter", sound, emitterAddr, 0);
        return false;
    }
    if (!IsValidVec3Ptr(v0) || !IsValidVec3Ptr(v1) || !IsValidVec3Ptr(v2) || !IsValidVec3Ptr(v3)) {
        RecordSoundGuardSkip("C3D_SOUND3D::Refresh", "bad_vec3_arg", sound, emitterAddr, 0);
        return false;
    }
    return true;
}

bool GuardSoundIsPlaying(BYTE* sound, size_t initOff, const char* methodTag, SoundIsPlayingFn overrideOrig)
{
    const size_t slot = C3D_XAUDIO2_VTBL_GET_STATE_OFF;
    ValidatedSoundVoice vv = {};
    if (ValidateSoundVoiceSlots(sound, initOff, &slot, 1u, overrideOrig == nullptr, methodTag, &vv) !=
        SoundVoiceStatus::Valid) {
        return false;
    }

    bool playing = false;
    bool faulted = false;
    DiagLog_BeginSafeSeh();
    __try {
        if (overrideOrig) {
            playing = overrideOrig(sound);
        } else {
            C3dXAudio2VoiceStatePod state = {};
            const auto getStateFn = reinterpret_cast<XAudio2GetStateFn>(vv.slotFns[0]);
            if (getStateFn) {
                getStateFn(vv.voice, &state, 0u);
                playing = (state.buffersQueued != 0u);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        playing = false;
        faulted = true;
    }
    DiagLog_EndSafeSeh();

    if (faulted) {
        RecordSoundGuardSkip(methodTag, "seh_during_getstate", sound,
                             reinterpret_cast<uintptr_t>(vv.voice), vv.vtableAddr);
    }
    return playing;
}

void GuardSoundVolume(BYTE* sound,
                      const SoundVolumeOffsets& offs,
                      bool writeVolumeField,
                      float newVolume,
                      const char* methodTag,
                      SoundSetFloatFn overrideSetOrig,
                      SoundVoidFn overrideUpdateOrig)
{
    const bool hasOverride = (overrideSetOrig != nullptr) || (overrideUpdateOrig != nullptr);
    const size_t slot = C3D_XAUDIO2_VTBL_SET_VOLUME_OFF;
    ValidatedSoundVoice vv = {};
    if (ValidateSoundVoiceSlots(sound, offs.initOff, &slot, 1u, !hasOverride, methodTag, &vv) !=
        SoundVoiceStatus::Valid) {
        return;
    }

    float vols[3] = {}; // [0]=volumeFactor, [1]=volume, [2]=globalVolume
    if (!SafeMemcpyPod(vols, sound + offs.factorOff, sizeof(vols))) {
        RecordSoundGuardSkip(methodTag, "unreadable_volume_fields", sound,
                             reinterpret_cast<uintptr_t>(vv.voice), vv.vtableAddr);
        return;
    }

    bool faulted = false;
    DiagLog_BeginSafeSeh();
    __try {
        if (overrideSetOrig) {
            overrideSetOrig(sound, newVolume);
        } else if (overrideUpdateOrig) {
            overrideUpdateOrig(sound);
        } else {
            if (writeVolumeField) {
                *reinterpret_cast<float*>(sound + offs.factorOff + sizeof(float)) = newVolume;
                vols[1] = newVolume;
            }
            const float effective = writeVolumeField
                ? ((vols[1] * vols[2]) * vols[0])
                : ((vols[2] * vols[1]) * vols[0]);
            const auto setVolFn = reinterpret_cast<XAudio2SetFloatFn>(vv.slotFns[0]);
            if (setVolFn) {
                (void)setVolFn(vv.voice, effective, 0u);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        faulted = true;
    }
    DiagLog_EndSafeSeh();

    if (faulted) {
        RecordSoundGuardSkip(methodTag, "seh_during_setvolume", sound,
                             reinterpret_cast<uintptr_t>(vv.voice), vv.vtableAddr);
    }
}

static constexpr float kMinXAudio2FreqRatio      = 1.0f / 1024.0f;
static constexpr float kMaxXAudio2FreqRatio      = 1024.0f;
static constexpr float kMaxSound3dSpeed          = 200.0f;   // well below X3DAudio Mach 1 (343.5 m/s)
static constexpr double kMinSound3dOrientVecNorm = 1e-6;
static constexpr double kMinSound3dCrossRatio    = 1e-5;

alignas(16) static thread_local BYTE t_dummyQuadtreeLeaf[C3D_QUADTREE_DUMMY_LEAF_BYTES] = {};
alignas(16) static thread_local BYTE t_dummyQuadtreeNode[C3D_QUADTREE_NODE_STRIDE] = {};

void* PrepareDummyQuadtreeNode()
{
    memset(t_dummyQuadtreeLeaf, 0, sizeof(t_dummyQuadtreeLeaf));
    memset(t_dummyQuadtreeNode, 0, sizeof(t_dummyQuadtreeNode));
    void* const leafPtr = t_dummyQuadtreeLeaf;
    memcpy(t_dummyQuadtreeNode + C3D_QUADTREE_NODE_DATA0_OFF, &leafPtr, sizeof(leafPtr));
    memcpy(t_dummyQuadtreeNode + C3D_QUADTREE_NODE_LEAF_OFF, &leafPtr, sizeof(leafPtr));
    t_dummyQuadtreeNode[C3D_QUADTREE_NODE_VIS_OFF] = 0u;
    return t_dummyQuadtreeNode;
}

void* GuardQuadtreeGetNode(void* qt, int idx, QuadtreeGetNodeFn targetFn, bool allowDirectCalcIfNoOrig)
{
    void* resolvedNode = nullptr;
    int32_t diagNumNodes = 0;
    uintptr_t diagNodesAddr = 0;

    if (qt != nullptr && idx >= 0 && IsCanonicalAlignedPtrX64(qt, alignof(void*))) {
        DiagLog_BeginSafeSeh();
        __try {
            const BYTE* qtBytes = static_cast<const BYTE*>(qt);
            void* const nodesPtr = *reinterpret_cast<void* const*>(qtBytes + C3D_QUADTREE_NODES_PTR_OFF);
            const int32_t numNodes = *reinterpret_cast<const int32_t*>(qtBytes + C3D_QUADTREE_NUM_NODES_OFF);
            diagNodesAddr = reinterpret_cast<uintptr_t>(nodesPtr);
            diagNumNodes = numNodes;
            if (nodesPtr != nullptr &&
                IsCanonicalAlignedPtrX64(nodesPtr, alignof(void*)) &&
                numNodes > 0 && idx < numNodes) {
                if (targetFn != nullptr) {
                    resolvedNode = targetFn(qt, idx);
                } else if (allowDirectCalcIfNoOrig) {
                    resolvedNode = static_cast<BYTE*>(nodesPtr) +
                                   static_cast<size_t>(idx) * C3D_QUADTREE_NODE_STRIDE;
                }
                if (resolvedNode != nullptr &&
                    !IsCanonicalAlignedPtrX64(resolvedNode, alignof(uint32_t))) {
                    resolvedNode = nullptr;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            SafeMem_InvalidatePointerCache();
            resolvedNode = nullptr;
        }
        DiagLog_EndSafeSeh();
    }

    if (resolvedNode != nullptr) {
        return resolvedNode;
    }

    InterlockedIncrement(&g_quadtreeFallbackCount);
    if (InterlockedIncrement(&g_quadtreeFallbackLogs) <= kMaxC3dGuardDiagLogs) {
        DiagLog_Printf("C3D_QUAD",
                       "Fallback dummy quadtree node: qt=%p idx=%d m_nodes=0x%llX m_numNodes=%d",
                       qt, idx,
                       static_cast<unsigned long long>(diagNodesAddr),
                       static_cast<int>(diagNumNodes));
    }
    return PrepareDummyQuadtreeNode();
}

float SanitizeSound2dFreqRatio(float freq)
{
    if (!isfinite(freq) || freq <= 0.0f) {
        return 1.0f;
    }
    if (freq < kMinXAudio2FreqRatio) {
        return kMinXAudio2FreqRatio;
    }
    if (freq > kMaxXAudio2FreqRatio) {
        return kMaxXAudio2FreqRatio;
    }
    return freq;
}

void CopyAndSanitizeVec3(const float* src, float outClean[3])
{
    outClean[0] = 0.0f;
    outClean[1] = 0.0f;
    outClean[2] = 0.0f;
    float raw[3] = {};
    if (!SafeMemcpyPod(raw, src, sizeof(raw))) {
        return;
    }
    for (int i = 0; i < 3; ++i) {
        outClean[i] = isfinite(raw[i]) ? raw[i] : 0.0f;
    }
}

void SanitizeSound3dOrientBasis(float ioFront[3], float ioTop[3])
{
    double fx = static_cast<double>(ioFront[0]);
    double fy = static_cast<double>(ioFront[1]);
    double fz = static_cast<double>(ioFront[2]);
    double n1 = sqrt(fx * fx + fy * fy + fz * fz);
    if (!isfinite(n1) || n1 < kMinSound3dOrientVecNorm) {
        ioFront[0] = 0.0f;
        ioFront[1] = 0.0f;
        ioFront[2] = 1.0f;
        fx = 0.0;
        fy = 0.0;
        fz = 1.0;
        n1 = 1.0;
    }

    const double tx = static_cast<double>(ioTop[0]);
    const double ty = static_cast<double>(ioTop[1]);
    const double tz = static_cast<double>(ioTop[2]);
    const double n2 = sqrt(tx * tx + ty * ty + tz * tz);
    bool replaceTop = (!isfinite(n2) || n2 < kMinSound3dOrientVecNorm);
    if (!replaceTop) {
        const double cx = fy * tz - fz * ty;
        const double cy = fz * tx - fx * tz;
        const double cz = fx * ty - fy * tx;
        const double crossNorm = sqrt(cx * cx + cy * cy + cz * cz);
        if (!isfinite(crossNorm) || crossNorm < kMinSound3dCrossRatio * n1 * n2) {
            replaceTop = true;
        }
    }
    if (replaceTop) {
        if (fabs(fy) >= 0.9 * n1) {
            ioTop[0] = 0.0f;
            ioTop[1] = 0.0f;
            ioTop[2] = 1.0f;
        } else {
            ioTop[0] = 0.0f;
            ioTop[1] = 1.0f;
            ioTop[2] = 0.0f;
        }
    }
}

void ClampSound3dVelocityMachSafe(float ioVel[3])
{
    const double vx = static_cast<double>(ioVel[0]);
    const double vy = static_cast<double>(ioVel[1]);
    const double vz = static_cast<double>(ioVel[2]);
    const double speed = sqrt(vx * vx + vy * vy + vz * vz);
    if (!isfinite(speed)) {
        ioVel[0] = 0.0f;
        ioVel[1] = 0.0f;
        ioVel[2] = 0.0f;
        return;
    }
    if (speed > static_cast<double>(kMaxSound3dSpeed)) {
        const double scale = static_cast<double>(kMaxSound3dSpeed) / speed;
        for (int i = 0; i < 3; ++i) {
            float c = static_cast<float>(static_cast<double>(ioVel[i]) * scale);
            if (!isfinite(c)) c = 0.0f;
            if (c > kMaxSound3dSpeed) c = kMaxSound3dSpeed;
            if (c < -kMaxSound3dSpeed) c = -kMaxSound3dSpeed;
            ioVel[i] = c;
        }
    }
}

float SanitizeSound3dDistOrScale(float distOrScale)
{
    if (!isfinite(distOrScale)) {
        return 1.0f;
    }
    if (distOrScale < kMinXAudio2FreqRatio) {
        return kMinXAudio2FreqRatio;
    }
    if (distOrScale > kMaxXAudio2FreqRatio) {
        return kMaxXAudio2FreqRatio;
    }
    return distOrScale;
}

void GuardSound2dSetFreq(BYTE* sound, float freq, SoundSetFloatFn overrideOrig)
{
    const size_t slot = C3D_XAUDIO2_VTBL_SET_FREQ_OFF;
    ValidatedSoundVoice vv = {};
    if (ValidateSoundVoiceSlots(sound, C3D_SOUND2D_INIT_FLAG_OFF, &slot, 1u,
                                overrideOrig == nullptr, "C3D_SOUND2D::SetFreq", &vv) !=
        SoundVoiceStatus::Valid) {
        return;
    }

    const float cleanFreq = SanitizeSound2dFreqRatio(freq);
    bool faulted = false;
    DiagLog_BeginSafeSeh();
    __try {
        if (overrideOrig) {
            overrideOrig(sound, cleanFreq);
        } else {
            const auto setFreqFn = reinterpret_cast<XAudio2SetFloatFn>(vv.slotFns[0]);
            if (setFreqFn) {
                (void)setFreqFn(vv.voice, cleanFreq, 0u);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        faulted = true;
    }
    DiagLog_EndSafeSeh();

    if (faulted) {
        RecordSoundGuardSkip("C3D_SOUND2D::SetFreq", "seh_during_setfreq", sound,
                             reinterpret_cast<uintptr_t>(vv.voice), vv.vtableAddr);
    }
}

void GuardSoundStop(BYTE* sound, size_t initOff, const char* methodTag, SoundVoidFn overrideOrig)
{
    const size_t slots[2] = { C3D_XAUDIO2_VTBL_STOP_OFF, C3D_XAUDIO2_VTBL_FLUSH_BUF_OFF };
    ValidatedSoundVoice vv = {};
    if (ValidateSoundVoiceSlots(sound, initOff, slots, 2u, overrideOrig == nullptr, methodTag, &vv) !=
        SoundVoiceStatus::Valid) {
        return;
    }

    bool faulted = false;
    DiagLog_BeginSafeSeh();
    __try {
        if (overrideOrig) {
            overrideOrig(sound);
        } else {
            const auto stopFn = reinterpret_cast<XAudio2StopFn>(vv.slotFns[0]);
            if (stopFn) {
                (void)stopFn(vv.voice, 0u, 0u);
            }

            const size_t flushSlot = C3D_XAUDIO2_VTBL_FLUSH_BUF_OFF;
            ValidatedSoundVoice vvAfterStop = {};
            if (ValidateSoundVoiceSlots(sound, initOff, &flushSlot, 1u, true, methodTag, &vvAfterStop) ==
                SoundVoiceStatus::Valid) {
                const auto flushFn = reinterpret_cast<XAudio2FlushFn>(vvAfterStop.slotFns[0]);
                if (flushFn) {
                    (void)flushFn(vvAfterStop.voice);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        faulted = true;
    }
    DiagLog_EndSafeSeh();

    if (faulted) {
        RecordSoundGuardSkip(methodTag, "seh_during_stop", sound,
                             reinterpret_cast<uintptr_t>(vv.voice), vv.vtableAddr);
    }
}

void GuardSoundPlay(BYTE* sound, bool loop, bool is3d, size_t initOff,
                    const char* methodTag, SoundPlayFn targetFn, bool isMockOverride)
{
    const size_t slots[3] = {
        C3D_XAUDIO2_VTBL_START_OFF,
        C3D_XAUDIO2_VTBL_SUBMIT_BUF_OFF,
        C3D_XAUDIO2_VTBL_FLUSH_BUF_OFF,
    };
    ValidatedSoundVoice vv = {};
    if (ValidateSoundVoiceSlots(sound, initOff, slots, 3u, !isMockOverride, methodTag, &vv) !=
        SoundVoiceStatus::Valid) {
        return;
    }
    if (!ValidateSoundPlayBuffer(sound, is3d, loop, methodTag) || !targetFn) {
        return;
    }

    bool faulted = false;
    DiagLog_BeginSafeSeh();
    __try {
        targetFn(sound, loop);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        faulted = true;
    }
    DiagLog_EndSafeSeh();

    if (faulted) {
        RecordSoundGuardSkip(methodTag, "seh_during_play", sound,
                             reinterpret_cast<uintptr_t>(vv.voice), vv.vtableAddr);
    }
}

void GuardSound3dRefresh(BYTE* sound,
                         const float* v0, const float* v1,
                         const float* v2, const float* v3,
                         float distOrScale,
                         Sound3dRefreshFn targetFn,
                         bool isMockOverride)
{
    const size_t slots[3] = {
        C3D_XAUDIO2_VTBL_SET_FILTER_OFF,
        C3D_XAUDIO2_VTBL_SET_MATRIX_OFF,
        C3D_XAUDIO2_VTBL_SET_FREQ_OFF,
    };
    ValidatedSoundVoice vv = {};
    if (ValidateSoundVoiceSlots(sound, C3D_SOUND3D_INIT_FLAG_OFF, slots, 3u,
                                !isMockOverride, "C3D_SOUND3D::Refresh", &vv) !=
        SoundVoiceStatus::Valid) {
        return;
    }
    if (!ValidateSound3dRefreshArgs(sound, v0, v1, v2, v3) || !targetFn) {
        return;
    }

    float cleanV0[3] = {};
    float cleanV1[3] = {};
    float cleanV2[3] = {};
    float cleanV3[3] = {};
    CopyAndSanitizeVec3(v0, cleanV0);
    CopyAndSanitizeVec3(v1, cleanV1);
    CopyAndSanitizeVec3(v2, cleanV2);
    CopyAndSanitizeVec3(v3, cleanV3);
    SanitizeSound3dOrientBasis(cleanV1, cleanV2);
    ClampSound3dVelocityMachSafe(cleanV3);
    const float cleanScale = SanitizeSound3dDistOrScale(distOrScale);

    bool faulted = false;
    DiagLog_BeginSafeSeh();
    __try {
        targetFn(sound, cleanV0, cleanV1, cleanV2, cleanV3, cleanScale);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        faulted = true;
    }
    DiagLog_EndSafeSeh();

    if (faulted) {
        RecordSoundGuardSkip("C3D_SOUND3D::Refresh", "seh_during_refresh", sound,
                             reinterpret_cast<uintptr_t>(vv.voice), vv.vtableAddr);
    }
}

// Rebuilds a 16- or 19-byte C3DDLL64 prologue containing one 7-byte RIP-relative
// instruction (`cmp byte ptr [rip+disp32], 0` or `mov rax, qword ptr [rip+disp32]`)
// into a position-independent 64-byte executable trampoline stub.
BYTE* BuildRelocatedC3dRipStub(const BYTE* target,
                               const BYTE* expect,
                               size_t stolen,
                               size_t ripInstrOff,
                               const BYTE* absRipTarget,
                               bool loadQwordIntoRax)
{
    if (!target || !expect || !absRipTarget || ripInstrOff + 7u > stolen || stolen > 32u) {
        return nullptr;
    }
    if (!SafeBytesMatch(target, expect, stolen)) {
        return nullptr;
    }
    BYTE* stub = static_cast<BYTE*>(
        VirtualAlloc(nullptr, 64u, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!stub) {
        return nullptr;
    }

    size_t out = 0;
    if (ripInstrOff > 0u) {
        memcpy(stub + out, expect, ripInstrOff);
        out += ripInstrOff;
    }

    // movabs rax, absRipTarget
    stub[out + 0] = 0x48u;
    stub[out + 1] = 0xB8u;
    const uint64_t absAddr = reinterpret_cast<uint64_t>(absRipTarget);
    memcpy(stub + out + 2, &absAddr, sizeof(absAddr));
    out += 10u;

    if (loadQwordIntoRax) {
        // mov rax, qword ptr [rax]
        stub[out + 0] = 0x48u;
        stub[out + 1] = 0x8Bu;
        stub[out + 2] = 0x00u;
    } else {
        // cmp byte ptr [rax], 0
        stub[out + 0] = 0x80u;
        stub[out + 1] = 0x38u;
        stub[out + 2] = 0x00u;
    }
    out += 3u;

    const size_t suffixOff = ripInstrOff + 7u;
    const size_t suffixLen = stolen - suffixOff;
    if (suffixLen > 0u) {
        memcpy(stub + out, expect + suffixOff, suffixLen);
        out += suffixLen;
    }

    // jmp qword ptr [rip+0] -> target + stolen
    stub[out + 0] = 0xFFu;
    stub[out + 1] = 0x25u;
    memset(stub + out + 2, 0, 4u);
    const uint64_t resumeAddr = reinterpret_cast<uint64_t>(target + stolen);
    memcpy(stub + out + 6, &resumeAddr, sizeof(resumeAddr));
    out += 14u;

    FlushInstructionCache(GetCurrentProcess(), stub, out);
    MemoryBarrier();
    return stub;
}

void ReleaseRelocatedStubIfFailed(bool hookInstalled, void** ioRelocFn)
{
    if (!hookInstalled && ioRelocFn && *ioRelocFn) {
        VirtualFree(*ioRelocFn, 0, MEM_RELEASE);
        *ioRelocFn = nullptr;
    }
}

} // namespace

static void* __fastcall HookedQuadtreeGetNode(void* qt, int idx)
{
    return GuardQuadtreeGetNode(qt, idx, o_quadtreeGetNode, true);
}

static void* GuardCreateDevice(void* self, int deviceType, CreateDeviceFn targetFn)
{
    int effectiveType = deviceType;
    if (effectiveType != 2) {
        InterlockedIncrement(&g_createDeviceForcedDx11Count);
        if (H && H->log) {
            Logf("republicmp  [C3D_GUARD] Forcing DX11 deviceType=2 (config requested %d)", deviceType);
        }
        if (InterlockedIncrement(&g_createDeviceForcedLogs) <= kMaxC3dGuardDiagLogs) {
            DiagLog_Printf("C3D_DEV", "[C3D_GUARD] Forcing DX11 deviceType=2 (config requested %d)", deviceType);
        }
        effectiveType = 2;
    }
    return targetFn ? targetFn(self, effectiveType) : nullptr;
}

static void* __fastcall HookedCreateDevice(void* self, int deviceType)
{
    return GuardCreateDevice(self, deviceType, o_createDevice);
}

static bool WriteProtectedPatchBytes(BYTE* dst, const BYTE* src, size_t len, bool useVirtualProtect)
{
    if (!useVirtualProtect) {
        memcpy(dst, src, len);
        return true;
    }
    DWORD oldProt = 0;
    if (!VirtualProtect(dst, len, PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }
    memcpy(dst, src, len);
    DWORD dummy = 0;
    (void)VirtualProtect(dst, len, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), dst, len);
    MemoryBarrier();
    return true;
}

static bool ApplyExeNullBldTypePickPatchAt(BYTE* buf47, bool useVirtualProtect, bool* outAlreadyPatched)
{
    if (outAlreadyPatched) *outAlreadyPatched = false;
    if (!buf47 || !SafeBytesMatch(buf47, kExeBldPickLoadTypeExpect, sizeof(kExeBldPickLoadTypeExpect))) {
        return false;
    }
    BYTE* const patchSite = buf47 + sizeof(kExeBldPickLoadTypeExpect);
    if (SafeBytesMatch(patchSite, kExeBldPickNullGuardPatched, sizeof(kExeBldPickNullGuardPatched))) {
        if (outAlreadyPatched) *outAlreadyPatched = true;
        return true;
    }
    if (!SafeBytesMatch(patchSite, kExeBldPickNullGuardOrig, sizeof(kExeBldPickNullGuardOrig))) {
        return false;
    }
    return WriteProtectedPatchBytes(patchSite, kExeBldPickNullGuardPatched,
                                    sizeof(kExeBldPickNullGuardPatched), useVirtualProtect);
}

static void InstallExeC3dIatAndPickGuards(bool* outOkCreateDevice, bool* outOkBldPick)
{
    bool okQuadtree = false;
    bool okCreateDevice = false;
    bool okBldPick = false;
    bool bldPickAlready = false;
    if (g_exe) {
        okQuadtree = PatchIat(g_exe, "C3DDLL64.dll",
                              "?GetNode@C3D_QUADTREE@@QEAAPEAVC3D_QUADTREE_NODE@@H@Z",
                              reinterpret_cast<void*>(&HookedQuadtreeGetNode),
                              reinterpret_cast<void**>(&o_quadtreeGetNode),
                              "c3d C3D_QUADTREE::GetNode");
        okCreateDevice = PatchIat(g_exe, "C3DDLL64.dll",
                                  "?CreateDevice@C3D_MIDDLEPOINT@@QEAAPEAVC3DAPI_DEVICE@@W4_C3DAPI_DEVICE_TYPE@@@Z",
                                  reinterpret_cast<void*>(&HookedCreateDevice),
                                  reinterpret_cast<void**>(&o_createDevice),
                                  "c3d C3D_MIDDLEPOINT::CreateDevice");
        BYTE* const exeImg = g_exeBase ? g_exeBase : reinterpret_cast<BYTE*>(g_exe);
        okBldPick = ApplyExeNullBldTypePickPatchAt(
            exeImg + RVA_EXE_BLD_PICK_LOAD_TYPE, true, &bldPickAlready);
    }
    DiagLog_Printf("C3D_QUAD", "Quadtree GetNode IAT guard (0x%X): ok=%d orig=%p",
                   static_cast<unsigned>(IMPORT_QUADTREE_GET_NODE_RVA),
                   static_cast<int>(okQuadtree),
                   reinterpret_cast<void*>(o_quadtreeGetNode));
    DiagLog_Printf("C3D_DEV", "CreateDevice IAT guard (0x%X): ok=%d orig=%p",
                   static_cast<unsigned>(IMPORT_C3D_CREATE_DEVICE_RVA),
                   static_cast<int>(okCreateDevice),
                   reinterpret_cast<void*>(o_createDevice));
    DiagLog_Printf("C3D_BLDPICK",
                   "Building-pick NULL bldType guard (0x%X..0x%X): ok=%d alreadyPatched=%d",
                   static_cast<unsigned>(RVA_EXE_BLD_PICK_LOAD_TYPE),
                   static_cast<unsigned>(RVA_EXE_BLD_PICK_NULL_GUARD_PATCH + sizeof(kExeBldPickNullGuardPatched) - 1u),
                   static_cast<int>(okBldPick),
                   static_cast<int>(bldPickAlready));
    if (outOkCreateDevice) *outOkCreateDevice = okCreateDevice;
    if (outOkBldPick) *outOkBldPick = okBldPick;
}

static bool __fastcall HookedSound3dIsPlaying(BYTE* sound)
{
    return GuardSoundIsPlaying(sound, C3D_SOUND3D_INIT_FLAG_OFF, "C3D_SOUND3D::IsPlaying", nullptr);
}

static void __fastcall HookedSound3dSetVolume(BYTE* sound, float volume)
{
    GuardSoundVolume(sound, kSound3dVolOffsets, true, volume, "C3D_SOUND3D::SetVolume", nullptr, nullptr);
}

static void __fastcall HookedSound3dUpdateVolume(BYTE* sound)
{
    GuardSoundVolume(sound, kSound3dVolOffsets, false, 0.0f, "C3D_SOUND3D::UpdateVolume", nullptr, nullptr);
}

static void __fastcall HookedSound3dStop(BYTE* sound)
{
    GuardSoundStop(sound, C3D_SOUND3D_INIT_FLAG_OFF, "C3D_SOUND3D::Stop", nullptr);
}

static void __fastcall HookedSound3dPlay(BYTE* sound, bool loop)
{
    GuardSoundPlay(sound, loop, true, C3D_SOUND3D_INIT_FLAG_OFF, "C3D_SOUND3D::Play", o_sound3dPlayReloc, false);
}

static void __fastcall HookedSound3dRefresh(BYTE* sound,
                                            const float* v0, const float* v1,
                                            const float* v2, const float* v3,
                                            float distOrScale)
{
    GuardSound3dRefresh(sound, v0, v1, v2, v3, distOrScale, o_sound3dRefreshReloc, false);
}

static bool __fastcall HookedSound2dIsPlaying(BYTE* sound)
{
    return GuardSoundIsPlaying(sound, C3D_SOUND2D_INIT_FLAG_OFF, "C3D_SOUND2D::IsPlaying", nullptr);
}

static void __fastcall HookedSound2dSetVolume(BYTE* sound, float volume)
{
    GuardSoundVolume(sound, kSound2dVolOffsets, true, volume, "C3D_SOUND2D::SetVolume", nullptr, nullptr);
}

static void __fastcall HookedSound2dSetFreq(BYTE* sound, float freq)
{
    GuardSound2dSetFreq(sound, freq, nullptr);
}

static void __fastcall HookedSound2dStop(BYTE* sound)
{
    GuardSoundStop(sound, C3D_SOUND2D_INIT_FLAG_OFF, "C3D_SOUND2D::Stop", nullptr);
}

static void __fastcall HookedSound2dPlay(BYTE* sound, bool loop)
{
    GuardSoundPlay(sound, loop, false, C3D_SOUND2D_INIT_FLAG_OFF, "C3D_SOUND2D::Play", o_sound2dPlayReloc, false);
}

void C3dGuards_Bind(const TsmHost* host)
{
    TsmBind(host);
}

bool C3dGuards_Install(void)
{
    HMODULE hC3d = GetModuleHandleA("C3DDLL64.dll");
    if (!hC3d) {
        Logf("republicmp  C3D_GUARDS: C3DDLL64.dll not loaded yet - WaveFile, BMF & Sound guards skipped");
        return false;
    }
    BYTE* c3dBase = reinterpret_cast<BYTE*>(hC3d);
    g_c3dBase = c3dBase;
    g_c3dOperatorNew = reinterpret_cast<C3dAllocFn>(c3dBase + C3D_RVA_OPERATOR_NEW);

    const bool okWave = InstallInlineHook(
        c3dBase + C3D_RVA_WAVE_READ_MMIO,
        reinterpret_cast<void*>(&HookedWaveFileReadMMIO),
        reinterpret_cast<void**>(&o_waveReadMMIO),
        kWaveReadMmioExpect,
        sizeof(kWaveReadMmioExpect),
        "c3d WaveFile::ReadMMIO");

    const bool okBmf = InstallInlineHook(
        c3dBase + C3D_RVA_RENDER_BMF_VERTEX_BUFFER,
        reinterpret_cast<void*>(&HookedRenderBmfVertexBuffer),
        reinterpret_cast<void**>(&o_renderBmfVertexBuf),
        kRenderBmfVertexBufferExpect,
        sizeof(kRenderBmfVertexBufferExpect),
        "c3d RenderBMF_VertexBuffer");

    o_sound3dPlayReloc = reinterpret_cast<SoundPlayFn>(BuildRelocatedC3dRipStub(
        c3dBase + C3D_RVA_SOUND3D_PLAY, kSound3dPlayExpect, sizeof(kSound3dPlayExpect),
        6u, c3dBase + C3D_RVA_XAUDIO_INIT_FLAG, false));
    o_sound3dRefreshReloc = reinterpret_cast<Sound3dRefreshFn>(BuildRelocatedC3dRipStub(
        c3dBase + C3D_RVA_SOUND3D_REFRESH, kSound3dRefreshExpect, sizeof(kSound3dRefreshExpect),
        12u, c3dBase + C3D_RVA_SECURITY_COOKIE, true));
    o_sound2dPlayReloc = reinterpret_cast<SoundPlayFn>(BuildRelocatedC3dRipStub(
        c3dBase + C3D_RVA_SOUND2D_PLAY, kSound2dPlayExpect, sizeof(kSound2dPlayExpect),
        6u, c3dBase + C3D_RVA_XAUDIO_INIT_FLAG, false));

    const bool okS3dPlay = (o_sound3dPlayReloc != nullptr) && InstallInlineHook(
        c3dBase + C3D_RVA_SOUND3D_PLAY,
        reinterpret_cast<void*>(&HookedSound3dPlay),
        &g_unusedSoundTramp[0],
        kSound3dPlayExpect,
        sizeof(kSound3dPlayExpect),
        "c3d C3D_SOUND3D::Play");
    ReleaseRelocatedStubIfFailed(okS3dPlay, reinterpret_cast<void**>(&o_sound3dPlayReloc));

    const bool okS3dStop = InstallInlineHook(
        c3dBase + C3D_RVA_SOUND3D_STOP,
        reinterpret_cast<void*>(&HookedSound3dStop),
        &g_unusedSoundTramp[1],
        kSound3dStopExpect,
        sizeof(kSound3dStopExpect),
        "c3d C3D_SOUND3D::Stop");

    const bool okS3dRefresh = (o_sound3dRefreshReloc != nullptr) && InstallInlineHook(
        c3dBase + C3D_RVA_SOUND3D_REFRESH,
        reinterpret_cast<void*>(&HookedSound3dRefresh),
        &g_unusedSoundTramp[2],
        kSound3dRefreshExpect,
        sizeof(kSound3dRefreshExpect),
        "c3d C3D_SOUND3D::Refresh");
    ReleaseRelocatedStubIfFailed(okS3dRefresh, reinterpret_cast<void**>(&o_sound3dRefreshReloc));

    const bool okS3dIsPlaying = InstallInlineHook(
        c3dBase + C3D_RVA_SOUND3D_IS_PLAYING,
        reinterpret_cast<void*>(&HookedSound3dIsPlaying),
        &g_unusedSoundTramp[3],
        kSound3dIsPlayingExpect,
        sizeof(kSound3dIsPlayingExpect),
        "c3d C3D_SOUND3D::IsPlaying");

    const bool okS3dSetVol = InstallInlineHook(
        c3dBase + C3D_RVA_SOUND3D_SET_VOLUME,
        reinterpret_cast<void*>(&HookedSound3dSetVolume),
        &g_unusedSoundTramp[4],
        kSound3dSetVolumeExpect,
        sizeof(kSound3dSetVolumeExpect),
        "c3d C3D_SOUND3D::SetVolume");

    const bool okS3dUpdVol = InstallInlineHook(
        c3dBase + C3D_RVA_SOUND3D_UPDATE_VOLUME,
        reinterpret_cast<void*>(&HookedSound3dUpdateVolume),
        &g_unusedSoundTramp[5],
        kSound3dUpdateVolumeExpect,
        sizeof(kSound3dUpdateVolumeExpect),
        "c3d C3D_SOUND3D::UpdateVolume");

    const bool okS2dPlay = (o_sound2dPlayReloc != nullptr) && InstallInlineHook(
        c3dBase + C3D_RVA_SOUND2D_PLAY,
        reinterpret_cast<void*>(&HookedSound2dPlay),
        &g_unusedSoundTramp[6],
        kSound2dPlayExpect,
        sizeof(kSound2dPlayExpect),
        "c3d C3D_SOUND2D::Play");
    ReleaseRelocatedStubIfFailed(okS2dPlay, reinterpret_cast<void**>(&o_sound2dPlayReloc));

    const bool okS2dStop = InstallInlineHook(
        c3dBase + C3D_RVA_SOUND2D_STOP,
        reinterpret_cast<void*>(&HookedSound2dStop),
        &g_unusedSoundTramp[7],
        kSound2dStopExpect,
        sizeof(kSound2dStopExpect),
        "c3d C3D_SOUND2D::Stop");

    const bool okS2dIsPlaying = InstallInlineHook(
        c3dBase + C3D_RVA_SOUND2D_IS_PLAYING,
        reinterpret_cast<void*>(&HookedSound2dIsPlaying),
        &g_unusedSoundTramp[8],
        kSound2dIsPlayingExpect,
        sizeof(kSound2dIsPlayingExpect),
        "c3d C3D_SOUND2D::IsPlaying");

    const bool okS2dSetVol = InstallInlineHook(
        c3dBase + C3D_RVA_SOUND2D_SET_VOLUME,
        reinterpret_cast<void*>(&HookedSound2dSetVolume),
        &g_unusedSoundTramp[9],
        kSound2dSetVolumeExpect,
        sizeof(kSound2dSetVolumeExpect),
        "c3d C3D_SOUND2D::SetVolume");

    const bool okS2dSetFreq = InstallInlineHook(
        c3dBase + C3D_RVA_SOUND2D_SET_FREQ,
        reinterpret_cast<void*>(&HookedSound2dSetFreq),
        &g_unusedSoundTramp[10],
        kSound2dSetFreqExpect,
        sizeof(kSound2dSetFreqExpect),
        "c3d C3D_SOUND2D::SetFreq");

    const bool okSound3d = static_cast<bool>(
        static_cast<int>(okS3dPlay) & static_cast<int>(okS3dStop) &
        static_cast<int>(okS3dRefresh) & static_cast<int>(okS3dIsPlaying) &
        static_cast<int>(okS3dSetVol) & static_cast<int>(okS3dUpdVol));
    const bool okSound2d = static_cast<bool>(
        static_cast<int>(okS2dPlay) & static_cast<int>(okS2dStop) &
        static_cast<int>(okS2dIsPlaying) & static_cast<int>(okS2dSetVol) &
        static_cast<int>(okS2dSetFreq));

    bool okCreateDevice = false;
    bool okBldPick = false;
    InstallExeC3dIatAndPickGuards(&okCreateDevice, &okBldPick);

    Logf("republicmp  C3D_GUARDS: WaveFile::ReadMMIO=%d RenderBMF_VertexBuffer=%d Sound3D=%d Sound2D=%d CreateDevice=%d BldPick=%d (C3DDLL64=%p)",
         static_cast<int>(okWave), static_cast<int>(okBmf),
         static_cast<int>(okSound3d), static_cast<int>(okSound2d),
         static_cast<int>(okCreateDevice), static_cast<int>(okBldPick), c3dBase);
    return static_cast<bool>(
        static_cast<int>(okWave) & static_cast<int>(okBmf) &
        static_cast<int>(okSound3d) & static_cast<int>(okSound2d));
}

void* C3dGuards_InvokeQuadtreeGetNodeForTest(
    void* qt,
    int idx,
    void* (__fastcall* mockOrig)(void*, int))
{
    if (mockOrig != nullptr) {
        return GuardQuadtreeGetNode(qt, idx, mockOrig, false);
    }
    return GuardQuadtreeGetNode(qt, idx, o_quadtreeGetNode, o_quadtreeGetNode == nullptr);
}

long C3dGuards_InvokeWaveReadMmioForTest(unsigned char* waveFile,
                                         long (__fastcall* mockOrig)(unsigned char*),
                                         void* (__fastcall* mockAlloc)(size_t))
{
    WaveReadMmioFn prevOrig = o_waveReadMMIO;
    C3dAllocFn prevAlloc = g_c3dOperatorNew;
    o_waveReadMMIO = reinterpret_cast<WaveReadMmioFn>(mockOrig);
    g_c3dOperatorNew = mockAlloc;
    const HRESULT hr = HookedWaveFileReadMMIO(waveFile);
    o_waveReadMMIO = prevOrig;
    g_c3dOperatorNew = prevAlloc;
    return static_cast<long>(hr);
}

bool C3dGuards_InvokeRenderBmfForTest(unsigned char* mgr,
                                      unsigned char* font,
                                      void (__fastcall* mockOrig)(unsigned char*, unsigned char*))
{
    RenderBmfVertexBufferFn prevOrig = o_renderBmfVertexBuf;
    o_renderBmfVertexBuf = reinterpret_cast<RenderBmfVertexBufferFn>(mockOrig);
    const LONG before = InterlockedCompareExchange(&g_bmfSkipCount, 0, 0);
    HookedRenderBmfVertexBuffer(mgr, font);
    const LONG after = InterlockedCompareExchange(&g_bmfSkipCount, 0, 0);
    o_renderBmfVertexBuf = prevOrig;
    return after == before;
}

bool C3dGuards_InvokeSound3dIsPlayingForTest(unsigned char* sound,
                                             bool (__fastcall* mockOrig)(unsigned char*))
{
    return GuardSoundIsPlaying(sound, C3D_SOUND3D_INIT_FLAG_OFF, "C3D_SOUND3D::IsPlaying", mockOrig);
}

void C3dGuards_InvokeSound3dSetVolumeForTest(unsigned char* sound,
                                             float volume,
                                             void (__fastcall* mockOrig)(unsigned char*, float))
{
    GuardSoundVolume(sound, kSound3dVolOffsets, true, volume, "C3D_SOUND3D::SetVolume", mockOrig, nullptr);
}

void C3dGuards_InvokeSound3dUpdateVolumeForTest(unsigned char* sound,
                                                void (__fastcall* mockOrig)(unsigned char*))
{
    GuardSoundVolume(sound, kSound3dVolOffsets, false, 0.0f, "C3D_SOUND3D::UpdateVolume", nullptr, mockOrig);
}

void C3dGuards_InvokeSound3dStopForTest(unsigned char* sound,
                                        void (__fastcall* mockOrig)(unsigned char*))
{
    GuardSoundStop(sound, C3D_SOUND3D_INIT_FLAG_OFF, "C3D_SOUND3D::Stop", mockOrig);
}

void C3dGuards_InvokeSound3dPlayForTest(unsigned char* sound,
                                        bool loop,
                                        void (__fastcall* mockOrig)(unsigned char*, bool))
{
    GuardSoundPlay(sound, loop, true, C3D_SOUND3D_INIT_FLAG_OFF, "C3D_SOUND3D::Play", mockOrig, true);
}

void C3dGuards_InvokeSound3dRefreshForTest(
    unsigned char* sound,
    const float* v0, const float* v1,
    const float* v2, const float* v3,
    float distOrScale,
    void (__fastcall* mockOrig)(unsigned char*, const float*, const float*, const float*, const float*, float))
{
    GuardSound3dRefresh(sound, v0, v1, v2, v3, distOrScale, mockOrig, true);
}

bool C3dGuards_InvokeSound2dIsPlayingForTest(unsigned char* sound,
                                             bool (__fastcall* mockOrig)(unsigned char*))
{
    return GuardSoundIsPlaying(sound, C3D_SOUND2D_INIT_FLAG_OFF, "C3D_SOUND2D::IsPlaying", mockOrig);
}

void C3dGuards_InvokeSound2dSetVolumeForTest(unsigned char* sound,
                                             float volume,
                                             void (__fastcall* mockOrig)(unsigned char*, float))
{
    GuardSoundVolume(sound, kSound2dVolOffsets, true, volume, "C3D_SOUND2D::SetVolume", mockOrig, nullptr);
}

void C3dGuards_InvokeSound2dSetFreqForTest(unsigned char* sound,
                                           float freq,
                                           void (__fastcall* mockOrig)(unsigned char*, float))
{
    GuardSound2dSetFreq(sound, freq, mockOrig);
}

void C3dGuards_InvokeSound2dStopForTest(unsigned char* sound,
                                        void (__fastcall* mockOrig)(unsigned char*))
{
    GuardSoundStop(sound, C3D_SOUND2D_INIT_FLAG_OFF, "C3D_SOUND2D::Stop", mockOrig);
}

void C3dGuards_InvokeSound2dPlayForTest(unsigned char* sound,
                                        bool loop,
                                        void (__fastcall* mockOrig)(unsigned char*, bool))
{
    GuardSoundPlay(sound, loop, false, C3D_SOUND2D_INIT_FLAG_OFF, "C3D_SOUND2D::Play", mockOrig, true);
}

unsigned long C3dGuards_GetWaveClampCountForTest(void)
{
    return static_cast<unsigned long>(InterlockedCompareExchange(&g_waveClampCount, 0, 0));
}

unsigned long C3dGuards_GetBmfSkipCountForTest(void)
{
    return static_cast<unsigned long>(InterlockedCompareExchange(&g_bmfSkipCount, 0, 0));
}

unsigned long C3dGuards_GetSoundSkipCountForTest(void)
{
    return static_cast<unsigned long>(InterlockedCompareExchange(&g_soundSkipCount, 0, 0));
}

unsigned long C3dGuards_GetQuadtreeFallbackCountForTest(void)
{
    return static_cast<unsigned long>(InterlockedCompareExchange(&g_quadtreeFallbackCount, 0, 0));
}

void* C3dGuards_InvokeCreateDeviceForTest(
    void* self,
    int deviceType,
    void* (*origFn)(void*, int))
{
    const CreateDeviceFn target = (origFn != nullptr) ? origFn : o_createDevice;
    return GuardCreateDevice(self, deviceType, target);
}

uint32_t C3dGuards_GetCreateDeviceForcedDx11CountForTest(void)
{
    return static_cast<uint32_t>(InterlockedCompareExchange(&g_createDeviceForcedDx11Count, 0, 0));
}

bool C3dGuards_ApplyExeNullBldTypePickPatchForTest(unsigned char* buf47)
{
    return ApplyExeNullBldTypePickPatchAt(buf47, false, nullptr);
}

bool C3dGuards_IsExeNullBldTypePickPatchActive(const unsigned char* exeImage)
{
    if (!exeImage) return false;
    return SafeBytesMatch(exeImage + RVA_EXE_BLD_PICK_LOAD_TYPE,
                          kExeBldPickLoadTypeExpect,
                          sizeof(kExeBldPickLoadTypeExpect)) &&
           SafeBytesMatch(exeImage + RVA_EXE_BLD_PICK_NULL_GUARD_PATCH,
                          kExeBldPickNullGuardPatched,
                          sizeof(kExeBldPickNullGuardPatched));
}

void C3dGuards_ResetCountersForTest(void)
{
    InterlockedExchange(&g_waveClampLogs, 0);
    InterlockedExchange(&g_waveClampCount, 0);
    InterlockedExchange(&g_bmfSkipLogs, 0);
    InterlockedExchange(&g_bmfSkipCount, 0);
    InterlockedExchange(&g_soundSkipLogs, 0);
    InterlockedExchange(&g_soundSkipCount, 0);
    InterlockedExchange(&g_quadtreeFallbackLogs, 0);
    InterlockedExchange(&g_quadtreeFallbackCount, 0);
    InterlockedExchange(&g_createDeviceForcedLogs, 0);
    InterlockedExchange(&g_createDeviceForcedDx11Count, 0);
}
