// SPDX-License-Identifier: GPL-3.0-only
// C3DDLL64.dll runtime guards:
//   1) WaveFile::ReadMMIO (0x115020): guard fmt chunk size < 18 & clamp invalid cbSize
//      before XAudio2 CreateSourceVoice OOB memcpy (msvcrt.dll+0x7B289/0x7B280).
//   2) RenderBMF_VertexBuffer (0x0239D0): guard invalid/OOB glyph.page or null page texture
//      before SetTexture AV (C3DDLL64.dll+0x23BA4).
//   3) C3D_SOUND3D & C3D_SOUND2D voice methods (IsPlaying, SetVolume, UpdateVolume, SetFreq,
//      Stop, Play, Refresh): guard stale/reused C3D_SOUND* and IXAudio2SourceVoice* vtable
//      chains against worker-thread audio UAF crashes (C3DDLL64.dll+0xE9C78 <- SOVIET64.exe+0x6D812E),
//      plus NaN/Inf/Mach-1 Doppler frequency ratio clamping against xaudio2_9.DLL+0x32595 underflow.
//   4) C3D_QUADTREE::GetNode IAT guard (0x8B15D0): return a zeroed 72-byte dummy quadtree node
//      backed by a 64-byte dummy leaf block when m_nodes (+0x48) is null or idx is OOB.
//   5) C3D_MIDDLEPOINT::CreateDevice IAT guard (0x8B1EC8): force DX11 deviceType=2 when config
//      requests non-DX11 (e.g. DIRECTX11=0 -> deviceType=1), preventing CreateDevice NULL crash
//      at SOVIET64.exe+0x11BC65.
//   6) SOVIET64.exe+0x2CFE07 building-pick NULL bldType reorder patch (40B window 0x2CFE07..0x2CFE2E
//      after 7B anchor at 0x2CFE00): hoist vanilla's `test rcx, rcx; je 0x2D00D9` ahead of
//      `cmp [rcx+418h], eax` so buildings with NULL `[rbx+0x318]` skip cleanly instead of crashing.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "engine_rva.h"

struct TsmHost;

void C3dGuards_Bind(const TsmHost* host);
bool C3dGuards_Install(void);

// Unit test seams (exercise exact hook logic on mock buffers / MMIO handles / XAudio2 voices).
void* C3dGuards_InvokeQuadtreeGetNodeForTest(
    void* qt,
    int idx,
    void* (__fastcall* mockOrig)(void*, int) = nullptr);
long C3dGuards_InvokeWaveReadMmioForTest(unsigned char* waveFile,
                                         long (__fastcall* mockOrig)(unsigned char*),
                                         void* (__fastcall* mockAlloc)(size_t));
bool C3dGuards_InvokeRenderBmfForTest(unsigned char* mgr,
                                      unsigned char* font,
                                      void (__fastcall* mockOrig)(unsigned char*, unsigned char*));

bool C3dGuards_InvokeSound3dIsPlayingForTest(unsigned char* sound,
                                             bool (__fastcall* mockOrig)(unsigned char*));
void C3dGuards_InvokeSound3dSetVolumeForTest(unsigned char* sound,
                                             float volume,
                                             void (__fastcall* mockOrig)(unsigned char*, float));
void C3dGuards_InvokeSound3dUpdateVolumeForTest(unsigned char* sound,
                                                void (__fastcall* mockOrig)(unsigned char*));
void C3dGuards_InvokeSound3dStopForTest(unsigned char* sound,
                                        void (__fastcall* mockOrig)(unsigned char*));
void C3dGuards_InvokeSound3dPlayForTest(unsigned char* sound,
                                        bool loop,
                                        void (__fastcall* mockOrig)(unsigned char*, bool));
void C3dGuards_InvokeSound3dRefreshForTest(
    unsigned char* sound,
    const float* v0,
    const float* v1,
    const float* v2,
    const float* v3,
    float distOrScale,
    void (__fastcall* mockOrig)(unsigned char*, const float*, const float*, const float*, const float*, float));

bool C3dGuards_InvokeSound2dIsPlayingForTest(unsigned char* sound,
                                             bool (__fastcall* mockOrig)(unsigned char*));
void C3dGuards_InvokeSound2dSetVolumeForTest(unsigned char* sound,
                                             float volume,
                                             void (__fastcall* mockOrig)(unsigned char*, float));
void C3dGuards_InvokeSound2dSetFreqForTest(unsigned char* sound,
                                           float freq,
                                           void (__fastcall* mockOrig)(unsigned char*, float));
void C3dGuards_InvokeSound2dStopForTest(unsigned char* sound,
                                        void (__fastcall* mockOrig)(unsigned char*));
void C3dGuards_InvokeSound2dPlayForTest(unsigned char* sound,
                                        bool loop,
                                        void (__fastcall* mockOrig)(unsigned char*, bool));

unsigned long C3dGuards_GetWaveClampCountForTest(void);
unsigned long C3dGuards_GetBmfSkipCountForTest(void);
unsigned long C3dGuards_GetSoundSkipCountForTest(void);
unsigned long C3dGuards_GetQuadtreeFallbackCountForTest(void);
void* C3dGuards_InvokeCreateDeviceForTest(
    void* self,
    int deviceType,
    void* (*origFn)(void*, int) = nullptr);
uint32_t C3dGuards_GetCreateDeviceForcedDx11CountForTest(void);
bool C3dGuards_ApplyExeNullBldTypePickPatchForTest(unsigned char* buf47);
bool C3dGuards_IsExeNullBldTypePickPatchActive(const unsigned char* exeImage);
void C3dGuards_ResetCountersForTest(void);
