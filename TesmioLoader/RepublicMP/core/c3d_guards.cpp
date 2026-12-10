// SPDX-License-Identifier: GPL-3.0-only
#include "c3d_guards.h"
#include "diag_log.h"
#include "engine_rva.h"
#include "safe_mem.h"
#include "tesmio_plugin.h"

#include <mmsystem.h>
#include <mmreg.h>
#include <string.h>

typedef HRESULT (__fastcall* WaveReadMmioFn)(BYTE* waveFile);
typedef void*   (__fastcall* C3dAllocFn)(size_t bytes);
typedef void    (__fastcall* RenderBmfVertexBufferFn)(BYTE* mgr, BYTE* font);

static WaveReadMmioFn          o_waveReadMMIO        = nullptr;
static C3dAllocFn              g_c3dOperatorNew      = nullptr;
static RenderBmfVertexBufferFn o_renderBmfVertexBuf  = nullptr;

static volatile LONG g_waveClampLogs  = 0;
static volatile LONG g_waveClampCount = 0;
static volatile LONG g_bmfSkipLogs    = 0;
static volatile LONG g_bmfSkipCount   = 0;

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

void C3dGuards_Bind(const TsmHost* host)
{
    TsmBind(host);
}

bool C3dGuards_Install(void)
{
    HMODULE hC3d = GetModuleHandleA("C3DDLL64.dll");
    if (!hC3d) {
        Logf("republicmp  C3D_GUARDS: C3DDLL64.dll not loaded yet - WaveFile & BMF guards skipped");
        return false;
    }
    BYTE* c3dBase = reinterpret_cast<BYTE*>(hC3d);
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

    Logf("republicmp  C3D_GUARDS: WaveFile::ReadMMIO=%d RenderBMF_VertexBuffer=%d (C3DDLL64=%p)",
         static_cast<int>(okWave), static_cast<int>(okBmf), c3dBase);
    return okWave && okBmf;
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

unsigned long C3dGuards_GetWaveClampCountForTest(void)
{
    return static_cast<unsigned long>(InterlockedCompareExchange(&g_waveClampCount, 0, 0));
}

unsigned long C3dGuards_GetBmfSkipCountForTest(void)
{
    return static_cast<unsigned long>(InterlockedCompareExchange(&g_bmfSkipCount, 0, 0));
}

void C3dGuards_ResetCountersForTest(void)
{
    InterlockedExchange(&g_waveClampLogs, 0);
    InterlockedExchange(&g_waveClampCount, 0);
    InterlockedExchange(&g_bmfSkipLogs, 0);
    InterlockedExchange(&g_bmfSkipCount, 0);
}
