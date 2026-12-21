// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <atomic>
#include <string>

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

inline const char* Lang_HostOnlySpeedBadge()
{
    return Tr("Пауза/Скор.: Только Хост", "Pause/Speed: Host Only");
}

inline const wchar_t* Lang_HostOnlySpeedBadgeW()
{
    return TrW(L"Пауза/Скор.: Только Хост", L"Pause/Speed: Host Only");
}

inline const char* Lang_HostOnlySpeedTooltip()
{
    return Tr("В режиме «1 государство» паузой и скоростью симуляции управляет только Хост (Esc у клиентов не ставит сервер на паузу).",
              "In One-State mode, only the Host controls pause and simulation speed (opening Esc on clients never pauses the server).");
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
