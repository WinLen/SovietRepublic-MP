// SPDX-License-Identifier: GPL-3.0-only
// See native_menu.h.
#include "native_menu.h"
#include "sync_block.h"
#include "lang.h"
#include "ui_common.h"
#include "../core/version.h"
#include "../core/diag_log.h"
#include "../core/plugin_conflict.h"
#include "../core/engine_rva.h"
#include "../session/save_sync.h"
#include "../session/smoke_driver.h"
#include "../session/two_states.h"
#include "../session/mod_sync.h"
#include "../determinism/determinism.h"
#include "../lockstep/lockstep_net.h"
#include "../transport/lan_discovery.h"
#include "../transport/steam_p2p.h"
#include "../transport/network.h"
#include "../game/save_load.h"
#include "../game/window_focus.h"
#include "imgui.h"

#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <climits>
#include <cmath>
#include <vector>
#include <string>

// SOVIET64.exe native menu constants (verified via disassembly of 0x140261400 & 0x14028AF60)
#define MENU_CALL_SITE_RVA      0x27CB17
#define MENU_BUILD_FN_RVA       0x2A6BE0

// SOVIET64.exe in-game Left Sidebar 'system' (Hammer & Sickle) tab constants
// (verified via disassembly of 0x14031E800, 0x140337450, 0x14021CC20)
#define SYSTAB_CALL_SITE_RVA    0x33D5A6
#define SYSTAB_BUILD_FN_RVA     0x3560C0
#define SYSTAB_ROOT_TITLE_RVA   0x3569EB  // 6-byte call [0x14086C880] drawing "Меню параметров" when C65C < 0
#define IMPORT_CREATE_TEX_RVA   0x8B1518
#define IMPORT_DRAW_BOX_RVA     0x8B18F8
#define IMPORT_PANEL_DRAW_RVA   0x8B1900
#define IMPORT_MOUSE_POS_RVA    0x8B1908
#define IMPORT_DRAW_TEXT_RVA    0x8B1920
#define IMPORT_GUI_YOFF_RVA     0x8B1CA8
#define FMT_WSTR_RVA            0x8FD6E0  // L"%ls"
#define GUI_SCALE_RVA           0x9DC08C
#define FONT_REGULAR_RVA        0x9DF338
#define FONT_HEADER_RVA         0x9E0368
#define FONT_MGR_RVA            0x9E0FC0
#define GUI_OBJ_RVA             0xA08070
#define GUI_DIM_W_RVA           0xA082F8
#define GUI_DIM_H_RVA           0xA082FC
#define GUI_POS_X_RVA           0xA08300
#define GUI_POS_Y_RVA           0xA08304
#define GUI_POS_Z_RVA           0xA08308
#define GUI_COLOR_RGBA_RVA      0xA0831C
#define BTN_FRAME_TEX_RVA       0xA29F78
#define MIDDLEPOINT_OBJ_RVA     0xA34D90
#define TEX_BIND_ARG_RVA        0xA34DC8
#define WINDOW_FOCUS_BYTE_RVA   0x9DC089
#define INPUT_OBJ_RVA           0xA9EC50
#define INPUT_LHELD_RVA         0xA9EF50
#define INPUT_LCLICK_RVA        0xA9EF51

#define SYSTAB_CHEAT_BYTE_OFF   0x0009
#define SYSTAB_PANEL_W_OFF      0xAE84
#define SYSTAB_PANEL_H_OFF      0xAE88
#define SYSTAB_TAB_PTR_OFF      WORLD_SYSTAB_TAB_PTR_OFFSET
#define SYSTAB_SUBTAB_IDX_OFF   WORLD_SYSTAB_SUBPAGE_OFFSET

#define MENU_ITEM_COUNT_OFFSET  0x11E0
#define MENU_ITEMS_OFFSET       0x11E4
#define MENU_ITEM_STRIDE        0x204   // wchar_t text[256] (0x200 bytes) + int iconFlag (4 bytes)
#define MENU_ITEM_MAX_SLOTS     28
#define MENU_TITLE_OFFSET       0x4E5C  // wchar_t title[256]
#define MENU_HAS_CONTINUE_OFF   0x505C  // BYTE: 1 if "Continue" save exists
#define MENU_CLICKED_FLAG_OFF   0x5068  // int: 1 if a button was clicked on the previous frame
#define MENU_CLICKED_IDX_OFF    0x506C  // int: index of the clicked button

typedef void (__fastcall* MainMenuBuildFn)(BYTE* menuObj);
typedef void (__fastcall* SystemTabBuildFn)(BYTE* menuObj);
typedef void (__cdecl* FnDrawTextFmt)(void* fontMgr, void* font, float x, float y,
                                      unsigned int colorARGB, const wchar_t* fmt, ...);
typedef int* (__fastcall* FnGetTextRect)(void* font, int* outRect, float x, float y, const wchar_t* text);
typedef void* (__fastcall* FnCreateManagedTex)(void* middlePoint, const char* relPath);
typedef int (__fastcall* FnTexLoadFile)(void* tex, const char* relPath, int a3, int a4, int a5, int a6);
typedef void (__fastcall* FnBindTex)(void* tex, int stage, void* arg);
typedef void (__fastcall* FnDrawBox)(void* guiObj, const int* rect, float s0, float s1,
                                     float u0, float u1, float v0, float v1);
typedef void (__fastcall* FnPanelDraw)(void* guiObj, float u0, float v0, float u1, float v1, float rot, bool flag);
typedef float* (__fastcall* FnGetMousePos)(void* inputObj, float* outPt);
typedef float (__fastcall* FnGetGuiYOff)(void* guiObj);
typedef bool (__fastcall* FnHasSound)(void* soundCfg, const char* name);
typedef const char* (__fastcall* FnGetSound)(void* soundCfg, const char* name);
typedef bool (__fastcall* FnPlaySound2D)(void* soundEngine, const char* soundPath, bool flag, float vol, const char* tag);

static MainMenuBuildFn g_origMainMenuBuild = nullptr;
static SystemTabBuildFn g_origSystemTabBuild = nullptr;
static BYTE* g_menuRelay = nullptr;
static bool g_inGameCoopSubTab = false;

enum NativeMenuPage {
    NATIVE_PAGE_ROOT = 0,
    NATIVE_PAGE_COOP_HUB = 1,
    NATIVE_PAGE_HOST = 2,
    NATIVE_PAGE_JOIN = 3,
    NATIVE_PAGE_SETTINGS = 4,
};

static NativeMenuPage g_nativePage = NATIVE_PAGE_ROOT;
static NativeMenuPage g_settingsReturnPage = NATIVE_PAGE_COOP_HUB;
static volatile bool g_hostOnNextLoad = false;
static bool g_delegatedToLaunchScreen = false;
static bool g_wasWorldLoaded = false;
static int g_lastScreenId = 1;

static char g_joinAddress[64] = "127.0.0.1";
static bool g_joinAddressInit = false;
static bool g_showManualJoinModal = false;
static bool g_overlayHovered = false;
static bool g_escWasDown = false;
static bool g_conflictBannerDismissed = false;

static std::vector<SteamFriendEntry> g_cachedFriends;
static ULONGLONG g_lastFriendsRefreshMs = 0;
static bool g_lanScanRunningForJoin = false;
static bool g_joinWasBusyLastFrame = false;
static ULONGLONG g_sidebarIpCopiedUntilMs = 0;
static int g_sidebarCopiedBtnIdx = -1;

void NativeMenu_Bind(const TsmHost* host)
{
    TsmBind(host);
    SmokeDriver_SetExeBase(g_exeBase);
}

bool NativeMenu_IsHostOnNextLoad(void)
{
    return g_hostOnNextLoad;
}

void NativeMenu_ClearHostOnNextLoad(void)
{
    g_hostOnNextLoad = false;
    g_delegatedToLaunchScreen = false;
    TwoStates_SetImportingSpSave(false);
    TwoStates_MountSaveBank(false);
}

void NativeMenu_SetHostOnNextLoadForTest(bool host)
{
    g_hostOnNextLoad = host;
}

int NativeMenu_GetActiveScreenId(void)
{
    if (!g_exeBase) return 0;
    int screenId = 0;
    DiagLog_BeginSafeSeh();
    __try {
        screenId = *(int*)(g_exeBase + MENU_OBJ_RVA + MENU_SCREEN_ID_OFF);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        screenId = 0;
    }
    DiagLog_EndSafeSeh();
    return screenId;
}

bool NativeMenu_WantsInput(void)
{
    return g_overlayHovered || g_showManualJoinModal;
}

static BYTE* GetMenuItemSlot(BYTE* menuObj, int idx)
{
    return menuObj + MENU_ITEMS_OFFSET + (size_t)idx * MENU_ITEM_STRIDE;
}

static void SetMenuItemText(BYTE* menuObj, int idx, const wchar_t* text)
{
    if (idx < 0 || idx >= MENU_ITEM_MAX_SLOTS) return;
    BYTE* slot = GetMenuItemSlot(menuObj, idx);
    memset(slot, 0, MENU_ITEM_STRIDE);
    wcsncpy_s((wchar_t*)slot, 256, text ? text : L"", _TRUNCATE);
}

static void SetMenuTitleText(BYTE* menuObj, const wchar_t* title)
{
    wchar_t* dst = (wchar_t*)(menuObj + MENU_TITLE_OFFSET);
    wcsncpy_s(dst, 256, title ? title : L"", _TRUNCATE);
}

std::wstring NativeMenu_Utf8ToWideSafe(const char* utf8)
{
    if (!utf8 || !utf8[0]) return std::wstring();
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (needed <= 1) return std::wstring();
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, utf8, -1, &out[0], needed) <= 0) {
        return std::wstring();
    }
    return out;
}

std::wstring NativeMenu_TruncateLabel(const std::wstring& text, size_t maxChars)
{
    if (maxChars == 0 || text.empty()) return std::wstring();
    if (text.size() <= maxChars) return text;
    if (maxChars <= 2) {
        size_t cut = maxChars;
        if (cut > 0 && text[cut - 1] >= 0xD800 && text[cut - 1] <= 0xDBFF) {
            --cut;
        }
        return text.substr(0, cut);
    }
    size_t cut = maxChars - 2;
    if (cut > 0 && text[cut - 1] >= 0xD800 && text[cut - 1] <= 0xDBFF) {
        --cut;
    }
    return text.substr(0, cut) + L"..";
}

static void RefreshFriendsIfNeeded(bool force)
{
    ULONGLONG now = GetTickCount64();
    if (force || SteamP2P_ConsumeHostProbeDirty() || now - g_lastFriendsRefreshMs > 1500) {
        g_lastFriendsRefreshMs = now;
        if (SteamP2P_IsAvailable()) {
            SteamP2P_GetOnlineFriends(g_cachedFriends);
        } else {
            g_cachedFriends.clear();
        }
    }
}

static std::vector<JoinPlanEntry> s_lastJoinEntries;

static void SetNativeMenuPage(NativeMenuPage nextPage)
{
    const NativeMenuPage prevPage = g_nativePage;
    if (prevPage == NATIVE_PAGE_JOIN && nextPage != NATIVE_PAGE_JOIN) {
        if (g_lanScanRunningForJoin) {
            LanDiscovery_StopScan();
            g_lanScanRunningForJoin = false;
        }
        s_lastJoinEntries.clear();
        g_showManualJoinModal = false;
        g_joinWasBusyLastFrame = false;
    }
    g_nativePage = nextPage;
    if (nextPage == NATIVE_PAGE_JOIN && prevPage != NATIVE_PAGE_JOIN) {
        s_lastJoinEntries.clear();
        SteamP2P_ResetHostProbes();
        LanDiscovery_StartScan();
        LanDiscovery_ProbeNow();
        g_lanScanRunningForJoin = true;
        g_joinWasBusyLastFrame = SaveSync_IsBusy();
        RefreshFriendsIfNeeded(true);
    }
}

static void CopyMySteamCodeToClipboard(void)
{
    if (!SteamP2P_IsAvailable()) return;
    const uint64_t sid = SteamP2P_GetLocalSteamId();
    if (sid == 0) return;
    char code[64] = {};
    _snprintf_s(code, sizeof(code), _TRUNCATE, "steam:%llu", static_cast<unsigned long long>(sid));
    if (UiCommon_CopyTextToClipboard(code)) {
        TwoStates_AddToast(Tr("Ваш код steam:<ID> скопирован в буфер обмена!",
                              "Your steam:<ID> code copied to clipboard!"), 1);
    } else {
        TwoStates_AddToast(Tr("Не удалось открыть буфер обмена",
                              "Clipboard is busy, copy manually"), 2);
    }
}

static void PasteAddressFromClipboard(void)
{
    std::string raw;
    if (!UiCommon_ReadTextFromClipboard(raw)) {
        TwoStates_AddToast(Tr("Буфер обмена пуст или недоступен", "Clipboard is empty or unavailable"), 2);
        return;
    }
    char normalized[64] = {};
    if (UiCommon_NormalizeClipboardJoinAddress(raw.c_str(), normalized, sizeof(normalized))) {
        strncpy_s(g_joinAddress, normalized, _TRUNCATE);
        TwoStates_AddToast(Tr("Адрес вставлен из буфера обмена", "Address pasted from clipboard"), 1);
    } else {
        TwoStates_AddToast(Tr("В буфере обмена нет корректного адреса", "Clipboard has no valid address"), 2);
    }
}

static bool StartJoinTargetFromMenu(const char* rawTarget)
{
    if (SaveSync_IsBusy()) return false;

    char normHost[64] = {};
    uint16_t parsedPort = 0;
    if (!NetworkNormalizeTargetAddress(rawTarget, normHost, sizeof(normHost), &parsedPort)) {
        TwoStates_AddToast(Tr("Некорректный адрес. Введите IP, IP:порт или steam:<ID>",
                              "Invalid address. Enter IP, IP:port or steam:<ID>"), 3);
        return false;
    }

    if (parsedPort != 0 && parsedPort != SAVE_SYNC_PORT && _strnicmp(normHost, "steam:", 6) != 0) {
        _snprintf_s(g_joinAddress, sizeof(g_joinAddress), _TRUNCATE, "%s:%u",
                    normHost, static_cast<unsigned int>(parsedPort));
    } else {
        strncpy_s(g_joinAddress, normHost, _TRUNCATE);
    }
    TwoStates_SetSavedJoinAddress(g_joinAddress);
    TwoStates_SaveSettings();

    g_showManualJoinModal = false;
    if (g_lanScanRunningForJoin) {
        LanDiscovery_StopScan();
        g_lanScanRunningForJoin = false;
    }
    DiagLog_Printf("UI", "Native Co-op Join menu: connecting to [%s]", g_joinAddress);
    SaveSync_StartClient(g_joinAddress);
    if (g_nativePage == NATIVE_PAGE_JOIN) {
        g_joinWasBusyLastFrame = true;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Page 1: CO-OP HUB ("КООПЕРАТИВ") — 4 short buttons
// ---------------------------------------------------------------------------
static void BuildCoopHubMenu(BYTE* menuObj, bool hasContinue, int clicked, int clickedIdx);
static void BuildHostSubMenu(BYTE* menuObj, bool hasContinue, int clicked, int clickedIdx);
static void BuildSettingsSubMenu(BYTE* menuObj, bool hasContinue, int clicked, int clickedIdx);
static void BuildJoinSubMenu(BYTE* menuObj, bool hasContinue, int clicked, int clickedIdx);

static void BuildCoopHubMenu(BYTE* menuObj, bool hasContinue, int clicked, int clickedIdx)
{
    if (clicked == 1) {
        if (clickedIdx == 0) {
            DiagLog_Printf("UI", "Co-op Hub: opened Host Server menu");
            SetNativeMenuPage(NATIVE_PAGE_HOST);
            BuildHostSubMenu(menuObj, hasContinue, 0, 0);
            return;
        } else if (clickedIdx == 1) {
            DiagLog_Printf("UI", "Co-op Hub: opened Join Server menu");
            SetNativeMenuPage(NATIVE_PAGE_JOIN);
            BuildJoinSubMenu(menuObj, hasContinue, 0, 0);
            return;
        } else if (clickedIdx == 2) {
            DiagLog_Printf("UI", "Co-op Hub: opened Co-op Settings menu");
            g_settingsReturnPage = NATIVE_PAGE_COOP_HUB;
            SetNativeMenuPage(NATIVE_PAGE_SETTINGS);
            BuildSettingsSubMenu(menuObj, hasContinue, 0, 0);
            return;
        } else if (clickedIdx == 3) {
            DiagLog_Printf("UI", "Co-op Hub: returned to Main Menu");
            SetNativeMenuPage(NATIVE_PAGE_ROOT);
            NativeMenu_ClearHostOnNextLoad();
            *(int*)(menuObj + MENU_CLICKED_FLAG_OFF) = 0;
            g_origMainMenuBuild(menuObj);
            return;
        }
    }

    *(int*)(menuObj + MENU_CLICKED_FLAG_OFF) = 0;
    g_origMainMenuBuild(menuObj);

    SetMenuTitleText(menuObj, TrW(L"КООПЕРАТИВ v" REPUBLICMP_VERSION_W, L"CO-OP v" REPUBLICMP_VERSION_W));
    SetMenuItemText(menuObj, 0, TrW(L"Создать сервер",  L"Host Server"));
    SetMenuItemText(menuObj, 1, TrW(L"Подключиться",    L"Join Server"));
    SetMenuItemText(menuObj, 2, TrW(L"Настройки коопа", L"Co-op Settings"));
    SetMenuItemText(menuObj, 3, TrW(L"<< Назад",        L"<< Back"));
    *(int*)(menuObj + MENU_ITEM_COUNT_OFFSET) = 4;
}

// ---------------------------------------------------------------------------
// Page 2: HOST SERVER ("СОЗДАТЬ СЕРВЕР") — only game start options + Settings
// All labels <= 20 chars so they fit cleanly inside the native button boxes!
// ---------------------------------------------------------------------------
enum HostMenuAction {
    HACT_CONTINUE = 0,
    HACT_LOAD_SAVE,
    HACT_IMPORT_SP_SAVE,
    HACT_NEW_CUSTOM,
    HACT_NEW_CAMPAIGN,
    HACT_OPEN_SETTINGS,
    HACT_BACK,
};

struct HostMenuEntry {
    HostMenuAction action;
    wchar_t label[256];
};

static void BuildHostSubMenu(BYTE* menuObj, bool hasContinue, int clicked, int clickedIdx)
{
    char latestCoopSave[128] = {};
    bool hasCoopContinue = TwoStates_GetLatestCoopSaveName(latestCoopSave, sizeof(latestCoopSave));

    std::vector<HostMenuEntry> entries;
    auto addEntry = [&](HostMenuAction act, const wchar_t* text) {
        HostMenuEntry e = {};
        e.action = act;
        wcsncpy_s(e.label, text, _TRUNCATE);
        entries.push_back(e);
    };

    auto populate = [&]() {
        entries.clear();
        if (hasCoopContinue) {
            addEntry(HACT_CONTINUE,       TrW(L"Продолжить кооп",    L"Continue Co-op"));
        }
        addEntry(HACT_LOAD_SAVE,          TrW(L"Кооп-сохранения",    L"Co-op Saves"));
        addEntry(HACT_IMPORT_SP_SAVE,     TrW(L"Импорт одиночного",  L"Import SP Save"));
        addEntry(HACT_NEW_CUSTOM,         TrW(L"Новая своя игра",    L"New Custom Game"));
        addEntry(HACT_NEW_CAMPAIGN,       TrW(L"Новая кампания",     L"New Campaign"));
        addEntry(HACT_OPEN_SETTINGS, (TwoStates_GetMode() == COOP_MODE_TWO_STATES)
            ? TrW(L"Настройки (2 гос.)", L"Settings (2 States)")
            : TrW(L"Настройки (1 гос.)", L"Settings (1 State)"));
        addEntry(HACT_BACK,               TrW(L"<< Назад",           L"<< Back"));
    };

    populate();

    if (clicked == 1 && clickedIdx >= 0 && clickedIdx < (int)entries.size()) {
        HostMenuAction act = entries[clickedIdx].action;
        if (act == HACT_CONTINUE && hasCoopContinue) {
            TwoStates_MountSaveBank(true);
            TwoStates_SetImportingSpSave(false);
            g_hostOnNextLoad = true;
            g_delegatedToLaunchScreen = false;
            SetNativeMenuPage(NATIVE_PAGE_ROOT);
            *(int*)(menuObj + MENU_CLICKED_FLAG_OFF) = 0;
            DiagLog_Printf("UI", "Native Co-op Host menu: continuing latest Co-op save [%s]", latestCoopSave);
            TriggerLoadSave(latestCoopSave);
            return;
        }

        int delegateIdx = -1;
        if (act == HACT_NEW_CAMPAIGN) {
            TwoStates_MountSaveBank(true);
            TwoStates_SetImportingSpSave(false);
            delegateIdx = hasContinue ? 1 : 0;
        } else if (act == HACT_NEW_CUSTOM) {
            TwoStates_MountSaveBank(true);
            TwoStates_SetImportingSpSave(false);
            delegateIdx = hasContinue ? 2 : 1;
        } else if (act == HACT_LOAD_SAVE) {
            TwoStates_MountSaveBank(true);
            TwoStates_SetImportingSpSave(false);
            delegateIdx = hasContinue ? 3 : 2;
        } else if (act == HACT_IMPORT_SP_SAVE) {
            TwoStates_MountSaveBank(false);
            TwoStates_SetImportingSpSave(true);
            delegateIdx = hasContinue ? 3 : 2;
        }

        if (delegateIdx >= 0) {
            g_hostOnNextLoad = true;
            g_delegatedToLaunchScreen = true;
            SetNativeMenuPage(NATIVE_PAGE_ROOT);
            *(int*)(menuObj + MENU_CLICKED_FLAG_OFF) = 1;
            *(int*)(menuObj + MENU_CLICKED_IDX_OFF)  = delegateIdx;
            DiagLog_Printf("UI", "Native Co-op Host menu: starting action %d (nativeIdx=%d) with HostOnNextLoad=1, importSp=%d",
                           (int)act, delegateIdx, TwoStates_IsImportingSpSave() ? 1 : 0);
            g_origMainMenuBuild(menuObj);
            return;
        }

        if (act == HACT_OPEN_SETTINGS) {
            g_settingsReturnPage = NATIVE_PAGE_HOST;
            SetNativeMenuPage(NATIVE_PAGE_SETTINGS);
            BuildSettingsSubMenu(menuObj, hasContinue, 0, 0);
            return;
        } else if (act == HACT_BACK) {
            SetNativeMenuPage(NATIVE_PAGE_COOP_HUB);
            BuildCoopHubMenu(menuObj, hasContinue, 0, 0);
            return;
        }
    }

    *(int*)(menuObj + MENU_CLICKED_FLAG_OFF) = 0;
    g_origMainMenuBuild(menuObj);
    populate();

    SetMenuTitleText(menuObj, TrW(L"СОЗДАТЬ СЕРВЕР", L"HOST SERVER"));
    int count = (int)entries.size();
    for (int i = 0; i < count; ++i) {
        SetMenuItemText(menuObj, i, entries[i].label);
    }
    *(int*)(menuObj + MENU_ITEM_COUNT_OFFSET) = count;
}

// ---------------------------------------------------------------------------
// Page 3: CO-OP SETTINGS ("НАСТРОЙКИ КООПА") — dedicated sub-menu for toggles
// Every label is <= 21 chars so nothing overflows native buttons!
// ---------------------------------------------------------------------------
enum SettingsMenuAction {
    SACT_MODE = 0,
    SACT_MAX_PLAYERS,
    SACT_HOT_JOIN,
    SACT_CAPITAL,
    SACT_BORDER_ORIENT,
    SACT_BORDER_WIDTH,
    SACT_MAP_BORDERS,
    SACT_SPEED_CONTROL,
    SACT_MODS,
    SACT_DLC_CHECK,
    SACT_SEND_LOGS,
    SACT_CRASH_REPORTS,
    SACT_LANG,
    SACT_BACK,
};

struct SettingsMenuEntry {
    SettingsMenuAction action;
    wchar_t label[256];
};

static void CycleMode0MaxPlayersAndSave()
{
    const int cur = TwoStates_GetMaxPlayers();
    int next = (cur >= REPUBLICMP_MAX_ONE_STATE_PLAYERS) ? 2 : (cur + 1);
    if (next < 2) next = 2;
    TwoStates_SetMaxPlayers(next);
    TwoStates_NotePreloadMaxPlayersEdited();
    TwoStates_SaveSettings();
}

static void ToggleMode0AllowHotJoinAndSave()
{
    const bool next = !TwoStates_GetAllowHotJoin();
    TwoStates_SetAllowHotJoin(next);
    TwoStates_SaveSettings();
    TwoStates_AddToast(Lang_HotJoinToast(next), next ? 1 : 0);
}

static void HandleMaxPlayersSettingClick()
{
    if (TwoStates_GetMode() == COOP_MODE_TWO_STATES) {
        TwoStates_AddToast(Lang_MaxPlayersLockedToast(), 2);
    } else {
        CycleMode0MaxPlayersAndSave();
    }
}

static void CycleSpeedControlModeAndToast()
{
    const int next = TwoStates_CycleSpeedControlMode();
    if (SaveSync_GetState() == SESSION_IDLE) {
        TwoStates_NotePreloadSpeedModeEdited();
    }
    TwoStates_AddToast(Lang_SpeedControlToast(next), 0);
}

bool NativeMenu_FormatSpeedControlSettingLabel(int mode, bool isEnglish,
                                               wchar_t* outBuf, size_t outCap)
{
    if (!outBuf || outCap == 0) return false;
    const wchar_t* src = Lang_SpeedControlMenuLabelWForLang(mode, isEnglish);
    const size_t len = wcslen(src);
    wcsncpy_s(outBuf, outCap, src, _TRUNCATE);
    return outCap > len;
}

void NativeMenu_FormatMaxPlayersSettingLabel(bool twoStates, int maxPlayers, bool isEnglish,
                                             wchar_t* outBuf, size_t outCap)
{
    if (!outBuf || outCap == 0) return;
    if (twoStates) {
        wcsncpy_s(outBuf, outCap,
                  isEnglish ? L"Players: 2 (locked)" : L"Игроков: 2 (2 гос.)",
                  _TRUNCATE);
    } else {
        _snwprintf_s(outBuf, outCap, _TRUNCATE,
                     isEnglish ? L"Max Players: %d" : L"Игроков: до %d",
                     maxPlayers);
    }
}

bool NativeMenu_ClickMaxPlayersSettingForTest(bool isEnglish, wchar_t* outLabel, size_t outCap)
{
    HandleMaxPlayersSettingClick();
    NativeMenu_FormatMaxPlayersSettingLabel(
        TwoStates_GetMode() == COOP_MODE_TWO_STATES,
        TwoStates_GetMaxPlayers(), isEnglish, outLabel, outCap);
    return true;
}

static void PopulateSettingsSubMenuEntries(std::vector<SettingsMenuEntry>& entries)
{
    entries.clear();
    auto addEntry = [&](SettingsMenuAction act, const wchar_t* text) {
        SettingsMenuEntry e = {};
        e.action = act;
        wcsncpy_s(e.label, text, _TRUNCATE);
        entries.push_back(e);
    };

    const bool twoStates = (TwoStates_GetMode() == COOP_MODE_TWO_STATES);
    addEntry(SACT_MODE, twoStates
        ? TrW(L"Режим: 2 государства", L"Mode: Two States")
        : TrW(L"Режим: 1 государство", L"Mode: One State"));

    const bool isEn = (Lang_Get() == MP_LANG_EN);
    if (twoStates) {
        wchar_t mpLocked[64] = {};
        NativeMenu_FormatMaxPlayersSettingLabel(true, TwoStates_GetMaxPlayers(), isEn,
                                                mpLocked, sizeof(mpLocked) / sizeof(mpLocked[0]));
        addEntry(SACT_MAX_PLAYERS, mpLocked);

        const bool fullCap = TwoStates_GetFullStartingCapital();
        addEntry(SACT_CAPITAL, fullCap
            ? TrW(L"Казна: 100% каждому", L"Budget: 100% Each")
            : TrW(L"Казна: Делить 50/50", L"Budget: Split 50/50"));

        const bool isDiag = (TwoStates_GetBorderOrientation() == COOP_BORDER_DIAGONAL);
        addEntry(SACT_BORDER_ORIENT, isDiag
            ? TrW(L"Граница: Диагональ", L"Border: Diagonal")
            : TrW(L"Граница: По центру", L"Border: Center"));

        wchar_t bwLine[64] = {};
        const int bw = (int)std::lround(TwoStates_GetBorderHalfWidth());
        _snwprintf_s(bwLine, _TRUNCATE,
                     TrW(L"Погранзона: %d м", L"Border Zone: %d m"), bw);
        addEntry(SACT_BORDER_WIDTH, bwLine);
    } else {
        wchar_t mpLine[64] = {};
        NativeMenu_FormatMaxPlayersSettingLabel(false, TwoStates_GetMaxPlayers(), isEn,
                                                mpLine, sizeof(mpLine) / sizeof(mpLine[0]));
        addEntry(SACT_MAX_PLAYERS, mpLine);
        addEntry(SACT_HOT_JOIN, Lang_HotJoinToggleLabelW(TwoStates_GetAllowHotJoin()));
    }

    const bool expandBorders = TwoStates_GetExpandBorders();
    addEntry(SACT_MAP_BORDERS, expandBorders
        ? TrW(L"Карта: Вся без границ", L"Map: Full Borderless")
        : TrW(L"Карта: 20x20 граница", L"Map: 20x20 w/ Borders"));

    wchar_t speedLine[64] = {};
    NativeMenu_FormatSpeedControlSettingLabel(TwoStates_GetSpeedControlMode(), isEn,
                                              speedLine, sizeof(speedLine) / sizeof(speedLine[0]));
    addEntry(SACT_SPEED_CONTROL, speedLine);

    const ModPackMode pm = ModSync_GetPackMode();
    if (pm == MOD_PACK_HOST_ONLY) {
        addEntry(SACT_MODS, TrW(L"Моды: Моды Хоста", L"Mods: Host Mods"));
    } else if (pm == MOD_PACK_SAVE_ONLY) {
        addEntry(SACT_MODS, TrW(L"Моды: Только из сейва", L"Mods: Save Only"));
    } else {
        addEntry(SACT_MODS, TrW(L"Моды: Без модов (Ваниль)", L"Mods: Vanilla (0 Mods)"));
    }

    addEntry(SACT_DLC_CHECK, SaveSync_GetDlcCheck()
        ? TrW(L"Проверка DLC: ВКЛ",  L"DLC Check: ON")
        : TrW(L"Проверка DLC: ВЫКЛ", L"DLC Check: OFF"));

    addEntry(SACT_SEND_LOGS, TwoStates_GetSendClientLogs()
        ? TrW(L"Логи Хосту: ВКЛ",  L"Logs to Host: ON")
        : TrW(L"Логи Хосту: ВЫКЛ", L"Logs to Host: OFF"));

    addEntry(SACT_CRASH_REPORTS, TwoStates_GetUploadCrashReports()
        ? TrW(L"Краш-логи: ВКЛ",  L"Crash Logs: ON")
        : TrW(L"Краш-логи: ВЫКЛ", L"Crash Logs: OFF"));

    addEntry(SACT_LANG, isEn ? L"Language: English" : L"Язык: Русский");
    addEntry(SACT_BACK, TrW(L"<< Готово", L"<< Done"));
}

static bool HandleSettingsSubMenuClick(SettingsMenuAction act, BYTE* menuObj, bool hasContinue)
{
    if (act == SACT_MODE) {
        const bool twoStates = (TwoStates_GetMode() == COOP_MODE_TWO_STATES);
        TwoStates_SetMode(twoStates ? COOP_MODE_ONE_STATE : COOP_MODE_TWO_STATES);
        TwoStates_SaveSettings();
    } else if (act == SACT_MAX_PLAYERS) {
        HandleMaxPlayersSettingClick();
    } else if (act == SACT_HOT_JOIN) {
        ToggleMode0AllowHotJoinAndSave();
    } else if (act == SACT_CAPITAL) {
        TwoStates_SetFullStartingCapital(!TwoStates_GetFullStartingCapital());
        TwoStates_SaveSettings();
    } else if (act == SACT_BORDER_ORIENT) {
        const int next = (TwoStates_GetBorderOrientation() == COOP_BORDER_DIAGONAL)
            ? COOP_BORDER_VERTICAL
            : COOP_BORDER_DIAGONAL;
        TwoStates_SetBorderOrientation(next);
        TwoStates_NotePreloadBorderSettingEdited(true, false);
        TwoStates_SaveSettings();
        TwoStates_AddToast((next == COOP_BORDER_DIAGONAL)
            ? Tr("Граница 2 гос.: по диагонали с нижнего левого угла на верхний правый",
                 "2-State border: diagonal from bottom-left corner to top-right corner")
            : Tr("Граница 2 гос.: по центру карты с севера на юг (Запад / Восток)",
                 "2-State border: center of map North-South (West / East)"), 0);
    } else if (act == SACT_BORDER_WIDTH) {
        const float cur = TwoStates_GetBorderHalfWidth();
        float next = 150.0f;
        if (cur < 200.0f) next = 250.0f;
        else if (cur < 400.0f) next = 500.0f;
        else if (cur < 800.0f) next = 1000.0f;
        TwoStates_SetBorderHalfWidth(next);
        TwoStates_NotePreloadBorderSettingEdited(false, true);
        TwoStates_SaveSettings();
    } else if (act == SACT_MAP_BORDERS) {
        TwoStates_SetExpandBorders(!TwoStates_GetExpandBorders());
        TwoStates_SaveSettings();
    } else if (act == SACT_SPEED_CONTROL) {
        CycleSpeedControlModeAndToast();
    } else if (act == SACT_MODS) {
        ModSync_CyclePackMode();
        const ModPackMode pm = ModSync_GetPackMode();
        if (pm == MOD_PACK_HOST_ONLY) {
            TwoStates_AddToast(Tr("Моды: Подписанные игровые моды Хоста и сейва (Клиент подтверждает загрузку)",
                                  "Mods: Host's subscribed gameplay & save mods (Client confirms download)"), 0);
        } else if (pm == MOD_PACK_SAVE_ONLY) {
            TwoStates_AddToast(Tr("Моды: Только моды, использованные в текущем сохранении или мире",
                                  "Mods: Only mods used in the active save or world"), 0);
        } else {
            TwoStates_AddToast(Tr("Моды: Ваниль (0 модов Мастерской — без загрузок для друзей)",
                                  "Mods: Vanilla (0 Workshop mods — zero downloads for friends)"), 0);
        }
    } else if (act == SACT_DLC_CHECK) {
        SaveSync_SetDlcCheck(!SaveSync_GetDlcCheck());
        TwoStates_SaveSettings();
    } else if (act == SACT_SEND_LOGS) {
        const bool next = !TwoStates_GetSendClientLogs();
        TwoStates_SetSendClientLogs(next);
        TwoStates_SaveSettings();
        TwoStates_AddToast(next
            ? Tr("Авто-отправка логов Хосту включена (при рассинхроне, вылете и выходе)",
                 "Auto-upload of client logs to Host enabled (on desync, crash & disconnect)")
            : Tr("Авто-отправка логов Хосту отключена",
                 "Auto-upload of client logs to Host disabled"), next ? 1 : 0);
    } else if (act == SACT_CRASH_REPORTS) {
        const bool next = !TwoStates_GetUploadCrashReports();
        TwoStates_SetUploadCrashReports(next);
        TwoStates_SaveSettings();
        TwoStates_AddToast(next
            ? Tr("Авто-отправка отчётов о вылетах и рассинхроне включена",
                 "Auto-upload of crash & desync reports enabled")
            : Tr("Авто-отправка отчётов о вылетах отключена",
                 "Auto-upload of crash & desync reports disabled"), next ? 1 : 0);
    } else if (act == SACT_LANG) {
        Lang_Toggle();
        TwoStates_SaveSettings();
    } else if (act == SACT_BACK) {
        SetNativeMenuPage(g_settingsReturnPage);
        if (g_nativePage == NATIVE_PAGE_HOST) {
            BuildHostSubMenu(menuObj, hasContinue, 0, 0);
        } else {
            BuildCoopHubMenu(menuObj, hasContinue, 0, 0);
        }
        return true;
    }
    return false;
}

static void BuildSettingsSubMenu(BYTE* menuObj, bool hasContinue, int clicked, int clickedIdx)
{
    std::vector<SettingsMenuEntry> entries;
    PopulateSettingsSubMenuEntries(entries);

    if (clicked == 1 && clickedIdx >= 0 && clickedIdx < (int)entries.size()) {
        if (HandleSettingsSubMenuClick(entries[clickedIdx].action, menuObj, hasContinue)) {
            return;
        }
    }

    *(int*)(menuObj + MENU_CLICKED_FLAG_OFF) = 0;
    g_origMainMenuBuild(menuObj);
    PopulateSettingsSubMenuEntries(entries);

    SetMenuTitleText(menuObj, TrW(L"НАСТРОЙКИ КООПА", L"CO-OP SETTINGS"));
    const int count = (int)entries.size();
    for (int i = 0; i < count; ++i) {
        SetMenuItemText(menuObj, i, entries[i].label);
    }
    *(int*)(menuObj + MENU_ITEM_COUNT_OFFSET) = count;
}

// ---------------------------------------------------------------------------
// Page 4: JOIN SERVER ("ПОДКЛЮЧЕНИЕ") — short labels <= 21 chars
// ---------------------------------------------------------------------------
static std::string SanitizeMenuLabelText(const char* raw)
{
    if (!raw || !raw[0]) return std::string();
    std::string out;
    out.reserve(strlen(raw));
    bool prevSpace = true;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(raw); *p != '\0'; ++p) {
        if (*p < 0x20u || *p == 0x7Fu || *p == ' ') {
            if (!prevSpace) {
                out.push_back(' ');
                prevSpace = true;
            }
        } else {
            out.push_back(static_cast<char>(*p));
            prevSpace = false;
        }
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

static std::wstring FormatJoinRowWithPlayerCounts(const wchar_t* prefix, const std::string& bodyUtf8,
                                                  uint8_t curPlayers, uint8_t maxPlayers)
{
    const std::wstring wPrefix = prefix ? std::wstring(prefix) : std::wstring();
    std::wstring wSuffix;
    if (maxPlayers > 0) {
        const unsigned uMax = static_cast<unsigned>(maxPlayers);
        const unsigned uCur = static_cast<unsigned>(curPlayers > 0 ? curPlayers : 1u);
        wchar_t sfxBuf[16] = {};
        _snwprintf_s(sfxBuf, _TRUNCATE, L" [%u/%u]", uCur, uMax);
        wSuffix = sfxBuf;
    }
    const size_t reserved = wPrefix.size() + wSuffix.size();
    const size_t bodyBudget = (reserved < NATIVE_JOIN_MAX_LABEL_CHARS)
        ? (NATIVE_JOIN_MAX_LABEL_CHARS - reserved)
        : 0u;
    const std::wstring wBody = NativeMenu_TruncateLabel(NativeMenu_Utf8ToWideSafe(bodyUtf8.c_str()), bodyBudget);
    return wPrefix + wBody + wSuffix;
}

std::wstring NativeMenu_FormatLanHostLabel(const LanHostEntry& host)
{
    const bool versionMismatch = !host.protocolMatch ||
        (host.version[0] != '\0' && strcmp(host.version, REPUBLICMP_VERSION) != 0);
    const bool isFull = (host.maxPlayers > 0 && host.curPlayers >= host.maxPlayers);

    const wchar_t* prefix = L"[LAN] ";
    if (versionMismatch) {
        prefix = L"[!ver] ";
    } else if (isFull) {
        prefix = L"[Full] ";
    } else if (host.sameMachine || strcmp(host.connectIp, "127.0.0.1") == 0) {
        prefix = L"[PC] ";
    } else if (host.pathKind == LanAdapterKind::VirtualVpn) {
        prefix = L"[VPN] ";
    }

    std::string body = SanitizeMenuLabelText(host.hostName);
    if (body.empty()) body = SanitizeMenuLabelText(host.connectIp);

    return FormatJoinRowWithPlayerCounts(prefix, body, host.curPlayers, host.maxPlayers);
}

std::wstring NativeMenu_FormatSteamFriendLabel(const NativeMenuFriendInfo& friendInfo)
{
    const bool isFull = (friendInfo.maxPlayers > 0 && friendInfo.curPlayers >= friendInfo.maxPlayers);
    const wchar_t* prefix = isFull ? L"[Full] " : L"[Steam] ";
    const std::string cleanName = SanitizeMenuLabelText(friendInfo.name);
    return FormatJoinRowWithPlayerCounts(prefix, cleanName, friendInfo.curPlayers, friendInfo.maxPlayers);
}

bool NativeMenu_FormatConnectTarget(const LanHostEntry& host, char* outTarget, size_t outCap)
{
    if (!outTarget || outCap == 0) return false;
    outTarget[0] = '\0';
    const char* ip = (host.sameMachine || strcmp(host.connectIp, "127.0.0.1") == 0)
        ? "127.0.0.1"
        : host.connectIp;
    if (!ip || !ip[0]) return false;
    if (host.tcpPort != 0 && host.tcpPort != SAVE_SYNC_PORT) {
        _snprintf_s(outTarget, outCap, _TRUNCATE, "%s:%u", ip, static_cast<unsigned int>(host.tcpPort));
    } else {
        _snprintf_s(outTarget, outCap, _TRUNCATE, "%s", ip);
    }
    return outTarget[0] != '\0';
}

static JoinPlanEntry MakePlanEntry(JoinMenuActionKind kind, uint64_t steamId,
                                   const char* connectTarget, const std::wstring& label)
{
    JoinPlanEntry e = {};
    e.kind = kind;
    e.steamId = steamId;
    if (connectTarget && connectTarget[0]) {
        strncpy_s(e.connectTarget, connectTarget, _TRUNCATE);
    }
    e.label = NativeMenu_TruncateLabel(label, NATIVE_JOIN_MAX_LABEL_CHARS);
    return e;
}

static std::vector<JoinPlanEntry> BuildFixedJoinTail(const char* currentJoinAddress, bool isEnglish)
{
    const char* addr = (currentJoinAddress && currentJoinAddress[0]) ? currentJoinAddress : "127.0.0.1";
    std::wstring connectLabel;
    if (_strnicmp(addr, "steam:", 6) == 0) {
        connectLabel = isEnglish ? L"Join via SteamID" : L"Войти по SteamID";
    } else {
        connectLabel = (isEnglish ? L"Join: " : L"Войти: ") + NativeMenu_Utf8ToWideSafe(addr);
    }

    std::vector<JoinPlanEntry> tail;
    tail.reserve(5);
    tail.push_back(MakePlanEntry(JOIN_ACT_CONNECT_ADDR, 0, addr, connectLabel));
    tail.push_back(MakePlanEntry(JOIN_ACT_TYPE_MANUAL, 0, nullptr,
                                 isEnglish ? L"Enter IP / SteamID" : L"Ввести IP / SteamID"));
    tail.push_back(MakePlanEntry(JOIN_ACT_PASTE_CLIPBOARD, 0, nullptr,
                                 isEnglish ? L"Paste Clipboard" : L"Вставить из буфера"));
    tail.push_back(MakePlanEntry(JOIN_ACT_REFRESH_HOSTS, 0, nullptr,
                                 isEnglish ? L"Refresh Hosts" : L"Обновить хостов"));
    tail.push_back(MakePlanEntry(JOIN_ACT_BACK, 0, nullptr,
                                 isEnglish ? L"<< Back" : L"<< Назад"));
    return tail;
}

static int SelectSamePcHostIndex(const std::vector<LanHostEntry>& lanHosts)
{
    int bestIdx = -1;
    for (size_t i = 0; i < lanHosts.size(); ++i) {
        const LanHostEntry& h = lanHosts[i];
        const bool isSamePc = h.sameMachine || strcmp(h.connectIp, "127.0.0.1") == 0;
        if (!isSamePc) continue;
        if (bestIdx < 0) {
            bestIdx = static_cast<int>(i);
            continue;
        }
        const LanHostEntry& cur = lanHosts[static_cast<size_t>(bestIdx)];
        if (h.protocolMatch != cur.protocolMatch) {
            if (h.protocolMatch) bestIdx = static_cast<int>(i);
            continue;
        }
        const bool hLoop = (strcmp(h.connectIp, "127.0.0.1") == 0);
        const bool curLoop = (strcmp(cur.connectIp, "127.0.0.1") == 0);
        if (hLoop != curLoop) {
            if (hLoop) bestIdx = static_cast<int>(i);
            continue;
        }
        if (h.lastSeenMs > cur.lastSeenMs) {
            bestIdx = static_cast<int>(i);
        }
    }
    return bestIdx;
}

static bool IsDuplicateRemoteHost(const std::vector<JoinPlanEntry>& head, const LanHostEntry& candidate)
{
    for (const auto& ex : head) {
        if (ex.kind != JOIN_ACT_LAN_HOST) continue;
        if (candidate.serverGuid != 0 && ex.lanHost.serverGuid == candidate.serverGuid) return true;
        if (strcmp(ex.lanHost.connectIp, candidate.connectIp) == 0 &&
            ex.lanHost.tcpPort == candidate.tcpPort) {
            return true;
        }
    }
    return false;
}

std::vector<JoinPlanEntry> NativeMenu_PlanJoinEntries(
    bool localPcHostWaiting,
    const std::vector<LanHostEntry>& lanHosts,
    bool steamAvailable,
    const std::vector<NativeMenuFriendInfo>& steamFriends,
    const char* currentJoinAddress,
    bool isEnglish,
    int maxSlots)
{
    if (maxSlots <= 0) return {};

    std::vector<JoinPlanEntry> fixedTail = BuildFixedJoinTail(currentJoinAddress, isEnglish);
    if (maxSlots <= static_cast<int>(fixedTail.size())) {
        const size_t start = fixedTail.size() - static_cast<size_t>(maxSlots);
        return std::vector<JoinPlanEntry>(fixedTail.begin() + static_cast<ptrdiff_t>(start), fixedTail.end());
    }

    const size_t hostBudget = static_cast<size_t>(maxSlots) - fixedTail.size();
    std::vector<JoinPlanEntry> head;
    size_t actualHostCount = 0;

    const int samePcIdx = SelectSamePcHostIndex(lanHosts);
    if (samePcIdx >= 0) {
        JoinPlanEntry e = MakePlanEntry(JOIN_ACT_LAN_HOST, 0, nullptr,
                                        NativeMenu_FormatLanHostLabel(lanHosts[static_cast<size_t>(samePcIdx)]));
        e.lanHost = lanHosts[static_cast<size_t>(samePcIdx)];
        e.lanHost.sameMachine = true;
        if (NativeMenu_FormatConnectTarget(e.lanHost, e.connectTarget, sizeof(e.connectTarget))) {
            head.push_back(e);
            ++actualHostCount;
        }
    } else if (localPcHostWaiting && head.size() < hostBudget) {
        head.push_back(MakePlanEntry(JOIN_ACT_LOCAL_PC_HOST, 0, "127.0.0.1",
                                     isEnglish ? L"Local PC (127.0.0.1)" : L"Этот ПК (127.0.0.1)"));
        ++actualHostCount;
    }

    for (const auto& h : lanHosts) {
        if (head.size() >= hostBudget) break;
        if (h.sameMachine || strcmp(h.connectIp, "127.0.0.1") == 0) continue;
        if (IsDuplicateRemoteHost(head, h)) continue;
        JoinPlanEntry e = MakePlanEntry(JOIN_ACT_LAN_HOST, 0, nullptr, NativeMenu_FormatLanHostLabel(h));
        e.lanHost = h;
        if (NativeMenu_FormatConnectTarget(h, e.connectTarget, sizeof(e.connectTarget))) {
            head.push_back(e);
            ++actualHostCount;
        }
    }

    if (steamAvailable) {
        for (const auto& f : steamFriends) {
            if (head.size() >= hostBudget) break;
            if (!f.inThisGame || !f.isHosting || f.steamId == 0) continue;
            char target[64] = {};
            _snprintf_s(target, sizeof(target), _TRUNCATE, "steam:%llu", static_cast<unsigned long long>(f.steamId));
            JoinPlanEntry fe = MakePlanEntry(JOIN_ACT_STEAM_FRIEND, f.steamId, target,
                                             NativeMenu_FormatSteamFriendLabel(f));
            fe.friendCurPlayers = f.curPlayers;
            fe.friendMaxPlayers = f.maxPlayers;
            head.push_back(fe);
            ++actualHostCount;
        }
    }

    if (!steamAvailable && head.size() < hostBudget) {
        head.push_back(MakePlanEntry(JOIN_ACT_INFO_STEAM_OFFLINE, 0, nullptr,
                                     isEnglish ? L"Steam Offline (LAN)" : L"Steam офлайн (LAN)"));
    }
    if (actualHostCount == 0 && head.size() < hostBudget) {
        const std::wstring noHostsLbl = steamAvailable
            ? (isEnglish ? L"No LAN/Steam hosts" : L"Нет LAN/Steam хостов")
            : (isEnglish ? L"Scanning LAN hosts..." : L"Поиск серверов LAN...");
        head.push_back(MakePlanEntry(JOIN_ACT_INFO_NO_HOSTS, 0, nullptr, noHostsLbl));
    }

    head.insert(head.end(), fixedTail.begin(), fixedTail.end());
    return head;
}

static std::vector<NativeMenuFriendInfo> SnapshotCachedFriends()
{
    std::vector<NativeMenuFriendInfo> out;
    out.reserve(g_cachedFriends.size());
    for (const auto& f : g_cachedFriends) {
        NativeMenuFriendInfo nf = {};
        nf.steamId = f.steamId;
        strncpy_s(nf.name, f.name, _TRUNCATE);
        nf.inThisGame = f.inThisGame;
        nf.isHosting = f.isHosting;
        nf.curPlayers = f.curPlayers;
        nf.maxPlayers = f.maxPlayers;
        nf.twoStatesMode = f.twoStatesMode;
        out.push_back(nf);
    }
    return out;
}

bool NativeMenu_ResolveJoinClick(const std::vector<JoinPlanEntry>& renderedSnapshot,
                                 int clickedIdx, JoinPlanEntry* outSelected)
{
    if (!outSelected || clickedIdx < 0 ||
        static_cast<size_t>(clickedIdx) >= renderedSnapshot.size()) {
        return false;
    }
    *outSelected = renderedSnapshot[static_cast<size_t>(clickedIdx)];
    return true;
}

bool NativeMenu_IsLanHostVersionCompatible(const LanHostEntry& host,
                                           const char* localVersion,
                                           uint32_t localDllCrc)
{
    if (!host.protocolMatch) return false;
    if (host.version[0] != '\0' && localVersion && localVersion[0] != '\0' &&
        strcmp(host.version, localVersion) != 0) {
        return false;
    }
    if (host.dllCrc != 0u && localDllCrc != 0u && host.dllCrc != localDllCrc) {
        return false;
    }
    return true;
}

std::vector<LanAdapterInfo> NativeMenu_SelectSidebarExtraAdapters(
    const std::vector<LanAdapterInfo>& displayAdapters, size_t maxExtra)
{
    std::vector<LanAdapterInfo> extras;
    if (maxExtra == 0 || displayAdapters.size() <= 1) return extras;

    extras.push_back(displayAdapters[1]);
    if (maxExtra >= 2 && displayAdapters.size() > 2) {
        size_t vpnIdx = 2;
        bool foundVpn = false;
        for (size_t i = 2; i < displayAdapters.size(); ++i) {
            if (displayAdapters[i].kind == LanAdapterKind::VirtualVpn) {
                vpnIdx = i;
                foundVpn = true;
                break;
            }
        }
        extras.push_back(displayAdapters[foundVpn ? vpnIdx : 2]);
    }
    return extras;
}

static void HandleJoinMenuClick(BYTE* menuObj, bool hasContinue, const JoinPlanEntry& sel)
{
    if (sel.kind == JOIN_ACT_BACK) {
        SetNativeMenuPage(NATIVE_PAGE_COOP_HUB);
        BuildCoopHubMenu(menuObj, hasContinue, 0, 0);
        return;
    }
    if (SaveSync_IsBusy()) return;

    if (sel.kind == JOIN_ACT_LAN_HOST) {
        const uint32_t localCrc = static_cast<uint32_t>(SaveSync_GetLocalDllCrc());
        if (!NativeMenu_IsLanHostVersionCompatible(sel.lanHost, REPUBLICMP_VERSION, localCrc)) {
            char err[224] = {};
            _snprintf_s(err, sizeof(err), _TRUNCATE,
                        Tr("Версия сервера не совпадает (сервер v%s/прот.%u/%08X, у вас v%s/прот.%d/%08X)",
                           "Host version mismatch (host v%s/proto %u/%08X, yours v%s/proto %d/%08X)"),
                        sel.lanHost.version[0] ? sel.lanHost.version : "?",
                        static_cast<unsigned int>(sel.lanHost.protocol),
                        static_cast<unsigned int>(sel.lanHost.dllCrc),
                        REPUBLICMP_VERSION, REPUBLICMP_PROTOCOL,
                        static_cast<unsigned int>(localCrc));
            TwoStates_AddToast(err, 3);
            return;
        }
        if (sel.lanHost.maxPlayers > 0 && sel.lanHost.curPlayers >= sel.lanHost.maxPlayers) {
            TwoStates_AddToast(Lang_ServerFullToast(), 2);
            return;
        }
        StartJoinTargetFromMenu(sel.connectTarget);
    } else if (sel.kind == JOIN_ACT_STEAM_FRIEND) {
        if (sel.friendMaxPlayers > 0 && sel.friendCurPlayers >= sel.friendMaxPlayers) {
            TwoStates_AddToast(Lang_ServerFullToast(), 2);
            return;
        }
        StartJoinTargetFromMenu(sel.connectTarget);
    } else if (sel.kind == JOIN_ACT_LOCAL_PC_HOST) {
        StartJoinTargetFromMenu(sel.connectTarget);
    } else if (sel.kind == JOIN_ACT_CONNECT_ADDR) {
        StartJoinTargetFromMenu(g_joinAddress);
    } else if (sel.kind == JOIN_ACT_TYPE_MANUAL) {
        g_showManualJoinModal = true;
    } else if (sel.kind == JOIN_ACT_PASTE_CLIPBOARD) {
        PasteAddressFromClipboard();
        TwoStates_SetSavedJoinAddress(g_joinAddress);
        TwoStates_SaveSettings();
    } else if (sel.kind == JOIN_ACT_REFRESH_HOSTS) {
        SteamP2P_ResetHostProbes();
        LanDiscovery_StartScan();
        LanDiscovery_ProbeNow();
        g_lanScanRunningForJoin = true;
        RefreshFriendsIfNeeded(true);
        char msg[192] = {};
        if (!SteamP2P_IsAvailable()) {
            strncpy_s(msg, sizeof(msg),
                      Tr("Поиск хостов в ЛВС... (Steam офлайн)",
                         "Refreshing LAN hosts... (Steam offline)"),
                      _TRUNCATE);
        } else {
            _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                        Tr("Поиск хостов в ЛВС и друзей (%zu)...",
                           "Refreshing LAN hosts and friends (%zu)..."),
                        g_cachedFriends.size());
        }
        TwoStates_AddToast(msg, 0);
    } else if (sel.kind == JOIN_ACT_INFO_STEAM_OFFLINE) {
        LanDiscovery_ProbeNow();
        TwoStates_AddToast(Tr("Steam не в сети — доступно подключение по LAN и вручную по IP",
                              "Steam offline — LAN discovery and manual IP join active"), 0);
    } else if (sel.kind == JOIN_ACT_INFO_NO_HOSTS) {
        SteamP2P_ResetHostProbes();
        LanDiscovery_ProbeNow();
        RefreshFriendsIfNeeded(true);
        TwoStates_AddToast(Tr("Поиск серверов в Steam (друзья) и локальной сети...",
                              "Refreshing Steam Friends & LAN Co-op hosts..."), 0);
    }
}

static void BuildJoinSubMenu(BYTE* menuObj, bool hasContinue, int clicked, int clickedIdx)
{
    if (!g_joinAddressInit) {
        const char* savedAddr = TwoStates_GetSavedJoinAddress();
        if (savedAddr && savedAddr[0]) {
            strncpy_s(g_joinAddress, savedAddr, _TRUNCATE);
        } else {
            strncpy_s(g_joinAddress, SaveSync_GetTargetIp(), _TRUNCATE);
        }
        if (!g_joinAddress[0]) strncpy_s(g_joinAddress, "127.0.0.1", _TRUNCATE);
        g_joinAddressInit = true;
    }

    const bool busy = SaveSync_IsBusy();
    if (g_joinWasBusyLastFrame && !busy && !g_lanScanRunningForJoin) {
        LanDiscovery_StartScan();
        LanDiscovery_ProbeNow();
        g_lanScanRunningForJoin = true;
    }
    g_joinWasBusyLastFrame = busy;

    RefreshFriendsIfNeeded(false);

    if (clicked == 1) {
        JoinPlanEntry sel = {};
        if (NativeMenu_ResolveJoinClick(s_lastJoinEntries, clickedIdx, &sel)) {
            HandleJoinMenuClick(menuObj, hasContinue, sel);
            if (g_nativePage != NATIVE_PAGE_JOIN) return;
        }
    }

    const bool isEn = (Lang_Get() == MP_LANG_EN);
    std::vector<JoinPlanEntry> entries = NativeMenu_PlanJoinEntries(
        SaveSync_IsLocalPcHostWaiting(),
        LanDiscovery_GetHosts(),
        SteamP2P_IsAvailable(),
        SnapshotCachedFriends(),
        g_joinAddress,
        isEn,
        MENU_ITEM_MAX_SLOTS);

    *(int*)(menuObj + MENU_CLICKED_FLAG_OFF) = 0;
    g_origMainMenuBuild(menuObj);

    SetMenuTitleText(menuObj, TrW(L"ПОДКЛЮЧЕНИЕ", L"JOIN SERVER"));
    int count = static_cast<int>(entries.size());
    if (count > MENU_ITEM_MAX_SLOTS) count = MENU_ITEM_MAX_SLOTS;
    for (int i = 0; i < count; ++i) {
        SetMenuItemText(menuObj, i, entries[static_cast<size_t>(i)].label.c_str());
    }
    s_lastJoinEntries.assign(entries.begin(), entries.begin() + count);
    *(int*)(menuObj + MENU_ITEM_COUNT_OFFSET) = count;
}

static void ResetSidebarIcons();

static void Hook_MainMenuBuildInner(BYTE* menuObj)
{
    __try {
        ResetSidebarIcons();
        bool hasContinue = (*(BYTE*)(menuObj + MENU_HAS_CONTINUE_OFF) != 0);
        int clicked = *(int*)(menuObj + MENU_CLICKED_FLAG_OFF);
        int clickedIdx = *(int*)(menuObj + MENU_CLICKED_IDX_OFF);

        // If the user backed out of Load Game / Custom Game / Campaign (which we delegated from BuildHostSubMenu),
        // return them directly to the "СОЗДАТЬ СЕРВЕР" sub-menu and restore the Singleplayer save bank!
        if (g_delegatedToLaunchScreen) {
            BYTE loadTrig = 0;
            if (g_exeBase) loadTrig = *(volatile BYTE*)(g_exeBase + LOAD_TRIGGER_DAT_RVA);
            if (loadTrig == 0 && !SaveSync_IsWorldLoaded()) {
                g_delegatedToLaunchScreen = false;
                g_hostOnNextLoad = false;
                TwoStates_SetImportingSpSave(false);
                TwoStates_MountSaveBank(false);
                SetNativeMenuPage(NATIVE_PAGE_HOST);
                clicked = 0;
                *(int*)(menuObj + MENU_CLICKED_FLAG_OFF) = 0;
            }
        }

        // Allow ESC key to navigate one level back in the Co-op sub-menus
        bool escDown = IsGameWindowFocused() && (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
        if (escDown && !g_escWasDown && g_nativePage != NATIVE_PAGE_ROOT && !g_showManualJoinModal) {
            if (g_nativePage == NATIVE_PAGE_SETTINGS) {
                SetNativeMenuPage(g_settingsReturnPage);
            } else if (g_nativePage == NATIVE_PAGE_HOST || g_nativePage == NATIVE_PAGE_JOIN) {
                SetNativeMenuPage(NATIVE_PAGE_COOP_HUB);
            } else {
                SetNativeMenuPage(NATIVE_PAGE_ROOT);
                NativeMenu_ClearHostOnNextLoad();
            }
            clicked = 0;
            *(int*)(menuObj + MENU_CLICKED_FLAG_OFF) = 0;
        }
        g_escWasDown = escDown;

        if (g_nativePage == NATIVE_PAGE_COOP_HUB) {
            BuildCoopHubMenu(menuObj, hasContinue, clicked, clickedIdx);
            return;
        }
        if (g_nativePage == NATIVE_PAGE_HOST) {
            BuildHostSubMenu(menuObj, hasContinue, clicked, clickedIdx);
            return;
        }
        if (g_nativePage == NATIVE_PAGE_SETTINGS) {
            BuildSettingsSubMenu(menuObj, hasContinue, clicked, clickedIdx);
            return;
        }
        if (g_nativePage == NATIVE_PAGE_JOIN) {
            BuildJoinSubMenu(menuObj, hasContinue, clicked, clickedIdx);
            return;
        }

        // Root Main Menu: insert 1 clean "КООПЕРАТИВ" / "CO-OP MULTIPLAYER" button right after "Load Game"
        int insertIdx = hasContinue ? 4 : 3;
        bool openCoopHub = false;

        if (clicked == 1) {
            if (clickedIdx == insertIdx) {
                *(int*)(menuObj + MENU_CLICKED_FLAG_OFF) = 0;
                openCoopHub = true;
            } else {
                if (clickedIdx > insertIdx) {
                    *(int*)(menuObj + MENU_CLICKED_IDX_OFF) = clickedIdx - 1;
                }
                NativeMenu_ClearHostOnNextLoad();
            }
        }

        g_origMainMenuBuild(menuObj);

        const wchar_t* item0 = (const wchar_t*)GetMenuItemSlot(menuObj, 0);
        if (item0 && item0[0]) {
            if (item0[0] >= 0x0400 && item0[0] <= 0x04FF) {
                Lang_AutoDetectFromGame(MP_LANG_RU);
            } else if ((item0[0] >= L'A' && item0[0] <= L'Z') || (item0[0] >= L'a' && item0[0] <= L'z')) {
                Lang_AutoDetectFromGame(MP_LANG_EN);
            }
        }

        if (openCoopHub) {
            SetNativeMenuPage(NATIVE_PAGE_COOP_HUB);
            DiagLog_Printf("UI", "Native Main Menu: opened Co-op Hub");
            BuildCoopHubMenu(menuObj, hasContinue, 0, 0);
            return;
        }

        int count = *(int*)(menuObj + MENU_ITEM_COUNT_OFFSET);
        // In vanilla Russian localization (sovietRussian.btf), both string 0x247 ("Continue" = load saved_last)
        // and string 0x259 ("Load Game" = open save browser) are translated as "Продолжить", causing two
        // identical "Продолжить" buttons when saved_last exists. Disambiguate slot 3 as "Загрузить игру".
        if (hasContinue && Lang_Get() == MP_LANG_RU && count >= 4) {
            SetMenuItemText(menuObj, 3, L"Загрузить игру");
        }
        if (count >= insertIdx && count + 1 <= MENU_ITEM_MAX_SLOTS) {
            memmove(GetMenuItemSlot(menuObj, insertIdx + 1),
                    GetMenuItemSlot(menuObj, insertIdx),
                    (size_t)(count - insertIdx) * MENU_ITEM_STRIDE);

            SetMenuItemText(menuObj, insertIdx,
                            TrW(L"КООПЕРАТИВ", L"CO-OP MULTIPLAYER"));
            *(int*)(menuObj + MENU_ITEM_COUNT_OFFSET) = count + 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (g_origMainMenuBuild) g_origMainMenuBuild(menuObj);
    }
}

static void __fastcall Hook_MainMenuBuild(BYTE* menuObj)
{
    DiagLog_BeginSafeSeh();
    Hook_MainMenuBuildInner(menuObj);
    DiagLog_EndSafeSeh();
}

// ---------------------------------------------------------------------------
// In-Game Left Sidebar 'system' (Hammer & Sickle) Tab Native Integration
// ---------------------------------------------------------------------------
struct SidebarIconEntry {
    const char* relPath;
    void* texPtr;
    bool attempted;
};

static SidebarIconEntry g_sidebarIcons[] = {
    { "editor/mp_icon_coop.png",    nullptr, false },
    { "editor/mp_icon_mode.png",    nullptr, false },
    { "editor/mp_icon_ruble.png",   nullptr, false },
    { "editor/mp_icon_dollar.png",  nullptr, false },
    { "editor/mp_icon_border.png",  nullptr, false },
    { "editor/mp_icon_steam.png",   nullptr, false },
    { "editor/mp_icon_camera.png",  nullptr, false },
    { "editor/mp_icon_ping.png",    nullptr, false },
    { "editor/mp_icon_sync.png",    nullptr, false },
    { "editor/mp_icon_lang.png",    nullptr, false },
    { "editor/mp_icon_start.png",   nullptr, false },
    { "editor/mp_icon_stop.png",    nullptr, false },
    { "editor/mp_icon_back.png",    nullptr, false },
    { "editor/settings_save.png",   nullptr, false },
};

static void* g_expectedTexVtbl = nullptr;

static void ResetSidebarIcons()
{
    for (size_t i = 0; i < sizeof(g_sidebarIcons) / sizeof(g_sidebarIcons[0]); ++i) {
        g_sidebarIcons[i].texPtr = nullptr;
        g_sidebarIcons[i].attempted = false;
    }
}

static void* GetOrLoadSidebarIcon(const char* relPath)
{
    if (!g_exeBase || !relPath || !relPath[0]) return nullptr;
    for (size_t i = 0; i < sizeof(g_sidebarIcons) / sizeof(g_sidebarIcons[0]); ++i) {
        if (strcmp(g_sidebarIcons[i].relPath, relPath) == 0) {
            if (g_sidebarIcons[i].attempted && g_sidebarIcons[i].texPtr) {
                void* cached = g_sidebarIcons[i].texPtr;
                if (ReadablePtr(cached, 64) &&
                    g_expectedTexVtbl != nullptr &&
                    *(void**)cached == g_expectedTexVtbl &&
                    ReadablePtr(g_expectedTexVtbl, 16 * sizeof(void*))) {
                    return cached;
                }
                g_sidebarIcons[i].texPtr = nullptr;
                g_sidebarIcons[i].attempted = false;
            }
            if (g_sidebarIcons[i].attempted) {
                return g_sidebarIcons[i].texPtr;
            }
            g_sidebarIcons[i].attempted = true;
            uintptr_t createAddr = *(uintptr_t*)(g_exeBase + IMPORT_CREATE_TEX_RVA);
            if (!createAddr) return nullptr;
            void* mpObj = (void*)(g_exeBase + MIDDLEPOINT_OBJ_RVA);
            void* tex = ((FnCreateManagedTex)createAddr)(mpObj, relPath);
            if (tex && ReadablePtr(tex, 64)) {
                void** vtbl = *(void***)tex;
                if (vtbl && ReadablePtr(vtbl, 16 * sizeof(void*)) && vtbl[2]) {
                    g_expectedTexVtbl = (void*)vtbl;
                    ((FnTexLoadFile)vtbl[2])(tex, relPath, 0, 0, 1, 0);
                }
                g_sidebarIcons[i].texPtr = tex;
            }
            return g_sidebarIcons[i].texPtr;
        }
    }
    return nullptr;
}

static void DrawSidebarText(float x, float y, unsigned int colorARGB, bool boldHeader, const wchar_t* text)
{
    if (!g_exeBase || !text || !text[0]) return;
    uintptr_t fnAddr = *(uintptr_t*)(g_exeBase + IMPORT_DRAW_TEXT_RVA);
    if (!fnAddr) return;
    void* fontMgr = (void*)(g_exeBase + FONT_MGR_RVA);
    void* font = *(void**)(g_exeBase + (boldHeader ? FONT_HEADER_RVA : FONT_REGULAR_RVA));
    if (!font) return;
    const wchar_t* fmt = (const wchar_t*)(g_exeBase + FMT_WSTR_RVA);
    float guiScale = *(float*)(g_exeBase + GUI_SCALE_RVA);
    FnDrawTextFmt drawText = (FnDrawTextFmt)fnAddr;
    drawText(fontMgr, font, floorf(x + 0.5f), floorf(y - 7.0f * guiScale + 0.5f), colorARGB, fmt, text);
}

static bool g_prevSidebarLmbDown = false;
static bool g_sidebarLClickAvailable = false;
static bool g_sidebarWaitRelease = false;
static ULONGLONG g_sidebarSubTabSwitchTick = 0;

static void PlayMenuClickSoundSafe()
{
    if (!g_exeBase) return;
    DiagLog_BeginSafeSeh();
    __try {
        if (*(BYTE*)(g_exeBase + SOUND_MUTE_BYTE_RVA) == 0 && *(void**)(g_exeBase + SOUND_ENGINE_PTR_RVA) != nullptr) {
            uintptr_t hasSndAddr  = *(uintptr_t*)(g_exeBase + IMPORT_HAS_SOUND_RVA);
            uintptr_t getSndAddr  = *(uintptr_t*)(g_exeBase + IMPORT_GET_SOUND_RVA);
            uintptr_t playSndAddr = *(uintptr_t*)(g_exeBase + IMPORT_PLAY_SOUND_RVA);
            void* soundEngine = *(void**)(g_exeBase + SOUND_ENGINE_PTR_RVA);
            void* soundCfg = (void*)(g_exeBase + SOUND_MGR_RVA);
            const char* clickName = (const char*)(g_exeBase + SND_CLICK_NAME_RVA);
            if (soundEngine && hasSndAddr && getSndAddr && playSndAddr && ((FnHasSound)hasSndAddr)(soundCfg, clickName)) {
                const char* sndPath = ((FnGetSound)getSndAddr)(soundCfg, clickName);
                if (sndPath && sndPath[0]) {
                    ((FnPlaySound2D)playSndAddr)(soundEngine, sndPath, true, 1.0f, nullptr);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

static float g_lastSidebarClickRelX = 0.5f;

static bool DrawSidebarButton(BYTE* menuObj, float x, float y, unsigned int colorARGB,
                              const wchar_t* label, const char* iconRelPath = nullptr)
{
    if (!g_exeBase || !menuObj || !label || !label[0]) return false;
    void* font = *(void**)(g_exeBase + FONT_REGULAR_RVA);
    void* btnTex = *(void**)(g_exeBase + BTN_FRAME_TEX_RVA);
    uintptr_t drawBoxAddr   = *(uintptr_t*)(g_exeBase + IMPORT_DRAW_BOX_RVA);
    uintptr_t panelDrawAddr = *(uintptr_t*)(g_exeBase + IMPORT_PANEL_DRAW_RVA);
    uintptr_t drawTextAddr  = *(uintptr_t*)(g_exeBase + IMPORT_DRAW_TEXT_RVA);
    if (!font || !btnTex || !drawBoxAddr || !drawTextAddr) return false;

    float guiScale = *(float*)(g_exeBase + GUI_SCALE_RVA);
    float panelRight = *(float*)(menuObj + SYSTAB_PANEL_W_OFF);
    if (panelRight < 340.0f || panelRight > 600.0f) panelRight = 390.0f;

    // Measure exact glyph bounding box via font->vtable[5]
    void** fontVtbl = *(void***)font;
    FnGetTextRect getTextRect = (FnGetTextRect)fontVtbl[5];
    int textRect[4] = { 0, 0, 0, 0 };
    if (getTextRect) {
        getTextRect(font, textRect, 0.0f, 0.0f, label);
    }

    void* iconTex = GetOrLoadSidebarIcon(iconRelPath);
    int hitLeft   = (int)floorf(x + 0.5f);
    int boxHeight = (int)floorf(30.0f * guiScale + 0.5f);
    int iconPad   = iconTex ? (boxHeight + (int)floorf(5.0f * guiScale + 0.5f)) : 0;

    int boxLeft   = hitLeft + iconPad;
    int boxRight  = (int)floorf((panelRight - 16.0f) * guiScale + 0.5f);
    int minRight  = boxLeft + (textRect[2] - textRect[0]) + (int)floorf(16.0f * guiScale + 0.5f);
    if (boxRight < minRight) boxRight = minRight;
    int boxTop    = (int)floorf(y + 0.5f);
    int boxBottom = boxTop + boxHeight;
    int boxRect[4] = { boxLeft, boxTop, boxRight, boxBottom };

    // Mouse hover & click test (matching 0x14021CD85..0x14021CE3B)
    // IMPORTANT: C3D_INPUT::GetMouseSolid writes a 12-byte C3DVECTOR3 (x, y, z), so reserve 4 floats!
    uintptr_t mouseFnAddr = *(uintptr_t*)(g_exeBase + IMPORT_MOUSE_POS_RVA);
    uintptr_t yOffFnAddr  = *(uintptr_t*)(g_exeBase + IMPORT_GUI_YOFF_RVA);
    float mousePt[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (mouseFnAddr) {
        ((FnGetMousePos)mouseFnAddr)((void*)(g_exeBase + INPUT_OBJ_RVA), mousePt);
    }
    float yOff = yOffFnAddr ? ((FnGetGuiYOff)yOffFnAddr)((void*)(g_exeBase + GUI_OBJ_RVA)) : 0.0f;
    float mx = mousePt[0];
    float my = mousePt[1] - yOff;

    bool hovered = (mx > (float)hitLeft && mx < (float)boxRect[2] &&
                    my > (float)boxRect[1] && my < (float)boxRect[3]);
    bool clicked = false;
    if (hovered && g_sidebarLClickAvailable) {
        clicked = true;
        const float boxW = static_cast<float>(std::max(1, boxRect[2] - boxRect[0]));
        g_lastSidebarClickRelX = (mx - static_cast<float>(boxRect[0])) / boxW;
        g_sidebarLClickAvailable = false;
        g_sidebarWaitRelease = true;
        *(BYTE*)(g_exeBase + INPUT_LCLICK_RVA) = 0;
        PlayMenuClickSoundSafe();
    }

    float* guiRgba = (float*)(g_exeBase + GUI_COLOR_RGBA_RVA);

    // Draw authentic 96x96 Soviet square icon on the left if available
    if (iconTex && panelDrawAddr) {
        void** iconVtbl = *(void***)iconTex;
        FnBindTex bindIcon = (FnBindTex)iconVtbl[14];
        if (bindIcon) {
            bindIcon(iconTex, 0, *(void**)(g_exeBase + TEX_BIND_ARG_RVA));
        }
        *(float*)(g_exeBase + GUI_DIM_W_RVA) = (float)boxHeight;
        *(float*)(g_exeBase + GUI_DIM_H_RVA) = (float)boxHeight;
        *(float*)(g_exeBase + GUI_POS_X_RVA) = (float)hitLeft;
        *(float*)(g_exeBase + GUI_POS_Y_RVA) = (float)boxTop;
        *(float*)(g_exeBase + GUI_POS_Z_RVA) = 0.0f;
        guiRgba[0] = 1.0f;
        guiRgba[1] = 1.0f;
        guiRgba[2] = 1.0f;
        guiRgba[3] = hovered ? 1.0f : 0.80f;
        ((FnPanelDraw)panelDrawAddr)((void*)(g_exeBase + GUI_OBJ_RVA), 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, true);
    }

    // Bind native 9-slice button frame texture and draw uniform box (matching 0x14021CEB7..0x14021CF41)
    void** texVtbl = *(void***)btnTex;
    FnBindTex bindTex = (FnBindTex)texVtbl[14];
    if (bindTex) {
        bindTex(btnTex, 0, *(void**)(g_exeBase + TEX_BIND_ARG_RVA));
    }

    guiRgba[0] = 1.0f;
    guiRgba[1] = 1.0f;
    guiRgba[2] = 1.0f;
    guiRgba[3] = hovered ? 1.0f : 0.85f;

    float borderScale = 20.0f * guiScale;
    ((FnDrawBox)drawBoxAddr)((void*)(g_exeBase + GUI_OBJ_RVA), boxRect,
                             borderScale, borderScale, 0.25f, 0.75f, 0.25f, 0.75f);

    // Center label horizontally & vertically inside the button box
    float boxCenterX = 0.5f * (float)(boxRect[0] + boxRect[2]);
    float boxCenterY = 0.5f * (float)(boxRect[1] + boxRect[3]);
    float textX = floorf(boxCenterX - 0.5f * (float)(textRect[0] + textRect[2]) + 0.5f);
    float textY = floorf(boxCenterY - 0.5f * (float)(textRect[1] + textRect[3]) + 0.5f);

    unsigned int drawCol = hovered ? 0xFF000000 : colorARGB;
    const wchar_t* fmt = (const wchar_t*)(g_exeBase + FMT_WSTR_RVA);
    ((FnDrawTextFmt)drawTextAddr)((void*)(g_exeBase + FONT_MGR_RVA), font, textX, textY, drawCol, fmt, label);

    return clicked;
}

static void DrawSidebarSingleplayerSection(BYTE* menuObj, float leftX, float& currentY, float textStep, float btnStep, float guiScale)
{
    DrawSidebarText(leftX, currentY, 0xFF881111, false,
                    TrW(L"Сессия: Одиночная игра", L"Session: Singleplayer"));
    currentY += textStep;

    DrawSidebarText(leftX, currentY, 0xFF333333, false,
                    TrW(L"Откройте сервер прямо из игры:", L"Start a Co-op server in-game:"));
    currentY += textStep + guiScale * 8.0f;

    int mode = TwoStates_GetMode();
    if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                          mode == COOP_MODE_TWO_STATES
                              ? TrW(L"Режим: 2 государства", L"Mode: Two States")
                              : TrW(L"Режим: 1 государство", L"Mode: One State"),
                          "editor/mp_icon_mode.png")) {
        TwoStates_SetMode(mode == COOP_MODE_TWO_STATES ? COOP_MODE_ONE_STATE : COOP_MODE_TWO_STATES);
        TwoStates_SaveSettings();
    }
    currentY += btnStep;

    if (TwoStates_GetMode() == COOP_MODE_TWO_STATES) {
        bool fullCap = TwoStates_GetFullStartingCapital();
        if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                              fullCap ? TrW(L"Казна: 100% каждому", L"Budget: 100% Each")
                                      : TrW(L"Казна: Делить 50/50", L"Budget: Split 50/50"),
                              "editor/mp_icon_ruble.png")) {
            TwoStates_SetFullStartingCapital(!fullCap);
            TwoStates_SaveSettings();
        }
        currentY += btnStep;

        bool isDiag = (TwoStates_GetBorderOrientation() == COOP_BORDER_DIAGONAL);
        if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                              isDiag ? TrW(L"Граница: Диагональ", L"Border: Diagonal")
                                     : TrW(L"Граница: По центру", L"Border: Center"),
                              "editor/mp_icon_border.png")) {
            TwoStates_SetBorderOrientation(isDiag ? COOP_BORDER_VERTICAL : COOP_BORDER_DIAGONAL);
            TwoStates_SaveSettings();
        }
        currentY += btnStep;

        bool show3D = TwoStates_GetShow3DBorder();
        if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                              show3D ? TrW(L"3D-граница: ВКЛ [F7]", L"3D Border: ON [F7]")
                                     : TrW(L"3D-граница: ВЫКЛ [F7]", L"3D Border: OFF [F7]"),
                              "editor/mp_icon_border.png")) {
            TwoStates_SetShow3DBorder(!show3D);
            TwoStates_SaveSettings();
        }
        currentY += btnStep;
    } else {
        wchar_t maxPlayersLbl[64] = {};
        _snwprintf_s(maxPlayersLbl, _TRUNCATE,
                     TrW(L"Игроков: до %d", L"Max Players: %d"), TwoStates_GetMaxPlayers());
        if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                              maxPlayersLbl, "editor/mp_icon_coop.png")) {
            CycleMode0MaxPlayersAndSave();
        }
        currentY += btnStep;

        if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                              Lang_HotJoinToggleLabelW(TwoStates_GetAllowHotJoin()),
                              "editor/mp_icon_sync.png")) {
            ToggleMode0AllowHotJoinAndSave();
        }
        currentY += btnStep;
    }

    if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                          Lang_SpeedControlMenuLabelW(TwoStates_GetSpeedControlMode()),
                          "editor/mp_icon_sync.png")) {
        CycleSpeedControlModeAndToast();
    }
    currentY += btnStep;

    {
        ModPackMode pm = ModSync_GetPackMode();
        int activeMods = ModSync_GetActiveServerModCount();
        wchar_t modLabel[96] = {};
        if (pm == MOD_PACK_HOST_ONLY) {
            _snwprintf_s(modLabel, _TRUNCATE, TrW(L"Моды: Хоста (%d)", L"Mods: Host (%d)"), activeMods);
        } else if (pm == MOD_PACK_SAVE_ONLY) {
            _snwprintf_s(modLabel, _TRUNCATE, TrW(L"Моды: Из сейва (%d)", L"Mods: Save (%d)"), activeMods);
        } else {
            wcsncpy_s(modLabel, TrW(L"Моды: Ваниль (0)", L"Mods: Vanilla (0)"), _TRUNCATE);
        }
        if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420, modLabel, "editor/mp_icon_mode.png")) {
            ModSync_CyclePackMode();
        }
        currentY += btnStep;
    }

    if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                          Lang_Get() == MP_LANG_EN ? L"Language: English" : L"Язык: Русский",
                          "editor/mp_icon_lang.png")) {
        Lang_Toggle();
        TwoStates_SaveSettings();
    }
    currentY += btnStep;

    if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF155518,
                          TrW(L"Открыть Кооп-сервер", L"Start Co-op Server"),
                          "editor/mp_icon_start.png")) {
        SaveSync_StartHost();
    }
    currentY += btnStep;

    if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF881818,
                          TrW(L"<< Назад", L"<< Back"),
                          "editor/mp_icon_back.png")) {
        g_inGameCoopSubTab = false;
        g_sidebarSubTabSwitchTick = GetTickCount64();
        g_sidebarWaitRelease = true;
    }
    currentY += btnStep;
}

static bool IsSidebarTwoStatesSession(SessionState st)
{
    return TwoStates_IsActive() || (st == SESSION_HOST_LISTENING && TwoStates_GetMode() == COOP_MODE_TWO_STATES);
}

static bool IsSidebarActiveHostSession(SessionState st)
{
    return st == SESSION_HOST_LISTENING || st == SESSION_HOST_IN_GAME;
}

static void BroadcastSidebarHostPresenceUpdate(SessionState st)
{
    if (st != SESSION_HOST_LISTENING && st != SESSION_HOST_IN_GAME) return;
    int curP = 1, maxP = 2;
    SaveSync_GetPlayerCounts(&curP, &maxP);
    const uint8_t mode = static_cast<uint8_t>(TwoStates_GetMode());
    const uint8_t uCur = static_cast<uint8_t>(std::clamp(curP, 1, LOCKSTEP_MAX_PLAYERS));
    const uint8_t uMax = static_cast<uint8_t>(std::clamp(maxP, 2, LOCKSTEP_MAX_PLAYERS));
    const bool open = (st == SESSION_HOST_LISTENING)
        ? (!SaveSync_IsResyncing() && uCur < uMax)
        : (mode != COOP_MODE_TWO_STATES && uCur < uMax && TwoStates_GetAllowHotJoin());
    SteamP2P_SetHostingPresence(open, uCur, uMax, mode);
    LanDiscovery_SetHosting(open, SAVE_SYNC_PORT, mode, nullptr, nullptr, uCur, uMax);
}

static void DrawSidebarMode0StatusLines(SessionState st, float leftX, float& currentY, float textStep)
{
    int curP = 1, maxP = 2;
    SaveSync_GetPlayerCounts(&curP, &maxP);
    int mySlot = SaveSync_GetLocalPlayerSlot();
    if (mySlot <= 0) mySlot = SaveSync_IsHostRole() ? 1 : 2;

    wchar_t countLine[96] = {};
    _snwprintf_s(countLine, _TRUNCATE,
                 TrW(L"Игроки: %d/%d | Слот #%d", L"Players: %d/%d | Slot #%d"),
                 curP, maxP, mySlot);
    DrawSidebarText(leftX, currentY, 0xFF183D5D, false, countLine);
    currentY += textStep;

    if (!IsSidebarActiveHostSession(st)) {
        DrawSidebarText(leftX, currentY, 0xFF663311, false,
                        Lang_SpeedControlMenuLabelW(LockstepNet_GetSpeedControlMode()));
        currentY += textStep;
    }

    if (st == SESSION_HOST_IN_GAME || st == SESSION_CLIENT_IN_GAME) {
        const LockstepFlow flow = LockstepNet_Flow();
        const int effWin = std::max(1, LockstepNet_EffectiveWindow());
        const bool stallWait = (flow.msSinceStall < 1500ULL) ||
                               (flow.behind >= static_cast<unsigned long long>(effWin));
        if (stallWait) {
            char slowName[48] = {};
            const int slowSlot = LockstepNet_SlowestPeerSlot(slowName, sizeof(slowName));
            if (slowSlot > 0) {
                const std::wstring wSlow = NativeMenu_TruncateLabel(
                    NativeMenu_Utf8ToWideSafe(slowName[0] ? slowName : "Player"), 11);
                wchar_t waitLine[96] = {};
                _snwprintf_s(waitLine, _TRUNCATE,
                             TrW(L"Ожидание #%d %s...", L"Waiting #%d %s..."),
                             slowSlot, wSlow.c_str());
                DrawSidebarText(leftX, currentY, 0xFF994000, false, waitLine);
                currentY += textStep;
            }
        }
    }
}

static bool g_sidebarPeerMuted[LOCKSTEP_MAX_PLAYERS + 1] = {};
static int  g_sidebarSelectedPeerSlot = 2;

static int CollectSidebarRemoteRoster(LockstepRosterEntry* outPeers, int maxPeers)
{
    LockstepRosterEntry all[LOCKSTEP_MAX_PLAYERS] = {};
    const int n = LockstepNet_GetRoster(all, LOCKSTEP_MAX_PLAYERS);
    int mySlot = SaveSync_GetLocalPlayerSlot();
    if (mySlot <= 0) mySlot = LockstepNet_LocalPlayerId();

    int count = 0;
    for (int i = 0; i < n && count < maxPeers; ++i) {
        if (!all[i].active || static_cast<int>(all[i].playerSlot) == mySlot) continue;
        outPeers[count++] = all[i];
    }
    return count;
}

static bool IsSidebarPeerSlotMuted(int slot)
{
    if (slot < 1 || slot > LOCKSTEP_MAX_PLAYERS) return false;
    PartnerCursorInfo cursors[LOCKSTEP_MAX_PEERS] = {};
    int cCount = 0;
    LockstepNet_GetPeerCursors(cursors, LOCKSTEP_MAX_PEERS, &cCount);
    for (int i = 0; i < cCount; ++i) {
        if (static_cast<int>(cursors[i].playerSlot) == slot) {
            g_sidebarPeerMuted[slot] = cursors[i].muted;
            return cursors[i].muted;
        }
    }
    return g_sidebarPeerMuted[slot];
}

static void DrawSidebarMode0PeerControls(BYTE* menuObj, SessionState st,
                                         float leftX, float& currentY, float btnStep)
{
    if (st == SESSION_HOST_IN_GAME || st == SESSION_HOST_LISTENING) {
        const bool allowHj = TwoStates_GetAllowHotJoin();
        if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                              Lang_HotJoinToggleLabelW(allowHj),
                              "editor/mp_icon_sync.png")) {
            ToggleMode0AllowHotJoinAndSave();
            BroadcastSidebarHostPresenceUpdate(st);
        }
        currentY += btnStep;
    }

    if (st != SESSION_HOST_IN_GAME && st != SESSION_CLIENT_IN_GAME) {
        memset(g_sidebarPeerMuted, 0, sizeof(g_sidebarPeerMuted));
        return;
    }

    LockstepRosterEntry peers[LOCKSTEP_MAX_PEERS] = {};
    const int peerCount = CollectSidebarRemoteRoster(peers, LOCKSTEP_MAX_PEERS);
    if (peerCount <= 0) return;

    int selIdx = 0;
    for (int i = 0; i < peerCount; ++i) {
        if (static_cast<int>(peers[i].playerSlot) == g_sidebarSelectedPeerSlot) {
            selIdx = i;
            break;
        }
    }
    const LockstepRosterEntry& sel = peers[selIdx];
    const int selSlot = static_cast<int>(sel.playerSlot);
    g_sidebarSelectedPeerSlot = selSlot;

    const std::wstring wName = NativeMenu_TruncateLabel(
        NativeMenu_Utf8ToWideSafe(sel.playerName[0] ? sel.playerName : "Player"), 8);
    wchar_t cycleLbl[96] = {};
    if (sel.rttMs > 0) {
        _snwprintf_s(cycleLbl, _TRUNCATE,
                     TrW(L"[<] #%d %s (%uмс) [>]", L"[<] #%d %s (%ums) [>]"),
                     selSlot, wName.c_str(), static_cast<unsigned>(sel.rttMs));
    } else {
        _snwprintf_s(cycleLbl, _TRUNCATE, L"[<] #%d %s [>]", selSlot, wName.c_str());
    }
    if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF183D5D, cycleLbl, "editor/mp_icon_coop.png") &&
        peerCount > 1) {
        const int delta = (g_lastSidebarClickRelX < 0.35f) ? -1 : 1;
        const int nextIdx = (selIdx + delta + peerCount) % peerCount;
        g_sidebarSelectedPeerSlot = static_cast<int>(peers[nextIdx].playerSlot);
    }
    currentY += btnStep;

    wchar_t camLbl[64] = {};
    _snwprintf_s(camLbl, _TRUNCATE, TrW(L"Камера к #%d", L"Camera to #%d"), selSlot);
    if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420, camLbl, "editor/mp_icon_camera.png")) {
        TwoStates_JumpCameraToSlot(selSlot);
    }
    currentY += btnStep;

    const bool isMuted = IsSidebarPeerSlotMuted(selSlot);
    wchar_t muteLbl[64] = {};
    _snwprintf_s(muteLbl, _TRUNCATE,
                 isMuted ? TrW(L"Показать метки #%d", L"Show Pings #%d")
                         : TrW(L"Скрыть метки #%d", L"Hide Pings #%d"),
                 selSlot);
    if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420, muteLbl, "editor/mp_icon_ping.png")) {
        const bool nextMuted = !isMuted;
        if (selSlot >= 1 && selSlot <= LOCKSTEP_MAX_PLAYERS) {
            g_sidebarPeerMuted[selSlot] = nextMuted;
        }
        LockstepNet_SetPeerMuted(selSlot, nextMuted);
    }
    currentY += btnStep;

    if (st == SESSION_HOST_IN_GAME && selSlot >= 2) {
        wchar_t kickLbl[64] = {};
        _snwprintf_s(kickLbl, _TRUNCATE, TrW(L"Кик #%d", L"Kick #%d"), selSlot);
        if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF881818, kickLbl, "editor/mp_icon_stop.png")) {
            SaveSync_HostKickPeer(selSlot);
        }
        currentY += btnStep;
    }
}

static void DrawSidebarActiveCoopStatus(SessionState st, float leftX, float& currentY, float textStep)
{
    const bool twoStates = IsSidebarTwoStatesSession(st);
    if (twoStates) {
        int me = TwoStates_LocalState();
        bool isDiag = (TwoStates_GetBorderOrientation() == COOP_BORDER_DIAGONAL);
        DrawSidebarText(leftX, currentY, 0xFF881111, false,
                        me == 1
                            ? (isDiag ? TrW(L"Роль: СЗ ССР (Хост)", L"Role: NW SSR (Host)")
                                      : TrW(L"Роль: Западная ССР (Хост)", L"Role: West SSR (Host)"))
                            : (isDiag ? TrW(L"Роль: ЮВ ССР (Игрок 2)", L"Role: SE SSR (Player 2)")
                                      : TrW(L"Роль: Восточная ССР (Игрок 2)", L"Role: East SSR (Player 2)")));
    } else {
        DrawSidebarText(leftX, currentY, 0xFF881111, false,
                        TrW(L"Режим: Общая республика", L"Mode: Shared Republic"));
    }
    currentY += textStep;

    if (!twoStates) {
        DrawSidebarMode0StatusLines(st, leftX, currentY, textStep);
    } else if (!IsSidebarActiveHostSession(st)) {
        DrawSidebarText(leftX, currentY, 0xFF663311, false,
                        Lang_SpeedControlMenuLabelW(LockstepNet_GetSpeedControlMode()));
        currentY += textStep;
    }

    if (st == SESSION_HOST_LISTENING) {
        DrawSidebarText(leftX, currentY, 0xFF994000, false,
                        twoStates ? TrW(L"Статус: Ждём 2-го игрока...", L"Status: Waiting Player 2...")
                                  : TrW(L"Статус: Ожидание в лобби...", L"Status: Waiting in lobby..."));
        currentY += textStep;
    } else {
        wchar_t pingLine[96] = {};
        unsigned long long rtt = 0;
        if (LockstepNet_RoundTrip(&rtt)) {
            _snwprintf_s(pingLine, _TRUNCATE,
                         TrW(L"Статус: В сети (пинг %llu мс)", L"Status: Online (ping %llu ms)"), rtt);
        } else {
            wcsncpy_s(pingLine, TrW(L"Статус: В сети", L"Status: Online"), _TRUNCATE);
        }
        DrawSidebarText(leftX, currentY, 0xFF155518, false, pingLine);
        currentY += textStep;
    }

    if (st == SESSION_HOST_LISTENING || SaveSync_IsHostRole()) {
        const bool russian = (Lang_Get() == MP_LANG_RU);
        const UiHostAddressView view = UiCommon_BuildHostAddressView(
            UiCommon_GetCachedLocalAdapters(false), SAVE_SYNC_PORT, SAVE_SYNC_PORT, russian);

        const std::wstring wEp = NativeMenu_Utf8ToWideSafe(view.primaryEndpoint.c_str());
        const std::wstring wTag = NativeMenu_Utf8ToWideSafe(view.primaryTag.c_str());
        wchar_t ipLine[112] = {};
        _snwprintf_s(ipLine, _TRUNCATE, L"LAN IP: %s [%s]", wEp.c_str(), wTag.c_str());
        DrawSidebarText(leftX, currentY, 0xFF183D5D, false, ipLine);
        currentY += textStep;

        const std::vector<LanAdapterInfo> extras = NativeMenu_SelectSidebarExtraAdapters(view.displayAdapters, 2);
        for (const auto& sec : extras) {
            const char* secTag = UiCommon_AdapterKindTag(sec.kind, sec.name, sec.ip, russian);
            const std::wstring wSecTag = NativeMenu_Utf8ToWideSafe(secTag);
            const std::wstring wSecIp = NativeMenu_Utf8ToWideSafe(sec.ip);
            wchar_t secLine[112] = {};
            _snwprintf_s(secLine, _TRUNCATE, L"+ [%s] %s", wSecTag.c_str(), wSecIp.c_str());
            DrawSidebarText(leftX, currentY, 0xFF444444, false, secLine);
            currentY += textStep;
        }

        if (!SteamP2P_IsAvailable() || SteamP2P_GetLocalSteamId() == 0) {
            DrawSidebarText(leftX, currentY, 0xFF666666, false, Lang_SteamOfflineLabelW());
            currentY += textStep;
        }
    }

    if (TwoStates_IsActive()) {
        int me = TwoStates_LocalState();
        int other = (me == 1) ? 2 : 1;

        wchar_t myLine[96] = {};
        _snwprintf_s(myLine, _TRUNCATE,
                     TrW(L"Своя: %.0f РУБ | %.0f $", L"Own: %.0f RUB | %.0f $"),
                     TwoStates_LocalRubles(), TwoStates_LocalDollars());
        DrawSidebarText(leftX, currentY, 0xFF155518, false, myLine);
        currentY += textStep;

        wchar_t partLine[96] = {};
        _snwprintf_s(partLine, _TRUNCATE,
                     TrW(L"Партнёр: %.0f РУБ | %.0f $", L"Partner: %.0f RUB | %.0f $"),
                     TwoStates_GetRubles(other), TwoStates_GetDollars(other));
        DrawSidebarText(leftX, currentY, 0xFF333333, false, partLine);
        currentY += textStep;

        double myDebtRub = 0.0, myDebtUsd = 0.0;
        double partDebtRub = 0.0, partDebtUsd = 0.0;
        int myLoanCnt = 0, partLoanCnt = 0;
        TwoStates_GetLoanDebt(me, &myDebtRub, &myDebtUsd, &myLoanCnt);
        TwoStates_GetLoanDebt(other, &partDebtRub, &partDebtUsd, &partLoanCnt);
        if (myLoanCnt > 0 || partLoanCnt > 0) {
            wchar_t debtLine[112] = {};
            _snwprintf_s(debtLine, _TRUNCATE,
                         TrW(L"Долг: %.0fр/%.0f$ | П: %.0fр/%.0f$",
                             L"Debt: %.0fR/%.0f$ | P: %.0fR/%.0f$"),
                         myDebtRub, myDebtUsd, partDebtRub, partDebtUsd);
            DrawSidebarText(leftX, currentY, 0xFF883315, false, debtLine);
            currentY += textStep;
        }

        float cx = 0.0f, cy = 0.0f, cz = 0.0f;
        if (TwoStates_GetCursorWorldPos(&cx, &cy, &cz)) {
            int zone = TwoStates_GetZoneAt(cx, cz);
            const wchar_t* zText = (zone == 0)
                ? TrW(L"Курсор: Погранзона", L"Cursor: Border Zone")
                : (zone == me ? TrW(L"Курсор: Своя земля", L"Cursor: Own Land")
                              : TrW(L"Курсор: Чужая земля", L"Cursor: Partner's Land"));
            unsigned int zCol = (zone == 0) ? 0xFF995500 : (zone == me ? 0xFF155518 : 0xFF881818);
            DrawSidebarText(leftX, currentY, zCol, false, zText);
            currentY += textStep;
        }
    }

    int nonSdkDlls = 0;
    uint32_t dllRiskFlags = 0u;
    const int totalThirdPartyDlls = ModSync_GetActiveThirdPartyPluginCount(&nonSdkDlls, &dllRiskFlags);
    if (totalThirdPartyDlls > 0) {
        wchar_t dllLine[112] = {};
        if (nonSdkDlls > 0) {
            _snwprintf_s(dllLine, _TRUNCATE,
                         TrW(L"DLL-моды: %d (без SDK: %d%s)", L"DLL Mods: %d (no SDK: %d%s)"),
                         totalThirdPartyDlls, nonSdkDlls,
                         dllRiskFlags != 0u ? TrW(L", риск", L", risk") : L"");
            const char* desync = LockstepNet_Desync();
            const unsigned int col = (desync && desync[0]) ? 0xFF881818 : 0xFF995500;
            DrawSidebarText(leftX, currentY, col, false, dllLine);
        } else {
            _snwprintf_s(dllLine, _TRUNCATE,
                         TrW(L"DLL-моды Co-op SDK: %d", L"Co-op SDK DLLs: %d"),
                         totalThirdPartyDlls);
            DrawSidebarText(leftX, currentY, 0xFF155518, false, dllLine);
        }
        currentY += textStep;
    }
}

static void ExecuteUiNonSdkDllQuarantine(SessionState st)
{
    const int quarantined = ModSync_QuarantineNonSdkSessionPlugins();
    if (quarantined > 0) {
        char msg[224] = {};
        _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                    Tr("Отключено сторонних DLL без Co-op SDK на эту сессию: %d",
                       "Quarantined %d non-SDK third-party DLL plugin(s) for this session"),
                    quarantined);
        TwoStates_AddToast(msg, 1);
        const char* desync = LockstepNet_Desync();
        if (st == SESSION_HOST_IN_GAME && desync && desync[0]) {
            SaveSync_RequestResync();
        }
    }
}

static void DrawSidebarCopyAdapterButton(BYTE* menuObj, const wchar_t* label, const char* copyText,
                                         int btnIdx, ULONGLONG now, float leftX, float& currentY, float btnStep)
{
    if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF183D5D, label, "editor/mp_icon_coop.png")) {
        if (UiCommon_CopyTextToClipboard(copyText)) {
            g_sidebarIpCopiedUntilMs = now + 2000ULL;
            g_sidebarCopiedBtnIdx = btnIdx;
            char toastBuf[160] = {};
            _snprintf_s(toastBuf, sizeof(toastBuf), _TRUNCATE,
                        Tr("LAN IP скопирован: %s", "LAN IP copied: %s"),
                        copyText);
            TwoStates_AddToast(toastBuf, 1);
        } else {
            TwoStates_AddToast(Tr("Не удалось открыть буфер обмена",
                                  "Clipboard is busy, copy manually"), 2);
        }
    }
    currentY += btnStep;
}

static void DrawSidebarCopyIpButtons(BYTE* menuObj, SessionState st, float leftX, float& currentY, float btnStep)
{
    if (st != SESSION_HOST_LISTENING && st != SESSION_HOST_IN_GAME) return;
    const bool russian = (Lang_Get() == MP_LANG_RU);
    const UiHostAddressView view = UiCommon_BuildHostAddressView(
        UiCommon_GetCachedLocalAdapters(false), SAVE_SYNC_PORT, SAVE_SYNC_PORT, russian);
    const ULONGLONG now = GetTickCount64();

    const bool primaryCopied = (now < g_sidebarIpCopiedUntilMs) && (g_sidebarCopiedBtnIdx == 0);
    wchar_t primaryLbl[96] = {};
    if (primaryCopied) {
        wcsncpy_s(primaryLbl, Lang_CopiedLabelW(), _TRUNCATE);
    } else {
        const std::wstring wCopy = NativeMenu_Utf8ToWideSafe(view.primaryCopyText.c_str());
        _snwprintf_s(primaryLbl, _TRUNCATE,
                     TrW(L"Копировать IP (%s)", L"Copy IP (%s)"), wCopy.c_str());
    }
    DrawSidebarCopyAdapterButton(menuObj, primaryLbl, view.primaryCopyText.c_str(), 0, now, leftX, currentY, btnStep);

    if (st == SESSION_HOST_LISTENING) {
        const std::vector<LanAdapterInfo> extras = NativeMenu_SelectSidebarExtraAdapters(view.displayAdapters, 2);
        for (size_t i = 0; i < extras.size(); ++i) {
            const LanAdapterInfo& sec = extras[i];
            const std::string secCopy = UiCommon_FormatCopyableHostIp(sec.ip, SAVE_SYNC_PORT, SAVE_SYNC_PORT);
            if (secCopy.empty()) continue;

            const int btnIdx = static_cast<int>(i) + 1;
            const bool secCopied = (now < g_sidebarIpCopiedUntilMs) && (g_sidebarCopiedBtnIdx == btnIdx);
            wchar_t secLbl[96] = {};
            if (secCopied) {
                wcsncpy_s(secLbl, Lang_CopiedLabelW(), _TRUNCATE);
            } else {
                const char* secTag = UiCommon_AdapterKindTag(sec.kind, sec.name, sec.ip, russian);
                const std::wstring wTag = NativeMenu_Utf8ToWideSafe(secTag);
                const std::wstring wIp = NativeMenu_Utf8ToWideSafe(secCopy.c_str());
                _snwprintf_s(secLbl, _TRUNCATE,
                             TrW(L"Копир. %s (%s)", L"Copy %s (%s)"), wTag.c_str(), wIp.c_str());
            }
            DrawSidebarCopyAdapterButton(menuObj, secLbl, secCopy.c_str(), btnIdx, now, leftX, currentY, btnStep);
        }
    }
}

static void DrawSidebarActiveCoopSection(BYTE* menuObj, SessionState st, float leftX, float& currentY, float textStep, float btnStep, float guiScale)
{
    DrawSidebarActiveCoopStatus(st, leftX, currentY, textStep);
    currentY += guiScale * 8.0f;

    DrawSidebarCopyIpButtons(menuObj, st, leftX, currentY, btnStep);

    if (st == SESSION_HOST_LISTENING && SteamP2P_IsAvailable() && SteamP2P_GetLocalSteamId() != 0) {
        if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF183D5D,
                              Lang_CopySteamCodeLabelW(),
                              "editor/mp_icon_steam.png")) {
            CopyMySteamCodeToClipboard();
        }
        currentY += btnStep;
    }

    if (st == SESSION_HOST_LISTENING || st == SESSION_HOST_IN_GAME) {
        if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF155518,
                              TrW(L"Сохранить кооп-игру", L"Save Co-op Game"),
                              "editor/settings_save.png")) {
            TwoStates_TriggerQuickCoopSave();
        }
        currentY += btnStep;
    }

    if (IsSidebarActiveHostSession(st)) {
        if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                              Lang_SpeedControlMenuLabelW(TwoStates_GetSpeedControlMode()),
                              "editor/mp_icon_sync.png")) {
            CycleSpeedControlModeAndToast();
        }
        currentY += btnStep;
    }

    const bool twoStates = IsSidebarTwoStatesSession(st);
    if (!twoStates) {
        DrawSidebarMode0PeerControls(menuObj, st, leftX, currentY, btnStep);
    }

    if (st == SESSION_HOST_IN_GAME || st == SESSION_CLIENT_IN_GAME) {
        if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                              twoStates ? TrW(L"Камера к партнёру [F6]", L"Camera to Partner [F6]")
                                        : TrW(L"Цикл камер игроков [F6]", L"Cycle Peer Cameras [F6]"),
                              "editor/mp_icon_camera.png")) {
            TwoStates_JumpCameraToPartner();
        }
        currentY += btnStep;

        if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                              TrW(L"Сигнал на карте [Alt+ЛКМ]", L"Ping Map [Alt+LMB]"),
                              "editor/mp_icon_ping.png")) {
            TwoStates_PingAtCursor();
        }
        currentY += btnStep;

        if (TwoStates_IsActive()) {
            if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF155518,
                                  TrW(L"Перевести 50 000 РУБ", L"Send 50,000 RUB"),
                                  "editor/mp_icon_ruble.png")) {
                TwoStates_RequestTransfer(50000.0, 0.0);
            }
            currentY += btnStep;

            if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF155518,
                                  TrW(L"Перевести 50 000 $", L"Send 50,000 USD"),
                                  "editor/mp_icon_dollar.png")) {
                TwoStates_RequestTransfer(0.0, 50000.0);
            }
            currentY += btnStep;
        }

        if (st == SESSION_HOST_IN_GAME) {
            if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                                  TrW(L"Синхронизировать мир", L"Re-sync World"),
                                  "editor/mp_icon_sync.png")) {
                SaveSync_RequestResync();
            }
            currentY += btnStep;
        }

        int nonSdkDlls = 0;
        (void)ModSync_GetActiveThirdPartyPluginCount(&nonSdkDlls, nullptr);
        if (nonSdkDlls > 0) {
            wchar_t qLabel[96] = {};
            _snwprintf_s(qLabel, _TRUNCATE,
                         TrW(L"Карантин DLL без SDK (%d)", L"Quarantine DLLs (%d)"),
                         nonSdkDlls);
            if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF883315,
                                  qLabel, "editor/mp_icon_sync.png")) {
                ExecuteUiNonSdkDllQuarantine(st);
            }
            currentY += btnStep;
        }
    }

    if (TwoStates_IsActive() || TwoStates_GetMode() == COOP_MODE_TWO_STATES) {
        if (st == SESSION_HOST_LISTENING) {
            bool isDiag = (TwoStates_GetBorderOrientation() == COOP_BORDER_DIAGONAL);
            if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                                  isDiag ? TrW(L"Граница: Диагональ", L"Border: Diagonal")
                                         : TrW(L"Граница: По центру", L"Border: Center"),
                                  "editor/mp_icon_border.png")) {
                TwoStates_SetBorderOrientation(isDiag ? COOP_BORDER_VERTICAL : COOP_BORDER_DIAGONAL);
                TwoStates_SaveSettings();
            }
            currentY += btnStep;
        }
        bool show3D = TwoStates_GetShow3DBorder();
        if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                              show3D ? TrW(L"3D-граница: ВКЛ [F7]", L"3D Border: ON [F7]")
                                     : TrW(L"3D-граница: ВЫКЛ [F7]", L"3D Border: OFF [F7]"),
                              "editor/mp_icon_border.png")) {
            TwoStates_SetShow3DBorder(!show3D);
            TwoStates_SaveSettings();
        }
        currentY += btnStep;
    }

    if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                          Lang_Get() == MP_LANG_EN ? L"Language: English" : L"Язык: Русский",
                          "editor/mp_icon_lang.png")) {
        Lang_Toggle();
        TwoStates_SaveSettings();
    }
    currentY += btnStep;

    if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF881818,
                          st == SESSION_HOST_LISTENING
                              ? TrW(L"Остановить сервер", L"Stop Server")
                              : TrW(L"Отключиться от коопа", L"Disconnect"),
                          "editor/mp_icon_stop.png")) {
        SaveSync_RequestDisconnect();
    }
    currentY += btnStep;

    if (DrawSidebarButton(menuObj, leftX, currentY, 0xFF282420,
                          TrW(L"<< Назад", L"<< Back"),
                          "editor/mp_icon_back.png")) {
        g_inGameCoopSubTab = false;
        g_sidebarSubTabSwitchTick = GetTickCount64();
        g_sidebarWaitRelease = true;
    }
    currentY += btnStep;
}

static void CallSystemTabBuildWithHiddenTitle(BYTE* menuObj)
{
    BYTE* titleCallSite = g_exeBase + SYSTAB_ROOT_TITLE_RVA;
    BYTE savedCallBytes[6] = {};
    DWORD oldProt = 0;
    const BOOL patched = VirtualProtect(titleCallSite, 6, PAGE_EXECUTE_READWRITE, &oldProt);
    if (patched) {
        memcpy(savedCallBytes, titleCallSite, 6);
        memset(titleCallSite, 0x90, 6);
        FlushInstructionCache(GetCurrentProcess(), titleCallSite, 6);
    }
    __try {
        g_origSystemTabBuild(menuObj);
    } __finally {
        if (patched) {
            memcpy(titleCallSite, savedCallBytes, 6);
            FlushInstructionCache(GetCurrentProcess(), titleCallSite, 6);
            DWORD dummyProt = 0;
            VirtualProtect(titleCallSite, 6, oldProt, &dummyProt);
        }
    }
}

static void DrawSidebarCoopSubTab(BYTE* menuObj)
{
    BYTE savedCheat = *(BYTE*)(menuObj + SYSTAB_CHEAT_BYTE_OFF);
    *(BYTE*)(menuObj + SYSTAB_CHEAT_BYTE_OFF) = 0;
    *(int*)(menuObj + SYSTAB_SUBTAB_IDX_OFF) = -2;

    CallSystemTabBuildWithHiddenTitle(menuObj);

    *(BYTE*)(menuObj + SYSTAB_CHEAT_BYTE_OFF) = savedCheat;
    int afterSubTab = *(int*)(menuObj + SYSTAB_SUBTAB_IDX_OFF);
    *(int*)(menuObj + SYSTAB_SUBTAB_IDX_OFF) = -1;

    if (!*(void**)(menuObj + SYSTAB_TAB_PTR_OFF)) {
        g_inGameCoopSubTab = false;
        g_sidebarLClickAvailable = false;
        return;
    }
    if (afterSubTab == -1) {
        g_inGameCoopSubTab = false;
        g_sidebarLClickAvailable = false;
        *(BYTE*)(g_exeBase + INPUT_LCLICK_RVA) = 0;
        return;
    }

    float guiScale = *(float*)(g_exeBase + GUI_SCALE_RVA);
    float leftX = guiScale * 102.0f;
    float baseEndY = (*(float*)(menuObj + SYSTAB_PANEL_H_OFF) - guiScale * 730.0f);

    DrawSidebarText(guiScale * 150.0f, baseEndY - guiScale * 64.0f, 0xFF505050, true,
                    TrW(L"Кооператив", L"Co-op"));

    float currentY = baseEndY - guiScale * 4.0f;
    float textStep = guiScale * 22.0f;
    float btnStep  = guiScale * 35.0f;

    SessionState st = SaveSync_GetState();
    bool inActiveGame = (st == SESSION_HOST_LISTENING || st == SESSION_HOST_IN_GAME || st == SESSION_CLIENT_IN_GAME);
    if (!inActiveGame && !TwoStates_IsActive()) {
        DrawSidebarSingleplayerSection(menuObj, leftX, currentY, textStep, btnStep, guiScale);
    } else {
        DrawSidebarActiveCoopSection(menuObj, st, leftX, currentY, textStep, btnStep, guiScale);
    }
    *(float*)(menuObj + SYSTAB_PANEL_H_OFF) = currentY + guiScale * 736.0f;
}

static void Hook_SystemTabBuildInner(BYTE* menuObj)
{
    __try {
        SessionState st = SaveSync_GetState();
        bool inActiveGame = (st == SESSION_HOST_LISTENING || st == SESSION_HOST_IN_GAME || st == SESSION_CLIENT_IN_GAME) || TwoStates_IsActive();
        if (!inActiveGame) {
            g_inGameCoopSubTab = false;
            if (g_origSystemTabBuild) g_origSystemTabBuild(menuObj);
            return;
        }

        bool focused = (*(BYTE*)(g_exeBase + WINDOW_FOCUS_BYTE_RVA) != 0) && IsGameWindowFocused() &&
                       !SyncBlock_BlocksWorldInput() && !SaveSync_IsWaitingLobbyActive();
        bool rawClickByte = (*(BYTE*)(g_exeBase + INPUT_LCLICK_RVA) != 0);
        bool lmbDown = focused &&
                       (rawClickByte ||
                        (*(BYTE*)(g_exeBase + INPUT_LHELD_RVA) != 0) ||
                        ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0));
        if (!lmbDown) {
            g_sidebarWaitRelease = false;
        } else if (g_sidebarWaitRelease && rawClickByte) {
            *(BYTE*)(g_exeBase + INPUT_LCLICK_RVA) = 0;
            rawClickByte = false;
        }
        bool subTabCooledDown = (GetTickCount64() - g_sidebarSubTabSwitchTick) >= 250ULL;
        bool lmbEdge = (lmbDown && !g_prevSidebarLmbDown && !g_sidebarWaitRelease && subTabCooledDown);
        g_prevSidebarLmbDown = lmbDown;
        g_sidebarLClickAvailable = (!g_sidebarWaitRelease && subTabCooledDown) && (rawClickByte || lmbEdge);

        int curSubTab = *(int*)(menuObj + SYSTAB_SUBTAB_IDX_OFF);
        if (curSubTab != -1) {
            g_inGameCoopSubTab = false;
            g_sidebarLClickAvailable = false;
            g_origSystemTabBuild(menuObj);
            return;
        }

        if (g_inGameCoopSubTab) {
            DrawSidebarCoopSubTab(menuObj);
            return;
        }

        bool hadNativeClickBefore = (*(BYTE*)(g_exeBase + INPUT_LCLICK_RVA) != 0);
        g_origSystemTabBuild(menuObj);
        if (hadNativeClickBefore && *(BYTE*)(g_exeBase + INPUT_LCLICK_RVA) == 0) {
            g_sidebarLClickAvailable = false;
        }

        if (!*(void**)(menuObj + SYSTAB_TAB_PTR_OFF) || *(int*)(menuObj + SYSTAB_SUBTAB_IDX_OFF) != -1) {
            g_sidebarLClickAvailable = false;
            return;
        }

        float guiScale = *(float*)(g_exeBase + GUI_SCALE_RVA);
        float leftX = guiScale * 102.0f;
        float currentY = (*(float*)(menuObj + SYSTAB_PANEL_H_OFF) - guiScale * 730.0f) + guiScale * 30.0f;

        st = SaveSync_GetState();
        inActiveGame = (st == SESSION_HOST_LISTENING || st == SESSION_HOST_IN_GAME || st == SESSION_CLIENT_IN_GAME);
        unsigned int btnCol = (inActiveGame || TwoStates_IsActive()) ? 0xFF155518 : 0xFF881818;
        const wchar_t* btnText = (inActiveGame || TwoStates_IsActive())
            ? TrW(L"КООПЕРАТИВ [В СЕТИ]", L"CO-OP [ONLINE]")
            : TrW(L"КООПЕРАТИВ", L"CO-OP MENU");

        if (DrawSidebarButton(menuObj, leftX, currentY, btnCol, btnText, "editor/mp_icon_coop.png")) {
            g_inGameCoopSubTab = true;
            g_sidebarSubTabSwitchTick = GetTickCount64();
            g_sidebarWaitRelease = true;
            UiCommon_RefreshLocalAdaptersCache();
            DiagLog_Printf("UI", "In-game Left Sidebar ('system' tab): opened native Co-op sub-tab");
        }
        currentY += guiScale * 38.0f;
        *(float*)(menuObj + SYSTAB_PANEL_H_OFF) = currentY + guiScale * 736.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (g_origSystemTabBuild) g_origSystemTabBuild(menuObj);
    }
}

static void __fastcall Hook_SystemTabBuild(BYTE* menuObj)
{
    DiagLog_BeginSafeSeh();
    Hook_SystemTabBuildInner(menuObj);
    DiagLog_EndSafeSeh();
}

static int SyncSidebarIconsFromDir(const char* srcEditorDir, const char* dstEditorDir)
{
    if (!srcEditorDir || !srcEditorDir[0] || !dstEditorDir || !dstEditorDir[0]) return 0;

    const DWORD srcAttr = GetFileAttributesA(srcEditorDir);
    if (srcAttr == INVALID_FILE_ATTRIBUTES || (srcAttr & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        return 0;
    }

    DWORD dstAttr = GetFileAttributesA(dstEditorDir);
    if (dstAttr == INVALID_FILE_ATTRIBUTES) {
        if (CreateDirectoryA(dstEditorDir, nullptr) == FALSE) {
            return 0;
        }
    } else if ((dstAttr & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        return 0;
    }

    char wild[MAX_PATH] = {};
    if (_snprintf_s(wild, sizeof(wild), _TRUNCATE, "%s\\mp_icon_*.png", srcEditorDir) <= 0) {
        return 0;
    }

    WIN32_FIND_DATAA fd = {};
    HANDLE hFind = FindFirstFileA(wild, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return 0;

    int copied = 0;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) continue;
        char srcFile[MAX_PATH] = {};
        char dstFile[MAX_PATH] = {};
        if (_snprintf_s(srcFile, sizeof(srcFile), _TRUNCATE, "%s\\%s", srcEditorDir, fd.cFileName) <= 0 ||
            _snprintf_s(dstFile, sizeof(dstFile), _TRUNCATE, "%s\\%s", dstEditorDir, fd.cFileName) <= 0) {
            continue;
        }
        if (CopyFileA(srcFile, dstFile, TRUE) != FALSE) {
            ++copied;
        }
    } while (FindNextFileA(hFind, &fd) != FALSE);
    FindClose(hFind);
    return copied;
}

int NativeMenu_SyncSidebarIconsFromDirsForTest(const char* srcEditorDir, const char* dstEditorDir)
{
    return SyncSidebarIconsFromDir(srcEditorDir, dstEditorDir);
}

static bool TrimPathLastComponent(char* path)
{
    if (!path || !path[0]) return false;
    char* s1 = strrchr(path, '\\');
    char* s2 = strrchr(path, '/');
    char* slash = (!s1) ? s2 : (!s2 ? s1 : (s1 > s2 ? s1 : s2));
    if (!slash) return false;
    *slash = '\0';
    return path[0] != '\0';
}

static void SyncSidebarIconsFromOwnModRoot(void)
{
    char exePath[MAX_PATH] = {};
    if (!GetModuleFileNameA(nullptr, exePath, MAX_PATH) || !TrimPathLastComponent(exePath)) return;

    char dstEditorDir[MAX_PATH] = {};
    if (_snprintf_s(dstEditorDir, sizeof(dstEditorDir), _TRUNCATE, "%s\\media_soviet\\editor", exePath) <= 0) return;
    const DWORD dstAttr = GetFileAttributesA(dstEditorDir);
    if (dstAttr == INVALID_FILE_ATTRIBUTES || (dstAttr & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        return;
    }

    HMODULE hSelf = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(&NativeMenu_Install), &hSelf) || !hSelf) {
        return;
    }
    char dllDir[MAX_PATH] = {};
    if (!GetModuleFileNameA(hSelf, dllDir, MAX_PATH) || !TrimPathLastComponent(dllDir)) return;

    static const char* const kRelCandidates[2] = {
        "\\..\\..\\..\\media_soviet\\editor",
        "\\..\\media_soviet\\editor"
    };
    int totalCopied = 0;
    for (const char* rel : kRelCandidates) {
        char rawSrc[MAX_PATH] = {};
        char normSrc[MAX_PATH] = {};
        if (_snprintf_s(rawSrc, sizeof(rawSrc), _TRUNCATE, "%s%s", dllDir, rel) <= 0) continue;
        if (GetFullPathNameA(rawSrc, MAX_PATH, normSrc, nullptr) == 0) continue;
        totalCopied += SyncSidebarIconsFromDir(normSrc, dstEditorDir);
    }
    if (totalCopied > 0) {
        DiagLog_Printf("UI", "Synced %d missing sidebar icon(s) into %s", totalCopied, dstEditorDir);
    }
}

bool NativeMenu_Install(void)
{
    if (!g_exeBase) return false;
    SyncSidebarIconsFromOwnModRoot();
    g_origMainMenuBuild = (MainMenuBuildFn)(g_exeBase + MENU_BUILD_FN_RVA);
    g_origSystemTabBuild = (SystemTabBuildFn)(g_exeBase + SYSTAB_BUILD_FN_RVA);

    BYTE* at = g_exeBase + MENU_CALL_SITE_RVA;
    int rel = 0;
    memcpy(&rel, at + 1, 4);
    if (at[0] != 0xE8 || (MENU_CALL_SITE_RVA + 5 + rel) != MENU_BUILD_FN_RVA) {
        Logf("republicmp  NATIVE_MENU: call site at 0x%X did not match 0x%X (got op=%02X target=0x%X)",
             MENU_CALL_SITE_RVA, MENU_BUILD_FN_RVA, at[0], MENU_CALL_SITE_RVA + 5 + rel);
        return false;
    }

    g_menuRelay = AllocNear(g_exeBase + MENU_CALL_SITE_RVA, 64);
    if (!g_menuRelay) {
        Logf("republicmp  NATIVE_MENU: AllocNear failed");
        return false;
    }

    DWORD oldProt = 0;
    VirtualProtect(g_menuRelay, 32, PAGE_EXECUTE_READWRITE, &oldProt);
    g_menuRelay[0] = 0xFF;
    g_menuRelay[1] = 0x25;
    g_menuRelay[2] = g_menuRelay[3] = g_menuRelay[4] = g_menuRelay[5] = 0;
    void* dst = (void*)&Hook_MainMenuBuild;
    memcpy(g_menuRelay + 6, &dst, 8);

    BYTE* sysRelay = g_menuRelay + 16;
    sysRelay[0] = 0xFF;
    sysRelay[1] = 0x25;
    sysRelay[2] = sysRelay[3] = sysRelay[4] = sysRelay[5] = 0;
    void* sysDst = (void*)&Hook_SystemTabBuild;
    memcpy(sysRelay + 6, &sysDst, 8);

    VirtualProtect(g_menuRelay, 32, PAGE_EXECUTE_READ, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), g_menuRelay, 32);

    long long toRelay = (long long)g_menuRelay - (long long)(at + 5);
    if (toRelay < INT_MIN || toRelay > INT_MAX) {
        Logf("republicmp  NATIVE_MENU: relay out of rel32 range");
        return false;
    }

    BYTE patch[5] = { 0xE8 };
    int rel32 = (int)toRelay;
    memcpy(patch + 1, &rel32, 4);
    VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &oldProt);
    memcpy(at, patch, 5);
    VirtualProtect(at, 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), at, 5);

    Logf("republicmp  NATIVE_MENU: installed native Main Menu hook at RVA 0x%X -> 0x%X",
         MENU_CALL_SITE_RVA, MENU_BUILD_FN_RVA);

    // Install In-Game Left Sidebar 'system' tab hook (RVA 0x31EAF8 -> 0x337450)
    BYTE* sysAt = g_exeBase + SYSTAB_CALL_SITE_RVA;
    int sysRel = 0;
    memcpy(&sysRel, sysAt + 1, 4);
    if (sysAt[0] == 0xE8 && (SYSTAB_CALL_SITE_RVA + 5 + sysRel) == SYSTAB_BUILD_FN_RVA) {
        long long toSysRelay = (long long)sysRelay - (long long)(sysAt + 5);
        if (toSysRelay >= INT_MIN && toSysRelay <= INT_MAX) {
            BYTE sysPatch[5] = { 0xE8 };
            int sysRel32 = (int)toSysRelay;
            memcpy(sysPatch + 1, &sysRel32, 4);
            VirtualProtect(sysAt, 5, PAGE_EXECUTE_READWRITE, &oldProt);
            memcpy(sysAt, sysPatch, 5);
            VirtualProtect(sysAt, 5, oldProt, &oldProt);
            FlushInstructionCache(GetCurrentProcess(), sysAt, 5);
            Logf("republicmp  NATIVE_MENU: installed in-game Left Sidebar ('system' tab) hook at RVA 0x%X -> 0x%X",
                 SYSTAB_CALL_SITE_RVA, SYSTAB_BUILD_FN_RVA);
        }
    } else {
        Logf("republicmp  NATIVE_MENU: system tab call site at 0x%X did not match 0x%X",
             SYSTAB_CALL_SITE_RVA, SYSTAB_BUILD_FN_RVA);
    }

    return true;
}

static bool g_showAutoJoinWaitBadge = false;
static bool g_autoJoinPendingFlag = false;

struct TestbedAutoState {
    bool flagsChecked = false;
    bool hostMode = false;
    int  targetSpeed = 1;
    bool hostPending = false;
    bool unpausePending = false;
    int  inGameFrames = 0;
    bool joinLan = false;
    bool lanScanStarted = false;
    int  lanProbeCooldown = 0;
    int  menuReadyFrames = 0;
};
static TestbedAutoState g_testbedAuto;

static void InitTestbedAutoFlagsOnce(TestbedAutoState& st)
{
    if (st.flagsChecked) return;
    st.flagsChecked = true;
    char envBuf[32] = {};
    const char* cmdLine = GetCommandLineA();
    if ((GetEnvironmentVariableA("REPUBLICMP_AUTO_HOST", envBuf, sizeof(envBuf)) > 0 && envBuf[0] == '1') ||
        (cmdLine && strstr(cmdLine, "--mp-autohost") != nullptr)) {
        char speedEnv[32] = {};
        if (GetEnvironmentVariableA("REPUBLICMP_AUTO_SPEED", speedEnv, sizeof(speedEnv)) > 0 && speedEnv[0] == '2') {
            st.targetSpeed = 2;
        }
        char modeEnv[32] = {};
        if (GetEnvironmentVariableA("REPUBLICMP_AUTO_MODE", modeEnv, sizeof(modeEnv)) > 0) {
            if (modeEnv[0] == '0') TwoStates_SetMode(COOP_MODE_ONE_STATE);
            else if (modeEnv[0] == '1') TwoStates_SetMode(COOP_MODE_TWO_STATES);
        }
        char orientEnv[32] = {};
        if (GetEnvironmentVariableA("REPUBLICMP_AUTO_BORDER_ORIENT", orientEnv, sizeof(orientEnv)) > 0) {
            if (orientEnv[0] == '0') {
                TwoStates_SetBorderOrientation(COOP_BORDER_VERTICAL);
                TwoStates_NotePreloadBorderSettingEdited(true, false);
            } else if (orientEnv[0] == '1') {
                TwoStates_SetBorderOrientation(COOP_BORDER_DIAGONAL);
                TwoStates_NotePreloadBorderSettingEdited(true, false);
            }
        }
        st.hostMode = true;
        st.hostPending = true;
        st.unpausePending = true;
        DiagLog_Printf("UI", "Dual-Window Testbed: REPUBLICMP_AUTO_HOST=1 active (targetSpeed=%d, will auto-load & host from Main Menu)",
                       st.targetSpeed);
    }
    envBuf[0] = '\0';
    if ((GetEnvironmentVariableA("REPUBLICMP_AUTO_JOIN", envBuf, sizeof(envBuf)) > 0 && envBuf[0] != '0') ||
        (cmdLine && strstr(cmdLine, "--mp-autojoin") != nullptr)) {
        g_autoJoinPendingFlag = true;
        st.joinLan = (_stricmp(envBuf, "LAN") == 0);
        DiagLog_Printf("UI", "Dual-Window Testbed: REPUBLICMP_AUTO_JOIN=%s active (will auto-join %s when Host opens)",
                       st.joinLan ? "LAN" : "1", st.joinLan ? "via UDP LAN discovery" : "127.0.0.1");
    }
}

static void TickAutoHostLobbyStart(TestbedAutoState& st)
{
    if (!st.hostMode || SaveSync_GetState() != SESSION_HOST_LISTENING) return;
    int expected = SaveSync_GetExpectedAutoClients();
    if (expected <= 0) expected = 1;

    SaveSyncLobbyPeerRow rows[LOCKSTEP_MAX_PLAYERS] = {};
    const int rowCount = SaveSync_GetLobbyRoster(rows, LOCKSTEP_MAX_PLAYERS);
    int readyCount = 0;
    int precheckCount = 0;
    for (int i = 0; i < rowCount; ++i) {
        if (rows[i].isHost) continue;
        if (rows[i].phase == PEER_JOIN_LOBBY_READY) ++readyCount;
        else if (rows[i].phase == PEER_JOIN_PRECHECKING) ++precheckCount;
    }
    if (readyCount >= expected && precheckCount == 0 && SaveSync_CanHostStartLobbyGame()) {
        SaveSync_RequestStartLobbyGame();
    }
}

static void TickAutoHostUnpause(TestbedAutoState& st, bool worldLoaded)
{
    if (!st.hostMode) return;
    if (!worldLoaded || SaveSync_GetState() != SESSION_HOST_IN_GAME) {
        st.unpausePending = true;
        st.inGameFrames = 0;
        return;
    }
    int expected = SaveSync_GetExpectedAutoClients();
    if (expected <= 0) expected = 1;
    if (LockstepNet_ActivePeerCount() < expected) {
        st.inGameFrames = 0;
        return;
    }
    if (!st.unpausePending || ++st.inGameFrames < 30) return;
    st.unpausePending = false;
    bool paused = false;
    int speed = 1;
    Determinism_SessionSpeed(&paused, &speed);
    if (paused || speed != st.targetSpeed) {
        DiagLog_Printf("UI", "Dual-Window Testbed: %d client(s) in game -> auto-resuming Lockstep simulation at Speed %d",
                       LockstepNet_ActivePeerCount(), st.targetSpeed);
        Determinism_RequestSpeed(st.targetSpeed);
    }
}

static bool TryAutoJoinLanHost(TestbedAutoState& st)
{
    if (!st.lanScanStarted) {
        st.lanScanStarted = true;
        LanDiscovery_StartScan();
        LanDiscovery_ProbeNow();
        st.lanProbeCooldown = 45;
    } else if (--st.lanProbeCooldown <= 0) {
        LanDiscovery_ProbeNow();
        st.lanProbeCooldown = 45;
    }
    const std::vector<LanHostEntry> hosts = LanDiscovery_GetHosts();
    for (const LanHostEntry& h : hosts) {
        if (h.protocolMatch && h.connectIp[0] != '\0') {
            g_autoJoinPendingFlag = false;
            st.lanScanStarted = false;
            LanDiscovery_StopScan();
            strncpy_s(g_joinAddress, h.connectIp, _TRUNCATE);
            DiagLog_Printf("SMOKE",
                           "[SMOKE_ACT] step=LAN_DISCOVERY_JOIN role=CLIENT status=VERIFIED detail=ip=%s,port=%u,sameMachine=%d",
                           h.connectIp, static_cast<unsigned>(h.tcpPort), h.sameMachine ? 1 : 0);
            SaveSync_StartClient(h.connectIp);
            return true;
        }
    }
    return false;
}

static bool TickMenuAutoHostOrJoin(TestbedAutoState& st)
{
    if (++st.menuReadyFrames < 45) return false;
    if (st.hostPending) {
        st.hostPending = false;
        TwoStates_MountSaveBank(true);
        TwoStates_SetImportingSpSave(false);
        char autoSaveName[128] = {};
        const bool hasEnvSave = (GetEnvironmentVariableA("REPUBLICMP_AUTO_SAVE", autoSaveName, sizeof(autoSaveName)) > 0 &&
                                 autoSaveName[0] != '\0');
        if (hasEnvSave || (TwoStates_GetLatestCoopSaveName(autoSaveName, sizeof(autoSaveName)) && autoSaveName[0])) {
            g_hostOnNextLoad = true;
            g_delegatedToLaunchScreen = false;
            SetNativeMenuPage(NATIVE_PAGE_ROOT);
            DiagLog_Printf("UI", "Dual-Window Testbed: auto-starting Host with %s save [%s]",
                           hasEnvSave ? "env" : "latest Co-op", autoSaveName);
            TriggerLoadSave(autoSaveName);
        } else {
            DiagLog_Printf("UI", "Dual-Window Testbed: no Co-op save found for auto-host; opening Host menu");
            SetNativeMenuPage(NATIVE_PAGE_HOST);
        }
        return false;
    }
    if (!g_autoJoinPendingFlag) return false;
    if (st.joinLan) {
        return !TryAutoJoinLanHost(st);
    }
    if (SaveSync_IsLocalPcHostWaiting()) {
        g_autoJoinPendingFlag = false;
        strncpy_s(g_joinAddress, "127.0.0.1", _TRUNCATE);
        DiagLog_Printf("UI", "Dual-Window Testbed: detected open Local PC Host -> auto-connecting to 127.0.0.1");
        SaveSync_StartClient("127.0.0.1");
        return false;
    }
    return true;
}

static bool TickTestbedAutomationNonUi(bool worldLoaded, int screenId)
{
    InitTestbedAutoFlagsOnce(g_testbedAuto);
    TickAutoHostLobbyStart(g_testbedAuto);
    TickAutoHostUnpause(g_testbedAuto, worldLoaded);

    bool showWaitingBadge = false;
    if (!worldLoaded && screenId == 1 && SaveSync_GetState() == SESSION_IDLE) {
        showWaitingBadge = TickMenuAutoHostOrJoin(g_testbedAuto);
    }

    SmokeDriver_Tick(worldLoaded);
    return showWaitingBadge;
}

static void DrawAutoJoinWaitBadge(ImVec2 displaySize)
{
    ImGui::SetNextWindowPos(ImVec2(displaySize.x - 16.0f, 14.0f), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.14f, 0.10f, 0.07f, 0.95f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.95f, 0.75f, 0.25f, 0.95f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f);
    ImGuiWindowFlags wflags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                              ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove |
                              ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing;
    if (ImGui::Begin("##RepublicMP_AutoJoinWait", nullptr, wflags)) {
        ImGui::TextColored(ImVec4(0.95f, 0.85f, 0.35f, 1.0f), "%s",
                           Tr("Тестовый стенд: ожидание запуска окна Хоста (127.0.0.1)...",
                              "Testbed: waiting for Host window to open server (127.0.0.1)..."));
        ImGui::SameLine();
        if (ImGui::SmallButton(Tr("Отмена", "Cancel"))) {
            g_autoJoinPendingFlag = false;
        }
        if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) ||
            ImGui::IsItemHovered()) {
            g_overlayHovered = true;
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

static void DrawLaunchScreenCoopBadge(int screenId, ImVec2 displaySize)
{
    if (!g_hostOnNextLoad && !g_delegatedToLaunchScreen) return;

    ImGui::SetNextWindowPos(ImVec2(displaySize.x - 16.0f, 14.0f), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.15f, 0.11f, 0.08f, 0.96f));
    ImGui::PushStyleColor(ImGuiCol_Border, g_hostOnNextLoad ? ImVec4(0.95f, 0.75f, 0.25f, 0.95f)
                                                            : ImVec4(0.55f, 0.42f, 0.28f, 0.85f));
    ImGui::PushStyleColor(ImGuiCol_Button, g_hostOnNextLoad ? ImVec4(0.20f, 0.52f, 0.22f, 0.95f)
                                                            : ImVec4(0.58f, 0.18f, 0.14f, 0.95f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, g_hostOnNextLoad ? ImVec4(0.26f, 0.66f, 0.28f, 1.0f)
                                                                   : ImVec4(0.76f, 0.24f, 0.18f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 8.0f));

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                             ImGuiWindowFlags_NoNav;
    if (ImGui::Begin("##RepublicMP_LaunchScreenBar", nullptr, flags)) {
        if (g_hostOnNextLoad) {
            if (screenId == 2 && TwoStates_IsCoopBankMounted()) {
                ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.45f, 1.0f), "%s",
                                   Tr("КООП-СОХРАНЕНИЯ (режим и казна из сейва)",
                                      "CO-OP SAVES (mode & budget restored from save)"));
            } else {
                ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.45f, 1.0f), "%s",
                                   (screenId == 2 && TwoStates_IsImportingSpSave())
                                       ? Tr("Импорт одиночного сейва в КООП:", "Import SP Save to CO-OP:")
                                       : Tr("Запуск: КООП-СЕРВЕР", "Launch: CO-OP SERVER"));
                ImGui::SameLine();
                int mode = TwoStates_GetMode();
                if (ImGui::SmallButton(mode == COOP_MODE_TWO_STATES
                                       ? Tr("2 государства", "Two States")
                                       : Tr("1 государство", "One State"))) {
                    TwoStates_SetMode(mode == COOP_MODE_TWO_STATES ? COOP_MODE_ONE_STATE : COOP_MODE_TWO_STATES);
                    TwoStates_SaveSettings();
                }
                if (TwoStates_GetMode() != COOP_MODE_TWO_STATES) {
                    ImGui::SameLine();
                    char maxPBadge[48] = {};
                    _snprintf_s(maxPBadge, sizeof(maxPBadge), _TRUNCATE,
                                Tr("до %d игр.", "up to %dP"), TwoStates_GetEffectiveMaxPlayers());
                    if (ImGui::SmallButton(maxPBadge)) {
                        CycleMode0MaxPlayersAndSave();
                    }
                }
                ImGui::SameLine();
                if (ImGui::SmallButton(Tr("Выкл кооп", "Singleplayer"))) {
                    g_hostOnNextLoad = false;
                    TwoStates_SetImportingSpSave(false);
                }
            }
        } else {
            ImGui::TextColored(ImVec4(0.85f, 0.80f, 0.70f, 1.0f), "%s",
                               (screenId == 2)
                                   ? Tr("Одиночные сохранения", "Singleplayer Saves")
                                   : Tr("Запуск: Одиночная игра", "Launch: Singleplayer"));
            ImGui::SameLine();
            if (ImGui::SmallButton(screenId == 2
                                   ? Tr("Импорт в Кооп-сервер", "Import to Co-op Server")
                                   : Tr("Включить Кооп-сервер", "Enable Co-op Server"))) {
                g_hostOnNextLoad = true;
                if (screenId == 2 && !TwoStates_IsCoopBankMounted()) {
                    TwoStates_SetImportingSpSave(true);
                }
            }
        }

        if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem))
            g_overlayHovered = true;
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(4);
}

static void DrawManualJoinModal(ImVec2 displaySize)
{
    ImGui::SetNextWindowPos(ImVec2(displaySize.x * 0.5f, displaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(490.0f, 225.0f), ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.16f, 0.11f, 0.08f, 0.98f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.90f, 0.70f, 0.25f, 0.95f));
    ImGui::PushStyleColor(ImGuiCol_TitleBg, ImVec4(0.45f, 0.14f, 0.10f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImVec4(0.60f, 0.18f, 0.12f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.58f, 0.18f, 0.14f, 0.95f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.78f, 0.25f, 0.18f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f);

    ImGuiWindowFlags mflags = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin(Tr("Подключение к серверу — Адрес###ManualJoinModal",
                        "Join Server — Address###ManualJoinModal"), &g_showManualJoinModal, mflags)) {
        const bool steamOnline = SteamP2P_IsAvailable() && SteamP2P_GetLocalSteamId() != 0;
        ImGui::TextColored(ImVec4(0.95f, 0.85f, 0.60f, 1.0f), "%s",
                           steamOnline
                               ? Tr("Введите IPv4, IP:порт или steam:<SteamID>:",
                                    "Enter IPv4, IP:port or steam:<SteamID>:")
                               : Tr("Введите IPv4 или IP:порт хоста:",
                                    "Enter host IPv4 or IP:port:"));
        ImGui::TextColored(ImVec4(0.76f, 0.72f, 0.62f, 1.0f), "%s",
                           Tr("Примеры: 192.168.1.50 | 26.x.x.x (Radmin) | 127.0.0.1 | 192.168.1.50:5556",
                              "Examples: 192.168.1.50 | 26.x.x.x (Radmin) | 127.0.0.1 | 192.168.1.50:5556"));

        if (ImGui::IsWindowAppearing()) {
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::SetNextItemWidth(350.0f);
        bool enterPressed = ImGui::InputText("##manual_join_ip", g_joinAddress, sizeof(g_joinAddress),
                                             ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if (ImGui::Button(Tr("Вставить", "Paste"))) {
            PasteAddressFromClipboard();
        }

        if (steamOnline) {
            ImGui::Spacing();
            if (ImGui::SmallButton(Tr("Скопировать мой код Steam для друга", "Copy My Steam Code for Friend"))) {
                CopyMySteamCodeToClipboard();
            }
        } else {
            ImGui::TextColored(ImVec4(0.72f, 0.68f, 0.56f, 1.0f), "%s", Lang_SteamOfflineLabel());
        }

        ImGui::Spacing();
        if (ImGui::Button(Tr("Подключиться", "Connect"), ImVec2(210.0f, 34.0f)) || enterPressed) {
            StartJoinTargetFromMenu(g_joinAddress);
        }
        ImGui::SameLine();
        if (ImGui::Button(Tr("Отмена", "Cancel"), ImVec2(120.0f, 34.0f)) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            g_showManualJoinModal = false;
        }
        g_overlayHovered = true;
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(6);
}

struct ConflictBannerCache {
    bool        valid;
    bool        russian;
    int         count;
    bool        critical;
    size_t      entryCount;
    std::string title;
    std::string body;
    std::string clipText;
};
static ConflictBannerCache g_conflictBannerCache = {};
static bool g_conflictBannerShownLogged = false;

static bool EnsureConflictBannerCacheAndLog()
{
    const int count = PluginConflict_GetCount();
    if (count <= 0) return false;

    const bool russian = (Lang_Get() != MP_LANG_EN);
    if (!g_conflictBannerCache.valid ||
        g_conflictBannerCache.russian != russian ||
        g_conflictBannerCache.count != count) {
        const std::vector<PluginConflictEntry> entries = PluginConflict_GetEntries();
        if (entries.empty()) {
            g_conflictBannerCache.valid = false;
            return false;
        }
        g_conflictBannerCache.valid = true;
        g_conflictBannerCache.russian = russian;
        g_conflictBannerCache.count = count;
        g_conflictBannerCache.critical = PluginConflict_HasLoadedConflict();
        g_conflictBannerCache.entryCount = entries.size();
        g_conflictBannerCache.title = PluginConflict_FormatBannerTitle(russian);
        g_conflictBannerCache.body = PluginConflict_FormatBannerBody(russian, 3);
        g_conflictBannerCache.clipText.clear();
        const size_t copyCount = entries.size() < 3 ? entries.size() : 3;
        for (size_t i = 0; i < copyCount; ++i) {
            if (!g_conflictBannerCache.clipText.empty()) {
                g_conflictBannerCache.clipText.append("\r\n");
            }
            g_conflictBannerCache.clipText.append(entries[i].fullPath[0] ? entries[i].fullPath : entries[i].fileName);
        }
    }

    if (!g_conflictBannerShownLogged) {
        g_conflictBannerShownLogged = true;
        DiagLog_Printf("CONFLICT", "Banner shown (count=%zu, critical=%d)",
                       g_conflictBannerCache.entryCount, g_conflictBannerCache.critical ? 1 : 0);
    }
    return true;
}

static bool g_dllQuarantineBannerDismissed = false;

static bool BeginTopSovietAlertBanner(const char* windowId, ImVec2 displaySize, bool critical, float* outMaxW)
{
    const float maxW = (displaySize.x > 460.0f)
        ? ((displaySize.x - 40.0f < 780.0f) ? (displaySize.x - 40.0f) : 780.0f)
        : 420.0f;
    if (outMaxW) *outMaxW = maxW;

    ImGui::SetNextWindowPos(ImVec2(displaySize.x * 0.5f, 18.0f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(420.0f, 0.0f), ImVec2(maxW, 340.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, critical ? ImVec4(0.22f, 0.06f, 0.06f, 0.96f)
                                                      : ImVec4(0.16f, 0.11f, 0.07f, 0.96f));
    ImGui::PushStyleColor(ImGuiCol_Border, critical ? ImVec4(0.95f, 0.25f, 0.22f, 0.98f)
                                                    : ImVec4(0.95f, 0.72f, 0.22f, 0.96f));
    ImGui::PushStyleColor(ImGuiCol_Button, critical ? ImVec4(0.58f, 0.16f, 0.14f, 0.95f)
                                                    : ImVec4(0.45f, 0.30f, 0.10f, 0.95f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, critical ? ImVec4(0.78f, 0.24f, 0.18f, 1.0f)
                                                           : ImVec4(0.62f, 0.42f, 0.14f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 10.0f));

    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoNav;
    return ImGui::Begin(windowId, nullptr, flags);
}

static void EndTopSovietAlertBanner()
{
    if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
        g_overlayHovered = true;
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(4);
}

static void DrawPluginConflictBanner(ImVec2 displaySize)
{
    if (!EnsureConflictBannerCacheAndLog()) return;

    const bool critical = g_conflictBannerCache.critical;
    float maxW = 420.0f;
    if (BeginTopSovietAlertBanner("##RepublicMP_ConflictBanner", displaySize, critical, &maxW)) {
        ImGui::TextColored(critical ? ImVec4(1.0f, 0.45f, 0.40f, 1.0f)
                                    : ImVec4(0.98f, 0.82f, 0.35f, 1.0f),
                           "%s", g_conflictBannerCache.title.c_str());
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + maxW - 28.0f);
        ImGui::TextColored(ImVec4(0.92f, 0.89f, 0.84f, 1.0f), "%s", g_conflictBannerCache.body.c_str());
        ImGui::PopTextWrapPos();
        ImGui::Spacing();

        if (ImGui::SmallButton(Tr("Копировать путь", "Copy Path"))) {
            const bool ok = UiCommon_CopyTextToClipboard(g_conflictBannerCache.clipText.c_str());
            DiagLog_Printf("CONFLICT", "Banner action=copy_path count=%zu ok=%d",
                           g_conflictBannerCache.entryCount, ok ? 1 : 0);
            if (ok) {
                TwoStates_AddToast(Tr("Путь скопирован в буфер обмена", "Path copied to clipboard"), 1);
            } else {
                TwoStates_AddToast(Tr("Не удалось открыть буфер обмена", "Failed to open clipboard"), 2);
            }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton(Tr("Скрыть", "Dismiss"))) {
            g_conflictBannerDismissed = true;
            DiagLog_Printf("CONFLICT", "Banner action=dismiss count=%zu",
                           g_conflictBannerCache.entryCount);
        }
    }
    EndTopSovietAlertBanner();
}

static void DrawNonSdkDllDesyncBanner(ImVec2 displaySize, SessionState st)
{
    if (g_dllQuarantineBannerDismissed) return;
    const char* desync = LockstepNet_Desync();
    if (!desync || !desync[0]) return;

    int nonSdkDlls = 0;
    uint32_t riskFlags = 0u;
    (void)ModSync_GetActiveThirdPartyPluginCount(&nonSdkDlls, &riskFlags);
    if (nonSdkDlls <= 0) return;

    float maxW = 420.0f;
    if (BeginTopSovietAlertBanner("##RepublicMP_DllQuarantineBanner", displaySize, true, &maxW)) {
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.40f, 1.0f), "%s",
                           Tr("РАССИНХРОН ПРИ АКТИВНЫХ СТОРОННИХ DLL БЕЗ CO-OP SDK",
                              "DESYNC DETECTED WITH NON-SDK THIRD-PARTY DLL PLUGINS"));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + maxW - 28.0f);
        ImGui::TextColored(ImVec4(0.92f, 0.89f, 0.84f, 1.0f),
                           Tr("Активно %d сторонних DLL без Co-op SDK (флаги риска: 0x%X). "
                              "Вы можете отключить их только на текущую кооп-сессию в 1 клик (файлы игрока сохранятся).",
                              "%d active third-party DLL plugin(s) do not use the Co-op SDK (risk flags: 0x%X). "
                              "You can quarantine them for this session in 1 click without modifying files on disk."),
                           nonSdkDlls, riskFlags);
        ImGui::PopTextWrapPos();
        ImGui::Spacing();

        const char* btnLabel = (st == SESSION_HOST_IN_GAME)
            ? Tr("Карантин DLL без SDK и ресинк", "Quarantine Non-SDK DLLs & Resync")
            : Tr("Карантин DLL без SDK на сессию", "Quarantine Non-SDK DLLs for Session");
        if (ImGui::SmallButton(btnLabel)) {
            ExecuteUiNonSdkDllQuarantine(st);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton(Tr("Скрыть", "Dismiss"))) {
            g_dllQuarantineBannerDismissed = true;
        }
    }
    EndTopSovietAlertBanner();
}

static void ShowStartupConflictToastOnce()
{
    static bool s_conflictToastShown = false;
    if (s_conflictToastShown || !PluginConflict_HasConflicts()) return;
    s_conflictToastShown = true;
    const bool russian = (Lang_Get() != MP_LANG_EN);
    const int colorKind = PluginConflict_HasLoadedConflict() ? 3 : 2;
    const std::string toast = PluginConflict_FormatToast(russian);
    if (!toast.empty()) {
        TwoStates_AddToast(toast.c_str(), colorKind);
    }
}

static void TickNativeMenuNonUiInternal(bool* outWorldLoaded, int* outScreenId)
{
    g_overlayHovered = false;
    bool worldLoaded = SaveSync_IsWorldLoaded();
    int screenId = NativeMenu_GetActiveScreenId();

    if (!worldLoaded && screenId == 1) {
        ShowStartupConflictToastOnce();
        if (PluginConflict_HasConflicts() && !g_conflictBannerDismissed) {
            (void)EnsureConflictBannerCacheAndLog();
        }
    }

    if (g_exeBase && g_inGameCoopSubTab) {
        DiagLog_BeginSafeSeh();
        __try {
            if (!*(void**)(g_exeBase + MENU_OBJ_RVA + SYSTAB_TAB_PTR_OFF)) {
                g_inGameCoopSubTab = false;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        DiagLog_EndSafeSeh();
    }

    if (worldLoaded != g_wasWorldLoaded) {
        ResetSidebarIcons();
    }
    if (worldLoaded && !g_wasWorldLoaded) {
        g_delegatedToLaunchScreen = false;
        if (g_nativePage == NATIVE_PAGE_JOIN) {
            SetNativeMenuPage(NATIVE_PAGE_ROOT);
        }
        if (g_hostOnNextLoad) {
            g_hostOnNextLoad = false;
            SetNativeMenuPage(NATIVE_PAGE_ROOT);
            if (ModSync_IsDownloadModalActive() || ModSync_IsRestartRequiredAfterDownload()) {
                DiagLog_Printf("SESSION",
                               "World finished loading with HostOnNextLoad=1, but Workshop mod download/restart is pending -> skipping SaveSync_StartHost()");
            } else if (SaveSync_GetState() == SESSION_IDLE) {
                DiagLog_Printf("SESSION", "World finished loading with HostOnNextLoad=1 -> auto-starting Co-op Host server");
                SaveSync_StartHost();
            }
        }
    }
    g_wasWorldLoaded = worldLoaded;

    if (!worldLoaded && screenId == 1 && g_lastScreenId != 1) {
        BYTE loadTrig = 0;
        DiagLog_BeginSafeSeh();
        __try { loadTrig = *(volatile BYTE*)(g_exeBase + LOAD_TRIGGER_DAT_RVA); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        DiagLog_EndSafeSeh();
        if (loadTrig == 0 && !g_delegatedToLaunchScreen) {
            g_hostOnNextLoad = false;
            TwoStates_SetImportingSpSave(false);
            TwoStates_MountSaveBank(false);
        }
    }
    g_lastScreenId = screenId;

    g_showAutoJoinWaitBadge = TickTestbedAutomationNonUi(worldLoaded, screenId);
    if (outWorldLoaded) *outWorldLoaded = worldLoaded;
    if (outScreenId) *outScreenId = screenId;
}

void NativeMenu_TickNonUi(void)
{
    TickNativeMenuNonUiInternal(nullptr, nullptr);
}

void NativeMenu_DrawOverlay(void)
{
    bool worldLoaded = false;
    int screenId = 0;
    TickNativeMenuNonUiInternal(&worldLoaded, &screenId);

    ImVec2 displaySize = ImGui::GetIO().DisplaySize;
    if (g_showAutoJoinWaitBadge) {
        DrawAutoJoinWaitBadge(displaySize);
    }

    bool onLaunchScreen = !worldLoaded && (screenId == 2 || screenId == 0x62 || screenId == 0x63 || screenId == 3);
    if (onLaunchScreen && (g_hostOnNextLoad || g_delegatedToLaunchScreen)) {
        DrawLaunchScreenCoopBadge(screenId, displaySize);
    }

    if (!worldLoaded && screenId == 1 && PluginConflict_HasConflicts() && !g_conflictBannerDismissed) {
        DrawPluginConflictBanner(displaySize);
    }

    const SessionState sessionSt = SaveSync_GetState();
    if (sessionSt == SESSION_IDLE) {
        g_dllQuarantineBannerDismissed = false;
    } else if (worldLoaded && (sessionSt == SESSION_HOST_IN_GAME || sessionSt == SESSION_CLIENT_IN_GAME)) {
        DrawNonSdkDllDesyncBanner(displaySize, sessionSt);
    }

    if (g_showManualJoinModal) {
        DrawManualJoinModal(displaySize);
    }
}
