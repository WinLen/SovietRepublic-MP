// SPDX-License-Identifier: GPL-3.0-only
// Settings sync: what players set in a building's window.
//
// Every SETTINGS_SCAN_INTERVAL_MS the buildings list is scanned for the
// fields in the table in settings_sync.cpp (all plain fields on the building
// object, all written directly by the window code - found through the window
// functions FUN_1406f8cc0 / FUN_140718fc0 / FUN_14071a540 / ... and the
// building save routine FUN_1401edc40). A field that changed is sent with the
// building's position and type category; the receiver finds its building the
// same way the demolition replay does, writes the value and, where the window
// does so too, runs the game's follow-up function (pipeline mode / resource:
// FUN_1401b7af0 or FUN_1401b7c00; auto purchase: FUN_1401754d0).
//
// Storage settings ("limit amount", "store this item") are per storage slot:
// slot+0x18 is a vector of 16-byte entries {Resource*, float share,
// float enabled}; a changed slot is sent whole.
//
//
//
// A change is only sent if the local player clicked (or held the button)
// within SETTINGS_CLICK_WINDOW_MS - a field the simulation changes by itself
// is recorded but not sent. As a last guard, a field sent more than
// SETTINGS_FLOOD_LIMIT times within SETTINGS_FLOOD_WINDOW_MS on one building
// stops being watched there (a player clicking through a storage list sends
// a change every click, so the limit is generous).
#pragma once

#include "tesmio_plugin.h"

#define SETTINGS_SCAN_INTERVAL_MS 250
#define SETTINGS_CLICK_WINDOW_MS 1500
#define SETTINGS_FLOOD_LIMIT 40
#define SETTINGS_FLOOD_WINDOW_MS 10000
#define SETTINGS_MAX_SLOT_ENTRIES 74
#define SETTINGS_WIRE_DATA_FLOATS 224 // 32 * 7 for citizen destinations (kMax=32, kStride=7), and 32 * 3 for slot entries
#define SETTINGS_RETRY_MS 15000      // receiver: how long a setting waits for its building

// Wire form (part of BuildSyncMsg).
struct SettingWire {
    int field;      // index into the field table, or SETTINGS_FIELD_SLOT
    int category;   // building type category (type+0x360)
    float pos[3];   // building position (+0x350)
    unsigned long long value;   // raw field bytes (fields up to 8 bytes)
    int slot;       // SETTINGS_FIELD_SLOT: storage slot index
    int count;      // SETTINGS_FIELD_SLOT: entries
    float data[SETTINGS_WIRE_DATA_FLOATS]; // slot: resIdx, share, enabled; composite: sliders; destinations: endpoints
};
static_assert(SETTINGS_MAX_SLOT_ENTRIES * 3 <= SETTINGS_WIRE_DATA_FLOATS,
              "SETTINGS_MAX_SLOT_ENTRIES triplets must fit inside SettingWire::data");
#define SETTINGS_FIELD_SLOT        1000
#define SETTINGS_FIELD_UPBRINGING  1002
#define SETTINGS_FIELD_BROADCAST   1003

void SettingsSync_Bind(const TsmHost* host);
bool SettingsSync_InstallHooks();
bool SettingsSync_IsSiteStopUiCallerRva(unsigned callerRva);
bool SettingsSync_IsSiteResumeUiCallerRva(unsigned callerRva);
bool SettingsSync_TestSiteCallFilter(BYTE* site, bool isStop, int stopVal, bool captureUi, unsigned callerRva);
void SettingsSync_TestSiteUiClick(BYTE* site, bool isStop, int stopVal, bool captureLocal);

// Per-frame (game thread, Present hook, after BuildSync_Tick): scans for local
// changes and applies received ones whose building exists.
void SettingsSync_Tick();

// A received setting (game thread, from BuildSync_Tick).
void SettingsSync_OnRemote(const SettingWire& w);

// True if the local player clicked (or held the left button) within
// SETTINGS_CLICK_WINDOW_MS - a change seen now was most likely made by them.
bool SettingsSync_ClickedRecently();

// Debug: log which bytes of a building a click changes ("FIELD_DIFF"), to
// find window settings that are not synced yet. Works without a session.
void SettingsSync_SetFieldDiff(bool on);

// Lockstep (lockstep/commands, main thread). Baseline records every watched
// field, storage slot and - for construction sites - the window's pay and
// stop flags (+608 rubles, +609 dollars, +879 stopped); Detect finds what the
// interface or a tool changed since, puts the old value back on this PC and
// hands each change over as a command (the same wire form as the replay
// multiplayer). ApplyCommand makes one on every PC: the field written with
// the window's own follow-up call, the pay flags through 160550(world,
// building, rubles, dollars), the stop flag through 160570(world, building,
// 1) or 161440(world, building). Citizen destination lists are not covered.
#define SETTINGS_FIELD_PAY 2000
#define SETTINGS_FIELD_STOP 2001
void SettingsSync_LockstepReset();
void SettingsSync_LockstepBaseline();
void SettingsSync_LockstepDetect();

// True when ConstructionWin (SOVIET64.exe 0x7C3301..0x7C3399) passively clamped
// BUILDING+0x11B8 ("Get citizens") on an under-construction residential building
// solely because the map lacks a Soviet and/or NATO border.
bool SettingsSync_IsPassiveGetCitizensBorderClamp(
    int category, float progress,
    unsigned char hasSovietBorder, unsigned char hasNatoBorder,
    int oldVal, int newVal);

// The words this sync carries itself on this building, with its follow-up
// steps (lockstep/building_switches leaves them to it): a building word at
// `offset`, and a storage slot's word (region 0 the slot's own bytes, 2 its
// +18 entries). A field watched only for other building categories is not
// this sync's on this building.
bool SettingsSync_OwnsBuildingWord(const BYTE* building, unsigned offset);
bool SettingsSync_OwnsSlotWord(const BYTE* building, unsigned slot, unsigned region, unsigned local);
bool SettingsSync_ApplyCommand(const SettingWire& w);
bool SettingsSync_GetFieldDiff();
