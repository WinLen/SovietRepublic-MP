// SPDX-License-Identifier: GPL-3.0-only
// Construction mode of the small build window: pay with rubles, pay with
// dollars, or realistic construction - plus two more settings the placement
// copies into each new building. All four are ints on the world object
// (thisPtr = exe+0x9D4F10) and are saved in the save header next to the
// game speed.
//
//   +0xaf8  != 0: build with rubles - FUN_1402bade0 completes the new
//                 building at once and pays in rubles (FUN_140160550(.., 1, 0)),
//                 path tools pay their pieces the same way (FUN_1405258e0)
//   +0xafc  != 0: the same with dollars (FUN_140160550(.., 0, 1))
//   both 0:       realistic - a construction site is placed
//   +0xb00        auto purchase, copied into the new building (building+0x11b8,
//                 the window's "auto purchase"; FUN_1401754d0 applies it):
//                 sign = on (+) / off (-) - the window's checkbox just negates
//                 it (0x1400806DD); |value| % 100 = the threshold percent;
//                 |value| / 100 = which of the window's option buttons is
//                 selected (0, 1, 2 in order, 0x140080A46). 70 = on, 70%,
//                 option 0; -270 = off, 70%, option 2.
//   +0xb04        read when a building is created (fill level)
//
// A remote placement/path is replayed with the SENDER's mode: written here
// just before the replay and the local player's own restored right after,
// so the window keeps showing what the local player chose. Both sides pay
// for a replay; the client's balances are then overwritten by the host's
// (session/money).
#pragma once

#include "tesmio_plugin.h"
#include "../../core/safe_mem.h"

#define BUILD_MODE_THIS_RVA 0xA1EF20
#define BUILD_MODE_RUB_OFFSET 0xb20
#define BUILD_MODE_USD_OFFSET 0xb24
#define BUILD_MODE_B00_OFFSET 0xb28
#define BUILD_MODE_B04_OFFSET 0xb2c
#ifndef WORLD_AUTO_SEARCH_OFFICES_OFFSET
#define WORLD_AUTO_SEARCH_OFFICES_OFFSET 0xC838u
#endif

// Wire form (part of the build and road sync messages).
struct BuildMode {
    int rub; // +0xb20
    int usd; // +0xb24
    int b00; // +0xb28
    int b04; // +0xb2c
    unsigned char autoSearch;    // +0xc838 (auto-search construction offices)
    unsigned char hasAutoSearch; // 1 when autoSearch was populated by BuildMode_Read(); 0 preserves local 0xC838
    unsigned char _pad[2];
};

static BuildMode BuildMode_Read()
{
    BuildMode m = {};
    if (!g_exeBase) return m;
    const BYTE* w = g_exeBase + BUILD_MODE_THIS_RVA;
    (void)SafeReadPod((const int*)(w + BUILD_MODE_RUB_OFFSET), &m.rub);
    (void)SafeReadPod((const int*)(w + BUILD_MODE_USD_OFFSET), &m.usd);
    (void)SafeReadPod((const int*)(w + BUILD_MODE_B00_OFFSET), &m.b00);
    (void)SafeReadPod((const int*)(w + BUILD_MODE_B04_OFFSET), &m.b04);
    unsigned char autoVal = 0;
    if (SafeReadPod((const unsigned char*)(w + WORLD_AUTO_SEARCH_OFFICES_OFFSET), &autoVal)) {
        m.autoSearch = autoVal;
        m.hasAutoSearch = 1u;
    }
    return m;
}

static void BuildMode_Write(const BuildMode& m)
{
    if (!g_exeBase) return;
    BYTE* w = g_exeBase + BUILD_MODE_THIS_RVA;
    (void)SafeWritePod((int*)(w + BUILD_MODE_RUB_OFFSET), m.rub);
    (void)SafeWritePod((int*)(w + BUILD_MODE_USD_OFFSET), m.usd);
    (void)SafeWritePod((int*)(w + BUILD_MODE_B00_OFFSET), m.b00);
    (void)SafeWritePod((int*)(w + BUILD_MODE_B04_OFFSET), m.b04);
    if (m.hasAutoSearch != 0u) {
        (void)SafeWritePod((unsigned char*)(w + WORLD_AUTO_SEARCH_OFFICES_OFFSET), m.autoSearch);
    }
}

static bool BuildMode_Equal(const BuildMode& a, const BuildMode& b)
{
    if (a.rub != b.rub || a.usd != b.usd || a.b00 != b.b00 || a.b04 != b.b04)
        return false;
    if (a.hasAutoSearch != 0u && b.hasAutoSearch != 0u && a.autoSearch != b.autoSearch)
        return false;
    return true;
}

// For the log: "rubles, auto purchase on 70% option 1, fill 20, autoSearch=1".
static const char* BuildMode_Describe(const BuildMode& m, char* out, size_t outSize)
{
    const char* pay = (m.rub && m.usd) ? "rubles+dollars?" : m.rub ? "rubles" : m.usd ? "dollars" : "realistic";
    int a = m.b00 < 0 ? -m.b00 : m.b00;
    char autoBuf[24] = "";
    if (m.hasAutoSearch != 0u) {
        _snprintf_s(autoBuf, sizeof(autoBuf), _TRUNCATE, ", autoSearch=%u", (unsigned)m.autoSearch);
    }
    if (m.b00 == 0)
        _snprintf_s(out, outSize, _TRUNCATE, "%s, auto purchase off, fill %d%s", pay, m.b04, autoBuf);
    else
        _snprintf_s(out, outSize, _TRUNCATE, "%s, auto purchase %s %d%% option %d, fill %d%s", pay,
                    m.b00 > 0 ? "on" : "off", a % 100, a / 100, m.b04, autoBuf);
    return out;
}
