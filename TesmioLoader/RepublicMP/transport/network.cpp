// SPDX-License-Identifier: GPL-3.0-only
// See network.h.
#include "network.h"
#include "steam_p2p.h"
#include "lan_discovery.h"
#include <cstdio>
#include <mstcpip.h> // SIO_KEEPALIVE_VALS
#include <algorithm> // std::min - NOMINMAX is defined project-wide, so windows.h's min/max macros are gone
#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

static std::atomic<bool> g_networkLoopbackOnlyForTest{false};

void Network_SetLoopbackOnlyForTest(bool enabled)
{
    g_networkLoopbackOnlyForTest.store(enabled);
}

void Network_Bind(const TsmHost* host)
{
    TsmBind(host);
    SteamP2P_Bind(host);
    LanDiscovery_Bind(host);
}

bool NetworkInit()
{
    WSADATA wsaData;
    int result = WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (result != 0) {
        Logf("republicmp  NETWORK: WSAStartup failed, code=%d", result);
        return false;
    }
    Logf("republicmp  NETWORK: WinSock initialized (%d.%d), SteamP2P=lazy-init",
         LOBYTE(wsaData.wVersion), HIBYTE(wsaData.wVersion));
    return true;
}

// Windows SO_RCVTIMEO/SO_SNDTIMEO take a DWORD (ms), not a struct timeval.
static bool NetworkSetSocketTimeouts(SOCKET sock, DWORD timeoutMs)
{
    if (sock == INVALID_SOCKET) {
        Logf("republicmp  NETWORK: NetworkSetSocketTimeouts() got INVALID_SOCKET");
        return false;
    }
    if (SteamP2P_IsSteamSocket(sock)) return true;
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeoutMs, sizeof(timeoutMs)) == SOCKET_ERROR) {
        Logf("republicmp  NETWORK: setsockopt(SO_RCVTIMEO) failed, WSAGetLastError=%d", WSAGetLastError());
        return false;
    }
    if (setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeoutMs, sizeof(timeoutMs)) == SOCKET_ERROR) {
        Logf("republicmp  NETWORK: setsockopt(SO_SNDTIMEO) failed, WSAGetLastError=%d", WSAGetLastError());
        return false;
    }
    return true;
}

// TCP keepalive: the join connection sits in a blocking recv for minutes with
// nothing to read (host saving, client loading), so a silently dead link (VPN
// drop, crashed peer machine) would never be noticed. Probes after 10s idle,
// every 1s; Windows gives up after 10 unanswered ones -> ~20s to an error,
// matching LOCKSTEP_SILENCE_TCP_MS (20000 ms).
static void NetworkEnableKeepalive(SOCKET sock)
{
    if (SteamP2P_IsSteamSocket(sock)) return;
    tcp_keepalive ka = {};
    ka.onoff = 1;
    ka.keepalivetime = 10000;
    ka.keepaliveinterval = 1000;
    DWORD returned = 0;
    if (WSAIoctl(sock, SIO_KEEPALIVE_VALS, &ka, sizeof(ka), nullptr, 0, &returned, nullptr, nullptr) == SOCKET_ERROR)
        Logf("republicmp  NETWORK: SIO_KEEPALIVE_VALS failed, WSAGetLastError=%d", WSAGetLastError());
}

void NetworkEnableNoDelay(SOCKET sock)
{
    if (sock == INVALID_SOCKET) return;
    if (SteamP2P_IsSteamSocket(sock)) return;
    BOOL noDelay = TRUE;
    if (setsockopt(sock, IPPROTO_TCP, TCP_NODELAY,
                   reinterpret_cast<const char*>(&noDelay), sizeof(noDelay)) == SOCKET_ERROR) {
        Logf("republicmp  NETWORK: setsockopt(TCP_NODELAY) failed, WSAGetLastError=%d", WSAGetLastError());
    }
}

bool NetworkPrepareLockstepSocket(SOCKET sock)
{
    if (sock == INVALID_SOCKET) return false;
    if (SteamP2P_IsSteamSocket(sock)) {
        SteamP2P_MarkSocketLowLatency(sock);
        return !SteamP2P_PeerGone(sock);
    }
    u_long blocking = 0;
    if (ioctlsocket(sock, FIONBIO, &blocking) == SOCKET_ERROR) {
        Logf("republicmp  NETWORK: ioctlsocket(FIONBIO=0) failed, WSAGetLastError=%d", WSAGetLastError());
        return false;
    }
    if (!NetworkSetSocketTimeouts(sock, 0)) return false;
    NetworkEnableKeepalive(sock);
    NetworkEnableNoDelay(sock);
    return !NetworkPeerGone(sock);
}

bool NetworkSleepCancelableMs(DWORD totalMs, volatile bool* cancelFlag)
{
    DWORD slept = 0;
    while (slept < totalMs) {
        if (cancelFlag != nullptr && *cancelFlag) return false;
        const DWORD step = std::min<DWORD>(25u, totalMs - slept);
        Sleep(step);
        slept += step;
    }
    return !(cancelFlag != nullptr && *cancelFlag);
}

namespace {
struct ListenReadyHook {
    unsigned short port;
    void (*cb)(void* ctx);
    void* ctx;
};
thread_local ListenReadyHook g_listenReadyHook = {};
thread_local bool g_listenReadyTcpBound = false;
thread_local bool g_listenReadyHookAbort = false;

void FireAndClearListenReadyHook(unsigned short port)
{
    void (*cb)(void*) = nullptr;
    void* ctx = nullptr;
    if (g_listenReadyHook.cb != nullptr &&
        (g_listenReadyHook.port == 0 || g_listenReadyHook.port == port)) {
        cb = g_listenReadyHook.cb;
        ctx = g_listenReadyHook.ctx;
        g_listenReadyHook = {};
    }
    if (cb != nullptr) {
        cb(ctx);
    }
}
} // namespace

void NetworkSetNextListenReadyCallback(unsigned short port, void (*cb)(void* ctx), void* ctx)
{
    if (cb == nullptr) {
        if (port == 0 || g_listenReadyHook.port == port) {
            g_listenReadyHook = {};
        }
    } else {
        g_listenReadyHook.port = port;
        g_listenReadyHook.cb = cb;
        g_listenReadyHook.ctx = ctx;
    }
}

bool NetworkIsCurrentListenTcpBound()
{
    return g_listenReadyTcpBound;
}

void NetworkAbortCurrentListenWait()
{
    g_listenReadyHookAbort = true;
}

void NetworkHostCloseListener(NetworkHostListener* l)
{
    if (!l) return;
    if (l->tcpListenSock != INVALID_SOCKET) {
        closesocket(l->tcpListenSock);
        l->tcpListenSock = INVALID_SOCKET;
    }
    if (l->port != 0) {
        SteamP2P_CloseListenSocket(l->port);
    }
    l->port = 0;
    l->steamAvail = false;
    l->preferTcpNext = false;
}

bool NetworkHostListen(NetworkHostListener* out, unsigned short port)
{
    if (!out) {
        NetworkSetNextListenReadyCallback(port, nullptr, nullptr);
        return false;
    }
    if (out->tcpListenSock != INVALID_SOCKET) {
        closesocket(out->tcpListenSock);
    }
    *out = NetworkHostListener{};
    out->port = port;

    SteamP2P_PrepareAccept(port);

    SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock != INVALID_SOCKET) {
        BOOL reuse = TRUE;
        setsockopt(listenSock, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));

        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(g_networkLoopbackOnlyForTest.load() ? INADDR_LOOPBACK : INADDR_ANY);
        u_long nonBlocking = 1;
        if (bind(listenSock, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR ||
            listen(listenSock, 16) == SOCKET_ERROR ||
            ioctlsocket(listenSock, FIONBIO, &nonBlocking) == SOCKET_ERROR) {
            Logf("republicmp  NETWORK: TCP bind/listen(:%u) failed, WSAGetLastError=%d", port, WSAGetLastError());
            closesocket(listenSock);
            listenSock = INVALID_SOCKET;
        }
    }

    const bool steamAvail = SteamP2P_IsAvailable();
    if (listenSock == INVALID_SOCKET && !steamAvail) {
        NetworkSetNextListenReadyCallback(port, nullptr, nullptr);
        return false;
    }

    out->tcpListenSock = listenSock;
    out->steamAvail = steamAvail;
    out->preferTcpNext = false;

    g_listenReadyTcpBound = (listenSock != INVALID_SOCKET);
    g_listenReadyHookAbort = false;
    FireAndClearListenReadyHook(port);
    g_listenReadyTcpBound = false;
    if (g_listenReadyHookAbort) {
        g_listenReadyHookAbort = false;
        NetworkHostCloseListener(out);
        return false;
    }
    return true;
}

static SOCKET TryAcceptTcpOnce(NetworkHostListener* l, DWORD selectWaitMs, DWORD ioTimeoutMs, bool* outSelectFailed)
{
    if (outSelectFailed) *outSelectFailed = false;
    if (!l || l->tcpListenSock == INVALID_SOCKET) return INVALID_SOCKET;

    fd_set readSet;
    FD_ZERO(&readSet);
    FD_SET(l->tcpListenSock, &readSet);
    timeval stepTimeout = {};
    stepTimeout.tv_sec = static_cast<long>(selectWaitMs / 1000u);
    stepTimeout.tv_usec = static_cast<long>((selectWaitMs % 1000u) * 1000u);

    const int selectResult = select(0, &readSet, nullptr, nullptr, &stepTimeout);
    if (selectResult == SOCKET_ERROR) {
        Logf("republicmp  NETWORK: select() failed, WSAGetLastError=%d", WSAGetLastError());
        closesocket(l->tcpListenSock);
        l->tcpListenSock = INVALID_SOCKET;
        if (outSelectFailed) *outSelectFailed = true;
        return INVALID_SOCKET;
    }
    if (selectResult <= 0 || !FD_ISSET(l->tcpListenSock, &readSet)) {
        return INVALID_SOCKET;
    }

    sockaddr_in clientAddr = {};
    int clientAddrLen = sizeof(clientAddr);
    const SOCKET clientSock = accept(l->tcpListenSock, (sockaddr*)&clientAddr, &clientAddrLen);
    if (clientSock == INVALID_SOCKET) {
        const int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK) {
            Logf("republicmp  NETWORK: accept() failed, WSAGetLastError=%d", err);
        }
        return INVALID_SOCKET;
    }

    u_long blocking = 0;
    if (ioctlsocket(clientSock, FIONBIO, &blocking) == SOCKET_ERROR) {
        Logf("republicmp  NETWORK: accepted socket ioctlsocket(FIONBIO=0) failed, WSAGetLastError=%d", WSAGetLastError());
        closesocket(clientSock);
        return INVALID_SOCKET;
    }

    char clientIp[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &clientAddr.sin_addr, clientIp, sizeof(clientIp));
    Logf("republicmp  NETWORK: client connected, %s:%u", clientIp, ntohs(clientAddr.sin_port));

    NetworkSetSocketTimeouts(clientSock, ioTimeoutMs);
    NetworkEnableKeepalive(clientSock);
    NetworkEnableNoDelay(clientSock);
    return clientSock;
}

SOCKET NetworkHostAcceptNext(NetworkHostListener* l, DWORD waitTimeoutMs, DWORD ioTimeoutMs, volatile bool* cancelFlag)
{
    if (!l) return INVALID_SOCKET;
    if (l->tcpListenSock == INVALID_SOCKET && !l->steamAvail && !SteamP2P_IsAvailable()) {
        return INVALID_SOCKET;
    }

    static constexpr DWORD kPollSliceMs = 50u;
    const ULONGLONG startTick = GetTickCount64();
    bool tcpSelectFailed = false;

    for (;;) {
        if (cancelFlag && *cancelFlag) {
            return INVALID_SOCKET;
        }

        DWORD stepMs = 0u;
        if (waitTimeoutMs == INFINITE) {
            stepMs = kPollSliceMs;
        } else if (waitTimeoutMs > 0u) {
            const ULONGLONG elapsed = GetTickCount64() - startTick;
            if (elapsed >= waitTimeoutMs) {
                stepMs = 0u;
            } else {
                stepMs = static_cast<DWORD>(std::min<ULONGLONG>(kPollSliceMs, waitTimeoutMs - elapsed));
            }
        }

        const bool tcpFirst = l->preferTcpNext;
        l->preferTcpNext = !tcpFirst;

        if (tcpFirst) {
            if (!tcpSelectFailed && l->tcpListenSock != INVALID_SOCKET) {
                const SOCKET tcpNow = TryAcceptTcpOnce(l, 0u, ioTimeoutMs, &tcpSelectFailed);
                if (tcpNow != INVALID_SOCKET) return tcpNow;
            }
            const SOCKET steamSock = SteamP2P_TryAcceptOne(l->port, ioTimeoutMs);
            if (steamSock != INVALID_SOCKET) return steamSock;

            if (stepMs > 0u) {
                if (!tcpSelectFailed && l->tcpListenSock != INVALID_SOCKET) {
                    const SOCKET tcpWaited = TryAcceptTcpOnce(l, stepMs, ioTimeoutMs, &tcpSelectFailed);
                    if (tcpWaited != INVALID_SOCKET) return tcpWaited;
                } else {
                    l->steamAvail = SteamP2P_IsAvailable();
                    if (!l->steamAvail) return INVALID_SOCKET;
                    if (!NetworkSleepCancelableMs(stepMs, cancelFlag)) return INVALID_SOCKET;
                }
            }
        } else {
            const SOCKET steamSock = SteamP2P_TryAcceptOne(l->port, ioTimeoutMs);
            if (steamSock != INVALID_SOCKET) return steamSock;

            if (!tcpSelectFailed && l->tcpListenSock != INVALID_SOCKET) {
                const SOCKET tcpSock = TryAcceptTcpOnce(l, stepMs, ioTimeoutMs, &tcpSelectFailed);
                if (tcpSock != INVALID_SOCKET) return tcpSock;
            } else if (stepMs > 0u) {
                l->steamAvail = SteamP2P_IsAvailable();
                if (!l->steamAvail) return INVALID_SOCKET;
                if (!NetworkSleepCancelableMs(stepMs, cancelFlag)) return INVALID_SOCKET;
            }
        }

        if (tcpSelectFailed && !SteamP2P_IsAvailable()) {
            return INVALID_SOCKET;
        }
        if (waitTimeoutMs == 0u) {
            return INVALID_SOCKET;
        }
        if (cancelFlag && *cancelFlag) {
            return INVALID_SOCKET;
        }
        if (waitTimeoutMs != INFINITE && (GetTickCount64() - startTick) >= waitTimeoutMs) {
            return SteamP2P_TryAcceptOne(l->port, ioTimeoutMs);
        }
    }
}

SOCKET NetworkHostAcceptOne(unsigned short port, DWORD acceptTimeoutMs, DWORD ioTimeoutMs, volatile bool* cancelFlag)
{
    NetworkHostListener listener = {};
    if (!NetworkHostListen(&listener, port)) {
        return INVALID_SOCKET;
    }

    if (acceptTimeoutMs == 0)
        Logf("republicmp  NETWORK: listening on :%u (TCP + Steam P2P), waiting for a client (no timeout)...", port);
    else
        Logf("republicmp  NETWORK: listening on :%u (TCP + Steam P2P), waiting for a client (timeout %u ms)...", port, acceptTimeoutMs);

    const DWORD waitMs = (acceptTimeoutMs == 0) ? INFINITE : acceptTimeoutMs;
    const SOCKET clientSock = NetworkHostAcceptNext(&listener, waitMs, ioTimeoutMs, cancelFlag);
    if (clientSock == INVALID_SOCKET) {
        if (cancelFlag && *cancelFlag) {
            Logf("republicmp  NETWORK: accept on :%u cancelled (no client yet)", port);
        } else if (acceptTimeoutMs != 0) {
            Logf("republicmp  NETWORK: TIMEOUT - no client after %u ms", acceptTimeoutMs);
        }
    }
    NetworkHostCloseListener(&listener);
    return clientSock;
}

static bool IsAsciiWhitespace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static std::string TrimTargetAddress(const char* raw)
{
    if (!raw) return std::string();
    const char* start = raw;
    while (*start != '\0' && IsAsciiWhitespace(*start)) {
        ++start;
    }
    const char* end = start + strlen(start);
    while (end > start && IsAsciiWhitespace(end[-1])) {
        --end;
    }
    return std::string(start, (size_t)(end - start));
}

static bool ParseStrictPort1To65535(const std::string& portStr, uint16_t* outPort)
{
    if (portStr.empty()) return false;
    for (char c : portStr) {
        if (c < '0' || c > '9') return false;
    }
    size_t firstNonZero = 0;
    while (firstNonZero < portStr.size() && portStr[firstNonZero] == '0') {
        ++firstNonZero;
    }
    if (firstNonZero == portStr.size()) return false;
    if ((portStr.size() - firstNonZero) > 5u) return false;
    unsigned long val = 0;
    for (size_t i = firstNonZero; i < portStr.size(); ++i) {
        val = val * 10ul + (unsigned long)(portStr[i] - '0');
    }
    if (val < 1ul || val > 65535ul) return false;
    if (outPort) *outPort = (uint16_t)val;
    return true;
}

static bool TryCopyCheckedHost(const char* src, char* outHost, size_t hostCap)
{
    if (!src || !outHost || hostCap == 0) return false;
    size_t len = strlen(src);
    if (len == 0 || len >= hostCap) return false;
    memcpy(outHost, src, len + 1);
    return true;
}

static bool TryParseStrictUint64Digits(const char* s, uint64_t* outVal)
{
    if (!s || s[0] < '0' || s[0] > '9') return false;
    uint64_t val = 0;
    size_t count = 0;
    for (const char* p = s; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return false;
        ++count;
        if (count > 20u) return false;
        uint64_t d = (uint64_t)(*p - '0');
        if (val > (UINT64_MAX - d) / 10ULL) {
            return false;
        }
        val = val * 10ULL + d;
    }
    if (count < 15u) return false;
    if (outVal) *outVal = val;
    return true;
}

static bool TryNormalizeSteamTarget(const std::string& trimmed, char* outHost, size_t hostCap, bool* outHandled)
{
    *outHandled = false;
    bool hasSteamPrefix = (_strnicmp(trimmed.c_str(), "steam:", 6) == 0);
    bool allDigits = !trimmed.empty();
    for (char c : trimmed) {
        if (c < '0' || c > '9') {
            allDigits = false;
            break;
        }
    }

    if (!hasSteamPrefix && !(allDigits && trimmed.size() >= 15u)) {
        return true;
    }

    *outHandled = true;
    const char* digitSeq = hasSteamPrefix ? (trimmed.c_str() + 6) : trimmed.c_str();
    uint64_t parsedStrict = 0;
    if (!TryParseStrictUint64Digits(digitSeq, &parsedStrict)) {
        return false;
    }
    uint64_t sid = SteamP2P_ParseTargetSteamId(trimmed.c_str());
    if (sid == 0 || sid != parsedStrict) return false;

    if (hasSteamPrefix) {
        char canon[64] = {};
        _snprintf_s(canon, sizeof(canon), _TRUNCATE, "steam:%llu", (unsigned long long)sid);
        return TryCopyCheckedHost(canon, outHost, hostCap);
    }
    return TryCopyCheckedHost(trimmed.c_str(), outHost, hostCap);
}

bool NetworkNormalizeTargetAddress(const char* rawInput, char* outHost, size_t hostCap, uint16_t* outPort)
{
    if (outHost && hostCap > 0) outHost[0] = '\0';
    if (!rawInput || !outHost || hostCap == 0) return false;

    std::string trimmed = TrimTargetAddress(rawInput);
    if (trimmed.empty()) return false;

    for (char c : trimmed) {
        if (c == '[' || c == ']' || IsAsciiWhitespace(c)) {
            return false;
        }
    }

    bool handledSteam = false;
    if (!TryNormalizeSteamTarget(trimmed, outHost, hostCap, &handledSteam)) {
        return false;
    }
    if (handledSteam) {
        return true;
    }

    size_t colonPos = std::string::npos;
    int colonCount = 0;
    for (size_t i = 0; i < trimmed.size(); ++i) {
        if (trimmed[i] == ':') {
            colonPos = i;
            ++colonCount;
        }
    }
    if (colonCount > 1) return false;

    std::string hostPart = trimmed;
    uint16_t parsedPort = 0;
    if (colonCount == 1) {
        hostPart = trimmed.substr(0, colonPos);
        std::string portPart = trimmed.substr(colonPos + 1);
        if (hostPart.empty() || !ParseStrictPort1To65535(portPart, &parsedPort)) {
            return false;
        }
    }

    in_addr ipv4 = {};
    if (inet_pton(AF_INET, hostPart.c_str(), &ipv4) != 1) {
        return false;
    }
    char canonIp[INET_ADDRSTRLEN] = {};
    if (!inet_ntop(AF_INET, &ipv4, canonIp, sizeof(canonIp))) {
        return false;
    }
    if (!TryCopyCheckedHost(canonIp, outHost, hostCap)) {
        return false;
    }
    if (colonCount == 1 && outPort) {
        *outPort = parsedPort;
    }
    return true;
}

SOCKET NetworkConnect(const char* hostIp, unsigned short port, DWORD connectTimeoutMs, DWORD ioTimeoutMs, volatile bool* cancelFlag)
{
    char normHost[128] = {};
    uint16_t parsedPort = 0;
    if (!NetworkNormalizeTargetAddress(hostIp, normHost, sizeof(normHost), &parsedPort)) {
        Logf("republicmp  NETWORK: invalid target address [%s]", hostIp ? hostIp : "(null)");
        return INVALID_SOCKET;
    }

    unsigned short effectivePort = (parsedPort != 0) ? parsedPort : port;
    if (effectivePort == 0) {
        Logf("republicmp  NETWORK: invalid port 0 for [%s]", normHost);
        return INVALID_SOCKET;
    }

    const char* connectHost = normHost;
    uint64_t remoteSteamId = SteamP2P_ParseTargetSteamId(normHost);
    if (remoteSteamId != 0) {
        uint64_t mySteamId = SteamP2P_GetLocalSteamId();
        if (mySteamId != 0 && remoteSteamId == mySteamId) {
            Logf("republicmp  NETWORK: target SteamID %llu is local Steam account -> routing via TCP 127.0.0.1:%u",
                 (unsigned long long)remoteSteamId, effectivePort);
            connectHost = "127.0.0.1";
        } else {
            return SteamP2P_Connect(remoteSteamId, effectivePort, connectTimeoutMs, ioTimeoutMs, cancelFlag);
        }
    }

    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) {
        Logf("republicmp  NETWORK: socket() failed, WSAGetLastError=%d", WSAGetLastError());
        return INVALID_SOCKET;
    }

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(effectivePort);
    if (inet_pton(AF_INET, connectHost, &addr.sin_addr) != 1) {
        Logf("republicmp  NETWORK: couldn't parse IP [%s]", connectHost);
        closesocket(sock);
        return INVALID_SOCKET;
    }

    Logf("republicmp  NETWORK: connecting to %s:%u (timeout %u ms)...", connectHost, effectivePort, connectTimeoutMs);

    // Standard non-blocking connect-with-timeout pattern.
    u_long nonBlocking = 1;
    ioctlsocket(sock, FIONBIO, &nonBlocking);

    int connectResult = connect(sock, (sockaddr*)&addr, sizeof(addr));
    if (connectResult == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK) {
            Logf("republicmp  NETWORK: connect() failed, WSAGetLastError=%d", err);
            closesocket(sock);
            return INVALID_SOCKET;
        }

        // Polled in short steps so the cancel flag is checked; the result is read
        // from the same select() call that reported completion.
        const DWORD pollStepMs = 200;
        DWORD waited = 0;
        fd_set writeSet;
        fd_set exceptSet;
        for (;;) {
            if (cancelFlag && *cancelFlag) {
                Logf("republicmp  NETWORK: connect to %s:%u cancelled", connectHost, effectivePort);
                closesocket(sock);
                return INVALID_SOCKET;
            }

            FD_ZERO(&writeSet);
            FD_SET(sock, &writeSet);
            FD_ZERO(&exceptSet);
            FD_SET(sock, &exceptSet);

            DWORD stepMs = (connectTimeoutMs == 0)
                ? pollStepMs
                : std::min(pollStepMs, connectTimeoutMs - waited);
            timeval stepTimeout;
            stepTimeout.tv_sec = stepMs / 1000;
            stepTimeout.tv_usec = (stepMs % 1000) * 1000;

            int selectResult = select(0, nullptr, &writeSet, &exceptSet, &stepTimeout);
            if (selectResult == SOCKET_ERROR) {
                Logf("republicmp  NETWORK: select() failed, WSAGetLastError=%d", WSAGetLastError());
                closesocket(sock);
                return INVALID_SOCKET;
            }
            if (selectResult > 0) {
                break; // writeSet/exceptSet now hold this call's real result
            }

            if (connectTimeoutMs != 0) {
                waited += stepMs;
                if (waited >= connectTimeoutMs) {
                    Logf("republicmp  NETWORK: TIMEOUT - couldn't connect to %s:%u within %u ms", connectHost, effectivePort, connectTimeoutMs);
                    closesocket(sock);
                    return INVALID_SOCKET;
                }
            }
        }

        if (FD_ISSET(sock, &exceptSet)) {
            // select() succeeded; the connect error itself is in SO_ERROR (e.g.
            // WSAECONNREFUSED when nothing is listening).
            int soError = 0;
            int soErrorLen = sizeof(soError);
            getsockopt(sock, SOL_SOCKET, SO_ERROR, (char*)&soError, &soErrorLen);
            Logf("republicmp  NETWORK: connect() failed (SO_ERROR=%d)", soError);
            closesocket(sock);
            return INVALID_SOCKET;
        }

        int soError = 0;
        int soErrorLen = sizeof(soError);
        getsockopt(sock, SOL_SOCKET, SO_ERROR, (char*)&soError, &soErrorLen);
        if (soError != 0) {
            Logf("republicmp  NETWORK: connect() failed (SO_ERROR=%d)", soError);
            closesocket(sock);
            return INVALID_SOCKET;
        }
    }

    u_long blocking = 0;
    ioctlsocket(sock, FIONBIO, &blocking);

    Logf("republicmp  NETWORK: connected to %s:%u", connectHost, effectivePort);
    NetworkSetSocketTimeouts(sock, ioTimeoutMs);
    NetworkEnableKeepalive(sock);
    NetworkEnableNoDelay(sock);
    return sock;
}

bool NetworkSendExact(SOCKET sock, const void* data, size_t size)
{
    if (SteamP2P_IsSteamSocket(sock)) {
        return SteamP2P_SendExact(sock, data, size);
    }
    const char* bytes = (const char*)data;
    size_t sent = 0;
    while (sent < size) {
        int chunk = send(sock, bytes + sent, (int)std::min(size - sent, (size_t)INT_MAX), 0);
        if (chunk == SOCKET_ERROR) {
            int err = WSAGetLastError();
            if (err == WSAETIMEDOUT) {
                Logf("republicmp  NETWORK: TIMEOUT - send() stalled (sent %zu of %zu bytes)", sent, size);
            } else {
                Logf("republicmp  NETWORK: send() failed, WSAGetLastError=%d", err);
            }
            return false;
        }
        if (chunk == 0) {
            Logf("republicmp  NETWORK: send() returned 0 (connection closed?)");
            return false;
        }
        sent += (size_t)chunk;
    }
    return true;
}

bool NetworkRecvExact(SOCKET sock, void* data, size_t size, volatile bool* cancelFlag)
{
    if (SteamP2P_IsSteamSocket(sock)) {
        return SteamP2P_RecvExact(sock, data, size, cancelFlag);
    }
    char* bytes = (char*)data;
    size_t received = 0;
    while (received < size) {
        if (cancelFlag != nullptr) {
            for (;;) {
                if (*cancelFlag) return false;
                const int pr = NetworkPollReadable(sock, 100);
                if (pr > 0) break;
                if (pr < 0) return false;
            }
        }
        int chunk = recv(sock, bytes + received, (int)std::min(size - received, (size_t)INT_MAX), 0);
        if (chunk == SOCKET_ERROR) {
            int err = WSAGetLastError();
            if (err == WSAETIMEDOUT) {
                Logf("republicmp  NETWORK: TIMEOUT - recv() stalled (received %zu of %zu bytes)", received, size);
            } else {
                Logf("republicmp  NETWORK: recv() failed, WSAGetLastError=%d", err);
            }
            return false;
        }
        if (chunk == 0) {
            Logf("republicmp  NETWORK: connection closed early (received %zu of %zu bytes)", received, size);
            return false;
        }
        received += (size_t)chunk;
    }
    return true;
}

static bool OpenReadableFileAndSize(const char* filePath, FILE** outFile, unsigned long long* outSize)
{
    if (outFile) *outFile = nullptr;
    if (outSize) *outSize = 0;
    if (!filePath || !filePath[0]) {
        Logf("republicmp  NETWORK: file transfer called with empty filePath");
        return false;
    }
    std::filesystem::path fp(filePath);
    FILE* f = nullptr;
    _wfopen_s(&f, fp.c_str(), L"rb");
    if (!f) {
        Logf("republicmp  NETWORK: couldn't open [%s] for reading", filePath);
        return false;
    }
    if (_fseeki64(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    long long rawSz = _ftelli64(f);
    if (rawSz < 0 || _fseeki64(f, 0, SEEK_SET) != 0) {
        Logf("republicmp  NETWORK: _ftelli64/_fseeki64 failed for [%s]", filePath);
        fclose(f);
        return false;
    }
    if (outFile) *outFile = f;
    else fclose(f);
    if (outSize) *outSize = static_cast<unsigned long long>(rawSz);
    return true;
}

static bool RecvFileSizeHeaderAndOpenOut(SOCKET sock, const char* outFilePath,
                                         unsigned long long* outSize, FILE** outFile,
                                         volatile bool* cancelFlag = nullptr,
                                         const char** outErr = nullptr)
{
    if (outSize) *outSize = 0;
    if (outFile) *outFile = nullptr;
    if (outErr) *outErr = "none";
    if (!outFilePath || !outFilePath[0]) {
        Logf("republicmp  NETWORK: file receive called with empty outFilePath");
        if (outErr) *outErr = "io_err";
        return false;
    }
    unsigned long long fileSize = 0;
    if (!NetworkRecvExact(sock, &fileSize, sizeof(fileSize), cancelFlag)) {
        if (outErr) {
            if (cancelFlag != nullptr && *cancelFlag) *outErr = "cancel";
            else if (NetworkPeerGone(sock)) *outErr = "peer_gone";
            else *outErr = "header_err";
        }
        return false;
    }
    static constexpr unsigned long long kMaxReceiveFileBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
    if (fileSize > kMaxReceiveFileBytes) {
        Logf("republicmp  NETWORK: rejected oversized file payload (%llu > %llu bytes)",
             fileSize, kMaxReceiveFileBytes);
        if (outErr) *outErr = "header_err";
        return false;
    }
    std::filesystem::path fp(outFilePath);
    FILE* f = nullptr;
    _wfopen_s(&f, fp.c_str(), L"wb");
    if (!f) {
        Logf("republicmp  NETWORK: couldn't open [%s] for writing", outFilePath);
        if (outErr) *outErr = "io_err";
        return false;
    }
    if (outSize) *outSize = fileSize;
    if (outFile) *outFile = f;
    else fclose(f);
    return true;
}

bool NetworkSendFile(SOCKET sock, const char* filePath, NetworkProgressFn onProgress, void* userData)
{
    FILE* f = nullptr;
    unsigned long long fileSize = 0;
    if (!OpenReadableFileAndSize(filePath, &f, &fileSize)) {
        return false;
    }

    if (!NetworkSendExact(sock, (const char*)&fileSize, sizeof(fileSize))) {
        fclose(f);
        return false;
    }

    Logf("republicmp  NETWORK: sending [%s], %llu bytes...", filePath, fileSize);

    char buffer[8192];
    unsigned long long sentTotal = 0;
    while (sentTotal < fileSize) {
        size_t toRead = (size_t)std::min((unsigned long long)sizeof(buffer), fileSize - sentTotal);
        size_t bytesRead = fread(buffer, 1, toRead, f);
        if (bytesRead == 0) {
            Logf("republicmp  NETWORK: fread() returned 0 early (sent %llu of %llu bytes)", sentTotal, fileSize);
            fclose(f);
            return false;
        }
        if (!NetworkSendExact(sock, buffer, bytesRead)) {
            fclose(f);
            return false;
        }
        sentTotal += bytesRead;
        if (onProgress) onProgress(sentTotal, fileSize, userData);
    }

    fclose(f);
    if (SteamP2P_IsSteamSocket(sock)) {
        if (!SteamP2P_FlushSend(sock, 30000)) {
            Logf("republicmp  NETWORK: failed flushing SteamP2P send queue for [%s]", filePath);
            return false;
        }
    }
    Logf("republicmp  NETWORK: finished sending [%s], %llu bytes", filePath, sentTotal);
    return true;
}

bool NetworkReceiveFile(SOCKET sock, const char* outFilePath, NetworkProgressFn onProgress, void* userData)
{
    unsigned long long fileSize = 0;
    FILE* f = nullptr;
    if (!RecvFileSizeHeaderAndOpenOut(sock, outFilePath, &fileSize, &f)) {
        return false;
    }

    std::filesystem::path fp(outFilePath);
    auto removePartialFile = [&fp]() {
        std::error_code ec;
        std::filesystem::remove(fp, ec);
    };

    Logf("republicmp  NETWORK: receiving [%s], expecting %llu bytes...", outFilePath, fileSize);

    char buffer[8192];
    unsigned long long receivedTotal = 0;
    unsigned long long nextLogMark = 4ULL * 1024ULL * 1024ULL;
    while (receivedTotal < fileSize) {
        size_t toRead = (size_t)std::min((unsigned long long)sizeof(buffer), fileSize - receivedTotal);
        if (!NetworkRecvExact(sock, buffer, toRead)) {
            Logf("republicmp  NETWORK: NetworkReceiveFile interrupted at %llu / %llu bytes", receivedTotal, fileSize);
            fclose(f);
            removePartialFile();
            return false;
        }
        if (fwrite(buffer, 1, toRead, f) != toRead) {
            Logf("republicmp  NETWORK: fwrite() didn't write everything (disk full?)");
            fclose(f);
            removePartialFile();
            return false;
        }
        receivedTotal += toRead;
        if (receivedTotal >= nextLogMark || receivedTotal == fileSize) {
            Logf("republicmp  NETWORK: received %llu / %llu bytes (%llu%%)",
                 receivedTotal, fileSize, fileSize ? (receivedTotal * 100ULL) / fileSize : 100ULL);
            nextLogMark = receivedTotal + (4ULL * 1024ULL * 1024ULL);
        }
        if (onProgress) onProgress(receivedTotal, fileSize, userData);
    }

    if (fclose(f) != 0) {
        Logf("republicmp  NETWORK: fclose() failed flushing [%s] (disk full?)", outFilePath);
        removePartialFile();
        return false;
    }
    Logf("republicmp  NETWORK: finished receiving [%s], %llu bytes", outFilePath, receivedTotal);
    return true;
}

static ULONGLONG NetQpcDeltaUs(LARGE_INTEGER start, LARGE_INTEGER end, LARGE_INTEGER freq)
{
    if (freq.QuadPart <= 0 || end.QuadPart <= start.QuadPart) return 0ULL;
    const unsigned long long diff = static_cast<unsigned long long>(end.QuadPart - start.QuadPart);
    const unsigned long long f = static_cast<unsigned long long>(freq.QuadPart);
    return (diff / f) * 1000000ULL + ((diff % f) * 1000000ULL) / f;
}

static double NetComputeMbps(unsigned long long bytes, ULONGLONG elapsedUs)
{
    if (bytes == 0ULL) return 0.0;
    const double secs = (elapsedUs > 0ULL)
        ? (static_cast<double>(elapsedUs) / 1000000.0)
        : 0.000001;
    return (static_cast<double>(bytes) / (1024.0 * 1024.0)) / secs;
}

struct NetBulkTelemetry {
    const char* dir = "SEND";
    bool isSteam = false;
    unsigned long long bytes = 0;
    size_t windowCap = 0;
    unsigned long long peakInFlight = 0;
    uint32_t winWaits = 0;
    ULONGLONG winWaitMs = 0;
    uint32_t acks = 0;
    uint32_t chunks = 0;
    LARGE_INTEGER qpcStart = {};
    LARGE_INTEGER qpcFreq = {};
};

static void LogNetBulkSummary(const NetBulkTelemetry& st, bool ok, const char* err)
{
    LARGE_INTEGER qpcEnd = {};
    QueryPerformanceCounter(&qpcEnd);
    const ULONGLONG elapsedUs = NetQpcDeltaUs(st.qpcStart, qpcEnd, st.qpcFreq);
    const unsigned long long elapsedMs = static_cast<unsigned long long>(elapsedUs / 1000ULL);
    const double mbps = NetComputeMbps(st.bytes, elapsedUs);
    Logf("republicmp  [NET_BULK] dir=%s transport=%s bytes=%llu ms=%llu mbps=%.2f window=%zu peakInFlight=%llu winWaits=%u(%llums) acks=%u chunks=%u ok=%d err=%s",
         st.dir,
         st.isSteam ? "SteamP2P" : "TCP",
         st.bytes,
         elapsedMs,
         mbps,
         st.windowCap,
         st.peakInFlight,
         st.winWaits,
         static_cast<unsigned long long>(st.winWaitMs),
         st.acks,
         st.chunks,
         ok ? 1 : 0,
         ok ? "none" : (err ? err : "io_err"));
}

static bool DrainSenderAcks(SOCKET sock, unsigned long long sentTotal, unsigned long long fileSize,
                            unsigned long long* ackedTotal, bool* finalAckReceived,
                            ULONGLONG* lastAckTick, DWORD initialWaitMs,
                            NetworkProgressFn onProgress, void* userData,
                            uint32_t* outAckCount, const char** outErr)
{
    DWORD pollMs = initialWaitMs;
    for (;;) {
        if (*finalAckReceived) return true;
        const int pollRes = NetworkPollReadableBytes(sock, pollMs, sizeof(uint64_t));
        pollMs = 0;
        if (pollRes < 0) {
            if (outErr != nullptr) *outErr = "peer_gone";
            return false;
        }
        if (pollRes == 0) return true;
        uint64_t ackBytes = 0;
        if (!NetworkRecvExact(sock, &ackBytes, sizeof(ackBytes))) {
            if (outErr != nullptr) *outErr = NetworkPeerGone(sock) ? "peer_gone" : "io_err";
            return false;
        }
        if (ackBytes > sentTotal || ackBytes > fileSize || ackBytes < *ackedTotal) {
            Logf("republicmp  NETWORK: invalid ACK %llu (sent=%llu, acked=%llu, file=%llu)",
                 static_cast<unsigned long long>(ackBytes), sentTotal, *ackedTotal, fileSize);
            if (outErr != nullptr) *outErr = "invalid_ack";
            return false;
        }
        if (outAckCount != nullptr) ++(*outAckCount);
        if (ackBytes > *ackedTotal) {
            *ackedTotal = ackBytes;
            if (onProgress) onProgress(*ackedTotal, fileSize, userData);
        }
        *lastAckTick = GetTickCount64();
        if (ackBytes == fileSize) {
            *finalAckReceived = true;
            if (fileSize == 0 && onProgress) onProgress(0, 0, userData);
            return true;
        }
    }
}

struct ScopedSteamBulkMode {
    SOCKET sock;
    explicit ScopedSteamBulkMode(SOCKET s) : sock(s)
    {
        if (SteamP2P_IsSteamSocket(sock)) SteamP2P_SetBulkMode(sock, true);
    }
    ~ScopedSteamBulkMode()
    {
        if (SteamP2P_IsSteamSocket(sock)) SteamP2P_SetBulkMode(sock, false);
    }
};

bool NetworkSendFileAckPaced(SOCKET sock, const char* filePath,
                             NetworkProgressFn onProgress, void* userData,
                             volatile bool* cancelFlag, size_t maxWindowBytes,
                             DWORD ackTimeoutMs)
{
    static constexpr size_t kMinAckWindowBytes = 65536u;
    static constexpr size_t kLegacySteamWindowBytes = 1024u * 1024u;
    static constexpr size_t kMaxTcpAckWindowBytes = 64u * 1024u * 1024u;
    const bool isSteam = SteamP2P_IsSteamSocket(sock);
    const bool isLegacySteam = isSteam && !SteamP2P_IsGnsSocket(sock);
    const size_t defaultWindow = isLegacySteam ? kLegacySteamWindowBytes : NETWORK_ACK_DEFAULT_WINDOW_BYTES;
    const size_t maxSafeWindow = isLegacySteam
        ? kLegacySteamWindowBytes
        : (isSteam ? NETWORK_ACK_DEFAULT_WINDOW_BYTES : kMaxTcpAckWindowBytes);
    const size_t windowCap = (maxWindowBytes > 0)
        ? std::clamp<size_t>(maxWindowBytes, kMinAckWindowBytes, maxSafeWindow)
        : defaultWindow;
    NetBulkTelemetry bulkLog = {};
    bulkLog.dir = "SEND";
    bulkLog.isSteam = isSteam;
    bulkLog.windowCap = windowCap;
    QueryPerformanceFrequency(&bulkLog.qpcFreq);
    QueryPerformanceCounter(&bulkLog.qpcStart);

    FILE* f = nullptr;
    unsigned long long fileSize = 0;
    const char* errCode = "io_err";
    bool ok = false;

    do {
        if (!OpenReadableFileAndSize(filePath, &f, &fileSize)) {
            errCode = "io_err";
            break;
        }
        setvbuf(f, nullptr, _IOFBF, 256 * 1024);
        ScopedSteamBulkMode bulkGuard(sock);
        if (!NetworkSendExact(sock, &fileSize, sizeof(fileSize))) {
            errCode = NetworkPeerGone(sock) ? "peer_gone" : "io_err";
            break;
        }

        const size_t kChunkMax = isLegacySteam ? 65536u : 262144u;
        std::vector<char> buffer(kChunkMax);
        const DWORD stallLimitMs = (ackTimeoutMs > 0) ? ackTimeoutMs : 60000u;

        Logf("republicmp  NETWORK: ACK-paced sending [%s], %llu bytes (window=%zu)...",
             filePath, fileSize, windowCap);

        unsigned long long sentTotal = 0;
        unsigned long long ackedTotal = 0;
        bool finalAckReceived = false;
        ULONGLONG lastAckTick = GetTickCount64();
        bool loopFailed = false;

        while (sentTotal < fileSize) {
            if (cancelFlag != nullptr && *cancelFlag) {
                errCode = "cancel";
                loopFailed = true;
                break;
            }
            if ((sentTotal - ackedTotal) >= windowCap) {
                ++bulkLog.winWaits;
                const ULONGLONG waitStart = GetTickCount64();
                while ((sentTotal - ackedTotal) >= windowCap) {
                    if (cancelFlag != nullptr && *cancelFlag) {
                        errCode = "cancel";
                        loopFailed = true;
                        break;
                    }
                    if (!DrainSenderAcks(sock, sentTotal, fileSize, &ackedTotal, &finalAckReceived,
                                         &lastAckTick, 50u, onProgress, userData, &bulkLog.acks, &errCode)) {
                        loopFailed = true;
                        break;
                    }
                    if ((sentTotal - ackedTotal) < windowCap) break;
                    if (NetworkPeerGone(sock)) {
                        errCode = "peer_gone";
                        loopFailed = true;
                        break;
                    }
                    if ((GetTickCount64() - lastAckTick) >= stallLimitMs) {
                        Logf("republicmp  NETWORK: ACK-paced send stalled waiting for client ACK (%llu/%llu acked)",
                             ackedTotal, fileSize);
                        errCode = "ack_timeout";
                        loopFailed = true;
                        break;
                    }
                }
                bulkLog.winWaitMs += (GetTickCount64() - waitStart);
                if (loopFailed) break;
            }
            const unsigned long long winAvail = windowCap - (sentTotal - ackedTotal);
            size_t toRead = static_cast<size_t>(std::min<unsigned long long>(kChunkMax, std::min(winAvail, fileSize - sentTotal)));
            if (toRead == 0) toRead = 1u;
            const size_t bytesRead = fread(buffer.data(), 1, toRead, f);
            if (bytesRead == 0) {
                Logf("republicmp  NETWORK: fread() returned 0 early (sent %llu of %llu bytes)", sentTotal, fileSize);
                errCode = "io_err";
                loopFailed = true;
                break;
            }
            if (bulkLog.isSteam && (sentTotal + bytesRead) == fileSize) {
                SteamP2P_SetBulkMode(sock, false);
            }
            if (!NetworkSendExact(sock, buffer.data(), bytesRead)) {
                errCode = NetworkPeerGone(sock) ? "peer_gone" : "io_err";
                loopFailed = true;
                break;
            }
            sentTotal += bytesRead;
            bulkLog.bytes = sentTotal;
            ++bulkLog.chunks;
            const unsigned long long inFlight = sentTotal - ackedTotal;
            if (inFlight > bulkLog.peakInFlight) bulkLog.peakInFlight = inFlight;
            if (!DrainSenderAcks(sock, sentTotal, fileSize, &ackedTotal, &finalAckReceived,
                                 &lastAckTick, 0u, onProgress, userData, &bulkLog.acks, &errCode)) {
                loopFailed = true;
                break;
            }
        }
        fclose(f);
        f = nullptr;
        if (loopFailed) break;

        while (!finalAckReceived) {
            if (cancelFlag != nullptr && *cancelFlag) {
                errCode = "cancel";
                loopFailed = true;
                break;
            }
            if (!DrainSenderAcks(sock, sentTotal, fileSize, &ackedTotal, &finalAckReceived,
                                 &lastAckTick, 50u, onProgress, userData, &bulkLog.acks, &errCode)) {
                loopFailed = true;
                break;
            }
            if (finalAckReceived) break;
            if (NetworkPeerGone(sock)) {
                errCode = "peer_gone";
                loopFailed = true;
                break;
            }
            if ((GetTickCount64() - lastAckTick) >= stallLimitMs) {
                Logf("republicmp  NETWORK: ACK-paced final confirmation timeout (%llu/%llu acked)", ackedTotal, fileSize);
                errCode = "ack_timeout";
                loopFailed = true;
                break;
            }
        }
        if (loopFailed) break;

        bulkLog.bytes = ackedTotal;
        ok = true;
        errCode = "none";
        Logf("republicmp  NETWORK: finished ACK-paced send [%s], %llu bytes", filePath, ackedTotal);
    } while (false);

    if (f != nullptr) fclose(f);
    LogNetBulkSummary(bulkLog, ok, errCode);
    return ok;
}

static bool SendReceiveProgressAck(SOCKET sock, unsigned long long receivedTotal,
                                   unsigned long long* lastAckSentBytes,
                                   ULONGLONG* lastAckSentTick, uint32_t* ackCount,
                                   const char** errCode)
{
    const uint64_t ackVal = static_cast<uint64_t>(receivedTotal);
    if (!NetworkSendExact(sock, &ackVal, sizeof(ackVal))) {
        if (errCode) *errCode = NetworkPeerGone(sock) ? "peer_gone" : "io_err";
        return false;
    }
    if (ackCount) ++(*ackCount);
    if (lastAckSentBytes) *lastAckSentBytes = receivedTotal;
    if (lastAckSentTick) *lastAckSentTick = GetTickCount64();
    return true;
}

static bool NetworkRecvSome(SOCKET sock, void* dst, size_t maxBytes, bool knownReadable,
                            size_t* outGot, volatile bool* cancelFlag)
{
    if (outGot) *outGot = 0;
    if (!dst || maxBytes == 0) return false;
    if (SteamP2P_IsSteamSocket(sock)) {
        if (!knownReadable) {
            for (;;) {
                if (cancelFlag != nullptr && *cancelFlag) return false;
                const int pr = SteamP2P_PollReadable(sock, 100u, 1u);
                if (pr > 0) break;
                if (pr < 0) return false;
            }
        }
        const int got = SteamP2P_RecvSome(sock, dst, maxBytes, cancelFlag);
        if (got <= 0) return false;
        if (outGot) *outGot = static_cast<size_t>(got);
        return true;
    }

    if (!knownReadable && cancelFlag != nullptr) {
        for (;;) {
            if (*cancelFlag) return false;
            const int pr = NetworkPollReadable(sock, 100);
            if (pr > 0) break;
            if (pr < 0) return false;
        }
    }
    const int chunk = recv(sock, static_cast<char*>(dst),
                           static_cast<int>(std::min<size_t>(maxBytes, static_cast<size_t>(INT_MAX))), 0);
    if (chunk == SOCKET_ERROR) {
        const int err = WSAGetLastError();
        if (err == WSAETIMEDOUT) {
            Logf("republicmp  NETWORK: TIMEOUT - recv() stalled (received 0 of %zu bytes)", maxBytes);
        } else {
            Logf("republicmp  NETWORK: recv() failed, WSAGetLastError=%d", err);
        }
        return false;
    }
    if (chunk == 0) {
        Logf("republicmp  NETWORK: connection closed early (received 0 of %zu bytes)", maxBytes);
        return false;
    }
    if (outGot) *outGot = static_cast<size_t>(chunk);
    return true;
}

bool NetworkReceiveFileAckPaced(SOCKET sock, const char* outFilePath,
                                NetworkProgressFn onProgress, void* userData,
                                volatile bool* cancelFlag)
{
    NetBulkTelemetry bulkLog = {};
    bulkLog.dir = "RECV";
    bulkLog.isSteam = SteamP2P_IsSteamSocket(sock);
    QueryPerformanceFrequency(&bulkLog.qpcFreq);
    QueryPerformanceCounter(&bulkLog.qpcStart);

    const char* errCode = "io_err";
    bool ok = false;

    do {
        ScopedSteamBulkMode bulkGuard(sock);
        unsigned long long fileSize = 0;
        FILE* f = nullptr;
        if (!RecvFileSizeHeaderAndOpenOut(sock, outFilePath, &fileSize, &f, cancelFlag, &errCode)) {
            break;
        }
        setvbuf(f, nullptr, _IOFBF, 256 * 1024);

        std::filesystem::path fp(outFilePath);
        auto removePartialFile = [&fp]() {
            std::error_code ec;
            std::filesystem::remove(fp, ec);
        };

        Logf("republicmp  NETWORK: ACK-paced receiving [%s], expecting %llu bytes...", outFilePath, fileSize);

        std::vector<char> buffer(262144u);
        const size_t chunkCap = (fileSize >= 262144ULL) ? buffer.size() : 65536u;
        unsigned long long receivedTotal = 0;
        unsigned long long lastAckSentBytes = 0;
        ULONGLONG lastAckSentTick = GetTickCount64();
        unsigned long long nextLogMark = 4ULL * 1024ULL * 1024ULL;
        static constexpr unsigned long long kAckStepBytes = 524288ULL;
        static constexpr ULONGLONG kAckStepMs = 150ULL;
        static constexpr DWORD kIdleAckPollMs = 40u;
        bool loopFailed = false;

        while (receivedTotal < fileSize) {
            if (cancelFlag != nullptr && *cancelFlag) {
                errCode = "cancel";
                loopFailed = true;
                break;
            }
            bool dataReady = false;
            if (receivedTotal > lastAckSentBytes) {
                int pr = NetworkPollReadableBytes(sock, 0u, 1u);
                if (pr == 0) {
                    pr = NetworkPollReadableBytes(sock, kIdleAckPollMs, 1u);
                }
                if (cancelFlag != nullptr && *cancelFlag) {
                    errCode = "cancel";
                    loopFailed = true;
                    break;
                }
                if (pr > 0) {
                    dataReady = true;
                } else if (pr == 0 && !SendReceiveProgressAck(sock, receivedTotal, &lastAckSentBytes,
                                                              &lastAckSentTick, &bulkLog.acks, &errCode)) {
                    loopFailed = true;
                    break;
                }
            }
            const size_t maxRead = static_cast<size_t>(std::min<unsigned long long>(chunkCap, fileSize - receivedTotal));
            size_t gotBytes = 0;
            if (!NetworkRecvSome(sock, buffer.data(), maxRead, dataReady, &gotBytes, cancelFlag) || gotBytes == 0) {
                Logf("republicmp  NETWORK: ACK-paced receive interrupted at %llu / %llu bytes", receivedTotal, fileSize);
                errCode = (cancelFlag != nullptr && *cancelFlag) ? "cancel"
                        : (NetworkPeerGone(sock) ? "peer_gone" : "io_err");
                loopFailed = true;
                break;
            }
            if (fwrite(buffer.data(), 1, gotBytes, f) != gotBytes) {
                Logf("republicmp  NETWORK: fwrite() failed during ACK-paced receive (disk full?)");
                errCode = "io_err";
                loopFailed = true;
                break;
            }
            receivedTotal += gotBytes;
            bulkLog.bytes = receivedTotal;
            ++bulkLog.chunks;
            if (receivedTotal >= nextLogMark || receivedTotal == fileSize) {
                Logf("republicmp  NETWORK: received %llu / %llu bytes (%llu%%)",
                     receivedTotal, fileSize, fileSize ? (receivedTotal * 100ULL) / fileSize : 100ULL);
                nextLogMark = receivedTotal + (4ULL * 1024ULL * 1024ULL);
            }
            if (onProgress) onProgress(receivedTotal, fileSize, userData);

            const ULONGLONG now = GetTickCount64();
            const bool needProgressAck = (receivedTotal - lastAckSentBytes) >= kAckStepBytes ||
                                         (now - lastAckSentTick) >= kAckStepMs;
            if (receivedTotal < fileSize && needProgressAck) {
                if (!SendReceiveProgressAck(sock, receivedTotal, &lastAckSentBytes,
                                            &lastAckSentTick, &bulkLog.acks, &errCode)) {
                    loopFailed = true;
                    break;
                }
            }
        }

        if (loopFailed) {
            fclose(f);
            removePartialFile();
            break;
        }

        if (fclose(f) != 0) {
            Logf("republicmp  NETWORK: fclose() failed flushing [%s] (disk full?)", outFilePath);
            removePartialFile();
            errCode = "io_err";
            break;
        }

        const uint64_t finalAck = static_cast<uint64_t>(fileSize);
        if (!NetworkSendExact(sock, &finalAck, sizeof(finalAck))) {
            removePartialFile();
            errCode = NetworkPeerGone(sock) ? "peer_gone" : "io_err";
            break;
        }
        ++bulkLog.acks;
        if (fileSize == 0 && onProgress) {
            onProgress(0, 0, userData);
        }
        ok = true;
        errCode = "none";
        Logf("republicmp  NETWORK: finished ACK-paced receive [%s], %llu bytes", outFilePath, receivedTotal);
    } while (false);

    LogNetBulkSummary(bulkLog, ok, errCode);
    return ok;
}

bool NetworkPeerGone(SOCKET sock)
{
    if (sock == INVALID_SOCKET) return true;
    if (SteamP2P_IsSteamSocket(sock)) return SteamP2P_PeerGone(sock);
    fd_set readSet;
    FD_ZERO(&readSet);
    FD_SET(sock, &readSet);
    timeval zero = { 0, 0 };
    int r = select(0, &readSet, nullptr, nullptr, &zero);
    if (r == SOCKET_ERROR) return true;
    if (r == 0) return false; // nothing pending - still up
    // Readable: data (peer alive), or EOF / reset / keepalive failure. The
    // socket is readable, so this peek does not block.
    char b;
    int n = recv(sock, &b, 1, MSG_PEEK);
    if (n > 0) return false;
    if (n == 0) Logf("republicmp  NETWORK: the peer closed the connection");
    else Logf("republicmp  NETWORK: connection lost, WSAGetLastError=%d", WSAGetLastError());
    return true;
}

int NetworkPollReadable(SOCKET sock, DWORD timeoutMs)
{
    if (sock == INVALID_SOCKET) return -1;
    if (SteamP2P_IsSteamSocket(sock)) return 1;
    fd_set readSet;
    FD_ZERO(&readSet);
    FD_SET(sock, &readSet);
    timeval tv = {};
    tv.tv_sec = static_cast<long>(timeoutMs / 1000u);
    tv.tv_usec = static_cast<long>((timeoutMs % 1000u) * 1000u);
    int r = select(0, &readSet, nullptr, nullptr, &tv);
    if (r == SOCKET_ERROR) return -1;
    return (r > 0 && FD_ISSET(sock, &readSet)) ? 1 : 0;
}

int NetworkPollReadableBytes(SOCKET sock, DWORD timeoutMs, size_t minBytes)
{
    if (sock == INVALID_SOCKET) return -1;
    if (SteamP2P_IsSteamSocket(sock)) return SteamP2P_PollReadable(sock, timeoutMs, minBytes);

    const size_t wantBytes = (minBytes > 0) ? minBytes : 1u;
    const ULONGLONG start = GetTickCount64();
    for (;;) {
        const ULONGLONG elapsed = GetTickCount64() - start;
        const DWORD remainingMs = (timeoutMs == 0 || elapsed >= timeoutMs)
                                  ? 0u
                                  : static_cast<DWORD>(timeoutMs - elapsed);
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(sock, &readSet);
        timeval tv = {};
        tv.tv_sec = static_cast<long>(remainingMs / 1000u);
        tv.tv_usec = static_cast<long>((remainingMs % 1000u) * 1000u);
        const int r = select(0, &readSet, nullptr, nullptr, &tv);
        if (r == SOCKET_ERROR) return -1;
        if (r > 0 && FD_ISSET(sock, &readSet)) {
            u_long avail = 0;
            if (ioctlsocket(sock, FIONREAD, &avail) != 0) return -1;
            if (static_cast<size_t>(avail) >= wantBytes) return 1;
            if (avail == 0) {
                char peekByte = 0;
                const int pk = recv(sock, &peekByte, 1, MSG_PEEK);
                if (pk <= 0) return -1;
                if (wantBytes <= 1u) return 1;
            }
        }
        if (timeoutMs == 0 || (GetTickCount64() - start) >= timeoutMs) return 0;
        Sleep(1);
    }
}

void NetworkDrainReadable(SOCKET sock, size_t maxBytes)
{
    if (sock == INVALID_SOCKET || SteamP2P_IsSteamSocket(sock)) return;
    char buf[1024];
    size_t drained = 0;
    while (drained < maxBytes) {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(sock, &readSet);
        timeval zero = { 0, 0 };
        int r = select(0, &readSet, nullptr, nullptr, &zero);
        if (r <= 0 || !FD_ISSET(sock, &readSet)) break;
        int n = recv(sock, buf, sizeof(buf), 0);
        if (n <= 0) break;
        drained += static_cast<size_t>(n);
    }
}

void NetworkShutdownSocket(SOCKET sock, int how)
{
    if (sock == INVALID_SOCKET) return;
    if (SteamP2P_IsSteamSocket(sock)) {
        SteamP2P_ShutdownSocket(sock);
        return;
    }
    shutdown(sock, how);
    // On Windows 11 AFD, shutdown() alone may not unblock a pending recv() on a
    // loopback socket whose peer listener has not called accept() yet.
    CancelIoEx(reinterpret_cast<HANDLE>(sock), nullptr);
}

void NetworkCloseSocket(SOCKET sock)
{
    if (sock == INVALID_SOCKET) return;
    if (SteamP2P_IsSteamSocket(sock)) {
        SteamP2P_CloseSocket(sock);
        return;
    }
    closesocket(sock);
}

void NetworkGetPeerName(SOCKET sock, char* out, size_t outSize)
{
    if (!out || outSize == 0) return;
    out[0] = 0;
    if (sock == INVALID_SOCKET) return;
    if (SteamP2P_IsSteamSocket(sock)) {
        SteamP2P_GetPeerName(sock, out, outSize);
        return;
    }
    sockaddr_in addr = {};
    int len = sizeof(addr);
    if (getpeername(sock, (sockaddr*)&addr, &len) == 0)
        inet_ntop(AF_INET, &addr.sin_addr, out, outSize);
}

bool NetworkFormatSocketDiag(SOCKET sock, char* out, size_t outCap)
{
    if (!out || outCap == 0) return false;
    out[0] = '\0';
    if (sock == INVALID_SOCKET) {
        _snprintf_s(out, outCap, _TRUNCATE, "mode=none");
        return false;
    }
    if (SteamP2P_IsSteamSocket(sock)) {
        if (SteamP2P_FormatSocketDiag(sock, out, outCap)) return true;
        _snprintf_s(out, outCap, _TRUNCATE, "mode=none");
        return false;
    }
    char peer[64] = {};
    NetworkGetPeerName(sock, peer, sizeof(peer));
    if (peer[0] == '\0') {
        strncpy_s(peer, sizeof(peer), "unknown", _TRUNCATE);
    }
    int soErr = 0;
    int errLen = static_cast<int>(sizeof(soErr));
    if (getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &errLen) != 0) {
        soErr = WSAGetLastError();
    }
    _snprintf_s(out, outCap, _TRUNCATE, "mode=tcp peer=%s soErr=%d", peer, soErr);
    return true;
}

