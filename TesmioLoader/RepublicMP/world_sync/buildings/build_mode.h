// SPDX-License-Identifier: GPL-3.0-only
// Construction mode of the small build window: pay with rubles, pay with
// dollars, or realistic construction - plus two more settings the placement
// copies into each new building. All four are ints on the world object
// (thisPtr = exe+0xA1EF20) and are saved in the save header next to the
// game speed.
//
//   +0xb20 (rub) != 0: build with rubles - completes the new building at once
//                      and pays in rubles; path tools pay pieces the same way
//   +0xb24 (usd) != 0: the same with dollars
//   both 0:            realistic - a construction site is placed
//   +0xb28 (b00):      residential/dorm "get citizens" setting copied into the
//                      new building (building+0x11b8):
//                      sign = on (+) / off (-); |value| % 100 = fill percent;
//                      |value| / 100 = source option (0 = Soviet, 1 = NATO,
//                      2 = local/other). 70 = on, 70%, option 0; -270 = off,
//                      70%, option 2.
//   +0xb2c (b04):      non-residential "auto purchase" setting read when a
//                      building is created (threshold / auto-buy fill level).
//   +0xc838:           auto-search construction offices toggle (BYTE).
//   +0xf6a0 / +0xf738: local UI pick/snap toggles (F4 near snap / F1 grid snap)
//                      captured into pickModes by BuildMode_Read(), but NEVER
//                      written by BuildMode_Write() — isolated explicitly by
//                      placement/road replay guards so local F1/F4 stay intact.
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
#ifndef WORLD_PICK_MODE_A_OFFSET
#define WORLD_PICK_MODE_A_OFFSET 0xF6A0u
#endif
#ifndef WORLD_PICK_MODE_B_OFFSET
#define WORLD_PICK_MODE_B_OFFSET 0xF738u
#endif

// Wire form (part of the build and road sync messages).
struct BuildMode {
    int rub; // +0xb20
    int usd; // +0xb24
    int b00; // +0xb28 (residential/dorm "get citizens")
    int b04; // +0xb2c (non-residential "auto purchase")
    unsigned char autoSearch;    // +0xc838 (auto-search construction offices)
    unsigned char hasAutoSearch; // 1 when autoSearch was populated by BuildMode_Read(); 0 preserves local 0xC838
    unsigned char pickModes;     // bit 0 = world+0xF6A0 (F4 near snap), bit 1 = world+0xF738 (F1 grid snap)
    unsigned char hasPickModes;  // 1 when pickModes was populated by BuildMode_Read()
};
static_assert(sizeof(BuildMode) == 20, "BuildMode wire size must remain 20 bytes");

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
    unsigned char pickA = 0;
    unsigned char pickB = 0;
    if (SafeReadPod((const unsigned char*)(w + WORLD_PICK_MODE_A_OFFSET), &pickA) &&
        SafeReadPod((const unsigned char*)(w + WORLD_PICK_MODE_B_OFFSET), &pickB)) {
        m.pickModes = static_cast<unsigned char>((pickA ? 0x01u : 0u) | (pickB ? 0x02u : 0u));
        m.hasPickModes = 1u;
    }
    return m;
}

static inline void BuildMode_WriteToBase(BYTE* exeBase, const BuildMode& m)
{
    if (!exeBase) return;
    BYTE* w = exeBase + BUILD_MODE_THIS_RVA;
    (void)SafeWritePod((int*)(w + BUILD_MODE_RUB_OFFSET), m.rub);
    (void)SafeWritePod((int*)(w + BUILD_MODE_USD_OFFSET), m.usd);
    (void)SafeWritePod((int*)(w + BUILD_MODE_B00_OFFSET), m.b00);
    (void)SafeWritePod((int*)(w + BUILD_MODE_B04_OFFSET), m.b04);
    if (m.hasAutoSearch != 0u) {
        (void)SafeWritePod((unsigned char*)(w + WORLD_AUTO_SEARCH_OFFICES_OFFSET), m.autoSearch);
    }
    // Intentionally do NOT write WORLD_PICK_MODE_A_OFFSET / WORLD_PICK_MODE_B_OFFSET here:
    // F1/F4 snap states are local UI toggles isolated explicitly by replay scope guards.
}

static void BuildMode_Write(const BuildMode& m)
{
    BuildMode_WriteToBase(g_exeBase, m);
}

static bool BuildMode_Equal(const BuildMode& a, const BuildMode& b)
{
    if (a.rub != b.rub || a.usd != b.usd || a.b00 != b.b00 || a.b04 != b.b04)
        return false;
    if (a.hasAutoSearch != 0u && b.hasAutoSearch != 0u && a.autoSearch != b.autoSearch)
        return false;
    return true;
}

// For the log: "rubles, get citizens on 70% opt 1, auto purchase 20, autoSearch=1".
static const char* BuildMode_Describe(const BuildMode& m, char* out, size_t outSize)
{
    const char* pay = (m.rub && m.usd) ? "rubles+dollars?" : m.rub ? "rubles" : m.usd ? "dollars" : "realistic";
    int a = m.b00 < 0 ? -m.b00 : m.b00;
    char autoBuf[24] = "";
    if (m.hasAutoSearch != 0u) {
        _snprintf_s(autoBuf, sizeof(autoBuf), _TRUNCATE, ", autoSearch=%u", (unsigned)m.autoSearch);
    }
    if (m.b00 == 0)
        _snprintf_s(out, outSize, _TRUNCATE, "%s, get citizens off, auto purchase %d%s", pay, m.b04, autoBuf);
    else
        _snprintf_s(out, outSize, _TRUNCATE, "%s, get citizens %s %d%% opt %d, auto purchase %d%s", pay,
                    m.b00 > 0 ? "on" : "off", a % 100, a / 100, m.b04, autoBuf);
    return out;
}
