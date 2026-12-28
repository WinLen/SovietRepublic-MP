// SPDX-License-Identifier: GPL-3.0-only
// See sync_block.h.
#include "sync_block.h"
#include "native_menu.h"
#include "lang.h"
#include "ui_common.h"
#include "../core/version.h"
#include "../session/game_speed.h"
#include "../session/save_sync.h"
#include "../session/two_states.h"
#include "../session/mod_sync.h"
#include "../lockstep/lockstep_net.h"
#include "../transport/lan_discovery.h"
#include "../transport/steam_p2p.h"
#include "imgui.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <cstdio>
#include <cmath>

static std::mutex g_mutex;
static std::atomic<bool> g_active{false};
static std::atomic<bool> g_mapInspectMode{false};
static char g_text[160] = "Syncing...";
static int g_step = 0;
static int g_totalSteps = 0;
static int g_percent = -1;
static int64_t g_queuedBytes = 0;
static int64_t g_totalBytes = 0;
static float g_speedMbSec = 0.0f;
static ULONGLONG g_stepStartTick = 0;

void SyncBlock_SetActive(bool active, const char* reason)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_active.store(active, std::memory_order_release);
    if (active) {
        g_mapInspectMode.store(false, std::memory_order_release);
        if (g_stepStartTick == 0) {
            g_stepStartTick = GetTickCount64();
        }
        if (reason && reason[0]) {
            _snprintf_s(g_text, sizeof(g_text), _TRUNCATE, "%s", reason);
        }
    } else {
        g_step = g_totalSteps = 0;
        g_percent = -1;
        g_queuedBytes = 0;
        g_totalBytes = 0;
        g_speedMbSec = 0.0f;
        g_stepStartTick = 0;
    }
}

void SyncBlock_SetStep(int step, int totalSteps, const char* text, int percent)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (step != g_step || g_stepStartTick == 0) {
        g_stepStartTick = GetTickCount64();
    }
    g_step = step;
    g_totalSteps = totalSteps;
    g_percent = percent;
    if (text && text[0]) {
        _snprintf_s(g_text, sizeof(g_text), _TRUNCATE, "%s", text);
    }
}

void SyncBlock_SetPercent(int percent)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_percent = percent;
    if (percent >= 100) {
        g_queuedBytes = 0;
    }
}

void SyncBlock_SetPercentEx(int percent, int64_t queuedBytes, int64_t totalBytes, float speedMbSec)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_percent = percent;
    g_queuedBytes = queuedBytes;
    g_totalBytes = totalBytes;
    g_speedMbSec = speedMbSec;
}

void SyncBlock_SetPercentEx(int percent, int queuedBytes, int totalBytes, float speedMbSec)
{
    SyncBlock_SetPercentEx(percent, (int64_t)queuedBytes, (int64_t)totalBytes, speedMbSec);
}

void SyncBlock_GetTransferStats(int* outPercent, int64_t* outQueuedBytes, int64_t* outTotalBytes, float* outSpeedMbSec)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (outPercent) *outPercent = g_percent;
    if (outQueuedBytes) *outQueuedBytes = g_queuedBytes;
    if (outTotalBytes) *outTotalBytes = g_totalBytes;
    if (outSpeedMbSec) *outSpeedMbSec = g_speedMbSec;
}

void SyncBlock_GetTransferStats(int* outPercent, int* outQueuedBytes, int* outTotalBytes, float* outSpeedMbSec)
{
    int64_t q = 0, t = 0;
    SyncBlock_GetTransferStats(outPercent, &q, &t, outSpeedMbSec);
    if (outQueuedBytes) *outQueuedBytes = (int)q;
    if (outTotalBytes) *outTotalBytes = (int)t;
}

unsigned long long SyncBlock_GetCurrentStepElapsedMs()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_active.load(std::memory_order_acquire) || g_stepStartTick == 0) {
        return 0ULL;
    }
    const ULONGLONG now = GetTickCount64();
    return (now >= g_stepStartTick) ? static_cast<unsigned long long>(now - g_stepStartTick) : 0ULL;
}

static bool TextAlreadyHasElapsedSeconds(const char* s)
{
    if (!s || !s[0]) return false;
    const char* lp = strrchr(s, '(');
    if (!lp) return false;
    const char* rp = strchr(lp + 1, ')');
    if (!rp || rp <= lp + 1) return false;
    bool hasDigit = false;
    for (const char* p = lp + 1; p < rp; ++p) {
        if (*p >= '0' && *p <= '9') {
            hasDigit = true;
            break;
        }
    }
    if (!hasDigit) return false;
    return (strstr(lp, " с)") != nullptr) || (strstr(lp, "s)") != nullptr);
}

void SyncBlock_FormatStepLine(int step, int totalSteps, const char* text,
                              unsigned long long stepElapsedSec, bool russian,
                              char* outBuf, size_t outCap)
{
    if (!outBuf || outCap == 0) return;
    outBuf[0] = '\0';
    const char* rawText = (text && text[0]) ? text : "Syncing...";
    const char* dispText = (strcmp(rawText, "Syncing...") == 0)
        ? (russian ? "Синхронизация..." : "Syncing...")
        : rawText;
    if (totalSteps > 0) {
        if (step >= totalSteps && !TextAlreadyHasElapsedSeconds(dispText)) {
            _snprintf_s(outBuf, outCap, _TRUNCATE,
                        russian ? "Этап %d/%d: %s (%llu с)" : "Stage %d/%d: %s (%llus)",
                        step, totalSteps, dispText, stepElapsedSec);
        } else {
            _snprintf_s(outBuf, outCap, _TRUNCATE,
                        russian ? "Этап %d/%d: %s" : "Stage %d/%d: %s",
                        step, totalSteps, dispText);
        }
    } else {
        _snprintf_s(outBuf, outCap, _TRUNCATE, "%s", dispText);
    }
}

bool SyncBlock_IsActive()
{
    return g_active.load(std::memory_order_acquire);
}

bool SyncBlock_IsMapInspectMode()
{
    return g_mapInspectMode.load(std::memory_order_acquire);
}

void SyncBlock_SetMapInspectMode(bool inspect)
{
    if (g_active.load(std::memory_order_acquire) || SaveSync_GetState() != SESSION_HOST_LISTENING) {
        g_mapInspectMode.store(false, std::memory_order_release);
        return;
    }
    g_mapInspectMode.store(inspect, std::memory_order_release);
}

bool SyncBlock_UpdateMapInspectState(int sessionState, bool syncActive)
{
    if (syncActive || sessionState != (int)SESSION_HOST_LISTENING) {
        g_mapInspectMode.store(false, std::memory_order_release);
    }
    return g_mapInspectMode.load(std::memory_order_acquire);
}

bool SyncBlock_BlocksWorldInput()
{
    if (ModSync_IsDownloadActive()) return true;
    if (g_active.load(std::memory_order_acquire)) return true;
    if (SaveSync_IsWaitingLobbyActive() && !g_mapInspectMode.load(std::memory_order_acquire)) return true;
    if (SaveSync_ShouldShowClientHostLostModal(
            static_cast<int>(SaveSync_GetState()), SaveSync_IsWorldLoaded(), SaveSync_IsClientHostLost())) {
        return true;
    }
    return false;
}

static void PushSovietButtonStyle(bool primaryRed = false)
{
    if (primaryRed) {
        ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.54f, 0.14f, 0.12f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.68f, 0.19f, 0.16f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.44f, 0.10f, 0.09f, 1.0f));
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.24f, 0.19f, 0.14f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.36f, 0.28f, 0.18f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.18f, 0.14f, 0.10f, 1.0f));
    }
}

static void PopSovietButtonStyle()
{
    ImGui::PopStyleColor(3);
}

static void DrawCopyIpButtonWithFeedback(const char* idSuffix, const char* copyText, const char* baseLabel)
{
    static ULONGLONG s_copiedUntilMs = 0;
    static char s_copiedId[32] = {};
    const ULONGLONG now = GetTickCount64();
    const bool showingCopied = (now < s_copiedUntilMs) && (strcmp(s_copiedId, idSuffix) == 0);
    char btnText[96] = {};
    _snprintf_s(btnText, sizeof(btnText), _TRUNCATE, "%s###copy_ip_%s",
                showingCopied ? Lang_CopiedLabel() : baseLabel, idSuffix);
    PushSovietButtonStyle(false);
    if (ImGui::SmallButton(btnText)) {
        if (UiCommon_CopyTextToClipboard(copyText)) {
            s_copiedUntilMs = now + 2000ULL;
            strncpy_s(s_copiedId, idSuffix, _TRUNCATE);
            char toastBuf[160] = {};
            _snprintf_s(toastBuf, sizeof(toastBuf), _TRUNCATE,
                        Tr("LAN IP скопирован: %s", "LAN IP copied: %s"), copyText);
            TwoStates_AddToast(toastBuf, 1);
        } else {
            TwoStates_AddToast(Tr("Не удалось открыть буфер обмена",
                                  "Clipboard is busy, copy manually"), 2);
        }
    }
    PopSovietButtonStyle();
}

static bool IsTwoStatesLobbyActive()
{
    return TwoStates_IsActive() || (TwoStates_GetMode() == COOP_MODE_TWO_STATES);
}

static void SyncHostLobbyPresenceAfterSettingEdit()
{
    if (SaveSync_GetState() != SESSION_HOST_LISTENING) return;
    int curP = 1, maxP = 2;
    SaveSync_GetPlayerCounts(&curP, &maxP);
    const uint8_t mode = static_cast<uint8_t>(TwoStates_GetMode());
    const uint8_t uCur = static_cast<uint8_t>(std::clamp(curP, 1, LOCKSTEP_MAX_PLAYERS));
    const uint8_t uMax = static_cast<uint8_t>(std::clamp(maxP, 2, LOCKSTEP_MAX_PLAYERS));
    const bool open = (uCur < uMax) && !SaveSync_IsResyncing();
    SteamP2P_SetHostingPresence(open, uCur, uMax, mode);
    if (open) {
        LanDiscovery_SetHosting(true, SAVE_SYNC_PORT, mode, nullptr, nullptr, uCur, uMax);
    } else {
        LanDiscovery_SetHosting(false, SAVE_SYNC_PORT, mode, nullptr, nullptr, uCur, uMax);
    }
}

static void DrawMapInspectBanner(const ImGuiIO& io, bool isReconnect)
{
    float bannerW = 810.0f;
    if (bannerW > io.DisplaySize.x - 40.0f) bannerW = io.DisplaySize.x - 40.0f;

    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, 44.0f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(bannerW, 0.0f), ImGuiCond_Always);

    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.11f, 0.08f, 0.07f, 0.95f));
    ImGui::PushStyleColor(ImGuiCol_Border,   ImVec4(0.84f, 0.67f, 0.24f, 0.95f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 10.0f));

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize;

    if (ImGui::Begin("##republicmp_inspect_banner", nullptr, flags)) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.80f, 0.32f, 1.0f));
        ImGui::TextUnformatted(Tr("★ РЕЖИМ ОСМОТРА КАРТЫ — ИГРА НА ПАУЗЕ (СТРОИТЕЛЬСТВО И ТЕРРАФОРМИНГ ЗАБЛОКИРОВАНЫ) ★",
                                  "★ MAP INSPECTION MODE — GAME PAUSED (BUILDING & TERRAFORMING LOCKED) ★"));
        ImGui::PopStyleColor();

        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.86f, 0.84f, 0.78f, 1.0f));
        const bool russian = (Lang_Get() == MP_LANG_RU);
        const bool twoStates = IsTwoStatesLobbyActive();
        int curP = 1, maxP = 2;
        SaveSync_GetPlayerCounts(&curP, &maxP);
        const UiHostAddressView view = UiCommon_BuildHostAddressView(
            UiCommon_GetCachedLocalAdapters(false), SAVE_SYNC_PORT, SAVE_SYNC_PORT, russian);
        if (isReconnect) {
            const char* lastPeer = SaveSync_GetLastPartnerPeer();
            ImGui::TextWrapped(Tr("Партнёр отключился (%s). Ожидание переподключения...",
                                  "Partner disconnected (%s). Waiting for reconnect..."),
                               (lastPeer && lastPeer[0]) ? lastPeer : "peer");
        } else {
            const bool steamOnline = SteamP2P_IsAvailable() && SteamP2P_GetLocalSteamId() != 0;
            const char* transportTxt = steamOnline ? "Steam P2P" : Lang_SteamOfflineLabel();
            if (!twoStates && maxP > 2) {
                ImGui::TextWrapped(Tr("Ожидание игроков (%d/%d в лобби) — %s",
                                      "Waiting for players (%d/%d in lobby) — %s"),
                                   curP, maxP, transportTxt);
            } else {
                ImGui::TextWrapped(Tr("Ожидание второго игрока — %s",
                                      "Waiting for second player — %s"),
                                   transportTxt);
            }
        }
        ImGui::Text("LAN IP: %s [%s]", view.primaryEndpoint.c_str(), view.primaryTag.c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine();
        DrawCopyIpButtonWithFeedback("inspect", view.primaryCopyText.c_str(), Lang_CopyIpLabel());

        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.75f, 0.73f, 0.67f, 1.0f));
        ImGui::TextUnformatted(Tr("Камера: WASD / СКМ, Метка: Alt+ЛКМ.",
                                  "Camera: WASD / MMB, Ping: Alt+LMB."));
        ImGui::PopStyleColor();

        ImGui::Spacing();
        if (!twoStates && SaveSync_CanHostStartLobbyGame()) {
            char startLbl[96] = {};
            _snprintf_s(startLbl, sizeof(startLbl), _TRUNCATE,
                        Tr("★ НАЧАТЬ (%d/%d) ★###inspect_start", "★ START (%d/%d) ★###inspect_start"),
                        curP, maxP);
            PushSovietButtonStyle(true);
            if (ImGui::Button(startLbl, ImVec2(175.0f, 28.0f))) {
                SaveSync_RequestStartLobbyGame();
            }
            PopSovietButtonStyle();
            ImGui::SameLine();
        }
        PushSovietButtonStyle(false);
        if (ImGui::Button(Tr("Развернуть лобби [Tab]", "Expand Lobby [Tab]"), ImVec2(185.0f, 28.0f))) {
            SyncBlock_SetMapInspectMode(false);
        }
        if (twoStates) {
            ImGui::SameLine();
            bool b3d = TwoStates_GetShow3DBorder();
            char b3dLabel[64];
            _snprintf_s(b3dLabel, sizeof(b3dLabel), _TRUNCATE,
                        Tr("3D-Граница [F7]: %s", "3D Border [F7]: %s"),
                        b3d ? Tr("ВКЛ", "ON") : Tr("ВЫКЛ", "OFF"));
            if (ImGui::Button(b3dLabel, ImVec2(170.0f, 28.0f))) {
                TwoStates_SetShow3DBorder(!b3d);
            }
        }
        if (isReconnect) {
            ImGui::SameLine();
            if (ImGui::Button(Tr("Сохранить кооп-игру", "Save Co-op Game"), ImVec2(170.0f, 28.0f))) {
                if (TwoStates_TriggerQuickCoopSave()) {
                    TwoStates_AddToast(Tr("Кооп-сохранение записано в банк коопа",
                                          "Co-op save written to Co-op bank"), 1);
                }
            }
        }
        PopSovietButtonStyle();

        ImGui::SameLine();
        PushSovietButtonStyle(true);
        if (ImGui::Button(Tr("Остановить сервер", "Stop Server"), ImVec2(160.0f, 28.0f))) {
            SaveSync_RequestDisconnect();
        }
        PopSovietButtonStyle();
    }
    ImGui::End();

    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

static void DrawHostAdaptersSection(const UiHostAddressView& view, float winW, bool russian)
{
    if (view.displayAdapters.empty()) return;
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.84f, 0.78f, 0.58f, 1.0f));
    ImGui::TextUnformatted(Tr("Доступные локальные адреса:", "Available local addresses:"));
    ImGui::PopStyleColor();

    const bool useScroll = view.displayAdapters.size() > 4;
    if (useScroll) {
        ImGui::BeginChild("##lobby_adapters_scroll", ImVec2(winW - 60.0f, 92.0f), ImGuiChildFlags_Borders);
    }
    for (size_t i = 0; i < view.displayAdapters.size(); ++i) {
        const LanAdapterInfo& ad = view.displayAdapters[i];
        const std::string line = UiCommon_FormatAdapterLine(ad, SAVE_SYNC_PORT, true, russian);
        const std::string copyTxt = UiCommon_FormatCopyableHostIp(ad.ip, SAVE_SYNC_PORT, SAVE_SYNC_PORT);
        if (line.empty() || copyTxt.empty()) continue;

        ImGui::TextUnformatted(line.c_str());
        ImGui::SameLine();
        char idBuf[16] = {};
        _snprintf_s(idBuf, sizeof(idBuf), _TRUNCATE, "ad_%zu", i);
        DrawCopyIpButtonWithFeedback(idBuf, copyTxt.c_str(), Tr("Копировать", "Copy"));
    }
    if (useScroll) {
        ImGui::EndChild();
    }
}

static void DrawHostSteamLine(bool russian)
{
    const unsigned long long localSid = static_cast<unsigned long long>(SteamP2P_GetLocalSteamId());
    if (SteamP2P_IsAvailable() && localSid != 0) {
        char sidStr[32] = {};
        _snprintf_s(sidStr, sizeof(sidStr), _TRUNCATE, "%llu", localSid);
        ImGui::Text("SteamID: %s | TCP :%d", sidStr, SAVE_SYNC_PORT);
        ImGui::SameLine();
        PushSovietButtonStyle(false);
        if (ImGui::SmallButton(Tr("Копировать ID###copy_sid", "Copy ID###copy_sid"))) {
            if (UiCommon_CopyTextToClipboard(sidStr)) {
                TwoStates_AddToast(Tr("SteamID скопирован в буфер обмена", "SteamID copied to clipboard"), 1);
            } else {
                TwoStates_AddToast(Tr("Не удалось открыть буфер обмена", "Clipboard is busy, copy manually"), 2);
            }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton(Tr("Код Steam###copy_scode", "Steam Code###copy_scode"))) {
            char code[64] = {};
            _snprintf_s(code, sizeof(code), _TRUNCATE, "steam:%s", sidStr);
            if (UiCommon_CopyTextToClipboard(code)) {
                TwoStates_AddToast(Tr("Ваш код steam:<ID> скопирован в буфер обмена!",
                                      "Your steam:<ID> code copied to clipboard!"), 1);
            } else {
                TwoStates_AddToast(Tr("Не удалось открыть буфер обмена", "Clipboard is busy, copy manually"), 2);
            }
        }
        PopSovietButtonStyle();
    } else {
        (void)russian;
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.84f, 0.78f, 0.58f, 1.0f));
        ImGui::Text("%s | TCP :%d", Lang_SteamOfflineLabel(), SAVE_SYNC_PORT);
        ImGui::PopStyleColor();
    }
}

static int LookupPeerRttMs(const LockstepRosterEntry* lsEntries, int lsCount, int playerSlot, bool isHostRow)
{
    if (isHostRow && SaveSync_IsHostRole()) return 0;
    for (int i = 0; i < lsCount; ++i) {
        if (lsEntries[i].active && static_cast<int>(lsEntries[i].playerSlot) == playerSlot) {
            return static_cast<int>(lsEntries[i].rttMs);
        }
    }
    if (!SaveSync_IsHostRole() && isHostRow) {
        unsigned long long rtt = 0;
        if (LockstepNet_RoundTrip(&rtt)) return static_cast<int>(rtt);
    }
    return -1;
}

static const char* ResolveLobbyRowStateText(const SaveSyncLobbyPeerRow& row)
{
    if (row.statusText[0] != '\0') return row.statusText;
    if (row.isHost) return Tr("Хост (Пауза)", "Host (Paused)");
    switch (row.phase) {
    case PEER_JOIN_PRECHECKING: return Tr("Проверка модов...", "Checking mods...");
    case PEER_JOIN_LOBBY_READY: return Tr("Готов к старту", "Ready");
    case PEER_JOIN_PACKING:     return Tr("Подготовка сейва...", "Packing save...");
    case PEER_JOIN_STREAMING:   return Tr("Приём мира...", "Receiving world...");
    case PEER_JOIN_LOADING:     return Tr("Загрузка карты...", "Loading world...");
    case PEER_JOIN_UPGRADED:    return Tr("В игре", "In game");
    default:                    return Tr("Подключение...", "Connecting...");
    }
}

static bool IsLobbyHostGovernanceRole(SessionState st)
{
    return SaveSync_IsHostRole() || st == SESSION_HOST_LISTENING || NativeMenu_IsHostOnNextLoad();
}

static void DrawLobbyClientSpeedControlBadge()
{
    const int hostMode = LockstepNet_GetSpeedControlMode();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.80f, 0.38f, 1.0f));
    ImGui::TextUnformatted(Lang_SpeedControlLobbyBtn(hostMode));
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", Lang_SpeedControlTooltip(hostMode));
    }
}

static void DrawLobbySpeedGovernanceControl(SessionState st, float hostBtnWidth)
{
    if (!IsLobbyHostGovernanceRole(st)) {
        DrawLobbyClientSpeedControlBadge();
        return;
    }
    const int curMode = TwoStates_GetSpeedControlMode();
    char btnLbl[128] = {};
    _snprintf_s(btnLbl, sizeof(btnLbl), _TRUNCATE, "%s###lobby_speed_ctrl",
                Lang_SpeedControlLobbyBtn(curMode));
    if (ImGui::Button(btnLbl, ImVec2(hostBtnWidth, 26.0f))) {
        const int next = TwoStates_CycleSpeedControlMode();
        SyncHostLobbyPresenceAfterSettingEdit();
        TwoStates_AddToast(Lang_SpeedControlToast(next), 0);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", Lang_SpeedControlTooltip(TwoStates_GetSpeedControlMode()));
    }
}

static void DrawLobbyMode0HostEndpointBar(SessionState st, bool enteredListening, float winW)
{
    const bool localIsHost = SaveSync_IsHostRole() || st == SESSION_HOST_LISTENING || st == SESSION_HOST_JOINING;
    const bool russian = (Lang_Get() == MP_LANG_RU);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.15f, 0.11f, 0.09f, 0.95f));
    if (ImGui::BeginChild("##lobby_mode0_netbar", ImVec2(winW - 40.0f, 0.0f),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY)) {
        if (localIsHost) {
            std::vector<LanAdapterInfo> adapters = UiCommon_GetCachedLocalAdapters(enteredListening);
            const UiHostAddressView view = UiCommon_BuildHostAddressView(
                adapters, SAVE_SYNC_PORT, SAVE_SYNC_PORT, russian);

            ImGui::Text(Tr("LAN: %s [%s]", "LAN: %s [%s]"),
                        view.primaryEndpoint.c_str(), view.primaryTag.c_str());
            ImGui::SameLine();
            DrawCopyIpButtonWithFeedback("m0_primary", view.primaryCopyText.c_str(), Lang_CopyIpLabel());
            ImGui::SameLine();
            PushSovietButtonStyle(false);
            char refreshBtn[64] = {};
            _snprintf_s(refreshBtn, sizeof(refreshBtn), _TRUNCATE, "%s###m0_refresh_ips", Lang_RefreshIpLabel());
            if (ImGui::SmallButton(refreshBtn)) {
                adapters = UiCommon_GetCachedLocalAdapters(true);
            }
            PopSovietButtonStyle();

            DrawHostSteamLine(russian);
            if (st == SESSION_HOST_LISTENING && view.displayAdapters.size() > 1) {
                const UiHostAddressView latestView = UiCommon_BuildHostAddressView(
                    adapters, SAVE_SYNC_PORT, SAVE_SYNC_PORT, russian);
                DrawHostAdaptersSection(latestView, winW, russian);
            }
        } else {
            const char* targetIp = SaveSync_GetTargetIp();
            const char* peer = SaveSync_GetPeerIp();
            const char* hostAddr = (peer && peer[0]) ? peer : ((targetIp && targetIp[0]) ? targetIp : "Host");
            const int mySlot = SaveSync_GetLocalPlayerSlot();
            ImGui::Text(Tr("Сервер Хоста: %s (TCP :%d)   |   Ваш слот: #%d",
                           "Host Server: %s (TCP :%d)   |   Your Slot: #%d"),
                        hostAddr, SAVE_SYNC_PORT, mySlot > 0 ? mySlot : 2);
            DrawLobbyClientSpeedControlBadge();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

static void DrawPlayerColorSwatch(int colorIdx)
{
    uint8_t r = 250, g = 200, b = 60;
    TwoStates_GetPlayerColorRgba(colorIdx, &r, &g, &b);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float sz = ImGui::GetTextLineHeight();
    dl->AddRectFilled(ImVec2(p.x, p.y + 1.0f), ImVec2(p.x + sz - 2.0f, p.y + sz - 1.0f),
                      IM_COL32(r, g, b, 255), 2.5f);
    dl->AddRect(ImVec2(p.x, p.y + 1.0f), ImVec2(p.x + sz - 2.0f, p.y + sz - 1.0f),
                IM_COL32(255, 255, 255, 160), 2.5f, 0, 1.0f);
    ImGui::Dummy(ImVec2(sz + 2.0f, sz));
    ImGui::SameLine(0.0f, 4.0f);
}

static void DrawLobbyMode0RosterRow(const SaveSyncLobbyPeerRow& row, int localSlot, int rttMs, bool allowHostKick)
{
    ImGui::TableNextRow();

    ImGui::TableSetColumnIndex(0);
    DrawPlayerColorSwatch(static_cast<int>(row.colorIdx));
    ImGui::Text("#%d", row.playerSlot);

    ImGui::TableSetColumnIndex(1);
    const char* dispName = row.playerName[0] ? row.playerName : (row.isHost ? "Host" : "Player");
    if (row.playerSlot == localSlot) {
        ImGui::Text("%s %s", dispName, Tr("(Вы)", "(You)"));
    } else if (row.isReconnect) {
        ImGui::Text("%s [Rejoin]", dispName);
    } else {
        ImGui::TextUnformatted(dispName);
    }

    ImGui::TableSetColumnIndex(2);
    const ImVec4 stateCol = row.ready
        ? ImVec4(0.45f, 0.92f, 0.48f, 1.0f)
        : ImVec4(0.96f, 0.80f, 0.32f, 1.0f);
    ImGui::TextColored(stateCol, "%s", ResolveLobbyRowStateText(row));

    ImGui::TableSetColumnIndex(3);
    if (row.transferPercent >= 0) {
        if (row.speedMbSec > 0.05f) {
            ImGui::Text("%d%% (%.1fM)", row.transferPercent, row.speedMbSec);
        } else {
            ImGui::Text("%d%%", row.transferPercent);
        }
    } else if (row.isHost || row.phase == PEER_JOIN_UPGRADED) {
        ImGui::TextUnformatted("100%");
    } else {
        ImGui::TextDisabled("—");
    }

    ImGui::TableSetColumnIndex(4);
    if (rttMs >= 0) {
        ImGui::Text(Tr("%d мс", "%d ms"), rttMs);
    } else {
        ImGui::TextDisabled("—");
    }

    ImGui::TableSetColumnIndex(5);
    if (allowHostKick && !row.isHost && row.playerSlot >= 2) {
        char kickLbl[32] = {};
        _snprintf_s(kickLbl, sizeof(kickLbl), _TRUNCATE, "%s###kick_slot_%d",
                    Tr("Кик", "Kick"), row.playerSlot);
        PushSovietButtonStyle(true);
        if (ImGui::SmallButton(kickLbl)) {
            SaveSync_HostKickPeer(row.playerSlot);
        }
        PopSovietButtonStyle();
    } else if (row.isHost) {
        ImGui::TextDisabled(Tr("Хост", "Host"));
    }
}

static void DrawLobbyMode0RosterBox(SessionState st, float winW)
{
    static SessionState s_prevM0State = SESSION_IDLE;
    const bool enteredListening = (st == SESSION_HOST_LISTENING && s_prevM0State != SESSION_HOST_LISTENING);
    s_prevM0State = st;

    DrawLobbyMode0HostEndpointBar(st, enteredListening, winW);

    SaveSyncLobbyPeerRow rows[LOCKSTEP_MAX_PLAYERS] = {};
    int rowCount = SaveSync_GetLobbyRoster(rows, LOCKSTEP_MAX_PLAYERS);
    if (rowCount <= 0) {
        rows[0].playerSlot = 1;
        rows[0].colorIdx = 0;
        rows[0].isHost = true;
        rows[0].ready = true;
        strncpy_s(rows[0].playerName, sizeof(rows[0].playerName), Tr("Хост сервера", "Server Host"), _TRUNCATE);
        strncpy_s(rows[0].statusText, sizeof(rows[0].statusText), Tr("Хост", "Host"), _TRUNCATE);
        rowCount = 1;
    }

    LockstepRosterEntry lsRoster[LOCKSTEP_MAX_PLAYERS] = {};
    const int lsCount = LockstepNet_GetRoster(lsRoster, LOCKSTEP_MAX_PLAYERS);
    const int localSlot = SaveSync_GetLocalPlayerSlot();
    const bool allowHostKick = SaveSync_IsHostRole() && (st == SESSION_HOST_LISTENING || st == SESSION_HOST_IN_GAME);
    const int effMax = TwoStates_GetEffectiveMaxPlayers();

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.13f, 0.09f, 0.08f, 0.96f));
    if (ImGui::BeginChild("##lobby_roster_scroll", ImVec2(winW - 40.0f, 210.0f), ImGuiChildFlags_Borders)) {
        const ImGuiTableFlags tFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                       ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_SizingStretchProp;
        if (ImGui::BeginTable("##lobby_roster_tbl", 6, tFlags)) {
            ImGui::TableSetupColumn(Tr("#Слот", "#Slot"), ImGuiTableColumnFlags_WidthFixed, 68.0f);
            ImGui::TableSetupColumn(Tr("Игрок", "Name"), ImGuiTableColumnFlags_WidthStretch, 1.35f);
            ImGui::TableSetupColumn(Tr("Статус", "State"), ImGuiTableColumnFlags_WidthStretch, 1.45f);
            ImGui::TableSetupColumn(Tr("Дельта %", "Delta %"), ImGuiTableColumnFlags_WidthFixed, 92.0f);
            ImGui::TableSetupColumn(Tr("Пинг", "RTT (ms)"), ImGuiTableColumnFlags_WidthFixed, 76.0f);
            ImGui::TableSetupColumn(Tr("Действ.", "Action"), ImGuiTableColumnFlags_WidthFixed, 68.0f);
            ImGui::TableHeadersRow();

            bool slotOccupied[LOCKSTEP_MAX_PLAYERS + 1] = {};
            for (int i = 0; i < rowCount; ++i) {
                const int sl = rows[i].playerSlot;
                if (sl >= 1 && sl <= LOCKSTEP_MAX_PLAYERS) slotOccupied[sl] = true;
                const int rtt = LookupPeerRttMs(lsRoster, lsCount, sl, rows[i].isHost);
                DrawLobbyMode0RosterRow(rows[i], localSlot, rtt, allowHostKick);
            }

            if (st == SESSION_HOST_LISTENING) {
                for (int sl = 2; sl <= effMax; ++sl) {
                    if (slotOccupied[sl]) continue;
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextDisabled("#%d", sl);
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextDisabled(Tr("Свободный слот", "Open Slot"));
                    ImGui::TableSetColumnIndex(2);
                    ImGui::TextDisabled(Tr("Ожидание входа...", "Waiting to join..."));
                    ImGui::TableSetColumnIndex(3);
                    ImGui::TextDisabled("—");
                    ImGui::TableSetColumnIndex(4);
                    ImGui::TextDisabled("—");
                    ImGui::TableSetColumnIndex(5);
                    ImGui::TextDisabled("—");
                }
            }
            ImGui::EndTable();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

static void DrawLobbyPlayersBox(SessionState st, bool isReconnect, float winW)
{
    static SessionState s_prevLobbyState = SESSION_IDLE;
    const bool enteredListening = (st == SESSION_HOST_LISTENING && s_prevLobbyState != SESSION_HOST_LISTENING);
    s_prevLobbyState = st;

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.15f, 0.11f, 0.09f, 0.95f));
    ImGui::BeginChild("##lobby_players_box", ImVec2(winW - 40.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    {
        const bool twoStates = (TwoStates_GetMode() == COOP_MODE_TWO_STATES);
        const bool isDiag = (TwoStates_GetBorderOrientation() == COOP_BORDER_DIAGONAL);
        const bool localIsHost = SaveSync_IsHostRole() || st == SESSION_HOST_LISTENING || st == SESSION_HOST_JOINING;
        const bool russian = (Lang_Get() == MP_LANG_RU);

        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.92f, 0.48f, 1.0f));
        ImGui::TextUnformatted(twoStates
            ? (isDiag ? Tr("● Игрок 1 (Хост — СЗ ССР):", "● Player 1 (Host — NW SSR):")
                      : Tr("● Игрок 1 (Хост — Западная ССР):", "● Player 1 (Host — West SSR):"))
            : Tr("● Игрок 1 (Хост сервера):", "● Player 1 (Server Host):"));
        ImGui::PopStyleColor();
        ImGui::SameLine(275.0f);

        if (localIsHost) {
            std::vector<LanAdapterInfo> adapters = UiCommon_GetCachedLocalAdapters(enteredListening);
            const UiHostAddressView view = UiCommon_BuildHostAddressView(
                adapters, SAVE_SYNC_PORT, SAVE_SYNC_PORT, russian);

            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextWrapped(Tr("В игре (Пауза) | LAN: %s [%s]", "In game (Paused) | LAN: %s [%s]"),
                               view.primaryEndpoint.c_str(), view.primaryTag.c_str());
            ImGui::PopTextWrapPos();
            ImGui::SetCursorPosX(275.0f);
            DrawCopyIpButtonWithFeedback("primary", view.primaryCopyText.c_str(), Lang_CopyIpLabel());
            ImGui::SameLine();
            PushSovietButtonStyle(false);
            char refreshBtn[64] = {};
            _snprintf_s(refreshBtn, sizeof(refreshBtn), _TRUNCATE, "%s###refresh_ips", Lang_RefreshIpLabel());
            if (ImGui::SmallButton(refreshBtn)) {
                adapters = UiCommon_GetCachedLocalAdapters(true);
            }
            PopSovietButtonStyle();

            DrawHostSteamLine(russian);

            if (st == SESSION_HOST_LISTENING) {
                const UiHostAddressView latestView = UiCommon_BuildHostAddressView(
                    adapters, SAVE_SYNC_PORT, SAVE_SYNC_PORT, russian);
                DrawHostAdaptersSection(latestView, winW, russian);
            }
        } else {
            const char* targetIp = SaveSync_GetTargetIp();
            const char* peer = SaveSync_GetPeerIp();
            const char* hostAddr = (peer && peer[0]) ? peer : ((targetIp && targetIp[0]) ? targetIp : "Host");
            ImGui::Text(Tr("Подключение к Хосту (%s | TCP :%d)",
                           "Connecting to Host (%s | TCP :%d)"),
                        hostAddr, SAVE_SYNC_PORT);
            ImGui::SetCursorPosX(275.0f);
            DrawLobbyClientSpeedControlBadge();
        }

        ImGui::Separator();

        float pulse = 0.65f + 0.35f * sinf((float)GetTickCount64() * 0.005f);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.96f, 0.78f, 0.28f, pulse));
        ImGui::TextUnformatted(twoStates
            ? (isDiag ? Tr("◌ Игрок 2 (Партнёр — ЮВ ССР):", "◌ Player 2 (Partner — SE SSR):")
                      : Tr("◌ Игрок 2 (Партнёр — Восточная ССР):", "◌ Player 2 (Partner — East SSR):"))
            : Tr("◌ Игрок 2 (Партнёр по коопу):", "◌ Player 2 (Co-op Partner):"));
        ImGui::PopStyleColor();
        ImGui::SameLine(275.0f);

        const char* peer = SaveSync_GetPeerIp();
        const char* lastPeer = SaveSync_GetLastPartnerPeer();
        if (st == SESSION_HOST_LISTENING) {
            if (isReconnect) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.55f, 0.35f, 1.0f));
                ImGui::Text(Tr("Отключился (%s) — ожидание возвращения в игру...",
                               "Disconnected (%s) — waiting to rejoin..."),
                            (lastPeer && lastPeer[0]) ? lastPeer : "peer");
                ImGui::PopStyleColor();
            } else {
                ImGui::TextUnformatted(Tr("Ожидание входа (меню «Кооператив -> Подключиться»)...",
                                          "Waiting to join (menu 'Co-op -> Join Server')..."));
            }
        } else if (st == SESSION_HOST_JOINING) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.85f, 0.98f, 1.0f));
            ImGui::Text(Tr("Подключён (%s) — приём карты и вход в Lockstep...",
                           "Connected (%s) — receiving map & entering Lockstep..."),
                        (peer && peer[0]) ? peer : "peer");
            ImGui::PopStyleColor();
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.85f, 0.98f, 1.0f));
            ImGui::Text(Tr("Загрузка карты от Хоста (%s)...",
                           "Loading map from Host (%s)..."),
                        (peer && peer[0]) ? peer : "Host");
            ImGui::PopStyleColor();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

static void DrawLobbySyncProgressBox(int step, int totalSteps, int percent,
                                     int64_t queuedBytes, int64_t totalBytes, float speedMbSec,
                                     unsigned long long stepElapsedSec, const char* text, float winW)
{
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.14f, 0.10f, 0.08f, 0.95f));
    ImGui::BeginChild("##lobby_sync_progress", ImVec2(winW - 40.0f, 138.0f), true);
    {
        const char* stagesRu[4] = {
            "1. Моды и DLC",
            "2. Подготовка сейва",
            "3. Передача по сети",
            "4. Загрузка и старт"
        };
        const char* stagesEn[4] = {
            "1. Mods & DLC",
            "2. Save Packaging",
            "3. Network Transfer",
            "4. World Load & Start"
        };
        int activeStage = (step <= 1) ? 1 : (step > 4 ? 4 : step);
        for (int i = 0; i < 4; ++i) {
            int idx = i + 1;
            ImVec4 col = (idx < activeStage)
                ? ImVec4(0.40f, 0.88f, 0.45f, 1.0f)
                : (idx == activeStage ? ImVec4(0.98f, 0.82f, 0.28f, 1.0f) : ImVec4(0.52f, 0.48f, 0.44f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, col);
            ImGui::TextUnformatted(Tr(stagesRu[i], stagesEn[i]));
            ImGui::PopStyleColor();
            if (i < 3) {
                ImGui::SameLine();
                ImGui::TextDisabled(">>");
                ImGui::SameLine();
            }
        }

        ImGui::Spacing();
        char stepLine[240] = {};
        SyncBlock_FormatStepLine(step, totalSteps, text, stepElapsedSec,
                                 Lang_Get() == MP_LANG_RU, stepLine, sizeof(stepLine));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.96f, 0.93f, 0.86f, 1.0f));
        ImGui::TextUnformatted(stepLine);
        ImGui::PopStyleColor();

        float barFraction = 0.0f;
        char barOverlay[96];
        if (percent >= 0) {
            barFraction = (float)percent / 100.0f;
            if (barFraction > 1.0f) barFraction = 1.0f;
            if (barFraction < 0.0f) barFraction = 0.0f;
            if (totalBytes > 0) {
                int64_t sentBytes = totalBytes - queuedBytes;
                if (sentBytes < 0) sentBytes = 0;
                if (sentBytes > totalBytes) sentBytes = totalBytes;
                double mbSent = (double)sentBytes / (1024.0 * 1024.0);
                double mbTot = (double)totalBytes / (1024.0 * 1024.0);
                if (speedMbSec > 0.05f) {
                    _snprintf_s(barOverlay, sizeof(barOverlay), _TRUNCATE,
                                "%.1f / %.1f %s (%d%%) — %.1f %s",
                                mbSent, mbTot, Tr("МБ", "MB"), percent,
                                speedMbSec, Tr("МБ/с", "MB/s"));
                } else {
                    _snprintf_s(barOverlay, sizeof(barOverlay), _TRUNCATE,
                                "%.1f / %.1f %s (%d%%)",
                                mbSent, mbTot, Tr("МБ", "MB"), percent);
                }
            } else {
                _snprintf_s(barOverlay, sizeof(barOverlay), _TRUNCATE, "%d%%", percent);
            }
        } else {
            float base = (totalSteps > 0 && step > 0) ? ((float)(step - 1) / (float)totalSteps) : 0.15f;
            float wave = 0.12f * (0.5f + 0.5f * sinf((float)GetTickCount64() * 0.006f));
            barFraction = base + wave;
            if (barFraction > 0.95f) barFraction = 0.95f;
            _snprintf_s(barOverlay, sizeof(barOverlay), _TRUNCATE,
                        Tr("Выполняется (%llu с)...", "In progress (%llus)..."), stepElapsedSec);
        }

        ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(0.76f, 0.56f, 0.16f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_FrameBg,       ImVec4(0.22f, 0.16f, 0.13f, 1.0f));
        ImGui::ProgressBar(barFraction, ImVec2(-1.0f, 26.0f), barOverlay);
        ImGui::PopStyleColor(2);

        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.75f, 0.72f, 0.65f, 1.0f));
        ImGui::TextUnformatted(Tr("По завершении загрузки (100%) лобби закроется автоматически, и вы сможете снять паузу.",
                                  "Once loading reaches 100%, the lobby will close automatically and you can unpause."));
        ImGui::PopStyleColor();
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

static void DrawLobbyEditableBorderRow(SessionState st, bool isDiag, float borderW)
{
    const char* orientBtn = isDiag
        ? Tr("Граница: Диагональ (ЮЗ -> СВ)", "Border: Diagonal (SW -> NE)")
        : Tr("Граница: По центру (Запад / Восток)", "Border: Center (West / East)");
    if (ImGui::Button(orientBtn, ImVec2(380.0f, 26.0f))) {
        const int nextOrient = isDiag ? COOP_BORDER_VERTICAL : COOP_BORDER_DIAGONAL;
        TwoStates_SetBorderOrientation(nextOrient);
        TwoStates_SaveSettings();
    }

    ImGui::SameLine();
    char brdBtn[96];
    _snprintf_s(brdBtn, sizeof(brdBtn), _TRUNCATE,
                Tr("Погранзона: ±%.0f м", "Border Zone: ±%.0f m"), borderW);
    if (ImGui::Button(brdBtn, ImVec2(250.0f, 26.0f))) {
        float nextW = (borderW < 200.0f) ? 250.0f
                    : (borderW < 400.0f) ? 500.0f
                    : (borderW < 800.0f) ? 1000.0f : 100.0f;
        TwoStates_SetBorderHalfWidth(nextW);
        TwoStates_SaveSettings();
    }
    DrawLobbySpeedGovernanceControl(st, 380.0f);
}

static void DrawLobbyMode0HostPolicyRow(SessionState st)
{
    const int curMax = TwoStates_GetMaxPlayers();
    char maxBtn[96] = {};
    _snprintf_s(maxBtn, sizeof(maxBtn), _TRUNCATE,
                Tr("Макс. игроков: %d", "Max Players: %d"), curMax);
    if (ImGui::Button(maxBtn, ImVec2(185.0f, 26.0f))) {
        int nextMax = (curMax >= REPUBLICMP_MAX_ONE_STATE_PLAYERS) ? 2 : (curMax + 1);
        if (nextMax < 2) nextMax = 2;
        TwoStates_SetMaxPlayers(nextMax);
        TwoStates_SaveSettings();
        SyncHostLobbyPresenceAfterSettingEdit();
    }

    ImGui::SameLine();
    const bool allowHj = TwoStates_GetAllowHotJoin();
    if (ImGui::Button(Lang_HotJoinToggleLabel(allowHj), ImVec2(175.0f, 26.0f))) {
        const bool nextHj = !allowHj;
        TwoStates_SetAllowHotJoin(nextHj);
        TwoStates_SaveSettings();
        SyncHostLobbyPresenceAfterSettingEdit();
        TwoStates_AddToast(Lang_HotJoinToast(nextHj), nextHj ? 1 : 0);
    }

    ImGui::SameLine();
    DrawLobbySpeedGovernanceControl(st, 335.0f);
}

static bool HasJoiningOrConnectedLobbyPeers(SessionState st)
{
    if (st != SESSION_HOST_LISTENING || SyncBlock_IsActive()) return true;
    if (SaveSync_IsResyncing() || SaveSync_IsWaitingForReconnect() || SaveSync_HadPartnerInSession()) return true;
    if (LockstepNet_IsConnected() || LockstepNet_ActivePeerCount() > 0 ||
        LockstepNet_HasAnyConnectedOrReapingHostPeer()) {
        return true;
    }
    SaveSyncHotJoinStatus hj = {};
    if (SaveSync_GetHotJoinStatus(&hj) && (hj.active || hj.inBarrier || hj.joiningCount > 0)) {
        return true;
    }
    int curP = 1, maxP = 2;
    SaveSync_GetPlayerCounts(&curP, &maxP);
    if (curP > 1) return true;

    SaveSyncLobbyPeerRow rows[LOCKSTEP_MAX_PLAYERS] = {};
    const int rowCount = SaveSync_GetLobbyRoster(rows, LOCKSTEP_MAX_PLAYERS);
    for (int i = 0; i < rowCount; ++i) {
        if (!rows[i].isHost) return true;
    }
    return false;
}

bool SyncBlock_AreLobbyModeAndCapitalLockedForTest(int sessionState)
{
    return HasJoiningOrConnectedLobbyPeers(static_cast<SessionState>(sessionState));
}

static void DrawLobbyLockedRuleHintIfHovered(bool locked, const char* lockedWhy)
{
    if (locked && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", lockedWhy);
    }
}

static void DrawLobbyEditableHostControls(SessionState st, bool twoStates, bool isDiag, bool fullCap, float borderW)
{
    const bool lockModeAndCap = HasJoiningOrConnectedLobbyPeers(st);
    const char* lockedWhy = Tr(
        "Режим и стартовый капитал заблокированы, пока игроки подключаются или находятся в лобби.",
        "Mode and starting capital are locked while players are connecting or in the lobby.");

    char modeBtn[128];
    _snprintf_s(modeBtn, sizeof(modeBtn), _TRUNCATE,
                Tr("Режим: %s", "Mode: %s"),
                twoStates ? (isDiag ? Tr("Два государства (СЗ и ЮВ)", "Two States (NW & SE)")
                                    : Tr("Два государства (Запад и Восток)", "Two States (West & East)"))
                          : Tr("Одно государство (Общая ССР)", "One State (Shared SSR)"));
    ImGui::BeginDisabled(lockModeAndCap);
    if (ImGui::Button(modeBtn, ImVec2(315.0f, 26.0f)) && !lockModeAndCap) {
        const int nextMode = twoStates ? COOP_MODE_ONE_STATE : COOP_MODE_TWO_STATES;
        TwoStates_SetMode(nextMode);
        TwoStates_ReapplyWaitingLobbySettings();
        TwoStates_SaveSettings();
        SyncHostLobbyPresenceAfterSettingEdit();
    }
    ImGui::EndDisabled();
    DrawLobbyLockedRuleHintIfHovered(lockModeAndCap, lockedWhy);

    if (!twoStates) {
        DrawLobbyMode0HostPolicyRow(st);
        if (lockModeAndCap) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.92f, 0.76f, 0.38f, 1.0f));
            ImGui::TextWrapped("%s", lockedWhy);
            ImGui::PopStyleColor();
        }
        return;
    }

    ImGui::SameLine();
    char capBtn[128];
    _snprintf_s(capBtn, sizeof(capBtn), _TRUNCATE,
                Tr("Капитал: %s", "Capital: %s"),
                fullCap ? Tr("100% каждому", "100% Each") : Tr("50% / 50% пополам", "50% / 50% Split"));
    ImGui::BeginDisabled(lockModeAndCap);
    if (ImGui::Button(capBtn, ImVec2(315.0f, 26.0f)) && !lockModeAndCap) {
        TwoStates_SetFullStartingCapital(!fullCap);
        TwoStates_ReapplyWaitingLobbySettings();
        TwoStates_SaveSettings();
    }
    ImGui::EndDisabled();
    DrawLobbyLockedRuleHintIfHovered(lockModeAndCap, lockedWhy);

    DrawLobbyEditableBorderRow(st, isDiag, borderW);
    if (lockModeAndCap) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.92f, 0.76f, 0.38f, 1.0f));
        ImGui::TextWrapped("%s", lockedWhy);
        ImGui::PopStyleColor();
    }
}

static void DrawLobbyHostSettingsBox(SessionState st, bool isReconnect, float winW)
{
    const bool twoStates = IsTwoStatesLobbyActive();
    const bool fullCap = TwoStates_GetFullStartingCapital();
    const float borderW = TwoStates_GetBorderHalfWidth();
    const bool isDiag = (TwoStates_GetBorderOrientation() == COOP_BORDER_DIAGONAL);
    const bool lockTreasuryRules = isReconnect || TwoStates_IsLoadedFromCoopSave();
    const int effMax = TwoStates_GetEffectiveMaxPlayers();

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.14f, 0.10f, 0.08f, 0.95f));
    ImGui::BeginChild("##lobby_host_settings", ImVec2(winW - 40.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.80f, 0.34f, 1.0f));
        if (lockTreasuryRules) {
            ImGui::TextUnformatted(Tr("ПАРАМЕТРЫ ЗАГРУЖЕННОЙ КООП-СЕССИИ:", "LOADED CO-OP SESSION PARAMETERS:"));
        } else if (!twoStates && effMax > 2) {
            ImGui::TextUnformatted(Tr("НАСТРОЙКИ ПАРТИИ (РЕЖИМ 1 ГОСУДАРСТВО — ДО 10 ИГРОКОВ):",
                                      "SESSION SETTINGS (ONE-STATE MODE — UP TO 10 PLAYERS):"));
        } else {
            ImGui::TextUnformatted(Tr("НАСТРОЙКИ ПАРТИИ (МОЖНО ИЗМЕНИТЬ ДО СТАРТА):",
                                      "SESSION SETTINGS (EDITABLE BEFORE START):"));
        }
        ImGui::PopStyleColor();

        PushSovietButtonStyle(false);
        if (!lockTreasuryRules) {
            DrawLobbyEditableHostControls(st, twoStates, isDiag, fullCap, borderW);
        } else if (twoStates) {
            const char* modeDesc = isDiag
                ? Tr("Два государства (СЗ и ЮВ)", "Two States (NW & SE)")
                : Tr("Два государства (Запад и Восток)", "Two States (West & East)");
            ImGui::Text(Tr("Режим: %s (казна и прогресс из сохранения)",
                           "Mode: %s (treasury & progress from save)"),
                        modeDesc);
            DrawLobbyEditableBorderRow(st, isDiag, borderW);
        } else {
            ImGui::Text(Tr("Режим: %s", "Mode: %s"),
                        Tr("Одно государство (Общая ССР)", "One State (Shared SSR)"));
            if (IsLobbyHostGovernanceRole(st)) {
                DrawLobbyMode0HostPolicyRow(st);
            } else {
                DrawLobbyClientSpeedControlBadge();
            }
        }
        PopSovietButtonStyle();

        ImGui::Spacing();
        if (twoStates) {
            double r1 = TwoStates_GetRubles(1), u1 = TwoStates_GetDollars(1);
            double r2 = TwoStates_GetRubles(2), u2 = TwoStates_GetDollars(2);
            ImGui::Text(isDiag
                ? Tr("Казна СЗ (Вы): %.0f РУБ / %.0f $   |   Казна ЮВ (Партнёр): %.0f РУБ / %.0f $",
                     "NW Treasury (You): %.0f RUB / %.0f $   |   SE Treasury (Partner): %.0f RUB / %.0f $")
                : Tr("Казна Запада (Вы): %.0f РУБ / %.0f $   |   Казна Востока (Партнёр): %.0f РУБ / %.0f $",
                     "West Treasury (You): %.0f RUB / %.0f $   |   East Treasury (Partner): %.0f RUB / %.0f $"),
                r1, u1, r2, u2);
        } else {
            double r1 = TwoStates_GetRubles(1), u1 = TwoStates_GetDollars(1);
            ImGui::Text(Tr("Общая казна республики: %.0f РУБ / %.0f $",
                           "Shared Republic Treasury: %.0f RUB / %.0f $"),
                        r1, u1);
        }

        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.88f, 0.74f, 0.48f, 1.0f));
        if (!twoStates && effMax > 2) {
            ImGui::TextWrapped(Tr("Внимание: пока Хост не нажмёт «НАЧАТЬ ИГРУ» и все подключённые игроки не загрузят карту, время остановлено, а строительство и изменение рельефа заблокированы.",
                                  "Note: until the Host clicks 'START GAME' and all connected players finish loading the map, time is paused and building/terraforming stay locked."));
        } else {
            ImGui::TextWrapped(Tr("Внимание: пока второй игрок не подключится и не загрузит карту, время принудительно остановлено, а строительство, прокладка дорог, снос и изменение рельефа заблокированы для сохранения 100%% синхронизации.",
                                  "Note: until the second player connects and loads the map, time is held on pause and building, road laying, demolition, and terraforming are locked to guarantee 100%% synchronization."));
        }
        ImGui::PopStyleColor();
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

static void DrawLobbyActionButtons(SessionState st, bool syncActive, bool isReconnect, float winW)
{
    ImGui::Spacing();
    if (st == SESSION_HOST_LISTENING && !syncActive) {
        const bool twoStates = IsTwoStatesLobbyActive();
        if (!twoStates) {
            int curP = 1, maxP = 2;
            SaveSync_GetPlayerCounts(&curP, &maxP);
            const bool canStart = SaveSync_CanHostStartLobbyGame();
            char startBtn[112] = {};
            _snprintf_s(startBtn, sizeof(startBtn), _TRUNCATE,
                        Tr("★ НАЧАТЬ ИГРУ (%d/%d) ★###lobby_start_game",
                           "★ START GAME (%d/%d) ★###lobby_start_game"),
                        curP, maxP);
            ImGui::BeginDisabled(!canStart);
            PushSovietButtonStyle(true);
            if (ImGui::Button(startBtn, ImVec2(265.0f, 32.0f))) {
                SaveSync_RequestStartLobbyGame();
            }
            PopSovietButtonStyle();
            ImGui::EndDisabled();
            ImGui::SameLine();
        }

        PushSovietButtonStyle(false);
        const float inspectW = twoStates ? (isReconnect ? 155.0f : 185.0f) : 180.0f;
        if (ImGui::Button(Tr("Осмотр карты [Tab]", "Inspect Map [Tab]"), ImVec2(inspectW, 32.0f))) {
            SyncBlock_SetMapInspectMode(true);
        }
        if (twoStates) {
            ImGui::SameLine();
            bool b3d = TwoStates_GetShow3DBorder();
            char b3dLabel[64];
            _snprintf_s(b3dLabel, sizeof(b3dLabel), _TRUNCATE,
                        Tr("3D-Граница [F7]: %s", "3D Border [F7]: %s"),
                        b3d ? Tr("ВКЛ", "ON") : Tr("ВЫКЛ", "OFF"));
            if (ImGui::Button(b3dLabel, ImVec2(isReconnect ? 160.0f : 175.0f, 32.0f))) {
                TwoStates_SetShow3DBorder(!b3d);
            }
        }
        if (isReconnect) {
            ImGui::SameLine();
            if (ImGui::Button(Tr("Сохранить кооп-игру", "Save Co-op Game"), ImVec2(155.0f, 32.0f))) {
                if (TwoStates_TriggerQuickCoopSave()) {
                    TwoStates_AddToast(Tr("Кооп-сохранение записано в банк коопа",
                                          "Co-op save written to Co-op bank"), 1);
                }
            }
        }
        PopSovietButtonStyle();

        ImGui::SameLine();
        PushSovietButtonStyle(true);
        const float stopW = twoStates ? (isReconnect ? 155.0f : 280.0f) : (isReconnect ? 155.0f : 185.0f);
        if (ImGui::Button(Tr("Остановить сервер", "Stop Server"), ImVec2(stopW, 32.0f))) {
            SaveSync_RequestDisconnect();
        }
        PopSovietButtonStyle();
    } else if (SaveSync_IsBusy() && SaveSync_GetSessionAgeMs() >= SAVE_SYNC_STOP_BUTTON_DELAY_MS) {
        bool host = SaveSync_IsHostRole();
        float btnW = 240.0f;
        ImGui::SetCursorPosX((winW - btnW) * 0.5f);
        PushSovietButtonStyle(true);
        if (ImGui::Button(host ? Tr("Остановить сервер", "Stop Server")
                               : Tr("Отменить подключение", "Cancel Connection"),
                          ImVec2(btnW, 32.0f))) {
            SaveSync_RequestDisconnect();
        }
        PopSovietButtonStyle();
    }
}

int SyncBlock_GetDimmerWindowFlags()
{
    return ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
           ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
           ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings |
           ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoFocusOnAppearing |
           ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs;
}

static void DrawFullscreenDimmer(const ImGuiIO& io, const char* windowId)
{
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.05f, 0.04f, 0.03f, 0.74f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    const ImGuiWindowFlags dimFlags = static_cast<ImGuiWindowFlags>(SyncBlock_GetDimmerWindowFlags());
    if (ImGui::Begin(windowId, nullptr, dimFlags)) {
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
}

static bool BeginGosplanModalCard(const ImGuiIO& io, const char* windowId, float baseWidth,
                                  ImU32 headerColor, const char* headerTitle, const char* subTitle,
                                  float* outWinW)
{
    float cardW = baseWidth;
    if (cardW > io.DisplaySize.x - 40.0f) cardW = io.DisplaySize.x - 40.0f;

    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(cardW, 0.0f), ImGuiCond_Always);

    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.11f, 0.08f, 0.07f, 0.97f));
    ImGui::PushStyleColor(ImGuiCol_Border,   ImVec4(0.84f, 0.67f, 0.24f, 0.96f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f, 16.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f, 8.0f));

    ImGuiWindowFlags cardFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize;

    if (!ImGui::Begin(windowId, nullptr, cardFlags)) {
        ImGui::End();
        ImGui::PopStyleVar(4);
        ImGui::PopStyleColor(2);
        return false;
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 winPos = ImGui::GetWindowPos();
    float winW = ImGui::GetWindowWidth();
    if (outWinW) *outWinW = winW;

    dl->AddRectFilled(winPos, ImVec2(winPos.x + winW, winPos.y + 58.0f),
                      headerColor, 8.0f, ImDrawFlags_RoundCornersTop);
    dl->AddLine(ImVec2(winPos.x, winPos.y + 58.0f), ImVec2(winPos.x + winW, winPos.y + 58.0f),
                IM_COL32(214, 171, 61, 240), 2.0f);

    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.85f, 0.38f, 1.0f));
    ImVec2 tSize = ImGui::CalcTextSize(headerTitle);
    ImGui::SetCursorPosX((winW - tSize.x) * 0.5f);
    ImGui::TextUnformatted(headerTitle);
    ImGui::PopStyleColor();

    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.92f, 0.89f, 0.82f, 1.0f));
    ImVec2 subSize = ImGui::CalcTextSize(subTitle);
    ImGui::SetCursorPosX((winW - subSize.x) * 0.5f);
    ImGui::TextUnformatted(subTitle);
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    return true;
}

static void EndGosplanModalCard()
{
    ImGui::End();
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor(2);
}

static void DrawWorkshopConsentBody(const ModDownloadProgress& prog, float winW)
{
    const bool forHost = ModSync_IsDownloadModalForHost();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.85f, 0.38f, 1.0f));
    ImGui::Text(forHost
                    ? Tr("Для этого сохранения требуется %d мод(ов) из Steam Workshop:",
                         "This save requires %d Steam Workshop mod(s):")
                    : Tr("На сервере хоста требуется %d мод(ов) из Steam Workshop:",
                         "The host server requires %d Steam Workshop mod(s):"),
                prog.totalCount);
    ImGui::PopStyleColor();

    if (prog.previewList[0]) {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.92f, 0.90f, 0.84f, 1.0f));
        ImGui::TextWrapped("%s", prog.previewList);
        ImGui::PopStyleColor();
    }

    if (prog.unavailableCount > 0) {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.56f, 0.44f, 1.0f));
        ImGui::TextWrapped(Tr("Внимание: %d локальных/WIP модов хоста недоступны в Steam Workshop.",
                              "Warning: %d host local/WIP mod(s) are unavailable on Steam Workshop."),
                           prog.unavailableCount);
        ImGui::PopStyleColor();
    }

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.86f, 0.80f, 0.64f, 1.0f));
    ImGui::TextWrapped(Tr("Подтверждение подпишет ваш аккаунт Steam на указанные моды и начнёт их загрузку.",
                          "Confirming will subscribe your Steam account to these mods and begin downloading."));
    ImGui::PopStyleColor();

    ImGui::Spacing();
    char confirmBtn[96] = {};
    _snprintf_s(confirmBtn, sizeof(confirmBtn), _TRUNCATE,
                Tr("★ ПОДПИСАТЬСЯ И СКАЧАТЬ (%d) ★", "★ SUBSCRIBE & DOWNLOAD (%d) ★"),
                prog.totalCount);
    PushSovietButtonStyle(true);
    float btnW = 420.0f;
    if (btnW > winW - 60.0f) btnW = winW - 60.0f;
    ImGui::SetCursorPosX((winW - 40.0f - btnW) * 0.5f);
    if (ImGui::Button(confirmBtn, ImVec2(btnW, 36.0f))) {
        ModSync_ConfirmPendingDownload();
    }
    PopSovietButtonStyle();

    ImGui::Spacing();
    PushSovietButtonStyle(false);
    float declineW = 180.0f;
    ImGui::SetCursorPosX((winW - 40.0f - declineW) * 0.5f);
    if (ImGui::Button(Tr("Отказаться", "Decline"), ImVec2(declineW, 28.0f))) {
        ModSync_DeclinePendingDownload();
    }
    PopSovietButtonStyle();
}

static void DrawWorkshopCompletedBody(const ModDownloadProgress& prog, float winW)
{
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.40f, 0.90f, 0.40f, 1.0f));
    ImGui::TextUnformatted(Tr("✔ ВСЕ МОДЫ УСПЕШНО ЗАГРУЖЕНЫ ИЗ STEAM WORKSHOP!",
                              "✔ ALL MODS SUCCESSFULLY DOWNLOADED FROM STEAM WORKSHOP!"));
    ImGui::PopStyleColor();

    ImGui::Spacing();
    ImGui::Text(Tr("Загружено модов: %d из %d.", "Mods downloaded: %d of %d."),
                prog.completedCount, prog.totalCount);

    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(0.20f, 0.70f, 0.20f, 1.0f));
    ImGui::ProgressBar(1.0f, ImVec2(-1.0f, 24.0f), "100%");
    ImGui::PopStyleColor();

    const bool forHost = ModSync_IsDownloadModalForHost();
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.85f, 0.60f, 1.0f));
    ImGui::TextWrapped(forHost
                           ? Tr("Для применения новых моделей, текстур и скриптов игра должна быть перезапущена.\n"
                                "После перезапуска загрузите это сохранение снова в Кооперативе.",
                                "To load newly downloaded models, textures and scripts, the game must be restarted.\n"
                                "After restart, load this save in Co-op again.")
                           : Tr("Для применения новых моделей, текстур и скриптов игра должна быть перезапущена.\n"
                                "После перезапуска откройте «Кооператив» -> «Подключиться», чтобы войти в игру к хосту.",
                                "To load newly downloaded models, textures and scripts, the game must be restarted.\n"
                                "After restart, open 'Co-op' -> 'Join Server' to join the host."));
    ImGui::PopStyleColor();

    ImGui::Spacing();
    PushSovietButtonStyle(true);
    float restartW = 420.0f;
    if (restartW > winW - 60.0f) restartW = winW - 60.0f;
    ImGui::SetCursorPosX((winW - 40.0f - restartW) * 0.5f);
    if (ImGui::Button(Tr("★ ПЕРЕЗАПУСТИТЬ ИГРУ СЕЙЧАС ★", "★ RESTART GAME NOW ★"), ImVec2(restartW, 36.0f))) {
        ModSync_RequestRestartGame();
    }
    PopSovietButtonStyle();

    ImGui::Spacing();
    PushSovietButtonStyle(false);
    float closeW = 140.0f;
    ImGui::SetCursorPosX((winW - 40.0f - closeW) * 0.5f);
    if (ImGui::Button(Tr("Закрыть", "Close"), ImVec2(closeW, 28.0f))) {
        const bool modalForHost = ModSync_IsDownloadModalForHost();
        ModSync_CancelDownloadModal();
        TwoStates_AddToast(
            modalForHost
                ? Tr("Внимание: перезапустите игру перед запуском кооператива, иначе новые моды не загрузятся",
                     "Warning: restart the game before hosting, otherwise newly downloaded mods will not load")
                : Tr("Внимание: перезапустите игру перед подключением, иначе новые моды не загрузятся",
                     "Warning: restart the game before joining, otherwise newly downloaded mods will not load"),
            2);
    }
    PopSovietButtonStyle();
}

static void DrawWorkshopFailedBody(const ModDownloadProgress& prog, float winW)
{
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.48f, 0.42f, 1.0f));
    ImGui::Text(Tr("✖ НЕ УДАЛОСЬ ЗАГРУЗИТЬ %d ИЗ %d МОДОВ (удалены, приватные или таймаут Steam)",
                   "✖ FAILED TO DOWNLOAD %d OF %d MOD(S) (deleted, private, or Steam timeout)"),
                prog.failedCount, prog.totalCount);
    ImGui::PopStyleColor();

    ImGui::Spacing();
    ImGui::Text(Tr("Успешно загружено: %d | Ошибок: %d", "Downloaded: %d | Failed: %d"),
                prog.completedCount, prog.failedCount);

    if (prog.failedList[0]) {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.96f, 0.80f, 0.72f, 1.0f));
        ImGui::TextWrapped("%s", prog.failedList);
        ImGui::PopStyleColor();
    }

    ImGui::Spacing();
    PushSovietButtonStyle(true);
    float retryW = 240.0f;
    ImGui::SetCursorPosX((winW - 40.0f - retryW) * 0.5f);
    if (ImGui::Button(Tr("Повторить загрузку", "Retry Failed Mods"), ImVec2(retryW, 34.0f))) {
        ModSync_RetryFailedDownloads();
    }
    PopSovietButtonStyle();

    if (prog.completedCount > 0 || ModSync_IsRestartRequiredAfterDownload()) {
        ImGui::Spacing();
        PushSovietButtonStyle(false);
        float restartW = 300.0f;
        ImGui::SetCursorPosX((winW - 40.0f - restartW) * 0.5f);
        if (ImGui::Button(Tr("Перезапустить игру", "Restart Game Now"), ImVec2(restartW, 30.0f))) {
            ModSync_RequestRestartGame();
        }
        PopSovietButtonStyle();
    }

    ImGui::Spacing();
    PushSovietButtonStyle(false);
    float closeW = 140.0f;
    ImGui::SetCursorPosX((winW - 40.0f - closeW) * 0.5f);
    if (ImGui::Button(Tr("Закрыть", "Close"), ImVec2(closeW, 28.0f))) {
        ModSync_CancelDownloadModal();
    }
    PopSovietButtonStyle();
}

static void DrawWorkshopProgressBody(const ModDownloadProgress& prog, float winW)
{
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.85f, 0.38f, 1.0f));
    ImGui::Text(Tr("Загрузка недостающих модов из Steam Workshop (%d из %d)...",
                   "Downloading missing mods from Steam Workshop (%d of %d)..."),
                prog.completedCount, prog.totalCount);
    ImGui::PopStyleColor();

    ImGui::Spacing();
    ImGui::Text(Tr("Текущий мод: %s", "Current mod: %s"),
                prog.currentTitle[0] ? prog.currentTitle : Tr("Ожидание Steam...", "Waiting for Steam..."));

    const uint64_t showDown = (prog.totalBytesTotal > 0) ? prog.totalBytesDownloaded : prog.currentBytesDownloaded;
    const uint64_t showTotal = (prog.totalBytesTotal > 0) ? prog.totalBytesTotal : prog.currentBytesTotal;
    if (showTotal > 0) {
        double mbCur = (double)showDown / (1024.0 * 1024.0);
        double mbTot = (double)showTotal / (1024.0 * 1024.0);
        double pct = (mbTot > 0.0) ? (mbCur / mbTot * 100.0) : 0.0;
        ImGui::Text(Tr("Загружено: %.1f МБ / %.1f МБ (%.0f%%)", "Downloaded: %.1f MB / %.1f MB (%.0f%%)"),
                    mbCur, mbTot, pct);
    }

    float frac = prog.aggregateFraction;
    if (frac > 0.99f) frac = 0.99f;
    if (frac < 0.0f) frac = 0.0f;

    char barOverlay[64];
    _snprintf_s(barOverlay, sizeof(barOverlay), _TRUNCATE, "%d / %d (%.0f%%)",
                prog.completedCount, prog.totalCount, frac * 100.0f);

    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(0.84f, 0.67f, 0.24f, 1.0f));
    ImGui::ProgressBar(frac, ImVec2(-1.0f, 24.0f), barOverlay);
    ImGui::PopStyleColor();

    ImGui::Spacing();
    PushSovietButtonStyle(false);
    float cancelW = 160.0f;
    ImGui::SetCursorPosX((winW - 40.0f - cancelW) * 0.5f);
    if (ImGui::Button(Tr("Отмена", "Cancel"), ImVec2(cancelW, 30.0f))) {
        ModSync_CancelDownloadModal();
    }
    PopSovietButtonStyle();
}

static void DrawWorkshopDownloadModal(const ImGuiIO& io)
{
    ModDownloadProgress prog = {};
    if (!ModSync_GetDownloadProgress(&prog) || !prog.active) return;

    DrawFullscreenDimmer(io, "##republicmp_workshop_dimmer");

    const char* headerTitle = prog.awaitingConsent
        ? Tr("★ ГОСПЛАН СССР — ТРЕБУЮТСЯ МОДЫ ★", "★ GOSPLAN USSR — WORKSHOP MODS REQUIRED ★")
        : Tr("★ ГОСПЛАН СССР — ЗАГРУЗКА МОДИФИКАЦИЙ ★", "★ GOSPLAN USSR — DOWNLOADING WORKSHOP MODS ★");
    const char* subTitle = Tr("СИНХРОНИЗАЦИЯ МОДОВ STEAM WORKSHOP ДЛЯ КООП-СЕССИИ",
                              "STEAM WORKSHOP MOD SYNCHRONIZATION FOR CO-OP SESSION");
    float winW = 700.0f;
    if (BeginGosplanModalCard(io, "##republicmp_workshop_download_card", 700.0f,
                              IM_COL32(112, 22, 20, 255), headerTitle, subTitle, &winW)) {

        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.07f, 0.05f, 0.04f, 0.88f));
        if (ImGui::BeginChild("##ws_dl_inner", ImVec2(winW - 40.0f, 0.0f),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY)) {
            if (prog.awaitingConsent) {
                DrawWorkshopConsentBody(prog, winW);
            } else if (prog.allCompleted) {
                DrawWorkshopCompletedBody(prog, winW);
            } else if (prog.hasFailures) {
                DrawWorkshopFailedBody(prog, winW);
            } else {
                DrawWorkshopProgressBody(prog, winW);
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        EndGosplanModalCard();
    }
}

static void DrawClientHostLostModal(const ImGuiIO& io)
{
    ClientHostLostInfo info = {};
    if (!SaveSync_GetClientHostLostInfo(&info) || !info.active) return;

    DrawFullscreenDimmer(io, "##republicmp_host_lost_dimmer");

    const bool isDesyncEviction = Lang_IsDesyncReason(info.reason);
    char headerTitle[160] = {};
    if (isDesyncEviction) {
        _snprintf_s(headerTitle, sizeof(headerTitle), _TRUNCATE,
                    Tr("★ РАССИНХРОНИЗАЦИЯ С СЕРВЕРОМ (RepublicMP v%s) ★",
                       "★ SIMULATION DESYNC EVICTION (RepublicMP v%s) ★"),
                    REPUBLICMP_VERSION);
    } else {
        _snprintf_s(headerTitle, sizeof(headerTitle), _TRUNCATE,
                    Tr("★ СВЯЗЬ С ХОСТОМ ПОТЕРЯНА (RepublicMP v%s) ★",
                       "★ CONNECTION TO HOST LOST (RepublicMP v%s) ★"),
                    REPUBLICMP_VERSION);
    }
    const char* subTitle = isDesyncEviction
        ? Lang_DesyncEvictedSubtitle()
        : Tr("СЕРВЕР ЗАКРЫЛСЯ ИЛИ ОТКЛЮЧИЛСЯ — СИМУЛЯЦИЯ ПРИОСТАНОВЛЕНА",
             "HOST DISCONNECTED OR CRASHED — SIMULATION HELD ON PAUSE");

    float winW = 780.0f;
    if (!BeginGosplanModalCard(io, "##republicmp_client_host_lost_card", 780.0f,
                               IM_COL32(138, 22, 20, 255), headerTitle, subTitle, &winW)) {
        return;
    }

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.07f, 0.05f, 0.04f, 0.90f));
    if (ImGui::BeginChild("##host_lost_inner", ImVec2(winW - 40.0f, 0.0f),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY)) {
        const char* displayHost = info.hostLabel[0] ? info.hostLabel
                                  : (info.hostAddress[0] ? info.hostAddress : Tr("неизвестно", "unknown"));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.85f, 0.38f, 1.0f));
        ImGui::Text(Tr("Сервер (хост): %s", "Host server: %s"), displayHost);
        ImGui::PopStyleColor();

        if (info.reason[0]) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.56f, 0.48f, 1.0f));
            ImGui::TextWrapped(Tr("Причина: %s", "Reason: %s"), info.reason);
            ImGui::PopStyleColor();
        }

        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.94f, 0.91f, 0.86f, 1.0f));
        if (isDesyncEviction) {
            ImGui::TextWrapped("%s", Lang_DesyncEvictedBody());
        } else {
            ImGui::TextWrapped(Tr(
                "Хост прекратил отвечать — возможно, сервер был закрыт, потерялся интернет или игра хоста вылетела.\n"
                "Игра автоматически поставлена на паузу, чтобы ваша республика не разошлась с сохранением хоста.",
                "The host stopped responding — their game may have exited, crashed, or lost network connectivity.\n"
                "Your game was automatically paused so your world state does not diverge from the host."));
        }
        ImGui::PopStyleColor();

        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.84f, 0.78f, 0.64f, 1.0f));
        ImGui::TextWrapped(isDesyncEviction
            ? Tr("Что делать дальше:\n"
                 "  • Переподключиться к хосту: сразу загрузить свежий мир хоста и вернуться в свой слот.\n"
                 "  • Выйти в главное меню: вернуться в меню игры.\n"
                 "  • Продолжить без сети: играть локально в одиночку с текущего момента.",
                 "Recommended next steps:\n"
                 "  • Reconnect to Host: immediately download the host's world state and reclaim your slot.\n"
                 "  • Exit to Main Menu: return to the game's main menu.\n"
                 "  • Continue Offline: keep playing locally in singleplayer.")
            : Tr("Что делать дальше:\n"
                 "  • Переподключиться: дождитесь перезапуска сервера у друга и нажмите кнопку ниже.\n"
                 "  • Выйти в главное меню: вернуться в меню, чтобы выбрать другой сервер или сохранение.\n"
                 "  • Продолжить локально: снять сетевой блок и играть в одиночку с текущего момента.",
                 "Recommended next steps:\n"
                 "  • Reconnect: wait for your friend to reopen the server, then click Reconnect.\n"
                 "  • Exit to Main Menu: return to the menu to join another server or load a save.\n"
                 "  • Continue Offline: stay in this map as local singleplayer."));
        ImGui::PopStyleColor();

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        const float availW = ImGui::GetContentRegionAvail().x;
        const float innerW = (availW > 120.0f) ? availW : (winW - 80.0f);
        const float btnGap = 10.0f;
        const float btnW = (innerW - btnGap * 2.0f) / 3.0f;

        PushSovietButtonStyle(true);
        if (ImGui::Button(Tr("Переподключиться к хосту", "Reconnect to Host"), ImVec2(btnW, 40.0f))) {
            SaveSync_ReconnectAfterHostLost();
        }
        PopSovietButtonStyle();

        ImGui::SameLine(0.0f, btnGap);
        PushSovietButtonStyle(false);
        if (ImGui::Button(Tr("Выйти в главное меню", "Exit to Main Menu"), ImVec2(btnW, 40.0f))) {
            SaveSync_ExitToMainMenu();
        }
        PopSovietButtonStyle();

        ImGui::SameLine(0.0f, btnGap);
        PushSovietButtonStyle(false);
        if (ImGui::Button(Tr("Продолжить без сети", "Continue Offline"), ImVec2(btnW, 40.0f))) {
            SaveSync_DismissClientHostLost();
            EnsureGameUnpaused();
            TwoStates_AddToast(Tr("Вы продолжаете игру локально (оффлайн)", "Continuing offline in singleplayer"), 0);
        }
        PopSovietButtonStyle();
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    EndGosplanModalCard();
}

static void DrawHotJoinNonBlockingBanner(const ImGuiIO& io, const SaveSyncHotJoinStatus& hj)
{
    const float maxW = (io.DisplaySize.x > 500.0f)
        ? std::min(760.0f, io.DisplaySize.x - 40.0f)
        : 440.0f;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, 18.0f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(380.0f, 0.0f), ImVec2(maxW, 180.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.14f, 0.10f, 0.07f, 0.94f));
    ImGui::PushStyleColor(ImGuiCol_Border,   ImVec4(0.95f, 0.74f, 0.22f, 0.95f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 9.0f));

    const ImGuiWindowFlags bannerFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                         ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove |
                                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                         ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
    if (ImGui::Begin("##republicmp_hotjoin_banner", nullptr, bannerFlags)) {
        ImGui::TextColored(ImVec4(0.98f, 0.84f, 0.34f, 1.0f), "%s", Lang_HotJoinBannerTitle());
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + maxW - 28.0f);
        ImGui::TextColored(ImVec4(0.92f, 0.89f, 0.82f, 1.0f), "%s",
                           hj.bannerText[0] ? hj.bannerText
                                            : Tr("Подключение нового игрока в фоне...",
                                                 "New player hot-joining in background..."));
        ImGui::PopTextWrapPos();
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

struct SyncBlockTickResult {
    SessionState st;
    bool syncActive;
    bool waitingLobby;
    bool downloadActive;
    bool clientHostLostModal;
};

static SyncBlockTickResult TickSyncBlockState()
{
    SyncBlockTickResult res = {};
    res.st = SaveSync_GetState();
    res.syncActive = SyncBlock_IsActive();
    res.waitingLobby = SaveSync_IsWaitingLobbyActive();
    SyncBlock_UpdateMapInspectState((int)res.st, res.syncActive);

    bool worldLoadedNow = SaveSync_IsWorldLoaded();
    bool inActiveCoopGameplay = (res.st == SESSION_CLIENT_IN_GAME || res.st == SESSION_HOST_IN_GAME);
    if (inActiveCoopGameplay && ModSync_IsDownloadActive()) {
        ModSync_CancelDownloadModal();
    }

    res.downloadActive = ModSync_IsDownloadActive();
    res.clientHostLostModal = SaveSync_ShouldShowClientHostLostModal((int)res.st, worldLoadedNow, SaveSync_IsClientHostLost());

    if (res.waitingLobby || res.clientHostLostModal) {
        SaveSync_EnforceWaitingLobbyHold();
    } else if (res.syncActive || res.downloadActive) {
        EnsureGamePaused();
    }

    if (res.downloadActive) {
        ModSync_TickDownloadProgress();
    }
    return res;
}

void SyncBlock_TickNonUi()
{
    (void)TickSyncBlockState();
}

void SyncBlock_Draw()
{
    const SyncBlockTickResult fs = TickSyncBlockState();
    const SessionState st = fs.st;
    const bool syncActive = fs.syncActive;
    const bool waitingLobby = fs.waitingLobby;

    ImGuiIO& io = ImGui::GetIO();
    if (fs.downloadActive) {
        DrawWorkshopDownloadModal(io);
        return;
    }

    if (fs.clientHostLostModal) {
        DrawClientHostLostModal(io);
        return;
    }

    SaveSyncHotJoinStatus hj = {};
    const bool hasHotJoin = SaveSync_GetHotJoinStatus(&hj) && hj.active;
    if (hasHotJoin && !hj.inBarrier && !waitingLobby &&
        st != SESSION_HOST_JOINING && st != SESSION_CLIENT_JOINING) {
        DrawHotJoinNonBlockingBanner(io, hj);
        return;
    }

    if (!syncActive && !waitingLobby && !(hasHotJoin && hj.inBarrier))
        return;

    bool isReconnect = SaveSync_IsWaitingForReconnect();

    if (waitingLobby && !syncActive && SyncBlock_IsMapInspectMode()) {
        DrawMapInspectBanner(io, isReconnect);
        return;
    }

    char text[160];
    int step, totalSteps, percent;
    int64_t queuedBytes, totalBytes;
    float speedMbSec;
    unsigned long long stepElapsedSec = 0ULL;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        _snprintf_s(text, sizeof(text), _TRUNCATE, "%s", g_text);
        step = g_step;
        totalSteps = g_totalSteps;
        percent = g_percent;
        queuedBytes = g_queuedBytes;
        totalBytes = g_totalBytes;
        speedMbSec = g_speedMbSec;
        const ULONGLONG now = GetTickCount64();
        if (g_stepStartTick != 0 && now >= g_stepStartTick) {
            stepElapsedSec = static_cast<unsigned long long>((now - g_stepStartTick) / 1000ULL);
        }
    }
    if (hasHotJoin && hj.inBarrier && hj.bannerText[0] && (strcmp(text, "Syncing...") == 0 || !text[0])) {
        _snprintf_s(text, sizeof(text), _TRUNCATE, "%s", hj.bannerText);
    }

    DrawFullscreenDimmer(io, "##republicmp_lobby_dimmer");

    char headerTitle[160];
    _snprintf_s(headerTitle, sizeof(headerTitle), _TRUNCATE,
                Tr("★ ГОСПЛАН СССР — КООПЕРАТИВНЫЙ ШТАБ (RepublicMP v%s) ★",
                   "★ GOSPLAN USSR — CO-OP COMMAND LOBBY (RepublicMP v%s) ★"),
                REPUBLICMP_VERSION);

    const bool twoStates = IsTwoStatesLobbyActive();
    int curP = 1, maxP = 2;
    SaveSync_GetPlayerCounts(&curP, &maxP);

    char subTitleBuf[192] = {};
    const char* subTitle = "";
    if (hasHotJoin && hj.inBarrier) {
        subTitle = Tr("ДОЗАХОД НОВОГО ИГРОКА — БАРЬЕРНАЯ СИНХРОНИЗАЦИЯ МИРА",
                      "MID-GAME HOT-JOIN — BARRIER WORLD SYNCHRONIZATION");
    } else if (st == SESSION_HOST_LISTENING && isReconnect) {
        subTitle = Tr("ПАРТНЁР ОТКЛЮЧИЛСЯ — ИГРА ПРИНУДИТЕЛЬНО НА ПАУЗЕ ДО ПЕРЕПОДКЛЮЧЕНИЯ",
                      "PARTNER DISCONNECTED — GAME HELD ON PAUSE UNTIL RECONNECT");
    } else if (st == SESSION_HOST_LISTENING) {
        if (!twoStates && maxP > 2) {
            _snprintf_s(subTitleBuf, sizeof(subTitleBuf), _TRUNCATE,
                        Tr("СЕРВЕР ОТКРЫТ (%d/%d ИГРОКОВ) — ОЖИДАНИЕ ИГРОКОВ И СТАРТА ХОСТА",
                           "SERVER OPEN (%d/%d PLAYERS) — WAITING FOR PLAYERS & HOST START"),
                        curP, maxP);
            subTitle = subTitleBuf;
        } else {
            subTitle = Tr("СЕРВЕР ОТКРЫТ — ОЖИДАНИЕ ВТОРОГО ИГРОКА (ИГРА НА ПАУЗЕ)",
                          "SERVER OPEN — WAITING FOR SECOND PLAYER (GAME PAUSED)");
        }
    } else if (st == SESSION_HOST_JOINING) {
        subTitle = (!twoStates && maxP > 2)
            ? Tr("ЗАПУСК ПАРТИИ — ПЕРЕДАЧА И СИНХРОНИЗАЦИЯ МИРА ИГРОКАМ",
                 "STARTING SESSION — TRANSFERRING & SYNCHRONIZING WORLD TO PLAYERS")
            : Tr("ВТОРОЙ ИГРОК ПОДКЛЮЧАЕТСЯ — ПЕРЕДАЧА И СИНХРОНИЗАЦИЯ МИРА",
                 "SECOND PLAYER JOINING — TRANSFERRING & SYNCHRONIZING WORLD");
    } else {
        subTitle = Tr("ПОДКЛЮЧЕНИЕ К КОМАНДНОМУ СЕРВЕРУ — СИНХРОНИЗАЦИЯ МИРА",
                      "CONNECTING TO HOST SERVER — SYNCHRONIZING WORLD");
    }

    const float baseCardW = twoStates ? 700.0f : 820.0f;
    float winW = baseCardW;
    if (BeginGosplanModalCard(io, "##republicmp_coop_lobby_card", baseCardW,
                              IM_COL32(112, 22, 20, 255), headerTitle, subTitle, &winW)) {
        if (twoStates) {
            DrawLobbyPlayersBox(st, isReconnect, winW);
        } else {
            DrawLobbyMode0RosterBox(st, winW);
        }

        if (syncActive || (hasHotJoin && hj.inBarrier) || st == SESSION_HOST_JOINING || st == SESSION_CLIENT_JOINING) {
            DrawLobbySyncProgressBox(step, totalSteps, percent, queuedBytes, totalBytes,
                                     speedMbSec, stepElapsedSec, text, winW);
        } else {
            DrawLobbyHostSettingsBox(st, isReconnect, winW);
        }

        DrawLobbyActionButtons(st, syncActive, isReconnect, winW);
        EndGosplanModalCard();
    }
}
