// SPDX-License-Identifier: GPL-3.0-only
// LAN discovery, Steam-free session & ModSync, LAN UI, and LAN E2E test suites (#56-#59).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include "test_harness.h"
#include "../transport/network.h"
#include "../transport/steam_gns_abi.h"
#include "../lockstep/lockstep_net.h"
#include "../session/coop_plugin_sync.h"
#include "../ui/native_menu.h"
#include "../third_party/miniz/miniz.h"
#include <deque>
#include <limits>
#include <mutex>
#include <regex>

#include "lan_m1_tests.cpp"
#include "lan_m2_tests.cpp"
#include "lan_m3_tests.cpp"
#define REPUBLICMP_E2E_EXTERNAL_INCLUDES 1
#include "lan_e2e_tests.cpp"

bool Test_LanDiscoveryDirectSmoke_M1()
{
    if (!H) { TsmBind(&g_mockHost); }
    LanDiscovery_Bind(&g_mockHost);
    LanDiscovery_Init();
    (void)LanDiscovery_GetLocalAdapters(false);
    (void)LanDiscovery_GetLocalDisplayName();
    (void)LanDiscovery_ClassifyAdapter(6, "Ethernet", "Realtek", "192.168.1.10", nullptr);
    char m[16] = {};
    char b[16] = {};
    TEST_CHECK(LanDiscovery_ComputeBroadcast("192.168.1.10", 24, m, sizeof(m), b, sizeof(b)));
    LanProbePacket probe = {};
    probe.protocol = REPUBLICMP_PROTOCOL;
    uint8_t pbuf[32] = {};
    size_t plen = LanDiscovery_SerializeProbe(probe, pbuf, sizeof(pbuf));
    TEST_CHECK(plen == sizeof(LanProbePacket));
    TEST_CHECK(LanDiscovery_ParseProbe(pbuf, plen, &probe));
    LanAnnouncePacket ann = {};
    ann.protocol = REPUBLICMP_PROTOCOL;
    ann.tcpPort = 5556u;
    ann.serverGuid = 1ULL;
    ann.open = 1u;
    uint8_t abuf[256] = {};
    size_t alen = LanDiscovery_SerializeAnnounce(ann, abuf, sizeof(abuf));
    TEST_CHECK(alen == sizeof(LanAnnouncePacket));
    TEST_CHECK(LanDiscovery_ParseAnnounce(abuf, alen, &ann));
    std::vector<LanHostEntry> hosts;
    TEST_CHECK(LanDiscovery_UpsertHost(hosts, ann, "192.168.1.10", 1000ULL));
    LanDiscovery_PruneExpired(hosts, 6000ULL, LAN_DISCOVERY_TTL_MS);
    TEST_CHECK(hosts.empty());
    LanDiscovery_SetPortForTest(0);
    LanDiscovery_SetSelfPidOverrideForTest(0, false);
    LanDiscovery_SetHosting(false, 0, 0, nullptr, nullptr);
    LanDiscovery_UpdateHostingMode(0);
    LanDiscovery_StartScan();
    LanDiscovery_ProbeNow();
    (void)LanDiscovery_GetHosts();
    LanDiscovery_StopScan();
    LanDiscovery_Shutdown();
    char norm[64] = {};
    uint16_t p = 0;
    TEST_CHECK(NetworkNormalizeTargetAddress(" 127.0.0.1:5556 ", norm, sizeof(norm), &p));
    return Test_LanDiscoveryAndAddressNormalization_M1();
}

bool Test_SteamFreeSessionAndModSyncDirectSmoke_M2()
{
    TEST_CHECK(!SteamP2P_IsLoggedOn());
    TEST_CHECK(!SteamP2P_IsAvailable());
    TEST_CHECK(SteamP2P_GetLocalPersonaNameCopy().empty());
    TEST_CHECK(SteamP2P_ParseTargetSteamId("steam:76561197960265728") == 76561197960265728ULL);
    TEST_CHECK(SaveSync_DetectDualTestbedInputs("HOST", nullptr, nullptr));
    char disp[64] = {};
    bool isStm = false;
    SaveSync_FormatDisplayTarget("127.0.0.1", 5556u, disp, sizeof(disp), &isStm);
    TEST_CHECK(!isStm && strcmp(disp, "127.0.0.1:5556") == 0);
    TEST_CHECK(DiagLog_IsSafeRemoteLogFileName("tesmioloader.log"));
    TEST_CHECK(!ModSync_IsSteamUgcOnline());
    ModSync_TickMainThread();
    char modBuf[MAX_PATH] = {};
    TEST_CHECK(!ModSync_FindLocalModFolder(0, modBuf, sizeof(modBuf)));
    TEST_CHECK(!ModSync_FindLocalModFolderAtRoot(0, nullptr, false, modBuf, sizeof(modBuf)));
    (void)ModSync_GetLastOfflineWarning();
    SaveSync_SetTcpPortForTest(0);
    LockstepNet_SetPortForTest(0);
    return Test_SteamFreeSessionAndModSync_M2();
}

bool Test_LanUiBrowserHostIpAndToastsDirectSmoke_M3()
{
    TEST_CHECK(!UiCommon_CopyTextToClipboard(""));
    std::string clipTmp;
    (void)clipTmp;
    char normBuf[64] = {};
    TEST_CHECK(UiCommon_NormalizeClipboardJoinAddress(" 127.0.0.1 ", normBuf, sizeof(normBuf)));
    TEST_CHECK(UiCommon_NormalizeToastColorKind(99) == 5);
    std::vector<LanAdapterInfo> ads;
    TEST_CHECK(UiCommon_SelectPrimaryAdapter(ads) == nullptr);
    UiCommon_RefreshLocalAdaptersCache();
    (void)UiCommon_GetCachedLocalAdapters(false);
    (void)UiCommon_AdapterKindTag(LanAdapterKind::Ethernet, "Ethernet", "192.168.1.10", false);
    (void)UiCommon_FormatHostEndpoint("127.0.0.1", 5556);
    (void)UiCommon_FormatCopyableHostIp("127.0.0.1", 5556);
    LanAdapterInfo dummyAd = {};
    strncpy_s(dummyAd.ip, "192.168.1.10", _TRUNCATE);
    dummyAd.kind = LanAdapterKind::Ethernet;
    (void)UiCommon_FormatAdapterLine(dummyAd, 5556);
    const UiHostAddressView hv = UiCommon_BuildHostAddressView(ads, 5556);
    (void)UiCommon_FormatHostTransportSummary(hv.primaryEndpoint.c_str(), false, 0, false);
    TwoStates_AddToastAtTickForTest("smoke", 0, GetTickCount64());
    TwoStates_ClearToastsForTest();
    TEST_CHECK(TwoStates_GetToastCountForTest() == 0);
    (void)Lang_CopyIpLabel();
    (void)Lang_CopyIpLabelW();
    (void)Lang_CopiedLabel();
    (void)Lang_CopiedLabelW();
    (void)Lang_RefreshIpLabel();
    (void)Lang_SteamOfflineLabel();
    (void)Lang_SteamOfflineLabelW();
    (void)Lang_CopySteamCodeLabel();
    (void)Lang_CopySteamCodeLabelW();
    (void)NativeMenu_Utf8ToWideSafe("Host");
    (void)NativeMenu_TruncateLabel(L"Host", NATIVE_JOIN_MAX_LABEL_CHARS);
    LanHostEntry dummyHost = {};
    strncpy_s(dummyHost.connectIp, "127.0.0.1", _TRUNCATE);
    dummyHost.protocolMatch = true;
    (void)NativeMenu_FormatLanHostLabel(dummyHost);
    TEST_CHECK(NativeMenu_FormatConnectTarget(dummyHost, normBuf, sizeof(normBuf)));
    TEST_CHECK(NativeMenu_IsLanHostVersionCompatible(dummyHost, REPUBLICMP_VERSION, 0u));
    (void)NativeMenu_SelectSidebarExtraAdapters(ads, 2);
    std::vector<LanHostEntry> lh;
    std::vector<NativeMenuFriendInfo> sf;
    const auto planned = NativeMenu_PlanJoinEntries(false, lh, false, sf, "127.0.0.1", true);
    JoinPlanEntry sel = {};
    TEST_CHECK(NativeMenu_ResolveJoinClick(planned, 0, &sel));
    return Test_LanUiBrowserHostIpAndToasts_M3();
}

bool Test_LanE2eSuite_M4()
{
    if (!H) { TsmBind(&g_mockHost); }
    char why[128] = {};
    (void)SaveSync_ExchangeCustomHelloOverSocketForTest(
        static_cast<uintptr_t>(INVALID_SOCKET), false, "RPMPSES", REPUBLICMP_PROTOCOL,
        REPUBLICMP_VERSION, 0u, why, sizeof(why));
    (void)SaveSync_ExchangeHandshakeOverSocketForTest(
        static_cast<uintptr_t>(INVALID_SOCKET), false, "", true, "", why, sizeof(why));
    SaveSync_SetTcpPortForTest(0);
    LockstepNet_SetPortForTest(0);
    return RunLanE2eTestSuite() == 0;
}

namespace {

struct ScopedWinSocket {
    SOCKET s = INVALID_SOCKET;
    ~ScopedWinSocket()
    {
        if (s != INVALID_SOCKET) {
            closesocket(s);
            s = INVALID_SOCKET;
        }
    }
};

struct ScopedSteamTestSocket {
    SOCKET s = INVALID_SOCKET;
    ~ScopedSteamTestSocket()
    {
        if (s != INVALID_SOCKET) {
            SteamP2P_CloseSocket(s);
            s = INVALID_SOCKET;
        }
    }
};

static bool QueryTcpNoDelayEnabled(SOCKET sock)
{
    if (sock == INVALID_SOCKET) return false;
    BOOL val = FALSE;
    int len = static_cast<int>(sizeof(val));
    if (getsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&val), &len) == SOCKET_ERROR) {
        return false;
    }
    return val != 0;
}

static unsigned short ReserveEphemeralLoopbackPort()
{
    ScopedWinSocket probe;
    probe.s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (probe.s == INVALID_SOCKET) return 0;
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(probe.s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        return 0;
    }
    int addrLen = static_cast<int>(sizeof(addr));
    if (getsockname(probe.s, reinterpret_cast<sockaddr*>(&addr), &addrLen) == SOCKET_ERROR) {
        return 0;
    }
    return ntohs(addr.sin_port);
}

static bool TestTcpNoDelayOnLoopback()
{
    TEST_CHECK(NetworkInit());

    // Guard checks: INVALID_SOCKET and Steam virtual sockets must no-op cleanly.
    NetworkEnableNoDelay(INVALID_SOCKET);
    NetworkEnableNoDelay(static_cast<SOCKET>(0x53544D0000000000ULL));

    // Part 1: Direct OS ephemeral listener + NetworkConnect -> TCP_NODELAY enabled.
    ScopedWinSocket ephemListen;
    ephemListen.s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    TEST_CHECK(ephemListen.s != INVALID_SOCKET);
    sockaddr_in ephemAddr = {};
    ephemAddr.sin_family = AF_INET;
    ephemAddr.sin_port = 0;
    ephemAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    TEST_CHECK(bind(ephemListen.s, reinterpret_cast<const sockaddr*>(&ephemAddr), sizeof(ephemAddr)) != SOCKET_ERROR);
    TEST_CHECK(listen(ephemListen.s, 1) != SOCKET_ERROR);
    int ephemLen = static_cast<int>(sizeof(ephemAddr));
    TEST_CHECK(getsockname(ephemListen.s, reinterpret_cast<sockaddr*>(&ephemAddr), &ephemLen) != SOCKET_ERROR);
    const unsigned short ephemPort = ntohs(ephemAddr.sin_port);
    TEST_CHECK(ephemPort != 0);

    ScopedWinSocket directConn;
    directConn.s = NetworkConnect("127.0.0.1", ephemPort, 2000, 2000);
    TEST_CHECK(directConn.s != INVALID_SOCKET);
    TEST_CHECK(QueryTcpNoDelayEnabled(directConn.s));

    ScopedWinSocket directAccepted;
    directAccepted.s = accept(ephemListen.s, nullptr, nullptr);
    TEST_CHECK(directAccepted.s != INVALID_SOCKET);

    // Part 2: NetworkHostAcceptOne + NetworkConnect -> TCP_NODELAY on BOTH sockets.
    ScopedWinSocket acceptedSock;
    ScopedWinSocket clientSock;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const unsigned short hostPort = ReserveEphemeralLoopbackPort();
        TEST_CHECK(hostPort != 0);

        volatile bool cancelAccept = false;
        acceptedSock.s = INVALID_SOCKET;
        clientSock.s = INVALID_SOCKET;
        std::thread acceptThread([&]() {
            acceptedSock.s = NetworkHostAcceptOne(hostPort, 3000, 2000, &cancelAccept);
        });

        const ULONGLONG deadline = GetTickCount64() + 1500ULL;
        while (clientSock.s == INVALID_SOCKET && GetTickCount64() < deadline) {
            clientSock.s = NetworkConnect("127.0.0.1", hostPort, 250, 2000);
            if (clientSock.s == INVALID_SOCKET) {
                Sleep(15);
            }
        }
        if (clientSock.s == INVALID_SOCKET) {
            cancelAccept = true;
        }
        acceptThread.join();
        if (clientSock.s != INVALID_SOCKET && acceptedSock.s != INVALID_SOCKET) {
            break;
        }
        if (clientSock.s != INVALID_SOCKET) { closesocket(clientSock.s); clientSock.s = INVALID_SOCKET; }
        if (acceptedSock.s != INVALID_SOCKET) { closesocket(acceptedSock.s); acceptedSock.s = INVALID_SOCKET; }
        Sleep(15);
    }

    TEST_CHECK(clientSock.s != INVALID_SOCKET);
    TEST_CHECK(acceptedSock.s != INVALID_SOCKET);
    TEST_CHECK(QueryTcpNoDelayEnabled(clientSock.s));
    TEST_CHECK(QueryTcpNoDelayEnabled(acceptedSock.s));
    return true;
}

static void FillPattern(std::vector<uint8_t>& out, size_t len, uint32_t seed)
{
    out.resize(len);
    for (size_t i = 0; i < len; ++i) {
        out[i] = static_cast<uint8_t>(((i + seed) * 37u) ^ 0x5Au);
    }
}

static bool TestSteamP2PRingBufferWrapGrowAndCap()
{
    static constexpr uint64_t kPeerId = 76561198000000101ULL;
    static constexpr unsigned short kPort = 5560;
    static constexpr uint32_t kConnId = 0x11223344U;
    static constexpr uint8_t kFrameData = 3;

    ScopedSteamTestSocket sock;
    sock.s = SteamP2P_CreateTestSocketForTest(kPeerId, kPort, kConnId, 2000, true);
    TEST_CHECK(sock.s != INVALID_SOCKET);

    size_t sz = 0, cap = 0, head = 0;
    TEST_CHECK(SteamP2P_GetSlotBufferStatsForTest(sock.s, &sz, &cap, &head));
    TEST_CHECK(sz == 0 && cap == 0 && head == 0);

    // 1. Initial push (3000 B -> 4096 B initial power-of-2 capacity).
    std::vector<uint8_t> chunk1;
    FillPattern(chunk1, 3000, 1);
    SteamP2P_InjectTestFrameForTest(kPeerId, kFrameData, kPort, kConnId, chunk1.data(), 3000u);
    TEST_CHECK(SteamP2P_GetSlotBufferStatsForTest(sock.s, &sz, &cap, &head));
    TEST_CHECK(sz == 3000u && cap == 4096u && head == 0u);

    // 2. Pop 2000 B -> advances head to 2000 within 4096 B ring.
    std::vector<uint8_t> out2000(2000);
    TEST_CHECK(SteamP2P_RecvExact(sock.s, out2000.data(), 2000u));
    TEST_CHECK(memcmp(out2000.data(), chunk1.data(), 2000u) == 0);
    TEST_CHECK(SteamP2P_GetSlotBufferStatsForTest(sock.s, &sz, &cap, &head));
    TEST_CHECK(sz == 1000u && cap == 4096u && head == 2000u);

    // 3. Push 2500 B -> wraps around 4096 B end-to-start boundary while staying at cap=4096.
    std::vector<uint8_t> chunk2;
    FillPattern(chunk2, 2500, 3001);
    SteamP2P_InjectTestFrameForTest(kPeerId, kFrameData, kPort, kConnId, chunk2.data(), 2500u);
    TEST_CHECK(SteamP2P_GetSlotBufferStatsForTest(sock.s, &sz, &cap, &head));
    TEST_CHECK(sz == 3500u && cap == 4096u && head == 2000u);

    // 4. Push 2000 B while wrapped -> must double to 8192 B and linearize (head == 0).
    std::vector<uint8_t> chunk3;
    FillPattern(chunk3, 2000, 7001);
    SteamP2P_InjectTestFrameForTest(kPeerId, kFrameData, kPort, kConnId, chunk3.data(), 2000u);
    TEST_CHECK(SteamP2P_GetSlotBufferStatsForTest(sock.s, &sz, &cap, &head));
    TEST_CHECK(sz == 5500u && cap == 8192u && head == 0u);

    std::vector<uint8_t> drained(5500);
    TEST_CHECK(SteamP2P_RecvExact(sock.s, drained.data(), 5500u));
    TEST_CHECK(memcmp(drained.data(), chunk1.data() + 2000u, 1000u) == 0);
    TEST_CHECK(memcmp(drained.data() + 1000u, chunk2.data(), 2500u) == 0);
    TEST_CHECK(memcmp(drained.data() + 3500u, chunk3.data(), 2000u) == 0);
    TEST_CHECK(SteamP2P_GetSlotBufferStatsForTest(sock.s, &sz, &cap, &head));
    TEST_CHECK(sz == 0u && head == 0u);

    // 5. Fill to 16 MB cap and confirm overflow rejection + FIN handling.
    std::vector<uint8_t> oneMb;
    FillPattern(oneMb, 1024u * 1024u, 99);
    for (int i = 0; i < 16; ++i) {
        SteamP2P_InjectTestFrameForTest(kPeerId, kFrameData, kPort, kConnId,
                                        oneMb.data(), static_cast<uint32_t>(oneMb.size()));
    }
    TEST_CHECK(SteamP2P_GetSlotBufferStatsForTest(sock.s, &sz, &cap, &head));
    TEST_CHECK(sz == 16u * 1024u * 1024u && cap == 16u * 1024u * 1024u);
    TEST_CHECK(!SteamP2P_PeerGone(sock.s));

    const uint8_t overflowByte = 0x7Fu;
    SteamP2P_InjectTestFrameForTest(kPeerId, kFrameData, kPort, kConnId, &overflowByte, 1u);
    TEST_CHECK(SteamP2P_GetSlotBufferStatsForTest(sock.s, &sz, &cap, &head));
    TEST_CHECK(sz == 16u * 1024u * 1024u);

    std::vector<uint8_t> recvOneMb(1024u * 1024u);
    for (int i = 0; i < 16; ++i) {
        TEST_CHECK(SteamP2P_RecvExact(sock.s, recvOneMb.data(), recvOneMb.size()));
        TEST_CHECK(memcmp(recvOneMb.data(), oneMb.data(), oneMb.size()) == 0);
    }
    TEST_CHECK(SteamP2P_PeerGone(sock.s));
    TEST_CHECK(SteamP2P_PollReadable(sock.s, 0, 1) == -1);

    // 6. CloseSocket frees backing buffer and marks slot closed.
    const SOCKET rawSock = sock.s;
    SteamP2P_CloseSocket(rawSock);
    sock.s = INVALID_SOCKET;
    TEST_CHECK(!SteamP2P_GetSlotBufferStatsForTest(rawSock, &sz, &cap, &head));
    TEST_CHECK(sz == 0u && cap == 0u && head == 0u);
    return true;
}

static bool TestSteamP2PScratchBufferReuse()
{
    static constexpr uint64_t kPeerId = 76561198000000202ULL;
    static constexpr unsigned short kPort = 5556;
    static constexpr uint32_t kConnId = 0x55667788U;

    ScopedSteamTestSocket sock;
    sock.s = SteamP2P_CreateTestSocketForTest(kPeerId, kPort, kConnId, 2000, true);
    TEST_CHECK(sock.s != INVALID_SOCKET);

    std::vector<uint8_t> largePayload;
    FillPattern(largePayload, 65536u, 17);
    const void* sendPtr1 = nullptr;
    const void* recvPtr1 = nullptr;
    size_t sendCap1 = 0;
    size_t recvCap1 = 0;
    TEST_CHECK(SteamP2P_TestScratchAndDispatchForTest(
        sock.s, largePayload.data(), static_cast<uint32_t>(largePayload.size()),
        2000000u, &sendPtr1, &sendCap1, &recvPtr1, &recvCap1));
    TEST_CHECK(sendPtr1 != nullptr && recvPtr1 != nullptr);
    TEST_CHECK(sendCap1 >= largePayload.size() && recvCap1 >= largePayload.size());

    std::vector<uint8_t> recvLarge(65536u);
    TEST_CHECK(SteamP2P_RecvExact(sock.s, recvLarge.data(), recvLarge.size()));
    TEST_CHECK(memcmp(recvLarge.data(), largePayload.data(), largePayload.size()) == 0);

    std::vector<uint8_t> smallPayload;
    FillPattern(smallPayload, 128u, 33);
    const void* sendPtr2 = nullptr;
    const void* recvPtr2 = nullptr;
    size_t sendCap2 = 0;
    size_t recvCap2 = 0;
    TEST_CHECK(SteamP2P_TestScratchAndDispatchForTest(
        sock.s, smallPayload.data(), static_cast<uint32_t>(smallPayload.size()),
        0u, &sendPtr2, &sendCap2, &recvPtr2, &recvCap2));
    TEST_CHECK(sendPtr2 == sendPtr1 && sendCap2 == sendCap1);
    TEST_CHECK(recvPtr2 == recvPtr1 && recvCap2 == recvCap1);

    std::vector<uint8_t> recvSmall(128u);
    TEST_CHECK(SteamP2P_RecvExact(sock.s, recvSmall.data(), recvSmall.size()));
    TEST_CHECK(memcmp(recvSmall.data(), smallPayload.data(), smallPayload.size()) == 0);
    return true;
}

static double QpcElapsedMs(LARGE_INTEGER start, LARGE_INTEGER end, LARGE_INTEGER freq)
{
    return (static_cast<double>(end.QuadPart - start.QuadPart) * 1000.0) /
           static_cast<double>(freq.QuadPart);
}

static bool TestSteamP2PCondVarWakeup()
{
    static constexpr uint64_t kPeerId = 76561198000000303ULL;
    static constexpr unsigned short kPort = 5560;
    static constexpr uint32_t kConnId = 0x99AABBCCU;
    static constexpr uint8_t kFrameData = 3;
    static constexpr uint8_t kFrameFin = 4;

    LARGE_INTEGER freq = {};
    TEST_CHECK(QueryPerformanceFrequency(&freq) != 0 && freq.QuadPart > 0);

    // Case A: PollReadable(timeoutMs=1500, minBytes=8) wakes early when DATA arrives.
    ScopedSteamTestSocket sock;
    sock.s = SteamP2P_CreateTestSocketForTest(kPeerId, kPort, kConnId, 2000, true);
    TEST_CHECK(sock.s != INVALID_SOCKET);

    std::atomic<bool> waiterReady{false};
    LARGE_INTEGER injectQpc = {};
    const uint8_t msg8[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    std::thread prodPoll([&]() {
        while (!waiterReady.load()) {
            Sleep(1);
        }
        Sleep(20);
        QueryPerformanceCounter(&injectQpc);
        SteamP2P_InjectTestFrameForTest(kPeerId, kFrameData, kPort, kConnId, msg8, 8u);
    });

    LARGE_INTEGER startPoll = {};
    QueryPerformanceCounter(&startPoll);
    waiterReady.store(true);
    const int pollRes = SteamP2P_PollReadable(sock.s, 1500u, 8u);
    LARGE_INTEGER endPoll = {};
    QueryPerformanceCounter(&endPoll);
    prodPoll.join();

    TEST_CHECK(pollRes == 1);
    TEST_CHECK(QpcElapsedMs(startPoll, endPoll, freq) < 500.0);
    TEST_CHECK(QpcElapsedMs(injectQpc, endPoll, freq) < 50.0);

    uint8_t out8[8] = {};
    TEST_CHECK(SteamP2P_RecvExact(sock.s, out8, 8u));
    TEST_CHECK(memcmp(out8, msg8, 8u) == 0);

    // Case B: RecvExact wakes early on DATA and terminates promptly on FIN.
    std::atomic<bool> recvReady{false};
    const uint8_t msg16[16] = {
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F
    };
    std::thread prodRecv([&]() {
        while (!recvReady.load()) {
            Sleep(1);
        }
        Sleep(20);
        SteamP2P_InjectTestFrameForTest(kPeerId, kFrameData, kPort, kConnId, msg16, 16u);
        Sleep(20);
        SteamP2P_InjectTestFrameForTest(kPeerId, kFrameFin, kPort, kConnId, nullptr, 0u);
    });

    LARGE_INTEGER startRecv = {};
    QueryPerformanceCounter(&startRecv);
    recvReady.store(true);
    uint8_t out16[16] = {};
    const bool ok16 = SteamP2P_RecvExact(sock.s, out16, 16u);
    uint8_t extra = 0;
    const bool okEof = SteamP2P_RecvExact(sock.s, &extra, 1u);
    LARGE_INTEGER endRecv = {};
    QueryPerformanceCounter(&endRecv);
    prodRecv.join();

    TEST_CHECK(ok16);
    TEST_CHECK(memcmp(out16, msg16, 16u) == 0);
    TEST_CHECK(!okEof);
    TEST_CHECK(QpcElapsedMs(startRecv, endRecv, freq) < 500.0);

    // Case C: ShutdownSocket wakes blocked PollReadable immediately with -1.
    ScopedSteamTestSocket sockShut;
    sockShut.s = SteamP2P_CreateTestSocketForTest(kPeerId + 1ULL, kPort, kConnId + 1U, 2000, true);
    TEST_CHECK(sockShut.s != INVALID_SOCKET);
    std::atomic<bool> shutReady{false};
    std::thread prodShut([&]() {
        while (!shutReady.load()) {
            Sleep(1);
        }
        Sleep(20);
        SteamP2P_ShutdownSocket(sockShut.s);
    });
    LARGE_INTEGER startShut = {};
    QueryPerformanceCounter(&startShut);
    shutReady.store(true);
    const int shutRes = SteamP2P_PollReadable(sockShut.s, 1500u, 1u);
    LARGE_INTEGER endShut = {};
    QueryPerformanceCounter(&endShut);
    prodShut.join();

    TEST_CHECK(shutRes == -1);
    TEST_CHECK(QpcElapsedMs(startShut, endShut, freq) < 500.0);
    return true;
}

static bool TestSteamP2PAbaSlotReuseRace()
{
    static constexpr uint64_t kPeer0 = 76561198000000401ULL;
    static constexpr uint64_t kPeerNew = 76561198000000402ULL;
    static constexpr unsigned short kPort = 5560;
    static constexpr uint32_t kConnBase0 = 0x10000000U;
    static constexpr uint32_t kConnBaseNew = 0x20000000U;
    static constexpr uint8_t kFrameData = 3;
    static const uint8_t kNewPayload[4] = { 'N', 'E', 'W', '!' };

    for (uint32_t iter = 0; iter < 50u; ++iter) {
        const SOCKET sock0 = SteamP2P_CreateTestSocketForTest(
            kPeer0, kPort, kConnBase0 + iter, 1500u, true);
        TEST_CHECK(sock0 != INVALID_SOCKET);

        std::atomic<int> readersReady{0};
        bool recvOk = true;
        uint8_t stolenBuf[4] = {};
        std::thread readerRecv([&]() {
            readersReady.fetch_add(1);
            recvOk = SteamP2P_RecvExact(sock0, stolenBuf, sizeof(stolenBuf));
        });

        int pollRes = 99;
        std::thread readerPoll([&]() {
            readersReady.fetch_add(1);
            pollRes = SteamP2P_PollReadable(sock0, 1500u, 4u);
        });

        while (readersReady.load() < 2) {
            Sleep(1);
        }
        Sleep(2);

        SteamP2P_CloseSocket(sock0);
        ScopedSteamTestSocket sockNew;
        sockNew.s = SteamP2P_CreateTestSocketForTest(
            kPeerNew, kPort, kConnBaseNew + iter, 1500u, true);
        TEST_CHECK(sockNew.s != INVALID_SOCKET);
        TEST_CHECK(sockNew.s != sock0);
        SteamP2P_InjectTestFrameForTest(
            kPeerNew, kFrameData, kPort, kConnBaseNew + iter,
            kNewPayload, static_cast<uint32_t>(sizeof(kNewPayload)));

        readerRecv.join();
        readerPoll.join();
        TEST_CHECK(!recvOk);
        TEST_CHECK(pollRes == -1);

        // Stale operations on sock0 must be strict no-ops against sockNew.
        SteamP2P_ShutdownSocket(sock0);
        SteamP2P_CloseSocket(sock0);
        TEST_CHECK(!SteamP2P_PeerGone(sockNew.s));
        size_t sz = 1, cap = 1, head = 1;
        TEST_CHECK(!SteamP2P_GetSlotBufferStatsForTest(sock0, &sz, &cap, &head));
        TEST_CHECK(sz == 0u && cap == 0u && head == 0u);

        TEST_CHECK(SteamP2P_PollReadable(sockNew.s, 0u, 4u) == 1);
        uint8_t newOut[4] = {};
        TEST_CHECK(SteamP2P_RecvExact(sockNew.s, newOut, sizeof(newOut)));
        TEST_CHECK(memcmp(newOut, kNewPayload, sizeof(kNewPayload)) == 0);
    }

    // SteamP2P_RecvSome returns immediately on partial chunk (< maxBytes) and chunks oversized buffers cleanly
    {
        ScopedSteamTestSocket someSock;
        someSock.s = SteamP2P_CreateTestSocketForTest(0x7656119800000123ULL, kPort, 0x9900u, 1500u, true);
        TEST_CHECK(someSock.s != INVALID_SOCKET);
        std::vector<uint8_t> part(100u, 0u);
        for (size_t i = 0; i < part.size(); ++i) part[i] = static_cast<uint8_t>(i + 1u);
        SteamP2P_InjectTestFrameForTest(0x7656119800000123ULL, kFrameData, kPort, 0x9900u,
                                        part.data(), 64u);
        std::vector<uint8_t> rx(256u, 0u);
        const int got1 = SteamP2P_RecvSome(someSock.s, rx.data(), 4096u);
        TEST_CHECK(got1 == 64);
        TEST_CHECK(memcmp(rx.data(), part.data(), 64u) == 0);

        SteamP2P_InjectTestFrameForTest(0x7656119800000123ULL, kFrameData, kPort, 0x9900u,
                                        part.data(), 100u);
        const int got2 = SteamP2P_RecvSome(someSock.s, rx.data(), 40u);
        const int got3 = SteamP2P_RecvSome(someSock.s, rx.data() + 40u, 128u);
        TEST_CHECK(got2 == 40 && got3 == 60);
        TEST_CHECK(memcmp(rx.data(), part.data(), 100u) == 0);
    }
    return true;
}

} // namespace

bool TestPerf_TcpNoDelayAndSteamP2PRingBuffer()
{
    if (!TestTcpNoDelayOnLoopback()) return false;
    if (!TestSteamP2PRingBufferWrapGrowAndCap()) return false;
    if (!TestSteamP2PScratchBufferReuse()) return false;
    if (!TestSteamP2PCondVarWakeup()) return false;
    if (!TestSteamP2PAbaSlotReuseRace()) return false;
    return true;
}

namespace {

uint16_t ReserveEphemeralTcpPort()
{
    NetworkInit();
    for (int attempt = 0; attempt < 8; ++attempt) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) {
            Sleep(5);
            continue;
        }
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = 0;
        if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
            closesocket(s);
            Sleep(5);
            continue;
        }
        int len = static_cast<int>(sizeof(addr));
        const uint16_t port = (getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0)
            ? ntohs(addr.sin_port) : 0u;
        closesocket(s);
        if (port != 0u) return port;
        Sleep(5);
    }
    return 0;
}

bool OpenLoopbackTcpPair(SOCKET* outSrv, SOCKET* outCli)
{
    if (!outSrv || !outCli) return false;
    *outSrv = INVALID_SOCKET;
    *outCli = INVALID_SOCKET;
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return false;
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    int len = static_cast<int>(sizeof(addr));
    if (bind(ls, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        getsockname(ls, reinterpret_cast<sockaddr*>(&addr), &len) != 0 ||
        listen(ls, 2) != 0) {
        closesocket(ls);
        return false;
    }
    SOCKET cli = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (cli == INVALID_SOCKET) {
        closesocket(ls);
        return false;
    }
    SOCKET accepted = INVALID_SOCKET;
    std::thread acceptTh([&]() {
        accepted = accept(ls, nullptr, nullptr);
    });
    const bool connOk = (connect(cli, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
    acceptTh.join();
    closesocket(ls);
    if (!connOk || accepted == INVALID_SOCKET) {
        if (cli != INVALID_SOCKET) closesocket(cli);
        if (accepted != INVALID_SOCKET) closesocket(accepted);
        return false;
    }
    const int one = 1;
    setsockopt(accepted, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
    setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
    *outSrv = accepted;
    *outCli = cli;
    return true;
}

bool SubTest_NetStress_AckPacedAndCoalescedSentinel()
{
    TEST_CHECK(NetworkInit());
    const size_t kSizes[3] = { 0u, 17u, 256u * 1024u };
    const uint8_t kSentinel[9] = { 5u, 0x05u, 0u, 0u, 0u, 0u, 0u, 0u, 0u }; // MSG_STEP(5)

    for (size_t idx = 0; idx < 3u; ++idx) {
        const size_t sz = kSizes[idx];
        std::vector<uint8_t> expected(sz, 0u);
        for (size_t i = 0; i < sz; ++i) {
            expected[i] = static_cast<uint8_t>((i * 131u + idx * 37u + 19u) & 0xFFu);
        }
        char inPath[MAX_PATH] = {};
        char outPath[MAX_PATH] = {};
        _snprintf_s(inPath, sizeof(inPath), _TRUNCATE, "%s\\net_stress_in_%zu.bin", g_mockBaseDir, idx);
        _snprintf_s(outPath, sizeof(outPath), _TRUNCATE, "%s\\net_stress_out_%zu.bin", g_mockBaseDir, idx);
        {
            FILE* f = nullptr;
            TEST_CHECK(fopen_s(&f, inPath, "wb") == 0 && f != nullptr);
            if (sz > 0u) {
                TEST_CHECK(fwrite(expected.data(), 1u, sz, f) == sz);
            }
            fclose(f);
        }

        SOCKET srv = INVALID_SOCKET;
        SOCKET cli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));

        bool sendOk = false;
        bool sentinelSent = false;
        std::thread tx([&]() {
            sendOk = NetworkSendFileAckPaced(srv, inPath, nullptr, nullptr, nullptr, 64u * 1024u, 5000u);
            if (sendOk) {
                sentinelSent = NetworkSendExact(srv, kSentinel, sizeof(kSentinel));
            }
        });

        const bool recvOk = NetworkReceiveFileAckPaced(cli, outPath, nullptr, nullptr, nullptr);
        uint8_t gotSentinel[9] = {};
        const bool pollOk = NetworkPollReadableBytes(cli, 3000u, sizeof(gotSentinel));
        const bool gotSentinelOk = pollOk && NetworkRecvExact(cli, gotSentinel, sizeof(gotSentinel));
        tx.join();
        NetworkCloseSocket(srv);
        NetworkCloseSocket(cli);

        TEST_CHECK(sendOk && sentinelSent);
        TEST_CHECK(recvOk && gotSentinelOk);
        TEST_CHECK(memcmp(gotSentinel, kSentinel, sizeof(kSentinel)) == 0);

        std::vector<uint8_t> actual;
        {
            FILE* f = nullptr;
            TEST_CHECK(fopen_s(&f, outPath, "rb") == 0 && f != nullptr);
            fseek(f, 0, SEEK_END);
            long fsz = ftell(f);
            fseek(f, 0, SEEK_SET);
            TEST_CHECK(fsz >= 0 && static_cast<size_t>(fsz) == sz);
            if (fsz > 0) {
                actual.resize(static_cast<size_t>(fsz));
                TEST_CHECK(fread(actual.data(), 1u, actual.size(), f) == actual.size());
            }
            fclose(f);
        }
        TEST_CHECK(actual == expected);
        DeleteFileA(inPath);
        DeleteFileA(outPath);
    }
    return true;
}

bool SubTest_NetStress_FragmentedTcpFraming()
{
    const size_t kChunkSizes[2] = { 1u, 7u };
    for (size_t chunkSz : kChunkSizes) {
        uint8_t payload[128] = {};
        for (size_t i = 0; i < sizeof(payload); ++i) {
            payload[i] = static_cast<uint8_t>((i * 29u + chunkSz * 7u) & 0xFFu);
        }
        SOCKET srv = INVALID_SOCKET;
        SOCKET cli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));

        bool txOk = true;
        std::thread tx([&]() {
            size_t off = 0u;
            while (off < sizeof(payload)) {
                const int piece = static_cast<int>(std::min(chunkSz, sizeof(payload) - off));
                const int sent = send(srv, reinterpret_cast<const char*>(payload + off), piece, 0);
                if (sent <= 0) { txOk = false; break; }
                off += static_cast<size_t>(sent);
                Sleep(1);
            }
        });

        uint8_t recvd[128] = {};
        const bool pollOk = NetworkPollReadableBytes(cli, 3000u, sizeof(recvd));
        const bool recvOk = pollOk && NetworkRecvExact(cli, recvd, sizeof(recvd));
        tx.join();
        NetworkCloseSocket(srv);
        NetworkCloseSocket(cli);

        TEST_CHECK(txOk && recvOk);
        TEST_CHECK(memcmp(recvd, payload, sizeof(payload)) == 0);
    }
    return true;
}

bool SubTest_NetStress_LockstepNetConcurrency()
{
#pragma pack(push, 1)
    struct WireHdr { unsigned type; unsigned size; };
    struct WirePing { ULONGLONG sentMs; unsigned char reply; };
#pragma pack(pop)
    const uint16_t port = ReserveEphemeralTcpPort();
    TEST_CHECK(port != 0u);
    LockstepNet_SetPortForTest(port);

    DWORD handlesAfterCycle1 = 0u;
    DWORD handlesAfterCycle2 = 0u;
    for (int cycle = 0; cycle < 2; ++cycle) {
        std::atomic<bool> stopPeer{ false };
        std::atomic<bool> peerConnected{ false };
        SOCKET peerSock = INVALID_SOCKET;
        std::thread peerTh([&]() {
            for (int attempt = 0; attempt < 80 && !stopPeer.load(); ++attempt) {
                SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (s == INVALID_SOCKET) break;
                sockaddr_in a = {};
                a.sin_family = AF_INET;
                a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                a.sin_port = htons(port);
                if (connect(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0) {
                    peerSock = s;
                    peerConnected.store(true);
                    break;
                }
                closesocket(s);
                Sleep(10);
            }
            if (peerSock == INVALID_SOCKET) return;
            uint64_t tickAck = 1u;
            while (!stopPeer.load() && tickAck <= 40u) {
                const WireHdr ackHdr = { 4u, static_cast<unsigned>(sizeof(tickAck)) }; // LS_ACK
                if (!NetworkSendExact(peerSock, &ackHdr, sizeof(ackHdr)) ||
                    !NetworkSendExact(peerSock, &tickAck, sizeof(tickAck))) {
                    break;
                }
                const WireHdr pingHdr = { 11u, static_cast<unsigned>(sizeof(WirePing)) }; // LS_PING
                const WirePing ping = { GetTickCount64(), 0u };
                if (!NetworkSendExact(peerSock, &pingHdr, sizeof(pingHdr)) ||
                    !NetworkSendExact(peerSock, &ping, sizeof(ping))) {
                    break;
                }
                ++tickAck;
                Sleep(3);
            }
            while (!stopPeer.load()) {
                if (NetworkPollReadableBytes(peerSock, 20u, 1u)) {
                    char drain[512];
                    if (recv(peerSock, drain, sizeof(drain), 0) <= 0) break;
                }
            }
        });

        volatile bool cancel = false;
        const bool hosted = LockstepNet_Host(4000u, &cancel);
        TEST_CHECK(hosted);
        TEST_CHECK(LockstepNet_IsConnected());

        std::atomic<bool> stopWorkers{ false };
        std::thread readerTh([&]() {
            while (!stopWorkers.load()) {
                (void)LockstepNet_IsConnected();
                (void)LockstepNet_Desync();
                (void)LockstepNet_LastMatchedTick();
                (void)LockstepNet_Flow();
                Sleep(1);
            }
        });
        for (int i = 1; i <= 40; ++i) {
            LockstepNet_Poll();
            LockstepNet_Grant(static_cast<unsigned long long>(i), 1);
            LockstepNet_SendState(false, 1);
            if ((i % 8) == 0) LockstepNet_Ping();
            Sleep(2);
        }
        stopWorkers.store(true);
        readerTh.join();
        stopPeer.store(true);
        if (peerSock != INVALID_SOCKET) {
            NetworkShutdownSocket(peerSock);
        }
        LockstepNet_Close();
        peerTh.join();
        if (peerSock != INVALID_SOCKET) {
            NetworkCloseSocket(peerSock);
        }
        TEST_CHECK(!LockstepNet_IsConnected());
        TEST_CHECK(peerConnected.load());

        DWORD curHandles = 0u;
        TEST_CHECK(GetProcessHandleCount(GetCurrentProcess(), &curHandles) != FALSE);
        if (cycle == 0) handlesAfterCycle1 = curHandles;
        else handlesAfterCycle2 = curHandles;
    }

    LockstepNet_SetPortForTest(0u);
    TEST_CHECK(handlesAfterCycle2 <= handlesAfterCycle1 + 4u);
    return true;
}

} // namespace

namespace {
bool SubTest_NetAudit_SaveDeltaBoundariesAndFaults();
bool SubTest_NetAudit_SaveDeltaEdgeCasesAndSecurity();
bool SubTest_NetAudit_Protocol69SaveSyncLoopback();
bool SubTest_NetAudit_AckPacingAndSteamP2P();
} // namespace

bool Test_NetworkFramingAndConcurrencyStress()
{
    if (!SubTest_NetStress_AckPacedAndCoalescedSentinel()) return false;
    if (!SubTest_NetStress_FragmentedTcpFraming()) return false;
    if (!SubTest_NetStress_LockstepNetConcurrency()) return false;
    if (!SubTest_NetAudit_SaveDeltaBoundariesAndFaults()) return false;
    if (!SubTest_NetAudit_SaveDeltaEdgeCasesAndSecurity()) return false;
    if (!SubTest_NetAudit_Protocol69SaveSyncLoopback()) return false;
    if (!SubTest_NetAudit_AckPacingAndSteamP2P()) return false;
    return true;
}

namespace {

bool WriteBytesFile(const std::filesystem::path& p, const std::vector<uint8_t>& data)
{
    std::error_code ec;
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
    FILE* f = nullptr;
    if (_wfopen_s(&f, p.c_str(), L"wb") != 0 || !f) return false;
    const bool ok = data.empty() || fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    return ok;
}

bool ReadBytesFile(const std::filesystem::path& p, std::vector<uint8_t>& out)
{
    out.clear();
    FILE* f = nullptr;
    if (_wfopen_s(&f, p.c_str(), L"rb") != 0 || !f) return false;
    _fseeki64(f, 0, SEEK_END);
    const long long sz = _ftelli64(f);
    if (sz < 0) { fclose(f); return false; }
    _fseeki64(f, 0, SEEK_SET);
    out.resize(static_cast<size_t>(sz));
    const bool ok = (sz == 0) || fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

std::string TestPathToUtf8(const std::filesystem::path& p)
{
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

bool CanEncodeWideInAnsi(const wchar_t* ws)
{
    BOOL usedDefault = FALSE;
    const int needed = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, ws, -1, nullptr, 0, nullptr, &usedDefault);
    return needed > 0 && !usedDefault;
}

std::wstring ChooseAnsiNonAsciiDirName()
{
    if (CanEncodeWideInAnsi(L"v1817_\u043a\u0438\u0440\u0438\u043b\u043b\u0438\u0446\u0430_\u0442\u0435\u0441\u0442")) {
        return L"v1817_\u043a\u0438\u0440\u0438\u043b\u043b\u0438\u0446\u0430_\u0442\u0435\u0441\u0442";
    }
    if (CanEncodeWideInAnsi(L"v1817_\u00e4\u00f6\u00fc_test")) {
        return L"v1817_\u00e4\u00f6\u00fc_test";
    }
    return L"v1817_unicode_test";
}

bool WriteSingleEntryZip(const std::filesystem::path& zipPath, const char* entryName,
                         const void* data, size_t size)
{
    std::error_code ec;
    if (zipPath.has_parent_path()) std::filesystem::create_directories(zipPath.parent_path(), ec);
    std::filesystem::remove(zipPath, ec);
    mz_zip_archive zip = {};
    const std::string zipUtf8 = TestPathToUtf8(zipPath);
    if (!mz_zip_writer_init_file_v2(&zip, zipUtf8.c_str(), 0, MZ_ZIP_FLAG_WRITE_ZIP64)) return false;
    const bool ok = (mz_zip_writer_add_mem(&zip, entryName, data, size, MZ_DEFAULT_COMPRESSION) != 0) &&
                    (mz_zip_writer_finalize_archive(&zip) != 0);
    mz_zip_writer_end(&zip);
    return ok;
}

struct RawTestRun {
    uint8_t src = 0;
    uint64_t off = 0;
    uint32_t len = 0;
};

struct RawBytesBuilder {
    std::vector<uint8_t> out;
    void Append(const void* p, size_t n)
    {
        if (n > 0) out.insert(out.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
    }
    void PutU8(uint8_t v)   { Append(&v, 1); }
    void PutU16(uint16_t v) { Append(&v, 2); }
    void PutU32(uint32_t v) { Append(&v, 4); }
    void PutU64(uint64_t v) { Append(&v, 8); }
};

std::vector<uint8_t> BuildRawManifestSingleFile(uint32_t blkSize, uint32_t fileCount,
                                                const std::string& relPath, uint64_t fileSize,
                                                uint32_t nBlk, size_t actualHashCount)
{
    RawBytesBuilder b;
    b.Append("RPMPDLT1", 8);
    b.PutU32(blkSize);
    b.PutU32(fileCount);
    b.PutU16(static_cast<uint16_t>(relPath.size()));
    b.Append(relPath.data(), relPath.size());
    b.PutU64(fileSize);
    b.PutU32(0u);
    b.PutU64(0ULL);
    b.PutU32(nBlk);
    for (size_t i = 0; i < actualHashCount; ++i) b.PutU64(0x123456789ABCDEF0ULL + i);
    return b.out;
}

std::vector<uint8_t> BuildRawPatchRecipeSingleFile(const std::string& relPath, uint64_t expectedSize,
                                                   uint32_t claimedRuns,
                                                   const std::vector<RawTestRun>& runs)
{
    RawBytesBuilder b;
    b.Append("RPMPDZIP", 8);
    b.PutU32(SAVE_DELTA_BLOCK_SIZE);
    b.PutU32(1u);
    b.PutU8(2u); // DELTA_OP_PATCH_BLOCKS
    b.PutU16(static_cast<uint16_t>(relPath.size()));
    b.Append(relPath.data(), relPath.size());
    b.PutU64(expectedSize);
    b.PutU32(0u);
    b.PutU64(0ULL);
    b.PutU32(claimedRuns);
    for (const RawTestRun& run : runs) {
        b.PutU8(run.src);
        b.PutU64(run.off);
        b.PutU32(run.len);
    }
    return b.out;
}

std::vector<uint8_t> MakeDeterministicPattern(size_t bytes, uint32_t seed)
{
    std::vector<uint8_t> buf(bytes, 0u);
    uint32_t x = seed;
    for (size_t i = 0; i < bytes; ++i) {
        x = x * 1664525u + 1013904223u;
        buf[i] = static_cast<uint8_t>((x >> 16) & 0xFFu);
    }
    return buf;
}

bool SubTest_V1817_SaveDeltaManifestPackApplyAndFallback()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path root = fs::path(g_mockBaseDir) / "v1817_save_delta";
    fs::remove_all(root, ec);
    const fs::path baseDir = root / "base";
    const fs::path newDir  = root / "new";
    const fs::path outDir  = root / "out";
    const fs::path badDir  = root / "out_bad";
    const fs::path coldDir = root / "out_cold";
    const fs::path deltaZip = root / "delta.zip";
    const fs::path coldZip  = root / "cold.zip";

    struct TempCleanup {
        fs::path p;
        ~TempCleanup() { std::error_code e; fs::remove_all(p, e); }
    } cleanup{ root };

    const auto staticTerrain = MakeDeterministicPattern(128u * 1024u, 0x101u);
    const auto baseBuildings = MakeDeterministicPattern(512u * 1024u, 0x202u);
    auto newBuildings = baseBuildings;
    for (size_t i = 0; i < 128u; ++i) {
        newBuildings[3u * SAVE_DELTA_BLOCK_SIZE + 512u + i] ^= 0x5Au;
    }
    const auto oldSmall = MakeDeterministicPattern(4096u, 0x303u);
    const auto newSmall = MakeDeterministicPattern(4096u, 0x404u);
    const auto obsolete = MakeDeterministicPattern(2048u, 0x505u);
    const auto newScript = MakeDeterministicPattern(1024u, 0x606u);

    TEST_CHECK(WriteBytesFile(baseDir / "static_terrain.bin", staticTerrain));
    TEST_CHECK(WriteBytesFile(baseDir / "buildings.bin", baseBuildings));
    TEST_CHECK(WriteBytesFile(baseDir / "small_state.bin", oldSmall));
    TEST_CHECK(WriteBytesFile(baseDir / "obsolete_file.bin", obsolete));

    TEST_CHECK(WriteBytesFile(newDir / "static_terrain.bin", staticTerrain));
    TEST_CHECK(WriteBytesFile(newDir / "buildings.bin", newBuildings));
    TEST_CHECK(WriteBytesFile(newDir / "small_state.bin", newSmall));
    TEST_CHECK(WriteBytesFile(newDir / "extra_sub" / "new_script.ini", newScript));

    std::vector<uint8_t> manifestBytes;
    TEST_CHECK(SaveDelta_BuildManifest(baseDir.string().c_str(), manifestBytes));
    TEST_CHECK(!manifestBytes.empty() && manifestBytes.size() < SAVE_DELTA_MAX_MANIFEST);

    SaveDeltaManifest manifest = {};
    TEST_CHECK(SaveDelta_ParseManifest(manifestBytes.data(), manifestBytes.size(), &manifest));
    TEST_CHECK(manifest.blockSize == SAVE_DELTA_BLOCK_SIZE);
    TEST_CHECK(manifest.files.size() == 4u);

    SaveDeltaStats packStats = {};
    TEST_CHECK(SaveDelta_PackZip(newDir.string().c_str(), &manifest, deltaZip.string().c_str(), &packStats));
    TEST_CHECK(packStats.usedDelta);
    TEST_CHECK(packStats.totalFiles == 4u);
    TEST_CHECK(packStats.skippedFiles == 1u);
    TEST_CHECK(packStats.patchedFiles == 1u);
    TEST_CHECK(packStats.fullFiles == 2u);
    TEST_CHECK(packStats.reusedBytes >= 128u * 1024u + 7u * SAVE_DELTA_BLOCK_SIZE);
    TEST_CHECK(packStats.archiveBytes > 0u && packStats.archiveBytes * 4u < packStats.rawBytes);

    SaveDeltaStats applyStats = {};
    TEST_CHECK(SaveDelta_ApplyZip(deltaZip.string().c_str(), baseDir.string().c_str(),
                                  outDir.string().c_str(), &applyStats));
    TEST_CHECK(applyStats.usedDelta);
    TEST_CHECK(applyStats.archiveBytes == packStats.archiveBytes && applyStats.archiveBytes > 0u);
    TEST_CHECK(!fs::exists(outDir / "obsolete_file.bin", ec));

    const char* kRelFiles[4] = {
        "static_terrain.bin", "buildings.bin", "small_state.bin", "extra_sub/new_script.ini"
    };
    for (const char* rel : kRelFiles) {
        std::vector<uint8_t> expBuf, gotBuf;
        TEST_CHECK(ReadBytesFile(newDir / rel, expBuf));
        TEST_CHECK(ReadBytesFile(outDir / rel, gotBuf));
        TEST_CHECK(expBuf == gotBuf);
    }

    // Corrupt 1 byte in baseDir's reused block #0 -> CRC32 + FNV1a-64 MUST reject and clean out badDir!
    auto corruptedBase = baseBuildings;
    corruptedBase[17] ^= 0xFFu;
    TEST_CHECK(WriteBytesFile(baseDir / "buildings.bin", corruptedBase));
    SaveDeltaStats badStats = {};
    TEST_CHECK(!SaveDelta_ApplyZip(deltaZip.string().c_str(), baseDir.string().c_str(),
                                   badDir.string().c_str(), &badStats));
    TEST_CHECK(!fs::exists(badDir / "buildings.bin", ec));

    // Cold join fallback (empty/null manifest -> standard full ZIP)
    SaveDeltaStats coldPack = {}, coldApply = {};
    TEST_CHECK(SaveDelta_PackZip(newDir.string().c_str(), nullptr, coldZip.string().c_str(), &coldPack));
    TEST_CHECK(!coldPack.usedDelta);
    TEST_CHECK(coldPack.archiveBytes > 0u);
    TEST_CHECK(SaveDelta_ApplyZip(coldZip.string().c_str(), "", coldDir.string().c_str(), &coldApply));
    TEST_CHECK(!coldApply.usedDelta);
    TEST_CHECK(coldApply.archiveBytes == coldPack.archiveBytes);
    std::vector<uint8_t> coldExp, coldGot;
    TEST_CHECK(ReadBytesFile(newDir / "buildings.bin", coldExp));
    TEST_CHECK(ReadBytesFile(coldDir / "buildings.bin", coldGot));
    TEST_CHECK(coldExp == coldGot);
    return true;
}

bool SubTest_V1817_SaveDeltaCyrillicAndUnicodePaths()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path root = fs::path(g_mockBaseDir) / ChooseAnsiNonAsciiDirName();
    fs::remove_all(root, ec);
    struct TempCleanup {
        fs::path p;
        ~TempCleanup() { std::error_code e; fs::remove_all(p, e); }
    } cleanup{ root };

    const bool ansiCyrillic = CanEncodeWideInAnsi(L"\u0431\u0430\u0437\u0430");
    const fs::path baseDir  = root / (ansiCyrillic ? L"\u0431\u0430\u0437\u0430" : L"base");
    const fs::path newDir   = root / (ansiCyrillic ? L"\u043d\u043e\u0432\u044b\u0439" : L"new");
    const fs::path outDir   = root / (ansiCyrillic ? L"\u0432\u044b\u0445\u043e\u0434_\u0434\u0435\u043b\u044c\u0442\u0430" : L"out_delta");
    const fs::path coldDir  = root / (ansiCyrillic ? L"\u0432\u044b\u0445\u043e\u0434_\u043f\u043e\u043b\u043d\u044b\u0439" : L"out_cold");
    const fs::path deltaZip = root / (ansiCyrillic ? L"\u0434\u0435\u043b\u044c\u0442\u0430.zip" : L"delta.zip");
    const fs::path coldZip  = root / (ansiCyrillic ? L"\u043f\u043e\u043b\u043d\u044b\u0439.zip" : L"cold.zip");

    const fs::path relStatic = fs::path(L"\u041a\u043e\u043e\u043f\u0435\u0440\u0430\u0442\u0438\u0432") / L"\u043a\u0430\u0440\u0442\u0430.bin";
    const fs::path relPatch  = fs::path(L"\u041a\u043e\u043e\u043f\u0435\u0440\u0430\u0442\u0438\u0432") / L"\u0437\u0434\u0430\u043d\u0438\u044f_\u21161.bin";
    const fs::path relSym    = fs::path(L"\u041f\u0430\u043f\u043a\u0430_\u2605") / L"\u0437\u043d\u0430\u043a\u0438_\u262d.txt";

    const auto staticData = MakeDeterministicPattern(32768u, 0xA11u);
    const auto basePatchData = MakeDeterministicPattern(6u * SAVE_DELTA_BLOCK_SIZE + 91u, 0xB22u);
    auto newPatchData = basePatchData;
    for (size_t i = 0; i < 64u; ++i) newPatchData[2u * SAVE_DELTA_BLOCK_SIZE + 100u + i] ^= 0x3Cu;
    const auto symData = MakeDeterministicPattern(2048u, 0xC33u);

    TEST_CHECK(WriteBytesFile(baseDir / relStatic, staticData));
    TEST_CHECK(WriteBytesFile(baseDir / relPatch, basePatchData));
    TEST_CHECK(WriteBytesFile(newDir / relStatic, staticData));
    TEST_CHECK(WriteBytesFile(newDir / relPatch, newPatchData));
    TEST_CHECK(WriteBytesFile(newDir / relSym, symData));

    std::vector<uint8_t> manifestBytes;
    TEST_CHECK(SaveDelta_BuildManifest(baseDir.string().c_str(), manifestBytes));
    TEST_CHECK(!manifestBytes.empty());
    SaveDeltaManifest manifest = {};
    TEST_CHECK(SaveDelta_ParseManifest(manifestBytes.data(), manifestBytes.size(), &manifest));
    TEST_CHECK(manifest.files.size() == 2u);

    SaveDeltaStats packStats = {}, applyStats = {};
    TEST_CHECK(SaveDelta_PackZip(newDir.string().c_str(), &manifest, deltaZip.string().c_str(), &packStats));
    TEST_CHECK(packStats.usedDelta && packStats.skippedFiles == 1u && packStats.patchedFiles == 1u && packStats.fullFiles == 1u);
    TEST_CHECK(packStats.archiveBytes > 0u);

    TEST_CHECK(SaveDelta_ApplyZip(deltaZip.string().c_str(), baseDir.string().c_str(), outDir.string().c_str(), &applyStats));
    TEST_CHECK(applyStats.usedDelta && applyStats.archiveBytes == packStats.archiveBytes);

    std::vector<uint8_t> gotStatic, gotPatch, gotSym;
    TEST_CHECK(ReadBytesFile(outDir / relStatic, gotStatic) && gotStatic == staticData);
    TEST_CHECK(ReadBytesFile(outDir / relPatch, gotPatch) && gotPatch == newPatchData);
    TEST_CHECK(ReadBytesFile(outDir / relSym, gotSym) && gotSym == symData);

    // Cold fallback on Cyrillic root path (verifies P0-1 cold-join path safety)
    SaveDeltaStats coldPack = {}, coldApply = {};
    TEST_CHECK(SaveDelta_PackZip(newDir.string().c_str(), nullptr, coldZip.string().c_str(), &coldPack));
    TEST_CHECK(!coldPack.usedDelta && coldPack.archiveBytes > 0u);
    TEST_CHECK(SaveDelta_ApplyZip(coldZip.string().c_str(), "", coldDir.string().c_str(), &coldApply));
    TEST_CHECK(!coldApply.usedDelta && coldApply.archiveBytes == coldPack.archiveBytes);
    std::vector<uint8_t> coldGot;
    TEST_CHECK(ReadBytesFile(coldDir / relPatch, coldGot) && coldGot == newPatchData);
    TEST_CHECK(ReadBytesFile(coldDir / relSym, coldGot) && coldGot == symData);
    return true;
}

bool SubTest_V1817_SaveDeltaPartialGrowShrinkAbortAndStrictFallback()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path root = fs::path(g_mockBaseDir) / "v1817_delta_edge_cases";
    fs::remove_all(root, ec);
    struct TempCleanup {
        fs::path p;
        ~TempCleanup() { std::error_code e; fs::remove_all(p, e); }
    } cleanup{ root };

    const fs::path baseDir = root / "base";
    const fs::path newDir  = root / "new";
    const fs::path outDir  = root / "out";
    const fs::path zipPath = root / "edges.zip";

    // 1. Partial final block unchanged (middle block changed)
    const auto basePartialKeep = MakeDeterministicPattern(6u * SAVE_DELTA_BLOCK_SIZE + 137u, 0x1111u);
    auto newPartialKeep = basePartialKeep;
    newPartialKeep[2u * SAVE_DELTA_BLOCK_SIZE + 5u] ^= 0xAAu;

    // 2. Partial final block modified
    const auto basePartialMod = MakeDeterministicPattern(6u * SAVE_DELTA_BLOCK_SIZE + 211u, 0x2222u);
    auto newPartialMod = basePartialMod;
    newPartialMod.back() ^= 0x55u;

    // 3. File grow across block boundary (5*64K + 100 -> 7*64K + 250)
    const auto baseGrow = MakeDeterministicPattern(5u * SAVE_DELTA_BLOCK_SIZE + 100u, 0x3333u);
    auto newGrow = baseGrow;
    const auto growTail = MakeDeterministicPattern(2u * SAVE_DELTA_BLOCK_SIZE + 150u, 0x3334u);
    newGrow.insert(newGrow.end(), growTail.begin(), growTail.end());

    // 4. File shrink to partial block (8*64K + 500 -> 5*64K + 300)
    const auto baseShrinkPart = MakeDeterministicPattern(8u * SAVE_DELTA_BLOCK_SIZE + 500u, 0x4444u);
    std::vector<uint8_t> newShrinkPart(baseShrinkPart.begin(), baseShrinkPart.begin() + 5u * SAVE_DELTA_BLOCK_SIZE + 300u);

    // 5. File shrink to exact block prefix (8*64K + 500 -> 5*64K, 0 changed blocks)
    const auto baseShrinkExact = MakeDeterministicPattern(8u * SAVE_DELTA_BLOCK_SIZE + 500u, 0x5555u);
    std::vector<uint8_t> newShrinkExact(baseShrinkExact.begin(), baseShrinkExact.begin() + 5u * SAVE_DELTA_BLOCK_SIZE);

    // 6. >80% early abort sandwiched between two patched files (13/16 blocks changed -> must rollback stream)
    const auto baseAbort = MakeDeterministicPattern(16u * SAVE_DELTA_BLOCK_SIZE, 0x6666u);
    auto newAbort = baseAbort;
    for (size_t blk = 0; blk < 13u; ++blk) {
        newAbort[blk * SAVE_DELTA_BLOCK_SIZE + 7u] ^= 0xFFu;
    }

    // 7. Pre-open >80% growth abort (4 blocks -> 21 blocks, guaranteed >80% diff)
    const auto baseHugeGrow = MakeDeterministicPattern(4u * SAVE_DELTA_BLOCK_SIZE, 0x7777u);
    auto newHugeGrow = baseHugeGrow;
    const auto hugeTail = MakeDeterministicPattern(17u * SAVE_DELTA_BLOCK_SIZE, 0x7778u);
    newHugeGrow.insert(newHugeGrow.end(), hugeTail.begin(), hugeTail.end());

    // 8. Final patched file AFTER aborted files to verify rolled-back block stream alignment
    const auto basePostAbort = MakeDeterministicPattern(6u * SAVE_DELTA_BLOCK_SIZE, 0x8888u);
    auto newPostAbort = basePostAbort;
    newPostAbort[4u * SAVE_DELTA_BLOCK_SIZE + 19u] ^= 0x7Eu;

    const std::pair<const char*, const std::vector<uint8_t>*> baseFiles[] = {
        { "a_partial_keep.bin", &basePartialKeep },
        { "b_partial_mod.bin",  &basePartialMod },
        { "c_grow.bin",         &baseGrow },
        { "d_shrink_part.bin",  &baseShrinkPart },
        { "e_shrink_exact.bin", &baseShrinkExact },
        { "f_abort_81pct.bin",  &baseAbort },
        { "g_abort_grow.bin",   &baseHugeGrow },
        { "h_post_abort.bin",   &basePostAbort },
    };
    const std::pair<const char*, const std::vector<uint8_t>*> newFiles[] = {
        { "a_partial_keep.bin", &newPartialKeep },
        { "b_partial_mod.bin",  &newPartialMod },
        { "c_grow.bin",         &newGrow },
        { "d_shrink_part.bin",  &newShrinkPart },
        { "e_shrink_exact.bin", &newShrinkExact },
        { "f_abort_81pct.bin",  &newAbort },
        { "g_abort_grow.bin",   &newHugeGrow },
        { "h_post_abort.bin",   &newPostAbort },
    };
    for (const auto& kv : baseFiles) TEST_CHECK(WriteBytesFile(baseDir / kv.first, *kv.second));
    for (const auto& kv : newFiles)  TEST_CHECK(WriteBytesFile(newDir / kv.first, *kv.second));

    std::vector<uint8_t> manifestBytes;
    TEST_CHECK(SaveDelta_BuildManifest(baseDir.string().c_str(), manifestBytes));
    SaveDeltaManifest manifest = {};
    TEST_CHECK(SaveDelta_ParseManifest(manifestBytes.data(), manifestBytes.size(), &manifest));
    TEST_CHECK(manifest.files.size() == 8u);

    SaveDeltaStats packStats = {}, applyStats = {};
    TEST_CHECK(SaveDelta_PackZip(newDir.string().c_str(), &manifest, zipPath.string().c_str(), &packStats));
    TEST_CHECK(packStats.usedDelta);
    TEST_CHECK(packStats.totalFiles == 8u);
    TEST_CHECK(packStats.patchedFiles == 6u);
    TEST_CHECK(packStats.fullFiles == 2u); // f_abort_81pct.bin & g_abort_grow.bin fell back to full!

    TEST_CHECK(SaveDelta_ApplyZip(zipPath.string().c_str(), baseDir.string().c_str(), outDir.string().c_str(), &applyStats));
    TEST_CHECK(applyStats.usedDelta && applyStats.patchedFiles == 6u && applyStats.fullFiles == 2u);
    TEST_CHECK(applyStats.archiveBytes == packStats.archiveBytes);
    for (const auto& kv : newFiles) {
        std::vector<uint8_t> got;
        TEST_CHECK(ReadBytesFile(outDir / kv.first, got) && got == *kv.second);
    }

    // 9. Exact-prefix shrink alone (0 changed bytes -> no __republicmp_blocks.bin entry in ZIP)
    const fs::path shrinkOnlyBase = root / "shrink_only_base";
    const fs::path shrinkOnlyNew  = root / "shrink_only_new";
    const fs::path shrinkOnlyOut  = root / "shrink_only_out";
    const fs::path shrinkOnlyZip  = root / "shrink_only.zip";
    TEST_CHECK(WriteBytesFile(shrinkOnlyBase / "only.bin", baseShrinkExact));
    TEST_CHECK(WriteBytesFile(shrinkOnlyNew / "only.bin", newShrinkExact));
    std::vector<uint8_t> soManBytes;
    SaveDeltaManifest soMan = {};
    TEST_CHECK(SaveDelta_BuildManifest(shrinkOnlyBase.string().c_str(), soManBytes));
    TEST_CHECK(SaveDelta_ParseManifest(soManBytes.data(), soManBytes.size(), &soMan));
    SaveDeltaStats soPack = {}, soApply = {};
    TEST_CHECK(SaveDelta_PackZip(shrinkOnlyNew.string().c_str(), &soMan, shrinkOnlyZip.string().c_str(), &soPack));
    TEST_CHECK(soPack.usedDelta && soPack.patchedFiles == 1u);
    TEST_CHECK(SaveDelta_ApplyZip(shrinkOnlyZip.string().c_str(), shrinkOnlyBase.string().c_str(),
                                  shrinkOnlyOut.string().c_str(), &soApply));
    std::vector<uint8_t> soGot;
    TEST_CHECK(ReadBytesFile(shrinkOnlyOut / "only.bin", soGot) && soGot == newShrinkExact);

    // 10. strictAllFiles fallback: reserved filename skipped in BuildManifest, triggers cold fallback in PackZip
    const fs::path strictBase = root / "strict_base";
    const fs::path strictNew  = root / "strict_new";
    const fs::path strictOut  = root / "strict_out";
    const fs::path strictZip  = root / "strict.zip";
    const auto normalPayload = MakeDeterministicPattern(4096u, 0x9991u);
    const auto reservedPayload = MakeDeterministicPattern(1024u, 0x9992u);
    TEST_CHECK(WriteBytesFile(strictBase / "normal.bin", normalPayload));
    TEST_CHECK(WriteBytesFile(strictBase / "__republicmp_blocks.bin", reservedPayload));
    TEST_CHECK(WriteBytesFile(strictNew / "normal.bin", normalPayload));
    TEST_CHECK(WriteBytesFile(strictNew / "__republicmp_blocks.bin", reservedPayload));

    std::vector<uint8_t> strictManBytes;
    SaveDeltaManifest strictMan = {};
    TEST_CHECK(SaveDelta_BuildManifest(strictBase.string().c_str(), strictManBytes));
    TEST_CHECK(SaveDelta_ParseManifest(strictManBytes.data(), strictManBytes.size(), &strictMan));
    TEST_CHECK(strictMan.files.size() == 1u); // BuildManifest (strictAllFiles=false) skipped reserved file cleanly

    SaveDeltaStats strictPack = {}, strictApply = {};
    TEST_CHECK(SaveDelta_PackZip(strictNew.string().c_str(), &strictMan, strictZip.string().c_str(), &strictPack));
    TEST_CHECK(!strictPack.usedDelta && strictPack.archiveBytes > 0u); // PackZip (strictAllFiles=true) fell back to full ZIP!
    TEST_CHECK(SaveDelta_ApplyZip(strictZip.string().c_str(), strictBase.string().c_str(),
                                  strictOut.string().c_str(), &strictApply));
    TEST_CHECK(!strictApply.usedDelta && strictApply.archiveBytes == strictPack.archiveBytes);
    std::vector<uint8_t> gotNorm, gotRes;
    TEST_CHECK(ReadBytesFile(strictOut / "normal.bin", gotNorm) && gotNorm == normalPayload);
    TEST_CHECK(ReadBytesFile(strictOut / "__republicmp_blocks.bin", gotRes) && gotRes == reservedPayload);
    return true;
}

bool SubTest_V1817_SaveDeltaMalformedManifestAndRecipeRejection()
{
    namespace fs = std::filesystem;
    SaveDeltaManifest parsed = {};

    // 1. Malformed manifests: nBlk underflow, count mismatch, truncated before resize, embedded NUL, "." segments
    const auto manZeroSizeNonZeroBlk = BuildRawManifestSingleFile(SAVE_DELTA_BLOCK_SIZE, 1u, "a.bin", 0ULL, 1u, 1u);
    TEST_CHECK(!SaveDelta_ParseManifest(manZeroSizeNonZeroBlk.data(), manZeroSizeNonZeroBlk.size(), &parsed));

    const auto manUnderflowBlk = BuildRawManifestSingleFile(SAVE_DELTA_BLOCK_SIZE, 1u, "a.bin", 65536ULL, 5u, 5u);
    TEST_CHECK(!SaveDelta_ParseManifest(manUnderflowBlk.data(), manUnderflowBlk.size(), &parsed));

    const auto manMismatchBlk = BuildRawManifestSingleFile(SAVE_DELTA_BLOCK_SIZE, 1u, "a.bin", 3ULL * SAVE_DELTA_BLOCK_SIZE, 2u, 2u);
    TEST_CHECK(!SaveDelta_ParseManifest(manMismatchBlk.data(), manMismatchBlk.size(), &parsed));

    const auto manTruncatedHashes = BuildRawManifestSingleFile(SAVE_DELTA_BLOCK_SIZE, 1u, "a.bin", 65536ULL * SAVE_DELTA_BLOCK_SIZE, 65536u, 2u);
    TEST_CHECK(!SaveDelta_ParseManifest(manTruncatedHashes.data(), manTruncatedHashes.size(), &parsed));

    RawBytesBuilder manTruncatedFiles;
    manTruncatedFiles.Append("RPMPDLT1", 8);
    manTruncatedFiles.PutU32(SAVE_DELTA_BLOCK_SIZE);
    manTruncatedFiles.PutU32(4096u); // Claims 4096 files in a 16-byte buffer
    TEST_CHECK(!SaveDelta_ParseManifest(manTruncatedFiles.out.data(), manTruncatedFiles.out.size(), &parsed));

    const std::string nulTraversal = std::string("..") + '\0';
    const auto manNulPath = BuildRawManifestSingleFile(SAVE_DELTA_BLOCK_SIZE, 1u, nulTraversal, 16ULL, 0u, 0u);
    TEST_CHECK(!SaveDelta_ParseManifest(manNulPath.data(), manNulPath.size(), &parsed));

    const std::string dotSegPaths[] = { ".", "./a.bin", "sub/./a.bin", "sub/." };
    for (const std::string& badPath : dotSegPaths) {
        const auto manDot = BuildRawManifestSingleFile(SAVE_DELTA_BLOCK_SIZE, 1u, badPath, 16ULL, 0u, 0u);
        TEST_CHECK(!SaveDelta_ParseManifest(manDot.data(), manDot.size(), &parsed));
    }

    // 2. Malformed recipes inside valid ZIPs: run-sum mismatch, INT64_MAX overflow, truncated nRuns, bad paths, >16MB zip-bomb
    std::error_code ec;
    const fs::path root = fs::path(g_mockBaseDir) / "v1817_malformed_recipes";
    fs::remove_all(root, ec);
    struct TempCleanup {
        fs::path p;
        ~TempCleanup() { std::error_code e; fs::remove_all(p, e); }
    } cleanup{ root };
    const fs::path baseDir = root / "base";
    const fs::path outDir  = root / "out";
    TEST_CHECK(WriteBytesFile(baseDir / "a.bin", MakeDeterministicPattern(4096u, 0x10u)));

    const std::vector<std::vector<uint8_t>> badRecipes = {
        // sum(run.length) > expectedSize (amplification)
        BuildRawPatchRecipeSingleFile("a.bin", 100ULL, 2u, { { 0u, 0ULL, 80u }, { 0u, 80ULL, 80u } }),
        // sum(run.length) < expectedSize
        BuildRawPatchRecipeSingleFile("a.bin", 200ULL, 1u, { { 0u, 0ULL, 100u } }),
        // offset + length > INT64_MAX
        BuildRawPatchRecipeSingleFile("a.bin", 100ULL, 1u, { { 0u, static_cast<uint64_t>(INT64_MAX) - 10ULL, 100u } }),
        // truncated nRuns claiming 65536 runs
        BuildRawPatchRecipeSingleFile("a.bin", 100ULL, 65536u, { { 0u, 0ULL, 100u } }),
        // embedded NUL path in recipe
        BuildRawPatchRecipeSingleFile(nulTraversal, 100ULL, 1u, { { 0u, 0ULL, 100u } }),
        // "." path segment in recipe
        BuildRawPatchRecipeSingleFile("./a.bin", 100ULL, 1u, { { 0u, 0ULL, 100u } }),
    };
    for (size_t i = 0; i < badRecipes.size(); ++i) {
        const fs::path badZip = root / ("bad_recipe_" + std::to_string(i) + ".zip");
        TEST_CHECK(WriteSingleEntryZip(badZip, "__republicmp_delta_v1.bin",
                                       badRecipes[i].data(), badRecipes[i].size()));
        SaveDeltaStats st = {};
        TEST_CHECK(!SaveDelta_ApplyZip(badZip.string().c_str(), baseDir.string().c_str(),
                                       outDir.string().c_str(), &st));
    }

    // Oversized (> SAVE_DELTA_MAX_RECIPE = 16 MB) highly-compressible recipe zip-bomb -> rejected via stat before heap extract!
    const fs::path bombZip = root / "recipe_bomb.zip";
    std::vector<uint8_t> bombPayload(static_cast<size_t>(SAVE_DELTA_MAX_RECIPE) + 4096u, 0u);
    TEST_CHECK(WriteSingleEntryZip(bombZip, "__republicmp_delta_v1.bin", bombPayload.data(), bombPayload.size()));
    bombPayload.clear();
    bombPayload.shrink_to_fit();
    SaveDeltaStats bombStats = {};
    TEST_CHECK(!SaveDelta_ApplyZip(bombZip.string().c_str(), baseDir.string().c_str(),
                                   outDir.string().c_str(), &bombStats));

    // 3. Defense-in-depth: hand-crafted manifest with mismatched nBlk vs size must safely fall back to full entry (no underflow)
    const fs::path srcHand = root / "hand_src";
    const fs::path zipHand = root / "hand.zip";
    TEST_CHECK(WriteBytesFile(srcHand / "big.bin", MakeDeterministicPattern(5u * SAVE_DELTA_BLOCK_SIZE, 0x3131u)));
    SaveDeltaManifest badHand = {};
    badHand.blockSize = SAVE_DELTA_BLOCK_SIZE;
    SaveDeltaFileEntry badFe = {};
    badFe.relPath = "big.bin";
    badFe.size = SAVE_DELTA_BLOCK_SIZE; // Claims 1 block of size, but 5 hashes!
    badFe.blockHashes = { 1ULL, 2ULL, 3ULL, 4ULL, 5ULL };
    badHand.files.push_back(std::move(badFe));
    SaveDeltaStats handStats = {};
    TEST_CHECK(SaveDelta_PackZip(srcHand.string().c_str(), &badHand, zipHand.string().c_str(), &handStats));
    TEST_CHECK(!handStats.usedDelta && handStats.reason == "zero_reuse" &&
               handStats.patchedFiles == 0u && handStats.fullFiles == 1u);
    return true;
}

bool SubTest_V1817_SteamP2PBulkModeAndAckPacing()
{
    TEST_CHECK(NetworkInit());
    TEST_CHECK(NETWORK_ACK_DEFAULT_WINDOW_BYTES == (8u * 1024u * 1024u));

    // 1. Steam P2P bulk policy applies to save-transfer socket (5556) and NEVER to Lockstep (5560),
    //    while small payloads (< 1024 B, e.g. 8-byte ACKs & tail chunks) stay non-buffered (sendType == 2)!
    const SOCKET sTransfer = SteamP2P_CreateTestSocketForTest(76561198000018171ULL, SAVE_SYNC_PORT, 501u, 500u, true);
    const SOCKET sLockstep = SteamP2P_CreateTestSocketForTest(76561198000018171ULL, LOCKSTEP_PORT, 502u, 500u, true);
    const SOCKET sShutdown = SteamP2P_CreateTestSocketForTest(76561198000018172ULL, SAVE_SYNC_PORT, 503u, 500u, true);
    TEST_CHECK(sTransfer != INVALID_SOCKET && sLockstep != INVALID_SOCKET && sShutdown != INVALID_SOCKET);
    struct SockCleanup {
        SOCKET a, b, c;
        ~SockCleanup() {
            if (a != INVALID_SOCKET) SteamP2P_CloseSocket(a);
            if (b != INVALID_SOCKET) SteamP2P_CloseSocket(b);
            if (c != INVALID_SOCKET) SteamP2P_CloseSocket(c);
        }
    } sockGuard{ sTransfer, sLockstep, sShutdown };

    uint32_t chunk = 0;
    int32_t qCap = 0;
    int sendType = 0;
    int pumpMax = 0;
    TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sTransfer, &chunk, &qCap, &sendType, 65536u, &pumpMax));
    TEST_CHECK(chunk == 16384u && qCap == 262144 && sendType == 2 && pumpMax == 64);

    SteamP2P_SetBulkMode(sTransfer, true);
    SteamP2P_SetBulkMode(sLockstep, true);
    TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sTransfer, &chunk, &qCap, &sendType, 65536u, &pumpMax));
    TEST_CHECK(chunk == 16384u && qCap == 524288 && sendType == 2 && pumpMax == 256);
    TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sTransfer, &chunk, &qCap, &sendType, 1024u, &pumpMax));
    TEST_CHECK(sendType == 2 && pumpMax == 256);
    // Legacy ISteamNetworking005 MUST NEVER use k_EP2PSendReliableWithBuffering (3)!
    TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sTransfer, &chunk, &qCap, &sendType, 1023u, &pumpMax));
    TEST_CHECK(chunk == 16384u && qCap == 524288 && sendType == 2 && pumpMax == 256);
    TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sTransfer, &chunk, &qCap, &sendType, 8u, &pumpMax));
    TEST_CHECK(sendType == 2 && pumpMax == 256);
    // Port 5560 Lockstep remains completely immune!
    TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sLockstep, &chunk, &qCap, &sendType, 65536u, &pumpMax));
    TEST_CHECK(chunk == 16384u && qCap == 262144 && sendType == 2 && pumpMax == 64);

    SteamP2P_SetBulkMode(sTransfer, false);
    TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sTransfer, &chunk, &qCap, &sendType, 65536u, &pumpMax));
    TEST_CHECK(chunk == 16384u && qCap == 262144 && sendType == 2 && pumpMax == 64);

    // ShutdownSocket clears bulkMode and channel bulk state
    SteamP2P_SetBulkMode(sShutdown, true);
    SteamP2P_ShutdownSocket(sShutdown);
    TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sTransfer, &chunk, &qCap, &sendType, 65536u, &pumpMax));
    TEST_CHECK(pumpMax == 64);

    // 2. Receiver bulk pumping ACTIVE during NetworkReceiveFileAckPaced + ScopedSteamBulkMode error teardown
    namespace fs = std::filesystem;
    const fs::path root = fs::path(g_mockBaseDir) / "v1817_ack5mb";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    struct DirCleanup {
        fs::path p;
        ~DirCleanup() { std::error_code e; fs::remove_all(p, e); }
    } dirGuard{ root };

    const fs::path steamRecvPath = root / "steam_recv.bin";
    const uint64_t steamPayloadLen = 4096ULL;
    const auto steamPayload = MakeDeterministicPattern(static_cast<size_t>(steamPayloadLen), 0x5151u);
    SteamP2P_InjectTestFrameForTest(76561198000018171ULL, 3u, SAVE_SYNC_PORT, 501u,
                                    &steamPayloadLen, static_cast<uint32_t>(sizeof(steamPayloadLen)));
    SteamP2P_InjectTestFrameForTest(76561198000018171ULL, 3u, SAVE_SYNC_PORT, 501u,
                                    steamPayload.data(), static_cast<uint32_t>(steamPayload.size()));
    struct BulkProbeCtx {
        SOCKET sock = INVALID_SOCKET;
        bool sawProgress = false;
        bool policyOk = false;
    } probeCtx{ sTransfer, false, false };
    auto probeCb = [](unsigned long long, unsigned long long, void* ud) {
        auto* ctx = static_cast<BulkProbeCtx*>(ud);
        ctx->sawProgress = true;
        uint32_t c = 0;
        int32_t q = 0;
        int stAck = 0, stBulk = 0, pm = 0;
        const bool ok1 = SteamP2P_GetEffectiveSendPolicyForTest(ctx->sock, &c, &q, &stAck, 8u, &pm);
        const bool ok2 = SteamP2P_GetEffectiveSendPolicyForTest(ctx->sock, nullptr, nullptr, &stBulk, 65536u, nullptr);
        ctx->policyOk = ok1 && ok2 && (c == 16384u) && (q == 524288) && (stAck == 2) && (stBulk == 2) && (pm == 256);
    };
    // Sending final ACK fails (no steam_api64.dll in test runner), exercising ScopedSteamBulkMode error teardown!
    TEST_CHECK(!NetworkReceiveFileAckPaced(sTransfer, steamRecvPath.string().c_str(), probeCb, &probeCtx, nullptr));
    TEST_CHECK(probeCtx.sawProgress && probeCtx.policyOk);
    TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sTransfer, &chunk, &qCap, &sendType, 65536u, &pumpMax));
    TEST_CHECK(chunk == 16384u && qCap == 262144 && sendType == 2 && pumpMax == 64);

    // Sender ScopedSteamBulkMode error teardown on Steam socket failure
    const fs::path srcPath = root / "src5mb.bin";
    const fs::path dstPath = root / "dst5mb.bin";
    const auto payload = MakeDeterministicPattern(5u * 1024u * 1024u + 137u, 0x777u);
    TEST_CHECK(WriteBytesFile(srcPath, payload));
    TEST_CHECK(!NetworkSendFileAckPaced(sTransfer, srcPath.string().c_str(), nullptr, nullptr, nullptr));
    TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sTransfer, &chunk, &qCap, &sendType, 65536u, &pumpMax));
    TEST_CHECK(chunk == 16384u && qCap == 262144 && sendType == 2 && pumpMax == 64);

    // 3. 5 MB (> 4 MB ACK window) loopback TCP ACK-paced file transfer parity
    SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
    TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));
    bool sendOk = false, recvOk = false;
    std::thread recvTh([&]() {
        recvOk = NetworkReceiveFileAckPaced(cli, dstPath.string().c_str(), nullptr, nullptr, nullptr);
    });
    sendOk = NetworkSendFileAckPaced(srv, srcPath.string().c_str(), nullptr, nullptr, nullptr);
    recvTh.join();
    closesocket(srv);
    closesocket(cli);
    TEST_CHECK(sendOk && recvOk);

    std::vector<uint8_t> got;
    TEST_CHECK(ReadBytesFile(dstPath, got));
    TEST_CHECK(got == payload);

    // 4. Behavioral proof that default NetworkSendFileAckPaced window exceeds 1 MB (uses 4 MB):
    //    receiver drains 3 MB BEFORE sending any ACK; a 1 MB default window would stall/timeout!
    SOCKET srvWin = INVALID_SOCKET, cliWin = INVALID_SOCKET;
    TEST_CHECK(OpenLoopbackTcpPair(&srvWin, &cliWin));
    const DWORD winRecvTimeoutMs = 5000u;
    setsockopt(cliWin, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&winRecvTimeoutMs), sizeof(winRecvTimeoutMs));
    bool winSendOk = false, winRecvOk = false;
    std::vector<uint8_t> winGot;
    std::thread winRecvTh([&]() {
        uint64_t fsz = 0;
        do {
            if (!NetworkRecvExact(cliWin, &fsz, sizeof(fsz)) || fsz != payload.size()) break;
            winGot.resize(static_cast<size_t>(fsz));
            const size_t preAckBytes = 3u * 1024u * 1024u;
            if (!NetworkRecvExact(cliWin, winGot.data(), preAckBytes)) break;
            const uint64_t midAck = static_cast<uint64_t>(preAckBytes);
            if (!NetworkSendExact(cliWin, &midAck, sizeof(midAck))) break;
            if (!NetworkRecvExact(cliWin, winGot.data() + preAckBytes, winGot.size() - preAckBytes)) break;
            const uint64_t finAck = fsz;
            if (!NetworkSendExact(cliWin, &finAck, sizeof(finAck))) break;
            winRecvOk = true;
        } while (false);
        if (!winRecvOk) shutdown(cliWin, SD_BOTH);
    });
    winSendOk = NetworkSendFileAckPaced(srvWin, srcPath.string().c_str());
    winRecvTh.join();
    closesocket(srvWin);
    closesocket(cliWin);
    TEST_CHECK(winSendOk && winRecvOk && winGot == payload);
    return true;
}

class LogCaptureGuard {
public:
    LogCaptureGuard()
    {
        DiagLog_SetPrintfTestSinkForTest(&LogCaptureGuard::SinkFn, this);
    }
    ~LogCaptureGuard()
    {
        DiagLog_SetPrintfTestSinkForTest(nullptr, nullptr);
    }
    LogCaptureGuard(const LogCaptureGuard&) = delete;
    LogCaptureGuard& operator=(const LogCaptureGuard&) = delete;

    void Clear()
    {
        std::lock_guard<std::mutex> lk(mu_);
        lines_.clear();
    }

    bool HasRegex(const char* pattern) const
    {
        if (!pattern) return false;
        const std::regex re(pattern);
        std::lock_guard<std::mutex> lk(mu_);
        for (const std::string& line : lines_) {
            if (std::regex_search(line, re)) return true;
        }
        return false;
    }

    bool FindLastMatch(const char* pattern, std::smatch* outMatch) const
    {
        if (!pattern || !outMatch) return false;
        const std::regex re(pattern);
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = lines_.rbegin(); it != lines_.rend(); ++it) {
            if (std::regex_search(*it, *outMatch, re)) {
                return true;
            }
        }
        return false;
    }

private:
    static void SinkFn(const char* /*category*/, const char* body, void* ctx)
    {
        auto* self = static_cast<LogCaptureGuard*>(ctx);
        if (!self || !body) return;
        std::lock_guard<std::mutex> lk(self->mu_);
        self->lines_.emplace_back(body);
    }

    mutable std::mutex mu_;
    std::vector<std::string> lines_;
};

struct DeltaTestSeamsGuard {
    ~DeltaTestSeamsGuard()
    {
        SaveDelta_SetBlockWriteFailOnceForTest(false);
        SaveDelta_SetInitialBlockStreamOffsetForTest(0ULL);
        SaveDelta_SetMaxRecipeBytesForTest(0ULL);
        SaveDelta_SetMaxBlocksStreamBytesForTest(0ULL);
    }
};

struct ScopedThreadJoin {
    std::thread th;
    SOCKET wakeSock = INVALID_SOCKET;
    void Join()
    {
        if (th.joinable()) th.join();
    }
    ~ScopedThreadJoin()
    {
        if (th.joinable()) {
            if (wakeSock != INVALID_SOCKET) {
                NetworkShutdownSocket(wakeSock);
            }
            th.join();
        }
    }
};

bool WriteMultiEntryZip(const std::filesystem::path& zipPath,
                        const std::vector<std::pair<std::string, std::vector<uint8_t>>>& entries)
{
    std::error_code ec;
    if (zipPath.has_parent_path()) std::filesystem::create_directories(zipPath.parent_path(), ec);
    std::filesystem::remove(zipPath, ec);
    mz_zip_archive zip = {};
    const std::string zipUtf8 = TestPathToUtf8(zipPath);
    if (!mz_zip_writer_init_file_v2(&zip, zipUtf8.c_str(), 0, MZ_ZIP_FLAG_WRITE_ZIP64)) return false;
    bool ok = true;
    for (const auto& kv : entries) {
        const void* ptr = kv.second.empty() ? static_cast<const void*>("") : kv.second.data();
        if (mz_zip_writer_add_mem(&zip, kv.first.c_str(), ptr, kv.second.size(), MZ_DEFAULT_COMPRESSION) == 0) {
            ok = false;
            break;
        }
    }
    if (ok) ok = (mz_zip_writer_finalize_archive(&zip) != 0);
    mz_zip_writer_end(&zip);
    return ok;
}

uint64_t TestFnv64(const uint8_t* data, size_t len)
{
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t TestBlockCompositeHash(const uint8_t* data, size_t len)
{
    const uint32_t crc = static_cast<uint32_t>(mz_crc32(MZ_CRC32_INIT, data, len));
    uint32_t fnv = 2166136261u;
    for (size_t i = 0; i < len; ++i) {
        fnv ^= static_cast<uint32_t>(data[i]);
        fnv *= 16777619u;
    }
    return (static_cast<uint64_t>(fnv) << 32) | static_cast<uint64_t>(crc);
}

std::vector<uint8_t> BuildCustomBlockSizeManifest(const std::string& relPath,
                                                  const std::vector<uint8_t>& content,
                                                  uint32_t blockSize)
{
    RawBytesBuilder b;
    b.Append("RPMPDLT1", 8);
    b.PutU32(blockSize);
    b.PutU32(1u);
    b.PutU16(static_cast<uint16_t>(relPath.size()));
    b.Append(relPath.data(), relPath.size());
    b.PutU64(static_cast<uint64_t>(content.size()));
    const uint32_t crc = static_cast<uint32_t>(mz_crc32(MZ_CRC32_INIT, content.data(), content.size()));
    const uint64_t fnv = TestFnv64(content.data(), content.size());
    b.PutU32(crc);
    b.PutU64(fnv);
    std::vector<uint64_t> hashes;
    if (content.size() >= SAVE_DELTA_BLOCK_THRESHOLD && blockSize > 0u) {
        for (size_t off = 0; off < content.size(); off += blockSize) {
            const size_t n = std::min<size_t>(blockSize, content.size() - off);
            hashes.push_back(TestBlockCompositeHash(content.data() + off, n));
        }
    }
    b.PutU32(static_cast<uint32_t>(hashes.size()));
    for (uint64_t bh : hashes) b.PutU64(bh);
    return b.out;
}

bool ZipContainsEntry(const std::filesystem::path& zipPath, const char* entryName)
{
    mz_zip_archive zip = {};
    const std::string zipUtf8 = TestPathToUtf8(zipPath);
    if (!mz_zip_reader_init_file(&zip, zipUtf8.c_str(), 0)) return false;
    const bool found = (mz_zip_reader_locate_file(&zip, entryName, nullptr, 0) >= 0);
    mz_zip_reader_end(&zip);
    return found;
}

bool SubTest_NetAudit_SaveDeltaBoundariesAndFaults()
{
    namespace fs = std::filesystem;
    DeltaTestSeamsGuard seamsGuard;
    LogCaptureGuard logs;

    std::error_code ec;
    const fs::path root = fs::path(g_mockBaseDir) / "net_audit_delta_bounds";
    fs::remove_all(root, ec);
    struct TempCleanup {
        fs::path p;
        ~TempCleanup() { std::error_code e; fs::remove_all(p, e); }
    } cleanup{ root };

    // 1. #28 1st-block partial fwrite failure -> rollback + fatalIoError + clean cleanup
    {
        const fs::path baseDir = root / "wfail_base";
        const fs::path newDir  = root / "wfail_new";
        const fs::path zipPath = root / "wfail.zip";
        const auto baseData = MakeDeterministicPattern(5u * SAVE_DELTA_BLOCK_SIZE, 0x1010u);
        auto newData = baseData;
        newData[11] ^= 0xFFu; // Modify block #0 so 1st changed block triggers injected partial write
        TEST_CHECK(WriteBytesFile(baseDir / "patch.bin", baseData));
        TEST_CHECK(WriteBytesFile(newDir / "patch.bin", newData));

        std::vector<uint8_t> manBytes;
        SaveDeltaManifest man = {};
        TEST_CHECK(SaveDelta_BuildManifest(baseDir.string().c_str(), manBytes));
        TEST_CHECK(SaveDelta_ParseManifest(manBytes.data(), manBytes.size(), &man));

        logs.Clear();
        SaveDelta_SetBlockWriteFailOnceForTest(true);
        SaveDeltaStats st = {};
        TEST_CHECK(!SaveDelta_PackZip(newDir.string().c_str(), &man, zipPath.string().c_str(), &st));
        TEST_CHECK(!fs::exists(zipPath, ec));
        fs::path tmpBlocks = zipPath;
        tmpBlocks += L".blocks.tmp";
        TEST_CHECK(!fs::exists(tmpBlocks, ec));
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+abort_file\s+file=\[patch\.bin\]\s+reason=write_err\s+changed=1/5\s+maxChanged=4\s+fatal=1)"));
    }

    // 2. INT64_MAX block stream overflow -> non-fatal early abort + fallback to FULL_FROM_ZIP
    {
        const fs::path baseDir = root / "i64_base";
        const fs::path newDir  = root / "i64_new";
        const fs::path outDir  = root / "i64_out";
        const fs::path zipPath = root / "i64.zip";
        const auto keepData = MakeDeterministicPattern(4096u, 0x2010u);
        const auto baseBig  = MakeDeterministicPattern(5u * SAVE_DELTA_BLOCK_SIZE, 0x2020u);
        auto newBig = baseBig;
        newBig[SAVE_DELTA_BLOCK_SIZE + 5u] ^= 0xAAu;
        TEST_CHECK(WriteBytesFile(baseDir / "keep.bin", keepData));
        TEST_CHECK(WriteBytesFile(baseDir / "big.bin", baseBig));
        TEST_CHECK(WriteBytesFile(newDir / "keep.bin", keepData));
        TEST_CHECK(WriteBytesFile(newDir / "big.bin", newBig));

        std::vector<uint8_t> manBytes;
        SaveDeltaManifest man = {};
        TEST_CHECK(SaveDelta_BuildManifest(baseDir.string().c_str(), manBytes));
        TEST_CHECK(SaveDelta_ParseManifest(manBytes.data(), manBytes.size(), &man));

        logs.Clear();
        SaveDelta_SetInitialBlockStreamOffsetForTest(static_cast<uint64_t>(INT64_MAX) - 1024ULL);
        SaveDeltaStats packSt = {}, applySt = {};
        TEST_CHECK(SaveDelta_PackZip(newDir.string().c_str(), &man, zipPath.string().c_str(), &packSt));
        TEST_CHECK(packSt.usedDelta && packSt.skippedFiles == 1u && packSt.patchedFiles == 0u && packSt.fullFiles == 1u);
        TEST_CHECK(packSt.blockStreamBytes == 0ULL);
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+abort_file\s+file=\[big\.bin\]\s+reason=int64_cap\s+changed=1/5\s+maxChanged=4\s+fatal=0)"));
        TEST_CHECK(SaveDelta_ApplyZip(zipPath.string().c_str(), baseDir.string().c_str(), outDir.string().c_str(), &applySt));
        std::vector<uint8_t> gotKeep, gotBig;
        TEST_CHECK(ReadBytesFile(outDir / "keep.bin", gotKeep) && gotKeep == keepData);
        TEST_CHECK(ReadBytesFile(outDir / "big.bin", gotBig) && gotBig == newBig);
    }

    // 3. Exact 80% threshold boundaries, 256 KB threshold, and alternating multi-run merge
    {
        struct ThresholdCase {
            const char* name;
            size_t totalBlocks;
            size_t changedBlocks;
            bool expectPatched;
        };
        const ThresholdCase kCases[] = {
            { "c_4_of_5.bin",   5u,  4u, true  }, // 80% -> patch
            { "c_5_of_5.bin",   5u,  5u, false }, // 100% -> abort
            { "c_8_of_10.bin",  10u, 8u, true  }, // 80% -> patch
            { "c_9_of_10.bin",  10u, 9u, false }, // 90% -> abort
            { "c_12_of_16.bin", 16u, 12u, true }, // 75% -> patch
            { "c_3_of_4.bin",   4u,  3u, true  }, // 75% -> patch
            { "c_4_of_4.bin",   4u,  4u, false }, // 100% -> abort
        };
        const fs::path baseDir = root / "thr_base";
        const fs::path newDir  = root / "thr_new";
        const fs::path outDir  = root / "thr_out";
        const fs::path zipPath = root / "thr.zip";

        uint32_t seed = 0x3000u;
        uint32_t expectPatchedCases = 0u;
        uint32_t expectAbortCases = 0u;
        for (const ThresholdCase& tc : kCases) {
            if (tc.expectPatched) ++expectPatchedCases;
            else ++expectAbortCases;
            const auto b = MakeDeterministicPattern(tc.totalBlocks * SAVE_DELTA_BLOCK_SIZE, ++seed);
            auto n = b;
            for (size_t k = 0; k < tc.changedBlocks; ++k) {
                n[k * SAVE_DELTA_BLOCK_SIZE + 13u] ^= 0x5Au;
            }
            TEST_CHECK(WriteBytesFile(baseDir / tc.name, b));
            TEST_CHECK(WriteBytesFile(newDir / tc.name, n));
        }

        // Alternating multi-run merge: 8 blocks, mutate {1, 2, 5, 6} -> base runs {0}, {3,4}, {7}
        const auto altBase = MakeDeterministicPattern(8u * SAVE_DELTA_BLOCK_SIZE, 0x3500u);
        auto altNew = altBase;
        static const size_t kAltMutateBlocks[] = { 1u, 2u, 5u, 6u };
        for (size_t idx : kAltMutateBlocks) altNew[idx * SAVE_DELTA_BLOCK_SIZE + 3u] ^= 0xC3u;
        TEST_CHECK(WriteBytesFile(baseDir / "alt_runs.bin", altBase));
        TEST_CHECK(WriteBytesFile(newDir / "alt_runs.bin", altNew));

        // 262143 B (no block hashes) vs 262144 B (SAVE_DELTA_BLOCK_THRESHOLD -> 4 block hashes)
        const auto below256 = MakeDeterministicPattern(static_cast<size_t>(SAVE_DELTA_BLOCK_THRESHOLD) - 1u, 0x3600u);
        const auto exact256 = MakeDeterministicPattern(static_cast<size_t>(SAVE_DELTA_BLOCK_THRESHOLD), 0x3601u);
        TEST_CHECK(WriteBytesFile(baseDir / "below_256k.bin", below256));
        TEST_CHECK(WriteBytesFile(baseDir / "exact_256k.bin", exact256));
        TEST_CHECK(WriteBytesFile(newDir / "below_256k.bin", below256));
        TEST_CHECK(WriteBytesFile(newDir / "exact_256k.bin", exact256));

        std::vector<uint8_t> manBytes;
        SaveDeltaManifest man = {};
        TEST_CHECK(SaveDelta_BuildManifest(baseDir.string().c_str(), manBytes));
        TEST_CHECK(SaveDelta_ParseManifest(manBytes.data(), manBytes.size(), &man));
        bool checkedBelow = false, checkedExact = false;
        for (const SaveDeltaFileEntry& fe : man.files) {
            if (fe.relPath == "below_256k.bin") {
                TEST_CHECK(fe.blockHashes.empty());
                checkedBelow = true;
            } else if (fe.relPath == "exact_256k.bin") {
                TEST_CHECK(fe.blockHashes.size() == 4u);
                checkedExact = true;
            }
        }
        TEST_CHECK(checkedBelow && checkedExact);

        logs.Clear();
        SaveDeltaStats packSt = {}, applySt = {};
        TEST_CHECK(SaveDelta_PackZip(newDir.string().c_str(), &man, zipPath.string().c_str(), &packSt));
        // Patched: 4/5, 8/10, 12/16, 3/4 + alt_runs = 5; Full (aborted): 5/5, 9/10, 4/4 = 3; Skipped: below+exact = 2
        TEST_CHECK(packSt.usedDelta && packSt.skippedFiles == 2u &&
                   packSt.patchedFiles == (expectPatchedCases + 1u) && packSt.fullFiles == expectAbortCases);
        TEST_CHECK(packSt.aborts80 == expectAbortCases);
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+abort_file\s+file=\[c_5_of_5\.bin\]\s+reason=exceeded_80pct\b)"));
        TEST_CHECK(SaveDelta_ApplyZip(zipPath.string().c_str(), baseDir.string().c_str(), outDir.string().c_str(), &applySt));
        TEST_CHECK(applySt.usedDelta && applySt.patchedFiles == (expectPatchedCases + 1u) &&
                   applySt.fullFiles == expectAbortCases && applySt.skippedFiles == 2u);
        std::vector<uint8_t> gotAlt;
        TEST_CHECK(ReadBytesFile(outDir / "alt_runs.bin", gotAlt) && gotAlt == altNew);
    }

    // 4. Non-default manifest blockSize (4096, 131072, and 1048576 parse check)
    static const uint32_t kCustomBlkSizes[] = { 4096u, 131072u };
    for (uint32_t blkSz : kCustomBlkSizes) {
        const fs::path baseDir = root / ("bs_base_" + std::to_string(blkSz));
        const fs::path newDir  = root / ("bs_new_" + std::to_string(blkSz));
        const fs::path outDir  = root / ("bs_out_" + std::to_string(blkSz));
        const fs::path zipPath = root / ("bs_" + std::to_string(blkSz) + ".zip");
        const auto baseData = MakeDeterministicPattern(512u * 1024u, 0x4100u + blkSz);
        auto newData = baseData;
        newData[blkSz + 17u] ^= 0x77u;
        TEST_CHECK(WriteBytesFile(baseDir / "custom.bin", baseData));
        TEST_CHECK(WriteBytesFile(newDir / "custom.bin", newData));

        const auto rawMan = BuildCustomBlockSizeManifest("custom.bin", baseData, blkSz);
        SaveDeltaManifest man = {};
        TEST_CHECK(SaveDelta_ParseManifest(rawMan.data(), rawMan.size(), &man));
        TEST_CHECK(man.blockSize == blkSz && man.files.size() == 1u && !man.files[0].blockHashes.empty());

        SaveDeltaStats pSt = {}, aSt = {};
        TEST_CHECK(SaveDelta_PackZip(newDir.string().c_str(), &man, zipPath.string().c_str(), &pSt));
        TEST_CHECK(pSt.usedDelta && pSt.patchedFiles == 1u && pSt.reusedBytes == baseData.size() - blkSz);
        TEST_CHECK(SaveDelta_ApplyZip(zipPath.string().c_str(), baseDir.string().c_str(), outDir.string().c_str(), &aSt));
        std::vector<uint8_t> got;
        TEST_CHECK(ReadBytesFile(outDir / "custom.bin", got) && got == newData);
    }
    {
        const auto bigBlkData = MakeDeterministicPattern(1024u * 1024u, 0x4999u);
        const auto rawMan1M = BuildCustomBlockSizeManifest("m1.bin", bigBlkData, 1048576u);
        SaveDeltaManifest man1M = {};
        TEST_CHECK(SaveDelta_ParseManifest(rawMan1M.data(), rawMan1M.size(), &man1M));
        TEST_CHECK(man1M.blockSize == 1048576u && man1M.files.size() == 1u && man1M.files[0].blockHashes.size() == 1u);
    }

    // 5. 0-byte files (unchanged, new, 0 -> 512 KB grow, 512 KB -> 0 shrink)
    {
        const fs::path baseDir = root / "zero_base";
        const fs::path newDir  = root / "zero_new";
        const fs::path outDir  = root / "zero_out";
        const fs::path zipPath = root / "zero.zip";
        const std::vector<uint8_t> emptyBuf;
        const auto bigBuf = MakeDeterministicPattern(512u * 1024u, 0x5100u);
        TEST_CHECK(WriteBytesFile(baseDir / "same0.bin", emptyBuf));
        TEST_CHECK(WriteBytesFile(baseDir / "grow0.bin", emptyBuf));
        TEST_CHECK(WriteBytesFile(baseDir / "shrink0.bin", bigBuf));

        TEST_CHECK(WriteBytesFile(newDir / "same0.bin", emptyBuf));
        TEST_CHECK(WriteBytesFile(newDir / "new0.bin", emptyBuf));
        TEST_CHECK(WriteBytesFile(newDir / "grow0.bin", bigBuf));
        TEST_CHECK(WriteBytesFile(newDir / "shrink0.bin", emptyBuf));

        std::vector<uint8_t> manBytes;
        SaveDeltaManifest man = {};
        TEST_CHECK(SaveDelta_BuildManifest(baseDir.string().c_str(), manBytes));
        TEST_CHECK(SaveDelta_ParseManifest(manBytes.data(), manBytes.size(), &man));
        SaveDeltaStats pSt = {}, aSt = {};
        TEST_CHECK(SaveDelta_PackZip(newDir.string().c_str(), &man, zipPath.string().c_str(), &pSt));
        TEST_CHECK(pSt.usedDelta && pSt.skippedFiles == 1u && pSt.fullFiles == 3u && pSt.patchedFiles == 0u);
        TEST_CHECK(SaveDelta_ApplyZip(zipPath.string().c_str(), baseDir.string().c_str(), outDir.string().c_str(), &aSt));
        std::vector<uint8_t> g1, g2, g3, g4;
        TEST_CHECK(ReadBytesFile(outDir / "same0.bin", g1) && g1.empty());
        TEST_CHECK(ReadBytesFile(outDir / "new0.bin", g2) && g2.empty());
        TEST_CHECK(ReadBytesFile(outDir / "grow0.bin", g3) && g3 == bigBuf);
        TEST_CHECK(ReadBytesFile(outDir / "shrink0.bin", g4) && g4.empty());
    }

    // 6. Zero-reuse unrelated map (P1 #3) -> standard full ZIP, usedDelta=false, reason=zero_reuse
    {
        const fs::path baseDir = root / "zr_base";
        const fs::path newDir  = root / "zr_new";
        const fs::path outDir  = root / "zr_out";
        const fs::path zipPath = root / "zr.zip";
        const auto mapA1 = MakeDeterministicPattern(320u * 1024u, 0x6001u);
        const auto mapA2 = MakeDeterministicPattern(16u * 1024u, 0x6002u);
        const auto mapB1 = MakeDeterministicPattern(320u * 1024u, 0x7001u);
        const auto mapB2 = MakeDeterministicPattern(16u * 1024u, 0x7002u);
        TEST_CHECK(WriteBytesFile(baseDir / "buildings.bin", mapA1));
        TEST_CHECK(WriteBytesFile(baseDir / "header.bin", mapA2));
        TEST_CHECK(WriteBytesFile(newDir / "buildings.bin", mapB1));
        TEST_CHECK(WriteBytesFile(newDir / "header.bin", mapB2));

        std::vector<uint8_t> manBytes;
        SaveDeltaManifest man = {};
        TEST_CHECK(SaveDelta_BuildManifest(baseDir.string().c_str(), manBytes));
        TEST_CHECK(SaveDelta_ParseManifest(manBytes.data(), manBytes.size(), &man));

        SaveDeltaStats pSt = {}, aSt = {};
        TEST_CHECK(SaveDelta_PackZip(newDir.string().c_str(), &man, zipPath.string().c_str(), &pSt));
        TEST_CHECK(!pSt.usedDelta && pSt.reason == "zero_reuse");
        TEST_CHECK(pSt.reusedBytes == 0ULL && pSt.skippedFiles == 0u && pSt.patchedFiles == 0u && pSt.fullFiles == 2u);
        TEST_CHECK(pSt.rawBytes == mapB1.size() + mapB2.size());
        TEST_CHECK(!ZipContainsEntry(zipPath, "__republicmp_delta_v1.bin"));
        TEST_CHECK(!ZipContainsEntry(zipPath, "__republicmp_blocks.bin"));

        TEST_CHECK(SaveDelta_ApplyZip(zipPath.string().c_str(), baseDir.string().c_str(), outDir.string().c_str(), &aSt));
        TEST_CHECK(!aSt.usedDelta && aSt.rawBytes == pSt.rawBytes && aSt.totalFiles == 2u && aSt.fullFiles == 2u);
        std::vector<uint8_t> got1, got2;
        TEST_CHECK(ReadBytesFile(outDir / "buildings.bin", got1) && got1 == mapB1);
        TEST_CHECK(ReadBytesFile(outDir / "header.bin", got2) && got2 == mapB2);
    }

    // 7. recipe_cap fallback (P2 #1) + cancelFlag responsiveness (P2 #4)
    {
        const fs::path baseDir = root / "rcap_base";
        const fs::path newDir  = root / "rcap_new";
        const fs::path outDir  = root / "rcap_out";
        const fs::path zipPath = root / "rcap.zip";
        const auto d1 = MakeDeterministicPattern(8192u, 0x8001u);
        const auto d2 = MakeDeterministicPattern(8192u, 0x8002u);
        TEST_CHECK(WriteBytesFile(baseDir / "file_one.bin", d1));
        TEST_CHECK(WriteBytesFile(baseDir / "file_two.bin", d2));
        TEST_CHECK(WriteBytesFile(newDir / "file_one.bin", d1));
        TEST_CHECK(WriteBytesFile(newDir / "file_two.bin", d2));

        std::vector<uint8_t> manBytes;
        SaveDeltaManifest man = {};
        TEST_CHECK(SaveDelta_BuildManifest(baseDir.string().c_str(), manBytes));
        TEST_CHECK(SaveDelta_ParseManifest(manBytes.data(), manBytes.size(), &man));

        SaveDelta_SetMaxRecipeBytesForTest(32ULL);
        SaveDeltaStats pSt = {};
        TEST_CHECK(SaveDelta_PackZip(newDir.string().c_str(), &man, zipPath.string().c_str(), &pSt));
        SaveDelta_SetMaxRecipeBytesForTest(0ULL);
        TEST_CHECK(!pSt.usedDelta && pSt.reason == "recipe_cap" && pSt.rawBytes == 16384ULL && pSt.fullFiles == 2u);
        TEST_CHECK(SaveDelta_ApplyZip(zipPath.string().c_str(), baseDir.string().c_str(), outDir.string().c_str()));

        volatile bool cancel = true;
        logs.Clear();
        std::vector<uint8_t> cancelMan;
        TEST_CHECK(!SaveDelta_BuildManifest(baseDir.string().c_str(), cancelMan, &cancel));
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+manifest_build\s+role=CLIENT\s+reason=cancelled\b)"));
        TEST_CHECK(!SaveDelta_PackZip(newDir.string().c_str(), &man, (root / "cancel.zip").string().c_str(), nullptr, nullptr, nullptr, &cancel));
        SaveDeltaStats cancelApply = {};
        TEST_CHECK(!SaveDelta_ApplyZip(zipPath.string().c_str(), baseDir.string().c_str(),
                                       (root / "cancel_out").string().c_str(), &cancelApply, nullptr, nullptr, &cancel));
        TEST_CHECK(cancelApply.errorCode == "cancelled");
    }
    return true;
}

bool SubTest_NetAudit_SaveDeltaEdgeCasesAndSecurity()
{
    namespace fs = std::filesystem;
    DeltaTestSeamsGuard seamsGuard;
    LogCaptureGuard logs;

    std::error_code ec;
    const fs::path root = fs::path(g_mockBaseDir) / "net_audit_delta_sec";
    fs::remove_all(root, ec);
    struct TempCleanup {
        fs::path p;
        ~TempCleanup() { std::error_code e; fs::remove_all(p, e); }
    } cleanup{ root };

    // 1. Exclusively locked file -> BuildManifest skips (skippedUnreadable=1), PackZip fails cleanly
    {
        const fs::path lockDir = root / "locked_dir";
        const fs::path lockZip = root / "locked.zip";
        const auto okBytes = MakeDeterministicPattern(2048u, 0x9100u);
        TEST_CHECK(WriteBytesFile(lockDir / "good.bin", okBytes));
        const fs::path lockedPath = lockDir / "locked.bin";
        HANDLE hLock = CreateFileW(lockedPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0u,
                                   nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        TEST_CHECK(hLock != INVALID_HANDLE_VALUE);
        struct HandleCloser {
            HANDLE h = INVALID_HANDLE_VALUE;
            ~HandleCloser() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
        } lockCloser{ hLock };
        DWORD written = 0;
        const char stub[4] = { 'L', 'O', 'C', 'K' };
        TEST_CHECK(WriteFile(hLock, stub, sizeof(stub), &written, nullptr) != FALSE);

        logs.Clear();
        std::vector<uint8_t> manBytes;
        SaveDeltaManifest man = {};
        TEST_CHECK(SaveDelta_BuildManifest(lockDir.string().c_str(), manBytes));
        TEST_CHECK(SaveDelta_ParseManifest(manBytes.data(), manBytes.size(), &man));
        TEST_CHECK(man.files.size() == 1u && man.files[0].relPath == "good.bin");
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+manifest_build\s+role=CLIENT\s+reason=ok\s+dirExists=1\s+files=1\s+skippedUnreadable=1\b)"));

        TEST_CHECK(!SaveDelta_PackZip(lockDir.string().c_str(), &man, lockZip.string().c_str()));
        TEST_CHECK(!fs::exists(lockZip, ec));
        fs::path tmpBlocks = lockZip;
        tmpBlocks += L".blocks.tmp";
        TEST_CHECK(!fs::exists(tmpBlocks, ec));

        CloseHandle(lockCloser.h);
        lockCloser.h = INVALID_HANDLE_VALUE;
        SaveDeltaStats unlockedSt = {};
        TEST_CHECK(SaveDelta_PackZip(lockDir.string().c_str(), &man, lockZip.string().c_str(), &unlockedSt));
        TEST_CHECK(unlockedSt.usedDelta && unlockedSt.skippedFiles == 1u && unlockedSt.fullFiles == 1u);
    }

    // 2. >240-byte UTF-8 relative path (82x U+2605 = 246 UTF-8 bytes, 82 wchars < MAX_PATH)
    {
        const fs::path longDir = root / "long_utf8";
        const fs::path longZip = root / "long_utf8.zip";
        const auto normalData = MakeDeterministicPattern(1024u, 0x9200u);
        TEST_CHECK(WriteBytesFile(longDir / "ok.bin", normalData));
        std::wstring starName(82u, L'\u2605');
        starName += L".bin";
        TEST_CHECK(WriteBytesFile(longDir / starName, normalData));

        std::vector<uint8_t> manBytes;
        SaveDeltaManifest man = {};
        TEST_CHECK(SaveDelta_BuildManifest(longDir.string().c_str(), manBytes));
        TEST_CHECK(SaveDelta_ParseManifest(manBytes.data(), manBytes.size(), &man));
        TEST_CHECK(man.files.size() == 1u && man.files[0].relPath == "ok.bin");

        SaveDeltaStats st = {};
        TEST_CHECK(SaveDelta_PackZip(longDir.string().c_str(), &man, longZip.string().c_str(), &st));
        TEST_CHECK(!st.usedDelta && st.reason == "collect_fallback" && st.fullFiles == 2u);
    }

    // 3. >4096 files (4097 files) -> BuildManifest caps at 4096, PackZip collect_fallback packs all 4097
    {
        const fs::path manyDir = root / "many_4097";
        const fs::path manyZip = root / "many_4097.zip";
        const fs::path manyOut = root / "many_4097_out";
        fs::create_directories(manyDir, ec);
        for (int i = 0; i < 4097; ++i) {
            char name[32] = {};
            _snprintf_s(name, sizeof(name), _TRUNCATE, "f_%04d.bin", i);
            FILE* f = nullptr;
            const fs::path p = manyDir / name;
            TEST_CHECK(_wfopen_s(&f, p.c_str(), L"wb") == 0 && f != nullptr);
            fclose(f);
        }
        std::vector<uint8_t> manBytes;
        SaveDeltaManifest man = {};
        TEST_CHECK(SaveDelta_BuildManifest(manyDir.string().c_str(), manBytes));
        TEST_CHECK(SaveDelta_ParseManifest(manBytes.data(), manBytes.size(), &man));
        TEST_CHECK(man.files.size() == 4096u);

        SaveDeltaStats packSt = {}, applySt = {};
        TEST_CHECK(SaveDelta_PackZip(manyDir.string().c_str(), &man, manyZip.string().c_str(), &packSt));
        TEST_CHECK(!packSt.usedDelta && packSt.reason == "collect_fallback" && packSt.fullFiles == 4097u);
        TEST_CHECK(SaveDelta_ApplyZip(manyZip.string().c_str(), "", manyOut.string().c_str(), &applySt));
        TEST_CHECK(!applySt.usedDelta && applySt.totalFiles == 4097u);
    }

    // 4. > SAVE_DELTA_MAX_MANIFEST (1 MB) -> BuildManifest returns true with empty manifest + budget_exceeded
    {
        const fs::path budDir = root / "budget_1mb";
        fs::create_directories(budDir, ec);
        const std::wstring prefix(76u, L'\u2605'); // 228 UTF-8 bytes + "_0000.bin" (9 B) = 237 B <= 240
        for (int i = 0; i < 4000; ++i) {
            wchar_t suf[16] = {};
            _snwprintf_s(suf, sizeof(suf) / sizeof(suf[0]), _TRUNCATE, L"_%04d.bin", i);
            FILE* f = nullptr;
            const fs::path p = budDir / (prefix + suf);
            TEST_CHECK(_wfopen_s(&f, p.c_str(), L"wb") == 0 && f != nullptr);
            fclose(f);
        }
        logs.Clear();
        std::vector<uint8_t> manBytes;
        TEST_CHECK(SaveDelta_BuildManifest(budDir.string().c_str(), manBytes));
        TEST_CHECK(manBytes.empty());
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+manifest_build\s+role=CLIENT\s+reason=budget_exceeded\s+dirExists=1\s+files=0\b.*\bbytes=0\b)"));
    }

    // 5. ParseManifest malformed & boundary errors (incl. nullptr+100 P2 #2)
    {
        SaveDeltaManifest m = {};
        const char* err = "";
        TEST_CHECK(!SaveDelta_ParseManifest(nullptr, 100u, &m, &err) && err != nullptr && strcmp(err, "bounds") == 0);
        TEST_CHECK(SaveDelta_ParseManifest(nullptr, 0u, &m, &err) && err != nullptr && strcmp(err, "none") == 0 && m.files.empty());

        const std::vector<uint8_t> badMagic = { 'B', 'A', 'D', 'M', 'A', 'G', 'I', 'C', 0, 0, 0, 0, 0, 0, 0, 0 };
        TEST_CHECK(!SaveDelta_ParseManifest(badMagic.data(), badMagic.size(), &m, &err) && err != nullptr && strcmp(err, "bad_magic") == 0);

        const auto badBlkLo = BuildRawManifestSingleFile(4095u, 1u, "a.bin", 16ULL, 0u, 0u);
        TEST_CHECK(!SaveDelta_ParseManifest(badBlkLo.data(), badBlkLo.size(), &m, &err) && err != nullptr && strcmp(err, "bad_blksize") == 0);
        const auto badBlkHi = BuildRawManifestSingleFile(1048577u, 1u, "a.bin", 16ULL, 0u, 0u);
        TEST_CHECK(!SaveDelta_ParseManifest(badBlkHi.data(), badBlkHi.size(), &m, &err) && err != nullptr && strcmp(err, "bad_blksize") == 0);

        auto trailing = BuildRawManifestSingleFile(SAVE_DELTA_BLOCK_SIZE, 1u, "a.bin", 16ULL, 0u, 0u);
        trailing.push_back(0x99u);
        TEST_CHECK(!SaveDelta_ParseManifest(trailing.data(), trailing.size(), &m, &err) && err != nullptr && strcmp(err, "bounds") == 0);

        std::vector<uint8_t> oversize(SAVE_DELTA_MAX_MANIFEST + 1u, 0u);
        TEST_CHECK(!SaveDelta_ParseManifest(oversize.data(), oversize.size(), &m, &err) && err != nullptr && strcmp(err, "oversize") == 0);

        const char* kBadPaths[] = { "a\\b.bin", "C:a.bin", "a//b.bin", "a/", "__republicmp_delta_v1.bin" };
        for (const char* bp : kBadPaths) {
            const auto bm = BuildRawManifestSingleFile(SAVE_DELTA_BLOCK_SIZE, 1u, bp, 16ULL, 0u, 0u);
            TEST_CHECK(!SaveDelta_ParseManifest(bm.data(), bm.size(), &m, &err) && err != nullptr && strcmp(err, "path") == 0);
        }
    }

    // 6. Malformed recipes (count=0, op=3, source=2, run.length=0, duplicate case-colliding relPath)
    {
        const fs::path baseDir = root / "rec_base";
        const fs::path outDir  = root / "rec_out";
        TEST_CHECK(WriteBytesFile(baseDir / "a.bin", MakeDeterministicPattern(1024u, 0xA001u)));

        RawBytesBuilder emptyRec;
        emptyRec.Append("RPMPDZIP", 8);
        emptyRec.PutU32(SAVE_DELTA_BLOCK_SIZE);
        emptyRec.PutU32(0u); // count == 0

        RawBytesBuilder badOp;
        badOp.Append("RPMPDZIP", 8);
        badOp.PutU32(SAVE_DELTA_BLOCK_SIZE);
        badOp.PutU32(1u);
        badOp.PutU8(3u); // invalid op
        badOp.PutU16(5u);
        badOp.Append("a.bin", 5u);
        badOp.PutU64(16ULL);
        badOp.PutU32(0u);
        badOp.PutU64(0ULL);

        RawBytesBuilder dupRec;
        dupRec.Append("RPMPDZIP", 8);
        dupRec.PutU32(SAVE_DELTA_BLOCK_SIZE);
        dupRec.PutU32(2u);
        for (const char* nm : { "Data.bin", "data.bin" }) {
            dupRec.PutU8(0u);
            dupRec.PutU16(8u);
            dupRec.Append(nm, 8u);
            dupRec.PutU64(16ULL);
            dupRec.PutU32(0u);
            dupRec.PutU64(0ULL);
        }

        const std::vector<std::vector<uint8_t>> badRecs = {
            emptyRec.out,
            badOp.out,
            BuildRawPatchRecipeSingleFile("a.bin", 100ULL, 1u, { { 2u, 0ULL, 100u } }), // source == 2
            BuildRawPatchRecipeSingleFile("a.bin", 100ULL, 2u, { { 0u, 0ULL, 0u }, { 0u, 0ULL, 100u } }), // run.length == 0
            dupRec.out,
        };
        for (size_t i = 0; i < badRecs.size(); ++i) {
            const fs::path zp = root / ("badrec_" + std::to_string(i) + ".zip");
            TEST_CHECK(WriteSingleEntryZip(zp, "__republicmp_delta_v1.bin", badRecs[i].data(), badRecs[i].size()));
            SaveDeltaStats st = {};
            TEST_CHECK(!SaveDelta_ApplyZip(zp.string().c_str(), baseDir.string().c_str(), outDir.string().c_str(), &st));
            TEST_CHECK(st.errorCode == "recipe_parse");
        }
    }

    // 7. ApplyZip P1 #2 blocks stream checks: missing, < maxBlockEnd, > cap (zip-bomb), unused blocks skipped
    {
        const fs::path baseDir = root / "blk_base";
        const fs::path outDir  = root / "blk_out";
        const auto baseA = MakeDeterministicPattern(4096u, 0xB001u);
        TEST_CHECK(WriteBytesFile(baseDir / "a.bin", baseA));

        const auto needBlocksRecipe = BuildRawPatchRecipeSingleFile(
            "a.bin", 2048ULL, 1u, { { 1u, 0ULL, 2048u } }); // DELTA_SRC_BLOCK_STREAM [0..2048)

        // (a) Missing __republicmp_blocks.bin
        const fs::path missZip = root / "miss_blk.zip";
        TEST_CHECK(WriteSingleEntryZip(missZip, "__republicmp_delta_v1.bin",
                                       needBlocksRecipe.data(), needBlocksRecipe.size()));
        SaveDeltaStats missSt = {};
        TEST_CHECK(!SaveDelta_ApplyZip(missZip.string().c_str(), baseDir.string().c_str(), outDir.string().c_str(), &missSt));
        TEST_CHECK(missSt.errorCode == "missing_blocks");

        // (b) Undersized __republicmp_blocks.bin (< maxBlockEnd)
        const fs::path shortZip = root / "short_blk.zip";
        TEST_CHECK(WriteMultiEntryZip(shortZip, {
            { "__republicmp_delta_v1.bin", needBlocksRecipe },
            { "__republicmp_blocks.bin", std::vector<uint8_t>(512u, 0x11u) },
        }));
        SaveDeltaStats shortSt = {};
        TEST_CHECK(!SaveDelta_ApplyZip(shortZip.string().c_str(), baseDir.string().c_str(), outDir.string().c_str(), &shortSt));
        TEST_CHECK(shortSt.errorCode == "blocks_size_cap");

        // (c) Oversized __republicmp_blocks.bin (> cap) rejected BEFORE extracting to disk!
        const fs::path bombBlkZip = root / "bomb_blk.zip";
        TEST_CHECK(WriteMultiEntryZip(bombBlkZip, {
            { "__republicmp_delta_v1.bin", needBlocksRecipe },
            { "__republicmp_blocks.bin", std::vector<uint8_t>(8192u, 0x22u) },
        }));
        SaveDelta_SetMaxBlocksStreamBytesForTest(4096ULL);
        SaveDeltaStats bombSt = {};
        TEST_CHECK(!SaveDelta_ApplyZip(bombBlkZip.string().c_str(), baseDir.string().c_str(), outDir.string().c_str(), &bombSt));
        TEST_CHECK(bombSt.errorCode == "blocks_size_cap");
        fs::path tmpApply = bombBlkZip;
        tmpApply += L".apply_blocks.tmp";
        TEST_CHECK(!fs::exists(tmpApply, ec));

        // (d) Unused __republicmp_blocks.bin skipped when recipe needs NO blocks (succeeds even under 4096 B cap!)
        RawBytesBuilder copyOnlyRec;
        copyOnlyRec.Append("RPMPDZIP", 8);
        copyOnlyRec.PutU32(SAVE_DELTA_BLOCK_SIZE);
        copyOnlyRec.PutU32(1u);
        copyOnlyRec.PutU8(0u); // DELTA_OP_COPY_FULL
        copyOnlyRec.PutU16(5u);
        copyOnlyRec.Append("a.bin", 5u);
        copyOnlyRec.PutU64(static_cast<uint64_t>(baseA.size()));
        copyOnlyRec.PutU32(static_cast<uint32_t>(mz_crc32(MZ_CRC32_INIT, baseA.data(), baseA.size())));
        copyOnlyRec.PutU64(TestFnv64(baseA.data(), baseA.size()));
        const fs::path unusedBlkZip = root / "unused_blk.zip";
        TEST_CHECK(WriteMultiEntryZip(unusedBlkZip, {
            { "__republicmp_delta_v1.bin", copyOnlyRec.out },
            { "__republicmp_blocks.bin", std::vector<uint8_t>(8192u, 0x33u) },
        }));
        SaveDeltaStats unusedSt = {};
        TEST_CHECK(SaveDelta_ApplyZip(unusedBlkZip.string().c_str(), baseDir.string().c_str(), outDir.string().c_str(), &unusedSt));
        SaveDelta_SetMaxBlocksStreamBytesForTest(0ULL);
        TEST_CHECK(unusedSt.usedDelta && unusedSt.skippedFiles == 1u);
    }

    // 8. ApplyZip verify_fail on ALL 3 ops (FULL_FROM_ZIP, COPY_FULL, PATCH_BLOCKS), missing baseDir, same_dir guard
    {
        const fs::path baseDir = root / "vf_base";
        const fs::path outDir  = root / "vf_out";
        const auto fullData = MakeDeterministicPattern(2048u, 0xC001u);
        auto tamperedFull = fullData;
        tamperedFull[42] ^= 0xFFu;
        const auto copyData = MakeDeterministicPattern(4096u, 0xC002u);
        const auto patchBase = MakeDeterministicPattern(5u * SAVE_DELTA_BLOCK_SIZE, 0xC003u);
        auto patchNew = patchBase;
        patchNew[2u * SAVE_DELTA_BLOCK_SIZE + 9u] ^= 0xAAu;

        // Op 1: Tampered FULL_FROM_ZIP (same length, wrong CRC/FNV) -> verify_fail op=1 ioErr=0 + destDir wiped
        RawBytesBuilder recFull;
        recFull.Append("RPMPDZIP", 8);
        recFull.PutU32(SAVE_DELTA_BLOCK_SIZE);
        recFull.PutU32(1u);
        recFull.PutU8(1u); // DELTA_OP_FULL_FROM_ZIP
        recFull.PutU16(8u);
        recFull.Append("full.bin", 8u);
        recFull.PutU64(static_cast<uint64_t>(fullData.size()));
        recFull.PutU32(static_cast<uint32_t>(mz_crc32(MZ_CRC32_INIT, fullData.data(), fullData.size())));
        recFull.PutU64(TestFnv64(fullData.data(), fullData.size()));
        const fs::path fullBadZip = root / "full_bad.zip";
        TEST_CHECK(WriteMultiEntryZip(fullBadZip, {
            { "__republicmp_delta_v1.bin", recFull.out },
            { "full.bin", tamperedFull },
        }));
        logs.Clear();
        SaveDeltaStats vf1 = {};
        TEST_CHECK(!SaveDelta_ApplyZip(fullBadZip.string().c_str(), baseDir.string().c_str(), outDir.string().c_str(), &vf1));
        TEST_CHECK(!fs::exists(outDir / "full.bin", ec));
        TEST_CHECK(vf1.errorCode == "reconstruct" && vf1.failFile == "full.bin");
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+verify_fail\s+file=\[full\.bin\]\s+op=1\s+ioErr=0\s+size=2048/2048\s+crc=[0-9A-F]{8}/[0-9A-F]{8}\s+fnv=[0-9A-F]{16}/[0-9A-F]{16})"));

        // Pack a valid delta ZIP with COPY_FULL + PATCH_BLOCKS for op=0, op=2, missing baseDir, and same_dir tests
        const fs::path newDir = root / "vf_new";
        const fs::path validZip = root / "vf_valid.zip";
        TEST_CHECK(WriteBytesFile(baseDir / "copy.bin", copyData));
        TEST_CHECK(WriteBytesFile(baseDir / "patch.bin", patchBase));
        TEST_CHECK(WriteBytesFile(newDir / "copy.bin", copyData));
        TEST_CHECK(WriteBytesFile(newDir / "patch.bin", patchNew));
        std::vector<uint8_t> manBytes;
        SaveDeltaManifest man = {};
        TEST_CHECK(SaveDelta_BuildManifest(baseDir.string().c_str(), manBytes));
        TEST_CHECK(SaveDelta_ParseManifest(manBytes.data(), manBytes.size(), &man));
        TEST_CHECK(SaveDelta_PackZip(newDir.string().c_str(), &man, validZip.string().c_str()));

        // same_dir guard: baseDir == destDir MUST fail with err=same_dir and keep baseDir intact!
        SaveDeltaStats sameSt = {};
        TEST_CHECK(!SaveDelta_ApplyZip(validZip.string().c_str(), baseDir.string().c_str(), baseDir.string().c_str(), &sameSt));
        TEST_CHECK(sameSt.errorCode == "same_dir");
        std::vector<uint8_t> intact;
        TEST_CHECK(ReadBytesFile(baseDir / "copy.bin", intact) && intact == copyData);

        // Missing baseDir -> fails cleanly with verify_fail
        logs.Clear();
        SaveDeltaStats noBaseSt = {};
        TEST_CHECK(!SaveDelta_ApplyZip(validZip.string().c_str(), (root / "does_not_exist").string().c_str(),
                                       outDir.string().c_str(), &noBaseSt));
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+verify_fail\s+file=\[copy\.bin\]\s+op=0\s+ioErr=1\b)"));

        // Truncated base file for COPY_FULL (op=0) -> verify_fail op=0
        const fs::path truncCopyDir = root / "vf_trunc_copy";
        TEST_CHECK(WriteBytesFile(truncCopyDir / "copy.bin", std::vector<uint8_t>(100u, 0x01u)));
        TEST_CHECK(WriteBytesFile(truncCopyDir / "patch.bin", patchBase));
        logs.Clear();
        TEST_CHECK(!SaveDelta_ApplyZip(validZip.string().c_str(), truncCopyDir.string().c_str(), outDir.string().c_str()));
        TEST_CHECK(!fs::exists(outDir / "copy.bin", ec));
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+verify_fail\s+file=\[copy\.bin\]\s+op=0\s+ioErr=1\b)"));

        // Truncated base file for PATCH_BLOCKS (op=2) -> verify_fail op=2
        const fs::path truncPatchDir = root / "vf_trunc_patch";
        TEST_CHECK(WriteBytesFile(truncPatchDir / "copy.bin", copyData));
        TEST_CHECK(WriteBytesFile(truncPatchDir / "patch.bin", std::vector<uint8_t>(1024u, 0x02u)));
        logs.Clear();
        TEST_CHECK(!SaveDelta_ApplyZip(validZip.string().c_str(), truncPatchDir.string().c_str(), outDir.string().c_str()));
        TEST_CHECK(!fs::exists(outDir / "patch.bin", ec));
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+verify_fail\s+file=\[patch\.bin\]\s+op=2\s+ioErr=1\b)"));
    }

    // 9. save_zip.cpp UTF-8 IsSafeEntryName verification
    {
        const fs::path utf8Zip = root / "savezip_utf8.zip";
        const fs::path utf8Out = root / "savezip_utf8_out";
        const auto payload = MakeDeterministicPattern(512u, 0xD001u);
        const std::string u8Entry = "\xD0\x9A\xD0\xBE\xD0\xBE\xD0\xBF/\xD1\x84\xD0\xB0\xD0\xB9\xD0\xBB_\xE2\x98\x85.bin";
        TEST_CHECK(WriteSingleEntryZip(utf8Zip, u8Entry.c_str(), payload.data(), payload.size()));
        TEST_CHECK(UnzipToDirectory(utf8Zip.string().c_str(), utf8Out.string().c_str()));
        std::vector<uint8_t> got;
        const fs::path expectedPath = utf8Out / fs::path(L"\u041a\u043e\u043e\u043f") / fs::path(L"\u0444\u0430\u0439\u043b_\u2605.bin");
        TEST_CHECK(ReadBytesFile(expectedPath, got) && got == payload);

        const char* kUnsafeNames[] = { "../escape.bin", "/abs.bin", "C:/drive.bin", "sub/../../escape.bin" };
        for (size_t i = 0; i < sizeof(kUnsafeNames) / sizeof(kUnsafeNames[0]); ++i) {
            const fs::path badZip = root / ("unsafe_" + std::to_string(i) + ".zip");
            const std::string unsafeName(kUnsafeNames[i]);
            std::string placeholder(unsafeName.size(), 'Q');
            TEST_CHECK(!placeholder.empty());
            placeholder[0] = 'Z';
            TEST_CHECK(WriteSingleEntryZip(badZip, placeholder.c_str(), payload.data(), payload.size()));
            std::vector<uint8_t> zipBytes;
            TEST_CHECK(ReadBytesFile(badZip, zipBytes));
            size_t patched = 0;
            for (size_t pos = 0; pos + placeholder.size() <= zipBytes.size(); ++pos) {
                if (memcmp(zipBytes.data() + pos, placeholder.data(), placeholder.size()) == 0) {
                    memcpy(zipBytes.data() + pos, unsafeName.data(), unsafeName.size());
                    ++patched;
                    pos += placeholder.size() - 1u;
                }
            }
            TEST_CHECK(patched == 2u);
            TEST_CHECK(WriteBytesFile(badZip, zipBytes));
            TEST_CHECK(!UnzipToDirectory(badZip.string().c_str(), (root / "unsafe_out").string().c_str()));
        }
    }
    return true;
}

bool SubTest_NetAudit_Protocol69SaveSyncLoopback()
{
    namespace fs = std::filesystem;
    TEST_CHECK(NetworkInit());
    SaveSync_ResetDisconnectForTest();
    SaveSync_SetSkipDeltaManifestOnceForTest(false);
    LogCaptureGuard logs;

    std::error_code ec;
    const fs::path root = fs::path(g_mockBaseDir) / "net_audit_proto69";
    fs::remove_all(root, ec);

    char backupDirBuf[MAX_PATH] = {};
    TEST_CHECK(SaveSync_GetGameSaveDirForTest(backupDirBuf, sizeof(backupDirBuf), "coop_client_backup"));
    const fs::path backupDir(backupDirBuf);
    fs::remove_all(backupDir, ec);

    struct Proto69Cleanup {
        fs::path r;
        fs::path b;
        ModPackMode prevPack;
        ~Proto69Cleanup()
        {
            SaveSync_SetSkipDeltaManifestOnceForTest(false);
            ModSync_SetPackMode(prevPack);
            ModSync_EndSession();
            std::error_code e;
            fs::remove_all(r, e);
            fs::remove_all(b, e);
        }
    } cleanup{ root, backupDir, ModSync_GetPackMode() };

    const fs::path hostSave1 = root / "host_save1";
    const fs::path hostSave2 = root / "host_save2";
    const fs::path hostZip1  = root / "host1.zip";
    const fs::path cliZip1   = root / "cli1.zip";
    const fs::path cliDest1  = root / "cli_dest1";
    const fs::path hostZip2  = root / "host2.zip";
    const fs::path cliZip2   = root / "cli2.zip";
    const fs::path cliDest2  = root / "cli_dest2";

    const auto terrain = MakeDeterministicPattern(128u * 1024u, 0xE101u);
    const auto bld1    = MakeDeterministicPattern(512u * 1024u, 0xE102u);
    auto bld2 = bld1;
    for (size_t i = 0; i < 64u; ++i) bld2[2u * SAVE_DELTA_BLOCK_SIZE + i] ^= 0x5Au;
    const auto extra   = MakeDeterministicPattern(4096u, 0xE103u);

    TEST_CHECK(WriteBytesFile(hostSave1 / "terrain.bin", terrain));
    TEST_CHECK(WriteBytesFile(hostSave1 / "buildings.bin", bld1));
    TEST_CHECK(WriteBytesFile(hostSave2 / "terrain.bin", terrain));
    TEST_CHECK(WriteBytesFile(hostSave2 / "buildings.bin", bld2));
    TEST_CHECK(WriteBytesFile(hostSave2 / "extra.bin", extra));

    // (a) Cold join loopback roundtrip -> PreserveClientBackup
    {
        logs.Clear();
        SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));
        ScopedWinSocket srvG{ srv }, cliG{ cli };

        SaveDeltaManifest hostMan = {};
        bool hostManOk = false;
        std::thread hostTh([&]() {
            hostManOk = SaveSync_ExchangeDeltaManifestForTest(
                static_cast<uintptr_t>(srv), true, nullptr, &hostMan);
        });
        const bool cliManOk = SaveSync_ExchangeDeltaManifestForTest(
            static_cast<uintptr_t>(cli), false, backupDir.string().c_str(), nullptr);
        hostTh.join();
        TEST_CHECK(hostManOk && cliManOk && hostMan.files.empty());
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+manifest_build\s+role=CLIENT\s+reason=no_backup\s+dirExists=0\s+files=0\s+skippedUnreadable=0\s+blocks=0\s+bytes=0\s+ms=\d+)"));
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+manifest_recv\s+role=HOST\s+bytes=0\s+files=0\s+blocks=0\s+blockSize=65536\s+parseOk=1\s+err=none\s+ms=\d+)"));

        SaveDeltaStats packSt = {};
        TEST_CHECK(SaveDelta_PackZip(hostSave1.string().c_str(), &hostMan, hostZip1.string().c_str(), &packSt));
        TEST_CHECK(!packSt.usedDelta && packSt.reason == "cold_join" && packSt.fullFiles == 2u);
        SaveSync_LogHostDeltaStatsForTest(packSt);
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s*host:\s*used=0\s+raw=\d+\s+archive=\d+\s+reused=0\s+files=2\s+\(skipped=0\s+patched=0\s+full=2\)\s+aborts80=0\s+blkStream=0\s+packMs=\d+\s+reason=cold_join)"));

        bool sendOk = false;
        std::thread tx([&]() { sendOk = NetworkSendFileAckPaced(srv, hostZip1.string().c_str()); });
        const bool recvOk = NetworkReceiveFileAckPaced(cli, cliZip1.string().c_str());
        tx.join();
        TEST_CHECK(sendOk && recvOk);

        SaveDeltaStats applySt = {};
        TEST_CHECK(SaveSync_ClientApplyZipForTest(cliZip1.string().c_str(), backupDir.string().c_str(),
                                                  cliDest1.string().c_str(), &applySt));
        TEST_CHECK(!applySt.usedDelta && applySt.archiveBytes == packSt.archiveBytes &&
                   applySt.rawBytes == packSt.rawBytes && applySt.totalFiles == 2u);
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s*client:\s*used=0\s+verified=1\s+raw=\d+\s+archive=\d+\s+reused=0\s+files=2\s+\(skipped=0\s+patched=0\s+full=2\)\s+applyMs=\d+\s+err=none\s+failFile=\[\])"));
        TEST_CHECK(SaveSync_PreserveClientBackupForTest(cliDest1.string().c_str()));
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_SYNC\]\s+backup_preserved\s+files=2\s+bytes=\d+\s+ms=\d+\s+ok=1)"));
    }

    // (b) Warm resync loopback roundtrip (manifest > 0 -> PackZip used=1 -> ACK-paced -> ApplyZip used=1)
    {
        logs.Clear();
        SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));
        ScopedWinSocket srvG{ srv }, cliG{ cli };

        SaveDeltaManifest hostMan = {};
        bool hostManOk = false;
        std::thread hostTh([&]() {
            hostManOk = SaveSync_ExchangeDeltaManifestForTest(
                static_cast<uintptr_t>(srv), true, nullptr, &hostMan);
        });
        const bool cliManOk = SaveSync_ExchangeDeltaManifestForTest(
            static_cast<uintptr_t>(cli), false, backupDir.string().c_str(), nullptr);
        hostTh.join();
        TEST_CHECK(hostManOk && cliManOk && hostMan.files.size() == 2u);
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+manifest_build\s+role=CLIENT\s+reason=ok\s+dirExists=1\s+files=2\b)"));
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+manifest_recv\s+role=HOST\s+bytes=\d+\s+files=2\s+blocks=8\s+blockSize=65536\s+parseOk=1\s+err=none\s+ms=\d+)"));

        SaveDeltaStats packSt = {};
        TEST_CHECK(SaveDelta_PackZip(hostSave2.string().c_str(), &hostMan, hostZip2.string().c_str(), &packSt));
        TEST_CHECK(packSt.usedDelta && packSt.skippedFiles == 1u && packSt.patchedFiles == 1u && packSt.fullFiles == 1u);
        SaveSync_LogHostDeltaStatsForTest(packSt);
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s*host:\s*used=1\s+raw=\d+\s+archive=\d+\s+reused=\d+\s+files=3\s+\(skipped=1\s+patched=1\s+full=1\)\s+aborts80=0\s+blkStream=\d+\s+packMs=\d+\s+reason=delta)"));

        bool sendOk = false;
        std::thread tx([&]() { sendOk = NetworkSendFileAckPaced(srv, hostZip2.string().c_str()); });
        const bool recvOk = NetworkReceiveFileAckPaced(cli, cliZip2.string().c_str());
        tx.join();
        TEST_CHECK(sendOk && recvOk);

        SaveDeltaStats applySt = {};
        TEST_CHECK(SaveSync_ClientApplyZipForTest(cliZip2.string().c_str(), backupDir.string().c_str(),
                                                  cliDest2.string().c_str(), &applySt));
        TEST_CHECK(applySt.usedDelta && applySt.rawBytes == packSt.rawBytes &&
                   applySt.archiveBytes == packSt.archiveBytes && applySt.reusedBytes == packSt.reusedBytes &&
                   applySt.skippedFiles == 1u && applySt.patchedFiles == 1u && applySt.fullFiles == 1u);
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s*client:\s*used=1\s+verified=1\s+raw=\d+\s+archive=\d+\s+reused=\d+\s+files=3\s+\(skipped=1\s+patched=1\s+full=1\)\s+applyMs=\d+\s+err=none\s+failFile=\[\])"));
        std::vector<uint8_t> gotBld, gotExt;
        TEST_CHECK(ReadBytesFile(cliDest2 / "buildings.bin", gotBld) && gotBld == bld2);
        TEST_CHECK(ReadBytesFile(cliDest2 / "extra.bin", gotExt) && gotExt == extra);
    }

    // (c) Corrupt manifest bytes -> Host falls back cleanly to empty manifest + logs parseOk=0
    {
        logs.Clear();
        SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));
        ScopedWinSocket srvG{ srv }, cliG{ cli };

        SaveDeltaManifest hostMan = {};
        bool hostOk = false;
        ScopedThreadJoin hostTh{
            std::thread([&]() {
                hostOk = SaveSync_ExchangeDeltaManifestForTest(
                    static_cast<uintptr_t>(srv), true, nullptr, &hostMan);
            }),
            srv
        };
        const uint32_t badLen = 24u;
        const std::vector<uint8_t> garbage(badLen, 0xCCu);
        TEST_CHECK(NetworkSendExact(cli, &badLen, sizeof(badLen)));
        TEST_CHECK(NetworkSendExact(cli, garbage.data(), garbage.size()));
        hostTh.Join();
        TEST_CHECK(hostOk && hostMan.files.empty());
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+(host:\s*manifest parse failed|manifest_recv\b.*\bparseOk=0\b))"));
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+manifest_recv\s+role=HOST\s+bytes=24\s+files=0\s+blocks=0\s+blockSize=65536\s+parseOk=0\s+err=bad_magic\s+ms=\d+)"));
    }

    // (d) Oversize manifestLen == SAVE_DELTA_MAX_MANIFEST + 1 -> rejected without >1 MB alloc
    {
        logs.Clear();
        SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));
        ScopedWinSocket srvG{ srv }, cliG{ cli };

        SaveDeltaManifest hostMan = {};
        bool hostOk = true;
        ScopedThreadJoin hostTh{
            std::thread([&]() {
                hostOk = SaveSync_ExchangeDeltaManifestForTest(
                    static_cast<uintptr_t>(srv), true, nullptr, &hostMan);
            }),
            srv
        };
        const uint32_t tooBig = static_cast<uint32_t>(SAVE_DELTA_MAX_MANIFEST + 1u);
        TEST_CHECK(NetworkSendExact(cli, &tooBig, sizeof(tooBig)));
        hostTh.Join();
        TEST_CHECK(!hostOk);
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+manifest_recv\s+role=HOST\s+bytes=1048577\s+files=0\s+blocks=0\s+blockSize=0\s+parseOk=0\s+err=oversize\s+ms=\d+)"));
    }

    // (e) g_skipDeltaManifestOnce retry lifecycle + same_dir non-destructive guard in SaveSync_ClientApplyZipForTest
    {
        // Verify ClientApplyZipForTest does not delete backupDir on same_dir refusal (P2 #1)
        SaveDeltaStats sameDirSt = {};
        TEST_CHECK(!SaveSync_ClientApplyZipForTest(cliZip2.string().c_str(), backupDir.string().c_str(),
                                                   backupDir.string().c_str(), &sameDirSt));
        TEST_CHECK(sameDirSt.errorCode == "same_dir");
        TEST_CHECK(fs::exists(backupDir / "buildings.bin", ec));
        SaveSync_SetSkipDeltaManifestOnceForTest(false);

        auto corrupted = bld1;
        corrupted[10] ^= 0xFFu;
        TEST_CHECK(WriteBytesFile(backupDir / "buildings.bin", corrupted));

        logs.Clear();
        SaveDeltaStats failSt = {};
        TEST_CHECK(!SaveSync_ClientApplyZipForTest(cliZip2.string().c_str(), backupDir.string().c_str(),
                                                   (root / "retry_fail_dest").string().c_str(), &failSt));
        TEST_CHECK(SaveSync_GetSkipDeltaManifestOnceForTest());
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s*client:\s*used=1\s+verified=0\b.*\berr=reconstruct\s+failFile=\[buildings\.bin\])"));

        // Retry manifest exchange sends 0 bytes and logs skipping + reason=prior_fail
        logs.Clear();
        SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));
        ScopedWinSocket srvG{ srv }, cliG{ cli };
        SaveDeltaManifest retryMan = {};
        bool hostOk = false;
        ScopedThreadJoin hostTh{
            std::thread([&]() {
                hostOk = SaveSync_ExchangeDeltaManifestForTest(
                    static_cast<uintptr_t>(srv), true, nullptr, &retryMan);
            }),
            srv
        };
        const bool cliOk = SaveSync_ExchangeDeltaManifestForTest(
            static_cast<uintptr_t>(cli), false, backupDir.string().c_str(), nullptr);
        hostTh.Join();
        TEST_CHECK(hostOk && cliOk && retryMan.files.empty());
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+client:\s*skipping delta manifest)"));
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+manifest_build\s+role=CLIENT\s+reason=prior_fail\s+dirExists=1\s+files=0\b)"));

        // Cold unpack succeeds, but flag MUST stay armed until PreserveClientBackup succeeds (P2 #4)
        const fs::path retryDest = root / "retry_ok_dest";
        TEST_CHECK(SaveSync_ClientApplyZipForTest(cliZip1.string().c_str(), backupDir.string().c_str(),
                                                  retryDest.string().c_str()));
        TEST_CHECK(SaveSync_GetSkipDeltaManifestOnceForTest());
        TEST_CHECK(SaveSync_PreserveClientBackupForTest(retryDest.string().c_str()));
        TEST_CHECK(!SaveSync_GetSkipDeltaManifestOnceForTest());
    }

    // (f) Mid-manifest disconnect -> Host returns false + logs err=io_err
    {
        logs.Clear();
        SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));
        ScopedWinSocket srvG{ srv }, cliG{ cli };
        SaveDeltaManifest hostMan = {};
        bool hostOk = true;
        ScopedThreadJoin hostTh{
            std::thread([&]() {
                hostOk = SaveSync_ExchangeDeltaManifestForTest(
                    static_cast<uintptr_t>(srv), true, nullptr, &hostMan);
            }),
            srv
        };
        const uint32_t partialLen = 256u;
        const uint8_t part[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
        TEST_CHECK(NetworkSendExact(cli, &partialLen, sizeof(partialLen)));
        TEST_CHECK(NetworkSendExact(cli, part, sizeof(part)));
        closesocket(cliG.s);
        cliG.s = INVALID_SOCKET;
        hostTh.Join();
        TEST_CHECK(!hostOk);
        TEST_CHECK(logs.HasRegex(R"(\[SAVE_DELTA\]\s+manifest_recv\s+role=HOST\s+bytes=256\s+files=0\s+blocks=0\s+blockSize=0\s+parseOk=0\s+err=io_err\s+ms=\d+)"));
    }

    // (g) Full Protocol 69 SaveSync_ExchangeHandshakeOverSocketForTest (Hello + DLC + MSG_MOD_SYNC + Step 4 Manifest)
    {
        ModSync_SetPackMode(MOD_PACK_SAVE_ONLY);
        SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));
        ScopedWinSocket srvG{ srv }, cliG{ cli };
        bool hostOk = false;
        char hostWhy[256] = {};
        char cliWhy[256] = {};
        ScopedThreadJoin hostTh{
            std::thread([&]() {
                hostOk = SaveSync_ExchangeHandshakeOverSocketForTest(
                    static_cast<uintptr_t>(srv), true, "", true, hostSave1.string().c_str(), hostWhy, sizeof(hostWhy));
            }),
            srv
        };
        const bool cliOk = SaveSync_ExchangeHandshakeOverSocketForTest(
            static_cast<uintptr_t>(cli), false, "", true, "", cliWhy, sizeof(cliWhy));
        hostTh.Join();
        TEST_CHECK(hostOk && cliOk);
    }
    return true;
}

bool SubTest_NetAudit_AckPacingAndSteamP2P()
{
    namespace fs = std::filesystem;
    TEST_CHECK(NetworkInit());
    LogCaptureGuard logs;

    std::error_code ec;
    const fs::path root = fs::path(g_mockBaseDir) / "net_audit_ack_p2p";
    fs::remove_all(root, ec);
    struct TempCleanup {
        fs::path p;
        ~TempCleanup() { std::error_code e; fs::remove_all(p, e); }
    } cleanup{ root };

    const fs::path file512k = root / "payload_512k.bin";
    const auto data512k = MakeDeterministicPattern(512u * 1024u, 0xF101u);
    TEST_CHECK(WriteBytesFile(file512k, data512k));

    // 1. Invalid ACK rejection tests (P1 #1): > fileSize, premature mid (sent < ack < file),
    //    premature final (ack == file while sent < file), and regressive (ack < acked)
    struct BadAckCase {
        uint64_t badAck;
        bool sendTwoValidFirst;
    };
    const BadAckCase kBadAcks[] = {
        { static_cast<uint64_t>(data512k.size()) + 1ULL, false }, // ackBytes > fileSize
        { 131072ULL, false },                                     // sentTotal (64K) < ackBytes (128K) < fileSize
        { static_cast<uint64_t>(data512k.size()), false },        // P1 #1 spin-loop regression: ackBytes == fileSize while sentTotal == 64K
        { 65536ULL, true },                                       // regressive: ack 64K after 128K
    };
    for (const BadAckCase& tc : kBadAcks) {
        logs.Clear();
        SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));
        ScopedWinSocket srvG{ srv }, cliG{ cli };

        std::thread badPeer([&]() {
            uint64_t fsz = 0;
            std::vector<uint8_t> chunk(65536u);
            if (!NetworkRecvExact(cli, &fsz, sizeof(fsz))) return;
            if (!NetworkRecvExact(cli, chunk.data(), chunk.size())) return;
            if (tc.sendTwoValidFirst) {
                const uint64_t a1 = 65536ULL;
                if (!NetworkSendExact(cli, &a1, sizeof(a1))) return;
                if (!NetworkRecvExact(cli, chunk.data(), chunk.size())) return;
                const uint64_t a2 = 131072ULL;
                if (!NetworkSendExact(cli, &a2, sizeof(a2))) return;
                if (!NetworkRecvExact(cli, chunk.data(), chunk.size())) return;
            }
            (void)NetworkSendExact(cli, &tc.badAck, sizeof(tc.badAck));
        });

        const ULONGLONG t0 = GetTickCount64();
        const bool ok = NetworkSendFileAckPaced(srv, file512k.string().c_str(), nullptr, nullptr, nullptr, 65536u, 3000u);
        const ULONGLONG dt = GetTickCount64() - t0;
        shutdown(srv, SD_BOTH);
        badPeer.join();
        TEST_CHECK(!ok);
        TEST_CHECK(dt < 2000ULL);
        TEST_CHECK(logs.HasRegex(R"(NETWORK:\s*invalid ACK)"));
        TEST_CHECK(logs.HasRegex(R"(\[NET_BULK\]\s+dir=SEND\s+transport=TCP\b.*\bok=0\s+err=invalid_ack)"));
    }

    // 2. ACK stall timeout (ackTimeoutMs = 500 ms with non-ACKing receiver)
    {
        logs.Clear();
        SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));
        ScopedWinSocket srvG{ srv }, cliG{ cli };

        std::atomic<bool> releasePeer{ false };
        std::thread silentPeer([&]() {
            uint64_t fsz = 0;
            std::vector<uint8_t> chunk(65536u);
            if (NetworkRecvExact(cli, &fsz, sizeof(fsz))) {
                (void)NetworkRecvExact(cli, chunk.data(), chunk.size());
            }
            while (!releasePeer.load()) Sleep(10);
        });
        const ULONGLONG t0 = GetTickCount64();
        const bool ok = NetworkSendFileAckPaced(srv, file512k.string().c_str(), nullptr, nullptr, nullptr, 65536u, 500u);
        const ULONGLONG dt = GetTickCount64() - t0;
        releasePeer.store(true);
        shutdown(srv, SD_BOTH);
        silentPeer.join();
        TEST_CHECK(!ok && dt >= 400ULL && dt < 3000ULL);
        TEST_CHECK(logs.HasRegex(R"(\[NET_BULK\]\s+dir=SEND\s+transport=TCP\b.*\bok=0\s+err=ack_timeout)"));
    }

    // 3. kAckStepMs (200 ms) timer-driven ACK on slow sender
    {
        const fs::path outTimer = root / "timer_ack_out.bin";
        const auto data192k = MakeDeterministicPattern(196608u, 0xF202u);
        SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));
        ScopedWinSocket srvG{ srv }, cliG{ cli };

        const DWORD rcvToMs = 5000u;
        setsockopt(srv, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcvToMs), sizeof(rcvToMs));
        setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcvToMs), sizeof(rcvToMs));

        bool recvOk = false;
        ScopedThreadJoin rx{
            std::thread([&]() {
                recvOk = NetworkReceiveFileAckPaced(cli, outTimer.string().c_str(), nullptr, nullptr, nullptr);
            }),
            srv
        };
        const uint64_t totalLen = static_cast<uint64_t>(data192k.size());
        TEST_CHECK(NetworkSendExact(srv, &totalLen, sizeof(totalLen)));
        // Send full 64 KB chunk #1 so NetworkReceiveFileAckPaced completes its first 64 KB read and ACKs via bufferDrained.
        TEST_CHECK(NetworkSendExact(srv, data192k.data(), 65536u));
        uint64_t ack1 = 0;
        TEST_CHECK(NetworkRecvExact(srv, &ack1, sizeof(ack1)) && ack1 == 65536ULL);
        // Sleep > kAckStepMs (200 ms), then send remaining 128 KB (chunks #2+#3) together so bufferDrained==false
        // after chunk #2, delta (64 KB) < kAckStepBytes (256 KB), and ONLY kAckStepMs triggers the mid-ACK at 131072.
        Sleep(240);
        TEST_CHECK(NetworkSendExact(srv, data192k.data() + 65536u, data192k.size() - 65536u));
        bool sawTimerMidAck = false;
        uint64_t prevAck = ack1;
        while (prevAck < totalLen) {
            uint64_t a = 0;
            TEST_CHECK(NetworkRecvExact(srv, &a, sizeof(a)));
            TEST_CHECK(a > prevAck && a <= totalLen);
            if (a > 65536ULL && a < totalLen) sawTimerMidAck = true;
            prevAck = a;
        }
        rx.Join();
        TEST_CHECK(recvOk && sawTimerMidAck);
        std::vector<uint8_t> got;
        TEST_CHECK(ReadBytesFile(outTimer, got) && got == data192k);
    }

    // 4. Oversized > 2 GiB receive header rejection
    {
        logs.Clear();
        SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));
        ScopedWinSocket srvG{ srv }, cliG{ cli };
        const uint64_t bogusSize = (2ULL * 1024ULL * 1024ULL * 1024ULL) + 1ULL;
        TEST_CHECK(NetworkSendExact(srv, &bogusSize, sizeof(bogusSize)));
        const fs::path oversizeOut = root / "oversize_out.bin";
        TEST_CHECK(!NetworkReceiveFileAckPaced(cli, oversizeOut.string().c_str()));
        TEST_CHECK(!fs::exists(oversizeOut, ec));
        TEST_CHECK(logs.HasRegex(R"(\[NET_BULK\]\s+dir=RECV\s+transport=TCP\b.*\bok=0\s+err=header_err)"));
    }

    // 5. Cyrillic file paths through NetworkSendFileAckPaced / NetworkReceiveFileAckPaced + [NET_BULK] ok=1 regex
    {
        logs.Clear();
        const fs::path cyrDir = root / ChooseAnsiNonAsciiDirName();
        const fs::path cyrIn  = cyrDir / L"in.bin";
        const fs::path cyrOut = cyrDir / L"out.bin";
        const auto cyrData = MakeDeterministicPattern(128u * 1024u + 19u, 0xF303u);
        TEST_CHECK(WriteBytesFile(cyrIn, cyrData));

        SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli));
        ScopedWinSocket srvG{ srv }, cliG{ cli };
        bool sendOk = false;
        std::thread tx([&]() { sendOk = NetworkSendFileAckPaced(srv, cyrIn.string().c_str()); });
        const bool recvOk = NetworkReceiveFileAckPaced(cli, cyrOut.string().c_str());
        tx.join();
        TEST_CHECK(sendOk && recvOk);
        std::vector<uint8_t> got;
        TEST_CHECK(ReadBytesFile(cyrOut, got) && got == cyrData);
        TEST_CHECK(logs.HasRegex(R"(\[NET_BULK\]\s+dir=SEND\s+transport=TCP\s+bytes=\d+\s+ms=\d+\s+mbps=\d+\.\d{2}\s+window=8388608\s+peakInFlight=\d+\s+winWaits=\d+\(\d+ms\)\s+acks=\d+\s+chunks=\d+\s+ok=1\s+err=none)"));
        TEST_CHECK(logs.HasRegex(R"(\[NET_BULK\]\s+dir=RECV\s+transport=TCP\s+bytes=\d+\s+ms=\d+\s+mbps=\d+\.\d{2}\s+window=0\s+peakInFlight=0\s+winWaits=0\(0ms\)\s+acks=\d+\s+chunks=\d+\s+ok=1\s+err=none)"));
    }

    // 6. Final-ACK send failure removes partial output file on Steam socket (P2 #3)
    {
        logs.Clear();
        ScopedSteamTestSocket sFinal;
        sFinal.s = SteamP2P_CreateTestSocketForTest(76561198000029001ULL, SAVE_SYNC_PORT, 901u, 500u, true);
        TEST_CHECK(sFinal.s != INVALID_SOCKET);
        const fs::path finalOut = root / "final_ack_fail.bin";
        const uint64_t len = 1024ULL;
        const auto payload = MakeDeterministicPattern(static_cast<size_t>(len), 0xF404u);
        SteamP2P_InjectTestFrameForTest(76561198000029001ULL, 3u, SAVE_SYNC_PORT, 901u, &len, sizeof(len));
        SteamP2P_InjectTestFrameForTest(76561198000029001ULL, 3u, SAVE_SYNC_PORT, 901u, payload.data(), static_cast<uint32_t>(len));
        TEST_CHECK(!NetworkReceiveFileAckPaced(sFinal.s, finalOut.string().c_str()));
        TEST_CHECK(!fs::exists(finalOut, ec));
        TEST_CHECK(logs.HasRegex(R"(\[NET_BULK\]\s+dir=RECV\s+transport=SteamP2P\b.*\bok=0\b)"));
        TEST_CHECK(logs.HasRegex(R"(\[NET_BULK\]\s+steam_p2p_summary\s+ch=5556\s+relay=[01]\s+bufFrames=\d+\s+nonBufFrames=\d+\s+smallAckFrames=\d+\s+bpWaits=\d+\(\d+ms\)\s+peakSendQ=\d+\s+pumpCalls=\d+\s+pumpFrames=\d+\s+pumpCapHits=\d+\s+oversizedDrops=\d+)"));
    }

    // 7. Steam P2P: ABA stale SetBulkMode, multi-slot channel 5556 ref-counting, 65536+500 split + final-chunk flush,
    //    cancelFlag waking NetworkRecvExact, and SteamP2P_Shutdown clearing bulk flags
    {
        // (a) ABA stale socket passed to SteamP2P_SetBulkMode is strict no-op
        const SOCKET stale = SteamP2P_CreateTestSocketForTest(76561198000029010ULL, SAVE_SYNC_PORT, 910u, 500u, true);
        TEST_CHECK(stale != INVALID_SOCKET);
        SteamP2P_CloseSocket(stale);

        ScopedSteamTestSocket sA, sB, sLock;
        sA.s = SteamP2P_CreateTestSocketForTest(76561198000029011ULL, SAVE_SYNC_PORT, 911u, 500u, true);
        sB.s = SteamP2P_CreateTestSocketForTest(76561198000029012ULL, SAVE_SYNC_PORT, 912u, 500u, true);
        sLock.s = SteamP2P_CreateTestSocketForTest(76561198000029013ULL, LOCKSTEP_PORT, 913u, 500u, true);
        TEST_CHECK(sA.s != INVALID_SOCKET && sB.s != INVALID_SOCKET && sLock.s != INVALID_SOCKET);
        TEST_CHECK(sA.s != stale);

        uint32_t chunk = 0;
        int32_t qCap = 0;
        int sendType = 0, pumpMax = 0;

        SteamP2P_SetBulkMode(sA.s, true);
        SteamP2P_SetBulkMode(stale, false); // Stale ABA handle MUST NOT turn off sA!
        TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sA.s, &chunk, &qCap, &sendType, 65536u, &pumpMax));
        TEST_CHECK(chunk == 16384u && qCap == 524288 && sendType == 2 && pumpMax == 256);

        // (b) Legacy never switches to WithBuffering (3) for either large or small payloads
        TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sA.s, &chunk, &qCap, &sendType, 500u, &pumpMax));
        TEST_CHECK(sendType == 2 && pumpMax == 256);

        // (c) Multi-slot channel 5556 ref-counting (256 -> stays 256 while sB active -> 64 when all clear; LOCKSTEP_PORT stays 64)
        SteamP2P_SetBulkMode(sB.s, true);
        SteamP2P_SetBulkMode(sLock.s, true);
        TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sLock.s, &chunk, &qCap, &sendType, 65536u, &pumpMax));
        TEST_CHECK(chunk == 16384u && qCap == 262144 && sendType == 2 && pumpMax == 64);

        logs.Clear();
        SteamP2P_SetBulkMode(sA.s, false); // Final-chunk flush policy clears bulk & emits summary
        TEST_CHECK(logs.HasRegex(R"(\[NET_BULK\]\s+steam_p2p_summary\s+ch=5556\b.*\bmode=legacy\b)"));
        TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sA.s, &chunk, &qCap, &sendType, 65536u, &pumpMax));
        TEST_CHECK(sendType == 2 && pumpMax == 256); // sB still holds channel 5556 at 256!

        SteamP2P_SetBulkMode(stale, true); // Stale ABA handle MUST NOT re-enable sA!
        TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sA.s, &chunk, &qCap, &sendType, 65536u, &pumpMax));
        TEST_CHECK(sendType == 2);

        SteamP2P_CloseSocket(sB.s);
        sB.s = INVALID_SOCKET;
        TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sA.s, &chunk, &qCap, &sendType, 65536u, &pumpMax));
        TEST_CHECK(pumpMax == 64);

        // (d) cancelFlag waking Steam P2P NetworkRecvExact promptly
        ScopedSteamTestSocket sCancel;
        sCancel.s = SteamP2P_CreateTestSocketForTest(76561198000029014ULL, SAVE_SYNC_PORT, 914u, 5000u, true);
        TEST_CHECK(sCancel.s != INVALID_SOCKET);
        volatile bool cancelRecv = false;
        std::thread cancelTh([&]() {
            Sleep(25);
            cancelRecv = true;
        });
        uint8_t dummyBuf[16] = {};
        const ULONGLONG c0 = GetTickCount64();
        const bool recvRes = NetworkRecvExact(sCancel.s, dummyBuf, sizeof(dummyBuf), &cancelRecv);
        const ULONGLONG cDt = GetTickCount64() - c0;
        cancelTh.join();
        TEST_CHECK(!recvRes && cDt < 1000ULL);

        // (e) SteamP2P_Shutdown clearing bulk flags
        SteamP2P_SetBulkMode(sA.s, true);
        TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sA.s, &chunk, &qCap, &sendType, 65536u, &pumpMax));
        TEST_CHECK(chunk == 16384u && qCap == 524288 && sendType == 2 && pumpMax == 256);
        SteamP2P_SimulateShutdownBulkClearForTest();
        TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(sA.s, &chunk, &qCap, &sendType, 65536u, &pumpMax));
        TEST_CHECK(chunk == 16384u && qCap == 262144 && sendType == 2 && pumpMax == 64);
    }
    return true;
}

struct MockGnsMessage {
    steam_gns::SteamNetworkingMessage_t msg;
    std::vector<uint8_t> storage;
    std::atomic<int>* liveCounter;
    ULONGLONG readyTick = 0;
};

struct MockGnsHub {
    std::mutex mu;
    std::deque<MockGnsMessage*> q1001To1002;
    std::deque<MockGnsMessage*> q1002To1001;
    std::atomic<int> liveMsgs{0};
    std::atomic<int> limitExceededHits{0};
    std::atomic<int> connectCalls{0};
    std::atomic<int> runCallbacksCalls{0};
    std::atomic<int> recvMsgCalls{0};
    int32_t sendBufSize = 0;
    int32_t recvBufSize = 0;
    int32_t recvBufMessages = 0;
    int32_t recvMaxMsgSize = 0;
    int32_t sendRateMin = 0;
    int32_t sendRateMax = 0;
    int32_t nagleTime = -1;
    int32_t iceEnable = 0;
    int32_t icePenalty = -1;
    int32_t sdrPenalty = -1;
    std::string stunServerList;
    void* statusCb = nullptr;
    steam_gns::HSteamListenSocket listenSock = 0;
    steam_gns::HSteamNetConnection nextConnectConn = 2001u;
    DWORD simulatedOneWayDelayMs = 0;
    bool accepted = false;
    bool conn1Closed = false;
    bool conn2Closed = false;
    bool conn1Relayed = false;
    bool simulateConnectFail = false;
    int rejectFirstConnectAttempts = 0;
    size_t maxQueueBytesPerDir = 1024u * 1024u;
};

static MockGnsHub* g_mockGnsHub = nullptr;

static void MockGns_ReleaseMsg(steam_gns::SteamNetworkingMessage_t* pMsg)
{
    if (!pMsg) return;
    MockGnsMessage* box = reinterpret_cast<MockGnsMessage*>(pMsg);
    if (box->liveCounter) {
        box->liveCounter->fetch_sub(1);
    }
    delete box;
}

static size_t MockGns_QueueBytes(const std::deque<MockGnsMessage*>& q)
{
    size_t total = 0;
    for (const MockGnsMessage* m : q) {
        if (m) total += m->storage.size();
    }
    return total;
}

static void MockGns_DrainQueue(std::deque<MockGnsMessage*>& q)
{
    while (!q.empty()) {
        MockGnsMessage* m = q.front();
        q.pop_front();
        if (m) MockGns_ReleaseMsg(&m->msg);
    }
}

static steam_gns::HSteamListenSocket MockSockets_CreateListenSocketP2P(void*, int port, int, const void*)
{
    if (!g_mockGnsHub || port <= 0) return steam_gns::kInvalidListenSocket;
    std::lock_guard<std::mutex> lk(g_mockGnsHub->mu);
    g_mockGnsHub->listenSock = static_cast<steam_gns::HSteamListenSocket>(700 + port);
    return g_mockGnsHub->listenSock;
}

static steam_gns::HSteamNetConnection MockSockets_ConnectP2P(void*, const steam_gns::SteamNetworkingIdentity&, int, int, const void*)
{
    if (!g_mockGnsHub) return steam_gns::kInvalidConnection;
    std::lock_guard<std::mutex> lk(g_mockGnsHub->mu);
    const int attempt = g_mockGnsHub->connectCalls.fetch_add(1) + 1;
    if (g_mockGnsHub->simulateConnectFail) return steam_gns::kInvalidConnection;
    if (g_mockGnsHub->rejectFirstConnectAttempts > 0) {
        return static_cast<steam_gns::HSteamNetConnection>(2100 + attempt);
    }
    return g_mockGnsHub->nextConnectConn;
}

static int32_t MockSockets_AcceptConnection(void*, steam_gns::HSteamNetConnection)
{
    if (!g_mockGnsHub) return 2;
    std::lock_guard<std::mutex> lk(g_mockGnsHub->mu);
    g_mockGnsHub->accepted = true;
    return steam_gns::kEResultOK;
}

static bool MockSockets_CloseConnection(void*, steam_gns::HSteamNetConnection hConn, int, const char*, bool)
{
    if (!g_mockGnsHub) return false;
    std::lock_guard<std::mutex> lk(g_mockGnsHub->mu);
    if (hConn == 1001u) g_mockGnsHub->conn1Closed = true;
    if (hConn == 1002u) g_mockGnsHub->conn2Closed = true;
    return true;
}

static bool MockSockets_CloseListenSocket(void*, steam_gns::HSteamListenSocket)
{
    if (!g_mockGnsHub) return false;
    std::lock_guard<std::mutex> lk(g_mockGnsHub->mu);
    g_mockGnsHub->listenSock = 0;
    return true;
}

static int32_t MockSockets_SendMessageToConnection(void*, steam_gns::HSteamNetConnection hConn,
                                                   const void* pData, uint32_t cbData, int, int64_t*)
{
    if (!g_mockGnsHub || (!pData && cbData > 0)) return 2;
    std::lock_guard<std::mutex> lk(g_mockGnsHub->mu);
    std::deque<MockGnsMessage*>& dstQ = (hConn == 1001u) ? g_mockGnsHub->q1001To1002 : g_mockGnsHub->q1002To1001;
    if (MockGns_QueueBytes(dstQ) + cbData > g_mockGnsHub->maxQueueBytesPerDir) {
        g_mockGnsHub->limitExceededHits.fetch_add(1);
        return steam_gns::kEResultLimitExceeded;
    }
    MockGnsMessage* box = new MockGnsMessage();
    box->msg = {};
    box->storage.assign(static_cast<const uint8_t*>(pData), static_cast<const uint8_t*>(pData) + cbData);
    box->msg.m_pData = box->storage.empty() ? nullptr : box->storage.data();
    box->msg.m_cbSize = static_cast<int32_t>(cbData);
    box->msg.m_conn = (hConn == 1001u) ? 1002u : 1001u;
    box->msg.m_pfnRelease = &MockGns_ReleaseMsg;
    box->liveCounter = &g_mockGnsHub->liveMsgs;
    box->readyTick = GetTickCount64() + g_mockGnsHub->simulatedOneWayDelayMs;
    g_mockGnsHub->liveMsgs.fetch_add(1);
    dstQ.push_back(box);
    return steam_gns::kEResultOK;
}

static int32_t MockSockets_FlushMessagesOnConnection(void*, steam_gns::HSteamNetConnection)
{
    return steam_gns::kEResultOK;
}

static int MockSockets_ReceiveMessagesOnConnection(void*, steam_gns::HSteamNetConnection hConn,
                                                   steam_gns::SteamNetworkingMessage_t** ppOut, int nMax)
{
    if (!g_mockGnsHub || !ppOut || nMax <= 0) return 0;
    g_mockGnsHub->recvMsgCalls.fetch_add(1);
    if (hConn != 1001u && hConn != 1002u) return 0;
    std::lock_guard<std::mutex> lk(g_mockGnsHub->mu);
    std::deque<MockGnsMessage*>& srcQ = (hConn == 1002u) ? g_mockGnsHub->q1001To1002 : g_mockGnsHub->q1002To1001;
    const ULONGLONG now = GetTickCount64();
    int got = 0;
    while (got < nMax && !srcQ.empty()) {
        if (srcQ.front()->readyTick > now) break;
        ppOut[got++] = &srcQ.front()->msg;
        srcQ.pop_front();
    }
    return got;
}

static bool MockSockets_GetConnectionInfo(void*, steam_gns::HSteamNetConnection hConn, steam_gns::SteamNetConnectionInfo_t* pInfo)
{
    if (!g_mockGnsHub || !pInfo) return false;
    std::lock_guard<std::mutex> lk(g_mockGnsHub->mu);
    memset(pInfo, 0, sizeof(*pInfo));
    if (g_mockGnsHub->rejectFirstConnectAttempts > 0 && hConn >= 2101u) {
        const int idx = static_cast<int>(hConn - 2100u);
        if (idx <= g_mockGnsHub->rejectFirstConnectAttempts) {
            pInfo->m_eState = steam_gns::kConnState_ClosedByPeer;
            pInfo->m_eEndReason = 4001;
            strncpy_s(pInfo->m_szEndDebug, sizeof(pInfo->m_szEndDebug), "no_listen_socket", _TRUNCATE);
            return true;
        }
    }
    const bool closed = (hConn == 1001u) ? g_mockGnsHub->conn1Closed : g_mockGnsHub->conn2Closed;
    pInfo->m_eState = closed ? steam_gns::kConnState_ClosedByPeer : steam_gns::kConnState_Connected;
    if (hConn == 1001u && g_mockGnsHub->conn1Relayed) {
        pInfo->m_nFlags = steam_gns::kConnInfoFlag_Relayed;
        pInfo->m_idPOPRelay = 0x667261u;
        strncpy_s(pInfo->m_szConnectionDescription, sizeof(pInfo->m_szConnectionDescription), "mock_sdr_fra", _TRUNCATE);
    } else {
        strncpy_s(pInfo->m_szConnectionDescription, sizeof(pInfo->m_szConnectionDescription), "mock_ice_direct", _TRUNCATE);
    }
    return true;
}

static int32_t MockSockets_GetConnectionRealTimeStatus(void*, steam_gns::HSteamNetConnection hConn,
                                                       steam_gns::SteamNetConnectionRealTimeStatus_t* pStatus, int, void*)
{
    if (!g_mockGnsHub || !pStatus) return 2;
    std::lock_guard<std::mutex> lk(g_mockGnsHub->mu);
    memset(pStatus, 0, sizeof(*pStatus));
    const std::deque<MockGnsMessage*>& outQ = (hConn == 1001u) ? g_mockGnsHub->q1001To1002 : g_mockGnsHub->q1002To1001;
    const bool closed = (hConn == 1001u) ? g_mockGnsHub->conn1Closed : g_mockGnsHub->conn2Closed;
    pStatus->m_eState = closed ? steam_gns::kConnState_ClosedByPeer : steam_gns::kConnState_Connected;
    pStatus->m_nPing = 25;
    pStatus->m_nSendRateBytesPerSecond = 32 * 1024 * 1024;
    pStatus->m_cbPendingReliable = static_cast<int32_t>(MockGns_QueueBytes(outQ));
    return steam_gns::kEResultOK;
}

static void MockSockets_RunCallbacks(void*)
{
    if (g_mockGnsHub) g_mockGnsHub->runCallbacksCalls.fetch_add(1);
}

static steam_gns::ESteamNetworkingAvailability MockUtils_GetRelayNetworkStatus(void*, steam_gns::SteamRelayNetworkStatus_t* pDetails)
{
    if (pDetails) {
        memset(pDetails, 0, sizeof(*pDetails));
        pDetails->m_eAvail = steam_gns::kAvail_Current;
    }
    return steam_gns::kAvail_Current;
}

static bool MockUtils_CheckPingDataUpToDate(void*, float) { return true; }
static steam_gns::SteamNetworkingMicroseconds MockUtils_GetLocalTimestamp(void*) { return 1234567LL; }

static bool MockUtils_SetConfigValue(void*, int32_t eVal, int32_t, intptr_t, int32_t eType, const void* pArg)
{
    if (!g_mockGnsHub || !pArg) return false;
    std::lock_guard<std::mutex> lk(g_mockGnsHub->mu);
    if (eType == steam_gns::kConfigType_Int32) {
        const int32_t v = *reinterpret_cast<const int32_t*>(pArg);
        if (eVal == steam_gns::kConfig_SendBufferSize) g_mockGnsHub->sendBufSize = v;
        else if (eVal == steam_gns::kConfig_RecvBufferSize) g_mockGnsHub->recvBufSize = v;
        else if (eVal == steam_gns::kConfig_RecvBufferMessages) g_mockGnsHub->recvBufMessages = v;
        else if (eVal == steam_gns::kConfig_RecvMaxMessageSize) g_mockGnsHub->recvMaxMsgSize = v;
        else if (eVal == steam_gns::kConfig_SendRateMin) g_mockGnsHub->sendRateMin = v;
        else if (eVal == steam_gns::kConfig_SendRateMax) g_mockGnsHub->sendRateMax = v;
        else if (eVal == steam_gns::kConfig_NagleTime) g_mockGnsHub->nagleTime = v;
        else if (eVal == steam_gns::kConfig_P2P_Transport_ICE_Enable) g_mockGnsHub->iceEnable = v;
        else if (eVal == steam_gns::kConfig_P2P_Transport_ICE_Penalty) g_mockGnsHub->icePenalty = v;
        else if (eVal == steam_gns::kConfig_P2P_Transport_SDR_Penalty) g_mockGnsHub->sdrPenalty = v;
    } else if (eType == steam_gns::kConfigType_String && eVal == steam_gns::kConfig_P2P_STUN_ServerList) {
        g_mockGnsHub->stunServerList = reinterpret_cast<const char*>(pArg);
    } else if (eType == steam_gns::kConfigType_Ptr && eVal == steam_gns::kConfig_Callback_ConnectionStatusChanged) {
        g_mockGnsHub->statusCb = *reinterpret_cast<void* const*>(pArg);
    }
    return true;
}

static int32_t MockUtils_GetConfigValue(void*, int32_t eVal, int32_t, intptr_t, int32_t* pOutType, void* pRes, size_t* cbRes)
{
    if (!g_mockGnsHub || !pRes || !cbRes || *cbRes < sizeof(int32_t)) return 2;
    std::lock_guard<std::mutex> lk(g_mockGnsHub->mu);
    if (pOutType) *pOutType = steam_gns::kConfigType_Int32;
    *cbRes = sizeof(int32_t);
    if (eVal == steam_gns::kConfig_SendRateMax) {
        *reinterpret_cast<int32_t*>(pRes) = g_mockGnsHub->sendRateMax;
        return steam_gns::kEResultOK;
    }
    if (eVal == steam_gns::kConfig_P2P_Transport_SDR_Penalty) {
        *reinterpret_cast<int32_t*>(pRes) = g_mockGnsHub->sdrPenalty;
        return steam_gns::kEResultOK;
    }
    return 2;
}

struct MockGnsSocketsIface {
    void** vptr;
    void* vtbl[47];
    MockGnsSocketsIface() : vptr(vtbl)
    {
        memset(vtbl, 0, sizeof(vtbl));
        vtbl[2] = reinterpret_cast<void*>(&MockSockets_CreateListenSocketP2P);
        vtbl[3] = reinterpret_cast<void*>(&MockSockets_ConnectP2P);
        vtbl[4] = reinterpret_cast<void*>(&MockSockets_AcceptConnection);
        vtbl[5] = reinterpret_cast<void*>(&MockSockets_CloseConnection);
        vtbl[6] = reinterpret_cast<void*>(&MockSockets_CloseListenSocket);
        vtbl[11] = reinterpret_cast<void*>(&MockSockets_SendMessageToConnection);
        vtbl[13] = reinterpret_cast<void*>(&MockSockets_FlushMessagesOnConnection);
        vtbl[14] = reinterpret_cast<void*>(&MockSockets_ReceiveMessagesOnConnection);
        vtbl[15] = reinterpret_cast<void*>(&MockSockets_GetConnectionInfo);
        vtbl[16] = reinterpret_cast<void*>(&MockSockets_GetConnectionRealTimeStatus);
        vtbl[41] = reinterpret_cast<void*>(&MockSockets_RunCallbacks);
    }
};

struct MockGnsUtilsIface {
    void** vptr;
    void* vtbl[25];
    MockGnsUtilsIface() : vptr(vtbl)
    {
        memset(vtbl, 0, sizeof(vtbl));
        vtbl[1] = reinterpret_cast<void*>(&MockUtils_GetRelayNetworkStatus);
        vtbl[7] = reinterpret_cast<void*>(&MockUtils_CheckPingDataUpToDate);
        vtbl[12] = reinterpret_cast<void*>(&MockUtils_GetLocalTimestamp);
        vtbl[16] = reinterpret_cast<void*>(&MockUtils_SetConfigValue);
        vtbl[17] = reinterpret_cast<void*>(&MockUtils_GetConfigValue);
    }
};

struct ScopedMockGnsEnv {
    MockGnsHub hub;
    MockGnsSocketsIface sockets;
    MockGnsUtilsIface utils;

    explicit ScopedMockGnsEnv(DWORD oneWayDelayMs = 0u, size_t maxQueueBytes = 1024u * 1024u)
    {
        hub.simulatedOneWayDelayMs = oneWayDelayMs;
        hub.maxQueueBytesPerDir = maxQueueBytes;
        g_mockGnsHub = &hub;
        SteamP2P_SetMockGnsForTest(&sockets, &utils);
    }

    ~ScopedMockGnsEnv()
    {
        SteamP2P_SetMockGnsForTest(nullptr, nullptr);
        std::lock_guard<std::mutex> lk(hub.mu);
        MockGns_DrainQueue(hub.q1001To1002);
        MockGns_DrainQueue(hub.q1002To1001);
        g_mockGnsHub = nullptr;
    }

    ScopedMockGnsEnv(const ScopedMockGnsEnv&) = delete;
    ScopedMockGnsEnv& operator=(const ScopedMockGnsEnv&) = delete;
};

struct ScopedTempDirGuard {
    std::filesystem::path dir;
    explicit ScopedTempDirGuard(const std::filesystem::path& p) : dir(p)
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
    }
    ~ScopedTempDirGuard()
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

struct ParsedNetBulk {
    std::string dir;
    std::string transport;
    unsigned long long bytes = 0;
    unsigned long long ms = 0;
    double mbps = 0.0;
    size_t window = 0;
    uint32_t acks = 0;
    uint32_t chunks = 0;
    int ok = 0;
    std::string err;
};

static bool ParseLastNetBulk(const LogCaptureGuard& logs, const char* dir, ParsedNetBulk* out)
{
    if (!dir || !out) return false;
    std::string pat = R"(\[NET_BULK\]\s+dir=)";
    pat += dir;
    pat += R"(\s+transport=(\S+)\s+bytes=(\d+)\s+ms=(\d+)\s+mbps=([0-9.]+)\s+window=(\d+)\s+peakInFlight=(\d+)\s+winWaits=\d+\(\d+ms\)\s+acks=(\d+)\s+chunks=(\d+)\s+ok=(\d+)\s+err=(\S+))";
    std::smatch m;
    if (!logs.FindLastMatch(pat.c_str(), &m) || m.size() < 11u) return false;
    out->dir = dir;
    out->transport = m[1].str();
    out->bytes = _strtoui64(m[2].str().c_str(), nullptr, 10);
    out->ms = _strtoui64(m[3].str().c_str(), nullptr, 10);
    out->mbps = strtod(m[4].str().c_str(), nullptr);
    out->window = static_cast<size_t>(_strtoui64(m[5].str().c_str(), nullptr, 10));
    out->acks = static_cast<uint32_t>(strtoul(m[7].str().c_str(), nullptr, 10));
    out->chunks = static_cast<uint32_t>(strtoul(m[8].str().c_str(), nullptr, 10));
    out->ok = atoi(m[9].str().c_str());
    out->err = m[10].str();
    return true;
}

static bool CreateSyntheticSaveDir(const std::filesystem::path& dir, uint32_t seed)
{
    namespace fs = std::filesystem;
    for (int i = 0; i < 12; ++i) {
        char name[32] = {};
        _snprintf_s(name, sizeof(name), _TRUNCATE, "sector_%02d.bin", i);
        const size_t sz = (i < 2) ? (512u * 1024u) : (256u * 1024u);
        if (!WriteBytesFile(dir / name, MakeDeterministicPattern(sz, seed + static_cast<uint32_t>(i * 37)))) {
            return false;
        }
    }
    if (!WriteBytesFile(dir / "stats.ini", MakeDeterministicPattern(2048u, seed + 501u))) return false;
    if (!WriteBytesFile(dir / "header.bin", MakeDeterministicPattern(4096u, seed + 502u))) return false;
    if (!WriteBytesFile(dir / "nested" / "orbits.dta", MakeDeterministicPattern(8192u, seed + 503u))) return false;
    const bool ansiCyrillic = CanEncodeWideInAnsi(L"\u0440\u0435\u0441\u043f\u0443\u0431\u043b\u0438\u043a\u0430.bin");
    const fs::path extraRel = ansiCyrillic ? fs::path(L"\u0440\u0435\u0441\u043f\u0443\u0431\u043b\u0438\u043a\u0430.bin")
                                           : fs::path(L"republic_extra.bin");
    return WriteBytesFile(dir / extraRel, MakeDeterministicPattern(16384u, seed + 504u));
}

static bool MutateSyntheticSaveDir(const std::filesystem::path& dir)
{
    std::vector<uint8_t> sec0;
    if (!ReadBytesFile(dir / "sector_00.bin", sec0) || sec0.size() < 4u * SAVE_DELTA_BLOCK_SIZE) return false;
    for (size_t i = 0; i < 256u; ++i) {
        sec0[2u * SAVE_DELTA_BLOCK_SIZE + 64u + i] ^= 0x5Au;
    }
    if (!WriteBytesFile(dir / "sector_00.bin", sec0)) return false;
    return WriteBytesFile(dir / "stats.ini", MakeDeterministicPattern(2048u, 0x9999u));
}

static std::vector<std::filesystem::path> CollectSortedRelativeFiles(const std::filesystem::path& root)
{
    namespace fs = std::filesystem;
    std::vector<fs::path> rels;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; it != end && !ec; it.increment(ec)) {
        if (it->is_regular_file(ec)) {
            rels.push_back(fs::relative(it->path(), root, ec));
        }
    }
    std::sort(rels.begin(), rels.end());
    return rels;
}

static bool VerifySaveDirsByteEqual(const std::filesystem::path& dirA, const std::filesystem::path& dirB)
{
    const auto listA = CollectSortedRelativeFiles(dirA);
    const auto listB = CollectSortedRelativeFiles(dirB);
    if (listA.empty() || listA != listB) return false;
    for (const auto& rel : listA) {
        std::vector<uint8_t> a, b;
        if (!ReadBytesFile(dirA / rel, a) || !ReadBytesFile(dirB / rel, b) || a != b) {
            return false;
        }
    }
    return true;
}

static bool CopyDirRecursiveForTest(const std::filesystem::path& src, const std::filesystem::path& dst)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(dst, ec);
    if (ec) return false;
    fs::copy(src, dst, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    return !ec;
}

static bool ExchangeManifestOverSockets(SOCKET cliSock, SOCKET hostSock,
                                        const std::filesystem::path& cliBackupDir,
                                        SaveDeltaManifest* outHostManifest)
{
    std::vector<uint8_t> manifestBytes;
    if (!SaveDelta_BuildManifest(cliBackupDir.string().c_str(), manifestBytes)) return false;
    if (manifestBytes.empty() || manifestBytes.size() > SAVE_DELTA_MAX_MANIFEST) return false;
    bool cliOk = false;
    std::thread cliTh([&]() {
        const uint32_t len = static_cast<uint32_t>(manifestBytes.size());
        cliOk = NetworkSendExact(cliSock, &len, sizeof(len)) &&
                NetworkSendExact(cliSock, manifestBytes.data(), manifestBytes.size());
    });
    uint32_t recvLen = 0;
    bool hostOk = NetworkRecvExact(hostSock, &recvLen, sizeof(recvLen)) &&
                  recvLen > 0u && recvLen <= SAVE_DELTA_MAX_MANIFEST;
    std::vector<uint8_t> recvBuf(hostOk ? recvLen : 0u);
    if (hostOk) {
        hostOk = NetworkRecvExact(hostSock, recvBuf.data(), recvBuf.size()) &&
                 SaveDelta_ParseManifest(recvBuf.data(), recvBuf.size(), outHostManifest);
    }
    cliTh.join();
    return cliOk && hostOk;
}

static bool TransferZipAckPaced(SOCKET hostSock, SOCKET cliSock,
                                const std::filesystem::path& hostZip,
                                const std::filesystem::path& cliZip)
{
    bool recvOk = false;
    std::thread rxTh([&]() {
        recvOk = NetworkReceiveFileAckPaced(cliSock, cliZip.string().c_str(), nullptr, nullptr, nullptr);
    });
    const bool sendOk = NetworkSendFileAckPaced(hostSock, hostZip.string().c_str(), nullptr, nullptr, nullptr);
    rxTh.join();
    return sendOk && recvOk;
}

static bool RunColdAndWarmSaveDeltaOverSockets(SOCKET hostSock, SOCKET cliSock,
                                               const std::filesystem::path& root,
                                               const char* expectedTransport,
                                               size_t expectedWindow,
                                               bool expectGnsSummary,
                                               bool verifyAckBatching)
{
    namespace fs = std::filesystem;
    const fs::path hostSaveDir = root / "host_save";
    const fs::path cliColdSaveDir = root / "cli_save_cold";
    const fs::path cliBackupDir = root / "cli_backup";
    const fs::path cliWarmSaveDir = root / "cli_save_warm";
    const fs::path hostColdZip = root / "host_cold.zip";
    const fs::path cliColdZip = root / "cli_cold.zip";
    const fs::path hostWarmZip = root / "host_warm.zip";
    const fs::path cliWarmZip = root / "cli_warm.zip";
    TEST_CHECK(CreateSyntheticSaveDir(hostSaveDir, 0x8180u));

    // Phase A: Cold join (null manifest -> full save archive over ACK-paced pipe)
    SaveDeltaStats coldPack = {}, coldApply = {};
    TEST_CHECK(SaveDelta_PackZip(hostSaveDir.string().c_str(), nullptr, hostColdZip.string().c_str(), &coldPack));
    TEST_CHECK(!coldPack.usedDelta && coldPack.archiveBytes > 256u * 1024u);

    LogCaptureGuard logs;
    TEST_CHECK(TransferZipAckPaced(hostSock, cliSock, hostColdZip, cliColdZip));
    TEST_CHECK(SaveDelta_ApplyZip(cliColdZip.string().c_str(), "", cliColdSaveDir.string().c_str(), &coldApply));
    TEST_CHECK(!coldApply.usedDelta && coldApply.archiveBytes == coldPack.archiveBytes);
    TEST_CHECK(VerifySaveDirsByteEqual(hostSaveDir, cliColdSaveDir));

    ParsedNetBulk sendCold = {}, recvCold = {};
    TEST_CHECK(ParseLastNetBulk(logs, "SEND", &sendCold));
    TEST_CHECK(ParseLastNetBulk(logs, "RECV", &recvCold));
    TEST_CHECK(sendCold.transport == expectedTransport && recvCold.transport == expectedTransport);
    TEST_CHECK(sendCold.window == expectedWindow && sendCold.ok == 1 && sendCold.err == "none");
    TEST_CHECK(recvCold.ok == 1 && recvCold.err == "none" && recvCold.bytes == coldPack.archiveBytes);
    if (verifyAckBatching && recvCold.chunks >= 16u) {
        TEST_CHECK(recvCold.acks <= recvCold.chunks / 2u);
    }
    if (expectGnsSummary) {
        TEST_CHECK(logs.HasRegex(R"(\[NET_BULK\]\s+steam_p2p_summary\s+ch=5556\b.*\bmode=gns\b)"));
    }

    // Phase B: Warm delta resync (client manifest -> block delta ZIP -> verified byte-exact reconstruction)
    TEST_CHECK(CopyDirRecursiveForTest(cliColdSaveDir, cliBackupDir));
    TEST_CHECK(MutateSyntheticSaveDir(hostSaveDir));
    SaveDeltaManifest hostManifest = {};
    TEST_CHECK(ExchangeManifestOverSockets(cliSock, hostSock, cliBackupDir, &hostManifest));

    SaveDeltaStats warmPack = {}, warmApply = {};
    TEST_CHECK(SaveDelta_PackZip(hostSaveDir.string().c_str(), &hostManifest, hostWarmZip.string().c_str(), &warmPack));
    TEST_CHECK(warmPack.usedDelta && warmPack.reusedBytes > warmPack.rawBytes / 2u);
    TEST_CHECK(warmPack.archiveBytes > 0u && warmPack.archiveBytes < coldPack.archiveBytes / 2u);

    logs.Clear();
    TEST_CHECK(TransferZipAckPaced(hostSock, cliSock, hostWarmZip, cliWarmZip));
    TEST_CHECK(SaveDelta_ApplyZip(cliWarmZip.string().c_str(), cliBackupDir.string().c_str(),
                                  cliWarmSaveDir.string().c_str(), &warmApply));
    TEST_CHECK(warmApply.usedDelta && warmApply.archiveBytes == warmPack.archiveBytes);
    TEST_CHECK(VerifySaveDirsByteEqual(hostSaveDir, cliWarmSaveDir));

    ParsedNetBulk sendWarm = {}, recvWarm = {};
    TEST_CHECK(ParseLastNetBulk(logs, "SEND", &sendWarm));
    TEST_CHECK(ParseLastNetBulk(logs, "RECV", &recvWarm));
    TEST_CHECK(sendWarm.transport == expectedTransport && sendWarm.ok == 1 && recvWarm.ok == 1);
    return true;
}

static bool OpenMockGnsConnectedPair(MockGnsHub* hub, SOCKET* outHostSock, SOCKET* outCliSock)
{
    if (!hub || !outHostSock || !outCliSock) return false;
    hub->nextConnectConn = 1001u;
    SteamP2P_PrepareAccept(SAVE_SYNC_PORT);
    if (hub->listenSock != static_cast<steam_gns::HSteamListenSocket>(700 + SAVE_SYNC_PORT)) {
        return false;
    }

    steam_gns::SteamNetConnectionStatusChangedCallback_t cbConnecting = {};
    cbConnecting.m_hConn = 1002u;
    cbConnecting.m_info.m_hListenSocket = hub->listenSock;
    cbConnecting.m_info.m_identityRemote.SetSteamID64(76561198000018191ULL);
    cbConnecting.m_info.m_eState = steam_gns::kConnState_Connecting;
    SteamP2P_InvokeGnsStatusCbForTest(&cbConnecting);
    if (!hub->accepted) return false;

    *outCliSock = SteamP2P_Connect(76561198000018190ULL, SAVE_SYNC_PORT, 3000u, 15000u, nullptr);
    *outHostSock = SteamP2P_TryAcceptOne(SAVE_SYNC_PORT, 15000u);
    if (*outCliSock == INVALID_SOCKET || *outHostSock == INVALID_SOCKET) return false;

    steam_gns::SteamNetConnectionStatusChangedCallback_t cbConn = {};
    cbConn.m_info.m_eState = steam_gns::kConnState_Connected;
    cbConn.m_hConn = 1001u;
    SteamP2P_InvokeGnsStatusCbForTest(&cbConn);
    cbConn.m_hConn = 1002u;
    SteamP2P_InvokeGnsStatusCbForTest(&cbConn);
    return SteamP2P_IsGnsSocket(*outCliSock) && SteamP2P_IsGnsSocket(*outHostSock);
}

static bool RunMidTransferDisconnectOrCancelCase(const std::filesystem::path& root, bool testCancelFlag)
{
    ScopedMockGnsEnv env(10u, 256u * 1024u);
    ScopedSteamTestSocket hostSock, cliSock;
    hostSock.s = SteamP2P_CreateTestGnsSocketForTest(76561198000018192ULL, SAVE_SYNC_PORT, 1001u, 10000u, true);
    cliSock.s = SteamP2P_CreateTestGnsSocketForTest(76561198000018193ULL, SAVE_SYNC_PORT, 1002u, 10000u, true);
    TEST_CHECK(hostSock.s != INVALID_SOCKET && cliSock.s != INVALID_SOCKET);

    const std::filesystem::path bigSrc = root / (testCancelFlag ? "cancel_src.bin" : "drop_src.bin");
    const std::filesystem::path bigDst = root / (testCancelFlag ? "cancel_dst.bin" : "drop_dst.bin");
    TEST_CHECK(WriteBytesFile(bigSrc, MakeDeterministicPattern(4u * 1024u * 1024u, 0xCA70u)));

    volatile bool cancelFlag = false;
    bool recvOk = true, sendOk = true;
    std::thread rxTh([&]() {
        recvOk = NetworkReceiveFileAckPaced(cliSock.s, bigDst.string().c_str(),
                                            nullptr, nullptr, testCancelFlag ? &cancelFlag : nullptr);
    });
    std::thread ctrlTh([&]() {
        Sleep(35);
        if (testCancelFlag) {
            cancelFlag = true;
        }
        steam_gns::SteamNetConnectionStatusChangedCallback_t cbClose = {};
        cbClose.m_info.m_eState = steam_gns::kConnState_ClosedByPeer;
        cbClose.m_info.m_eEndReason = 1000;
        cbClose.m_hConn = 1001u;
        SteamP2P_InvokeGnsStatusCbForTest(&cbClose);
        cbClose.m_hConn = 1002u;
        SteamP2P_InvokeGnsStatusCbForTest(&cbClose);
    });

    const ULONGLONG t0 = GetTickCount64();
    sendOk = NetworkSendFileAckPaced(hostSock.s, bigSrc.string().c_str(),
                                     nullptr, nullptr, testCancelFlag ? &cancelFlag : nullptr);
    ctrlTh.join();
    rxTh.join();
    const ULONGLONG dtMs = GetTickCount64() - t0;

    TEST_CHECK(!sendOk && !recvOk && dtMs < 2500ULL);
    return true;
}

static bool SubTest_V1818_SteamGnsSocketsAndAckWindow()
{
    ScopedMockGnsEnv env(10u, 1024u * 1024u);
    MockGnsHub& hub = env.hub;
    TEST_CHECK(hub.sendBufSize == 16 * 1024 * 1024);
    TEST_CHECK(hub.recvBufSize == 16 * 1024 * 1024);
    TEST_CHECK(hub.recvBufMessages == 4096);
    TEST_CHECK(hub.recvMaxMsgSize == steam_gns::kMaxRecvMessageSizeBytes);
    TEST_CHECK(hub.sendRateMin == 512 * 1024);
    TEST_CHECK(hub.sendRateMax == 64 * 1024 * 1024);
    TEST_CHECK(hub.nagleTime == 0);
    TEST_CHECK(hub.iceEnable == steam_gns::kIceEnable_All);
    TEST_CHECK(hub.icePenalty == 0);
    TEST_CHECK(hub.sdrPenalty == steam_gns::kDefaultSdrPenaltyMs);
    TEST_CHECK(hub.stunServerList == steam_gns::kDefaultStunServerList);
    TEST_CHECK(hub.stunServerList.find("stun:") == std::string::npos);
    TEST_CHECK(hub.statusCb != nullptr);

    // 1. GNS policy on 5556 vs 5560 & listen/accept/connect handshake
    SteamP2P_PrepareAccept(SAVE_SYNC_PORT);
    TEST_CHECK(hub.listenSock == static_cast<steam_gns::HSteamListenSocket>(700 + SAVE_SYNC_PORT));

    steam_gns::SteamNetConnectionStatusChangedCallback_t cbConnecting = {};
    cbConnecting.m_hConn = 3001u;
    cbConnecting.m_info.m_hListenSocket = hub.listenSock;
    cbConnecting.m_info.m_identityRemote.SetSteamID64(76561198000018181ULL);
    cbConnecting.m_info.m_eState = steam_gns::kConnState_Connecting;
    SteamP2P_InvokeGnsStatusCbForTest(&cbConnecting);
    TEST_CHECK(hub.accepted);

    SOCKET acceptedSock = SteamP2P_TryAcceptOne(SAVE_SYNC_PORT, 5000u);
    TEST_CHECK(acceptedSock != INVALID_SOCKET);
    TEST_CHECK(SteamP2P_IsSteamSocket(acceptedSock) && SteamP2P_IsGnsSocket(acceptedSock));
    SteamP2P_CloseSocket(acceptedSock);

    // ConnectP2P failure cleanly returns INVALID_SOCKET without crashing
    hub.simulateConnectFail = true;
    TEST_CHECK(SteamP2P_Connect(76561198000018181ULL, SAVE_SYNC_PORT, 200u, 500u, nullptr) == INVALID_SOCKET);
    hub.simulateConnectFail = false;

    SOCKET connSock = SteamP2P_Connect(76561198000018181ULL, SAVE_SYNC_PORT, 2000u, 5000u, nullptr);
    TEST_CHECK(connSock != INVALID_SOCKET && SteamP2P_IsGnsSocket(connSock));
    SteamP2P_CloseSocket(connSock);

    // 2. GNS bulk policy vs Lockstep 5560
    ScopedSteamTestSocket gnsSender, gnsReceiver, gnsLock;
    gnsSender.s = SteamP2P_CreateTestGnsSocketForTest(76561198000018182ULL, SAVE_SYNC_PORT, 1001u, 10000u, true);
    gnsReceiver.s = SteamP2P_CreateTestGnsSocketForTest(76561198000018183ULL, SAVE_SYNC_PORT, 1002u, 10000u, true);
    gnsLock.s = SteamP2P_CreateTestGnsSocketForTest(76561198000018184ULL, LOCKSTEP_PORT, 1003u, 10000u, true);
    TEST_CHECK(gnsSender.s != INVALID_SOCKET && gnsReceiver.s != INVALID_SOCKET && gnsLock.s != INVALID_SOCKET);
    TEST_CHECK(SteamP2P_IsGnsSocket(gnsSender.s) && SteamP2P_IsGnsSocket(gnsReceiver.s));

    uint32_t chunk = 0;
    int32_t qCap = 0;
    int sendType = 0, pumpMax = 0;
    SteamP2P_SetBulkMode(gnsSender.s, true);
    SteamP2P_SetBulkMode(gnsLock.s, true);
    TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(gnsSender.s, &chunk, &qCap, &sendType, 262144u, &pumpMax));
    TEST_CHECK(chunk == 262144u && qCap == 8388608 && sendType == steam_gns::kSend_ReliableNoNagle && pumpMax == 256);
    TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(gnsLock.s, &chunk, &qCap, &sendType, 262144u, &pumpMax));
    TEST_CHECK(chunk == 65536u && qCap == 524288 && sendType == steam_gns::kSend_ReliableNoNagle && pumpMax == 64);
    SteamP2P_SetBulkMode(gnsSender.s, false);

    // 3. Full 5 MB ACK-paced transfer over mock GNS with kEResultLimitExceeded backpressure + zero message leaks
    namespace fs = std::filesystem;
    const fs::path root = fs::path(g_mockBaseDir) / "v1818_gns_5mb";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    struct DirCleanup {
        fs::path p;
        ~DirCleanup() { std::error_code e; fs::remove_all(p, e); }
    } dirGuard{ root };

    const fs::path srcPath = root / "src5mb.bin";
    const fs::path dstPath = root / "dst5mb.bin";
    const auto payload = MakeDeterministicPattern(5u * 1024u * 1024u + 137u, 0x818u);
    TEST_CHECK(WriteBytesFile(srcPath, payload));

    LogCaptureGuard logs;
    bool sendOk = false, recvOk = false;
    std::thread rxTh([&]() {
        recvOk = NetworkReceiveFileAckPaced(gnsReceiver.s, dstPath.string().c_str(), nullptr, nullptr, nullptr);
    });
    sendOk = NetworkSendFileAckPaced(gnsSender.s, srcPath.string().c_str(), nullptr, nullptr, nullptr);
    rxTh.join();

    TEST_CHECK(sendOk && recvOk);
    std::vector<uint8_t> got;
    TEST_CHECK(ReadBytesFile(dstPath, got) && got == payload);
    TEST_CHECK(hub.liveMsgs.load() == 0);
    TEST_CHECK(hub.limitExceededHits.load() > 0);
    TEST_CHECK(logs.HasRegex(R"(\[NET_BULK\]\s+dir=SEND\s+transport=SteamP2P\b.*\bwindow=8388608\b.*\bok=1\s+err=none)"));
    TEST_CHECK(logs.HasRegex(R"(\[NET_BULK\]\s+steam_p2p_summary\s+ch=5556\b.*\bmode=gns\b)"));

    // 4. Legacy Steam socket without override defaults to 1 MB window (not 4 MB)
    logs.Clear();
    ScopedSteamTestSocket legacyFail;
    legacyFail.s = SteamP2P_CreateTestSocketForTest(76561198000018185ULL, SAVE_SYNC_PORT, 950u, 500u, true);
    TEST_CHECK(legacyFail.s != INVALID_SOCKET);
    TEST_CHECK(!SteamP2P_IsGnsSocket(legacyFail.s));
    TEST_CHECK(!NetworkSendFileAckPaced(legacyFail.s, srcPath.string().c_str(), nullptr, nullptr, nullptr));
    TEST_CHECK(logs.HasRegex(R"(\[NET_BULK\]\s+dir=SEND\s+transport=SteamP2P\b.*\bwindow=1048576\b.*\bok=0\b)"));

    // 5. Status callback ClosedByPeer wakes blocked NetworkRecvExact immediately
    ScopedSteamTestSocket gnsClosed;
    gnsClosed.s = SteamP2P_CreateTestGnsSocketForTest(76561198000018186ULL, SAVE_SYNC_PORT, 1004u, 5000u, true);
    std::thread closeTh([&]() {
        Sleep(25);
        steam_gns::SteamNetConnectionStatusChangedCallback_t cbClose = {};
        cbClose.m_hConn = 1004u;
        cbClose.m_info.m_eState = steam_gns::kConnState_ClosedByPeer;
        cbClose.m_info.m_eEndReason = 1000;
        SteamP2P_InvokeGnsStatusCbForTest(&cbClose);
    });
    uint8_t buf[16] = {};
    const ULONGLONG t0 = GetTickCount64();
    const bool closedRecv = NetworkRecvExact(gnsClosed.s, buf, sizeof(buf));
    const ULONGLONG tDt = GetTickCount64() - t0;
    closeTh.join();
    TEST_CHECK(!closedRecv && tDt < 1000ULL);

    SteamP2P_SetMockGnsForTest(nullptr, nullptr);
    TEST_CHECK(hub.statusCb == nullptr);
    return true;
}

static bool RunGnsConnectBudgetAndFastRejectRetryCase()
{
    // Pure budget calculations (cold SDR warmup vs warm SDR vs lockstep vs legacy-less)
    TEST_CHECK(SteamP2P_ComputeGnsConnectBudgetMs(30000u, true, false) == 20000u);
    TEST_CHECK(SteamP2P_ComputeGnsConnectBudgetMs(30000u, true, true) == 14000u);
    TEST_CHECK(SteamP2P_ComputeGnsConnectBudgetMs(6000u, true, false) == 4000u);
    TEST_CHECK(SteamP2P_ComputeGnsConnectBudgetMs(3000u, true, false) == 3000u);
    TEST_CHECK(SteamP2P_ComputeGnsConnectBudgetMs(0u, true, false) == 20000u);
    TEST_CHECK(SteamP2P_ComputeGnsConnectBudgetMs(0u, true, true) == 14000u);
    TEST_CHECK(SteamP2P_ComputeGnsConnectBudgetMs(0u, false, false) == 0u);

    // Fast remote reject (host hasn't opened port 5560/5556 yet) retries GNS and succeeds on attempt #2
    ScopedMockGnsEnv env(0u, 2u * 1024u * 1024u);
    env.hub.rejectFirstConnectAttempts = 1;
    ScopedSteamTestSocket retrySock;
    retrySock.s = SteamP2P_Connect(76561198000018196ULL, LOCKSTEP_PORT, 3000u, 5000u, nullptr);
    TEST_CHECK(retrySock.s != INVALID_SOCKET && SteamP2P_IsGnsSocket(retrySock.s));
    TEST_CHECK(env.hub.connectCalls.load() == 2);
    SteamP2P_CloseSocket(retrySock.s);
    retrySock.s = INVALID_SOCKET;

    // Idle client SteamP2P_FrameTick() pumps GNS callbacks so SDR warmup finishes in menu
    Sleep(60);
    const int beforeCb = env.hub.runCallbacksCalls.load();
    SteamP2P_FrameTick();
    TEST_CHECK(env.hub.runCallbacksCalls.load() > beforeCb);
    return true;
}

static bool RunGnsDrainOverflowAndRelayRefreshCase()
{
    // Queue 20 MB (> 16 MB kMaxSlotRecvBufBytes) on mock GNS: DrainGnsSlotMessagesLocked must cap
    // safeMaxMsgs by freeSpace so recvBuf never overflows or falsely sets remoteFin!
    ScopedMockGnsEnv env(0u, 32u * 1024u * 1024u);
    env.hub.conn1Relayed = true;
    ScopedSteamTestSocket txSock, rxSock;
    txSock.s = SteamP2P_CreateTestGnsSocketForTest(76561198000018197ULL, SAVE_SYNC_PORT, 1001u, 10000u, true);
    rxSock.s = SteamP2P_CreateTestGnsSocketForTest(76561198000018198ULL, SAVE_SYNC_PORT, 1002u, 10000u, true);
    TEST_CHECK(txSock.s != INVALID_SOCKET && rxSock.s != INVALID_SOCKET);

    const std::vector<uint8_t> block256k = MakeDeterministicPattern(256u * 1024u, 0x7711u);
    constexpr int kBlockCount = 80; // 20 MB total
    for (int i = 0; i < kBlockCount; ++i) {
        TEST_CHECK(MockSockets_SendMessageToConnection(
            &env.sockets, 1001u, block256k.data(), static_cast<uint32_t>(block256k.size()),
            steam_gns::kSend_ReliableNoNagle, nullptr) == steam_gns::kEResultOK);
    }

    TEST_CHECK(NetworkPollReadableBytes(rxSock.s, 50u, 1u) == 1);
    size_t buffered = 0, cap = 0, head = 0;
    TEST_CHECK(SteamP2P_GetSlotBufferStatsForTest(rxSock.s, &buffered, &cap, &head));
    TEST_CHECK(buffered > 0u && buffered <= 16u * 1024u * 1024u);
    TEST_CHECK(!NetworkPeerGone(rxSock.s));

    // Verify SteamP2P_RecvExact skips redundant PumpSlotLocked/ReceiveMessages when recvBuf satisfies read
    std::vector<uint8_t> chunk64k(65536u);
    const int recvCallsBefore = env.hub.recvMsgCalls.load();
    for (int k = 0; k < 4; ++k) {
        TEST_CHECK(NetworkRecvExact(rxSock.s, chunk64k.data(), chunk64k.size()));
        TEST_CHECK(memcmp(chunk64k.data(), block256k.data() + static_cast<size_t>(k) * 65536u, 65536u) == 0);
    }
    TEST_CHECK(env.hub.recvMsgCalls.load() == recvCallsBefore);

    // Drain remaining 79 blocks byte-exact without overflow or message leaks
    std::vector<uint8_t> got256k(256u * 1024u);
    for (int i = 1; i < kBlockCount; ++i) {
        TEST_CHECK(NetworkRecvExact(rxSock.s, got256k.data(), got256k.size()));
        TEST_CHECK(got256k == block256k);
    }
    TEST_CHECK(env.hub.liveMsgs.load() == 0);

    // Live ICE upgrade refresh: starts relayed (relay=1), upgrades to direct ICE (relay=0) before bulk end
    LogCaptureGuard logs;
    SteamP2P_SetBulkMode(txSock.s, true);
    env.hub.conn1Relayed = false;
    SteamP2P_SetBulkMode(txSock.s, false);
    TEST_CHECK(logs.HasRegex(R"(\[NET_BULK\]\s+steam_p2p_summary\s+ch=5556\s+relay=0\b.*\bmode=gns\b)"));
    return true;
}

static bool RunWanStaggeredChunkNoAckStormCase(const std::filesystem::path& root)
{
    // Reproduce WAN staggered-chunk arrival (>5ms gap between 64KB chunks) that previously triggered
    // bufferDrained (5ms poll stall + per-64KB ACK storm = 32 ACKs on 2 MB).
    const std::filesystem::path outPath = root / "wan_stagger_out.bin";
    constexpr size_t kChunkBytes = 65536u;
    constexpr size_t kNumChunks = 32u; // 2 MB
    const auto payload = MakeDeterministicPattern(kChunkBytes * kNumChunks, 0x57A6u);

    ScopedWinSocket srv, cli;
    TEST_CHECK(OpenLoopbackTcpPair(&srv.s, &cli.s));

    LogCaptureGuard logs;
    bool recvOk = false;
    std::thread rxTh([&]() {
        recvOk = NetworkReceiveFileAckPaced(cli.s, outPath.string().c_str(), nullptr, nullptr, nullptr);
    });

    const uint64_t totalLen = static_cast<uint64_t>(payload.size());
    TEST_CHECK(NetworkSendExact(srv.s, &totalLen, sizeof(totalLen)));
    uint64_t lastAck = 0;
    uint32_t acksSeen = 0;
    for (size_t i = 0; i < kNumChunks; ++i) {
        TEST_CHECK(NetworkSendExact(srv.s, payload.data() + i * kChunkBytes, kChunkBytes));
        while (NetworkPollReadableBytes(srv.s, 0u, sizeof(uint64_t)) > 0) {
            uint64_t a = 0;
            TEST_CHECK(NetworkRecvExact(srv.s, &a, sizeof(a)));
            TEST_CHECK(a > lastAck && a <= totalLen);
            lastAck = a;
            ++acksSeen;
        }
        if (i + 1u < kNumChunks) {
            Sleep(12); // > old 5ms bufferDrained threshold, < 40ms idle stall poll
        }
    }
    while (lastAck < totalLen) {
        uint64_t a = 0;
        TEST_CHECK(NetworkRecvExact(srv.s, &a, sizeof(a)));
        TEST_CHECK(a > lastAck && a <= totalLen);
        lastAck = a;
        ++acksSeen;
    }
    rxTh.join();
    TEST_CHECK(recvOk);

    std::vector<uint8_t> got;
    TEST_CHECK(ReadBytesFile(outPath, got) && got == payload);
    ParsedNetBulk recvRec = {};
    TEST_CHECK(ParseLastNetBulk(logs, "RECV", &recvRec));
    TEST_CHECK(recvRec.ok == 1 && recvRec.bytes == totalLen && recvRec.chunks >= 1u);
    TEST_CHECK(recvRec.acks <= 10u && acksSeen == recvRec.acks);
    return true;
}

static bool RunZeroCopyBackupRenameCase(const std::filesystem::path& root)
{
    namespace fs = std::filesystem;
    char backupBuf[MAX_PATH] = {};
    TEST_CHECK(SaveSync_GetGameSaveDirForTest(backupBuf, sizeof(backupBuf), "coop_client_backup"));
    const fs::path backupDir(backupBuf);
    const fs::path srcDir = root / "rename_src_save";
    const auto payload = MakeDeterministicPattern(128u * 1024u, 0xBA5Eu);
    TEST_CHECK(WriteBytesFile(srcDir / "world.bin", payload));
    TEST_CHECK(WriteBytesFile(srcDir / "sub" / "meta.bin", MakeDeterministicPattern(4096u, 0xBA5Fu)));

    struct BackupCleanup {
        fs::path b;
        ~BackupCleanup() { std::error_code e; fs::remove_all(b, e); SaveSync_SetSkipDeltaManifestOnceForTest(false); }
    } cleanup{ backupDir };

    SaveSync_SetSkipDeltaManifestOnceForTest(true);
    LogCaptureGuard logs;
    TEST_CHECK(SaveSync_PreserveClientBackupForTest(srcDir.string().c_str(), true));
    std::error_code ec;
    TEST_CHECK(!fs::exists(srcDir, ec));
    TEST_CHECK(!SaveSync_GetSkipDeltaManifestOnceForTest());
    std::vector<uint8_t> gotWorld;
    TEST_CHECK(ReadBytesFile(backupDir / "world.bin", gotWorld) && gotWorld == payload);
    TEST_CHECK(logs.HasRegex(R"(client backup copy preserved at \[.*\] \(mode=rename\))"));
    return true;
}

static bool RunGnsSdrPenaltyTimeoutAndSocketDiagCase()
{
    static_assert(steam_gns::kDefaultSdrPenaltyMs == 15, "kDefaultSdrPenaltyMs must be 15");
    TEST_CHECK(steam_gns::kDefaultSdrPenaltyMs == 15);
    TEST_CHECK(SaveSync_ComputeLockstepSilenceTimeoutMs(false) == 20000ULL);
    TEST_CHECK(SaveSync_ComputeLockstepSilenceTimeoutMs(true) == 20000ULL);
    TEST_CHECK(!LockstepNet_IsSteamP2P());

    char diagBuf[384] = {};
    char netDiagBuf[384] = {};
    TEST_CHECK(!LockstepNet_FormatTransportDiag(diagBuf, sizeof(diagBuf)));
    TEST_CHECK(strcmp(diagBuf, "mode=none") == 0);
    TEST_CHECK(!SteamP2P_FormatSocketDiag(INVALID_SOCKET, diagBuf, sizeof(diagBuf)));
    TEST_CHECK(!NetworkFormatSocketDiag(INVALID_SOCKET, netDiagBuf, sizeof(netDiagBuf)));
    TEST_CHECK(strcmp(netDiagBuf, "mode=none") == 0);

    // 1. Mock GNS SDR penalty readback & GNS socket diag
    {
        ScopedMockGnsEnv env(0u, 1024u * 1024u);
        TEST_CHECK(env.hub.sdrPenalty == 15);
        steam_gns::ESteamNetworkingConfigDataType cfgType = steam_gns::kConfigType_Int32;
        int32_t readPenalty = -1;
        size_t cbPenalty = sizeof(readPenalty);
        TEST_CHECK(steam_gns::Utils_GetConfigValue(
            &env.utils, steam_gns::kConfig_P2P_Transport_SDR_Penalty,
            steam_gns::kConfigScope_Global, 0, &cfgType, &readPenalty, &cbPenalty) == steam_gns::kEResultOK);
        TEST_CHECK(cfgType == steam_gns::kConfigType_Int32 && cbPenalty == sizeof(int32_t) && readPenalty == 15);

        env.hub.conn1Relayed = true;
        ScopedSteamTestSocket gnsSock;
        gnsSock.s = SteamP2P_CreateTestGnsSocketForTest(76561198000018199ULL, LOCKSTEP_PORT, 1001u, 10000u, true);
        TEST_CHECK(gnsSock.s != INVALID_SOCKET && SteamP2P_IsGnsSocket(gnsSock.s));
        TEST_CHECK(SteamP2P_FormatSocketDiag(gnsSock.s, diagBuf, sizeof(diagBuf)));
        TEST_CHECK(strstr(diagBuf, "mode=gns ch=5560 state=3 relay=1 ping=25ms") != nullptr);
        TEST_CHECK(strstr(diagBuf, "desc='mock_sdr_fra'") != nullptr);
        TEST_CHECK(NetworkFormatSocketDiag(gnsSock.s, netDiagBuf, sizeof(netDiagBuf)));
        TEST_CHECK(strcmp(netDiagBuf, diagBuf) == 0);
    }

    // 2. Legacy test Steam socket diag
    {
        ScopedSteamTestSocket legacySock;
        legacySock.s = SteamP2P_CreateTestSocketForTest(76561198000018200ULL, SAVE_SYNC_PORT, 956u, 500u, true);
        TEST_CHECK(legacySock.s != INVALID_SOCKET && !SteamP2P_IsGnsSocket(legacySock.s));
        TEST_CHECK(SteamP2P_FormatSocketDiag(legacySock.s, diagBuf, sizeof(diagBuf)));
        TEST_CHECK(strstr(diagBuf, "mode=legacy ch=5556 ") != nullptr);
        TEST_CHECK(strstr(diagBuf, "active=") != nullptr && strstr(diagBuf, "relay=") != nullptr);
        TEST_CHECK(NetworkFormatSocketDiag(legacySock.s, netDiagBuf, sizeof(netDiagBuf)));
        TEST_CHECK(strcmp(netDiagBuf, diagBuf) == 0);
    }

    // 3. Real loopback TCP socket diag
    {
        ScopedWinSocket tcpSrv, tcpCli;
        TEST_CHECK(OpenLoopbackTcpPair(&tcpSrv.s, &tcpCli.s));
        TEST_CHECK(!SteamP2P_FormatSocketDiag(tcpCli.s, diagBuf, sizeof(diagBuf)));
        TEST_CHECK(NetworkFormatSocketDiag(tcpCli.s, netDiagBuf, sizeof(netDiagBuf)));
        TEST_CHECK(strstr(netDiagBuf, "mode=tcp peer=127.0.0.1 soErr=0") != nullptr);
    }
    return true;
}

static std::mutex g_v1822NetLogMutex;
static std::string g_v1822NetLogBuf;

static void V1822NetLogSink(const char* fmt, ...)
{
    char buf[1024] = {};
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_v1822NetLogMutex);
    g_v1822NetLogBuf += buf;
    g_v1822NetLogBuf += '\n';
}

struct ScopedNetLogSink {
    void (*prev)(const char*, ...);
    explicit ScopedNetLogSink(void (*next)(const char*, ...)) : prev(g_mockHost.log)
    {
        std::lock_guard<std::mutex> lk(g_v1822NetLogMutex);
        g_v1822NetLogBuf.clear();
        g_mockHost.log = next;
    }
    ~ScopedNetLogSink()
    {
        g_mockHost.log = prev;
        std::lock_guard<std::mutex> lk(g_v1822NetLogMutex);
        g_v1822NetLogBuf.clear();
    }
    ScopedNetLogSink(const ScopedNetLogSink&) = delete;
    ScopedNetLogSink& operator=(const ScopedNetLogSink&) = delete;
};

static bool RunV1822_NetStabilityFixesCase()
{
    SaveSync_ResetDisconnectForTest();
    ScopedNetLogSink logSink(&V1822NetLogSink);
    struct ScopedLoopbackListenRestore {
        ScopedLoopbackListenRestore() { Network_SetLoopbackOnlyForTest(true); }
        ~ScopedLoopbackListenRestore() { Network_SetLoopbackOnlyForTest(false); }
    } loopbackGuard;
    SaveSync_Bind(&g_mockHost);
    Network_Bind(&g_mockHost);
    SteamP2P_Bind(&g_mockHost);
    static_assert(LOCKSTEP_SILENCE_TCP_MS == 20000ULL, "TCP silence timeout must match 20s");
    static_assert(LOCKSTEP_SILENCE_STEAM_MS == 20000ULL, "Steam silence timeout must be 20s");
    TEST_CHECK(SaveSync_ComputeLockstepSilenceTimeoutMs(false) == 20000ULL);
    TEST_CHECK(SaveSync_ComputeLockstepSilenceTimeoutMs(true) == 20000ULL);

    // 1. SteamP2P legacy probe gating: never probe non-hosting friends, respect 5s interval & 60s error=4 cooldown
    TEST_CHECK(!SteamP2P_ShouldProbeFriendHost(false, 100000ULL, 0ULL, 0ULL));
    TEST_CHECK(SteamP2P_ShouldProbeFriendHost(true, 100000ULL, 0ULL, 0ULL));
    TEST_CHECK(!SteamP2P_ShouldProbeFriendHost(true, 104999ULL, 100000ULL, 0ULL));
    TEST_CHECK(SteamP2P_ShouldProbeFriendHost(true, 105000ULL, 100000ULL, 0ULL));
    TEST_CHECK(!SteamP2P_ShouldProbeFriendHost(true, 159999ULL, 0ULL, 100000ULL));
    TEST_CHECK(SteamP2P_ShouldProbeFriendHost(true, 160000ULL, 0ULL, 100000ULL));

    // 2. Step 7 Lockstep readiness handshake over control socket before connecting on lockstep port
    {
        bool step2Ok = false;
        for (int attempt = 0; attempt < 4 && !step2Ok; ++attempt) {
            ScopedWinSocket ctrlHost, ctrlCli;
            TEST_CHECK(OpenLoopbackTcpPair(&ctrlHost.s, &ctrlCli.s));
            const uint16_t lockstepPort = ReserveEphemeralTcpPort();
            TEST_CHECK(lockstepPort != 0);

            bool hostOk = false;
            uintptr_t acceptedHandle = static_cast<uintptr_t>(INVALID_SOCKET);
            std::thread hostTh([&]() {
                Sleep(35);
                hostOk = SaveSync_HostSignalLockstepReadyOnListenForTest(
                    static_cast<uintptr_t>(ctrlHost.s), lockstepPort, 1500u, &acceptedHandle);
            });

            const bool cliReady = SaveSync_ClientWaitHostLockstepReadyForTest(
                static_cast<uintptr_t>(ctrlCli.s), 1500u);
            ScopedWinSocket lsCli;
            if (cliReady) {
                lsCli.s = NetworkConnect("127.0.0.1", lockstepPort, 3000u);
            }
            if (hostTh.joinable()) {
                hostTh.join();
            }
            ScopedWinSocket lsSrv;
            lsSrv.s = static_cast<SOCKET>(acceptedHandle);
            if (cliReady && hostOk && lsCli.s != INVALID_SOCKET && lsSrv.s != INVALID_SOCKET) {
                step2Ok = true;
            } else {
                Sleep(15);
            }
        }
        TEST_CHECK(step2Ok);
    }

    // 3. Negative readiness test: dropped control socket fails cleanly without hanging
    {
        ScopedWinSocket ctrlHost, ctrlCli;
        TEST_CHECK(OpenLoopbackTcpPair(&ctrlHost.s, &ctrlCli.s));
        closesocket(ctrlHost.s);
        ctrlHost.s = INVALID_SOCKET;
        TEST_CHECK(!SaveSync_ClientWaitHostLockstepReadyForTest(static_cast<uintptr_t>(ctrlCli.s), 1000u));
    }

    // 4. Verify Step 7 readiness telemetry from (2)
    {
        std::lock_guard<std::mutex> lk(g_v1822NetLogMutex);
        TEST_CHECK(g_v1822NetLogBuf.find("[SAVE_SYNC] step7_listen_ready port=") != std::string::npos);
        TEST_CHECK(g_v1822NetLogBuf.find("[SAVE_SYNC] step7_ready_wait ") != std::string::npos);
        TEST_CHECK(g_v1822NetLogBuf.find("signaled=1") != std::string::npos);
    }

    // 5. P1 #6: Host Step 7 closed control socket MUST abort cleanly without hanging 8000ms,
    //    and NetworkSetNextListenReadyCallback is strictly thread_local across concurrent threads.
    {
        ScopedWinSocket ctrlHost, ctrlCli;
        TEST_CHECK(OpenLoopbackTcpPair(&ctrlHost.s, &ctrlCli.s));
        const uint16_t deadPort = ReserveEphemeralTcpPort();
        TEST_CHECK(deadPort != 0);
        closesocket(ctrlCli.s);
        ctrlCli.s = INVALID_SOCKET;

        const ULONGLONG t0 = GetTickCount64();
        const bool okClosed = SaveSync_HostSignalLockstepReadyOnListenForTest(
            static_cast<uintptr_t>(ctrlHost.s), deadPort, 8000u, nullptr);
        const ULONGLONG elapsed = GetTickCount64() - t0;
        TEST_CHECK(!okClosed);
        TEST_CHECK(elapsed < 2000ULL);
    }
    {
        struct ReadyProbeCtx {
            std::atomic<int> calls{0};
            std::atomic<DWORD> callerTid{0};
            bool sawTcpBound{false};
        } probeCtx;
        ULONGLONG elapsed = 0;
        SOCKET sockA = INVALID_SOCKET;
        SOCKET sockB = INVALID_SOCKET;
        std::atomic<DWORD> tidA{0};
        for (int attempt = 0; attempt < 4; ++attempt) {
            const uint16_t portA = ReserveEphemeralTcpPort();
            const uint16_t portB = ReserveEphemeralTcpPort();
            TEST_CHECK(portA != 0 && portB != 0 && portA != portB);

            probeCtx.calls.store(0);
            probeCtx.callerTid.store(0);
            probeCtx.sawTcpBound = false;
            tidA.store(0);
            sockA = INVALID_SOCKET;
            sockB = INVALID_SOCKET;

            const ULONGLONG t0 = GetTickCount64();
            std::thread thB([&]() {
                sockB = NetworkHostAcceptOne(portB, 180u, 200u, nullptr);
            });
            std::thread thA([&]() {
                tidA.store(GetCurrentThreadId());
                NetworkSetNextListenReadyCallback(portA, [](void* ud) {
                    auto* p = static_cast<ReadyProbeCtx*>(ud);
                    p->calls.fetch_add(1);
                    p->callerTid.store(GetCurrentThreadId());
                    p->sawTcpBound = NetworkIsCurrentListenTcpBound();
                    NetworkAbortCurrentListenWait();
                }, &probeCtx);
                sockA = NetworkHostAcceptOne(portA, 5000u, 200u, nullptr);
            });
            thA.join();
            thB.join();
            elapsed = GetTickCount64() - t0;
            if (probeCtx.calls.load() > 0 || sockA != INVALID_SOCKET) {
                break;
            }
            if (sockB != INVALID_SOCKET) {
                NetworkCloseSocket(sockB);
                sockB = INVALID_SOCKET;
            }
            Sleep(15);
        }
        TEST_CHECK(sockA == INVALID_SOCKET && sockB == INVALID_SOCKET);
        TEST_CHECK(probeCtx.calls.load() == 1);
        TEST_CHECK(probeCtx.callerTid.load() == tidA.load());
        TEST_CHECK(probeCtx.sawTcpBound);
        TEST_CHECK(elapsed < 2000ULL);
    }

    // 6. P1 #5: SteamP2P_InvokeLegacyConnectFailForTest + [STEAM_P2P] connect_fail / connect_result telemetry
    {
        const uint64_t steamId = 76561198000018205ULL;
        {
            std::lock_guard<std::mutex> lk(g_v1822NetLogMutex);
            g_v1822NetLogBuf.clear();
        }
        ScopedSteamTestSocket activeLegacy;
        activeLegacy.s = SteamP2P_CreateTestSocketForTest(steamId, SAVE_SYNC_PORT, 960u, 500u, true);
        TEST_CHECK(activeLegacy.s != INVALID_SOCKET);

        bool hasActive = false, closedSession = true;
        unsigned long cooldownMs = 999u;
        SteamP2P_InvokeLegacyConnectFailForTest(steamId, 4u, &hasActive, &closedSession, &cooldownMs);
        TEST_CHECK(hasActive);
        TEST_CHECK(!closedSession);
        TEST_CHECK(cooldownMs == 0u);
        {
            std::lock_guard<std::mutex> lk(g_v1822NetLogMutex);
            TEST_CHECK(g_v1822NetLogBuf.find("[STEAM_P2P] connect_fail ") != std::string::npos);
            TEST_CHECK(g_v1822NetLogBuf.find("err=4 activeSlot=1 cooldownMs=0 closedSession=0") != std::string::npos);
            g_v1822NetLogBuf.clear();
        }

        SteamP2P_CloseSocket(activeLegacy.s);
        activeLegacy.s = INVALID_SOCKET;
        SteamP2P_InvokeLegacyConnectFailForTest(steamId, 4u, &hasActive, &closedSession, &cooldownMs);
        TEST_CHECK(!hasActive);
        TEST_CHECK(!closedSession);
        TEST_CHECK(cooldownMs == 60000u);
        {
            std::lock_guard<std::mutex> lk(g_v1822NetLogMutex);
            TEST_CHECK(g_v1822NetLogBuf.find("[STEAM_P2P] connect_fail ") != std::string::npos);
            TEST_CHECK(g_v1822NetLogBuf.find("err=4 activeSlot=0 cooldownMs=60000 closedSession=0") != std::string::npos);
            g_v1822NetLogBuf.clear();
        }

        ScopedMockGnsEnv env(0u, 1024u * 1024u);
        env.hub.simulateConnectFail = true;
        TEST_CHECK(SteamP2P_Connect(76561198000018206ULL, SAVE_SYNC_PORT, 150u, 500u, nullptr) == INVALID_SOCKET);
        {
            std::lock_guard<std::mutex> lk(g_v1822NetLogMutex);
            TEST_CHECK(g_v1822NetLogBuf.find("[STEAM_P2P] connect_result ") != std::string::npos);
            TEST_CHECK(g_v1822NetLogBuf.find("ok=0") != std::string::npos);
        }
    }

    SaveSync_Bind(&g_mockHost);
    Network_Bind(&g_mockHost);
    SteamP2P_Bind(&g_mockHost);
    return true;
}

} // namespace

bool SubTest_V1817_SaveDeltaAndSteamP2PBulk()
{
    printf("    [V1817-3: SaveDelta Manifest, 64KB Block Patch, CRC/FNV Verification & Cold Fallback] ...\n");
    fflush(stdout);
    if (!SubTest_V1817_SaveDeltaManifestPackApplyAndFallback()) return false;

    printf("    [V1817-3b: SaveDelta Cyrillic/Unicode Paths (Delta & Cold Fallback)] ...\n");
    fflush(stdout);
    if (!SubTest_V1817_SaveDeltaCyrillicAndUnicodePaths()) return false;

    printf("    [V1817-3c: SaveDelta Partial Blocks, Grow/Shrink, >80%% Abort Rollback & Strict Fallback] ...\n");
    fflush(stdout);
    if (!SubTest_V1817_SaveDeltaPartialGrowShrinkAbortAndStrictFallback()) return false;

    printf("    [V1817-3d: SaveDelta Malformed Manifest & Recipe Bounds/Overflow/OOM Rejection] ...\n");
    fflush(stdout);
    if (!SubTest_V1817_SaveDeltaMalformedManifestAndRecipeRejection()) return false;

    printf("    [V1817-4: SteamP2P Bulk Policy (5556 vs 5560, Small-Chunk ACKs, Receiver Pump) & 8MB Default Window] ...\n");
    fflush(stdout);
    if (!SubTest_V1817_SteamP2PBulkModeAndAckPacing()) return false;

    printf("    [V1818-GNS: SteamNetworkingSockets012 / Utils004 Transport, Backpressure & 1MB Legacy Window] ...\n");
    fflush(stdout);
    if (!SubTest_V1818_SteamGnsSocketsAndAckWindow()) return false;
    return true;
}

bool Test_V1818_SteamGnsSaveTransferE2E()
{
    namespace fs = std::filesystem;
    if (!H) { TsmBind(&g_mockHost); }
    TEST_CHECK(NetworkInit());

    const fs::path root = fs::path(g_mockBaseDir) / "v1818_save_transfer_e2e";
    ScopedTempDirGuard dirGuard(root);

    // Case 1: Full cold + warm SaveDelta E2E over SteamNetworkingSockets012 (~50ms WAN RTT, 1MB queue cap)
    {
        ScopedMockGnsEnv env(25u, 1024u * 1024u);
        ScopedSteamTestSocket hostSock, cliSock;
        TEST_CHECK(OpenMockGnsConnectedPair(&env.hub, &hostSock.s, &cliSock.s));
        TEST_CHECK(RunColdAndWarmSaveDeltaOverSockets(
            hostSock.s, cliSock.s, root / "gns", "SteamP2P", 8388608u, true, true));
        TEST_CHECK(env.hub.liveMsgs.load() == 0);
        TEST_CHECK(env.hub.limitExceededHits.load() > 0);
    }

    // Case 2: Mid-transfer ClosedByPeer disconnect and cancelFlag abort over Steam GNS
    TEST_CHECK(RunMidTransferDisconnectOrCancelCase(root, false));
    TEST_CHECK(RunMidTransferDisconnectOrCancelCase(root, true));

    // Case 3: Real WinSock TCP loopback cold + warm SaveDelta E2E + ACK-batching verification
    {
        ScopedWinSocket srv, cli;
        TEST_CHECK(OpenLoopbackTcpPair(&srv.s, &cli.s));
        TEST_CHECK(RunColdAndWarmSaveDeltaOverSockets(
            srv.s, cli.s, root / "tcp", "TCP", 8388608u, false, true));
    }

    // Case 4: Legacy fallback policy & 1 MB default window verification when GNS is absent
    {
        ScopedMockGnsEnv env(0u, 1024u * 1024u);
        env.hub.simulateConnectFail = true;
        TEST_CHECK(SteamP2P_Connect(76561198000018194ULL, SAVE_SYNC_PORT, 150u, 500u, nullptr) == INVALID_SOCKET);
    }
    ScopedSteamTestSocket legacySock;
    legacySock.s = SteamP2P_CreateTestSocketForTest(76561198000018195ULL, SAVE_SYNC_PORT, 955u, 500u, true);
    TEST_CHECK(legacySock.s != INVALID_SOCKET && !SteamP2P_IsGnsSocket(legacySock.s));
    uint32_t chunk = 0;
    int32_t qCap = 0;
    int sendType = 0, pumpMax = 0;
    SteamP2P_SetBulkMode(legacySock.s, true);
    TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(legacySock.s, &chunk, &qCap, &sendType, 65536u, &pumpMax));
    TEST_CHECK(chunk == 16384u && qCap == 524288 && sendType == 2 && pumpMax == 256);
    SteamP2P_SetBulkMode(legacySock.s, false);

    // Case 5: GNS cold SDR connect budget, fast-reject retry, and idle client callback pump (Root Cause #1)
    TEST_CHECK(RunGnsConnectBudgetAndFastRejectRetryCase());

    // Case 6: GNS DrainGnsSlotMessagesLocked 20MB>16MB overflow guard, recvBuf fast-path & live ICE relay refresh (Root Causes #2 & #4)
    TEST_CHECK(RunGnsDrainOverflowAndRelayRefreshCase());

    // Case 7: WAN staggered-chunk (>5ms gap) ACK-storm & stall regression test (Root Cause #3)
    TEST_CHECK(RunWanStaggeredChunkNoAckStormCase(root));

    // Case 8: Client zero-copy backup rename fast-path (Root Cause #5)
    TEST_CHECK(RunZeroCopyBackupRenameCase(root));

    // Case 9: GNS SDR penalty == 15, Lockstep silence timeouts, and GNS/legacy/TCP/INVALID socket diag
    TEST_CHECK(RunGnsSdrPenaltyTimeoutAndSocketDiagCase());

    // Case 10: v1.8.22 TCP 20s timeout, Steam P2P error=4 probe/cooldown guard, Step 7 readiness handshake
    TEST_CHECK(RunV1822_NetStabilityFixesCase());

    return true;
}

static bool SubTest_Perf_LsMessageSsoBatchDrainAndControlInterleave()
{
    // 1. LsMessage 64 B inline SSO vs >64 B heap allocation (with move semantics)
    struct SsoCase { size_t sz; bool expectInline; };
    const SsoCase kCases[] = {
        { 0u, true }, { 1u, true }, { 12u, true }, { 64u, true }, { 65u, false }, { 512u, false }
    };
    for (const auto& c : kCases) {
        bool isInline = false;
        uint8_t first = 0xAAu, last = 0xAAu;
        TEST_CHECK(LockstepNet_TestMessageSsoForTest(c.sz, &isInline, &first, &last));
        TEST_CHECK(isInline == c.expectInline);
        if (c.sz > 0u) {
            const uint8_t expFirst = 7u;
            const uint8_t expLast = static_cast<uint8_t>(((c.sz - 1u) * 29u + 7u) & 0xFFu);
            TEST_CHECK(first == expFirst && last == expLast);
        }
    }

    // 2. Batch inbox drain via LockstepNet_EnqueueInboxForTest + LockstepNet_Poll()
    LockstepNet_Close();
    LockstepNet_ResetTelemetry();

#pragma pack(push, 1)
    struct WireGrant { unsigned long long tick; int speed; };
    struct WireState { int paused; int speed; uint8_t speedControlMode; };
#pragma pack(pop)

    for (unsigned long long t = 1ULL; t <= 5ULL; ++t) {
        const WireGrant g = { t, 2 };
        LockstepNet_EnqueueInboxForTest(LS_GRANT, &g, sizeof(g));
    }
    const WireState stMsg = { 1, 3, 0u };
    LockstepNet_EnqueueInboxForTest(LS_STATE, &stMsg, sizeof(stMsg));

    LockstepNet_Poll();

    bool hostPaused = false;
    int hostSpeed = 0;
    TEST_CHECK(LockstepNet_HostState(&hostPaused, &hostSpeed));
    TEST_CHECK(hostPaused && hostSpeed == 3);
    for (unsigned long long t = 1ULL; t <= 5ULL; ++t) {
        int spd = 0;
        TEST_CHECK(LockstepNet_TakeGrant(t, &spd));
        TEST_CHECK(spd == 2);
    }
    int extraSpd = 0;
    TEST_CHECK(!LockstepNet_TakeGrant(6ULL, &extraSpd));

    // 3. Dedicated SendThread chunked bulk (LS_CLIENT_LOGS) + control queue (LS_PING / LS_GRANT) roundtrip
    TEST_CHECK(NetworkInit());
    Network_SetLoopbackOnlyForTest(true);
    const uint16_t port = ReserveEphemeralTcpPort();
    TEST_CHECK(port != 0u);
    LockstepNet_SetPortForTest(port);

    volatile bool cancel = false;
    bool joinOk = false;
    std::thread joinTh([&]() {
        joinOk = LockstepNet_Join("127.0.0.1", 4000u, &cancel);
    });
    TEST_CHECK(LockstepNet_Host(4000u, &cancel));
    joinTh.join();
    TEST_CHECK(joinOk && LockstepNet_IsConnected());

    const bool savedSendLogs = TwoStates_GetSendClientLogs();
    TwoStates_SetSendClientLogs(true);
    LockstepNet_SendClientLogs("PERF_TEST");
    LockstepNet_Ping();
    LockstepNet_Grant(100ULL, 1);

    unsigned long long rtt = 0;
    bool gotGrant = false;
    for (int i = 0; i < 100 && (!LockstepNet_RoundTrip(&rtt) || !gotGrant); ++i) {
        LockstepNet_Poll();
        int spd = 0;
        if (LockstepNet_TakeGrant(100ULL, &spd)) gotGrant = (spd == 1);
        Sleep(10);
    }
    TEST_CHECK(LockstepNet_RoundTrip(&rtt));
    TEST_CHECK(gotGrant);
    TwoStates_SetSendClientLogs(savedSendLogs);
    LockstepNet_Close();
    LockstepNet_SetPortForTest(0u);
    return true;
}

static bool SubTest_Perf_SaveDeltaSinglePassAbortStreamHashAnd256KbNet()
{
    namespace fs = std::filesystem;
    const fs::path root = fs::path(g_mockBaseDir) / "perf_savedelta_singlepass";
    std::error_code ec;
    fs::remove_all(root, ec);
    ScopedTempDirGuard cleanup(root);

    const fs::path baseDir = root / "base";
    const fs::path newDir  = root / "new";
    const fs::path outDir  = root / "out";
    const fs::path abortAllBase = root / "abort_all_base";
    const fs::path abortAllNew  = root / "abort_all_new";
    const fs::path abortAllOut  = root / "abort_all_out";
    const fs::path zipMix  = root / "mix_delta.zip";
    const fs::path zipAll  = root / "abort_all.zip";
    const fs::path zipFull = root / "zip_progress.zip";

    // 1. Mixed <256KB (unchanged + modified), >=256KB patched, >=256KB >80% abort (staged in-memory without writing blkStream)
    const auto smallKeep = MakeDeterministicPattern(32u * 1024u, 0x1010u);
    const auto smallModBase = MakeDeterministicPattern(64u * 1024u, 0x2020u);
    auto smallModNew = smallModBase;
    smallModNew[123] ^= 0xFFu;

    const auto largePatchBase = MakeDeterministicPattern(8u * SAVE_DELTA_BLOCK_SIZE + 500u, 0x3030u);
    auto largePatchNew = largePatchBase;
    largePatchNew[2u * SAVE_DELTA_BLOCK_SIZE + 17u] ^= 0xAAu; // 1/9 blocks dirty -> patched!

    const auto largeAbortBase = MakeDeterministicPattern(10u * SAVE_DELTA_BLOCK_SIZE, 0x4040u);
    auto largeAbortNew = largeAbortBase;
    for (size_t b = 0; b < 9u; ++b) {
        largeAbortNew[b * SAVE_DELTA_BLOCK_SIZE + 9u] ^= 0x55u; // 9/10 > 80% dirty -> aborted in-memory!
    }

    TEST_CHECK(WriteBytesFile(baseDir / "small_keep.bin", smallKeep));
    TEST_CHECK(WriteBytesFile(baseDir / "small_mod.bin", smallModBase));
    TEST_CHECK(WriteBytesFile(baseDir / "large_patch.bin", largePatchBase));
    TEST_CHECK(WriteBytesFile(baseDir / "large_abort.bin", largeAbortBase));

    TEST_CHECK(WriteBytesFile(newDir / "small_keep.bin", smallKeep));
    TEST_CHECK(WriteBytesFile(newDir / "small_mod.bin", smallModNew));
    TEST_CHECK(WriteBytesFile(newDir / "large_patch.bin", largePatchNew));
    TEST_CHECK(WriteBytesFile(newDir / "large_abort.bin", largeAbortNew));
    TEST_CHECK(WriteBytesFile(newDir / "brand_new_full.bin", smallModNew));

    std::vector<uint8_t> manBytes;
    TEST_CHECK(SaveDelta_BuildManifest(baseDir.string().c_str(), manBytes));
    SaveDeltaManifest man = {};
    TEST_CHECK(SaveDelta_ParseManifest(manBytes.data(), manBytes.size(), &man));

    SaveDeltaStats mixPack = {}, mixApply = {};
    TEST_CHECK(SaveDelta_PackZip(newDir.string().c_str(), &man, zipMix.string().c_str(), &mixPack));
    TEST_CHECK(mixPack.usedDelta);
    TEST_CHECK(mixPack.skippedFiles == 1u);
    TEST_CHECK(mixPack.patchedFiles == 1u);
    TEST_CHECK(mixPack.fullFiles == 3u); // small_mod, large_abort, brand_new_full
    TEST_CHECK(mixPack.aborts80 == 1u);
    // Block stream MUST contain ONLY the 1 dirty block from large_patch.bin (0 dirty blocks leaked from large_abort.bin!)
    TEST_CHECK(mixPack.blockStreamBytes == SAVE_DELTA_BLOCK_SIZE);

    TEST_CHECK(SaveDelta_ApplyZip(zipMix.string().c_str(), baseDir.string().c_str(), outDir.string().c_str(), &mixApply));
    TEST_CHECK(mixApply.usedDelta && mixApply.archiveBytes == mixPack.archiveBytes);
    std::vector<uint8_t> got;
    TEST_CHECK(ReadBytesFile(outDir / "small_keep.bin", got) && got == smallKeep);
    TEST_CHECK(ReadBytesFile(outDir / "small_mod.bin", got) && got == smallModNew);
    TEST_CHECK(ReadBytesFile(outDir / "large_patch.bin", got) && got == largePatchNew);
    TEST_CHECK(ReadBytesFile(outDir / "large_abort.bin", got) && got == largeAbortNew);
    TEST_CHECK(ReadBytesFile(outDir / "brand_new_full.bin", got) && got == smallModNew);

    // 2. All-abort case (0 reused/patched files) -> blockStreamBytes == 0, usedDelta == false, stream-hash roundtrip
    TEST_CHECK(WriteBytesFile(abortAllBase / "only_abort.bin", largeAbortBase));
    TEST_CHECK(WriteBytesFile(abortAllNew / "only_abort.bin", largeAbortNew));
    std::vector<uint8_t> allManBytes;
    TEST_CHECK(SaveDelta_BuildManifest(abortAllBase.string().c_str(), allManBytes));
    SaveDeltaManifest allMan = {};
    TEST_CHECK(SaveDelta_ParseManifest(allManBytes.data(), allManBytes.size(), &allMan));
    SaveDeltaStats allPack = {}, allApply = {};
    TEST_CHECK(SaveDelta_PackZip(abortAllNew.string().c_str(), &allMan, zipAll.string().c_str(), &allPack));
    TEST_CHECK(!allPack.usedDelta && allPack.aborts80 == 1u && allPack.blockStreamBytes == 0ULL);
    TEST_CHECK(SaveDelta_ApplyZip(zipAll.string().c_str(), abortAllBase.string().c_str(), abortAllOut.string().c_str(), &allApply));
    TEST_CHECK(ReadBytesFile(abortAllOut / "only_abort.bin", got) && got == largeAbortNew);

    // 3. ZipSaveDirectory single-walk progress callback parity
    struct ProgState { size_t calls; size_t lastDone; size_t lastTotal; } prog = {};
    auto progCb = [](size_t done, size_t total, void* ud) {
        auto* p = static_cast<ProgState*>(ud);
        p->calls++;
        p->lastDone = done;
        p->lastTotal = total;
    };
    TEST_CHECK(ZipSaveDirectory(newDir.string().c_str(), zipFull.string().c_str(), progCb, &prog));
    TEST_CHECK(prog.calls == 5u && prog.lastDone == 5u && prog.lastTotal == 5u);

    // 4. NetworkReceiveFileAckPaced 256 KB buffer (>= 256 KB file) over loopback TCP
    const fs::path netIn = root / "net_256k_in.bin";
    const fs::path netOut = root / "net_256k_out.bin";
    const auto bigPayload = MakeDeterministicPattern(1536u * 1024u, 0x9090u);
    TEST_CHECK(WriteBytesFile(netIn, bigPayload));
    ScopedWinSocket srv, cli;
    TEST_CHECK(OpenLoopbackTcpPair(&srv.s, &cli.s));
    ScopedNetLogSink netSink(&V1822NetLogSink);
    bool sendOk = false, recvOk = false;
    std::thread tx([&]() {
        sendOk = NetworkSendFileAckPaced(srv.s, netIn.string().c_str(), nullptr, nullptr, nullptr);
    });
    recvOk = NetworkReceiveFileAckPaced(cli.s, netOut.string().c_str(), nullptr, nullptr, nullptr);
    tx.join();
    TEST_CHECK(sendOk && recvOk);
    TEST_CHECK(ReadBytesFile(netOut, got) && got == bigPayload);
    {
        std::lock_guard<std::mutex> lk(g_v1822NetLogMutex);
        TEST_CHECK(g_v1822NetLogBuf.find("[NET_BULK] dir=RECV transport=TCP bytes=1572864 ") != std::string::npos);
        TEST_CHECK(g_v1822NetLogBuf.find("ok=1 err=none") != std::string::npos);
    }

    // 5. SaveDelta_ApplyZip removes partially written destination file on cancellation / failure
    const fs::path cancelOut = root / "cancel_cleanup_out";
    volatile bool cancelNow = true;
    SaveDeltaStats cancelStats = {};
    TEST_CHECK(!SaveDelta_ApplyZip(zipAll.string().c_str(), abortAllBase.string().c_str(),
                                   cancelOut.string().c_str(), &cancelStats,
                                   nullptr, nullptr, &cancelNow));
    TEST_CHECK(!fs::exists(cancelOut / "only_abort.bin"));
    return true;
}

bool Test_Perf_LsMessageSsoBulkAndSaveDeltaSinglePass()
{
    printf("    [Perf Net-1: LsMessage 64B SSO, batch inbox drain & chunked bulk vs ping/grant] ...\n");
    fflush(stdout);
    if (!SubTest_Perf_LsMessageSsoBatchDrainAndControlInterleave()) return false;

    printf("    [Perf SaveDelta-1: Single-pass scan, in-memory >80%% abort, stream-hash & 256KB recv] ...\n");
    fflush(stdout);
    if (!SubTest_Perf_SaveDeltaSinglePassAbortStreamHashAnd256KbNet()) return false;

    return true;
}

namespace {

static bool SubTest_V1828_JoinGnsConnectBudgetShortTimeoutClampAndCancelSleep()
{
    // 1. LOCKSTEP_JOIN_ATTEMPT_TIMEOUT_MS (>= 24000 ms) grants channel 5560 the full 14 s (warm SDR) /
    //    20 s (cold SDR) Steam GNS connect budget instead of the truncated 3000 ms budget from 5000 ms.
    TEST_CHECK(LOCKSTEP_JOIN_ATTEMPT_TIMEOUT_MS >= 24000u);
    TEST_CHECK(LockstepNet_ComputeJoinAttemptTimeoutMs(0u, 0ULL) == LOCKSTEP_JOIN_ATTEMPT_TIMEOUT_MS);
    const DWORD firstSlice = LockstepNet_ComputeJoinAttemptTimeoutMs(180000u, 0ULL);
    TEST_CHECK(firstSlice == LOCKSTEP_JOIN_ATTEMPT_TIMEOUT_MS);
    TEST_CHECK(SteamP2P_ComputeGnsConnectBudgetMs(firstSlice, true, true) >= 14000u);
    TEST_CHECK(SteamP2P_ComputeGnsConnectBudgetMs(firstSlice, true, false) >= 20000u);

    // 2. Short unit-test timeoutMs budgets are strictly respected without stretching to 24 s.
    TEST_CHECK(LockstepNet_ComputeJoinAttemptTimeoutMs(350u, 0ULL) == 350u);
    TEST_CHECK(LockstepNet_ComputeJoinAttemptTimeoutMs(350u, 200ULL) == 150u);
    TEST_CHECK(LockstepNet_ComputeJoinAttemptTimeoutMs(350u, 350ULL) == 0u);
    TEST_CHECK(LockstepNet_ComputeJoinAttemptTimeoutMs(350u, 1500ULL) == 0u);
    TEST_CHECK(LockstepNet_ComputeJoinAttemptTimeoutMs(180000u, 175000ULL) == 5000u);

    // 3. Real short-timeout LockstepNet_Join returns within < 1200 ms when no Host is listening.
    TEST_CHECK(NetworkInit());
    Network_SetLoopbackOnlyForTest(true);
    const uint16_t deadPort = ReserveEphemeralTcpPort();
    TEST_CHECK(deadPort != 0u);
    LockstepNet_SetPortForTest(deadPort);
    volatile bool joinCancel = false;
    const ULONGLONG tJoin0 = GetTickCount64();
    TEST_CHECK(!LockstepNet_Join("127.0.0.1", 180u, &joinCancel));
    const ULONGLONG joinElapsed = GetTickCount64() - tJoin0;
    TEST_CHECK(joinElapsed < 1500ULL);
    LockstepNet_SetPortForTest(0u);

    // 4. NetworkSleepCancelableMs wakes immediately when cancelFlag flips true.
    volatile bool sleepCancel = false;
    TEST_CHECK(NetworkSleepCancelableMs(20u, &sleepCancel));
    std::thread cancelTh([&]() {
        Sleep(35);
        sleepCancel = true;
    });
    const ULONGLONG tSleep0 = GetTickCount64();
    const bool completedFull = NetworkSleepCancelableMs(3000u, &sleepCancel);
    const ULONGLONG sleepElapsed = GetTickCount64() - tSleep0;
    cancelTh.join();
    TEST_CHECK(!completedFull);
    TEST_CHECK(sleepElapsed < 800ULL);
    return true;
}

static bool SubTest_V1828_HostLoadHeartbeatsSlidingDeadlineAndDeadSocketAbort()
{
    SaveSync_ResetDisconnectForTest();
    TEST_CHECK(SAVE_SYNC_LOAD_HEARTBEAT_INTERVAL_MS == 2000u);

    // 1. World-load heartbeat text formatting (RU & EN, Host & Client)
    char hbRuHost[128] = {}, hbEnHost[128] = {}, hbRuCli[128] = {}, hbEnCli[128] = {};
    SaveSync_FormatWorldLoadHeartbeatText(true, 42ULL, true, hbRuHost, sizeof(hbRuHost));
    SaveSync_FormatWorldLoadHeartbeatText(true, 42ULL, false, hbEnHost, sizeof(hbEnHost));
    SaveSync_FormatWorldLoadHeartbeatText(false, 9ULL, true, hbRuCli, sizeof(hbRuCli));
    SaveSync_FormatWorldLoadHeartbeatText(false, 9ULL, false, hbEnCli, sizeof(hbEnCli));
    TEST_CHECK(strstr(hbRuHost, "(42") != nullptr);
    TEST_CHECK(strcmp(hbEnHost, "host loading world (42s)") == 0);
    TEST_CHECK(strstr(hbRuCli, "(9") != nullptr);
    TEST_CHECK(strcmp(hbEnCli, "loading the world (9s)") == 0);

    // INVALID_SOCKET heartbeat send fails gracefully without faulting
    TEST_CHECK(!SaveSync_SendWorldLoadHeartbeatForTest(static_cast<uintptr_t>(INVALID_SOCKET), true, 4ULL));

    // 2. Host MSG_STEP heartbeats extend Client Step 7 wait well past initial readyTimeoutMs (240 ms):
    //    Host sends 6 heartbeats every 75 ms (450 ms total > 240 ms initial deadline) before upgrading.
    //    Without sliding deadline refresh in WaitForJoinControlMsgEx, Client would fail at 240 ms!
    {
        ScopedWinSocket ctrlHost, ctrlCli;
        TEST_CHECK(OpenLoopbackTcpPair(&ctrlHost.s, &ctrlCli.s));
        SyncBlock_SetActive(true, "Step7 heartbeat test");

        bool hostUpgraded = false;
        bool peerFallback = true;
        std::thread hostTh([&]() {
            for (unsigned long long i = 1ULL; i <= 6ULL; ++i) {
                Sleep(75);
                if (!SaveSync_SendWorldLoadHeartbeatForTest(static_cast<uintptr_t>(ctrlHost.s), true, i * 2ULL)) {
                    return;
                }
            }
            hostUpgraded = SaveSync_HostUpgradeControlSocketToLockstepForTest(
                static_cast<uintptr_t>(ctrlHost.s), 2000u, 2000u, &peerFallback);
        });

        bool hostFallback = true;
        const ULONGLONG t0 = GetTickCount64();
        const bool cliUpgraded = SaveSync_ClientUpgradeControlSocketToLockstepForTest(
            static_cast<uintptr_t>(ctrlCli.s), 240u, &hostFallback);
        const ULONGLONG waitedMs = GetTickCount64() - t0;
        hostTh.join();
        SyncBlock_SetActive(false, nullptr);

        TEST_CHECK(cliUpgraded && hostUpgraded);
        TEST_CHECK(!peerFallback && !hostFallback);
        TEST_CHECK(waitedMs >= 380ULL);
    }

    // 3. Silent/frozen Host (0 heartbeats) MUST still time out cleanly near readyTimeoutMs (180 ms)
    {
        ScopedWinSocket ctrlHost, ctrlCli;
        TEST_CHECK(OpenLoopbackTcpPair(&ctrlHost.s, &ctrlCli.s));
        bool hostFallback = false;
        const ULONGLONG t0 = GetTickCount64();
        const bool cliOk = SaveSync_ClientUpgradeControlSocketToLockstepForTest(
            static_cast<uintptr_t>(ctrlCli.s), 180u, &hostFallback);
        const ULONGLONG elapsed = GetTickCount64() - t0;
        TEST_CHECK(!cliOk && !hostFallback);
        TEST_CHECK(elapsed >= 140ULL && elapsed < 1500ULL);
    }

    // 4. Dead/dropped Host socket after 1 heartbeat aborts immediately without hanging
    {
        ScopedWinSocket ctrlHost, ctrlCli;
        TEST_CHECK(OpenLoopbackTcpPair(&ctrlHost.s, &ctrlCli.s));
        std::thread dropTh([&]() {
            Sleep(40);
            (void)SaveSync_SendWorldLoadHeartbeatForTest(static_cast<uintptr_t>(ctrlHost.s), true, 2ULL);
            Sleep(40);
            closesocket(ctrlHost.s);
            ctrlHost.s = INVALID_SOCKET;
        });
        const ULONGLONG t0 = GetTickCount64();
        const bool cliOk = SaveSync_ClientUpgradeControlSocketToLockstepForTest(
            static_cast<uintptr_t>(ctrlCli.s), 5000u, nullptr);
        const ULONGLONG elapsed = GetTickCount64() - t0;
        dropTh.join();
        TEST_CHECK(!cliOk);
        TEST_CHECK(elapsed < 1500ULL);
    }

    return true;
}

static bool SubTest_V1828_SinglePortSocketUpgradeFallbackAndLowLatencySteamP2P()
{
    SaveSync_ResetDisconnectForTest();
    LockstepNet_Close();
    LockstepNet_ResetTelemetry();

    // 1. Single-port TCP control-socket upgrade + LockstepNet_AdoptSocket with 0 residual SessionMsg bytes
    {
        ScopedNetLogSink netSink(&V1822NetLogSink);
        {
            std::lock_guard<std::mutex> lk(g_v1822NetLogMutex);
            g_v1822NetLogBuf.clear();
        }
        ScopedWinSocket ctrlHost, ctrlCli;
        TEST_CHECK(OpenLoopbackTcpPair(&ctrlHost.s, &ctrlCli.s));

        bool hostOk = false;
        bool peerFallback = true;
        std::thread hostTh([&]() {
            hostOk = SaveSync_HostUpgradeControlSocketToLockstepForTest(
                static_cast<uintptr_t>(ctrlHost.s), 2000u, 2000u, &peerFallback);
        });
        bool hostFallback = true;
        const bool cliOk = SaveSync_ClientUpgradeControlSocketToLockstepForTest(
            static_cast<uintptr_t>(ctrlCli.s), 2000u, &hostFallback);
        hostTh.join();
        TEST_CHECK(hostOk && cliOk && !peerFallback && !hostFallback);

        {
            std::lock_guard<std::mutex> lk(g_v1822NetLogMutex);
            TEST_CHECK(g_v1822NetLogBuf.find("[SAVE_SYNC] step7_socket_upgrade role=HOST ok=1 transport=TCP") != std::string::npos);
            TEST_CHECK(g_v1822NetLogBuf.find("[SAVE_SYNC] step7_socket_upgrade role=CLIENT ok=1 transport=TCP") != std::string::npos);
        }

        // Detach ctrlHost from ScopedWinSocket and adopt directly into LockstepNet (Host side)
        const SOCKET adoptedHostSock = ctrlHost.s;
        ctrlHost.s = INVALID_SOCKET;
        TEST_CHECK(LockstepNet_AdoptSocket(static_cast<uintptr_t>(adoptedHostSock), true));
        TEST_CHECK(LockstepNet_IsConnected() && LockstepNet_IsHost() && !LockstepNet_IsSteamP2P());

        // Exchange real LsHeader frames between LockstepNet (Host) and raw ctrlCli (Client):
        // proves zero leftover SessionMsg bytes remained in flight in either direction!
#pragma pack(push, 1)
        struct RawLsHdr { unsigned type; unsigned size; };
        struct RawLsGrant { unsigned long long tick; int speed; };
#pragma pack(pop)
        LockstepNet_Grant(77ULL, 2);
        RawLsHdr gotHdr = {};
        RawLsGrant gotGrant = {};
        TEST_CHECK(NetworkRecvExact(ctrlCli.s, &gotHdr, sizeof(gotHdr)));
        TEST_CHECK(gotHdr.type == 1u /* LS_GRANT */ && gotHdr.size == sizeof(gotGrant));
        TEST_CHECK(NetworkRecvExact(ctrlCli.s, &gotGrant, sizeof(gotGrant)));
        TEST_CHECK(gotGrant.tick == 77ULL && gotGrant.speed == 2);

        const unsigned long long ackTick = 77ULL;
        const RawLsHdr ackHdr = { 4u /* LS_ACK */, static_cast<unsigned>(sizeof(ackTick)) };
        TEST_CHECK(NetworkSendExact(ctrlCli.s, &ackHdr, sizeof(ackHdr)));
        TEST_CHECK(NetworkSendExact(ctrlCli.s, &ackTick, sizeof(ackTick)));

        bool ackApplied = false;
        for (int i = 0; i < 60 && !ackApplied; ++i) {
            LockstepNet_Poll();
            if (LockstepNet_Flow().behind == 0ULL) ackApplied = true;
            else Sleep(10);
        }
        TEST_CHECK(ackApplied);
        LockstepNet_Close();
    }

    // 2. Fallback negotiation:
    //    (a) Legacy Client sends MSG_READY(percent=-1) -> Host sets outPeerRequestedFallback=true
    //    (b) Legacy Host replies MSG_READY(percent=-1) -> Client sets outHostRequestedFallback=true
    {
#pragma pack(push, 1)
        struct RawSessionMsg { int code; int step; int percent; char text[64]; };
#pragma pack(pop)
        static_assert(sizeof(RawSessionMsg) == 76u, "RawSessionMsg must match SessionMsg");

        ScopedWinSocket hA, cA;
        TEST_CHECK(OpenLoopbackTcpPair(&hA.s, &cA.s));
        RawSessionMsg legacyReady = {};
        legacyReady.code = 2 /* MSG_READY */;
        legacyReady.step = 7;
        legacyReady.percent = -1;
        TEST_CHECK(NetworkSendExact(cA.s, &legacyReady, sizeof(legacyReady)));
        bool peerReqFb = false;
        TEST_CHECK(!SaveSync_HostUpgradeControlSocketToLockstepForTest(
            static_cast<uintptr_t>(hA.s), 1000u, 1000u, &peerReqFb));
        TEST_CHECK(peerReqFb);

        ScopedWinSocket hB, cB;
        TEST_CHECK(OpenLoopbackTcpPair(&hB.s, &cB.s));
        std::thread legacyHostTh([&]() {
            RawSessionMsg cliReady = {};
            if (NetworkRecvExact(hB.s, &cliReady, sizeof(cliReady)) &&
                cliReady.code == 2 && cliReady.percent == SAVE_SYNC_STEP7_UPGRADE_CAPABLE) {
                RawSessionMsg listenReady = {};
                listenReady.code = 2 /* MSG_READY */;
                listenReady.step = 7;
                listenReady.percent = -1;
                (void)NetworkSendExact(hB.s, &listenReady, sizeof(listenReady));
            }
        });
        bool hostReqFb = false;
        TEST_CHECK(!SaveSync_ClientUpgradeControlSocketToLockstepForTest(
            static_cast<uintptr_t>(cB.s), 1500u, &hostReqFb));
        legacyHostTh.join();
        TEST_CHECK(hostReqFb);
    }

    // 3. Steam P2P channel 5556 upgrade: SteamP2P_MarkSocketLowLatency disables bulk mode permanently
    //    (matching LOCKSTEP_PORT 5560 policy) and LockstepNet_AdoptSocket works over MockGnsConnectedPair!
    {
        ScopedSteamTestSocket legacy5556, legacy5560;
        legacy5556.s = SteamP2P_CreateTestSocketForTest(76561198000018281ULL, SAVE_SYNC_PORT, 18281u, 5000u, true);
        legacy5560.s = SteamP2P_CreateTestSocketForTest(76561198000018282ULL, LOCKSTEP_PORT, 18282u, 0u, true);
        TEST_CHECK(legacy5556.s != INVALID_SOCKET && legacy5560.s != INVALID_SOCKET);

        uint32_t chunkBulk = 0, chunkLow = 0, chunkRef = 0;
        int32_t qBulk = 0, qLow = 0, qRef = 0;
        int stBulk = 0, stLow = 0, stRef = 0, pumpBulk = 0, pumpLow = 0, pumpRef = 0;
        SteamP2P_SetBulkMode(legacy5556.s, true);
        TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(legacy5556.s, &chunkBulk, &qBulk, &stBulk, 65536u, &pumpBulk));
        TEST_CHECK(pumpBulk == 256);

        TEST_CHECK(NetworkPrepareLockstepSocket(legacy5556.s));
        SteamP2P_SetBulkMode(legacy5556.s, true); // MUST be ignored once marked low-latency!
        TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(legacy5556.s, &chunkLow, &qLow, &stLow, 65536u, &pumpLow));
        TEST_CHECK(SteamP2P_GetEffectiveSendPolicyForTest(legacy5560.s, &chunkRef, &qRef, &stRef, 65536u, &pumpRef));
        TEST_CHECK(chunkLow == chunkRef && qLow == qRef && stLow == stRef && pumpLow == 64 && pumpLow == pumpRef);

        ScopedMockGnsEnv env(5u, 1024u * 1024u);
        ScopedSteamTestSocket gnsHost, gnsCli;
        TEST_CHECK(OpenMockGnsConnectedPair(&env.hub, &gnsHost.s, &gnsCli.s));
        bool gnsHostOk = false;
        std::thread gnsTh([&]() {
            gnsHostOk = SaveSync_HostUpgradeControlSocketToLockstepForTest(
                static_cast<uintptr_t>(gnsHost.s), 2000u, 2000u, nullptr);
        });
        const bool gnsCliOk = SaveSync_ClientUpgradeControlSocketToLockstepForTest(
            static_cast<uintptr_t>(gnsCli.s), 2000u, nullptr);
        gnsTh.join();
        TEST_CHECK(gnsHostOk && gnsCliOk);

        const SOCKET adoptedGnsCli = gnsCli.s;
        gnsCli.s = INVALID_SOCKET;
        TEST_CHECK(LockstepNet_AdoptSocket(static_cast<uintptr_t>(adoptedGnsCli), false));
        TEST_CHECK(LockstepNet_IsConnected() && !LockstepNet_IsHost() && LockstepNet_IsSteamP2P());
        LockstepNet_Close();
    }

    SaveSync_Bind(&g_mockHost);
    Network_Bind(&g_mockHost);
    SteamP2P_Bind(&g_mockHost);
    LockstepNet_Bind(&g_mockHost);
    return true;
}

static bool SubTest_V1828_SyncBlockLiveStep7StatusAndElapsedSeconds()
{
    SyncBlock_SetActive(false, nullptr);
    TEST_CHECK(SyncBlock_GetCurrentStepElapsedMs() == 0ULL);

    // 1. Pure formatting: Step < 7 omits elapsed seconds; Step 7/7 appends elapsed seconds unless already embedded
    char buf[256] = {};
    SyncBlock_FormatStepLine(4, 7, "Sending the world to the player", 19ULL, false, buf, sizeof(buf));
    TEST_CHECK(strcmp(buf, "Stage 4/7: Sending the world to the player") == 0);

    SyncBlock_FormatStepLine(7, 7, "Starting synchronous Lockstep simulation", 14ULL, false, buf, sizeof(buf));
    TEST_CHECK(strcmp(buf, "Stage 7/7: Starting synchronous Lockstep simulation (14s)") == 0);

    SyncBlock_FormatStepLine(7, 7, "\xD0\x97\xD0\xB0\xD0\xBF\xD1\x83\xD1\x81\xD0\xBA Lockstep...", 14ULL, true, buf, sizeof(buf));
    TEST_CHECK(strstr(buf, "(14 \xD1\x81)") != nullptr);

    // Embedded heartbeat timer "(42s)" / "(42 с)" MUST NOT duplicate elapsed suffix!
    SyncBlock_FormatStepLine(7, 7, "Waiting for the host - host loading world (42s)", 45ULL, false, buf, sizeof(buf));
    TEST_CHECK(strcmp(buf, "Stage 7/7: Waiting for the host - host loading world (42s)") == 0);

    char ruEmbedded[160] = {};
    char ruHb[96] = {};
    SaveSync_FormatWorldLoadHeartbeatText(true, 42ULL, true, ruHb, sizeof(ruHb));
    _snprintf_s(ruEmbedded, sizeof(ruEmbedded), _TRUNCATE, "Waiting - %s", ruHb);
    SyncBlock_FormatStepLine(7, 7, ruEmbedded, 45ULL, true, buf, sizeof(buf));
    TEST_CHECK(strstr(buf, "(45") == nullptr);

    // 2. Live step elapsed timer lifecycle
    SyncBlock_SetActive(true, "Connecting...");
    SyncBlock_SetStep(6, 7, "Loading world", -1);
    Sleep(30);
    const unsigned long long step6Ms = SyncBlock_GetCurrentStepElapsedMs();
    TEST_CHECK(step6Ms >= 15ULL && step6Ms < 2000ULL);

    SyncBlock_SetStep(7, 7, "Starting Lockstep", -1);
    const unsigned long long step7ResetMs = SyncBlock_GetCurrentStepElapsedMs();
    TEST_CHECK(step7ResetMs <= step6Ms + 15ULL);

    SyncBlock_SetActive(false, nullptr);
    TEST_CHECK(SyncBlock_GetCurrentStepElapsedMs() == 0ULL);
    return true;
}

} // namespace

bool Test_V1828_Step7StartupAndHandoff()
{
    printf("    [V1828-S7a: 24s Join Slice -> Full 14s/20s GNS Budget, Short Timeout Clamp & Cancelable Sleep] ...\n");
    fflush(stdout);
    if (!SubTest_V1828_JoinGnsConnectBudgetShortTimeoutClampAndCancelSleep()) return false;

    printf("    [V1828-S7b: Host MSG_STEP World-Load Heartbeats Sliding Deadline & Silent/Dead Socket Aborts] ...\n");
    fflush(stdout);
    if (!SubTest_V1828_HostLoadHeartbeatsSlidingDeadlineAndDeadSocketAbort()) return false;

    printf("    [V1828-S7c: Single-Port :5556->LockstepNet Upgrade, 0 Residual Bytes, Fallback & LowLatency P2P] ...\n");
    fflush(stdout);
    if (!SubTest_V1828_SinglePortSocketUpgradeFallbackAndLowLatencySteamP2P()) return false;

    printf("    [V1828-S7d: SyncBlock Live Step 7/7 Sub-Phase Status & Non-Duplicated Elapsed Seconds] ...\n");
    fflush(stdout);
    if (!SubTest_V1828_SyncBlockLiveStep7StatusAndElapsedSeconds()) return false;

    return true;
}

namespace {

// ===========================================================================
// Wave 3: 10-Player One-State Hub, 64-Slot SteamP2P, Star Lockstep,
//         Host-Only Speed, Single-Peer Desync Isolation & T_join Hot-Join
// ===========================================================================

#pragma pack(push, 1)
struct S10WireHdr {
    uint32_t type;
    uint32_t size;
};
struct S10WireGrant {
    uint64_t tick;
    int32_t  speed;
};
struct S10WireCmdHead {
    uint64_t afterTick;
    int32_t  kind;
};
struct S10WireHash {
    uint64_t     tick;
    StateSummary s;
};
struct S10WirePing {
    uint64_t sentMs;
    uint8_t  reply;
};
struct S10WireCursorV2 {
    float   x;
    float   y;
    float   z;
    float   camX;
    float   camZ;
    float   camPos[3];
    float   camLookAt[3];
    uint8_t isPing;
    uint8_t playerSlot;
};
#pragma pack(pop)

static_assert(sizeof(S10WireHdr) == 8, "S10WireHdr must match LsHeader");
static_assert(sizeof(S10WireGrant) == 12, "S10WireGrant must match LsGrant");
static_assert(sizeof(S10WireCmdHead) == 12, "S10WireCmdHead must match LsCommandHead");
static_assert(sizeof(S10WireHash) == 224, "S10WireHash must match LsHash");
static_assert(sizeof(S10WireCursorV2) == 46, "S10WireCursorV2 must match LsCursorV2");

constexpr uint32_t kS10LsGrant          = 1u;
constexpr uint32_t kS10LsCmd            = 2u;
constexpr uint32_t kS10LsCmds           = 3u;
constexpr uint32_t kS10LsAck            = 4u;
constexpr uint32_t kS10LsHash           = 5u;
constexpr uint32_t kS10LsPause          = 7u;
constexpr uint32_t kS10LsSpeed          = 8u;
constexpr uint32_t kS10LsPing           = 11u;
constexpr uint32_t kS10LsDesync         = 12u;
constexpr uint32_t kS10LsCursor         = 13u;
constexpr uint32_t kS10LsRoster         = 15u;
constexpr uint32_t kS10LsHotJoinBarrier = 16u;

StateSummary MakeS10SummaryForTick(uint64_t tick, int extraBuildings = 0)
{
    StateSummary s = {};
    s.day            = 12 + static_cast<int>(tick / 60ULL);
    s.year           = 1972;
    s.dayProgress    = 0.35f;
    s.rub            = 1500000.0 + static_cast<double>(tick) * 10.0;
    s.usd            = 450000.0;
    s.buildings      = 24 + extraBuildings;
    s.vehicles       = 8;
    s.citizens       = 320;
    s.hashClock      = 0x1010101000000000ULL ^ tick;
    s.hashBuildings  = 0x2020202000000000ULL ^ (tick * 131ULL) ^ static_cast<uint64_t>(static_cast<unsigned>(extraBuildings));
    s.hashVehicles   = 0x3030303000000000ULL ^ (tick * 17ULL);
    s.hashCitizens   = 0x4040404000000000ULL ^ (tick * 7ULL);
    return s;
}

bool SendS10Frame(SOCKET sock, uint32_t type, const void* payload, uint32_t size)
{
    const S10WireHdr hdr = { type, size };
    if (!NetworkSendExact(sock, &hdr, sizeof(hdr))) return false;
    if (size > 0u && payload && !NetworkSendExact(sock, payload, size)) return false;
    return true;
}

struct S10WirePeer {
    int                   slot = 2;
    SOCKET                cliSock = INVALID_SOCKET;
    std::thread           worker;
    std::atomic<bool>     stop{ false };
    std::atomic<bool>     emitSampleCmdAndCursor{ false };
    std::atomic<bool>     divergeHashes{ false };
    std::atomic<uint64_t> freezeAfterTick{ UINT64_MAX };
    std::atomic<bool>     sendIdlePings{ false };
    std::atomic<uint64_t> maxGrantedTick{ 0ULL };
    std::atomic<uint32_t> relayedCmdCount{ 0u };
    std::atomic<uint32_t> relayedCmdSenderMask{ 0u };
    std::atomic<uint32_t> relayedCursorSlotMask{ 0u };
    std::atomic<uint32_t> lastRosterEntries{ 0u };
    std::atomic<bool>     gotDesyncFrame{ false };

    S10WirePeer() = default;
    ~S10WirePeer() { Shutdown(); }
    S10WirePeer(const S10WirePeer&) = delete;
    S10WirePeer& operator=(const S10WirePeer&) = delete;

    void Shutdown()
    {
        stop.store(true, std::memory_order_release);
        if (cliSock != INVALID_SOCKET) {
            NetworkShutdownSocket(cliSock);
        }
        if (worker.joinable()) {
            worker.join();
        }
        if (cliSock != INVALID_SOCKET) {
            NetworkCloseSocket(cliSock);
            cliSock = INVALID_SOCKET;
        }
    }

    bool SendSampleCmdAndCursor(uint64_t tick)
    {
        std::vector<uint8_t> cmdBuf(sizeof(S10WireCmdHead) + sizeof(LsMoneyDelta), 0u);
        S10WireCmdHead ch = { tick - 1ULL, LS_CMD_MONEY };
        LsMoneyDelta md = { 100.0 * static_cast<double>(slot), 10.0 * static_cast<double>(slot) };
        memcpy(cmdBuf.data(), &ch, sizeof(ch));
        memcpy(cmdBuf.data() + sizeof(ch), &md, sizeof(md));
        if (!SendS10Frame(cliSock, kS10LsCmd, cmdBuf.data(), static_cast<uint32_t>(cmdBuf.size()))) return false;

        S10WireCursorV2 cur = {};
        cur.x = 100.0f * static_cast<float>(slot);
        cur.y = 15.0f;
        cur.z = 200.0f * static_cast<float>(slot);
        cur.camX = cur.x;
        cur.camZ = cur.z;
        cur.camPos[0] = cur.x;
        cur.camPos[1] = 120.0f;
        cur.camPos[2] = cur.z;
        cur.camLookAt[0] = cur.x + 10.0f;
        cur.camLookAt[1] = 0.0f;
        cur.camLookAt[2] = cur.z + 10.0f;
        cur.isPing = static_cast<uint8_t>((slot == 10) ? 1u : 0u);
        cur.playerSlot = static_cast<uint8_t>(slot);
        return SendS10Frame(cliSock, kS10LsCursor, &cur, sizeof(cur));
    }

    bool OnGrantFrame(const uint8_t* body, uint32_t size)
    {
        if (size != sizeof(S10WireGrant)) return true;
        S10WireGrant gr = {};
        memcpy(&gr, body, sizeof(gr));
        maxGrantedTick.store(gr.tick, std::memory_order_release);
        if (gr.tick > freezeAfterTick.load(std::memory_order_acquire)) {
            return true;
        }
        if (emitSampleCmdAndCursor.load(std::memory_order_acquire) &&
            gr.tick == static_cast<uint64_t>(10 + slot)) {
            if (!SendSampleCmdAndCursor(gr.tick)) return false;
        }
        if ((gr.tick % static_cast<uint64_t>(LOCKSTEP_HASH_TICKS)) == 0ULL) {
            const int extra = divergeHashes.load(std::memory_order_acquire) ? 7 : 0;
            const S10WireHash wh = { gr.tick, MakeS10SummaryForTick(gr.tick, extra) };
            if (!SendS10Frame(cliSock, kS10LsHash, &wh, sizeof(wh))) return false;
        }
        return SendS10Frame(cliSock, kS10LsAck, &gr.tick, sizeof(gr.tick));
    }

    bool DispatchFrame(uint32_t type, const std::vector<uint8_t>& body)
    {
        const uint32_t sz = static_cast<uint32_t>(body.size());
        if (type == kS10LsGrant) {
            return OnGrantFrame(body.data(), sz);
        }
        if (type == kS10LsCmds && sz >= sizeof(S10WireCmdHead)) {
            S10WireCmdHead ch = {};
            memcpy(&ch, body.data(), sizeof(ch));
            const unsigned senderId = (static_cast<unsigned>(ch.kind) >> 24) & 0xFFu;
            const unsigned owner    = (static_cast<unsigned>(ch.kind) >> 16) & 0xFFu;
            if (owner == 1u && senderId >= 1u && senderId <= 10u) {
                relayedCmdCount.fetch_add(1u, std::memory_order_relaxed);
                relayedCmdSenderMask.fetch_or(1u << senderId, std::memory_order_relaxed);
            }
        } else if (type == kS10LsCursor && sz >= sizeof(S10WireCursorV2)) {
            const uint8_t fromSlot = body[sizeof(S10WireCursorV2) - 1u];
            if (fromSlot >= 1u && fromSlot <= 10u) {
                relayedCursorSlotMask.fetch_or(1u << fromSlot, std::memory_order_relaxed);
            }
        } else if (type == kS10LsRoster && (sz % sizeof(LockstepRosterEntry)) == 0u) {
            lastRosterEntries.store(sz / static_cast<uint32_t>(sizeof(LockstepRosterEntry)), std::memory_order_release);
        } else if (type == kS10LsPing && sz == sizeof(S10WirePing)) {
            if (maxGrantedTick.load(std::memory_order_acquire) <= freezeAfterTick.load(std::memory_order_acquire)) {
                S10WirePing pong = {};
                memcpy(&pong, body.data(), sizeof(pong));
                if (pong.reply == 0u) {
                    pong.reply = 1u;
                    return SendS10Frame(cliSock, kS10LsPing, &pong, sizeof(pong));
                }
            }
        } else if (type == kS10LsDesync) {
            gotDesyncFrame.store(true, std::memory_order_release);
        }
        return true;
    }

    void Start()
    {
        worker = std::thread([this]() {
            std::vector<uint8_t> body;
            while (!stop.load(std::memory_order_acquire)) {
                if (!NetworkPollReadableBytes(cliSock, 15u, sizeof(S10WireHdr))) {
                    if (sendIdlePings.load(std::memory_order_acquire) &&
                        maxGrantedTick.load(std::memory_order_acquire) <= freezeAfterTick.load(std::memory_order_acquire)) {
                        const S10WirePing kp = { GetTickCount64(), 0u };
                        if (!SendS10Frame(cliSock, kS10LsPing, &kp, sizeof(kp))) break;
                    }
                    continue;
                }
                S10WireHdr hdr = {};
                if (!NetworkRecvExact(cliSock, &hdr, sizeof(hdr))) break;
                if (hdr.size > 256u * 1024u) break;
                body.resize(hdr.size);
                if (hdr.size > 0u && !NetworkRecvExact(cliSock, body.data(), hdr.size)) break;
                if (!DispatchFrame(hdr.type, body)) break;
            }
        });
    }
};

struct ScopedS10StarCluster {
    S10WirePeer peers[REPUBLICMP_MAX_ONE_STATE_PEERS];

    ~ScopedS10StarCluster()
    {
        ShutdownAll();
    }

    void ShutdownAll()
    {
        for (int i = 0; i < REPUBLICMP_MAX_ONE_STATE_PEERS; ++i) {
            peers[i].stop.store(true, std::memory_order_release);
            if (peers[i].cliSock != INVALID_SOCKET) {
                NetworkShutdownSocket(peers[i].cliSock);
            }
        }
        LockstepNet_Close();
        Commands_SetSession(COMMANDS_OFF);
        LockstepNet_SetHostOnlySpeedControl(false);
        for (int i = 0; i < REPUBLICMP_MAX_ONE_STATE_PEERS; ++i) {
            peers[i].Shutdown();
        }
    }

    bool ConnectNinePeersToHost(bool emitSampleCmds)
    {
        for (int i = 0; i < REPUBLICMP_MAX_ONE_STATE_PEERS; ++i) {
            const int slot = i + 2;
            SOCKET hostSock = INVALID_SOCKET;
            SOCKET cliSock  = INVALID_SOCKET;
            if (!OpenLoopbackTcpPair(&hostSock, &cliSock)) return false;
            char peerName[32] = {};
            _snprintf_s(peerName, sizeof(peerName), _TRUNCATE, "Comrade_%d", slot);
            if (!LockstepNet_HostAddPeer(slot, static_cast<uintptr_t>(hostSock),
                                         0ULL, peerName, static_cast<uint8_t>(slot - 1))) {
                NetworkCloseSocket(hostSock);
                NetworkCloseSocket(cliSock);
                return false;
            }
            peers[i].slot = slot;
            peers[i].cliSock = cliSock;
            peers[i].emitSampleCmdAndCursor.store(emitSampleCmds, std::memory_order_release);
            peers[i].Start();
        }
        return true;
    }
};

bool AdvanceHostTicksBounded(uint64_t fromTick, uint64_t toTick, DWORD perTickTimeoutMs = 3000u)
{
    for (uint64_t t = fromTick; t <= toTick; ++t) {
        const ULONGLONG deadline = GetTickCount64() + perTickTimeoutMs;
        while (!LockstepNet_MayRun(t)) {
            LockstepNet_Poll();
            if (GetTickCount64() >= deadline) return false;
            Sleep(1);
        }
        LockstepNet_Poll();
        Commands_Boundary(t - 1ULL);
        LockstepNet_Grant(t, 2);
        if ((t % static_cast<uint64_t>(LOCKSTEP_HASH_TICKS)) == 0ULL) {
            LockstepNet_StateAfter(t, MakeS10SummaryForTick(t, 0));
        }
    }
    return true;
}

bool WaitUntilHostMatchedTick(uint64_t targetTick, DWORD timeoutMs = 3000u)
{
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    while (LockstepNet_LastMatchedTick() < targetTick) {
        LockstepNet_Poll();
        if (GetTickCount64() >= deadline) return false;
        Sleep(2);
    }
    return true;
}

// ---------------------------------------------------------------------------
// Subtest A: RPMPANN2 + RPMPANN1 compat, Multi-Accept NetworkHostListener,
//            SteamP2P 64-slot allocation, slotCv isolation, CloseListenSocket,
//            3-byte HOST_PONG, and SteamP2P_GetSocketPerfStats
// ---------------------------------------------------------------------------

bool VerifySubTestA_AnnounceV2AndMultiAcceptListener()
{
    // 1. RPMPANN2 (146B curPlayers/maxPlayers) + legacy RPMPANN1 (144B) compat
    static_assert(sizeof(LanAnnouncePacket) == 146u, "RPMPANN2 wire packet must be 146 bytes");
    LanAnnouncePacket annV2 = {};
    annV2.protocol      = REPUBLICMP_PROTOCOL;
    annV2.dllCrc        = 0x74100074u;
    annV2.tcpPort       = 5556u;
    annV2.twoStatesMode = 0u;
    annV2.open          = 1u;
    annV2.serverGuid    = 0x74A0000011223344ULL;
    strncpy_s(annV2.version, REPUBLICMP_VERSION, _TRUNCATE);
    strncpy_s(annV2.hostName, "Hub10Host", _TRUNCATE);
    strncpy_s(annV2.mapName, "save/hub10", _TRUNCATE);
    annV2.curPlayers    = 7u;
    annV2.maxPlayers    = 10u;

    uint8_t wire146[160] = {};
    TEST_CHECK(LanDiscovery_SerializeAnnounce(annV2, wire146, sizeof(wire146)) == 146u);
    TEST_CHECK(memcmp(wire146, "RPMPANN2", 8u) == 0);

    LanAnnouncePacket parsedV2 = {};
    TEST_CHECK(LanDiscovery_ParseAnnounce(wire146, 146u, &parsedV2));
    TEST_CHECK(parsedV2.curPlayers == 7u && parsedV2.maxPlayers == 10u);

    std::vector<LanHostEntry> hosts;
    TEST_CHECK(LanDiscovery_UpsertHost(hosts, parsedV2, "192.168.10.1", 1000ULL));
    TEST_CHECK(hosts.size() == 1u && hosts[0].protocolMatch &&
               hosts[0].curPlayers == 7u && hosts[0].maxPlayers == 10u);

    uint8_t legacy144[144] = {};
    memcpy(legacy144, wire146, 144u);
    memcpy(legacy144, "RPMPANN1", 8u);
    const uint16_t proto73 = 73u;
    memcpy(legacy144 + 8u, &proto73, sizeof(proto73));
    const uint64_t legacyGuid = 0x73B0000055667788ULL;
    memcpy(legacy144 + 12u, &legacyGuid, sizeof(legacyGuid));

    LanAnnouncePacket parsedV1 = {};
    TEST_CHECK(LanDiscovery_ParseAnnounce(legacy144, sizeof(legacy144), &parsedV1));
    TEST_CHECK(parsedV1.protocol == 73 && parsedV1.curPlayers == 1u && parsedV1.maxPlayers == 10u);
    TEST_CHECK(LanDiscovery_UpsertHost(hosts, parsedV1, "192.168.10.2", 1050ULL));
    TEST_CHECK(hosts.size() == 2u && !hosts[1].protocolMatch &&
               hosts[1].curPlayers == 1u && hosts[1].maxPlayers == 10u);

    // 2. Persistent NetworkHostListener (backlog=16) accepting 9 simultaneous loopback TCP clients
    struct ScopedS10LoopbackListen {
        ScopedS10LoopbackListen() { Network_SetLoopbackOnlyForTest(true); }
        ~ScopedS10LoopbackListen() { Network_SetLoopbackOnlyForTest(false); }
    } s10Loopback;
    const uint16_t listenPort = ReserveEphemeralTcpPort();
    TEST_CHECK(listenPort != 0u);
    NetworkHostListener listener = {};
    struct ScopedListenerGuard {
        NetworkHostListener* l;
        ~ScopedListenerGuard() { if (l) NetworkHostCloseListener(l); }
    } listenerGuard{ &listener };

    TEST_CHECK(NetworkHostListen(&listener, listenPort));
    TEST_CHECK(listener.tcpListenSock != INVALID_SOCKET && listener.port == listenPort);

    ScopedWinSocket accepted[REPUBLICMP_MAX_ONE_STATE_PEERS];
    ScopedWinSocket clients[REPUBLICMP_MAX_ONE_STATE_PEERS];
    std::thread connectThreads[REPUBLICMP_MAX_ONE_STATE_PEERS];
    for (int i = 0; i < REPUBLICMP_MAX_ONE_STATE_PEERS; ++i) {
        connectThreads[i] = std::thread([&clients, i, listenPort]() {
            clients[i].s = NetworkConnect("127.0.0.1", listenPort, 3000u, 3000u, nullptr);
        });
    }
    for (int i = 0; i < REPUBLICMP_MAX_ONE_STATE_PEERS; ++i) {
        accepted[i].s = NetworkHostAcceptNext(&listener, 3000u, 2000u, nullptr);
    }
    for (int i = 0; i < REPUBLICMP_MAX_ONE_STATE_PEERS; ++i) {
        if (connectThreads[i].joinable()) connectThreads[i].join();
        TEST_CHECK(clients[i].s != INVALID_SOCKET);
        TEST_CHECK(accepted[i].s != INVALID_SOCKET);
    }
    for (int i = 0; i < REPUBLICMP_MAX_ONE_STATE_PEERS; ++i) {
        const uint32_t token = 0x51000000u + static_cast<uint32_t>(i);
        TEST_CHECK(NetworkSendExact(clients[i].s, &token, sizeof(token)));
    }
    uint32_t seenMask = 0u;
    for (int i = 0; i < REPUBLICMP_MAX_ONE_STATE_PEERS; ++i) {
        uint32_t got = 0u;
        TEST_CHECK(NetworkRecvExact(accepted[i].s, &got, sizeof(got)));
        TEST_CHECK(got >= 0x51000000u && got < 0x51000000u + REPUBLICMP_MAX_ONE_STATE_PEERS);
        seenMask |= (1u << (got - 0x51000000u));
    }
    TEST_CHECK(seenMask == ((1u << REPUBLICMP_MAX_ONE_STATE_PEERS) - 1u));

    NetworkHostCloseListener(&listener);
    TEST_CHECK(listener.tcpListenSock == INVALID_SOCKET && !listener.steamAvail);
    TEST_CHECK(NetworkHostAcceptNext(&listener, 25u, 25u, nullptr) == INVALID_SOCKET);
    return true;
}

bool VerifySubTestA_SteamP2P64SlotsSlotCvPongAndPerfStats()
{
    // 1. 64-slot virtual socket allocation (exceeding old 32-slot cap) + 65th rejection + clean release
    std::vector<ScopedSteamTestSocket> pool(64);
    int allocated = 0;
    for (int i = 0; i < 64; ++i) {
        pool[static_cast<size_t>(i)].s = SteamP2P_CreateTestSocketForTest(
            76561198100000000ULL + static_cast<uint64_t>(i), LOCKSTEP_PORT,
            static_cast<uint32_t>(9100 + i), 0u, true);
        if (pool[static_cast<size_t>(i)].s == INVALID_SOCKET) break;
        ++allocated;
    }
    TEST_CHECK(allocated == 64);
    TEST_CHECK(SteamP2P_CreateTestSocketForTest(76561198100000999ULL, LOCKSTEP_PORT, 9999u, 0u, true) == INVALID_SOCKET);
    pool.clear(); // closes all 64 slots cleanly

    // 2. Per-slot slotCv isolation: injecting frame into sockB wakes ONLY sockB, NOT sockA!
    ScopedSteamTestSocket sockA, sockB;
    sockA.s = SteamP2P_CreateTestSocketForTest(76561198200000001ULL, LOCKSTEP_PORT, 4101u, 0u, true);
    sockB.s = SteamP2P_CreateTestSocketForTest(76561198200000002ULL, LOCKSTEP_PORT, 4102u, 0u, true);
    TEST_CHECK(sockA.s != INVALID_SOCKET && sockB.s != INVALID_SOCKET);

    std::atomic<int> resA{ -99 };
    std::atomic<int> resB{ -99 };
    std::atomic<ULONGLONG> elapsedA{ 0ULL };
    std::atomic<ULONGLONG> elapsedB{ 0ULL };
    std::thread waiterA([&]() {
        const ULONGLONG t0 = GetTickCount64();
        resA.store(SteamP2P_PollReadable(sockA.s, 260u, 4u), std::memory_order_release);
        elapsedA.store(GetTickCount64() - t0, std::memory_order_release);
    });
    std::thread waiterB([&]() {
        const ULONGLONG t0 = GetTickCount64();
        resB.store(SteamP2P_PollReadable(sockB.s, 2000u, 4u), std::memory_order_release);
        elapsedB.store(GetTickCount64() - t0, std::memory_order_release);
    });
    Sleep(30);
    const uint32_t payloadB = 0xCAFEBABEu;
    SteamP2P_InjectTestFrameForTest(
        76561198200000002ULL, 3u /* P2P_FRAME_DATA */, LOCKSTEP_PORT, 4102u, &payloadB, sizeof(payloadB));
    waiterB.join();
    waiterA.join();
    TEST_CHECK(resB.load() == 1 && elapsedB.load() < 220ULL);
    TEST_CHECK(resA.load() == 0 && elapsedA.load() >= 200ULL);

    // 3. 3-byte HOST_PONG (open, curPlayers, maxPlayers) probe cache & dirty-bit transitions
    SteamP2P_ResetHostProbes();
    (void)SteamP2P_ConsumeHostProbeDirty();
    const uint8_t pong3A[3] = { 1u, 6u, 10u };
    SteamP2P_InjectTestFrameForTest(
        76561198300000077ULL, 6u /* P2P_FRAME_HOST_PONG */, SAVE_SYNC_PORT, 0u, pong3A, sizeof(pong3A));
    TEST_CHECK(SteamP2P_ConsumeHostProbeDirty());
    TEST_CHECK(!SteamP2P_ConsumeHostProbeDirty());
    // Identical curPlayers/maxPlayers keeps dirty == false; curPlayers change 6 -> 7 marks dirty == true!
    SteamP2P_InjectTestFrameForTest(
        76561198300000077ULL, 6u /* P2P_FRAME_HOST_PONG */, SAVE_SYNC_PORT, 0u, pong3A, sizeof(pong3A));
    TEST_CHECK(!SteamP2P_ConsumeHostProbeDirty());
    const uint8_t pong3B[3] = { 1u, 7u, 10u };
    SteamP2P_InjectTestFrameForTest(
        76561198300000077ULL, 6u /* P2P_FRAME_HOST_PONG */, SAVE_SYNC_PORT, 0u, pong3B, sizeof(pong3B));
    TEST_CHECK(SteamP2P_ConsumeHostProbeDirty());
    SteamP2P_ResetHostProbes();

    // 4. SteamP2P_CloseListenSocket & SteamP2P_GetSocketPerfStats under Mock GNS
    ScopedMockGnsEnv gnsEnv(5u, 512u * 1024u);
    gnsEnv.hub.conn1Relayed = true;
    SteamP2P_PrepareAccept(SAVE_SYNC_PORT);
    TEST_CHECK(gnsEnv.hub.listenSock != 0u);
    SteamP2P_CloseListenSocket(SAVE_SYNC_PORT);
    TEST_CHECK(gnsEnv.hub.listenSock == 0u);

    ScopedSteamTestSocket gnsHostSock, gnsCliSock;
    TEST_CHECK(OpenMockGnsConnectedPair(&gnsEnv.hub, &gnsHostSock.s, &gnsCliSock.s));
    bool connected = false;
    bool relay = false;
    int queuedBytes = -1;
    int pingMs = -1;
    TEST_CHECK(!SteamP2P_GetSocketPerfStats(INVALID_SOCKET, &connected, &relay, &queuedBytes, &pingMs));
    TEST_CHECK(SteamP2P_GetSocketPerfStats(gnsCliSock.s, &connected, &relay, &queuedBytes, &pingMs));
    TEST_CHECK(connected && relay && queuedBytes >= 0 && pingMs == 25);
    TEST_CHECK(SteamP2P_GetSocketPerfStats(gnsHostSock.s, &connected, &relay, &queuedBytes, &pingMs));
    TEST_CHECK(connected && !relay && queuedBytes >= 0 && pingMs == 25);
    return true;
}

// ---------------------------------------------------------------------------
// Subtest B: 10-Peer Star Lockstep (1 Host + 9 Clients), Mode=0 Commands
//            (senderPlayerId vs stateOwner==1) & CoopPluginSync HOST_ONLY Fix
// ---------------------------------------------------------------------------

struct S10PluginCmdObserveState {
    int  calls = 0;
    bool lastIsRemote = false;
    int  lastStateOwner = 0;
    int  lastSenderRole = -1;
    int  lastSenderStateIdx = -1;
};

S10PluginCmdObserveState g_s10PlugObs = {};

void S10TestPluginOnCommand(int senderRole, int senderStateIdx, unsigned short cmdId,
                            const void* payload, unsigned payloadLen)
{
    (void)cmdId;
    (void)payload;
    (void)payloadLen;
    ++g_s10PlugObs.calls;
    g_s10PlugObs.lastIsRemote       = Commands_IsApplyingRemote();
    g_s10PlugObs.lastStateOwner     = TwoStates_GetCommandOwner();
    g_s10PlugObs.lastSenderRole     = senderRole;
    g_s10PlugObs.lastSenderStateIdx = senderStateIdx;
}

std::vector<uint8_t> BuildS10PluginOpaquePacket(uint64_t pluginHash, uint16_t flags, int32_t spoofedSenderRole)
{
    LsPluginOpaqueHeader hdr = {};
    hdr.pluginIdHash   = pluginHash;
    hdr.cmdId          = 7u;
    hdr.flags          = flags;
    hdr.senderRole     = spoofedSenderRole;
    hdr.senderStateIdx = 0;
    hdr.payloadLen     = 4u;
    const uint32_t bodyWord = 0x12345678u;
    std::vector<uint8_t> out(sizeof(hdr) + sizeof(bodyWord), 0u);
    memcpy(out.data(), &hdr, sizeof(hdr));
    memcpy(out.data() + sizeof(hdr), &bodyWord, sizeof(bodyWord));
    return out;
}

bool VerifySubTestB_TenPeerStarLockstep120Ticks()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    TwoStates_SetMode(COOP_MODE_ONE_STATE);

    ScopedS10StarCluster star;
    LockstepNet_HostInitSession();
    LockstepNet_SetHostOnlySpeedControl(true);
    Commands_SetSession(COMMANDS_HOST);

    TEST_CHECK(LockstepNet_IsHost() && LockstepNet_LocalPlayerId() == 1);
    TEST_CHECK(star.ConnectNinePeersToHost(true));
    TEST_CHECK(LockstepNet_ActivePeerCount() == 9);

    LockstepRosterEntry roster[REPUBLICMP_MAX_ONE_STATE_PLAYERS] = {};
    for (int i = 0; i < REPUBLICMP_MAX_ONE_STATE_PLAYERS; ++i) {
        roster[i].playerSlot = static_cast<uint8_t>(i + 1);
        roster[i].colorIdx   = static_cast<uint8_t>(i);
        roster[i].active     = 1u;
        roster[i].rttMs      = static_cast<uint16_t>(5u + i);
        _snprintf_s(roster[i].playerName, sizeof(roster[i].playerName), _TRUNCATE,
                    i == 0 ? "Host_1" : "Comrade_%d", i + 1);
    }
    LockstepNet_BroadcastRoster(roster, REPUBLICMP_MAX_ONE_STATE_PLAYERS);

    double* worldRub = reinterpret_cast<double*>(g_mockExeBuffer + 0xA1EF20 + 0x5B0);
    *worldRub = 10000.0;

    TEST_CHECK(AdvanceHostTicksBounded(1ULL, 124ULL, 4000u));
    TEST_CHECK(WaitUntilHostMatchedTick(120ULL, 4000u));

    TEST_CHECK(LockstepNet_ActivePeerCount() == 9);
    TEST_CHECK(LockstepNet_LastMatchedTick() == 120ULL);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');

    // Sum of 100.0 * slot for slots 2..10 is 100.0 * 54 == 5400.0
    TEST_CHECK(fabs(*worldRub - 15400.0) < 0.01);

    // Verify Host collected all 9 distinct peer cursors (slots 2..10)
    PartnerCursorInfo peerCursors[REPUBLICMP_MAX_ONE_STATE_PLAYERS] = {};
    uint32_t hostCursorMask = 0u;
    for (int attempt = 0; attempt < 50; ++attempt) {
        LockstepNet_Poll();
        hostCursorMask = 0u;
        int nCur = 0;
        LockstepNet_GetPeerCursors(peerCursors, REPUBLICMP_MAX_ONE_STATE_PLAYERS, &nCur);
        for (int i = 0; i < nCur; ++i) {
            if (peerCursors[i].valid && peerCursors[i].playerSlot >= 2u && peerCursors[i].playerSlot <= 10u &&
                fabsf(peerCursors[i].x - 100.0f * static_cast<float>(peerCursors[i].playerSlot)) < 0.5f) {
                hostCursorMask |= (1u << peerCursors[i].playerSlot);
            }
        }
        if (hostCursorMask == 0x7FCu) break; // bits 2..10
        Sleep(10);
    }
    TEST_CHECK(hostCursorMask == 0x7FCu);

    // Verify star relay delivered all 9 LS_CMDS, all 8 peer cursors, and 10-entry LS_ROSTER to every client
    for (int i = 0; i < REPUBLICMP_MAX_ONE_STATE_PEERS; ++i) {
        const int mySlot = i + 2;
        const uint32_t expectedOtherCursors = 0x7FCu & ~(1u << mySlot);
        for (int wait = 0; wait < 50; ++wait) {
            if (star.peers[i].relayedCmdSenderMask.load() == 0x7FCu &&
                (star.peers[i].relayedCursorSlotMask.load() & expectedOtherCursors) == expectedOtherCursors &&
                star.peers[i].lastRosterEntries.load() == 10u) {
                break;
            }
            Sleep(10);
        }
        TEST_CHECK(star.peers[i].relayedCmdCount.load() == 9u);
        TEST_CHECK(star.peers[i].relayedCmdSenderMask.load() == 0x7FCu);
        TEST_CHECK((star.peers[i].relayedCursorSlotMask.load() & expectedOtherCursors) == expectedOtherCursors);
        TEST_CHECK(star.peers[i].lastRosterEntries.load() == 10u);
    }
    star.ShutdownAll();
    return true;
}

bool VerifySubTestB_CommandsMode0AndPluginHostOnly()
{
    struct ScopedPluginRegCleanup {
        ~ScopedPluginRegCleanup()
        {
            LockstepNet_Close();
            Commands_SetSession(COMMANDS_OFF);
            CoopPluginSync_ResetRegistryForTest();
            CoopPluginSync_Bind(&g_mockHost);
            TwoStates_OnSessionEnded();
        }
    } cleanup;

    TwoStates_OnSessionEnded();
    TwoStates_SetMode(COOP_MODE_ONE_STATE);
    CoopPluginSync_ResetRegistryForTest();
    CoopPluginSync_Bind(&g_mockHost);

    const TsmCoopSyncApi_v1* api = CoopPluginSync_GetApi();
    TEST_CHECK(api != nullptr && api->registerPlugin != nullptr);
    TsmCoopPluginCallbacks_v1 cb = {};
    cb.structSize        = sizeof(cb);
    cb.pluginId          = "s10_hub_probe";
    cb.pluginNetVersion  = 1u;
    cb.onCommand         = &S10TestPluginOnCommand;
    TEST_CHECK(api->registerPlugin(&cb) != 0);

    char normId[COOP_PLUGIN_ID_CAP] = {};
    uint64_t plugHash = 0ULL;
    TEST_CHECK(CoopPluginSync_ParseAndHashPluginId("s10_hub_probe", normId, &plugHash));

    // 1. Mode=0 command separation: Client #2 sends command -> stateOwner == 1 everywhere,
    //    isRemote == true on Host (slot 1) & Clients #3..#10, and isRemote == false ONLY on Client #2!
    const auto normalPkt = BuildS10PluginOpaquePacket(plugHash, 0u, 1);
    g_s10PlugObs = {};
    LockstepNet_HostInitSession();
    Commands_SetSession(COMMANDS_HOST);
    Commands_SubmitRemote(LS_CMD_PLUGIN_OPAQUE, /*fromPlayerId=*/2, normalPkt.data(), normalPkt.size());
    Commands_Boundary(10ULL);
    TEST_CHECK(g_s10PlugObs.calls == 1);
    TEST_CHECK(g_s10PlugObs.lastStateOwner == 1 && g_s10PlugObs.lastIsRemote);
    LockstepNet_Close();

    const int packedFromClient2 = LS_CMD_PLUGIN_OPAQUE | (1 << 16) | (2 << 24);
    for (int clientSlot = 2; clientSlot <= REPUBLICMP_MAX_ONE_STATE_PLAYERS; ++clientSlot) {
        ScopedWinSocket srvPeer;
        SOCKET cliSock = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&srvPeer.s, &cliSock));
        TEST_CHECK(LockstepNet_ClientAdoptHost(clientSlot, static_cast<uintptr_t>(cliSock), 0ULL, nullptr));
        TEST_CHECK(LockstepNet_LocalPlayerId() == clientSlot);
        Commands_SetSession(COMMANDS_PLAYER);

        g_s10PlugObs = {};
        Commands_Receive(packedFromClient2, static_cast<unsigned long long>(20 + clientSlot),
                         normalPkt.data(), normalPkt.size());
        Commands_Boundary(static_cast<unsigned long long>(20 + clientSlot));
        TEST_CHECK(g_s10PlugObs.calls == 1);
        TEST_CHECK(g_s10PlugObs.lastStateOwner == 1);
        if (clientSlot == 2) {
            TEST_CHECK(!g_s10PlugObs.lastIsRemote);
        } else {
            TEST_CHECK(g_s10PlugObs.lastIsRemote);
        }
        LockstepNet_Close();
    }

    // 2. CoopPluginSync HOST_ONLY fix: MUST reject TSM_COOP_CMD_HOST_ONLY for ALL clients 2..10
    //    even when stateOwner == 1 and packet header maliciously spoofs senderRole == 0!
    LockstepNet_HostInitSession();
    Commands_SetSession(COMMANDS_HOST);
    g_s10PlugObs = {};

    for (int senderId = 2; senderId <= REPUBLICMP_MAX_ONE_STATE_PLAYERS; ++senderId) {
        auto sanitizePkt = BuildS10PluginOpaquePacket(plugHash, TSM_COOP_CMD_HOST_ONLY, /*spoofedSenderRole=*/0);
        TEST_CHECK(CoopPluginSync_SanitizeRemoteOpaqueCommand(
            sanitizePkt.data(), sanitizePkt.size(), senderId, /*stateOwner=*/1));
        LsPluginOpaqueHeader afterSanitize = {};
        memcpy(&afterSanitize, sanitizePkt.data(), sizeof(afterSanitize));
        TEST_CHECK(afterSanitize.senderRole == (senderId - 1) && afterSanitize.senderRole != 0);
        TEST_CHECK(afterSanitize.senderStateIdx == 0);

        // Rejected by ApplyOpaqueCommand (both sanitized and raw spoofed) and via Host Commands_SubmitRemote!
        TEST_CHECK(!CoopPluginSync_ApplyOpaqueCommand(
            sanitizePkt.data(), sanitizePkt.size(), senderId, /*stateOwner=*/1));
        const auto rawSpoofed = BuildS10PluginOpaquePacket(plugHash, TSM_COOP_CMD_HOST_ONLY, /*spoofedSenderRole=*/0);
        TEST_CHECK(!CoopPluginSync_ApplyOpaqueCommand(
            rawSpoofed.data(), rawSpoofed.size(), senderId, /*stateOwner=*/1));
        Commands_SubmitRemote(LS_CMD_PLUGIN_OPAQUE, senderId, rawSpoofed.data(), rawSpoofed.size());
        Commands_Boundary(static_cast<unsigned long long>(50 + senderId));
        TEST_CHECK(g_s10PlugObs.calls == 0);
    }

    // Positive control: actual Host (senderPlayerId == 1, effRole == 0) is accepted in stateOwner == 1!
    const auto hostPkt = BuildS10PluginOpaquePacket(plugHash, TSM_COOP_CMD_HOST_ONLY, 0);
    TEST_CHECK(CoopPluginSync_ApplyOpaqueCommand(hostPkt.data(), hostPkt.size(), /*senderPlayerId=*/1, /*stateOwner=*/1));
    TEST_CHECK(g_s10PlugObs.calls == 1 && g_s10PlugObs.lastSenderRole == 0 && g_s10PlugObs.lastSenderStateIdx == 0);
    return true;
}

// ---------------------------------------------------------------------------
// Subtest C: Decision #2 — Host-Only Pause/Speed, RemoteBoost Auto-Clear on
//            HostRemovePeer, and Explicit LS_PAUSE(wantPaused=1) Idempotency
// ---------------------------------------------------------------------------

static bool PollHostUntilAcked(uint64_t expectedTick)
{
    LockstepNet_Grant(expectedTick, 1);
    for (int i = 0; i < 40; ++i) {
        LockstepNet_Poll();
        if (LockstepNet_Flow().behind == 0ULL) return true;
        Sleep(5);
    }
    return LockstepNet_Flow().behind == 0ULL;
}

static bool VerifyAllFourSpeedControlModesOnHostPoll()
{
    LockstepNet_Close();
    LockstepNet_HostInitSession();

    ScopedWinSocket cli;
    SOCKET srv = INVALID_SOCKET;
    TEST_CHECK(OpenLoopbackTcpPair(&srv, &cli.s));
    TEST_CHECK(LockstepNet_HostAddPeer(2, static_cast<uintptr_t>(srv), 0ULL, "SpeedModePeer", 1u));

    const uint8_t pauseOn  = 1u;
    const uint8_t pauseOff = 0u;
    const int32_t speed1   = 1;
    const int32_t speed2   = 2;
    const int32_t boostOn  = 11;
    uint64_t ackTick       = 1ULL;
    bool wantPaused        = false;

    // Mode 0 (HOST_ONLY): ignores LS_PAUSE (0B & 1B), LS_SPEED(2), LS_SPEED(11)
    LockstepNet_SetSpeedControlMode(COOP_SPEED_HOST_ONLY);
    TEST_CHECK(LockstepNet_GetSpeedControlMode() == COOP_SPEED_HOST_ONLY);
    TEST_CHECK(SendS10Frame(cli.s, kS10LsPause, nullptr, 0u));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsPause, &pauseOn, sizeof(pauseOn)));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsSpeed, &speed2, sizeof(speed2)));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsSpeed, &boostOn, sizeof(boostOn)));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsAck, &ackTick, sizeof(ackTick)));
    TEST_CHECK(PollHostUntilAcked(ackTick++));
    TEST_CHECK(LockstepNet_TakePauseToggles() == 0);
    TEST_CHECK(!LockstepNet_TakePauseRequest(&wantPaused));
    TEST_CHECK(LockstepNet_TakeSpeedRequest() == 0);
    TEST_CHECK(LockstepNet_MaxRemoteBoost() == 0);

    // Mode 1 (CLIENT_PAUSE): accepts LS_PAUSE(1) & LS_PAUSE(0), ignores LS_SPEED(2) & LS_SPEED(11)
    LockstepNet_SetSpeedControlMode(COOP_SPEED_CLIENT_PAUSE);
    TEST_CHECK(LockstepNet_GetSpeedControlMode() == COOP_SPEED_CLIENT_PAUSE);
    TEST_CHECK(SendS10Frame(cli.s, kS10LsPause, &pauseOn, sizeof(pauseOn)));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsSpeed, &speed2, sizeof(speed2)));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsSpeed, &boostOn, sizeof(boostOn)));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsAck, &ackTick, sizeof(ackTick)));
    TEST_CHECK(PollHostUntilAcked(ackTick++));
    TEST_CHECK(LockstepNet_TakePauseRequest(&wantPaused) && wantPaused);
    TEST_CHECK(LockstepNet_TakeSpeedRequest() == 0);
    TEST_CHECK(LockstepNet_MaxRemoteBoost() == 0);

    TEST_CHECK(SendS10Frame(cli.s, kS10LsPause, &pauseOff, sizeof(pauseOff)));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsAck, &ackTick, sizeof(ackTick)));
    TEST_CHECK(PollHostUntilAcked(ackTick++));
    TEST_CHECK(LockstepNet_TakePauseRequest(&wantPaused) && !wantPaused);

    // Mode 2 (CLIENT_NORMAL): accepts LS_PAUSE, LS_SPEED(1), LS_SPEED(2); ignores LS_SPEED(11)
    LockstepNet_SetSpeedControlMode(COOP_SPEED_CLIENT_NORMAL);
    TEST_CHECK(LockstepNet_GetSpeedControlMode() == COOP_SPEED_CLIENT_NORMAL);
    TEST_CHECK(SendS10Frame(cli.s, kS10LsPause, &pauseOn, sizeof(pauseOn)));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsSpeed, &speed1, sizeof(speed1)));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsAck, &ackTick, sizeof(ackTick)));
    TEST_CHECK(PollHostUntilAcked(ackTick++));
    TEST_CHECK(LockstepNet_TakePauseRequest(&wantPaused) && wantPaused);
    TEST_CHECK(LockstepNet_TakeSpeedRequest() == 1);

    TEST_CHECK(SendS10Frame(cli.s, kS10LsSpeed, &speed2, sizeof(speed2)));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsSpeed, &boostOn, sizeof(boostOn)));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsAck, &ackTick, sizeof(ackTick)));
    TEST_CHECK(PollHostUntilAcked(ackTick++));
    TEST_CHECK(LockstepNet_TakeSpeedRequest() == 2);
    TEST_CHECK(LockstepNet_MaxRemoteBoost() == 0);

    // Mode 3 (FULL_EQUAL): accepts LS_PAUSE, LS_SPEED(1..2), and LS_SPEED(11); downgrade 3->2 clears boost
    LockstepNet_SetSpeedControlMode(COOP_SPEED_FULL_EQUAL);
    TEST_CHECK(LockstepNet_GetSpeedControlMode() == COOP_SPEED_FULL_EQUAL);
    TEST_CHECK(SendS10Frame(cli.s, kS10LsPause, &pauseOff, sizeof(pauseOff)));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsSpeed, &speed2, sizeof(speed2)));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsSpeed, &boostOn, sizeof(boostOn)));
    TEST_CHECK(SendS10Frame(cli.s, kS10LsAck, &ackTick, sizeof(ackTick)));
    TEST_CHECK(PollHostUntilAcked(ackTick++));
    TEST_CHECK(LockstepNet_TakePauseRequest(&wantPaused) && !wantPaused);
    TEST_CHECK(LockstepNet_TakeSpeedRequest() == 2);
    TEST_CHECK(LockstepNet_MaxRemoteBoost() == 1);

    LockstepNet_SetSpeedControlMode(COOP_SPEED_CLIENT_NORMAL);
    TEST_CHECK(LockstepNet_MaxRemoteBoost() == 0);

    LockstepNet_Close();
    return true;
}

static bool VerifyLiveLsStateSpeedModeAndNativeMenuLabels()
{
    // 1. Live LS_STATE speedControlMode propagation Host -> Client & TakeClientSpeedPolicyChanged
    LockstepNet_Close();
    ScopedWinSocket rawHostSide;
    SOCKET cliSock = INVALID_SOCKET;
    TEST_CHECK(OpenLoopbackTcpPair(&rawHostSide.s, &cliSock));
    LockstepNet_SetSpeedControlMode(COOP_SPEED_HOST_ONLY);
    TEST_CHECK(LockstepNet_ClientAdoptHost(2, static_cast<uintptr_t>(cliSock), 0ULL, nullptr));

    int changedMode = -1;
    (void)LockstepNet_TakeClientSpeedPolicyChanged(&changedMode);

    static constexpr unsigned kLsStateType = LS_STATE;
#pragma pack(push, 1)
    struct WireLsState9 {
        int32_t paused;
        int32_t speed;
        uint8_t speedControlMode;
    };
#pragma pack(pop)
    static_assert(sizeof(WireLsState9) == 9u, "WireLsState9 must be 9B");

    for (int mode = 1; mode <= 3; ++mode) {
        WireLsState9 st = { (mode == 2) ? 1 : 0, (mode == 3) ? 2 : 1, static_cast<uint8_t>(mode) };
        TEST_CHECK(SendS10Frame(rawHostSide.s, kLsStateType, &st, sizeof(st)));
        for (int w = 0; w < 40; ++w) {
            LockstepNet_Poll();
            if (LockstepNet_GetSpeedControlMode() == mode) break;
            Sleep(5);
        }
        TEST_CHECK(LockstepNet_GetSpeedControlMode() == mode);
        changedMode = -1;
        TEST_CHECK(LockstepNet_TakeClientSpeedPolicyChanged(&changedMode));
        TEST_CHECK(changedMode == mode);
        TEST_CHECK(!LockstepNet_TakeClientSpeedPolicyChanged(&changedMode));
        bool hPaused = false;
        int hSpeed = 0;
        TEST_CHECK(LockstepNet_HostState(&hPaused, &hSpeed));
        TEST_CHECK(hPaused == (st.paused != 0) && hSpeed == st.speed);
    }
    LockstepNet_Close();
    LockstepNet_SetSpeedControlMode(COOP_SPEED_HOST_ONLY);

    // 2. NativeMenu_FormatSpeedControlSettingLabel across mode 0..3 x {false, true}
    for (int langIdx = 0; langIdx < 2; ++langIdx) {
        const bool isEn = (langIdx == 1);
        wchar_t labels[4][64] = {};
        for (int mode = 0; mode < 4; ++mode) {
            NativeMenu_FormatSpeedControlSettingLabel(mode, isEn, labels[mode], 64);
            const size_t len = wcslen(labels[mode]);
            TEST_CHECK(len >= 1u && len <= 21u);
            for (int prev = 0; prev < mode; ++prev) {
                TEST_CHECK(wcscmp(labels[mode], labels[prev]) != 0);
            }
        }
    }

    // 3. M-S6: LockstepNet_GetPeerAdmissionGen() advances monotonically on each PEER_ACTIVE admission
    //    (including hot-join / reconnect re-admission) and stays unchanged while ActivePeerCount() == 0
    {
        LockstepNet_Close();
        LockstepNet_HostInitSession();
        const uint32_t gen0 = LockstepNet_GetPeerAdmissionGen();
        TEST_CHECK(LockstepNet_ActivePeerCount() == 0);
        LockstepNet_SetSpeedControlMode(COOP_SPEED_FULL_EQUAL);
        TEST_CHECK(LockstepNet_GetPeerAdmissionGen() == gen0);

        ScopedWinSocket c1, c2, c3;
        SOCKET s1 = INVALID_SOCKET, s2 = INVALID_SOCKET, s3 = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&s1, &c1.s));
        TEST_CHECK(OpenLoopbackTcpPair(&s2, &c2.s));
        TEST_CHECK(OpenLoopbackTcpPair(&s3, &c3.s));

        TEST_CHECK(LockstepNet_HostAddPeer(2, static_cast<uintptr_t>(s1), 0ULL, "Peer2", 1u));
        const uint32_t gen1 = LockstepNet_GetPeerAdmissionGen();
        TEST_CHECK(LockstepNet_ActivePeerCount() == 1 && gen1 == gen0 + 1u);

        TEST_CHECK(LockstepNet_HostAddPeer(3, static_cast<uintptr_t>(s2), 0ULL, "Peer3", 2u));
        const uint32_t gen2 = LockstepNet_GetPeerAdmissionGen();
        TEST_CHECK(LockstepNet_ActivePeerCount() == 2 && gen2 == gen1 + 1u);

        LockstepNet_HostRemovePeer(3, "drop_test", false);
        TEST_CHECK(LockstepNet_ActivePeerCount() == 1);
        TEST_CHECK(LockstepNet_HostAddPeer(3, static_cast<uintptr_t>(s3), 12ULL, "Peer3Rejoin", 2u));
        const uint32_t gen3 = LockstepNet_GetPeerAdmissionGen();
        TEST_CHECK(LockstepNet_ActivePeerCount() == 2 && gen3 == gen2 + 1u);
        LockstepNet_Close();
    }

    // 4. M-S6: Determinism_TestClientSpeedInputFrame unconditional RestoreClientSpeedTimer on ALLOWED
    //    pause/speed inputs (CLIENT_PAUSE & FULL_EQUAL), single-writer HandleClientBoostInAdmission
    //    LS_SPEED(11/10), Smoke action real-pipeline routing, and Client Esc isolation
    {
        struct ClientDetFrameCleanup {
            ~ClientDetFrameCleanup()
            {
                Determinism_EndSession();
                Determinism_SetSessionRunningForTest(false);
                Determinism_SetActiveForTest(false);
                Determinism_ResetSessionTelemetry();
                LockstepNet_Close();
                LockstepNet_SetSpeedControlMode(COOP_SPEED_HOST_ONLY);
            }
        } detClean;

        Determinism_EndSession();
        Determinism_SetSessionRunningForTest(false);
        Determinism_SetActiveForTest(false);
        Determinism_ResetSessionTelemetry();
        LockstepNet_Close();

        ScopedWinSocket hostSide;
        SOCKET cliAdopted = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&hostSide.s, &cliAdopted));
        TEST_CHECK(LockstepNet_ClientAdoptHost(2, static_cast<uintptr_t>(cliAdopted), 0ULL, nullptr));

#pragma pack(push, 1)
        struct WireGrant12 { uint64_t tick; int32_t speed; };
#pragma pack(pop)
        auto sendGrantAndPoll = [&](uint64_t tick, int32_t spd) -> bool {
            const WireGrant12 gr = { tick, spd };
            if (!SendS10Frame(hostSide.s, LS_GRANT, &gr, sizeof(gr))) return false;
            for (int w = 0; w < 40; ++w) {
                LockstepNet_Poll();
                if (LockstepNet_GrantBacklog(tick) > 0) return true;
                Sleep(5);
            }
            return LockstepNet_GrantBacklog(tick) > 0;
        };
        auto drainClientFrames = [&](bool* outSawPause, uint8_t* outPauseVal,
                                     bool* outSawSpeed2, bool* outSawBoost11, bool* outSawBoost10) {
            if (outSawPause) *outSawPause = false;
            if (outSawSpeed2) *outSawSpeed2 = false;
            if (outSawBoost11) *outSawBoost11 = false;
            if (outSawBoost10) *outSawBoost10 = false;
            const ULONGLONG deadline = GetTickCount64() + 180ULL;
            while (GetTickCount64() < deadline) {
                if (NetworkPollReadableBytes(hostSide.s, 15u, 8u) <= 0) break;
                uint32_t hdr[2] = {};
                if (!NetworkRecvExact(hostSide.s, hdr, sizeof(hdr))) break;
                std::vector<uint8_t> body(hdr[1], 0u);
                if (hdr[1] > 0u && !NetworkRecvExact(hostSide.s, body.data(), hdr[1])) break;
                if (hdr[0] == LS_PAUSE && hdr[1] == 1u) {
                    if (outSawPause) *outSawPause = true;
                    if (outPauseVal) *outPauseVal = body[0];
                } else if (hdr[0] == LS_SPEED && hdr[1] == sizeof(int32_t)) {
                    int32_t v = 0;
                    memcpy(&v, body.data(), sizeof(v));
                    if (v == 2 && outSawSpeed2) *outSawSpeed2 = true;
                    if (v == 11 && outSawBoost11) *outSawBoost11 = true;
                    if (v == 10 && outSawBoost10) *outSawBoost10 = true;
                }
            }
        };

        static constexpr uintptr_t kGameTimerRva = 0xA1EEF0u;
        BYTE* timer = g_mockExeBuffer + kGameTimerRva;
        Determinism_SetStepCountForTest(0ULL);

        // 4a. Mode 1 (CLIENT_PAUSE): pause IS ALLOWED -> LS_PAUSE sent AND GAME_TIMER_RVA[0..12] restored (30.0f, 0)!
        LockstepNet_SetSpeedControlMode(COOP_SPEED_CLIENT_PAUSE);
        TEST_CHECK(sendGrantAndPoll(1ULL, 1));
        Determinism_TestClientSpeedInputFrame(/*wantTogglePause=*/true, /*wantUiSpeed=*/-1, /*wantBoost=*/-1, /*escOpen=*/false);
        TEST_CHECK(Determinism_StepCount() == 1ULL);
        TEST_CHECK(fabsf(*reinterpret_cast<const float*>(timer) - DETERMINISM_FIXED_FPS) < 1e-4f);
        TEST_CHECK(timer[12] == 0u);
        bool sawPause = false, sawSpd2 = false, sawB11 = false, sawB10 = false;
        uint8_t pauseByte = 0xFFu;
        drainClientFrames(&sawPause, &pauseByte, &sawSpd2, &sawB11, &sawB10);
        TEST_CHECK(sawPause && !sawSpd2 && !sawB11);

        // 4b. Mode 3 (FULL_EQUAL): 2x + boost ARE ALLOWED -> LS_SPEED(11) & LS_SPEED(2) sent AND timer restored (30.0f, 0)!
        LockstepNet_SetSpeedControlMode(COOP_SPEED_FULL_EQUAL);
        TEST_CHECK(sendGrantAndPoll(2ULL, 1));
        Determinism_TestClientSpeedInputFrame(/*wantTogglePause=*/false, /*wantUiSpeed=*/2, /*wantBoost=*/1, /*escOpen=*/false);
        TEST_CHECK(Determinism_StepCount() == 2ULL);
        TEST_CHECK(fabsf(*reinterpret_cast<const float*>(timer) - DETERMINISM_FIXED_FPS) < 1e-4f);
        TEST_CHECK(timer[12] == 0u);
        drainClientFrames(&sawPause, &pauseByte, &sawSpd2, &sawB11, &sawB10);
        TEST_CHECK(sawSpd2 && sawB11 && !sawB10);

        // 4c. Client Esc open (escOpen=true) + boost release (0): step STILL admits & LS_SPEED(10) sent!
        TEST_CHECK(sendGrantAndPoll(3ULL, 1));
        Determinism_TestClientSpeedInputFrame(false, -1, /*wantBoost=*/0, /*escOpen=*/true);
        TEST_CHECK(Determinism_StepCount() == 3ULL);
        TEST_CHECK(timer[13] == 1u);
        drainClientFrames(&sawPause, &pauseByte, &sawSpd2, &sawB11, &sawB10);
        TEST_CHECK(sawB10 && !sawB11);

        // 4d. Determinism_ClientSubmitSpeedActionForSmoke routes through real TakeSpeedInput + HandleClientBoostInAdmission
        TEST_CHECK(Determinism_ClientSubmitSpeedActionForSmoke(1, 2, 1));
        TEST_CHECK(sendGrantAndPoll(4ULL, 1));
        Determinism_TestClientSpeedInputFrame(false, -1, -1, false);
        TEST_CHECK(Determinism_StepCount() == 4ULL);
        drainClientFrames(&sawPause, &pauseByte, &sawSpd2, &sawB11, &sawB10);
        TEST_CHECK(sawPause && pauseByte == 1u && sawSpd2 && sawB11);
    }
    return true;
}

bool SubTestC_HostOnlySpeedPauseAndBoostCleanup()
{
    struct ScopedLockstepClose {
        ~ScopedLockstepClose()
        {
            LockstepNet_Close();
            LockstepNet_SetHostOnlySpeedControl(false);
        }
    } guard;

    // 1. Host-only speed control active (Mode=0): LS_PAUSE, LS_SPEED, and boost 11 from Clients #3 & #7 ignored!
    LockstepNet_HostInitSession();
    LockstepNet_SetHostOnlySpeedControl(true);

    ScopedWinSocket cli3, cli7;
    SOCKET srv3 = INVALID_SOCKET, srv7 = INVALID_SOCKET;
    TEST_CHECK(OpenLoopbackTcpPair(&srv3, &cli3.s));
    TEST_CHECK(OpenLoopbackTcpPair(&srv7, &cli7.s));
    TEST_CHECK(LockstepNet_HostAddPeer(3, static_cast<uintptr_t>(srv3), 0ULL, "Peer3", 2u));
    TEST_CHECK(LockstepNet_HostAddPeer(7, static_cast<uintptr_t>(srv7), 0ULL, "Peer7", 6u));

    const uint8_t wantPausedOne = 1u;
    const int32_t speedTwo      = 2;
    const int32_t boostOn       = 11;
    const uint64_t syncAck      = 1ULL;
    TEST_CHECK(SendS10Frame(cli3.s, kS10LsPause, nullptr, 0u));
    TEST_CHECK(SendS10Frame(cli3.s, kS10LsPause, &wantPausedOne, sizeof(wantPausedOne)));
    TEST_CHECK(SendS10Frame(cli3.s, kS10LsSpeed, &speedTwo, sizeof(speedTwo)));
    TEST_CHECK(SendS10Frame(cli3.s, kS10LsSpeed, &boostOn, sizeof(boostOn)));
    TEST_CHECK(SendS10Frame(cli7.s, kS10LsPause, &wantPausedOne, sizeof(wantPausedOne)));
    TEST_CHECK(SendS10Frame(cli7.s, kS10LsSpeed, &boostOn, sizeof(boostOn)));
    TEST_CHECK(SendS10Frame(cli3.s, kS10LsAck, &syncAck, sizeof(syncAck)));
    TEST_CHECK(SendS10Frame(cli7.s, kS10LsAck, &syncAck, sizeof(syncAck)));

    LockstepNet_Grant(1ULL, 1);
    for (int i = 0; i < 40; ++i) {
        LockstepNet_Poll();
        if (LockstepNet_Flow().behind == 0ULL) break;
        Sleep(5);
    }
    bool wantPausedOut = false;
    TEST_CHECK(LockstepNet_Flow().behind == 0ULL);
    TEST_CHECK(LockstepNet_TakePauseToggles() == 0);
    TEST_CHECK(!LockstepNet_TakePauseRequest(&wantPausedOut));
    TEST_CHECK(LockstepNet_TakeSpeedRequest() == 0);
    TEST_CHECK(LockstepNet_MaxRemoteBoost() == 0);

    // 2. Shared speed control (Mode=1): per-slot remoteBoost auto-cleared on HostRemovePeer +
    //    explicit LS_PAUSE(wantPaused=1) from two peers stays paused (no double toggle!)
    LockstepNet_SetHostOnlySpeedControl(false);
    const uint64_t syncAck2 = 2ULL;
    LockstepNet_Grant(2ULL, 1);
    TEST_CHECK(SendS10Frame(cli3.s, kS10LsSpeed, &boostOn, sizeof(boostOn)));
    TEST_CHECK(SendS10Frame(cli3.s, kS10LsPause, &wantPausedOne, sizeof(wantPausedOne)));
    TEST_CHECK(SendS10Frame(cli7.s, kS10LsPause, &wantPausedOne, sizeof(wantPausedOne)));
    TEST_CHECK(SendS10Frame(cli3.s, kS10LsAck, &syncAck2, sizeof(syncAck2)));
    TEST_CHECK(SendS10Frame(cli7.s, kS10LsAck, &syncAck2, sizeof(syncAck2)));

    for (int i = 0; i < 40; ++i) {
        LockstepNet_Poll();
        if (LockstepNet_Flow().behind == 0ULL && LockstepNet_MaxRemoteBoost() == 1) break;
        Sleep(5);
    }
    TEST_CHECK(LockstepNet_MaxRemoteBoost() == 1);
    TEST_CHECK(LockstepNet_TakePauseToggles() == 0);
    wantPausedOut = false;
    TEST_CHECK(LockstepNet_TakePauseRequest(&wantPausedOut) && wantPausedOut);

    // Evicting Peer #3 must immediately clear its remoteBoost (no permanent 3x boost leak!)
    LockstepNet_HostRemovePeer(3, "disconnect", false);
    TEST_CHECK(LockstepNet_MaxRemoteBoost() == 0);
    TEST_CHECK(LockstepNet_ActivePeerCount() == 1);

    if (!VerifyAllFourSpeedControlModesOnHostPoll()) return false;
    if (!VerifyLiveLsStateSpeedModeAndNativeMenuLabels()) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Subtest D: Decision #3 — Single-Peer Desync Eviction ("только одного дебила")
//            & Peer #5 Silence Timeout Un-Stall
// ---------------------------------------------------------------------------

bool SubTestD_SinglePeerDesyncAndSilenceTimeoutIsolation()
{
    TwoStates_OnSessionEnded();
    TwoStates_SetMode(COOP_MODE_ONE_STATE);

    ScopedS10StarCluster star;
    LockstepNet_HostInitSession();
    LockstepNet_SetHostOnlySpeedControl(true);
    Commands_SetSession(COMMANDS_HOST);

    TEST_CHECK(star.ConnectNinePeersToHost(false));
    TEST_CHECK(LockstepNet_ActivePeerCount() == 9);

    // Peer #7 (index 5) sends 3 consecutive mismatched LS_HASH at ticks 60, 120, 180
    star.peers[7 - 2].divergeHashes.store(true, std::memory_order_release);

    TEST_CHECK(AdvanceHostTicksBounded(1ULL, 182ULL, 4000u));
    TEST_CHECK(WaitUntilHostMatchedTick(180ULL, 4000u));

    for (int wait = 0; wait < 60 && !star.peers[7 - 2].gotDesyncFrame.load(); ++wait) {
        LockstepNet_Poll();
        Sleep(10);
    }

    // ONLY Peer #7 received LS_DESYNC and was evicted; global Desync() stays empty!
    TEST_CHECK(star.peers[7 - 2].gotDesyncFrame.load());
    for (int i = 0; i < REPUBLICMP_MAX_ONE_STATE_PEERS; ++i) {
        if ((i + 2) != 7) {
            TEST_CHECK(!star.peers[i].gotDesyncFrame.load());
        }
    }
    TEST_CHECK(LockstepNet_ActivePeerCount() == 8);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');

    LockstepPeerHealthEvent events[16] = {};
    const int nDesyncEv = LockstepNet_CheckPeerHealthAndDrainEvents(20000ULL, 20000ULL, events, 16);
    bool sawPeer7DesyncEvent = false;
    for (int i = 0; i < nDesyncEv; ++i) {
        if (events[i].playerSlot == 7 && strcmp(events[i].reason, "desync") == 0) {
            sawPeer7DesyncEvent = true;
        }
    }
    TEST_CHECK(sawPeer7DesyncEvent);

    // Host + remaining 8 healthy peers (#2..#6, #8..#10) continue uninterrupted to tick 240!
    TEST_CHECK(AdvanceHostTicksBounded(183ULL, 240ULL, 4000u));
    TEST_CHECK(WaitUntilHostMatchedTick(240ULL, 4000u));
    TEST_CHECK(LockstepNet_ActivePeerCount() == 8);
    TEST_CHECK(LockstepNet_LastMatchedTick() == 240ULL);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');

    // Freeze Peer #5 at completedTick == 240 while the other 7 healthy peers keep sending pings & ACKs
    star.peers[5 - 2].freezeAfterTick.store(240ULL, std::memory_order_release);
    for (int i = 0; i < REPUBLICMP_MAX_ONE_STATE_PEERS; ++i) {
        const int s = i + 2;
        if (s != 7 && s != 5) {
            star.peers[i].sendIdlePings.store(true, std::memory_order_release);
        }
    }

    uint64_t stallTick = 241ULL;
    for (uint64_t t = 241ULL; t <= 265ULL; ++t) {
        LockstepNet_Poll();
        if (!LockstepNet_MayRun(t)) {
            stallTick = t;
            break;
        }
        LockstepNet_Grant(t, 2);
        stallTick = t + 1ULL;
        Sleep(2);
    }
    TEST_CHECK(!LockstepNet_MayRun(stallTick));
    TEST_CHECK(LockstepNet_SlowestPeerSlot() == 5);

    // Wait past short silence budget (70ms > 45ms) while healthy peers keep pinging every ~15ms
    Sleep(75);
    LockstepNet_Poll();
    memset(events, 0, sizeof(events));
    const int nTimeoutEv = LockstepNet_CheckPeerHealthAndDrainEvents(45ULL, 45ULL, events, 16);
    bool sawPeer5Timeout = false;
    for (int i = 0; i < nTimeoutEv; ++i) {
        if (events[i].playerSlot == 5 && strcmp(events[i].reason, "silence_timeout") == 0) {
            sawPeer5Timeout = true;
        } else {
            // No healthy peer may be evicted!
            TEST_CHECK(false);
        }
    }
    TEST_CHECK(sawPeer5Timeout);
    TEST_CHECK(LockstepNet_ActivePeerCount() == 7);
    TEST_CHECK(LockstepNet_MayRun(stallTick));

    star.ShutdownAll();
    return true;
}

// ---------------------------------------------------------------------------
// Subtest E: Decision #1 — MaxPlayers vs Mode=1 Lock, SessionHello/WelcomeV74,
//            Locked DLC Mask, LS_HOTJOIN_BARRIER + PendingHotJoinTick(T_join),
//            10-Slot Cameras in republicmp_coop.ini & Concurrent _P<slot>_ Logs
// ---------------------------------------------------------------------------

void NoopS10MockLoadWorld() {}

bool SeedMockSimPatchesForSessionLoadTest()
{
    static const unsigned kSimPatchRvas[] = {
        0x6D8F25u, 0x6DF912u, 0x6E3131u, 0x6E19A0u, 0x69F1DCu, 0x69FA21u, 0x56F016u,
        0x1557E7u, 0x1741E6u, 0x0138C2u, 0x0138F7u, 0x01392Du, 0x0139A2u, 0x41E0EFu,
        0x15615Eu, 0x1561DEu, 0x6D1BDCu, 0x334A7Au, 0x334C03u, 0x76F383u, 0x165195u,
        0x1D63FBu, 0x32B3BBu, 0x8742F3u, 0x012411u, 0x1B1E03u, 0x155559u, 0x69BF35u,
        0x1EC822u, BLD_INIT_VIS_PATCH_RVA, SEG_SITE_VIS_PATCH_RVA,
    };
    for (unsigned rva : kSimPatchRvas) {
        unsigned char orig[32] = {};
        unsigned char sz = 0u;
        if (!SimPatches_GetBytePatchBytesForTest(rva, orig, nullptr, &sz) || sz == 0u) {
            return false;
        }
        memcpy(g_mockExeBuffer + rva, orig, sz);
    }
    return true;
}

bool VerifySubTestE_MaxPlayersHandshakeAndLockedDlc()
{
    struct ScopedSubERestore {
        BYTE savedDlcBytes[5] = {};
        ScopedSubERestore()
        {
            memcpy(savedDlcBytes, g_mockExeBuffer + 0x9E0838u, sizeof(savedDlcBytes));
        }
        ~ScopedSubERestore()
        {
            ModSync_RestoreSessionDlcMask(g_mockExeBuffer);
            memcpy(g_mockExeBuffer + 0x9E0838u, savedDlcBytes, sizeof(savedDlcBytes));
            ModSync_ResetDlcMaskCacheForTest();
            ModSync_EndSession();
            SaveSync_SetTestSessionState(SESSION_IDLE);
            TwoStates_SetMode(COOP_MODE_ONE_STATE);
            TwoStates_SetMaxPlayers(REPUBLICMP_MAX_ONE_STATE_PLAYERS);
            TwoStates_OnSessionEnded();
        }
    } restore;

    // 1. TwoStates_SetMaxPlayers(10) in Mode=0 vs strict EffectiveMaxPlayers() == 2 in Mode=1
    TwoStates_SetMode(COOP_MODE_ONE_STATE);
    TwoStates_SetMaxPlayers(10);
    TEST_CHECK(TwoStates_GetMaxPlayers() == 10 && TwoStates_GetEffectiveMaxPlayers() == 10);
    TwoStates_SetMaxPlayers(1);
    TEST_CHECK(TwoStates_GetMaxPlayers() == 2);
    TwoStates_SetMaxPlayers(99);
    TEST_CHECK(TwoStates_GetMaxPlayers() == 10);

    TwoStates_SetMode(COOP_MODE_TWO_STATES);
    TEST_CHECK(TwoStates_GetEffectiveMaxPlayers() == 2);
    TEST_CHECK(TwoStates_GetMaxPlayers() == 10);
    TwoStates_SetMode(COOP_MODE_ONE_STATE);
    TEST_CHECK(TwoStates_GetEffectiveMaxPlayers() == 10);

    // 2. SessionHelloV74 (128B) / SessionWelcomeV74 (256B) wire layout & loopback v74 exchange
    static_assert(sizeof(SessionHelloV74) == 128u, "SessionHelloV74 must be 128B");
    static_assert(sizeof(SessionWelcomeV74) == 256u, "SessionWelcomeV74 must be 256B");
    ScopedWinSocket hsSrv, hsCli;
    TEST_CHECK(OpenLoopbackTcpPair(&hsSrv.s, &hsCli.s));
    bool hostHsOk = false;
    char hostWhy[128] = {}, cliWhy[128] = {};
    std::thread hsTh([&]() {
        hostHsOk = SaveSync_ExchangeHelloOverSocketForTest(
            static_cast<uintptr_t>(hsSrv.s), true, hostWhy, sizeof(hostWhy));
    });
    const bool cliHsOk = SaveSync_ExchangeHelloOverSocketForTest(
        static_cast<uintptr_t>(hsCli.s), false, cliWhy, sizeof(cliWhy));
    hsTh.join();
    TEST_CHECK(hostHsOk && cliHsOk);

    // 3. ModSync lobby DLC intersection + post-load locked common DLC mask (reject missing, mask extra)
    ModSync_EndSession();
    ModSync_ResetDlcMaskCacheForTest();
    const uint32_t peerMasks[2] = { 0x07u, 0x0Du }; // {dlc1,2,3} & {dlc1,3,4} -> 0x05u (dlc1, dlc3)
    TEST_CHECK(ModSync_ComputeLobbyCommonDlcMask(0x1Fu, peerMasks, 2, 0x01u) == 0x05u);

    ModSync_SetHostDlcMask(0x1Fu);
    ModSync_SetPeerDlcMask(2, 0x07u, true);
    ModSync_SetPeerDlcMask(3, 0x0Du, true);
    TEST_CHECK(ModSync_GetActiveCommonDlcMask() == 0x05u);

    ModSync_LockSessionDlcMask(0x05u);
    TEST_CHECK(ModSync_IsSessionDlcMaskLocked() && ModSync_GetLockedCommonDlcMask() == 0x05u);
    // Post-load peer mutation cannot alter locked session mask!
    ModSync_SetPeerDlcMask(4, 0x01u, true);
    TEST_CHECK(ModSync_GetActiveCommonDlcMask() == 0x05u);

    // Hot-join client missing required DLC3 (owns only 0x01u) fails locked mask check;
    // client owning extra DLCs (0x1Fu) has extra DLC bytes [dlc2, dlc4, dlc5] masked off!
    const uint32_t locked = ModSync_GetLockedCommonDlcMask();
    const uint32_t missingDlcClientMask = 0x01u; // missing dlc3 (0x04)
    TEST_CHECK((locked & ~missingDlcClientMask) == 0x04u);

    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME);
    TEST_CHECK(SaveSync_CheckBuildingDlcAllowed("dlc1_monument"));
    TEST_CHECK(SaveSync_CheckBuildingDlcAllowed("dlc3_early_depot"));
    TEST_CHECK(!SaveSync_CheckBuildingDlcAllowed("dlc2_biomes_hq"));
    TEST_CHECK(!SaveSync_CheckBuildingDlcAllowed("dlc5_space_pad"));

    const BYTE allFiveOwned[5] = { 1u, 1u, 1u, 1u, 1u };
    memcpy(g_mockExeBuffer + 0x9E0838u, allFiveOwned, sizeof(allFiveOwned));
    TEST_CHECK(ModSync_ApplyLockedCommonDlcMask(g_mockExeBuffer, 0x1Fu, locked, true));
    const BYTE expectedMasked[5] = { 1u, 0u, 1u, 0u, 0u };
    TEST_CHECK(memcmp(g_mockExeBuffer + 0x9E0838u, expectedMasked, sizeof(expectedMasked)) == 0);
    ModSync_RestoreSessionDlcMask(g_mockExeBuffer);
    TEST_CHECK(memcmp(g_mockExeBuffer + 0x9E0838u, allFiveOwned, sizeof(allFiveOwned)) == 0);

    // Locked DLC log labels must say (local=0x0002 locked=0x0000 common=0x0000, never swapped host=/client=
    {
        ModSync_ResetDlcMaskCacheForTest();
        const BYTE onlyDlc2Owned[5] = { 0u, 1u, 0u, 0u, 0u };
        memcpy(g_mockExeBuffer + 0x9E0838u, onlyDlc2Owned, sizeof(onlyDlc2Owned));

        static std::string s_dlcLogBuf;
        s_dlcLogBuf.clear();
        struct DlcHostLogGuard {
            void (*orig)(const char*, ...);
            explicit DlcHostLogGuard(void (*fn)(const char*, ...)) : orig(g_mockHost.log) { g_mockHost.log = fn; }
            ~DlcHostLogGuard() { g_mockHost.log = orig; }
        } hostLogGuard([](const char* fmt, ...) {
            if (!fmt) return;
            char line[512] = {};
            va_list ap;
            va_start(ap, fmt);
            vsnprintf_s(line, sizeof(line), _TRUNCATE, fmt, ap);
            va_end(ap);
            s_dlcLogBuf.append(line);
            s_dlcLogBuf.push_back('\n');
        });
        LogCaptureGuard diagCap;

        TEST_CHECK(ModSync_ApplyLockedCommonDlcMask(g_mockExeBuffer, 0x0002u, 0x0000u, true));
        TEST_CHECK(s_dlcLogBuf.find("(local=0x0002 locked=0x0000 common=0x0000") != std::string::npos);
        TEST_CHECK(s_dlcLogBuf.find("host=0x0000 client=0x0002") == std::string::npos);
        TEST_CHECK(diagCap.HasRegex("local=0x0002 locked=0x0000"));
        TEST_CHECK(!diagCap.HasRegex("host=0x0000 client=0x0002"));

        ModSync_RestoreSessionDlcMask(g_mockExeBuffer);
        TEST_CHECK(memcmp(g_mockExeBuffer + 0x9E0838u, onlyDlc2Owned, sizeof(onlyDlc2Owned)) == 0);
        ModSync_ResetDlcMaskCacheForTest();
    }
    return true;
}

bool VerifySubTestE_HotJoinBarrierCamerasAndConcurrentLogs()
{
    // 1. LS_HOTJOIN_BARRIER(T_join) wire delivery + TakeHotJoinBarrier + Determinism_SetPendingHotJoinTick(T_join)
    {
        struct ScopedDetCleanup {
            ~ScopedDetCleanup()
            {
                LockstepNet_Close();
                Determinism_EndSession();
                Determinism_SetSessionRunningForTest(false);
                Determinism_SetSessionLoadPendingForTest(false);
                Determinism_SetActiveForTest(false);
                SimPatches_Tick();
                Determinism_ResetSessionTelemetry();
                Determinism_ResetLoadingScreenEventsForTest();
                Commands_SetSession(COMMANDS_OFF);
            }
        } detGuard;

        // First verify Host broadcasts LS_HOTJOIN_BARRIER(T_join) on wire to connected peers
        constexpr uint64_t kJoinTick = 14880ULL;
        LockstepNet_HostInitSession();
        ScopedWinSocket rawCli;
        SOCKET hostPeerSock = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&hostPeerSock, &rawCli.s));
        TEST_CHECK(LockstepNet_HostAddPeer(2, static_cast<uintptr_t>(hostPeerSock), 0ULL, "Peer2", 1u));
        LockstepNet_SendHotJoinBarrier(kJoinTick);

        S10WireHdr rxHdr = {};
        uint64_t rxTick  = 0ULL;
        TEST_CHECK(NetworkRecvExact(rawCli.s, &rxHdr, sizeof(rxHdr)));
        TEST_CHECK(rxHdr.type == kS10LsHotJoinBarrier && rxHdr.size == sizeof(uint64_t));
        TEST_CHECK(NetworkRecvExact(rawCli.s, &rxTick, sizeof(rxTick)) && rxTick == kJoinTick);
        NetworkCloseSocket(rawCli.s);
        rawCli.s = INVALID_SOCKET;
        LockstepNet_Close();

        // Next verify Client endpoint receives LS_HOTJOIN_BARRIER and surfaces it via TakeHotJoinBarrier
        ScopedWinSocket fakeHost;
        SOCKET adoptedCli = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&fakeHost.s, &adoptedCli));
        TEST_CHECK(LockstepNet_ClientAdoptHost(4, static_cast<uintptr_t>(adoptedCli), 0ULL, nullptr));
        TEST_CHECK(SendS10Frame(fakeHost.s, kS10LsHotJoinBarrier, &kJoinTick, sizeof(kJoinTick)));

        uint64_t takenTick = 0ULL;
        for (int i = 0; i < 60 && takenTick == 0ULL; ++i) {
            LockstepNet_Poll();
            if (LockstepNet_TakeHotJoinBarrier(&takenTick)) break;
            Sleep(5);
        }
        TEST_CHECK(takenTick == kJoinTick);
        uint64_t secondTake = 0ULL;
        TEST_CHECK(!LockstepNet_TakeHotJoinBarrier(&secondTake));
        LockstepNet_Close();

        // Verify Determinism_SetPendingHotJoinTick(T_join) sets StepCount() == T_join on next session load (one-shot!)
        TEST_CHECK(SeedMockSimPatchesForSessionLoadTest());
        Determinism_ResetSessionTelemetry();
        Determinism_SetPendingHotJoinTick(kJoinTick);
        Determinism_SetActiveForTest(true);
        Determinism_SetSessionLoadPendingForTest(true);
        Determinism_RunHookedLoadWorldForTest(&NoopS10MockLoadWorld);
        TEST_CHECK(Determinism_StepCount() == kJoinTick);

        Determinism_SetSessionLoadPendingForTest(true);
        Determinism_RunHookedLoadWorldForTest(&NoopS10MockLoadWorld);
        TEST_CHECK(Determinism_StepCount() == 0ULL);
    }

    // 2. cam1..cam10 + reconnect playerId ("steam:..." / "tok:...") round-trip in republicmp_coop.ini
    {
        ScopedTempDirGuard camDir(std::filesystem::path(g_mockBaseDir) / "s10_cam10_meta");
        std::filesystem::create_directories(camDir.dir);
        TwoStates_OnSessionEnded();
        TwoStates_SetMode(COOP_MODE_ONE_STATE);
        TwoStates_SetMaxPlayers(10);

        for (int slot = 1; slot <= REPUBLICMP_MAX_ONE_STATE_PLAYERS; ++slot) {
            const float pos[3]  = { 100.0f * slot, 50.0f + slot, -200.0f * slot };
            const float look[3] = { 100.0f * slot + 5.0f, 10.0f, -200.0f * slot + 5.0f };
            char pid[64] = {};
            if ((slot % 2) == 0) {
                _snprintf_s(pid, sizeof(pid), _TRUNCATE, "steam:76561198000000%02d", slot);
            } else {
                _snprintf_s(pid, sizeof(pid), _TRUNCATE, "tok:00112233445566%02X", static_cast<unsigned>(slot));
            }
            TwoStates_SetSavedSlotCamera(slot, pos, look, pid);
        }
        const std::string dirStr = camDir.dir.string();
        TEST_CHECK(TwoStates_WriteSaveMetaToDir(dirStr.c_str()));

        // Wipe in-memory cameras before reading back from republicmp_coop.ini
        for (int slot = 1; slot <= REPUBLICMP_MAX_ONE_STATE_PLAYERS; ++slot) {
            const float zero3[3] = { 0.0f, 0.0f, 0.0f };
            TwoStates_SetSavedSlotCamera(slot, zero3, zero3, "cleared");
        }
        TEST_CHECK(TwoStates_ReadSaveMetaFromDir(dirStr.c_str(), false));
        TEST_CHECK(TwoStates_GetMaxPlayers() == 10);

        for (int slot = 1; slot <= REPUBLICMP_MAX_ONE_STATE_PLAYERS; ++slot) {
            float gotPos[3] = {}, gotLook[3] = {};
            char gotId[64] = {};
            TEST_CHECK(TwoStates_GetSavedSlotCamera(slot, gotPos, gotLook, gotId, sizeof(gotId)));
            TEST_CHECK(fabsf(gotPos[0] - 100.0f * slot) < 0.05f);
            TEST_CHECK(fabsf(gotPos[2] - (-200.0f * slot)) < 0.05f);
            TEST_CHECK(fabsf(gotLook[0] - (100.0f * slot + 5.0f)) < 0.05f);
            if ((slot % 2) == 0) {
                TEST_CHECK(strncmp(gotId, "steam:76561198000000", 20) == 0);
            } else {
                TEST_CHECK(strncmp(gotId, "tok:00112233445566", 18) == 0);
            }
        }
    }

    // 3. DiagLog_SaveRemoteClientLogBundleEx concurrent unique _P<slot>_ directories
    {
        const bool prevSendLogs = TwoStates_GetSendClientLogs();
        struct ScopedSendLogsRestore {
            bool prev;
            ~ScopedSendLogsRestore() { TwoStates_SetSendClientLogs(prev); }
        } restoreSendLogs{ prevSendLogs };

        (void)DiagLog_InitAndWrapHost(&g_mockHost);
        TwoStates_SetSendClientLogs(true);
        const char* gameDirStr = DiagLog_GetGameDir();
        TEST_CHECK(gameDirStr != nullptr && gameDirStr[0] != '\0');
        const std::filesystem::path gameDirPath(gameDirStr);
        std::error_code ec;
        std::filesystem::create_directories(gameDirPath, ec);
        const std::string sampleLog = "[INFO] s10 concurrent remote log bundle test\n";
        const std::vector<uint8_t> sampleBytes(sampleLog.begin(), sampleLog.end());
        TEST_CHECK(WriteBytesFile(gameDirPath / "tesmioloader.log", sampleBytes));

        std::vector<uint8_t> bundle;
        TEST_CHECK(DiagLog_BuildClientLogBundle(bundle, "S10CONCTEST") && !bundle.empty());

        const std::filesystem::path remoteRoot = gameDirPath / "RemoteLogs";
        std::filesystem::create_directories(remoteRoot, ec);

        std::atomic<int> savedOkCount{ 0 };
        std::thread workers[6];
        for (int i = 0; i < 6; ++i) {
            const int slot = i + 2; // slots 2..7 concurrently
            workers[i] = std::thread([&bundle, &savedOkCount, slot]() {
                if (DiagLog_SaveRemoteClientLogBundleEx(bundle.data(), bundle.size(), slot)) {
                    savedOkCount.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (int i = 0; i < 6; ++i) {
            workers[i].join();
        }
        TEST_CHECK(savedOkCount.load() == 6);

        uint32_t slotDirMask = 0u;
        int createdCount = 0;
        for (const auto& entry : std::filesystem::directory_iterator(remoteRoot, ec)) {
            if (!entry.is_directory(ec)) continue;
            const std::string name = entry.path().filename().string();
            if (name.rfind("S10CONCTEST_P", 0) == 0) {
                ++createdCount;
                for (int slot = 2; slot <= 7; ++slot) {
                    const std::string tag = "S10CONCTEST_P" + std::to_string(slot) + "_";
                    if (name.rfind(tag, 0) == 0 &&
                        std::filesystem::is_regular_file(entry.path() / "info.txt", ec)) {
                        slotDirMask |= (1u << slot);
                    }
                }
                std::filesystem::remove_all(entry.path(), ec);
            }
        }
        TEST_CHECK(createdCount == 6 && slotDirMask == 0xFCu); // bits 2..7
    }
    return true;
}

static int RenderS10HeadlessImGuiAndCountVerts(bool drawSyncBlock, bool drawOverlay, float w, float h)
{
    ImGuiContext* prevCtx = ImGui::GetCurrentContext();
    ImGuiContext* ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(w, h);
    io.DeltaTime = 1.0f / 60.0f;
    unsigned char* texPixels = nullptr;
    int texW = 0, texH = 0;
    io.Fonts->GetTexDataAsRGBA32(&texPixels, &texW, &texH);

    for (int frame = 0; frame < 2; ++frame) {
        ImGui::NewFrame();
        if (drawSyncBlock) SyncBlock_Draw();
        if (drawOverlay) TwoStates_DrawOverlay();
        ImGui::Render();
    }

    int totalVtx = 0;
    ImDrawData* dd = ImGui::GetDrawData();
    if (dd) totalVtx = dd->TotalVtxCount;
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(prevCtx);
    return totalVtx;
}

bool VerifySubTestF_TenPlayerHeadlessUiAndF6Cycle()
{
    struct ScopedSubFRestore {
        int prevLang;
        int prevMode;
        int prevMaxPlayers;
        std::filesystem::path settingsPath;
        bool hadSettings = false;
        std::string prevSettingsBytes;
        int64_t prevWorldPtr = 0;
        char prevLoadTrig = 0;
        int32_t prevOrbitView = 0;
        BYTE prevCamBlock[0x200] = {};

        ScopedSubFRestore()
            : prevLang(Lang_Get()),
              prevMode(TwoStates_GetMode()),
              prevMaxPlayers(TwoStates_GetMaxPlayers())
        {
            settingsPath = std::filesystem::path(Lang_GetConfigPath());
            std::error_code ec;
            if (std::filesystem::exists(settingsPath, ec)) {
                hadSettings = true;
                FILE* f = nullptr;
                if (fopen_s(&f, settingsPath.string().c_str(), "rb") == 0 && f) {
                    fseek(f, 0, SEEK_END);
                    const long sz = ftell(f);
                    fseek(f, 0, SEEK_SET);
                    if (sz > 0) {
                        prevSettingsBytes.resize(static_cast<size_t>(sz));
                        fread(prevSettingsBytes.data(), 1, static_cast<size_t>(sz), f);
                    }
                    fclose(f);
                }
            }
            if (g_mockExeBuffer) {
                memcpy(&prevWorldPtr, g_mockExeBuffer + 0xA2E760, sizeof(prevWorldPtr));
                prevLoadTrig = *(volatile char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA);
                memcpy(&prevOrbitView, g_mockExeBuffer + WORLD_RVA + WORLD_ACTIVE_ORBIT_VIEW_OFFSET, sizeof(prevOrbitView));
                memcpy(prevCamBlock, g_mockExeBuffer + CAMERA_RVA, sizeof(prevCamBlock));
            }
        }

        ~ScopedSubFRestore()
        {
            LockstepNet_Close();
            SaveSync_ClearLobbyPeersForTest();
            SaveSync_SetHotJoinBarrierForTest(false, 0ULL);
            SaveSync_SetHostRoleForTest(false);
            SaveSync_SetTestSessionState(SESSION_IDLE);
            SyncBlock_SetActive(false, nullptr);
            SyncBlock_SetMapInspectMode(false);
            TwoStates_ClearToastsForTest();
            TwoStates_SetMode(prevMode);
            TwoStates_SetMaxPlayers(prevMaxPlayers);
            Lang_Set(prevLang);
            if (g_mockExeBuffer) {
                memcpy(g_mockExeBuffer + 0xA2E760, &prevWorldPtr, sizeof(prevWorldPtr));
                *(volatile char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = prevLoadTrig;
                memcpy(g_mockExeBuffer + WORLD_RVA + WORLD_ACTIVE_ORBIT_VIEW_OFFSET, &prevOrbitView, sizeof(prevOrbitView));
                memcpy(g_mockExeBuffer + CAMERA_RVA, prevCamBlock, sizeof(prevCamBlock));
            }
            std::error_code ec;
            if (hadSettings) {
                FILE* f = nullptr;
                if (fopen_s(&f, settingsPath.string().c_str(), "wb") == 0 && f) {
                    if (!prevSettingsBytes.empty()) {
                        fwrite(prevSettingsBytes.data(), 1, prevSettingsBytes.size(), f);
                    }
                    fclose(f);
                }
            } else {
                std::filesystem::remove(settingsPath, ec);
            }
        }
    } restore;

    // 1. [X/N] <= 21-char Join Menu labels & [Full] badge across LAN hosts and Steam friends
    {
        LanHostEntry lan9 = {};
        lan9.serverGuid = 910ULL;
        lan9.protocolMatch = true;
        lan9.tcpPort = SAVE_SYNC_PORT;
        lan9.curPlayers = 9u;
        lan9.maxPlayers = 10u;
        lan9.pathKind = LanAdapterKind::VirtualVpn;
        strncpy_s(lan9.connectIp, "26.10.20.30", _TRUNCATE);
        strncpy_s(lan9.hostName, "ОченьДлинноеИмяХоста", _TRUNCATE);
        const std::wstring lbl9 = NativeMenu_FormatLanHostLabel(lan9);
        TEST_CHECK(lbl9.size() == NATIVE_JOIN_MAX_LABEL_CHARS);
        TEST_CHECK(lbl9.rfind(L"[VPN] ", 0) == 0);
        TEST_CHECK(lbl9.size() >= 9u && lbl9.substr(lbl9.size() - 9u) == L".. [9/10]");
        TEST_CHECK(HasNoUnpairedUtf16Surrogates(lbl9));

        LanHostEntry lanFull = lan9;
        lanFull.serverGuid = 911ULL;
        lanFull.curPlayers = 10u;
        lanFull.maxPlayers = 10u;
        strncpy_s(lanFull.hostName, "MoscowHubServer", _TRUNCATE);
        const std::wstring lblFull = NativeMenu_FormatLanHostLabel(lanFull);
        TEST_CHECK(lblFull.size() == NATIVE_JOIN_MAX_LABEL_CHARS);
        TEST_CHECK(lblFull.rfind(L"[Full] ", 0) == 0);
        TEST_CHECK(lblFull.size() >= 10u && lblFull.substr(lblFull.size() - 10u) == L".. [10/10]");

        NativeMenuFriendInfo frOpen = {};
        frOpen.steamId = 76561198000000912ULL;
        frOpen.inThisGame = true;
        frOpen.isHosting = true;
        frOpen.curPlayers = 7u;
        frOpen.maxPlayers = 10u;
        strncpy_s(frOpen.name, "ComradeVeryLongFriendName", _TRUNCATE);
        const std::wstring frOpenLbl = NativeMenu_FormatSteamFriendLabel(frOpen);
        TEST_CHECK(frOpenLbl.size() <= NATIVE_JOIN_MAX_LABEL_CHARS);
        TEST_CHECK(frOpenLbl.rfind(L"[Steam] ", 0) == 0);
        TEST_CHECK(frOpenLbl.size() >= 7u && frOpenLbl.substr(frOpenLbl.size() - 7u) == L" [7/10]");

        NativeMenuFriendInfo frFull = frOpen;
        frFull.steamId = 76561198000000913ULL;
        frFull.curPlayers = 10u;
        const std::wstring frFullLbl = NativeMenu_FormatSteamFriendLabel(frFull);
        TEST_CHECK(frFullLbl.size() <= NATIVE_JOIN_MAX_LABEL_CHARS);
        TEST_CHECK(frFullLbl.rfind(L"[Full] ", 0) == 0);
        TEST_CHECK(frFullLbl.size() >= 8u && frFullLbl.substr(frFullLbl.size() - 8u) == L" [10/10]");

        const auto plan = NativeMenu_PlanJoinEntries(
            false, { lan9, lanFull }, true, { frOpen, frFull }, "127.0.0.1", true);
        for (const auto& entry : plan) {
            TEST_CHECK(entry.label.size() <= NATIVE_JOIN_MAX_LABEL_CHARS);
            TEST_CHECK(HasNoUnpairedUtf16Surrogates(entry.label));
        }
    }

    // 2. SACT_MAX_PLAYERS (2..10 cycle in Mode=0 vs locked 2 in Mode=1, <= 21 chars in RU & EN)
    {
        TwoStates_SetMode(COOP_MODE_ONE_STATE);
        TwoStates_SetMaxPlayers(2);
        const int expectedSeq[9] = { 3, 4, 5, 6, 7, 8, 9, 10, 2 };
        for (int i = 0; i < 9; ++i) {
            wchar_t enLbl[64] = {}, ruLbl[64] = {};
            TEST_CHECK(NativeMenu_ClickMaxPlayersSettingForTest(true, enLbl, _countof(enLbl)));
            TEST_CHECK(TwoStates_GetMaxPlayers() == expectedSeq[i]);
            NativeMenu_FormatMaxPlayersSettingLabel(false, TwoStates_GetMaxPlayers(), false, ruLbl, _countof(ruLbl));
            TEST_CHECK(wcslen(enLbl) <= NATIVE_JOIN_MAX_LABEL_CHARS);
            TEST_CHECK(wcslen(ruLbl) <= NATIVE_JOIN_MAX_LABEL_CHARS);
        }

        TwoStates_SetMaxPlayers(8);
        TwoStates_SetMode(COOP_MODE_TWO_STATES);
        TwoStates_ClearToastsForTest();
        wchar_t lockedEn[64] = {}, lockedRu[64] = {};
        TEST_CHECK(NativeMenu_ClickMaxPlayersSettingForTest(true, lockedEn, _countof(lockedEn)));
        TEST_CHECK(TwoStates_GetMaxPlayers() == 8);
        TEST_CHECK(TwoStates_GetEffectiveMaxPlayers() == 2);
        TEST_CHECK(wcscmp(lockedEn, L"Players: 2 (locked)") == 0);
        NativeMenu_FormatMaxPlayersSettingLabel(true, 8, false, lockedRu, _countof(lockedRu));
        TEST_CHECK(wcscmp(lockedRu, L"Игроков: 2 (2 гос.)") == 0);
        TEST_CHECK(wcslen(lockedEn) <= NATIVE_JOIN_MAX_LABEL_CHARS);
        TEST_CHECK(wcslen(lockedRu) <= NATIVE_JOIN_MAX_LABEL_CHARS);
        TEST_CHECK(TwoStates_GetToastCountForTest() == 1);
    }

    // 3. Headless ImGui SyncBlock_Draw: 10-player Mode=0 lobby + Start button + Hot-Join banner/barrier
    {
        if (g_mockExeBuffer) {
            *(int64_t*)(g_mockExeBuffer + 0xA2E760) = 0x1000LL;
            *(volatile char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
        }
        TwoStates_SetMode(COOP_MODE_ONE_STATE);
        TwoStates_SetMaxPlayers(REPUBLICMP_MAX_ONE_STATE_PLAYERS);
        SaveSync_SetHostRoleForTest(true);
        SaveSync_ClearLobbyPeersForTest();
        SaveSync_SetHotJoinBarrierForTest(false, 0ULL);
        SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
        SyncBlock_SetActive(false, nullptr);
        SyncBlock_SetMapInspectMode(false);

        SaveSyncLobbyPeerRow rows[LOCKSTEP_MAX_PLAYERS] = {};
        TEST_CHECK(SaveSync_GetLobbyRoster(rows, LOCKSTEP_MAX_PLAYERS) == 1);
        TEST_CHECK(!SaveSync_CanHostStartLobbyGame());

        for (int slot = 2; slot <= REPUBLICMP_MAX_ONE_STATE_PLAYERS; ++slot) {
            char name[32] = {};
            _snprintf_s(name, sizeof(name), _TRUNCATE, "Player_%d", slot);
            const int ph = (slot == REPUBLICMP_MAX_ONE_STATE_PLAYERS) ? PEER_JOIN_PRECHECKING : PEER_JOIN_LOBBY_READY;
            SaveSync_SetLobbyPeerForTest(slot, ph, static_cast<uint8_t>(slot - 1), name, -1, 0.0f);
        }
        TEST_CHECK(SaveSync_GetLobbyRoster(rows, LOCKSTEP_MAX_PLAYERS) == 10);
        TEST_CHECK(SaveSync_CanHostStartLobbyGame());

        Lang_Set(MP_LANG_RU);
        TEST_CHECK(RenderS10HeadlessImGuiAndCountVerts(true, false, 1280.0f, 720.0f) > 0);
        Lang_Set(MP_LANG_EN);
        TEST_CHECK(RenderS10HeadlessImGuiAndCountVerts(true, false, 2560.0f, 1440.0f) > 0);
        TEST_CHECK(SaveSync_RequestStartLobbyGame());

        // Non-blocking mid-game Hot-Join top banner (SESSION_HOST_IN_GAME + PRECHECKING peer)
        SaveSync_ClearLobbyPeersForTest();
        for (int slot = 2; slot <= 9; ++slot) {
            char name[32] = {};
            _snprintf_s(name, sizeof(name), _TRUNCATE, "Vet_%d", slot);
            SaveSync_SetLobbyPeerForTest(slot, PEER_JOIN_UPGRADED, static_cast<uint8_t>(slot - 1), name);
        }
        SaveSync_SetLobbyPeerForTest(10, PEER_JOIN_PRECHECKING, 9u, "HotJoiner_10");
        SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");
        SaveSyncHotJoinStatus hj = {};
        TEST_CHECK(SaveSync_GetHotJoinStatus(&hj) && hj.active && !hj.inBarrier && hj.joiningCount == 1);
        TEST_CHECK(RenderS10HeadlessImGuiAndCountVerts(true, false, 1280.0f, 720.0f) > 0);

        // Hot-Join T_join barrier modal
        SaveSync_SetHotJoinBarrierForTest(true, 14880ULL);
        SaveSync_SetTestSessionState(SESSION_HOST_JOINING, true, "");
        TEST_CHECK(SaveSync_GetHotJoinStatus(&hj) && hj.active && hj.inBarrier && hj.barrierTick == 14880ULL);
        TEST_CHECK(RenderS10HeadlessImGuiAndCountVerts(true, false, 1280.0f, 720.0f) > 0);

        SaveSync_SetHotJoinBarrierForTest(false, 0ULL);
        SaveSync_ClearLobbyPeersForTest();
        SaveSync_SetHostRoleForTest(false);
        SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    }

    // 4. 9-peer TwoStates_DrawOverlay + [F6] camera cycle (ping priority, mute skip, JumpCameraToSlot)
    {
        TEST_CHECK(g_mockExeBuffer != nullptr);
        *(int64_t*)(g_mockExeBuffer + 0xA2E760) = 0x1000LL;
        *(volatile char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
        *(int32_t*)(g_mockExeBuffer + WORLD_RVA + WORLD_ACTIVE_ORBIT_VIEW_OFFSET) = -1;

        const float initPos[3] = { 0.0f, 180.0f, 370.0f };
        const float initLook[3] = { 0.0f, 20.0f, 0.0f };
        memcpy(g_mockExeBuffer + CAMERA_RVA + CAMERA_POS_OFFSET, initPos, sizeof(initPos));
        memcpy(g_mockExeBuffer + CAMERA_RVA + CAMERA_LOOKAT_OFFSET, initLook, sizeof(initLook));
        float viewProj[16] = {};
        viewProj[0] = 0.0002f;
        viewProj[5] = 0.0002f;
        viewProj[10] = 0.0002f;
        viewProj[15] = 1.0f;
        memcpy(g_mockExeBuffer + CAMERA_RVA + CAMERA_VIEWPROJ_OFFSET, viewProj, sizeof(viewProj));

        TwoStates_SetMode(COOP_MODE_ONE_STATE);
        SaveSync_SetHostRoleForTest(true);
        SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");

        ScopedS10StarCluster cluster;
        LockstepNet_HostInitSession();
        TEST_CHECK(cluster.ConnectNinePeersToHost(false));

        for (int i = 0; i < REPUBLICMP_MAX_ONE_STATE_PEERS; ++i) {
            const int slot = i + 2;
            S10WireCursorV2 cur = {};
            cur.x = 300.0f * static_cast<float>(slot);
            cur.y = 20.0f;
            cur.z = -250.0f * static_cast<float>(slot);
            cur.camX = cur.x;
            cur.camZ = cur.z;
            cur.camPos[0] = cur.x;
            cur.camPos[1] = 150.0f;
            cur.camPos[2] = cur.z + 100.0f;
            cur.camLookAt[0] = cur.x;
            cur.camLookAt[1] = 20.0f;
            cur.camLookAt[2] = cur.z;
            cur.isPing = static_cast<uint8_t>((slot == 7) ? 1u : 0u);
            cur.playerSlot = static_cast<uint8_t>(slot);
            TEST_CHECK(SendS10Frame(cluster.peers[i].cliSock, kS10LsCursor, &cur, sizeof(cur)));
        }

        PartnerCursorInfo gotCursors[LOCKSTEP_MAX_PEERS] = {};
        int cursorCount = 0;
        const ULONGLONG waitDeadline = GetTickCount64() + 3000ULL;
        while (GetTickCount64() < waitDeadline) {
            LockstepNet_Poll();
            LockstepNet_GetPeerCursors(gotCursors, LOCKSTEP_MAX_PEERS, &cursorCount);
            if (cursorCount == REPUBLICMP_MAX_ONE_STATE_PEERS) break;
            Sleep(2);
        }
        TEST_CHECK(cursorCount == REPUBLICMP_MAX_ONE_STATE_PEERS);

        TEST_CHECK(RenderS10HeadlessImGuiAndCountVerts(false, true, 1280.0f, 720.0f) > 0);

        // [F6] prioritizes active recent ping on slot #7 (2100, -1750)
        TEST_CHECK(TwoStates_JumpCameraToPartner());
        float camPos[3] = {}, camLook[3] = {};
        TEST_CHECK(TwoStates_GetCameraView(camPos, camLook));
        TEST_CHECK(fabsf(camLook[0] - 2100.0f) < 1.0f && fabsf(camLook[2] - (-1750.0f)) < 1.0f);

        // Muting slot #7 removes it from [F6] cycle; 8 cycles visit all 8 remaining unmuted peers
        LockstepNet_SetPeerMuted(7, true);
        uint32_t visitedSlotMask = 0u;
        for (int step = 0; step < 8; ++step) {
            TEST_CHECK(TwoStates_JumpCameraToPartner());
            TEST_CHECK(TwoStates_GetCameraView(camPos, camLook));
            int matchedSlot = 0;
            for (int slot = 2; slot <= 10; ++slot) {
                if (fabsf(camLook[0] - 300.0f * static_cast<float>(slot)) < 1.0f &&
                    fabsf(camLook[2] - (-250.0f * static_cast<float>(slot))) < 1.0f) {
                    matchedSlot = slot;
                    break;
                }
            }
            TEST_CHECK(matchedSlot >= 2 && matchedSlot <= 10 && matchedSlot != 7);
            visitedSlotMask |= (1u << matchedSlot);
        }
        TEST_CHECK(visitedSlotMask == 0x77Cu); // bits 2,3,4,5,6,8,9,10

        TEST_CHECK(TwoStates_JumpCameraToSlot(10));
        TEST_CHECK(TwoStates_GetCameraView(camPos, camLook));
        TEST_CHECK(fabsf(camLook[0] - 3000.0f) < 1.0f && fabsf(camLook[2] - (-2500.0f)) < 1.0f);

        cluster.ShutdownAll();
    }

    return true;
}

bool VerifySubTestG_ReviewHardeningRegressions()
{
    struct ScopedGRestore {
        int prevMode = COOP_MODE_ONE_STATE;
        int prevMaxP = REPUBLICMP_MAX_ONE_STATE_PLAYERS;
        ScopedGRestore() : prevMode(TwoStates_GetMode()), prevMaxP(TwoStates_GetMaxPlayers()) {}
        ~ScopedGRestore()
        {
            LockstepNet_Close();
            LockstepNet_ResetTelemetry();
            Commands_SetSession(COMMANDS_OFF);
            CoopPluginSync_ResetRegistryForTest();
            CoopPluginSync_Bind(&g_mockHost);
            ModSync_EndSession();
            ModSync_ResetDlcMaskCacheForTest();
            SaveSync_SetTestSessionState(SESSION_IDLE);
            TwoStates_OnSessionEnded();
            TwoStates_SetMode(prevMode);
            TwoStates_SetMaxPlayers(prevMaxP);
        }
    } restore;

    // 1. Bounded LS_ACK & overflow-safe LockstepNet_MayRun against UINT64_MAX wrap
    {
        LockstepNet_HostInitSession();
        ScopedWinSocket rawCli;
        SOCKET hostPeerSock = INVALID_SOCKET;
        TEST_CHECK(OpenLoopbackTcpPair(&hostPeerSock, &rawCli.s));
        TEST_CHECK(LockstepNet_HostAddPeer(2, static_cast<uintptr_t>(hostPeerSock), 0ULL, "AckProbe", 1u));
        LockstepNet_Grant(4ULL, 1);

        const unsigned long long bogusAck = ~0ULL;
        TEST_CHECK(SendS10Frame(rawCli.s, kS10LsAck, &bogusAck, sizeof(bogusAck)));
        Sleep(25);
        LockstepNet_Poll();
        // UINT64_MAX ACK must be rejected: minCompleted stays 0, so MayRun(100) == false and MayRun(4) == true.
        TEST_CHECK(!LockstepNet_MayRun(100ULL));
        TEST_CHECK(LockstepNet_MayRun(4ULL));
        NetworkCloseSocket(rawCli.s);
        rawCli.s = INVALID_SOCKET;
        LockstepNet_Close();
    }

    // 2. LS_ROSTER out-of-range slot filtering, Host-side frame-type gate & LockstepNet_Close full clear
    {
        LockstepRosterEntry dirtyRoster[3] = {};
        dirtyRoster[0].playerSlot = 0u;
        dirtyRoster[0].active = 1u;
        strncpy_s(dirtyRoster[0].playerName, "BadZero", _TRUNCATE);
        dirtyRoster[1].playerSlot = 255u;
        dirtyRoster[1].active = 1u;
        strncpy_s(dirtyRoster[1].playerName, "Bad255", _TRUNCATE);
        dirtyRoster[2].playerSlot = 2u;
        dirtyRoster[2].active = 1u;
        strncpy_s(dirtyRoster[2].playerName, "ValidP2", _TRUNCATE);

        LockstepNet_Close();
        LockstepNet_ResetTelemetry();
        LockstepNet_EnqueueInboxForTest(kS10LsRoster, dirtyRoster, sizeof(dirtyRoster));
        LockstepNet_Poll();
        LockstepRosterEntry outRoster[LOCKSTEP_MAX_PLAYERS] = {};
        const int gotCount = LockstepNet_GetRoster(outRoster, LOCKSTEP_MAX_PLAYERS);
        TEST_CHECK(gotCount == 1 && outRoster[0].playerSlot == 2u);

        LockstepNet_Close();
        TEST_CHECK(LockstepNet_GetRoster(outRoster, LOCKSTEP_MAX_PLAYERS) == 0);

        // Host mode rejects client->host LS_ROSTER / LS_GRANT / LS_HOTJOIN_BARRIER even if injected
        LockstepNet_HostInitSession();
        const uint64_t bogusBarrier = 777ULL;
        const struct { unsigned long long t; int s; } bogusGrant = { 1ULL, 1 };
        LockstepNet_EnqueueInboxForTest(kS10LsRoster, &dirtyRoster[2], sizeof(dirtyRoster[2]));
        LockstepNet_EnqueueInboxForTest(1u /* LS_GRANT */, &bogusGrant, sizeof(bogusGrant));
        LockstepNet_EnqueueInboxForTest(kS10LsHotJoinBarrier, &bogusBarrier, sizeof(bogusBarrier));
        LockstepNet_Poll();
        TEST_CHECK(LockstepNet_GrantBacklog(1ULL) == 0);
        uint64_t barOut = 0ULL;
        TEST_CHECK(!LockstepNet_TakeHotJoinBarrier(&barOut));
        LockstepNet_Close();
    }

    // 3. NaN money detection in StateSummary comparison & ModSync_UnlockSessionDlcMask
    {
        StateSummary a = {};
        StateSummary b = {};
        b.rub = std::numeric_limits<double>::quiet_NaN();
        char what[128] = "";
        TEST_CHECK(LockstepNet_CompareSummaryForTest(a, b, what, sizeof(what)));
        TEST_CHECK(strstr(what, "money") != nullptr);

        ModSync_EndSession();
        ModSync_LockSessionDlcMask(0x03u);
        TEST_CHECK(ModSync_IsSessionDlcMaskLocked());
        ModSync_UnlockSessionDlcMask();
        TEST_CHECK(!ModSync_IsSessionDlcMaskLocked());
    }

    // 4. Offline probe CoopPluginSync_ApplyOpaqueCommand(senderPlayerId=0, stateOwner=1) enforces HOST_ONLY
    {
        TwoStates_OnSessionEnded();
        TwoStates_SetMode(COOP_MODE_ONE_STATE);
        CoopPluginSync_ResetRegistryForTest();
        CoopPluginSync_Bind(&g_mockHost);
        const TsmCoopSyncApi_v1* api = CoopPluginSync_GetApi();
        TEST_CHECK(api != nullptr && api->registerPlugin != nullptr);
        TsmCoopPluginCallbacks_v1 cb = {};
        cb.structSize = sizeof(cb);
        cb.pluginId = "s10_probe_hostonly";
        cb.pluginNetVersion = 1u;
        cb.onCommand = &S10TestPluginOnCommand;
        TEST_CHECK(api->registerPlugin(&cb) != 0);

        char normId[COOP_PLUGIN_ID_CAP] = {};
        uint64_t plugHash = 0ULL;
        TEST_CHECK(CoopPluginSync_ParseAndHashPluginId("s10_probe_hostonly", normId, &plugHash));
        const auto hostOnlyFromP2 = BuildS10PluginOpaquePacket(plugHash, TSM_COOP_CMD_HOST_ONLY, 1);
        g_s10PlugObs = {};
        TEST_CHECK(!CoopPluginSync_ApplyOpaqueCommand(hostOnlyFromP2.data(), hostOnlyFromP2.size(), 0, 1));
        TEST_CHECK(g_s10PlugObs.calls == 0);
    }

    // 5. Max Players menu override survives existing Mode=0 coop_meta.ini load
    {
        ScopedTempDirGuard metaDir(std::filesystem::path(g_mockBaseDir) / "s10_maxp_override");
        std::filesystem::create_directories(metaDir.dir);
        TwoStates_OnSessionEnded();
        TwoStates_SetMode(COOP_MODE_ONE_STATE);
        TwoStates_SetMaxPlayers(4);
        const std::string dirStr = metaDir.dir.string();
        TEST_CHECK(TwoStates_WriteSaveMetaToDir(dirStr.c_str()));

        TwoStates_SetMaxPlayers(9);
        TwoStates_NotePreloadMaxPlayersEdited();
        TEST_CHECK(TwoStates_ReadSaveMetaFromDir(dirStr.c_str(), true));
        TEST_CHECK(TwoStates_GetMaxPlayers() == 9);

        TEST_CHECK(TwoStates_ReadSaveMetaFromDir(dirStr.c_str(), true));
        TEST_CHECK(TwoStates_GetMaxPlayers() == 4);
    }

    return true;
}

} // namespace

bool Test_TenPlayerOneStateHub()
{
    printf("    [S10-A: RPMPANN2 + RPMPANN1 Compat, 9-Client NetworkHostListener & 64-Slot SteamP2P] ...\n");
    fflush(stdout);
    if (!VerifySubTestA_AnnounceV2AndMultiAcceptListener()) return false;
    if (!VerifySubTestA_SteamP2P64SlotsSlotCvPongAndPerfStats()) return false;

    printf("    [S10-B: 10-Peer Star Lockstep 120+ Ticks, Mode=0 Commands & Plugin HOST_ONLY Security] ...\n");
    fflush(stdout);
    if (!VerifySubTestB_TenPeerStarLockstep120Ticks()) return false;
    if (!VerifySubTestB_CommandsMode0AndPluginHostOnly()) return false;

    printf("    [S10-C: Host-Only Pause/Speed, RemoteBoost Auto-Clear & Explicit LS_PAUSE Idempotency] ...\n");
    fflush(stdout);
    if (!SubTestC_HostOnlySpeedPauseAndBoostCleanup()) return false;

    printf("    [S10-D: Single-Peer Desync Eviction (Peer #7) & Silence Timeout Un-Stall (Peer #5)] ...\n");
    fflush(stdout);
    if (!SubTestD_SinglePeerDesyncAndSilenceTimeoutIsolation()) return false;

    printf("    [S10-E: MaxPlayers vs Mode=1, v74 Handshake, Locked DLC, T_join Barrier & 10-Slot Cams] ...\n");
    fflush(stdout);
    if (!VerifySubTestE_MaxPlayersHandshakeAndLockedDlc()) return false;
    if (!VerifySubTestE_HotJoinBarrierCamerasAndConcurrentLogs()) return false;

    printf("    [S10-F: [X/N] <=21ch Labels, SACT_MAX_PLAYERS, Headless 10P SyncBlock & 9-Peer F6 Cycle] ...\n");
    fflush(stdout);
    if (!VerifySubTestF_TenPlayerHeadlessUiAndF6Cycle()) return false;

    printf("    [S10-G: Review Hardening Regressions (ACK Wrap, Roster Bounds, NaN Money & MaxP Override)] ...\n");
    fflush(stdout);
    if (!VerifySubTestG_ReviewHardeningRegressions()) return false;

    return true;
}
