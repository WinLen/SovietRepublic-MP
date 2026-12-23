// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <atomic>
#include <string>
#include "../session/two_states.h"

enum MpLang {
    MP_LANG_RU = 0,
    MP_LANG_EN = 1
};

inline std::atomic<int>  g_mpLang{MP_LANG_RU};
inline std::atomic<bool> g_mpLangInit{false};
inline std::atomic<bool> g_mpLangUserSet{false};
inline INIT_ONCE         g_mpLangLockOnce = INIT_ONCE_STATIC_INIT;
inline CRITICAL_SECTION  g_mpLangLock;

struct LangScopedLock {
    LangScopedLock() {
        InitOnceExecuteOnce(&g_mpLangLockOnce, [](PINIT_ONCE, PVOID param, PVOID*) -> BOOL {
            InitializeCriticalSection(static_cast<CRITICAL_SECTION*>(param));
            return TRUE;
        }, &g_mpLangLock, nullptr);
        EnterCriticalSection(&g_mpLangLock);
    }
    ~LangScopedLock() {
        LeaveCriticalSection(&g_mpLangLock);
    }
    LangScopedLock(const LangScopedLock&) = delete;
    LangScopedLock& operator=(const LangScopedLock&) = delete;
};

inline std::string Lang_GetConfigPath()
{
    char path[MAX_PATH] = {};
    HMODULE hMod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)&g_mpLang, &hMod)) {
        GetModuleFileNameA(hMod, path, MAX_PATH);
    }
    std::string dll(path);
    size_t pos = dll.find_last_of("\\/");
    if (pos == std::string::npos) return "republicmp_settings.ini";
    return dll.substr(0, pos + 1) + "republicmp_settings.ini";
}

inline void Lang_EnsureInit()
{
    if (g_mpLangInit.load(std::memory_order_acquire)) return;
    LangScopedLock lock;
    if (g_mpLangInit.load(std::memory_order_relaxed)) return;

    std::string ini = Lang_GetConfigPath();
    char buf[16] = {};
    GetPrivateProfileStringA("ui", "lang", "", buf, sizeof(buf), ini.c_str());
    if (_stricmp(buf, "en") == 0) {
        g_mpLang.store(MP_LANG_EN, std::memory_order_relaxed);
        g_mpLangUserSet.store(true, std::memory_order_relaxed);
    } else if (_stricmp(buf, "ru") == 0) {
        g_mpLang.store(MP_LANG_RU, std::memory_order_relaxed);
        g_mpLangUserSet.store(true, std::memory_order_relaxed);
    } else {
        LANGID lid = GetUserDefaultUILanguage();
        WORD prim = PRIMARYLANGID(lid);
        if (prim == LANG_RUSSIAN || prim == LANG_UKRAINIAN || prim == LANG_BELARUSIAN)
            g_mpLang.store(MP_LANG_RU, std::memory_order_relaxed);
        else
            g_mpLang.store(MP_LANG_EN, std::memory_order_relaxed);
    }
    g_mpLangInit.store(true, std::memory_order_release);
}

inline int Lang_Get()
{
    Lang_EnsureInit();
    return g_mpLang.load(std::memory_order_acquire);
}

inline void Lang_Set(int lang)
{
    LangScopedLock lock;
    const int normalized = (lang == MP_LANG_EN) ? MP_LANG_EN : MP_LANG_RU;
    g_mpLang.store(normalized, std::memory_order_relaxed);
    g_mpLangUserSet.store(true, std::memory_order_relaxed);
    g_mpLangInit.store(true, std::memory_order_release);
    std::string ini = Lang_GetConfigPath();
    WritePrivateProfileStringA("ui", "lang", (normalized == MP_LANG_EN) ? "en" : "ru", ini.c_str());
}

inline void Lang_AutoDetectFromGame(int lang)
{
    Lang_EnsureInit();
    LangScopedLock lock;
    if (!g_mpLangUserSet.load(std::memory_order_relaxed)) {
        g_mpLang.store((lang == MP_LANG_EN) ? MP_LANG_EN : MP_LANG_RU, std::memory_order_relaxed);
    }
}

inline void Lang_Toggle()
{
    Lang_Set(Lang_Get() == MP_LANG_RU ? MP_LANG_EN : MP_LANG_RU);
}

inline const char* Tr(const char* ru, const char* en)
{
    return (Lang_Get() == MP_LANG_EN) ? en : ru;
}

inline const wchar_t* TrW(const wchar_t* ru, const wchar_t* en)
{
    return (Lang_Get() == MP_LANG_EN) ? en : ru;
}

inline const char* Lang_CopyIpLabel()
{
    return Tr("Копировать IP", "Copy IP");
}

inline const wchar_t* Lang_CopyIpLabelW()
{
    return TrW(L"Копировать IP", L"Copy IP");
}

inline const char* Lang_CopiedLabel()
{
    return Tr("Скопировано!", "Copied!");
}

inline const wchar_t* Lang_CopiedLabelW()
{
    return TrW(L"IP скопирован!", L"IP Copied!");
}

inline const char* Lang_RefreshIpLabel()
{
    return Tr("Обновить IP", "Refresh IP");
}

inline const char* Lang_SteamOfflineLabel()
{
    return Tr("Steam: офлайн (режим LAN)", "Steam: Offline (LAN mode)");
}

inline const wchar_t* Lang_SteamOfflineLabelW()
{
    return TrW(L"Steam: офлайн (LAN)", L"Steam: Offline (LAN)");
}

inline const char* Lang_CopySteamCodeLabel()
{
    return Tr("Копировать код Steam", "Copy Steam Code");
}

inline const wchar_t* Lang_CopySteamCodeLabelW()
{
    return TrW(L"Скопировать код Steam", L"Copy Steam Code");
}

inline constexpr size_t kLangSpeedMenuMaxChars = 21;

inline constexpr wchar_t kSpeedMenuLabelRu0[] = L"Скорость: Только Хост";
inline constexpr wchar_t kSpeedMenuLabelRu1[] = L"Скорость: +Пауза";
inline constexpr wchar_t kSpeedMenuLabelRu2[] = L"Скорость: Пауза+1x/2x";
inline constexpr wchar_t kSpeedMenuLabelRu3[] = L"Скорость: Равноправие";

inline constexpr wchar_t kSpeedMenuLabelEn0[] = L"Speed: Host Only";
inline constexpr wchar_t kSpeedMenuLabelEn1[] = L"Speed: +Client Pause";
inline constexpr wchar_t kSpeedMenuLabelEn2[] = L"Speed: Pause + 1x/2x";
inline constexpr wchar_t kSpeedMenuLabelEn3[] = L"Speed: Full Equality";

static_assert((sizeof(kSpeedMenuLabelRu0) / sizeof(wchar_t)) - 1 <= kLangSpeedMenuMaxChars,
              "RU speed menu label 0 must be <= 21 chars");
static_assert((sizeof(kSpeedMenuLabelRu1) / sizeof(wchar_t)) - 1 <= kLangSpeedMenuMaxChars,
              "RU speed menu label 1 must be <= 21 chars");
static_assert((sizeof(kSpeedMenuLabelRu2) / sizeof(wchar_t)) - 1 <= kLangSpeedMenuMaxChars,
              "RU speed menu label 2 must be <= 21 chars");
static_assert((sizeof(kSpeedMenuLabelRu3) / sizeof(wchar_t)) - 1 <= kLangSpeedMenuMaxChars,
              "RU speed menu label 3 must be <= 21 chars");
static_assert((sizeof(kSpeedMenuLabelEn0) / sizeof(wchar_t)) - 1 <= kLangSpeedMenuMaxChars,
              "EN speed menu label 0 must be <= 21 chars");
static_assert((sizeof(kSpeedMenuLabelEn1) / sizeof(wchar_t)) - 1 <= kLangSpeedMenuMaxChars,
              "EN speed menu label 1 must be <= 21 chars");
static_assert((sizeof(kSpeedMenuLabelEn2) / sizeof(wchar_t)) - 1 <= kLangSpeedMenuMaxChars,
              "EN speed menu label 2 must be <= 21 chars");
static_assert((sizeof(kSpeedMenuLabelEn3) / sizeof(wchar_t)) - 1 <= kLangSpeedMenuMaxChars,
              "EN speed menu label 3 must be <= 21 chars");

struct LangSpeedControlEntry {
    const wchar_t* menuW[2];
    const char*    lobbyBtn[2];
    const char*    tooltip[2];
    const char*    toast[2];
};

inline constexpr LangSpeedControlEntry kLangSpeedControlTable[4] = {
    {
        { kSpeedMenuLabelRu0, kSpeedMenuLabelEn0 },
        { "Скор./Пауза: Только Хост", "Speed/Pause: Host Only" },
        { "Режим 1/4 — Только Хост: паузой и скоростью симуляции (1x/2x/>>>) управляет только Хост.\n"
          "Меню Esc у клиентов никогда не ставит сервер на паузу.\n"
          "Доступные режимы: Только Хост -> Пауза клиентам -> Пауза и 1x/2x -> Полное равноправие.",
          "Mode 1/4 — Host Only: only the Host controls pause and simulation speed (1x/2x/>>>).\n"
          "Opening Esc on clients never pauses the server.\n"
          "Modes: Host Only -> Client Pause -> Pause & 1x/2x -> Full Equality." },
        { "Права скорости/паузы: Только Хост (клиенты не меняют паузу и скорость; Esc не ставит сервер на паузу)",
          "Speed/Pause policy: Host Only (clients cannot change pause or speed; Esc never pauses server)" },
    },
    {
        { kSpeedMenuLabelRu1, kSpeedMenuLabelEn1 },
        { "Скор./Пауза: Пауза клиентам", "Speed/Pause: Client Pause" },
        { "Режим 2/4 — Пауза клиентам: клиенты могут ставить и снимать паузу (Space / [||]),\n"
          "но скорость (1x/2x и ускорение >>>) меняет только Хост.\n"
          "Меню Esc у клиентов никогда не ставит сервер на паузу.",
          "Mode 2/4 — Client Pause: clients can pause and unpause (Space / [||]),\n"
          "while simulation speed (1x/2x and >>> fast-forward) stays Host-only.\n"
          "Opening Esc on clients never pauses the server." },
        { "Права скорости/паузы: Пауза клиентам (клиентам доступна пауза; скорость 1x/2x и >>> — только Хост)",
          "Speed/Pause policy: Client Pause (clients can pause/unpause; 1x/2x & >>> speed stay Host-only)" },
    },
    {
        { kSpeedMenuLabelRu2, kSpeedMenuLabelEn2 },
        { "Скор./Пауза: Пауза и 1x/2x", "Speed/Pause: Pause & 1x/2x" },
        { "Режим 3/4 — Пауза и 1x/2x: клиенты могут управлять паузой и обычной скоростью (1x/2x),\n"
          "а гиперскорость (>>>) доступна только Хосту.\n"
          "Меню Esc у клиентов никогда не ставит сервер на паузу.",
          "Mode 3/4 — Pause & 1x/2x: clients can toggle pause and normal speeds (1x/2x),\n"
          "while hyper-speed boost (>>>) stays Host-only.\n"
          "Opening Esc on clients never pauses the server." },
        { "Права скорости/паузы: Пауза и 1x/2x (клиентам доступны пауза и 1x/2x; гиперскорость >>> — только Хост)",
          "Speed/Pause policy: Pause & 1x/2x (clients can pause and set 1x/2x; >>> boost stays Host-only)" },
    },
    {
        { kSpeedMenuLabelRu3, kSpeedMenuLabelEn3 },
        { "Скор./Пауза: Полное равноправие", "Speed/Pause: Full Equality" },
        { "Режим 4/4 — Полное равноправие: все игроки наравне с Хостом управляют паузой,\n"
          "обычной скоростью (1x/2x) и гиперскоростью (>>>).\n"
          "Меню Esc у клиентов никогда не ставит сервер на паузу.",
          "Mode 4/4 — Full Equality: all players share full control over pause,\n"
          "normal speeds (1x/2x), and hyper-speed boost (>>>).\n"
          "Opening Esc on clients never pauses the server." },
        { "Права скорости/паузы: Полное равноправие (все игроки управляют паузой, 1x/2x и гиперскоростью >>>)",
          "Speed/Pause policy: Full Equality (all players control pause, 1x/2x, and >>> hyper-speed)" },
    },
};

inline const wchar_t* Lang_SpeedControlMenuLabelWForLang(int mode, bool isEnglish)
{
    return kLangSpeedControlTable[ClampCoopSpeedControlMode(mode)].menuW[isEnglish ? 1 : 0];
}

inline const wchar_t* Lang_SpeedControlMenuLabelW(int mode)
{
    return Lang_SpeedControlMenuLabelWForLang(mode, Lang_Get() == MP_LANG_EN);
}

inline const char* Lang_SpeedControlLobbyBtn(int mode)
{
    const int langIdx = (Lang_Get() == MP_LANG_EN) ? 1 : 0;
    return kLangSpeedControlTable[ClampCoopSpeedControlMode(mode)].lobbyBtn[langIdx];
}

inline const char* Lang_SpeedControlTooltip(int mode)
{
    const int langIdx = (Lang_Get() == MP_LANG_EN) ? 1 : 0;
    return kLangSpeedControlTable[ClampCoopSpeedControlMode(mode)].tooltip[langIdx];
}

inline const char* Lang_SpeedControlToast(int mode)
{
    const int langIdx = (Lang_Get() == MP_LANG_EN) ? 1 : 0;
    return kLangSpeedControlTable[ClampCoopSpeedControlMode(mode)].toast[langIdx];
}

inline const char* Lang_HotJoinToggleLabel(bool enabled)
{
    return enabled ? Tr("Дозаход: ВКЛ", "Hot-Join: ON")
                   : Tr("Дозаход: ВЫКЛ", "Hot-Join: OFF");
}

inline const wchar_t* Lang_HotJoinToggleLabelW(bool enabled)
{
    return enabled ? TrW(L"Дозаход: ВКЛ", L"Hot-Join: ON")
                   : TrW(L"Дозаход: ВЫКЛ", L"Hot-Join: OFF");
}

inline const char* Lang_HotJoinToast(bool enabled)
{
    return enabled
        ? Tr("Дозаход в идущую партию включён (новые игроки могут подключаться без остановки игры)",
             "Mid-game hot-join enabled (new players can join while the game is running)")
        : Tr("Дозаход отключён (вход новых игроков закрыт, переподключение вылетевших доступно)",
             "Mid-game hot-join disabled (new joins closed; disconnected players can still reconnect)");
}

inline const char* Lang_MaxPlayersLockedToast()
{
    return Tr("В режиме «2 государства» число игроков фиксировано: 2 (Запад и Восток). Для 2–10 игроков выберите «1 государство».",
              "In Two-States mode, player count is locked to 2 (West & East). Switch to One-State mode for 2-10 players.");
}

inline const char* Lang_ServerFullToast()
{
    return Tr("Сервер заполнен (достигнут максимум игроков)",
              "Server is full (maximum player count reached)");
}

inline const char* Lang_HotJoinBannerTitle()
{
    return Tr("★ ДОЗАХОД ИГРОКА В ПАРТИЮ (БЕЗ ПАУЗЫ) ★",
              "★ PLAYER HOT-JOINING SESSION (NO PAUSE) ★");
}

inline bool Lang_IsDesyncReason(const char* reason)
{
    if (!reason || !reason[0]) return false;
    return (strstr(reason, "desync") != nullptr) ||
           (strstr(reason, "Desync") != nullptr) ||
           (strstr(reason, "DESYNC") != nullptr) ||
           (strstr(reason, "state mismatch") != nullptr) ||
           (strstr(reason, "Рассинхрон") != nullptr) ||
           (strstr(reason, "рассинхрон") != nullptr);
}

inline const char* Lang_DesyncEvictedSubtitle()
{
    return Tr("РАССИНХРОНИЗАЦИЯ С СЕРВЕРОМ — ВАШ СЛОТ СОХРАНЁН ДЛЯ ПЕРЕПОДКЛЮЧЕНИЯ",
              "SIMULATION DESYNC DETECTED — YOUR PLAYER SLOT IS RESERVED FOR RECONNECT");
}

inline const char* Lang_DesyncEvictedBody()
{
    return Tr("Обнаружено расхождение состояния симуляции между вашим ПК и сервером. Остальные игроки продолжают игру без прерывания, а ваш слот и позиция камеры сохранены на сервере.\n"
              "Нажмите «Переподключиться к хосту», чтобы загрузить актуальный мир хоста и вернуться в партию.",
              "A simulation state mismatch was detected between your PC and the host. Other players continue uninterrupted, and your slot and camera position remain reserved on the server.\n"
              "Click 'Reconnect to Host' to download the host's current world state and rejoin.");
}
