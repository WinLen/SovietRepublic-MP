// SPDX-License-Identifier: GPL-3.0-only
// C3DDLL64.dll runtime guards:
//   1) WaveFile::ReadMMIO (0x115020): guard fmt chunk size < 18 & clamp invalid cbSize
//      before XAudio2 CreateSourceVoice OOB memcpy (msvcrt.dll+0x7B289/0x7B280).
//   2) RenderBMF_VertexBuffer (0x0239D0): guard invalid/OOB glyph.page or null page texture
//      before SetTexture AV (C3DDLL64.dll+0x23BA4).
#pragma once

#include <stddef.h>
#include <stdint.h>

struct TsmHost;

void C3dGuards_Bind(const TsmHost* host);
bool C3dGuards_Install(void);

// Unit test seams (exercise exact hook logic on mock buffers / MMIO handles).
long C3dGuards_InvokeWaveReadMmioForTest(unsigned char* waveFile,
                                         long (__fastcall* mockOrig)(unsigned char*),
                                         void* (__fastcall* mockAlloc)(size_t));
bool C3dGuards_InvokeRenderBmfForTest(unsigned char* mgr,
                                      unsigned char* font,
                                      void (__fastcall* mockOrig)(unsigned char*, unsigned char*));
unsigned long C3dGuards_GetWaveClampCountForTest(void);
unsigned long C3dGuards_GetBmfSkipCountForTest(void);
void C3dGuards_ResetCountersForTest(void);
