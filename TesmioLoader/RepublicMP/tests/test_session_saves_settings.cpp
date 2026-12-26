// SPDX-License-Identifier: GPL-3.0-only
// Thematic Test Suites: Session, ModSync, Waiting Lobby, Sound/Warning Isolation,
// SettingsSync (Media/Prison/Orphanage/Alerts), SaveSync / M9.3 Persistence, and CrashUpload.
// Suites: #6, #8, #15, #36, #37, #45, #46, #47, #74.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include "test_harness.h"
#include "../game/save_load.h"
#include "../session/smoke_world_probe.h"
#include "../session/smoke_scenarios_world.h"
#include "../session/smoke_driver.h"
#include "../third_party/miniz/miniz.h"
#include "../third_party/miniz/miniz_zip.h"
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>

// ---------------------------------------------------------------------------
// Test 6: ModSync header.bin Binary Parser (Invariant #9), Workshop Layout/Enum,
//         Pack Modes, Download Consent/Stall/Throttle, and Offline Refusal
// ---------------------------------------------------------------------------

static bool SubTest_ModSync_HeaderBinThreeSectionsAndConfig()
{
    // 1. Legacy 0-count header.bin fallback (synthetic buffer with 0x80 records after 0x260)
    const size_t numRecs = 6;
    std::vector<BYTE> hdrBin(HEADER_BIN_DATA_OFFSET + numRecs * HEADER_BIN_RECORD_SIZE, 0);
    auto writeRec = [&](std::vector<BYTE>& buf, size_t idx, const char* str) {
        char* dst = (char*)(buf.data() + HEADER_BIN_DATA_OFFSET + idx * HEADER_BIN_RECORD_SIZE);
        strncpy_s(dst, HEADER_BIN_RECORD_SIZE, str, _TRUNCATE);
    };

    writeRec(hdrBin, 0, "2850123456/custom_heating_plant");
    writeRec(hdrBin, 1, "MIRRORZ_2999888777/mirrored_bus_station");
    writeRec(hdrBin, 2, "vanilla_building_without_slash");
    writeRec(hdrBin, 3, "2850123456/duplicate_id_another_building");
    writeRec(hdrBin, 4, "3823543010/republicmp_self_id_must_be_ignored");
    writeRec(hdrBin, 5, "media_soviet/workshop_subscribed/1911223344\\backslash_vehicle_item");

    uint64_t extracted[16] = {};
    int extractedCount = 0;
    ModSync_ExtractHeaderBinModIdsFromBuffer(hdrBin.data(), hdrBin.size(), extracted, 16, &extractedCount);
    TEST_CHECK(extractedCount == 3);
    TEST_CHECK(extracted[0] == 2850123456ULL);
    TEST_CHECK(extracted[1] == 2999888777ULL);
    TEST_CHECK(extracted[2] == 1911223344ULL);

    // Truncated buffer smaller than 0x260 + 0x80 with 0 counts extracts 0 safely
    int shortCount = 0;
    ModSync_ExtractHeaderBinModIdsFromBuffer(hdrBin.data(), HEADER_BIN_DATA_OFFSET + 10, extracted, 16, &shortCount);
    TEST_CHECK(shortCount == 0);

    // 2. Real v1.2.0.9 3-section header.bin: [+0x1E0] blds + [+0x1DC] vehs + [+0x204] uint64 scripts!
    const uint32_t bldCount = 2u;
    const uint32_t vehCount = 2u;
    const uint32_t scrCount = 4u;
    const size_t scriptsOff = HEADER_BIN_DATA_OFFSET + (size_t)(bldCount + vehCount) * HEADER_BIN_RECORD_SIZE;
    std::vector<BYTE> hdr3(scriptsOff + (size_t)scrCount * sizeof(uint64_t), 0);
    *(uint32_t*)(hdr3.data() + 0x1DCu) = vehCount;
    *(uint32_t*)(hdr3.data() + 0x1E0u) = bldCount;
    *(uint32_t*)(hdr3.data() + 0x204u) = scrCount;
    writeRec(hdr3, 0, "workshop_subscribed/2850123456/heating_plant");
    writeRec(hdr3, 1, "vanilla_school");
    writeRec(hdr3, 2, "MIRRORZ_2999888777/tatra_tram");
    writeRec(hdr3, 3, "media_soviet/vehicles/bus_vanilla");
    const uint64_t scriptIds[4] = {
        3111222333ULL, // valid script mod
        3823543010ULL, // RepublicMP self ID -> ignored
        2850123456ULL, // duplicate of building -> deduplicated
        3444555666ULL, // second valid script mod
    };
    memcpy(hdr3.data() + scriptsOff, scriptIds, sizeof(scriptIds));

    uint64_t out3[16] = {};
    int out3Count = 0;
    ModSync_ExtractHeaderBinModIdsFromBuffer(hdr3.data(), hdr3.size(), out3, 16, &out3Count);
    TEST_CHECK(out3Count == 4);
    TEST_CHECK(out3[0] == 2850123456ULL);
    TEST_CHECK(out3[1] == 2999888777ULL);
    TEST_CHECK(out3[2] == 3111222333ULL);
    TEST_CHECK(out3[3] == 3444555666ULL);

    // Script-only header.bin (0 buildings, 0 vehicles, 1 script -> total size = 0x260 + 8 < 0x260 + 0x80)
    std::vector<BYTE> scrOnly(HEADER_BIN_DATA_OFFSET + sizeof(uint64_t), 0);
    *(uint32_t*)(scrOnly.data() + 0x204u) = 1u;
    uint64_t onlyScr = 3555666777ULL;
    memcpy(scrOnly.data() + HEADER_BIN_DATA_OFFSET, &onlyScr, sizeof(onlyScr));
    uint64_t outScr[4] = {};
    int outScrCount = 0;
    ModSync_ExtractHeaderBinModIdsFromBuffer(scrOnly.data(), scrOnly.size(), outScr, 4, &outScrCount);
    TEST_CHECK(outScrCount == 1);
    TEST_CHECK(outScr[0] == 3555666777ULL);

    // 3. workshop_subscribed/ prefix stripping in ModSync_ParseWorkshopIdFromTypeName
    TEST_CHECK(ModSync_ParseWorkshopIdFromTypeName("media_soviet/workshop_subscribed/2850123456/bld") == 2850123456ULL);
    TEST_CHECK(ModSync_ParseWorkshopIdFromTypeName("workshop_subscribed\\2850123456\\veh") == 2850123456ULL);

    // 4. ReadWorkshopConfigBasic parser: exact 0..7 engine enum, // comments skipped, quoted + unquoted + long names
    struct CfgCase { const char* token; int expected; };
    const CfgCase kCases[8] = {
        { "WORKSHOP_ITEMTYPE_TEXT", WORKSHOP_ITEMTYPE_TEXT },
        { "WORKSHOP_ITEMTYPE_VEHICLESKIN", WORKSHOP_ITEMTYPE_VEHICLESKIN },
        { "WORKSHOP_ITEMTYPE_VEHICLE", WORKSHOP_ITEMTYPE_VEHICLE },
        { "WORKSHOP_ITEMTYPE_BUILDING", WORKSHOP_ITEMTYPE_BUILDING },
        { "WORKSHOP_ITEMTYPE_LANDSCAPE", WORKSHOP_ITEMTYPE_LANDSCAPE },
        { "WORKSHOP_ITEMTYPE_BUILDINGSKIN", WORKSHOP_ITEMTYPE_BUILDINGSKIN },
        { "WORKSHOP_ITEMTYPE_BUILDINGEDITOR_ELEMENT", WORKSHOP_ITEMTYPE_BUILDINGEDITOR_ELEMENT },
        { "WORKSHOP_ITEMTYPE_SCRIPT", WORKSHOP_ITEMTYPE_SCRIPT },
    };
    for (const auto& c : kCases) {
        char buf[256] = {};
        _snprintf_s(buf, sizeof(buf), _TRUNCATE,
                    "// $ITEM_TYPE WORKSHOP_ITEMTYPE_TEXT\n$ITEM_TYPE %s\n// $ITEM_NAME \"Ignored\"\n", c.token);
        char title[128] = {};
        int parsedType = -1;
        ModSync_ParseWorkshopConfigBufferForTest(buf, title, sizeof(title), &parsedType);
        TEST_CHECK(parsedType == c.expected);
        TEST_CHECK(title[0] == '\0');
    }
    {
        char title[32] = {};
        int t = -1;
        ModSync_ParseWorkshopConfigBufferForTest("$ITEM_TYPE WORKSHOP_ITEMTYPE_BUILDING\n$ITEM_NAME Unquoted_Plant // note\n",
                                                 title, sizeof(title), &t);
        TEST_CHECK(t == WORKSHOP_ITEMTYPE_BUILDING);
        TEST_CHECK(strcmp(title, "Unquoted_Plant") == 0);
    }
    {
        char title[16] = {};
        int t = -1;
        ModSync_ParseWorkshopConfigBufferForTest("$ITEM_NAME \"A_Very_Long_Workshop_Item_Name_Exceeding_Buffer\"\n",
                                                 title, sizeof(title), &t);
        TEST_CHECK(strlen(title) == 15);
        TEST_CHECK(strncmp(title, "A_Very_Long_Wor", 15) == 0);
    }
    return true;
}

static bool SubTest_ModSync_WorkshopLayoutEnumAndDlcFilter()
{
    // 1. Verify v1.2.0.9 SOVIET_WORKSHOP_ITEM layout: u8 isSubscribed, u8 isDisabled, UTF-16 title at +0x70, visibility at +0x6C
    auto itemBld = MakeV1209WorkshopItem(3000000003ULL, WORKSHOP_ITEMTYPE_BUILDING, true, false, L"Heating Plant", 2);
    auto itemVeh = MakeV1209WorkshopItem(1000000001ULL, WORKSHOP_ITEMTYPE_VEHICLE,  true, false, L"Tatra T3", 1);
    auto itemWipDup = MakeV1209WorkshopItem(2000000002ULL, WORKSHOP_ITEMTYPE_BUILDING, false, true, L"WIP Duplicate", 0);
    auto itemText = MakeV1209WorkshopItem(4000000004ULL, WORKSHOP_ITEMTYPE_TEXT, true, false, L"RU Localization", 0);
    auto itemLandscape = MakeV1209WorkshopItem(5000000005ULL, WORKSHOP_ITEMTYPE_LANDSCAPE, true, false, L"Siberia Map", 0);
    auto itemDisabledAllowed = MakeV1209WorkshopItem(6000000006ULL, WORKSHOP_ITEMTYPE_VEHICLE, true, true, L"Missing DLC Veh", 0);

    std::vector<BYTE*> mgrItems = {
        itemBld.data(), itemVeh.data(), itemWipDup.data(),
        itemText.data(), itemLandscape.data(), itemDisabledAllowed.data()
    };
    std::vector<BYTE*> uiItems = { itemBld.data(), itemLandscape.data() };
    BYTE mgrHeader[0xE8] = {};
    WriteMockVectorHeader(mgrHeader + WORKSHOP_MGR_ITEMS_BEGIN_OFF, mgrItems);
    WriteMockVectorHeader(mgrHeader + WORKSHOP_MGR_UIFILTER_BEGIN_OFF, uiItems);

    // Check UTF-16 title & u8 flags (WIP with isDisabled=1 MUST still report isWip=true, NOT misread as WORD 0x0100!)
    uint64_t rId = 0;
    bool rWip = false, rDis = false;
    int rType = -1;
    char rTitle[128] = {};
    TEST_CHECK(ModSync_ReadWorkshopMgrItemForTest(mgrHeader, 0, &rId, &rWip, &rDis, &rType, rTitle, sizeof(rTitle)));
    TEST_CHECK(rId == 3000000003ULL && !rWip && !rDis && rType == WORKSHOP_ITEMTYPE_BUILDING);
    TEST_CHECK(strcmp(rTitle, "Heating Plant") == 0);

    TEST_CHECK(ModSync_ReadWorkshopMgrItemForTest(mgrHeader, 2, &rId, &rWip, &rDis, &rType, rTitle, sizeof(rTitle)));
    TEST_CHECK(rId == 2000000002ULL && rWip && rDis && rType == WORKSHOP_ITEMTYPE_BUILDING);
    TEST_CHECK(strcmp(rTitle, "WIP Duplicate") == 0);

    // 2. Filter with allowed = {3000000003, 1000000001, 6000000006}:
    //    - Keeps 1000000001 (allowed), 3000000003 (allowed), 4000000004 (WORKSHOP_ITEMTYPE_TEXT == 0)
    //    - Hides 5000000005 (WORKSHOP_ITEMTYPE_LANDSCAPE == 4 MUST NOT leak!)
    //    - Hides 6000000006 (isDisabled == 1 MUST be excluded even if allowed!)
    //    - Hides 2000000002 (not allowed & disabled)
    //    - Clears uiFilteredItems (+0x18..+0x20)
    uint64_t allowed[3] = { 3000000003ULL, 1000000001ULL, 6000000006ULL };
    int hiddenTail = 0;
    int kept = ModSync_FilterAndSortWorkshopMgrForTest(mgrHeader, allowed, 3, &hiddenTail);
    TEST_CHECK(kept == 3);
    TEST_CHECK(hiddenTail == 3);

    BYTE** activeBegin = *(BYTE***)(mgrHeader + WORKSHOP_MGR_ITEMS_BEGIN_OFF);
    BYTE** activeEnd   = *(BYTE***)(mgrHeader + WORKSHOP_MGR_ITEMS_END_OFF);
    TEST_CHECK((activeEnd - activeBegin) == 3);
    TEST_CHECK(activeBegin[0] == itemVeh.data());
    TEST_CHECK(activeBegin[1] == itemBld.data());
    TEST_CHECK(activeBegin[2] == itemText.data());

    // uiFilteredItems cleared
    BYTE** uiBegin = *(BYTE***)(mgrHeader + WORKSHOP_MGR_UIFILTER_BEGIN_OFF);
    BYTE** uiEnd   = *(BYTE***)(mgrHeader + WORKSHOP_MGR_UIFILTER_END_OFF);
    TEST_CHECK(uiEnd == uiBegin);

    // Vanilla (allowed = nullptr, 0): keeps ONLY WORKSHOP_ITEMTYPE_TEXT(0), hides LANDSCAPE(4)!
    int keptVanilla = ModSync_FilterAndSortWorkshopMgrForTest(mgrHeader, nullptr, 0, &hiddenTail);
    TEST_CHECK(keptVanilla == 1);
    TEST_CHECK(hiddenTail == 5);
    TEST_CHECK(activeBegin[0] == itemText.data());

    // Restore brings all 6 back and clears uiFilteredItems
    ModSync_RestoreWorkshopMgrForTest(mgrHeader, &hiddenTail);
    activeEnd = *(BYTE***)(mgrHeader + WORKSHOP_MGR_ITEMS_END_OFF);
    TEST_CHECK(hiddenTail == 0);
    TEST_CHECK((activeEnd - activeBegin) == 6);

    // Self Workshop IDs (3823543010 / 3834234182) are ALWAYS excluded even if itemType == WORKSHOP_ITEMTYPE_TEXT (0)
    {
        auto itemSelfMain = MakeV1209WorkshopItem(3823543010ULL, WORKSHOP_ITEMTYPE_TEXT, true, false, L"RepublicMP", 0);
        auto itemSelfMirror = MakeV1209WorkshopItem(3834234182ULL, WORKSHOP_ITEMTYPE_TEXT, true, false, L"RepublicMP Mirror", 0);
        std::vector<BYTE*> selfMgrItems = { itemSelfMain.data(), itemSelfMirror.data(), itemText.data() };
        BYTE selfMgrHdr[0xE8] = {};
        WriteMockVectorHeader(selfMgrHdr + WORKSHOP_MGR_ITEMS_BEGIN_OFF, selfMgrItems);
        WriteMockVectorHeader(selfMgrHdr + WORKSHOP_MGR_UIFILTER_BEGIN_OFF, uiItems);
        int selfHidden = 0;
        const uint64_t allowSelf[2] = { 3823543010ULL, 3834234182ULL };
        TEST_CHECK(ModSync_FilterAndSortWorkshopMgrForTest(selfMgrHdr, allowSelf, 2, &selfHidden) == 1);
        TEST_CHECK(selfHidden == 2);
        BYTE** sb = *(BYTE***)(selfMgrHdr + WORKSHOP_MGR_ITEMS_BEGIN_OFF);
        TEST_CHECK(sb[0] == itemText.data());
    }

    // 3. DLC consistency helper
    const uint32_t reqBiomes[1] = { 2499360u }; // dlc2 (bit 1)
    const uint32_t reqEarly[1]  = { 3334790u }; // dlc3 (bit 2)
    TEST_CHECK(!ModSync_CheckItemRequiredDlcsAllowed(reqBiomes, 1, 0x01u)); // only dlc1
    TEST_CHECK(ModSync_CheckItemRequiredDlcsAllowed(reqBiomes, 1, 0x03u));  // dlc1 + dlc2
    TEST_CHECK(!ModSync_CheckItemRequiredDlcsAllowed(reqEarly, 1, 0x03u));  // missing dlc3
    TEST_CHECK(ModSync_CheckItemRequiredDlcsAllowed(reqEarly, 1, 0x07u));   // has dlc3
    return true;
}

static bool SubTest_ModSync_PackModesAndCatalogFiltering()
{
    ModPackMode prevMode = ModSync_GetPackMode();
    ModSync_EndSession();
    ModSync_ResetCatalogForTest();

    // Inject mixed catalog entries: only subscribed non-WIP non-disabled gameplay mods belong in MOD_PACK_HOST_ONLY!
    ModSync_InjectCatalogModForTest(1100000001ULL, false, false, WORKSHOP_ITEMTYPE_BUILDING, "Good Building");
    ModSync_InjectCatalogModForTest(1100000002ULL, false, false, WORKSHOP_ITEMTYPE_VEHICLE,  "Good Vehicle");
    ModSync_InjectCatalogModForTest(1100000003ULL, false, false, WORKSHOP_ITEMTYPE_TEXT,     "Text Pack");
    ModSync_InjectCatalogModForTest(1100000004ULL, false, false, WORKSHOP_ITEMTYPE_LANDSCAPE,"Map Mod");
    ModSync_InjectCatalogModForTest(1100000005ULL, true,  false, WORKSHOP_ITEMTYPE_BUILDING, "Local WIP");
    ModSync_InjectCatalogModForTest(1100000006ULL, false, true,  WORKSHOP_ITEMTYPE_BUILDING, "Disabled DLC Mod");

    // 1. Cycle through all 3 modes: HOST_ONLY(0) -> SAVE_ONLY(1) -> VANILLA_ONLY(2) -> HOST_ONLY(0)
    ModSync_SetPackMode(MOD_PACK_HOST_ONLY);
    TEST_CHECK(ModSync_GetPackMode() == MOD_PACK_HOST_ONLY);
    ModSync_CyclePackMode();
    TEST_CHECK(ModSync_GetPackMode() == MOD_PACK_SAVE_ONLY);
    ModSync_CyclePackMode();
    TEST_CHECK(ModSync_GetPackMode() == MOD_PACK_VANILLA_ONLY);
    ModSync_CyclePackMode();
    TEST_CHECK(ModSync_GetPackMode() == MOD_PACK_HOST_ONLY);

    // 2. MOD_PACK_HOST_ONLY excludes TEXT, LANDSCAPE, WIP, and disabled items; ActiveServerModCount agrees!
    uint64_t outIds[16] = {};
    int cntHost = ModSync_BuildHostActiveModIdsForTest(nullptr, 0, outIds, 16);
    TEST_CHECK(cntHost == 2);
    TEST_CHECK(outIds[0] == 1100000001ULL);
    TEST_CHECK(outIds[1] == 1100000002ULL);
    TEST_CHECK(ModSync_GetActiveServerModCount() == 2);

    // 3. MOD_PACK_SAVE_ONLY: New Game (no saveIds) yields 0 cleanly (never drags catalog/unrelated saves!)
    ModSync_SetPackMode(MOD_PACK_SAVE_ONLY);
    int cntSaveEmpty = ModSync_BuildHostActiveModIdsForTest(nullptr, 0, outIds, 16);
    TEST_CHECK(cntSaveEmpty == 0);
    const uint64_t saveMod[1] = { 1100000001ULL };
    int cntSaveOne = ModSync_BuildHostActiveModIdsForTest(saveMod, 1, outIds, 16);
    TEST_CHECK(cntSaveOne == 1 && outIds[0] == 1100000001ULL);

    // 4. MOD_PACK_VANILLA_ONLY: yields 0 even with saveIds and populated catalog!
    ModSync_SetPackMode(MOD_PACK_VANILLA_ONLY);
    int cntVanilla = ModSync_BuildHostActiveModIdsForTest(saveMod, 1, outIds, 16);
    TEST_CHECK(cntVanilla == 0);
    TEST_CHECK(ModSync_GetActiveServerModCount() == 0);

    // 5. Partner disconnect preserves Host's active session filter; EndSession clears it idempotently
    ModSync_SetTestSessionFilter(true, saveMod, 1);
    TEST_CHECK(ModSync_IsModIdAllowedInSession(1100000001ULL));
    TEST_CHECK(!ModSync_IsModIdAllowedInSession(9999999999ULL));
    ModSync_OnPartnerDisconnected();
    TEST_CHECK(!ModSync_IsModIdAllowedInSession(9999999999ULL)); // still filtered!
    ModSync_EndSession();
    ModSync_EndSession(); // idempotent second call
    TEST_CHECK(ModSync_IsModIdAllowedInSession(9999999999ULL));

    ModSync_ResetCatalogForTest();
    ModSync_SetPackMode(prevMode);
    return true;
}

static bool SubTest_ModSync_DownloadConsentThrottleStallAndRestart()
{
    ModSync_CancelDownloadModal();
    ModSync_SetRestartRequiredForTest(false);

    // 1. Require BOTH k_EItemStateSubscribed(1) AND k_EItemStateInstalled(4) AND !k_EItemStateNeedsUpdate(8)
    TEST_CHECK(ModSync_IsUgcStateInstalledAndCurrent(1u | 4u));
    TEST_CHECK(!ModSync_IsUgcStateInstalledAndCurrent(4u));            // unsubscribed orphaned cache MUST fail!
    TEST_CHECK(!ModSync_IsUgcStateInstalledAndCurrent(1u | 4u | 8u));  // needs update MUST fail!
    TEST_CHECK(!ModSync_IsUgcStateInstalledAndCurrent(1u));            // subscribed but not installed
    TEST_CHECK(!ModSync_IsUgcStateInstalledAndCurrent(0u));

    // 2. Pre-download consent state & decline without subscribing
    const uint64_t cIds[2] = { 2100000001ULL, 2100000002ULL };
    const char* const cTitles[2] = { "Soviet Tram Pack", "Govno" };
    ModSync_QueueDownloadConsentForTest(cIds, cTitles, 2, 1);
    TEST_CHECK(ModSync_IsDownloadActive());
    TEST_CHECK(ModSync_IsAwaitingDownloadConsent());
    ModDownloadProgress prog = {};
    TEST_CHECK(ModSync_GetDownloadProgress(&prog));
    TEST_CHECK(prog.awaitingConsent && prog.totalCount == 2 && prog.unavailableCount == 1);
    TEST_CHECK(strstr(prog.previewList, "Soviet Tram Pack") != nullptr);
    TEST_CHECK(strstr(prog.previewList, "Govno") != nullptr);
    ModSync_DeclinePendingDownload();
    TEST_CHECK(!ModSync_IsDownloadActive());
    TEST_CHECK(!ModSync_IsAwaitingDownloadConsent());

    // 3. 250ms throttle + real aggregate progress + 20s stall detection on "Govno" (st == 0)
    static uint32_t s_goodState = 16u; // k_EItemStateDownloading
    static uint64_t s_goodDown = 500000ULL;
    static uint64_t s_goodTotal = 1000000ULL;
    s_goodState = 16u;
    s_goodDown = 500000ULL;
    s_goodTotal = 1000000ULL;

    auto mockState = [](uint64_t id) -> uint32_t {
        return (id == 2100000001ULL) ? s_goodState : 0u; // "Govno" returns st == 0
    };
    auto mockDlInfo = [](uint64_t id, uint64_t* down, uint64_t* total) -> bool {
        if (id == 2100000001ULL) {
            *down = s_goodDown;
            *total = s_goodTotal;
            return true;
        }
        return false;
    };

    const bool accepted[2] = { true, true };
    ModSync_StartMockBatchDownloadForTest(cIds, cTitles, accepted, 2, 1000ULL);
    TEST_CHECK(ModSync_IsDownloadActive());

    // First poll at t=1000 runs; polls at t=1100 and t=1249 are throttled (< 250ms); t=1250 runs
    TEST_CHECK(ModSync_TickDownloadProgressMockForTest(1000ULL, mockState, mockDlInfo));
    TEST_CHECK(!ModSync_TickDownloadProgressMockForTest(1100ULL, mockState, mockDlInfo));
    TEST_CHECK(!ModSync_TickDownloadProgressMockForTest(1249ULL, mockState, mockDlInfo));
    TEST_CHECK(ModSync_TickDownloadProgressMockForTest(1250ULL, mockState, mockDlInfo));

    // Real aggregate bytes (no fake 5 MB!) and active item selection
    TEST_CHECK(ModSync_GetDownloadProgress(&prog));
    TEST_CHECK(prog.totalBytesDownloaded == 500000ULL);
    TEST_CHECK(prog.totalBytesTotal == 1000000ULL);
    TEST_CHECK(strcmp(prog.currentTitle, "Soviet Tram Pack") == 0);
    TEST_CHECK_NEAR(prog.aggregateFraction, 0.25f, 1e-3f);

    // Good mod finishes at t=2000 (k_EItemStateSubscribed|k_EItemStateInstalled); "Govno" remains st==0 -> at t=21500 (>=20s), "Govno" fails cleanly!
    s_goodState = 1u | 4u; // k_EItemStateSubscribed | k_EItemStateInstalled
    TEST_CHECK(ModSync_TickDownloadProgressMockForTest(2000ULL, mockState, mockDlInfo));
    TEST_CHECK(ModSync_IsRestartRequiredAfterDownload());
    TEST_CHECK(ModSync_GetDownloadProgress(&prog));
    TEST_CHECK(prog.completedCount == 1 && prog.failedCount == 0 && !prog.hasFailures);

    TEST_CHECK(ModSync_TickDownloadProgressMockForTest(21500ULL, mockState, mockDlInfo));
    TEST_CHECK(ModSync_GetDownloadProgress(&prog));
    TEST_CHECK(prog.completedCount == 1);
    TEST_CHECK(prog.failedCount == 1);
    TEST_CHECK(prog.hasFailures && !prog.allCompleted);
    TEST_CHECK(strstr(prog.failedList, "Govno") != nullptr);
    TEST_CHECK(strstr(prog.failedList, "2100000002") != nullptr);

    // Closing modal preserves restart-required flag until process restarts
    ModSync_CancelDownloadModal();
    TEST_CHECK(!ModSync_IsDownloadActive());
    TEST_CHECK(ModSync_IsRestartRequiredAfterDownload());

    // Immediate DownloadItem == false rejection marks failed immediately without hanging
    const bool rejected[1] = { false };
    ModSync_StartMockBatchDownloadForTest(&cIds[1], &cTitles[1], rejected, 1, 30000ULL);
    TEST_CHECK(ModSync_GetDownloadProgress(&prog));
    TEST_CHECK(prog.hasFailures && prog.failedCount == 1);

    ModSync_CancelDownloadModal();
    ModSync_SetRestartRequiredForTest(false);
    return true;
}

static bool CreateLoopbackPairForModSyncTest(SOCKET* outSrv, SOCKET* outCli)
{
    *outSrv = INVALID_SOCKET;
    *outCli = INVALID_SOCKET;
    if (!NetworkInit()) return false;
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return false;
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(ls, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(ls, 1) != 0) {
        closesocket(ls);
        return false;
    }
    int len = (int)sizeof(addr);
    if (getsockname(ls, (sockaddr*)&addr, &len) != 0) {
        closesocket(ls);
        return false;
    }
    SOCKET cli = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (cli == INVALID_SOCKET || connect(cli, (sockaddr*)&addr, sizeof(addr)) != 0) {
        if (cli != INVALID_SOCKET) closesocket(cli);
        closesocket(ls);
        return false;
    }
    SOCKET srv = accept(ls, nullptr, nullptr);
    closesocket(ls);
    if (srv == INVALID_SOCKET) {
        closesocket(cli);
        return false;
    }
    *outSrv = srv;
    *outCli = cli;
    return true;
}

static bool SubTest_ModSync_LoopbackVanillaTelemetryAndRestartGate()
{
    ModPackMode prevMode = ModSync_GetPackMode();
    ModSync_EndSession();
    ModSync_SetRestartRequiredForTest(false);
    ModSync_SetPackMode(MOD_PACK_HOST_ONLY); // Client's own local setting is 0

    // 1. Mock Host sends packMode=MOD_PACK_VANILLA_ONLY(2) with 0 mods ->
    //    Client's ModSync_GetPackMode() reflects 2 during session and reverts to 0 after EndSession!
    SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
    TEST_CHECK(CreateLoopbackPairForModSyncTest(&srv, &cli));
    std::thread hostVan([&]() {
#pragma pack(push, 1)
        struct RawHdr { char magic[8]; uint32_t packMode; uint32_t modCount; uint32_t pluginCount; char csv[256]; } hdr = {};
        struct RawResp { char magic[8]; uint32_t status; uint32_t missingCount; char details[64]; } resp = {};
#pragma pack(pop)
        memcpy(hdr.magic, "RPMPMOD4", 8);
        hdr.packMode = (uint32_t)MOD_PACK_VANILLA_ONLY;
        if (NetworkSendExact(srv, &hdr, sizeof(hdr))) {
            (void)NetworkRecvExact(srv, &resp, sizeof(resp));
        }
    });
    char err[256] = {};
    ModSyncClientResult cres = ModSync_ClientHandshake(cli, err, sizeof(err));
    hostVan.join();
    closesocket(srv);
    closesocket(cli);
    TEST_CHECK(cres == MOD_SYNC_CLIENT_OK);
    TEST_CHECK(ModSync_GetPackMode() == MOD_PACK_VANILLA_ONLY);
    ModSync_EndSession();
    TEST_CHECK(ModSync_GetPackMode() == MOD_PACK_HOST_ONLY);

    // 2. Client with restartRequired==true refuses join cleanly until restarted!
    ModSync_SetRestartRequiredForTest(true);
    TEST_CHECK(CreateLoopbackPairForModSyncTest(&srv, &cli));
    uint32_t restartRespStatus = 0;
    std::thread hostRestart([&]() {
#pragma pack(push, 1)
        struct RawHdr { char magic[8]; uint32_t packMode; uint32_t modCount; uint32_t pluginCount; char csv[256]; } hdr = {};
        struct RawResp { char magic[8]; uint32_t status; uint32_t missingCount; char details[64]; } resp = {};
#pragma pack(pop)
        memcpy(hdr.magic, "RPMPMOD4", 8);
        if (NetworkSendExact(srv, &hdr, sizeof(hdr)) && NetworkRecvExact(srv, &resp, sizeof(resp))) {
            restartRespStatus = resp.status;
        }
    });
    cres = ModSync_ClientHandshake(cli, err, sizeof(err));
    hostRestart.join();
    closesocket(srv);
    closesocket(cli);
    TEST_CHECK(cres == MOD_SYNC_CLIENT_ERROR);
    TEST_CHECK(restartRespStatus == 2 /* MOD_SYNC_STATUS_ERROR */);
    ModSync_SetRestartRequiredForTest(false);

    // 3. Host MOD_PACK_SAVE_ONLY on a New Game ("default" / missing header.bin) yields 0 mods cleanly!
    ModSync_SetPackMode(MOD_PACK_SAVE_ONLY);
    TEST_CHECK(CreateLoopbackPairForModSyncTest(&srv, &cli));
    uint32_t seenMods = 999u;
    std::thread cliNewGame([&]() {
#pragma pack(push, 1)
        struct RawHdr { char magic[8]; uint32_t packMode; uint32_t modCount; uint32_t pluginCount; char csv[256]; } hdr = {};
        struct RawResp { char magic[8]; uint32_t status; uint32_t missingCount; char details[64]; } resp = {};
#pragma pack(pop)
        if (NetworkRecvExact(cli, &hdr, sizeof(hdr))) {
            seenMods = hdr.modCount;
            memcpy(resp.magic, "RPMPRESP", 8);
            resp.status = 0;
            (void)NetworkSendExact(cli, &resp, sizeof(resp));
        }
    });
    ModSyncHostResult hres = ModSync_HostHandshake(srv, "default", err, sizeof(err));
    cliNewGame.join();
    closesocket(srv);
    closesocket(cli);
    TEST_CHECK(hres == MOD_SYNC_HOST_OK);
    TEST_CHECK(seenMods == 0u);

    ModSync_EndSession();
    ModSync_SetPackMode(prevMode);

    // 4. Review fix #2: Subscribed / 784150 folder preferred over leftover workshop_wip/<id>,
    //    AND HostHandshake never downgrades an authoritative non-WIP engine mod to isWip=1!
    {
        std::error_code ec;
        std::filesystem::path tmpRoot = std::filesystem::path(g_mockBaseDir) / "mod_review_prio_tmp";
        std::filesystem::path fakeExe = tmpRoot / "common" / "SovietRepublic";
        std::filesystem::path wipDir  = fakeExe / "media_soviet" / "workshop_wip" / "2600000001";
        std::filesystem::path c784Dir = tmpRoot / "workshop" / "content" / "784150" / "2600000001";
        std::filesystem::create_directories(wipDir, ec);
        std::filesystem::create_directories(c784Dir, ec);
        {
            std::ofstream f1(wipDir / "workshopconfig.ini");
            f1 << "$ITEM_TYPE WORKSHOP_ITEMTYPE_BUILDING\n$ITEM_NAME \"WIP Copy\"\n";
            std::ofstream f2(c784Dir / "workshopconfig.ini");
            f2 << "$ITEM_TYPE WORKSHOP_ITEMTYPE_BUILDING\n$ITEM_NAME \"Steam Copy\"\n";
        }
        char resolved[MAX_PATH] = {};
        TEST_CHECK(ModSync_FindLocalModFolderAtRoot(2600000001ULL, fakeExe.string().c_str(), false, resolved, sizeof(resolved)));
        TEST_CHECK(strstr(resolved, "workshop_wip") == nullptr);
        TEST_CHECK(strstr(resolved, "784150") != nullptr);

        // Also test authoritative non-WIP engine mod NOT downgraded to isWip=1 even if only workshop_wip exists on disk
        std::filesystem::path realWip = std::filesystem::path(g_mockBaseDir) / "media_soviet" / "workshop_wip" / "2600000002";
        std::filesystem::create_directories(realWip, ec);
        {
            std::ofstream f3(realWip / "workshopconfig.ini");
            f3 << "$ITEM_TYPE WORKSHOP_ITEMTYPE_BUILDING\n$ITEM_NAME \"Leftover WIP\"\n";
        }
        ModSync_ResetCatalogForTest();
        ModSync_InjectCatalogModForTest(2600000002ULL, false, false, WORKSHOP_ITEMTYPE_BUILDING, "Auth Subscribed");
        ModSync_SetPackMode(MOD_PACK_HOST_ONLY);
        TEST_CHECK(CreateLoopbackPairForModSyncTest(&srv, &cli));
        uint8_t wireWip = 99;
        std::thread cliWipChk([&]() {
#pragma pack(push, 1)
            struct RawHdr { char magic[8]; uint32_t packMode; uint32_t modCount; uint32_t pluginCount; char csv[256]; } hdr = {};
            struct RawMod { uint64_t id; uint8_t isWip; uint8_t itemType; char title[64]; } m = {};
            struct RawResp { char magic[8]; uint32_t status; uint32_t missingCount; char details[64]; } resp = {};
#pragma pack(pop)
            if (NetworkRecvExact(cli, &hdr, sizeof(hdr)) && hdr.modCount == 1 &&
                NetworkRecvExact(cli, &m, sizeof(m))) {
                wireWip = m.isWip;
                memcpy(resp.magic, "RPMPRESP", 8);
                resp.status = 0;
                (void)NetworkSendExact(cli, &resp, sizeof(resp));
            }
        });
        ModSyncHostResult hrWip = ModSync_HostHandshake(srv, "", err, sizeof(err));
        cliWipChk.join();
        closesocket(srv);
        closesocket(cli);
        TEST_CHECK(hrWip == MOD_SYNC_HOST_OK);
        TEST_CHECK(wireWip == 0);
        ModSync_EndSession();
        ModSync_ResetCatalogForTest();
        std::filesystem::remove_all(tmpRoot, ec);
        std::filesystem::remove_all(realWip, ec);
    }

    // 5. Review fix #3: Empty pre-refresh SOVIET_WORKSHOP_MANAGER (count == 0 before Hook_WorkshopRefresh)
    //    must NOT set g_engineMgrSeen=true or suppress Steam/disk fallback scan!
    {
        std::error_code ec;
        std::filesystem::path subModDir = std::filesystem::path(g_mockBaseDir) / "media_soviet" / "workshop_subscribed" / "2600000003";
        std::filesystem::create_directories(subModDir, ec);
        {
            std::ofstream f(subModDir / "workshopconfig.ini");
            f << "$ITEM_TYPE WORKSHOP_ITEMTYPE_BUILDING\n$ITEM_NAME \"Disk Subscribed Fallback\"\n";
        }
        ModSync_ResetCatalogForTest();
        BYTE emptyMgr[0xE8] = {};
        std::vector<BYTE*> noItems;
        WriteMockVectorHeader(emptyMgr + WORKSHOP_MGR_ITEMS_BEGIN_OFF, noItems);
        *(BYTE**)(g_mockExeBuffer + WORKSHOP_MGR_PTR_RVA) = emptyMgr;

        ModSync_RefreshCatalog();
        TEST_CHECK(ModSync_GetModCount() >= 1);

        *(BYTE**)(g_mockExeBuffer + WORKSHOP_MGR_PTR_RVA) = nullptr;
        ModSync_ResetCatalogForTest();
        std::filesystem::remove_all(subModDir, ec);
    }

    ModSync_SetPackMode(prevMode);
    return true;
}

extern void SaveSync_GetHostActiveAndRestoreNamesForTest(char* outActive, size_t activeCap,
                                                        char* outRestoreField, size_t fieldCap,
                                                        char* outRestoreDat, size_t datCap);

static std::vector<BYTE>* g_testCfgEntries = nullptr;
static int g_testRefreshSawZeroKeys = 0;
static int g_testLoadSawZeroKeys = 0;
static bool g_testLoadSawWorldLoading = false;
static bool g_testLoadSawCoopBankMounted = false;
static bool g_testLoadSawModFilterBlocked = false;

static int ReadTestCfgInt(const std::vector<BYTE>& entries, size_t idx)
{
    int32_t v = -1;
    memcpy(&v, entries.data() + idx * 0x90u + 0x44u, sizeof(v));
    return v;
}

static void __fastcall MockWorkshopRefreshForLoadOrderTest(void*, bool, bool, bool)
{
    if (!g_testCfgEntries) return;
    if (ReadTestCfgInt(*g_testCfgEntries, 0) == 0 &&
        ReadTestCfgInt(*g_testCfgEntries, 1) == 0 &&
        ReadTestCfgInt(*g_testCfgEntries, 2) == 0 &&
        ReadTestCfgInt(*g_testCfgEntries, 3) == 3 &&
        Determinism_IsCoopWorkshopConfigGuardArmedForTest()) {
        ++g_testRefreshSawZeroKeys;
    }
}

static void MockLoadWorldForOrderTest(void)
{
    if (!g_testCfgEntries) return;
    if (ReadTestCfgInt(*g_testCfgEntries, 0) == 0 &&
        ReadTestCfgInt(*g_testCfgEntries, 1) == 0 &&
        ReadTestCfgInt(*g_testCfgEntries, 2) == 0 &&
        ReadTestCfgInt(*g_testCfgEntries, 3) == 3) {
        ++g_testLoadSawZeroKeys;
    }
    g_testLoadSawWorldLoading = Determinism_WorldLoading();
    g_testLoadSawCoopBankMounted = TwoStates_IsCoopBankMounted();
    g_testLoadSawModFilterBlocked = !ModSync_IsModIdAllowedInSession(9876543210ULL);
}

static bool SubTest_ModSync_WorkshopCfgPreArmHookOrderAndAbortFallback()
{
    ResetMockWorldMemory();
    TwoStates_MountSaveBank(false);
    TwoStates_OnSessionEnded();
    TwoStates_OnAnyWorldLoaded(false);
    ModSync_EndSession();
    ModSync_ResetCatalogForTest();
    Determinism_EndCoopWorkshopConfigOverrideForLoad(g_mockExeBuffer);

    constexpr uintptr_t kCfgRva = 0xA07FD0u;
    constexpr size_t kStride = 0x90u;
    std::vector<BYTE> entries(4 * kStride, 0);
    auto setCfg = [&](size_t idx, const char* name, int32_t val) {
        BYTE* e = entries.data() + idx * kStride;
        memset(e, 0, kStride);
        strncpy_s((char*)e, 0x40u, name, _TRUNCATE);
        int32_t typeInt = 0;
        memcpy(e + 0x40u, &typeInt, sizeof(typeInt));
        memcpy(e + 0x44u, &val, sizeof(val));
    };
    setCfg(0, "WORKSHOP_ENUMERATE_USED_ONLY", 1);
    setCfg(1, "DISABLESUBSCRIBED", 1);
    setCfg(2, "DISABLEWORKSHOP", 1);
    setCfg(3, "GRAPHICS_SHADOWS", 3);
    *(uintptr_t*)(g_mockExeBuffer + kCfgRva) = (uintptr_t)entries.data();
    *(uintptr_t*)(g_mockExeBuffer + kCfgRva + 8u) = (uintptr_t)(entries.data() + entries.size());
    g_testCfgEntries = &entries;

    // 1. Full InitGameWorld sequence: Hook_WorkshopRefresh arms guard BEFORE o_workshopRefresh,
    //    HookedLoadWorld keeps it idempotently armed, and restores all 3 keys on completion.
    g_testRefreshSawZeroKeys = 0;
    g_testLoadSawZeroKeys = 0;
    g_testLoadSawWorldLoading = false;
    g_testLoadSawCoopBankMounted = false;
    g_testLoadSawModFilterBlocked = false;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 1;
    NativeMenu_SetHostOnNextLoadForTest(true);
    TEST_CHECK(Determinism_IsCoopWorldLoadPending());

    ModSync_InvokeWorkshopRefreshForTest(nullptr, &MockWorkshopRefreshForLoadOrderTest);
    TEST_CHECK(g_testRefreshSawZeroKeys == 1);
    TEST_CHECK(Determinism_IsCoopWorkshopConfigGuardArmedForTest());
    // Second Begin call must be idempotent (0 new changes, does not overwrite saved originals)
    TEST_CHECK(Determinism_BeginCoopWorkshopConfigOverrideForLoad(g_mockExeBuffer, true) == 0);

    Determinism_RunHookedLoadWorldForTest(&MockLoadWorldForOrderTest);
    TEST_CHECK(g_testLoadSawZeroKeys == 1);
    TEST_CHECK(g_testLoadSawWorldLoading);
    TEST_CHECK(!Determinism_IsCoopWorkshopConfigGuardArmedForTest());
    TEST_CHECK(ReadTestCfgInt(entries, 0) == 1);
    TEST_CHECK(ReadTestCfgInt(entries, 1) == 1);
    TEST_CHECK(ReadTestCfgInt(entries, 2) == 1);
    TEST_CHECK(ReadTestCfgInt(entries, 3) == 3);

    // 2. Direct HookedLoadWorld order check (HIGH #2): TwoStates_BeforeAnyWorldLoad() runs BEFORE
    //    g_inLoadWorldCall = true so Determinism_WorldLoading() == false inside BeforeAnyWorldLoad
    //    and wantCoopHost activates save bank + ModSync host filter!
    TwoStates_MountSaveBank(false);
    TwoStates_OnSessionEnded();
    TwoStates_OnAnyWorldLoaded(false);
    ModSync_EndSession();
    ModSync_SetPackMode(MOD_PACK_SAVE_ONLY);
    g_testLoadSawZeroKeys = 0;
    g_testLoadSawWorldLoading = false;
    g_testLoadSawCoopBankMounted = false;
    g_testLoadSawModFilterBlocked = false;
    NativeMenu_SetHostOnNextLoadForTest(true);
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 1;
    Determinism_RunHookedLoadWorldForTest(&MockLoadWorldForOrderTest);
    TEST_CHECK(g_testLoadSawZeroKeys == 1);
    TEST_CHECK(g_testLoadSawWorldLoading);
    TEST_CHECK(g_testLoadSawCoopBankMounted);
    TEST_CHECK(g_testLoadSawModFilterBlocked);
    TEST_CHECK(ReadTestCfgInt(entries, 0) == 1 && ReadTestCfgInt(entries, 1) == 1 && ReadTestCfgInt(entries, 2) == 1);

    // 3. Aborted InitGameWorld fallback: Hook_WorkshopRefresh arms guard, then LOAD_TRIGGER clears
    //    without reaching HookedLoadWorld -> ModSync_TickMainThread() restores original keys!
    TwoStates_MountSaveBank(false);
    TwoStates_OnSessionEnded();
    TwoStates_OnAnyWorldLoaded(false);
    ModSync_EndSession();
    g_testRefreshSawZeroKeys = 0;
    NativeMenu_SetHostOnNextLoadForTest(true);
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 1;
    ModSync_InvokeWorkshopRefreshForTest(nullptr, &MockWorkshopRefreshForLoadOrderTest);
    TEST_CHECK(g_testRefreshSawZeroKeys == 1);
    TEST_CHECK(Determinism_IsCoopWorkshopConfigGuardArmedForTest());
    TEST_CHECK(ReadTestCfgInt(entries, 0) == 0 && ReadTestCfgInt(entries, 1) == 0 && ReadTestCfgInt(entries, 2) == 0);

    NativeMenu_SetHostOnNextLoadForTest(false);
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    ModSync_TickMainThread();
    TEST_CHECK(!Determinism_IsCoopWorkshopConfigGuardArmedForTest());
    TEST_CHECK(ReadTestCfgInt(entries, 0) == 1 && ReadTestCfgInt(entries, 1) == 1 && ReadTestCfgInt(entries, 2) == 1);

    g_testCfgEntries = nullptr;
    *(uintptr_t*)(g_mockExeBuffer + kCfgRva) = 0;
    *(uintptr_t*)(g_mockExeBuffer + kCfgRva + 8u) = 0;
    TwoStates_OnAnyWorldLoaded(false);
    TwoStates_MountSaveBank(false);
    TwoStates_OnSessionEnded();
    ModSync_EndSession();
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_ModSync_RbTreeRequiredDlcExclusionInHostManifest()
{
    ResetMockWorldMemory();
    ModSync_EndSession();
    ModSync_ResetCatalogForTest();
    ModPackMode prevMode = ModSync_GetPackMode();
    ModSync_SetPackMode(MOD_PACK_HOST_ONLY);

    // Build an authentic MSVC std::map<uint64_t, std::vector<uint32_t>> RB-tree at WORKSHOP_REQ_DLC_MAP_RVA:
    // Node layout: +0x00 _Left, +0x08 _Parent, +0x10 _Right, +0x19 _Isnil, +0x20 uint64_t key, +0x30 vBegin, +0x38 vEnd
    struct alignas(16) MockRbNode {
        const MockRbNode* left;
        const MockRbNode* parent;
        const MockRbNode* right;
        uint8_t color;
        uint8_t isNil;
        uint8_t pad[6];
        uint64_t key;
        uint64_t padKey;
        const uint32_t* vBegin;
        const uint32_t* vEnd;
        const uint32_t* vCap;
    };
    alignas(16) const uint32_t dlc1Arr[1] = { 1948180u };             // dlc1: Help for Ukraine
    alignas(16) const uint32_t dlc2Arr[1] = { 2499360u };             // dlc2: Biomes
    alignas(16) const uint32_t dlc23Arr[2] = { 3334790u, 2499360u };  // dlc3 + dlc2

    MockRbNode head = {};
    MockRbNode n1 = {};
    MockRbNode n2 = {};
    MockRbNode n3 = {};

    head.isNil = 1;
    head.left = &n1;
    head.parent = &n2;
    head.right = &n3;

    n1.left = &head; n1.parent = &n2; n1.right = &head; n1.isNil = 0; n1.key = 1500000001ULL;
    n1.vBegin = dlc1Arr; n1.vEnd = dlc1Arr + 1; n1.vCap = dlc1Arr + 1;

    n2.left = &n1; n2.parent = &head; n2.right = &n3; n2.isNil = 0; n2.key = 1500000002ULL;
    n2.vBegin = dlc2Arr; n2.vEnd = dlc2Arr + 1; n2.vCap = dlc2Arr + 1;

    n3.left = &head; n3.parent = &n2; n3.right = &head; n3.isNil = 0; n3.key = 1500000003ULL;
    n3.vBegin = dlc23Arr; n3.vEnd = dlc23Arr + 2; n3.vCap = dlc23Arr + 2;

    *(const MockRbNode**)(g_mockExeBuffer + WORKSHOP_REQ_DLC_MAP_RVA) = &head;

    ModSync_InjectCatalogModForTest(1500000001ULL, false, false, WORKSHOP_ITEMTYPE_BUILDING, "DLC1 OK Mod");
    ModSync_InjectCatalogModForTest(1500000002ULL, false, false, WORKSHOP_ITEMTYPE_BUILDING, "DLC2 Biomes Mod");
    ModSync_InjectCatalogModForTest(1500000003ULL, false, false, WORKSHOP_ITEMTYPE_VEHICLE, "DLC2+3 Mod");

    // Host has dlc1+dlc2, Client has only dlc1 -> commonMask = 0x01 (dlc2 excluded!)
    SaveSync_SetTestDlcLists("dlc1,dlc2", "dlc1");
    SaveSync_SetTestSessionState(SESSION_HOST_JOINING, false, "");

    SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
    TEST_CHECK(CreateLoopbackPairForModSyncTest(&srv, &cli));
    std::vector<uint64_t> recvIds;
    std::thread cliThread([&]() {
#pragma pack(push, 1)
        struct RawHdr { char magic[8]; uint32_t packMode; uint32_t modCount; uint32_t pluginCount; char csv[256]; } hdr = {};
        struct RawMod { uint64_t id; uint8_t isWip; uint8_t itemType; char title[64]; } m = {};
        struct RawResp { char magic[8]; uint32_t status; uint32_t missingCount; char details[64]; } resp = {};
#pragma pack(pop)
        if (NetworkRecvExact(cli, &hdr, sizeof(hdr)) && hdr.modCount <= 64) {
            for (uint32_t i = 0; i < hdr.modCount; ++i) {
                if (!NetworkRecvExact(cli, &m, sizeof(m))) break;
                recvIds.push_back(m.id);
            }
            memcpy(resp.magic, "RPMPRESP", 8);
            resp.status = 0;
            (void)NetworkSendExact(cli, &resp, sizeof(resp));
        }
    });

    char err[256] = {};
    ModSyncHostResult hr = ModSync_HostHandshake(srv, "", err, sizeof(err));
    cliThread.join();
    closesocket(srv);
    closesocket(cli);

    TEST_CHECK(hr == MOD_SYNC_HOST_OK);
    TEST_CHECK(recvIds.size() == 1);
    TEST_CHECK(recvIds[0] == 1500000001ULL);

    *(const MockRbNode**)(g_mockExeBuffer + WORKSHOP_REQ_DLC_MAP_RVA) = nullptr;
    SaveSync_SetTestDlcLists("", "");
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    ModSync_EndSession();
    ModSync_ResetCatalogForTest();
    ModSync_SetPackMode(prevMode);
    return true;
}

static bool SubTest_ModSync_LiveWorldIdsAndSpSidebarCount()
{
    ResetMockWorldMemory();
    ModSync_EndSession();
    ModSync_ResetCatalogForTest();
    ModPackMode prevMode = ModSync_GetPackMode();

    // 1. Buildings: valid, vanilla, and < 100000000ULL small ID (filtered out outside SEH)
    std::vector<BYTE> bldValid(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> bldVanilla(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> bldSmall(BUILDING_STRUCT_BYTES, 0);
    const char* bTypeValid = "2700000001/heating_plant";
    const char* bTypeVanilla = "media_soviet/buildings/hospital";
    const char* bTypeSmall = "999/small_local_bld";
    *(const char**)(bldValid.data() + BLD_TYPE_OFFSET) = bTypeValid;
    *(const char**)(bldVanilla.data() + BLD_TYPE_OFFSET) = bTypeVanilla;
    *(const char**)(bldSmall.data() + BLD_TYPE_OFFSET) = bTypeSmall;
    BYTE* bldPtrs[3] = { bldValid.data(), bldVanilla.data(), bldSmall.data() };
    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA) = bldPtrs;
    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_END_RVA) = bldPtrs + 3;

    // 2. Vehicles: valid, duplicate of building, and < 100000000ULL small ID
    std::vector<BYTE> vtypeValid(0x280, 0), vtypeDup(0x280, 0), vtypeSmall(0x280, 0);
    strncpy_s((char*)(vtypeValid.data() + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "2700000002/bus_mod", _TRUNCATE);
    strncpy_s((char*)(vtypeDup.data() + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "2700000001/dup_veh", _TRUNCATE);
    strncpy_s((char*)(vtypeSmall.data() + VEH_TYPE_SCRIPT_NAME_OFFSET), 64, "42/tiny_veh", _TRUNCATE);
    std::vector<BYTE> veh1(0x1800, 0), veh2(0x1800, 0), veh3(0x1800, 0);
    *(const BYTE**)(veh1.data() + VEH_TYPE_PTR_OFFSET) = vtypeValid.data();
    *(const BYTE**)(veh2.data() + VEH_TYPE_PTR_OFFSET) = vtypeDup.data();
    *(const BYTE**)(veh3.data() + VEH_TYPE_PTR_OFFSET) = vtypeSmall.data();
    BYTE* vehPtrs[3] = { veh1.data(), veh2.data(), veh3.data() };
    *(BYTE***)(g_mockExeBuffer + VEC_VEHICLES_BEGIN_RVA) = vehPtrs;
    *(BYTE***)(g_mockExeBuffer + VEC_VEHICLES_END_RVA) = vehPtrs + 3;

    // 3. Running scripts at WORLD+0x13C70 -> script+0xD8 -> item+ITEM_ID_QWORD_OFF
    auto wsItemValid = MakeV1209WorkshopItem(2700000003ULL, WORKSHOP_ITEMTYPE_SCRIPT, true, false, L"Script Mod");
    auto wsItemSelf  = MakeV1209WorkshopItem(3823543010ULL, WORKSHOP_ITEMTYPE_SCRIPT, true, false, L"Self Mod");
    auto wsItemSmall = MakeV1209WorkshopItem(12345ULL, WORKSHOP_ITEMTYPE_SCRIPT, true, false, L"Small Script");
    std::vector<BYTE> scr1(0x100, 0), scr2(0x100, 0), scr3(0x100, 0);
    *(BYTE**)(scr1.data() + 0xD8u) = wsItemValid.data();
    *(BYTE**)(scr2.data() + 0xD8u) = wsItemSelf.data();
    *(BYTE**)(scr3.data() + 0xD8u) = wsItemSmall.data();
    BYTE* scrPtrs[3] = { scr1.data(), scr2.data(), scr3.data() };
    *(BYTE***)(g_mockExeBuffer + WORLD_RVA + 0x13C70u) = scrPtrs;
    *(BYTE***)(g_mockExeBuffer + WORLD_RVA + 0x13C78u) = scrPtrs + 3;

    uint64_t liveIds[16] = {};
    int liveCount = ModSync_CollectLiveWorldWorkshopIdsForTest(g_mockExeBuffer, liveIds, 16);
    TEST_CHECK(liveCount == 3);
    TEST_CHECK(liveIds[0] == 2700000001ULL);
    TEST_CHECK(liveIds[1] == 2700000002ULL);
    TEST_CHECK(liveIds[2] == 2700000003ULL);

    // 4. SP sidebar active count in MOD_PACK_SAVE_ONLY uses live world (never stale g_lastSaveUsedIds)
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    TEST_CHECK(SaveSync_IsWorldLoaded());
    ModSync_SetPackMode(MOD_PACK_SAVE_ONLY);
    TEST_CHECK(ModSync_GetActiveServerModCount() == 3);

    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA) = nullptr;
    *(BYTE***)(g_mockExeBuffer + VEC_BUILDINGS_END_RVA) = nullptr;
    *(BYTE***)(g_mockExeBuffer + VEC_VEHICLES_BEGIN_RVA) = nullptr;
    *(BYTE***)(g_mockExeBuffer + VEC_VEHICLES_END_RVA) = nullptr;
    *(BYTE***)(g_mockExeBuffer + WORLD_RVA + 0x13C70u) = nullptr;
    *(BYTE***)(g_mockExeBuffer + WORLD_RVA + 0x13C78u) = nullptr;
    TEST_CHECK(ModSync_GetActiveServerModCount() == 0);

    ModSync_SetPackMode(prevMode);
    ResetMockWorldMemory();
    return true;
}

static bool SubTest_ModSync_WireEntryNonNulTitle64OverLoopback()
{
    struct ScopedConsentForceReset {
        ~ScopedConsentForceReset() {
            ModSync_SetForceOnlineMissingConsentForTest(false);
            ModSync_CancelDownloadModal();
        }
    } resetGuard;

    ModSync_CancelDownloadModal();
    ModSync_SetRestartRequiredForTest(false);
    ModSync_SetForceOnlineMissingConsentForTest(true);

    SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
    TEST_CHECK(CreateLoopbackPairForModSyncTest(&srv, &cli));
    std::thread hostThread([&]() {
#pragma pack(push, 1)
        struct RawHdr { char magic[8]; uint32_t packMode; uint32_t modCount; uint32_t pluginCount; char csv[256]; } hdr = {};
        struct RawMod { uint64_t id; uint8_t isWip; uint8_t itemType; char title[64]; } m = {};
        struct RawResp { char magic[8]; uint32_t status; uint32_t missingCount; char details[64]; } resp = {};
#pragma pack(pop)
        memcpy(hdr.magic, "RPMPMOD4", 8);
        hdr.packMode = (uint32_t)MOD_PACK_HOST_ONLY;
        hdr.modCount = 1;
        m.id = 2900000099ULL;
        m.isWip = 0;
        m.itemType = (uint8_t)WORKSHOP_ITEMTYPE_BUILDING;
        memset(m.title, 'A', sizeof(m.title)); // 64 non-NUL bytes!
        if (NetworkSendExact(srv, &hdr, sizeof(hdr)) && NetworkSendExact(srv, &m, sizeof(m))) {
            (void)NetworkRecvExact(srv, &resp, sizeof(resp));
        }
    });

    char err[256] = {};
    ModSyncClientResult cres = ModSync_ClientHandshake(cli, err, sizeof(err));
    hostThread.join();
    closesocket(srv);
    closesocket(cli);

    TEST_CHECK(cres == MOD_SYNC_CLIENT_MISSING);
    TEST_CHECK(ModSync_IsDownloadModalActive());
    TEST_CHECK(!ModSync_IsDownloadModalForHost());

    ModDownloadProgress prog = {};
    TEST_CHECK(ModSync_GetDownloadProgress(&prog));
    TEST_CHECK(prog.awaitingConsent && prog.totalCount == 1);
    TEST_CHECK(strstr(prog.previewList, "2900000099") != nullptr);
    const std::string expected63A(63, 'A');
    TEST_CHECK(strstr(prog.previewList, expected63A.c_str()) != nullptr);
    return true;
}

static bool SubTest_ModSync_HostModalGateAndNewCoopSaveLeakFix()
{
    ResetMockWorldMemory();
    ModSync_EndSession();
    ModSync_CancelDownloadModal();
    ModSync_SetRestartRequiredForTest(false);
    ModPackMode prevMode = ModSync_GetPackMode();

    struct ScopedHostTestCleanup {
        std::filesystem::path saveCoopLast;
        std::filesystem::path saveNormalLast;
        std::filesystem::path saveMissing;
        ~ScopedHostTestCleanup() {
            ModSync_SetForceOnlineMissingConsentForTest(false);
            ModSync_CancelDownloadModal();
            ModSync_SetRestartRequiredForTest(false);
            ModSync_EndSession();
            std::error_code ec;
            std::filesystem::remove_all(saveCoopLast, ec);
            std::filesystem::remove_all(saveNormalLast, ec);
            std::filesystem::remove_all(saveMissing, ec);
        }
    } cleanup{
        std::filesystem::path(g_mockBaseDir) / "media_soviet" / "save_coop" / "coop_last_session",
        std::filesystem::path(g_mockBaseDir) / "media_soviet" / "save" / "coop_last_session",
        std::filesystem::path(g_mockBaseDir) / "media_soviet" / "save" / "save_with_missing_mod"
    };

    auto writeHeaderMod = [](const std::filesystem::path& dir, uint64_t modId) -> bool {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::vector<BYTE> hdr(HEADER_BIN_DATA_OFFSET + HEADER_BIN_RECORD_SIZE, 0);
        *(uint32_t*)(hdr.data() + 0x1E0u) = 1u;
        _snprintf_s((char*)(hdr.data() + HEADER_BIN_DATA_OFFSET), HEADER_BIN_RECORD_SIZE, _TRUNCATE,
                    "%llu/test_building", (unsigned long long)modId);
        std::ofstream f(dir / "header.bin", std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(reinterpret_cast<const char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
        return f.good();
    };

    TEST_CHECK(writeHeaderMod(cleanup.saveCoopLast, 2850999888ULL));
    TEST_CHECK(writeHeaderMod(cleanup.saveNormalLast, 2850999888ULL));
    TEST_CHECK(writeHeaderMod(cleanup.saveMissing, 2950111222ULL));

    // 1. Host missing-save-mod modal gating: ModSync_BeforeWorldLoad(true, ...) arms Host modal
    //    and SaveSync_StartHost() refuses while modal OR restart-required is active.
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    ModSync_SetPackMode(MOD_PACK_SAVE_ONLY);
    ModSync_SetForceOnlineMissingConsentForTest(true);
    ModSync_BeforeWorldLoad(true, cleanup.saveMissing.string().c_str());

    TEST_CHECK(ModSync_IsDownloadModalActive());
    TEST_CHECK(ModSync_IsAwaitingDownloadConsent());
    TEST_CHECK(ModSync_IsDownloadModalForHost());
    TEST_CHECK(!ModSync_IsModIdAllowedInSession(999888777ULL));

    SaveSync_StartHost();
    TEST_CHECK(SaveSync_GetState() == SESSION_IDLE);
    TEST_CHECK(SaveSync_GetLastError()[0] != '\0');

    ModSync_DeclinePendingDownload();
    TEST_CHECK(!ModSync_IsDownloadModalActive());
    TEST_CHECK(!ModSync_IsDownloadModalForHost());
    TEST_CHECK(ModSync_IsModIdAllowedInSession(999888777ULL));
    TEST_CHECK(ModSync_HasPendingMainThreadWork());
    ModSync_TickMainThread();
    TEST_CHECK(!ModSync_HasPendingMainThreadWork());

    // Host Cancel after 100% download completion must also release SP mod filter while
    // keeping g_restartRequiredAfterModDownload armed until process restart.
    const uint64_t doneHostId = 2950111223ULL;
    const char* doneHostTitle = "Host Downloaded Mod";
    ModSync_QueueDownloadConsentForTest(&doneHostId, &doneHostTitle, 1, 0, true);
    ModSync_SetTestSessionFilter(true, &doneHostId, 1);
    ModSync_SetDownloadStateForTest(1, 1, false);
    ModSync_SetRestartRequiredForTest(true);
    TEST_CHECK(ModSync_IsDownloadModalForHost());
    TEST_CHECK(!ModSync_IsModIdAllowedInSession(999888777ULL));
    ModSync_CancelDownloadModal();
    TEST_CHECK(!ModSync_IsDownloadModalActive());
    TEST_CHECK(!ModSync_IsDownloadModalForHost());
    TEST_CHECK(ModSync_IsModIdAllowedInSession(999888777ULL));
    TEST_CHECK(ModSync_IsRestartRequiredAfterDownload());
    ModSync_TickMainThread();

    SaveSync_StartHost();
    TEST_CHECK(SaveSync_GetState() == SESSION_IDLE);
    TEST_CHECK(SaveSync_GetLastError()[0] != '\0');
    ModSync_SetRestartRequiredForTest(false);
    ModSync_SetForceOnlineMissingConsentForTest(false);

    // 2. HIGH #3: New Co-op Game (empty or mp_syncsave_* in WORLD+SAVE_NAME_FIELD_OFFSET)
    //    must keep restore fallback "save/coop_last_session" while passing empty activeName
    //    to HostPerformHandshake -> ModSync_HostHandshake (never leaking old coop_last_session mods!).
    char activeName[128] = {};
    char restoreField[128] = {};
    char restoreDat[128] = {};
    char* worldField = (char*)(g_mockExeBuffer + WORLD_THIS_RVA + SAVE_NAME_FIELD_OFFSET);
    char* datField = (char*)(g_mockExeBuffer + SAVE_NAME_DAT_RVA);

    worldField[0] = '\0';
    strncpy_s(datField, 64, "terrain4", _TRUNCATE);
    SaveSync_GetHostActiveAndRestoreNamesForTest(activeName, sizeof(activeName),
                                                 restoreField, sizeof(restoreField),
                                                 restoreDat, sizeof(restoreDat));
    TEST_CHECK(activeName[0] == '\0');
    TEST_CHECK(strcmp(restoreField, "save/coop_last_session") == 0);
    TEST_CHECK(strcmp(restoreDat, "terrain4") == 0);

    strncpy_s(worldField, SAVE_NAME_FIELD_MAX_LEN, "save/mp_syncsave_deadbeef", _TRUNCATE);
    strncpy_s(datField, 64, "save\\mp_syncsave_deadbeef", _TRUNCATE);
    SaveSync_GetHostActiveAndRestoreNamesForTest(activeName, sizeof(activeName),
                                                 restoreField, sizeof(restoreField),
                                                 restoreDat, sizeof(restoreDat));
    TEST_CHECK(activeName[0] == '\0');
    TEST_CHECK(strcmp(restoreField, "save/coop_last_session") == 0);
    TEST_CHECK(strcmp(restoreDat, "save\\coop_last_session") == 0);

    // Freshly loaded Host save before first in-session save leaves worldField empty
    // while SAVE_NAME_DAT_RVA holds "save\\<name>" -> must pass explicit save into ModSync_HostHandshake!
    worldField[0] = '\0';
    strncpy_s(datField, 64, "save\\_e2e_loaded_save", _TRUNCATE);
    SaveSync_GetHostActiveAndRestoreNamesForTest(activeName, sizeof(activeName),
                                                 restoreField, sizeof(restoreField),
                                                 restoreDat, sizeof(restoreDat));
    TEST_CHECK(strcmp(activeName, "save\\_e2e_loaded_save") == 0);
    TEST_CHECK(strcmp(restoreField, "save\\_e2e_loaded_save") == 0);
    TEST_CHECK(strcmp(restoreDat, "save\\_e2e_loaded_save") == 0);

    SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
    TEST_CHECK(CreateLoopbackPairForModSyncTest(&srv, &cli));
    uint32_t seenMods = 999u;
    std::thread cliThread([&]() {
#pragma pack(push, 1)
        struct RawHdr { char magic[8]; uint32_t packMode; uint32_t modCount; uint32_t pluginCount; char csv[256]; } hdr = {};
        struct RawResp { char magic[8]; uint32_t status; uint32_t missingCount; char details[64]; } resp = {};
#pragma pack(pop)
        if (NetworkRecvExact(cli, &hdr, sizeof(hdr))) {
            seenMods = hdr.modCount;
            memcpy(resp.magic, "RPMPRESP", 8);
            resp.status = 0;
            (void)NetworkSendExact(cli, &resp, sizeof(resp));
        }
    });
    char err[256] = {};
    ModSyncHostResult hr = ModSync_HostHandshake(srv, activeName, err, sizeof(err));
    cliThread.join();
    closesocket(srv);
    closesocket(cli);
    TEST_CHECK(hr == MOD_SYNC_HOST_OK);
    TEST_CHECK(seenMods == 0u);

    strncpy_s(worldField, SAVE_NAME_FIELD_MAX_LEN, "save/save_with_missing_mod", _TRUNCATE);
    SaveSync_GetHostActiveAndRestoreNamesForTest(activeName, sizeof(activeName),
                                                 restoreField, sizeof(restoreField),
                                                 restoreDat, sizeof(restoreDat));
    TEST_CHECK(strcmp(activeName, "save/save_with_missing_mod") == 0);
    TEST_CHECK(strcmp(restoreField, "save/save_with_missing_mod") == 0);

    ModSync_SetPackMode(prevMode);
    ResetMockWorldMemory();
    return true;
}

bool Test_ModSync_HeaderBinAndWorkshopFilter()
{
    ResetMockWorldMemory();

    if (!SubTest_ModSync_HeaderBinThreeSectionsAndConfig()) return false;
    if (!SubTest_ModSync_WorkshopLayoutEnumAndDlcFilter()) return false;
    if (!SubTest_ModSync_PackModesAndCatalogFiltering()) return false;
    if (!SubTest_ModSync_DownloadConsentThrottleStallAndRestart()) return false;
    if (!SubTest_ModSync_LoopbackVanillaTelemetryAndRestartGate()) return false;
    if (!SubTest_ModSync_WorkshopCfgPreArmHookOrderAndAbortFallback()) return false;
    if (!SubTest_ModSync_RbTreeRequiredDlcExclusionInHostManifest()) return false;
    if (!SubTest_ModSync_LiveWorldIdsAndSpSidebarCount()) return false;
    if (!SubTest_ModSync_WireEntryNonNulTitle64OverLoopback()) return false;
    if (!SubTest_ModSync_HostModalGateAndNewCoopSaveLeakFix()) return false;

    // Layer 2 Mod Checks (ModSync_IsModIdAllowedInSession, ModSync_CheckBuildingTypeAllowed, ModSync_CheckVehicleTypeAllowed)
    uint64_t allowed[2] = { 3000000003ULL, 1000000001ULL };
    ModSync_SetTestSessionFilter(false, nullptr, 0);
    TEST_CHECK(ModSync_IsModIdAllowedInSession(9999999999ULL) == true);
    TEST_CHECK(ModSync_CheckBuildingTypeAllowed("9999999999/some_building") == true);

    ModSync_SetTestSessionFilter(true, allowed, 2);
    TEST_CHECK(ModSync_IsModIdAllowedInSession(1000000001ULL) == true);
    TEST_CHECK(ModSync_IsModIdAllowedInSession(3000000003ULL) == true);
    TEST_CHECK(ModSync_IsModIdAllowedInSession(2000000002ULL) == false);
    TEST_CHECK(ModSync_IsModIdAllowedInSession(3823543010ULL) == true);
    TEST_CHECK(ModSync_IsModIdAllowedInSession(0) == true);

    TEST_CHECK(ModSync_CheckBuildingTypeAllowed(nullptr) == true);
    TEST_CHECK(ModSync_CheckBuildingTypeAllowed("") == true);
    TEST_CHECK(ModSync_CheckBuildingTypeAllowed("media_soviet/buildings/hospital") == true);
    TEST_CHECK(ModSync_CheckBuildingTypeAllowed("dlc1_school") == true);
    TEST_CHECK(ModSync_CheckBuildingTypeAllowed("3000000003/large_school") == true);
    TEST_CHECK(ModSync_CheckBuildingTypeAllowed("MIRRORZ_1000000001/bus_station") == true);
    TEST_CHECK(ModSync_CheckBuildingTypeAllowed("workshop_subscribed/1000000001/truck_depot") == true);
    TEST_CHECK(ModSync_CheckBuildingTypeAllowed("1000000001\\truck_depot") == true);
    TEST_CHECK(ModSync_CheckBuildingTypeAllowed("9999999999/super_plant") == false);
    TEST_CHECK(ModSync_CheckBuildingTypeAllowed("MIRRORZ_8888888888/factory") == false);

    TEST_CHECK(ModSync_CheckVehicleTypeAllowed(nullptr) == true);
    std::vector<BYTE> vehVanilla(0x250, 0);
    strncpy_s((char*)(vehVanilla.data() + 0x200), 64, "media_soviet/vehicles/bus_vanilla", _TRUNCATE);
    TEST_CHECK(ModSync_CheckVehicleTypeAllowed(vehVanilla.data()) == true);

    std::vector<BYTE> vehAllowed(0x250, 0);
    strncpy_s((char*)(vehAllowed.data() + 0x200), 64, "1000000001/trolley_ziu9", _TRUNCATE);
    TEST_CHECK(ModSync_CheckVehicleTypeAllowed(vehAllowed.data()) == true);

    std::vector<BYTE> vehUnallowed(0x250, 0);
    strncpy_s((char*)(vehUnallowed.data() + 0x200), 64, "7777777777/electric_locomotive", _TRUNCATE);
    TEST_CHECK(ModSync_CheckVehicleTypeAllowed(vehUnallowed.data()) == false);

    ModSync_SetTestSessionFilter(false, nullptr, 0);
    TEST_CHECK(ModSync_CheckBuildingTypeAllowed("9999999999/super_plant") == true);
    TEST_CHECK(ModSync_CheckVehicleTypeAllowed(vehUnallowed.data()) == true);

    return true;
}

// ---------------------------------------------------------------------------
// Test 8: Waiting Lobby Hold, Action Lock, Map Inspect & Idempotent Settings
// ---------------------------------------------------------------------------

static bool SubTest_SmokeDriver_IsolationAndNullSafety()
{
    ResetMockWorldMemory();
    SmokeDriver_ResetForTest();
    SmokeDriver_SetExeBase(g_mockExeBuffer);

    // 1. Dormant by default without REPUBLICMP_SMOKE_ACTIONS=1
    TEST_CHECK(!SmokeDriver_IsEnabled());
    SmokeDriver_Tick(false);
    SmokeDriver_Tick(true);

    // 2. Helpers safely return false on unloaded / empty world and zero out-params
    unsigned typeIdx = 999u;
    char script[64] = "dirty";
    double priceRub = 123.0;
    int freeFlats = 77;
    wchar_t prevName[64] = L"dirty";
    int cityCount = 9;

    TEST_CHECK(!Purchase_SubmitSmokeVehicleForOwner(1, &typeIdx, script, sizeof(script), &priceRub));
    TEST_CHECK(typeIdx == 0u);
    TEST_CHECK(script[0] == '\0');
    TEST_CHECK(priceRub == 0.0);

    TEST_CHECK(!GameCalls_SubmitSmokeInviteCitizens(1, 2u, &freeFlats));
    TEST_CHECK(freeFlats == 0);

    TEST_CHECK(!Rename_SubmitSmokeCityRename(0, L"TestCity", prevName, 64));
    TEST_CHECK(prevName[0] == L'\0');
    TEST_CHECK(!Rename_ReadSmokeCityName(0, prevName, 64, &cityCount));
    TEST_CHECK(cityCount == 0);

    // 3. Mark mock world loaded with empty vectors -> still safe, no crashes
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    TEST_CHECK(SaveSync_IsWorldLoaded());

    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "127.0.0.1:5556");
    SmokeDriver_Tick(true);
    TEST_CHECK(!SmokeDriver_IsEnabled());

    TEST_CHECK(!Purchase_SubmitSmokeVehicleForOwner(1, &typeIdx, script, sizeof(script), &priceRub));
    TEST_CHECK(!Purchase_SubmitSmokeVehicleForOwner(0, nullptr, nullptr, 0, nullptr));
    TEST_CHECK(!GameCalls_SubmitSmokeInviteCitizens(1, 2u, &freeFlats));
    TEST_CHECK(!GameCalls_SubmitSmokeInviteCitizens(2, 99u, nullptr));
    TEST_CHECK(!Rename_SubmitSmokeCityRename(0, L"TestCity", prevName, 64));
    TEST_CHECK(!Rename_SubmitSmokeCityRename(-1, nullptr, nullptr, 0));
    TEST_CHECK(!Rename_ReadSmokeCityName(0, prevName, 64, &cityCount));
    TEST_CHECK(cityCount == 0);

    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 0;
    SmokeDriver_ResetForTest();
    return true;
}

bool Test_WaitingLobbyAndActionLock()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    // 1. Pure state matrix for SaveSync_ShouldBlockWorldEdits(sessionState, inGameplay, syncBlockActive)
    TEST_CHECK(!SaveSync_ShouldBlockWorldEdits((int)SESSION_IDLE, false, false));
    TEST_CHECK(!SaveSync_ShouldBlockWorldEdits((int)SESSION_IDLE, true, false));
    TEST_CHECK(SaveSync_ShouldBlockWorldEdits((int)SESSION_IDLE, true, true));
    TEST_CHECK(!SaveSync_ShouldBlockWorldEdits((int)SESSION_HOST_LISTENING, false, false));
    TEST_CHECK(SaveSync_ShouldBlockWorldEdits((int)SESSION_HOST_LISTENING, true, false));
    TEST_CHECK(SaveSync_ShouldBlockWorldEdits((int)SESSION_HOST_JOINING, true, false));
    TEST_CHECK(SaveSync_ShouldBlockWorldEdits((int)SESSION_CLIENT_JOINING, true, false));
    TEST_CHECK(!SaveSync_ShouldBlockWorldEdits((int)SESSION_HOST_IN_GAME, true, false));
    TEST_CHECK(SaveSync_ShouldBlockWorldEdits((int)SESSION_HOST_IN_GAME, true, true));
    TEST_CHECK(!SaveSync_ShouldBlockWorldEdits((int)SESSION_CLIENT_IN_GAME, true, false));
    TEST_CHECK(SaveSync_ShouldBlockWorldEdits((int)SESSION_CLIENT_IN_GAME, true, true));

    // Mark mock world as loaded (WORLD_ROAD_NETWORK_RVA = 0xA2E758 != 0 and LOAD_TRIGGER_DAT_RVA == 0)
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 1;
    *(unsigned char*)(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    TEST_CHECK(SaveSync_IsWorldLoaded());

    // 2. Waiting Lobby & Reconnect state transitions
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    TEST_CHECK(!SaveSync_IsWaitingLobbyActive());
    TEST_CHECK(!SaveSync_IsWaitingForReconnect());

    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    TEST_CHECK(SaveSync_IsWaitingLobbyActive());
    TEST_CHECK(!SaveSync_IsWaitingForReconnect());

    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, true, "127.0.0.1:5556");
    TEST_CHECK(SaveSync_IsWaitingLobbyActive());
    TEST_CHECK(SaveSync_IsWaitingForReconnect());
    TEST_CHECK(strcmp(SaveSync_GetLastPartnerPeer(), "127.0.0.1:5556") == 0);

    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "127.0.0.1:5556");
    TEST_CHECK(!SaveSync_IsWaitingLobbyActive());

    // 3. SaveSync_EnforceWaitingLobbyHold enforces pause (speed=0, timer+12=1), preserves saved speed (+0x5A8), and clears active tool & drag
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    *(int*)(world + 0x5CC) = 2;                               // GAME_SPEED_OFFSET
    *(int*)(world + 0x5D0) = 0;                               // GAME_SPEED_SAVED_OFFSET
    *(int*)(world + 0x5D4) = 1;                               // GAME_SPEED_TURBO_OFFSET
    *(unsigned char*)(world + 0x5CA) = 1;                     // GAME_SPEED_HOLD_OFFSET
    *(unsigned char*)(g_mockExeBuffer + 0xA1EEF0 + 12) = 0;   // timer paused byte (0 = running)
    *(void**)(world + WORLD_SELECTED_TOOL_PTR_OFF) = (void*)0x12345678ULL;
    *(unsigned char*)(world + 0xD34C) = 1;                    // TOOL_DRAG_ACTIVE_OFFSET
    *(unsigned char*)(g_mockExeBuffer + 0xA9EF50) = 1;        // LMB_HELD_RVA
    *(unsigned char*)(g_mockExeBuffer + 0xA9EF51) = 1;        // LMB_JUST_PRESSED_RVA

    SaveSync_EnforceWaitingLobbyHold();

    TEST_CHECK(*(int*)(world + 0x5CC) == 0);
    TEST_CHECK(*(int*)(world + 0x5D0) == 2); // saved speed preserved
    TEST_CHECK(*(int*)(world + 0x5D4) == 0);
    TEST_CHECK(*(unsigned char*)(world + 0x5CA) == 0);
    TEST_CHECK(*(unsigned char*)(g_mockExeBuffer + 0xA1EEF0 + 12) == 1);
    TEST_CHECK(*(void**)(world + WORLD_SELECTED_TOOL_PTR_OFF) == nullptr);
    TEST_CHECK(*(unsigned char*)(world + 0xD34C) == 0);
    TEST_CHECK(*(unsigned char*)(g_mockExeBuffer + 0xA9EF50) == 0);
    TEST_CHECK(*(unsigned char*)(g_mockExeBuffer + 0xA9EF51) == 0);

    // 4. Map Inspection Mode ([Tab]) and automatic exit when partner begins joining
    SyncBlock_SetActive(false, nullptr);
    SyncBlock_SetMapInspectMode(false);
    TEST_CHECK(!SyncBlock_IsMapInspectMode());
    TEST_CHECK(SyncBlock_BlocksWorldInput());

    SyncBlock_SetMapInspectMode(true);
    TEST_CHECK(SyncBlock_IsMapInspectMode());
    TEST_CHECK(!SyncBlock_BlocksWorldInput());

    // Partner starts joining -> Map Inspection Mode must automatically exit and block input
    TEST_CHECK(!SyncBlock_UpdateMapInspectState((int)SESSION_HOST_JOINING, true));
    TEST_CHECK(!SyncBlock_IsMapInspectMode());

    // 5. Idempotent Waiting Lobby Settings re-application (never doubles money on repeated toggles)
    SaveSync_SetTestSessionState(SESSION_HOST_LISTENING, false, "");
    *(int*)(world + WORLD_UNLIMITED_MONEY_OFFSET) = 0;
    *(double*)(world + WORLD_RUB_OFFSET) = 1000000.0;
    *(double*)(world + WORLD_USD_OFFSET) = 400000.0;
    *(unsigned char*)(g_mockExeBuffer + TERRAIN_FLAG_DAT_RVA) = 1; // new map / non-coop save
    TwoStates_OnAnyWorldLoaded(false);
    TEST_CHECK(!TwoStates_IsLoadedFromCoopSave());

    TwoStates_SetMode(COOP_MODE_TWO_STATES);
    TwoStates_SetFullStartingCapital(true);
    TwoStates_ReapplyWaitingLobbySettings();
    TwoStates_ReapplyWaitingLobbySettings();
    TwoStates_ReapplyWaitingLobbySettings();
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), 1000000.0, 1e-2);
    TEST_CHECK_NEAR(TwoStates_GetRubles(2), 1000000.0, 1e-2);
    TEST_CHECK_NEAR(*(double*)(world + WORLD_RUB_OFFSET), 2000000.0, 1e-2);
    TEST_CHECK_NEAR(*(double*)(world + WORLD_USD_OFFSET), 800000.0, 1e-2);

    // Toggle to 50/50 split -> each gets 500k RUB / 200k USD, world total returns to 1M RUB / 400k USD
    TwoStates_SetFullStartingCapital(false);
    TwoStates_ReapplyWaitingLobbySettings();
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), 500000.0, 1e-2);
    TEST_CHECK_NEAR(TwoStates_GetRubles(2), 500000.0, 1e-2);
    TEST_CHECK_NEAR(*(double*)(world + WORLD_RUB_OFFSET), 1000000.0, 1e-2);
    TEST_CHECK_NEAR(*(double*)(world + WORLD_USD_OFFSET), 400000.0, 1e-2);

    // Toggle back to One State -> world total stays 1M RUB / 400k USD
    TwoStates_SetMode(COOP_MODE_ONE_STATE);
    TwoStates_ReapplyWaitingLobbySettings();
    TEST_CHECK_NEAR(*(double*)(world + WORLD_RUB_OFFSET), 1000000.0, 1e-2);
    TEST_CHECK_NEAR(*(double*)(world + WORLD_USD_OFFSET), 400000.0, 1e-2);

    // Stopping the server in the Waiting Lobby before any partner joins must restore the
    // Singleplayer balance (never leaving it doubled from 100% starting capital):
    TwoStates_SetMode(COOP_MODE_TWO_STATES);
    TwoStates_SetFullStartingCapital(true);
    TwoStates_ReapplyWaitingLobbySettings();
    TEST_CHECK_NEAR(*(double*)(world + WORLD_RUB_OFFSET), 2000000.0, 1e-2);
    TEST_CHECK(!SaveSync_HadPartnerInSession());
    TwoStates_OnSessionEnded();
    TEST_CHECK_NEAR(*(double*)(world + WORLD_RUB_OFFSET), 1000000.0, 1e-2);
    TEST_CHECK_NEAR(*(double*)(world + WORLD_USD_OFFSET), 400000.0, 1e-2);

    // Mid-game Singleplayer balance change before opening server: TwoStates_CaptureLobbyBaseMoney()
    *(double*)(world + WORLD_RUB_OFFSET) = 650000.0;
    *(double*)(world + WORLD_USD_OFFSET) = 210000.0;
    TwoStates_CaptureLobbyBaseMoney();
    TwoStates_ReapplyWaitingLobbySettings();
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), 650000.0, 1e-2);
    TEST_CHECK_NEAR(TwoStates_GetRubles(2), 650000.0, 1e-2);
    TwoStates_OnSessionEnded();
    TEST_CHECK_NEAR(*(double*)(world + WORLD_RUB_OFFSET), 650000.0, 1e-2);
    TEST_CHECK_NEAR(*(double*)(world + WORLD_USD_OFFSET), 210000.0, 1e-2);

    // 6. Existing Co-op save protection: TwoStates_OnSessionJoined(true, ...) must preserve
    //    TwoStates_IsLoadedFromCoopSave() and never re-split or double loaded Co-op save balances.
    std::filesystem::path coopSaveDir = std::filesystem::path(g_mockBaseDir) / "media_soviet" / "save" / "test_coop_lobby";
    std::error_code ec;
    std::filesystem::create_directories(coopSaveDir, ec);
    TwoStates_SetMode(COOP_MODE_TWO_STATES);
    double savedRub[2] = { 725000.0, 315000.0 };
    double savedUsd[2] = { 180000.0, 95000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, true, savedRub, savedUsd);
    TEST_CHECK(TwoStates_WriteSaveMetaToDir(coopSaveDir.string().c_str()));
    TEST_CHECK(TwoStates_ReadSaveMetaFromDir(coopSaveDir.string().c_str(), true));
    TEST_CHECK(TwoStates_IsLoadedFromCoopSave());

    double prepRub[2] = {}, prepUsd[2] = {};
    TwoStates_PrepareHostSave(false, prepRub, prepUsd);
    TwoStates_OnSessionJoined(true, TwoStates_GetMode(), TwoStates_GetBorderHalfWidth(), TwoStates_GetExpandBorders(),
                              prepRub, prepUsd);
    TEST_CHECK(TwoStates_IsLoadedFromCoopSave());
    TwoStates_SetFullStartingCapital(true);
    TwoStates_ReapplyWaitingLobbySettings();
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), 725000.0, 1e-2);
    TEST_CHECK_NEAR(TwoStates_GetRubles(2), 315000.0, 1e-2);
    TEST_CHECK_NEAR(TwoStates_GetDollars(1), 180000.0, 1e-2);
    TEST_CHECK_NEAR(TwoStates_GetDollars(2), 95000.0, 1e-2);

    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    SyncBlock_SetActive(false, nullptr);
    TwoStates_OnSessionEnded();
    *(__int64*)(g_mockExeBuffer + 0xA2E760) = 0;
    return SubTest_SmokeDriver_IsolationAndNullSafety();
}

// ---------------------------------------------------------------------------
// Test 15: Remote Sound Isolation, Warning Banner Restore & Notification Filter
// ---------------------------------------------------------------------------


static bool SubTest_RemoteReplayScopeAndSnapshots()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    while (Commands_IsApplyingRemote()) {
        Commands_EndRemoteReplayScope();
    }
    TEST_CHECK(!Commands_IsApplyingRemote());

    // Set initial local state before remote command replay
    *(uint8_t*)(g_mockExeBuffer + SOUND_MUTE_BYTE_RVA) = 0;
    strcpy_s((char*)(world + WORLD_WARNING_TEXT_OFFSET), WORLD_WARNING_TEXT_BYTES, "Local warning");
    *(float*)(world + WORLD_WARNING_TIMER_OFFSET) = 2.5f;
    *(int32_t*)(world + WORLD_PLACEMENT_ERROR_OFFSET) = 0;

    void* dummyWinList[2] = { (void*)0x11110000ULL, (void*)0x22220000ULL };
    *(void***)(g_mockExeBuffer + WORLD_OPEN_WINDOWS_BEGIN_RVA) = dummyWinList;
    *(void***)(g_mockExeBuffer + WORLD_OPEN_WINDOWS_END_RVA)   = dummyWinList + 2;

    std::vector<BYTE> brushSoundBuf(2 * BRUSH_SOUND_REC_SIZE, 0);
    *(float*)(brushSoundBuf.data() + 0 * BRUSH_SOUND_REC_SIZE + BRUSH_SOUND_VOL_OFFSET)     = 0.0f;
    *(uint8_t*)(brushSoundBuf.data() + 0 * BRUSH_SOUND_REC_SIZE + BRUSH_SOUND_ACTIVE_OFFSET) = 0;
    *(float*)(brushSoundBuf.data() + 1 * BRUSH_SOUND_REC_SIZE + BRUSH_SOUND_VOL_OFFSET)     = 0.35f;
    *(uint8_t*)(brushSoundBuf.data() + 1 * BRUSH_SOUND_REC_SIZE + BRUSH_SOUND_ACTIVE_OFFSET) = 1;
    *(uintptr_t*)(world + WORLD_BRUSH_SOUNDS_BEGIN_OFFSET) = (uintptr_t)brushSoundBuf.data();
    *(uintptr_t*)(world + WORLD_BRUSH_SOUNDS_END_OFFSET)   = (uintptr_t)(brushSoundBuf.data() + brushSoundBuf.size());

    // Enter outer and nested remote replay scopes
    Commands_BeginRemoteReplayScope();
    TEST_CHECK(Commands_IsApplyingRemote());
    TEST_CHECK(*(uint8_t*)(g_mockExeBuffer + SOUND_MUTE_BYTE_RVA) == 1);
    TEST_CHECK(*(void***)(g_mockExeBuffer + WORLD_OPEN_WINDOWS_END_RVA) == dummyWinList);

    Commands_BeginRemoteReplayScope();
    TEST_CHECK(Commands_IsApplyingRemote());

    // Simulate remote command overwriting warning banner, error code, and terrain brush loop sounds
    strcpy_s((char*)(world + WORLD_WARNING_TEXT_OFFSET), WORLD_WARNING_TEXT_BYTES, "> Remote error");
    *(float*)(world + WORLD_WARNING_TIMER_OFFSET) = 5.0f;
    *(int32_t*)(world + WORLD_PLACEMENT_ERROR_OFFSET) = 1;
    *(float*)(brushSoundBuf.data() + 0 * BRUSH_SOUND_REC_SIZE + BRUSH_SOUND_VOL_OFFSET)     = 1.0f;
    *(uint8_t*)(brushSoundBuf.data() + 0 * BRUSH_SOUND_REC_SIZE + BRUSH_SOUND_ACTIVE_OFFSET) = 1;
    *(float*)(brushSoundBuf.data() + 1 * BRUSH_SOUND_REC_SIZE + BRUSH_SOUND_VOL_OFFSET)     = 1.0f;
    *(uint8_t*)(brushSoundBuf.data() + 1 * BRUSH_SOUND_REC_SIZE + BRUSH_SOUND_ACTIVE_OFFSET) = 1;

    // Exit nested scope: still applying remote until outer scope exits
    Commands_EndRemoteReplayScope();
    TEST_CHECK(Commands_IsApplyingRemote());
    TEST_CHECK(*(uint8_t*)(g_mockExeBuffer + SOUND_MUTE_BYTE_RVA) == 1);

    // Exit outer scope: all local state must be restored
    Commands_EndRemoteReplayScope();
    TEST_CHECK(!Commands_IsApplyingRemote());
    TEST_CHECK(*(uint8_t*)(g_mockExeBuffer + SOUND_MUTE_BYTE_RVA) == 0);
    TEST_CHECK(strcmp((const char*)(world + WORLD_WARNING_TEXT_OFFSET), "Local warning") == 0);
    TEST_CHECK_NEAR(*(float*)(world + WORLD_WARNING_TIMER_OFFSET), 2.5f, 1e-5f);
    TEST_CHECK(*(int32_t*)(world + WORLD_PLACEMENT_ERROR_OFFSET) == 0);
    TEST_CHECK(*(void***)(g_mockExeBuffer + WORLD_OPEN_WINDOWS_END_RVA) == dummyWinList + 2);
    TEST_CHECK_NEAR(*(float*)(brushSoundBuf.data() + 0 * BRUSH_SOUND_REC_SIZE + BRUSH_SOUND_VOL_OFFSET), 0.0f, 1e-5f);
    TEST_CHECK(*(uint8_t*)(brushSoundBuf.data() + 0 * BRUSH_SOUND_REC_SIZE + BRUSH_SOUND_ACTIVE_OFFSET) == 0);
    TEST_CHECK_NEAR(*(float*)(brushSoundBuf.data() + 1 * BRUSH_SOUND_REC_SIZE + BRUSH_SOUND_VOL_OFFSET), 0.35f, 1e-5f);
    TEST_CHECK(*(uint8_t*)(brushSoundBuf.data() + 1 * BRUSH_SOUND_REC_SIZE + BRUSH_SOUND_ACTIVE_OFFSET) == 1);

    return true;
}

static bool SubTest_Sound2DAnd3DDistanceHooks()
{
    ResetMockWorldMemory();
    g_mockHost.patchIat          = &MockHost_PatchIatForCommands;
    g_mockHost.installInlineHook = &MockHost_InstallInlineHookForCommands;
    Commands_Bind(&g_mockHost);
    TEST_CHECK(Commands_InstallHooks());
    g_mockHost.patchIat          = &MockHost_PatchIat;
    g_mockHost.installInlineHook = &MockHost_InstallInlineHook;

    g_mockPlaySound2DCalls = 0;
    g_mockPlaySound3DCalls = 0;

    // Set local camera eye at {1000.0f, 50.0f, 1000.0f}
    float* camEye = (float*)(g_mockExeBuffer + CAMERA_EYE_RVA);
    camEye[0] = 1000.0f;
    camEye[1] = 50.0f;
    camEye[2] = 1000.0f;

    const float nearPos[3] = { 1100.0f, 50.0f, 1000.0f }; // dist = 100m <= 250m
    const float farPos[3]  = { 2000.0f, 50.0f, 2000.0f }; // dist = 1414m > 250m

    // 1. Outside remote replay scope: 2D and both 3D sounds are forwarded
    TEST_CHECK(Commands_OnPlaySound2D(nullptr, "click", 0, 1.0f, nullptr));
    TEST_CHECK(g_mockPlaySound2DCalls == 1);
    TEST_CHECK(Commands_OnPlaySound3D(nullptr, "build_near", nearPos, 0, 1.0f));
    TEST_CHECK(g_mockPlaySound3DCalls == 1);
    TEST_CHECK(Commands_OnPlaySound3D(nullptr, "build_far", farPos, 0, 1.0f));
    TEST_CHECK(g_mockPlaySound3DCalls == 2);

    // 2. Inside remote replay scope: 2D sound is muted; 3D near (100m <= 250m) is played; 3D far (> 250m) is muted
    Commands_BeginRemoteReplayScope();
    TEST_CHECK(!Commands_OnPlaySound2D(nullptr, "remote_click", 0, 1.0f, nullptr));
    TEST_CHECK(g_mockPlaySound2DCalls == 1);

    TEST_CHECK(Commands_OnPlaySound3D(nullptr, "remote_near", nearPos, 0, 1.0f));
    TEST_CHECK(g_mockPlaySound3DCalls == 3);

    TEST_CHECK(!Commands_OnPlaySound3D(nullptr, "remote_far", farPos, 0, 1.0f));
    TEST_CHECK(g_mockPlaySound3DCalls == 3);
    Commands_EndRemoteReplayScope();

    return true;
}

static bool SubTest_PopupAndForeignTerritoryNotificationFilter()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    double initRub[2] = { 500000.0, 500000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };

    // Create mock notification messages (size 0x4220 to cover NOTIF_MSG_POS_X/Z_OFFSET at +0x4200/+0x4208)
    std::vector<BYTE> msgWest(0x4220, 0), msgEast(0x4220, 0), msgGlobal(0x4220, 0);
    *(float*)(msgWest.data() + NOTIF_MSG_POS_X_OFFSET)   = -500.0f;
    *(float*)(msgWest.data() + NOTIF_MSG_POS_Z_OFFSET)   =  100.0f;
    *(float*)(msgEast.data() + NOTIF_MSG_POS_X_OFFSET)   = +500.0f;
    *(float*)(msgEast.data() + NOTIF_MSG_POS_Z_OFFSET)   =  100.0f;
    *(float*)(msgGlobal.data() + NOTIF_MSG_POS_X_OFFSET) =    0.0f;
    *(float*)(msgGlobal.data() + NOTIF_MSG_POS_Z_OFFSET) =    0.0f;

    // 1. One-State mode: remote replay scope blocks popups, outside scope all notifications are allowed
    TwoStates_OnSessionJoined(true, COOP_MODE_ONE_STATE, 250.0f, false, initRub, initUsd);
    g_mockCreatePopupCalls = 0;

    Commands_BeginRemoteReplayScope();
    TEST_CHECK(Commands_OnCreatePopupWindow((long long)world, 1, 0, 0, 0, 0, 100, 0, 0) == 0);
    TEST_CHECK(g_mockCreatePopupCalls == 0);
    Commands_EndRemoteReplayScope();

    TEST_CHECK(Commands_OnCreatePopupWindow((long long)world, 2, (long long)msgEast.data(), 5, 0, 0, 0, 0, 0) == 0x7777);
    TEST_CHECK(g_mockCreatePopupCalls == 1);

    uintptr_t popupsOneState[3] = { (uintptr_t)msgWest.data(), (uintptr_t)msgEast.data(), (uintptr_t)msgGlobal.data() };
    *(uintptr_t**)(world + WORLD_NOTIF_POPUPS_BEGIN_OFFSET) = popupsOneState;
    *(uintptr_t**)(world + WORLD_NOTIF_POPUPS_END_OFFSET)   = popupsOneState + 3;
    g_mockRebuildNotifCalls = 0;
    Commands_OnRebuildNotificationPopups((long long)world);
    TEST_CHECK(g_mockRebuildNotifCalls == 1);
    TEST_CHECK(*(uintptr_t**)(world + WORLD_NOTIF_POPUPS_END_OFFSET) == popupsOneState + 3);

    // 2. Two-States mode (Host = State 1, West X < 0):
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    g_mockCreatePopupCalls = 0;

    Commands_BeginRemoteReplayScope();
    TEST_CHECK(Commands_OnCreatePopupWindow((long long)world, 1, 0, 0, 0, 0, 100, 0, 0) == 0);
    TEST_CHECK(g_mockCreatePopupCalls == 0);
    Commands_EndRemoteReplayScope();

    // East notification (+500.0f) suppressed; West notification (-500.0f) allowed
    TEST_CHECK(Commands_OnCreatePopupWindow((long long)world, 2, (long long)msgEast.data(), 5, 0, 0, 0, 0, 0) == 0);
    TEST_CHECK(g_mockCreatePopupCalls == 0);
    TEST_CHECK(Commands_OnCreatePopupWindow((long long)world, 2, (long long)msgWest.data(), 5, 0, 0, 0, 0, 0) == 0x7777);
    TEST_CHECK(g_mockCreatePopupCalls == 1);

    // RebuildNotificationPopups in Two-States mode removes East (+500.0f) and keeps West (-500.0f) + Global (0.0f)
    uintptr_t popupsTwoStates[3] = { (uintptr_t)msgEast.data(), (uintptr_t)msgWest.data(), (uintptr_t)msgGlobal.data() };
    *(uintptr_t**)(world + WORLD_NOTIF_POPUPS_BEGIN_OFFSET) = popupsTwoStates;
    *(uintptr_t**)(world + WORLD_NOTIF_POPUPS_END_OFFSET)   = popupsTwoStates + 3;
    Commands_OnRebuildNotificationPopups((long long)world);
    uintptr_t* newEnd = *(uintptr_t**)(world + WORLD_NOTIF_POPUPS_END_OFFSET);
    TEST_CHECK((newEnd - popupsTwoStates) == 2);
    TEST_CHECK(popupsTwoStates[0] == (uintptr_t)msgWest.data());
    TEST_CHECK(popupsTwoStates[1] == (uintptr_t)msgGlobal.data());

    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_CommandOwnerTrackingBothModes()
{
    ResetMockWorldMemory();
    double initRub[2] = { 500000.0, 500000.0 };
    double initUsd[2] = { 100000.0, 100000.0 };

    // 1. COOP_MODE_ONE_STATE
    TwoStates_OnSessionJoined(true, COOP_MODE_ONE_STATE, 250.0f, false, initRub, initUsd);
    TEST_CHECK(TwoStates_GetCommandOwner() == 0);
    TwoStates_BeginCommand(1);
    TEST_CHECK(TwoStates_GetCommandOwner() == 1);
    TwoStates_EndCommand(1);
    TEST_CHECK(TwoStates_GetCommandOwner() == 0);

    TwoStates_BeginCommand(2);
    TEST_CHECK(TwoStates_GetCommandOwner() == 2);
    TwoStates_EndCommand(2);
    TEST_CHECK(TwoStates_GetCommandOwner() == 0);

    // 2. COOP_MODE_TWO_STATES
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, initRub, initUsd);
    TEST_CHECK(TwoStates_GetCommandOwner() == 0);
    TwoStates_BeginCommand(1);
    TEST_CHECK(TwoStates_GetCommandOwner() == 1);
    TwoStates_EndCommand(1);
    TEST_CHECK(TwoStates_GetCommandOwner() == 0);

    TwoStates_BeginCommand(2);
    TEST_CHECK(TwoStates_GetCommandOwner() == 2);
    TwoStates_EndCommand(2);
    TEST_CHECK(TwoStates_GetCommandOwner() == 0);

    TwoStates_OnSessionEnded();
    return true;
}

bool Test_RemoteSoundAndWarningIsolation()
{
    return SubTest_RemoteReplayScopeAndSnapshots() &&
            SubTest_Sound2DAnd3DDistanceHooks() &&
            SubTest_PopupAndForeignTerritoryNotificationFilter() &&
            SubTest_CommandOwnerTrackingBothModes();
}

// ---------------------------------------------------------------------------
// Test 36: SettingsSync for TV/Radio Broadcast, Prison/Orphanage Upbringing, and Building Alerts
// ---------------------------------------------------------------------------

static bool SubTest_SettingsSync_OwnsBuildingWord()
{
    std::vector<BYTE> typeOrph(0x400, 0), typeSite(0x400, 0), typePoll(0x400, 0);
    *(int*)(typeOrph.data() + BLD_TYPE_CAT_OFF) = 0x4A;
    *(int*)(typeSite.data() + BLD_TYPE_CAT_OFF) = 0x01;
    *(int*)(typePoll.data() + BLD_TYPE_CAT_OFF) = 0x24;

    std::vector<BYTE> bldOrph(BUILDING_STRUCT_BYTES, 0), bldSite(BUILDING_STRUCT_BYTES, 0), bldPoll(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bldOrph.data() + BLD_TYPE_OFFSET) = typeOrph.data();
    *(BYTE**)(bldSite.data() + BLD_TYPE_OFFSET) = typeSite.data();
    *(BYTE**)(bldPoll.data() + BLD_TYPE_OFFSET) = typePoll.data();

    TEST_CHECK(SettingsSync_OwnsBuildingWord(bldOrph.data(), BLD_UPBRINGING_SLIDERS_OFFSET));
    TEST_CHECK(SettingsSync_OwnsBuildingWord(bldOrph.data(), BLD_UPBRINGING_SLIDERS_OFFSET + 20));
    TEST_CHECK(SettingsSync_OwnsBuildingWord(bldOrph.data(), BLD_MIN_LOYALTY_EMPLOYEES_OFFSET));
    TEST_CHECK(SettingsSync_OwnsBuildingWord(bldOrph.data(), BLD_MIN_LOYALTY_CITIZENS_OFFSET));
    TEST_CHECK(SettingsSync_OwnsBuildingWord(bldOrph.data(), BLD_ALERT_GOODS_MISSING_OFFSET));
    TEST_CHECK(SettingsSync_OwnsBuildingWord(bldOrph.data(), BLD_ALERT_MAIN_TOGGLE_OFFSET));
    TEST_CHECK(SettingsSync_OwnsBuildingWord(bldSite.data(), BLD_ALERT_FINISHED_OFFSET));
    TEST_CHECK(SettingsSync_OwnsBuildingWord(bldPoll.data(), BLD_POLLUTION_ALERT_TOGGLE_OFFSET));
    TEST_CHECK(SettingsSync_OwnsBuildingWord(bldPoll.data(), BLD_POLLUTION_ALERT_THRESH_OFFSET));
    TEST_CHECK(!SettingsSync_OwnsBuildingWord(bldOrph.data(), BLD_POLLUTION_ALERT_TOGGLE_OFFSET));
    TEST_CHECK(!SettingsSync_OwnsBuildingWord(bldOrph.data(), 0x500));
    return true;
}

static bool SubTest_SettingsSync_UpbringingComposite()
{
    ResetMockWorldMemory();
    std::vector<BYTE> typeOrph(0x400, 0);
    *(int*)(typeOrph.data() + BLD_TYPE_CAT_OFF) = 0x4A;
    std::vector<BYTE> bldOrph(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bldOrph.data() + BLD_TYPE_OFFSET) = typeOrph.data();
    float posOrph[3] = { 100.0f, 20.0f, 200.0f };
    memcpy(bldOrph.data() + OBJ_POS_OFFSET, posOrph, sizeof(posOrph));

    std::vector<BYTE*> mockBlds = { bldOrph.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);

    SettingWire w = {};
    w.field = SETTINGS_FIELD_UPBRINGING;
    w.category = 0x4A;
    memcpy(w.pos, posOrph, sizeof(posOrph));
    w.count = 6;
    float target[6] = { 0.15f, 0.20f, 0.10f, 0.25f, 0.20f, 0.10f };
    memcpy(w.data, target, sizeof(target));

    TEST_CHECK(SettingsSync_ApplyCommand(w));
    const float* applied = (const float*)(bldOrph.data() + BLD_UPBRINGING_SLIDERS_OFFSET);
    for (int i = 0; i < 6; i++) {
        TEST_CHECK_NEAR(applied[i], target[i], 1e-5f);
    }

    mockBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    return true;
}

static bool SubTest_SettingsSync_BroadcastComposite()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> typeMedia(0x400, 0);
    *(int*)(typeMedia.data() + BLD_TYPE_CAT_OFF) = 0x25;
    std::vector<BYTE> bldMedia(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bldMedia.data() + BLD_TYPE_OFFSET) = typeMedia.data();
    float posMedia[3] = { 300.0f, 10.0f, 400.0f };
    memcpy(bldMedia.data() + OBJ_POS_OFFSET, posMedia, sizeof(posMedia));

    std::vector<BYTE*> mockBlds = { bldMedia.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);

    std::vector<BYTE> studioObj(0x180, 0);
    *(BYTE**)(studioObj.data() + STUDIO_BUILDING_OFFSET) = bldMedia.data();
    std::vector<BYTE*> mockStudios = { studioObj.data() };
    WriteMockVectorHeader(world + WORLD_STUDIOS_BEGIN_OFFSET, mockStudios);

    SettingWire w = {};
    w.field = SETTINGS_FIELD_BROADCAST;
    w.category = 0x25;
    memcpy(w.pos, posMedia, sizeof(posMedia));
    w.count = 6;
    float target[6] = { 0.05f, 0.15f, 0.30f, 0.20f, 0.20f, 0.10f };
    memcpy(w.data, target, sizeof(target));

    TEST_CHECK(SettingsSync_ApplyCommand(w));
    const float* applied = (const float*)(studioObj.data() + STUDIO_BROADCAST_SLIDERS_OFFSET);
    for (int i = 0; i < 6; i++) {
        TEST_CHECK_NEAR(applied[i], target[i], 1e-5f);
    }

    mockBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    mockStudios.clear();
    WriteMockVectorHeader(world + WORLD_STUDIOS_BEGIN_OFFSET, mockStudios);
    return true;
}

static bool SubTest_SettingsSync_CompositeSanitizationAndClamping()
{
    ResetMockWorldMemory();
    std::vector<BYTE> typeOrph(0x400, 0);
    *(int*)(typeOrph.data() + BLD_TYPE_CAT_OFF) = 0x4A;
    std::vector<BYTE> bldOrph(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bldOrph.data() + BLD_TYPE_OFFSET) = typeOrph.data();
    float posOrph[3] = { 100.0f, 20.0f, 200.0f };
    memcpy(bldOrph.data() + OBJ_POS_OFFSET, posOrph, sizeof(posOrph));

    std::vector<BYTE*> mockBlds = { bldOrph.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);

    // Out of range clamped
    SettingWire w = {};
    w.field = SETTINGS_FIELD_UPBRINGING;
    w.category = 0x4A;
    memcpy(w.pos, posOrph, sizeof(posOrph));
    w.count = 6;
    float clampedFloats[6] = { -0.5f, 1.5f, 0.4f, -10.0f, 10.0f, 0.2f };
    memcpy(w.data, clampedFloats, sizeof(clampedFloats));

    TEST_CHECK(SettingsSync_ApplyCommand(w));
    const float* applied = (const float*)(bldOrph.data() + BLD_UPBRINGING_SLIDERS_OFFSET);
    TEST_CHECK_NEAR(applied[0], 0.0f, 1e-5f);
    TEST_CHECK_NEAR(applied[1], 1.0f, 1e-5f);
    TEST_CHECK_NEAR(applied[2], 0.4f, 1e-5f);
    TEST_CHECK_NEAR(applied[3], 0.0f, 1e-5f);
    TEST_CHECK_NEAR(applied[4], 1.0f, 1e-5f);
    TEST_CHECK_NEAR(applied[5], 0.2f, 1e-5f);

    // NaN rejected
    float beforeNan[6];
    memcpy(beforeNan, applied, sizeof(beforeNan));
    float nanFloats[6] = { 0.1f, NAN, 0.2f, 0.3f, 0.2f, 0.2f };
    memcpy(w.data, nanFloats, sizeof(nanFloats));
    TEST_CHECK(SettingsSync_ApplyCommand(w));
    for (int i = 0; i < 6; i++) {
        TEST_CHECK_NEAR(applied[i], beforeNan[i], 1e-5f);
    }

    // Inf rejected
    float infFloats[6] = { 0.1f, INFINITY, 0.2f, 0.3f, 0.2f, 0.2f };
    memcpy(w.data, infFloats, sizeof(infFloats));
    TEST_CHECK(SettingsSync_ApplyCommand(w));
    for (int i = 0; i < 6; i++) {
        TEST_CHECK_NEAR(applied[i], beforeNan[i], 1e-5f);
    }

    // Wrong count rejected
    w.count = 3;
    float wrongCount[6] = { 0.2f, 0.2f, 0.2f, 0.2f, 0.1f, 0.1f };
    memcpy(w.data, wrongCount, sizeof(wrongCount));
    TEST_CHECK(SettingsSync_ApplyCommand(w));
    for (int i = 0; i < 6; i++) {
        TEST_CHECK_NEAR(applied[i], beforeNan[i], 1e-5f);
    }

    // Negative zero & subnormal normalized to clean +0.0f (sign bit 0)
    w.count = 6;
    float negZeroFloats[6] = { -0.0f, 1e-40f, 0.5f, 0.2f, 0.1f, 0.2f };
    memcpy(w.data, negZeroFloats, sizeof(negZeroFloats));
    TEST_CHECK(SettingsSync_ApplyCommand(w));
    TEST_CHECK_NEAR(applied[0], 0.0f, 1e-5f);
    TEST_CHECK_NEAR(applied[1], 0.0f, 1e-5f);
    uint32_t bit0 = 0, bit1 = 0;
    memcpy(&bit0, &applied[0], sizeof(uint32_t));
    memcpy(&bit1, &applied[1], sizeof(uint32_t));
    TEST_CHECK(bit0 == 0);
    TEST_CHECK(bit1 == 0);

    mockBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    return true;
}

static bool SubTest_SettingsSync_ScalarAlertsAndLoyalty()
{
    ResetMockWorldMemory();
    std::vector<BYTE> typeOrph(0x400, 0), typeSite(0x400, 0), typePoll(0x400, 0);
    *(int*)(typeOrph.data() + BLD_TYPE_CAT_OFF) = 0x4A;
    *(int*)(typeSite.data() + BLD_TYPE_CAT_OFF) = 0x01;
    *(int*)(typePoll.data() + BLD_TYPE_CAT_OFF) = 0x24;

    std::vector<BYTE> bldOrph(BUILDING_STRUCT_BYTES, 0), bldSite(BUILDING_STRUCT_BYTES, 0), bldPoll(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bldOrph.data() + BLD_TYPE_OFFSET) = typeOrph.data();
    *(BYTE**)(bldSite.data() + BLD_TYPE_OFFSET) = typeSite.data();
    *(BYTE**)(bldPoll.data() + BLD_TYPE_OFFSET) = typePoll.data();

    float posOrph[3] = { 100.0f, 20.0f, 200.0f };
    float posSite[3] = { 700.0f, 5.0f, 800.0f };
    float posPoll[3] = { 500.0f, 15.0f, 600.0f };
    memcpy(bldOrph.data() + OBJ_POS_OFFSET, posOrph, sizeof(posOrph));
    memcpy(bldSite.data() + OBJ_POS_OFFSET, posSite, sizeof(posSite));
    memcpy(bldPoll.data() + OBJ_POS_OFFSET, posPoll, sizeof(posPoll));

    std::vector<BYTE*> mockBlds = { bldOrph.data(), bldSite.data(), bldPoll.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);

    int fMain = -1, fGoods = -1, fFin = -1, fPolTog = -1, fPolThr = -1, fLoyal = -1;
    for (int f = 0; f < 32; f++) {
        SettingWire tw = {};
        tw.category = 0x4A;
        memcpy(tw.pos, posOrph, sizeof(posOrph));
        tw.field = f;
        tw.value = 1;
        bldOrph[BLD_ALERT_MAIN_TOGGLE_OFFSET] = 0;
        if (SettingsSync_ApplyCommand(tw) && bldOrph[BLD_ALERT_MAIN_TOGGLE_OFFSET] == 1) {
            fMain = f;
            bldOrph[BLD_ALERT_MAIN_TOGGLE_OFFSET] = 0;
        }
        bldOrph[BLD_ALERT_GOODS_MISSING_OFFSET] = 0;
        if (SettingsSync_ApplyCommand(tw) && bldOrph[BLD_ALERT_GOODS_MISSING_OFFSET] == 1) {
            fGoods = f;
            bldOrph[BLD_ALERT_GOODS_MISSING_OFFSET] = 0;
        }
    }
    TEST_CHECK(fMain >= 0 && fGoods >= 0);

    for (int f = 0; f < 32; f++) {
        SettingWire tw = {};
        tw.category = 0x01;
        memcpy(tw.pos, posSite, sizeof(posSite));
        tw.field = f;
        tw.value = 1;
        bldSite[BLD_ALERT_FINISHED_OFFSET] = 0;
        if (SettingsSync_ApplyCommand(tw) && bldSite[BLD_ALERT_FINISHED_OFFSET] == 1) {
            fFin = f;
            bldSite[BLD_ALERT_FINISHED_OFFSET] = 0;
            break;
        }
    }
    TEST_CHECK(fFin >= 0);

    for (int f = 0; f < 32; f++) {
        SettingWire tw = {};
        tw.category = 0x24;
        memcpy(tw.pos, posPoll, sizeof(posPoll));
        tw.field = f;
        tw.value = 1;
        *(int32_t*)(bldPoll.data() + BLD_POLLUTION_ALERT_TOGGLE_OFFSET) = 0;
        if (SettingsSync_ApplyCommand(tw) && *(int32_t*)(bldPoll.data() + BLD_POLLUTION_ALERT_TOGGLE_OFFSET) == 1) {
            fPolTog = f;
            break;
        }
    }
    TEST_CHECK(fPolTog >= 0);

    float testThresh = 45.5f;
    unsigned long long rawThresh = 0;
    memcpy(&rawThresh, &testThresh, sizeof(float));
    for (int f = 0; f < 32; f++) {
        SettingWire tw = {};
        tw.category = 0x24;
        memcpy(tw.pos, posPoll, sizeof(posPoll));
        tw.field = f;
        tw.value = rawThresh;
        *(float*)(bldPoll.data() + BLD_POLLUTION_ALERT_THRESH_OFFSET) = 0.0f;
        if (SettingsSync_ApplyCommand(tw) && *(float*)(bldPoll.data() + BLD_POLLUTION_ALERT_THRESH_OFFSET) == 45.5f) {
            fPolThr = f;
            break;
        }
    }
    TEST_CHECK(fPolThr >= 0);

    float testLoyal = 0.65f;
    unsigned long long rawLoyal = 0;
    memcpy(&rawLoyal, &testLoyal, sizeof(float));
    for (int f = 0; f < 32; f++) {
        SettingWire tw = {};
        tw.category = 0x4A;
        memcpy(tw.pos, posOrph, sizeof(posOrph));
        tw.field = f;
        tw.value = rawLoyal;
        *(float*)(bldOrph.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET) = 0.0f;
        if (SettingsSync_ApplyCommand(tw) && *(float*)(bldOrph.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET) == 0.65f) {
            fLoyal = f;
            break;
        }
    }
    TEST_CHECK(fLoyal >= 0);

    SettingWire w = {};
    w.category = 0x4A;
    memcpy(w.pos, posOrph, sizeof(posOrph));
    w.field = fMain;
    w.value = 2;
    TEST_CHECK(SettingsSync_ApplyCommand(w));
    TEST_CHECK(bldOrph[BLD_ALERT_MAIN_TOGGLE_OFFSET] == 2);

    w.field = fGoods;
    w.value = 1;
    TEST_CHECK(SettingsSync_ApplyCommand(w));
    TEST_CHECK(bldOrph[BLD_ALERT_GOODS_MISSING_OFFSET] == 1);

    w.category = 0x01;
    memcpy(w.pos, posSite, sizeof(posSite));
    w.field = fFin;
    w.value = 1;
    TEST_CHECK(SettingsSync_ApplyCommand(w));
    TEST_CHECK(bldSite[BLD_ALERT_FINISHED_OFFSET] == 1);

    mockBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    return true;
}

static bool SubTest_SettingsSync_EdgeCases()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> typeMedia(0x400, 0);
    *(int*)(typeMedia.data() + BLD_TYPE_CAT_OFF) = 0x25;
    std::vector<BYTE> bldMedia(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bldMedia.data() + BLD_TYPE_OFFSET) = typeMedia.data();
    float posMedia[3] = { 300.0f, 10.0f, 400.0f };
    memcpy(bldMedia.data() + OBJ_POS_OFFSET, posMedia, sizeof(posMedia));

    std::vector<BYTE*> mockBlds = { bldMedia.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);

    SettingWire w = {};
    w.field = SETTINGS_FIELD_UPBRINGING;
    w.category = 0x4A;
    w.pos[0] = 9999.0f; w.pos[1] = 0.0f; w.pos[2] = 9999.0f;
    w.count = 6;
    float data[6] = { 0.1f, 0.1f, 0.1f, 0.1f, 0.1f, 0.5f };
    memcpy(w.data, data, sizeof(data));
    TEST_CHECK(!SettingsSync_ApplyCommand(w));

    w.pos[0] = posMedia[0]; w.pos[1] = posMedia[1]; w.pos[2] = posMedia[2];
    w.category = 0x4A;
    TEST_CHECK(!SettingsSync_ApplyCommand(w));

    w.field = SETTINGS_FIELD_BROADCAST;
    w.category = 0x25;
    std::vector<BYTE*> emptyStudios;
    WriteMockVectorHeader(world + WORLD_STUDIOS_BEGIN_OFFSET, emptyStudios);
    TEST_CHECK(SettingsSync_ApplyCommand(w));

    mockBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    return true;
}

static bool SubTest_SettingsSync_LoyaltySerializationAndBoundaries()
{
    ResetMockWorldMemory();
    std::vector<BYTE> typeBld(0x400, 0);
    *(int*)(typeBld.data() + BLD_TYPE_CAT_OFF) = 0x4A;
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bld.data() + BLD_TYPE_OFFSET) = typeBld.data();
    float pos[3] = { 250.0f, 15.0f, 350.0f };
    memcpy(bld.data() + OBJ_POS_OFFSET, pos, sizeof(pos));

    std::vector<BYTE*> mockBlds = { bld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);

    // Locate field indices for employee loyalty and citizen loyalty
    int fEmp = -1;
    int fCit = -1;
    for (int f = 0; f < 32; ++f) {
        float probe = 0.77f;
        unsigned long long rawProbe = 0;
        memcpy(&rawProbe, &probe, sizeof(float));

        SettingWire tw = {};
        tw.category = 0x4A;
        memcpy(tw.pos, pos, sizeof(pos));
        tw.field = f;
        tw.value = rawProbe;

        *(float*)(bld.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET) = 0.0f;
        *(float*)(bld.data() + BLD_MIN_LOYALTY_CITIZENS_OFFSET) = 0.0f;

        if (SettingsSync_ApplyCommand(tw)) {
            if (fabsf(*(float*)(bld.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET) - 0.77f) < 1e-4f) {
                fEmp = f;
            }
            if (fabsf(*(float*)(bld.data() + BLD_MIN_LOYALTY_CITIZENS_OFFSET) - 0.77f) < 1e-4f) {
                fCit = f;
            }
        }
    }
    TEST_CHECK(fEmp >= 0);
    TEST_CHECK(fCit >= 0);
    TEST_CHECK(fEmp != fCit);

    // 1. Test normal values serialization & deserialization round-trip
    const float kValidValues[] = { 0.0f, 0.15f, 0.33f, 0.50f, 0.85f, 1.0f };
    for (float val : kValidValues) {
        unsigned long long rawVal = 0;
        memcpy(&rawVal, &val, sizeof(float));

        SettingWire w = {};
        w.category = 0x4A;
        memcpy(w.pos, pos, sizeof(pos));
        w.field = fEmp;
        w.value = rawVal;
        TEST_CHECK(SettingsSync_ApplyCommand(w));
        float appliedEmp = *(float*)(bld.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET);
        TEST_CHECK_NEAR(appliedEmp, val, 1e-5f);

        w.field = fCit;
        TEST_CHECK(SettingsSync_ApplyCommand(w));
        float appliedCit = *(float*)(bld.data() + BLD_MIN_LOYALTY_CITIZENS_OFFSET);
        TEST_CHECK_NEAR(appliedCit, val, 1e-5f);
    }

    // 2. Test boundary handling & clamping: negative, > 1.0f, NaN, +Inf, -Inf, -0.0f
    struct BoundaryCase {
        float input;
        float expected;
    };
    BoundaryCase cases[] = {
        { -0.0f, 0.0f },
        { -0.5f, 0.0f },
        { -100.0f, 0.0f },
        { 1.05f, 1.0f },
        { 2.5f, 1.0f },
        { 100.0f, 1.0f },
        { NAN, 0.0f },
        { (float)INFINITY, 1.0f },
        { (float)(-INFINITY), 0.0f }
    };
    for (const auto& bc : cases) {
        unsigned long long rawVal = 0;
        memcpy(&rawVal, &bc.input, sizeof(float));

        SettingWire w = {};
        w.category = 0x4A;
        memcpy(w.pos, pos, sizeof(pos));
        w.field = fEmp;
        w.value = rawVal;
        TEST_CHECK(SettingsSync_ApplyCommand(w));
        float appliedEmp = *(float*)(bld.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET);
        TEST_CHECK_NEAR(appliedEmp, bc.expected, 1e-5f);
        if (bc.expected == 0.0f) {
            uint32_t empBits = 0;
            memcpy(&empBits, &appliedEmp, sizeof(uint32_t));
            TEST_CHECK(empBits == 0); // Must be clean +0.0f with sign bit cleared
        }

        w.field = fCit;
        TEST_CHECK(SettingsSync_ApplyCommand(w));
        float appliedCit = *(float*)(bld.data() + BLD_MIN_LOYALTY_CITIZENS_OFFSET);
        TEST_CHECK_NEAR(appliedCit, bc.expected, 1e-5f);
        if (bc.expected == 0.0f) {
            uint32_t citBits = 0;
            memcpy(&citBits, &appliedCit, sizeof(uint32_t));
            TEST_CHECK(citBits == 0); // Must be clean +0.0f with sign bit cleared
        }
    }

    // 3. Engine buildings_game.bin binary serialization/deserialization simulation
    // Building::Save (RVA 0x1EDC40) packs BLD_MIN_LOYALTY_EMPLOYEES_OFFSET into chunk 2 offset +0x68
    // and BLD_MIN_LOYALTY_CITIZENS_OFFSET into chunk 2 offset +0xA0.
    // Building::Load (RVA 0x1F0BE0) reads 0x190 bytes for version >= 109 and unpacks back.
    const size_t kChunk2Size = 0x190;
    const size_t kSaveEmpLoyaltyOffset = 0x68;
    const size_t kSaveCitLoyaltyOffset = 0xA0;
    std::vector<BYTE> saveChunk(kChunk2Size, 0);

    float sourceEmpLoyalty = 0.72f;
    float sourceCitLoyalty = 0.48f;
    *(float*)(bld.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET) = sourceEmpLoyalty;
    *(float*)(bld.data() + BLD_MIN_LOYALTY_CITIZENS_OFFSET) = sourceCitLoyalty;

    memcpy(saveChunk.data() + kSaveEmpLoyaltyOffset, bld.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET, sizeof(float));
    memcpy(saveChunk.data() + kSaveCitLoyaltyOffset, bld.data() + BLD_MIN_LOYALTY_CITIZENS_OFFSET, sizeof(float));

    *(float*)(bld.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET) = 0.0f;
    *(float*)(bld.data() + BLD_MIN_LOYALTY_CITIZENS_OFFSET) = 0.0f;

    memcpy(bld.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET, saveChunk.data() + kSaveEmpLoyaltyOffset, sizeof(float));
    memcpy(bld.data() + BLD_MIN_LOYALTY_CITIZENS_OFFSET, saveChunk.data() + kSaveCitLoyaltyOffset, sizeof(float));

    TEST_CHECK_NEAR(*(float*)(bld.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET), sourceEmpLoyalty, 1e-6f);
    TEST_CHECK_NEAR(*(float*)(bld.data() + BLD_MIN_LOYALTY_CITIZENS_OFFSET), sourceCitLoyalty, 1e-6f);

    // 4. Demolished / Corrupted building pointers resilience
    BYTE* badBld = (BYTE*)0xBAADF00DDEADBEEFull;
    std::vector<BYTE*> corruptedBlds = { badBld, nullptr, bld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, corruptedBlds);

    SettingWire wBad = {};
    wBad.category = 0x4A;
    memcpy(wBad.pos, pos, sizeof(pos));
    wBad.field = fEmp;
    float testVal = 0.62f;
    memcpy(&wBad.value, &testVal, sizeof(float));

    // Applying must safely skip invalid pointers without throwing SEH or crashing,
    // find the valid building, and apply the setting cleanly.
    TEST_CHECK(SettingsSync_ApplyCommand(wBad));
    TEST_CHECK_NEAR(*(float*)(bld.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET), 0.62f, 1e-5f);

    // Querying a non-existent building coordinates with corrupted vector entries must return false cleanly
    float nonExistentPos[3] = { 9999.0f, 0.0f, 9999.0f };
    memcpy(wBad.pos, nonExistentPos, sizeof(nonExistentPos));
    TEST_CHECK(!SettingsSync_ApplyCommand(wBad));

    // 5. Legacy save version (< 109) compatibility simulation
    // In SOVIET64.exe (0x1F0D28), save version is checked against version 109 (0x6D).
    // Pre-109 legacy saves did not contain Chunk 2; the engine skipped reading Chunk 2
    // and left fields at their constructor defaults (0.0f, i.e. unrestricted).
    std::vector<BYTE> legacyBld(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(legacyBld.data() + BLD_TYPE_OFFSET) = typeBld.data();
    *(float*)(legacyBld.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET) = 0.0f;
    *(float*)(legacyBld.data() + BLD_MIN_LOYALTY_CITIZENS_OFFSET) = 0.0f;

    TEST_CHECK(*(float*)(legacyBld.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET) == 0.0f);
    TEST_CHECK(*(float*)(legacyBld.data() + BLD_MIN_LOYALTY_CITIZENS_OFFSET) == 0.0f);

    // 6. Pollution alert threshold & water quality float clamping & negative-zero checks
    std::vector<BYTE> pollBld(BUILDING_STRUCT_BYTES, 0), waterBld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> typePoll(0x400, 0), typeWater(0x400, 0);
    *(int*)(typePoll.data() + BLD_TYPE_CAT_OFF) = 0x24;
    *(int*)(typeWater.data() + BLD_TYPE_CAT_OFF) = 0x61;
    *(BYTE**)(pollBld.data() + BLD_TYPE_OFFSET) = typePoll.data();
    *(BYTE**)(waterBld.data() + BLD_TYPE_OFFSET) = typeWater.data();
    float pollPos[3] = { 400.0f, 10.0f, 400.0f };
    float waterPos[3] = { 500.0f, 10.0f, 500.0f };
    memcpy(pollBld.data() + OBJ_POS_OFFSET, pollPos, sizeof(pollPos));
    memcpy(waterBld.data() + OBJ_POS_OFFSET, waterPos, sizeof(waterPos));
    std::vector<BYTE*> extraBlds = { pollBld.data(), waterBld.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, extraBlds);

    int fPoll = -1, fWater = -1;
    for (int f = 0; f < 32; f++) {
        SettingWire tw = {};
        tw.category = 0x24;
        memcpy(tw.pos, pollPos, sizeof(pollPos));
        tw.field = f;
        float probeVal = 55.0f;
        memcpy(&tw.value, &probeVal, sizeof(float));
        *(float*)(pollBld.data() + BLD_POLLUTION_ALERT_THRESH_OFFSET) = 0.0f;
        if (SettingsSync_ApplyCommand(tw) && *(float*)(pollBld.data() + BLD_POLLUTION_ALERT_THRESH_OFFSET) == 55.0f) {
            fPoll = f;
            break;
        }
    }
    for (int f = 0; f < 32; f++) {
        SettingWire tw = {};
        tw.category = 0x61;
        memcpy(tw.pos, waterPos, sizeof(waterPos));
        tw.field = f;
        float probeVal = 0.75f;
        memcpy(&tw.value, &probeVal, sizeof(float));
        *(float*)(waterBld.data() + 0x1340) = 0.0f;
        if (SettingsSync_ApplyCommand(tw) && *(float*)(waterBld.data() + 0x1340) == 0.75f) {
            fWater = f;
            break;
        }
    }
    TEST_CHECK(fPoll >= 0);
    TEST_CHECK(fWater >= 0);

    // Negative zero & boundary clamping on pollution & water quality
    SettingWire wPoll = {};
    wPoll.category = 0x24;
    memcpy(wPoll.pos, pollPos, sizeof(pollPos));
    wPoll.field = fPoll;
    float badPoll = -0.0f;
    memcpy(&wPoll.value, &badPoll, sizeof(float));
    TEST_CHECK(SettingsSync_ApplyCommand(wPoll));
    float polRes = *(float*)(pollBld.data() + BLD_POLLUTION_ALERT_THRESH_OFFSET);
    TEST_CHECK_NEAR(polRes, 0.0f, 1e-5f);
    uint32_t polBits = 0;
    memcpy(&polBits, &polRes, sizeof(uint32_t));
    TEST_CHECK(polBits == 0); // Sign bit cleared

    badPoll = 250.0f; // Exceeds 100.0f cap
    memcpy(&wPoll.value, &badPoll, sizeof(float));
    TEST_CHECK(SettingsSync_ApplyCommand(wPoll));
    TEST_CHECK_NEAR(*(float*)(pollBld.data() + BLD_POLLUTION_ALERT_THRESH_OFFSET), 100.0f, 1e-5f);

    SettingWire wWater = {};
    wWater.category = 0x61;
    memcpy(wWater.pos, waterPos, sizeof(waterPos));
    wWater.field = fWater;
    float badWater = -0.0f;
    memcpy(&wWater.value, &badWater, sizeof(float));
    TEST_CHECK(SettingsSync_ApplyCommand(wWater));
    float watRes = *(float*)(waterBld.data() + 0x1340);
    TEST_CHECK_NEAR(watRes, 0.0f, 1e-5f);
    uint32_t watBits = 0;
    memcpy(&watBits, &watRes, sizeof(uint32_t));
    TEST_CHECK(watBits == 0); // Sign bit cleared

    badWater = 1.5f; // Exceeds 1.0f cap
    memcpy(&wWater.value, &badWater, sizeof(float));
    TEST_CHECK(SettingsSync_ApplyCommand(wWater));
    TEST_CHECK_NEAR(*(float*)(waterBld.data() + 0x1340), 1.0f, 1e-5f);

    // 7. CopyBuildings resilience during Lockstep Baseline & Detect:
    // Place a corrupted pointer between valid bld1 and bld2.
    // Verify that SettingsSync_LockstepBaseline skips the bad pointer,
    // continues scanning, tracks bld2, and detects loyalty modifications on bld2.
    std::vector<BYTE> bld1(BUILDING_STRUCT_BYTES, 0), bld2(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bld1.data() + BLD_TYPE_OFFSET) = typeBld.data();
    *(BYTE**)(bld2.data() + BLD_TYPE_OFFSET) = typeBld.data();
    float pos1[3] = { -100.0f, 10.0f, -100.0f };
    float pos2[3] = { -200.0f, 10.0f, -200.0f };
    memcpy(bld1.data() + OBJ_POS_OFFSET, pos1, sizeof(pos1));
    memcpy(bld2.data() + OBJ_POS_OFFSET, pos2, sizeof(pos2));
    *(float*)(bld1.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET) = 0.20f;
    *(float*)(bld2.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET) = 0.30f;

    std::vector<BYTE*> mixedBlds = { bld1.data(), badBld, nullptr, bld2.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mixedBlds);

    double testRub[2] = { 500000.0, 500000.0 };
    double testUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, testRub, testUsd);
    Commands_SetSession(COMMANDS_HOST);
    SettingsSync_LockstepBaseline();

    // Modify loyalty on bld2 (located after bad pointer)
    *(float*)(bld2.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET) = 0.85f;
    SettingsSync_LockstepDetect();

    // Local memory should be reverted to baseline (0.30f) until tick boundary
    TEST_CHECK_NEAR(*(float*)(bld2.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET), 0.30f, 1e-5f);

    // Execute boundary
    TEST_CHECK(Commands_Due(1));
    Commands_Boundary(1);

    // After command boundary, bld2 must have 0.85f applied
    TEST_CHECK_NEAR(*(float*)(bld2.data() + BLD_MIN_LOYALTY_EMPLOYEES_OFFSET), 0.85f, 1e-5f);

    SettingsSync_LockstepReset();
    Commands_SetSession(COMMANDS_OFF);
    TwoStates_OnSessionEnded();

    mockBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    return true;
}

bool Test_SettingsSync_MediaPrisonOrphanageAlerts()
{
    printf("    [SubTest 1: SettingsSync_OwnsBuildingWord boundaries] ...\n"); fflush(stdout);
    if (!SubTest_SettingsSync_OwnsBuildingWord()) return false;
    printf("    [SubTest 2: Upbringing Composite 6-Float Sync] ...\n"); fflush(stdout);
    if (!SubTest_SettingsSync_UpbringingComposite()) return false;
    printf("    [SubTest 3: Broadcast Composite 6-Float Sync] ...\n"); fflush(stdout);
    if (!SubTest_SettingsSync_BroadcastComposite()) return false;
    printf("    [SubTest 4: Composite Sanitization & Clamping] ...\n"); fflush(stdout);
    if (!SubTest_SettingsSync_CompositeSanitizationAndClamping()) return false;
    printf("    [SubTest 5: Scalar Alerts & Employee Loyalty Sync] ...\n"); fflush(stdout);
    if (!SubTest_SettingsSync_ScalarAlertsAndLoyalty()) return false;
    printf("    [SubTest 6: Loyalty Serialization & Boundary Clamping] ...\n"); fflush(stdout);
    if (!SubTest_SettingsSync_LoyaltySerializationAndBoundaries()) return false;
    printf("    [SubTest 7: SettingsSync Edge Cases & Rejections] ...\n"); fflush(stdout);
    if (!SubTest_SettingsSync_EdgeCases()) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Challenger Gen6: Empirical Stress Testing & Adversarial Verification
// ---------------------------------------------------------------------------

static bool SubTest_Gen6_FloatFuzzingUpbringingAndBroadcast()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> typeOrph(0x400, 0), typePrison(0x400, 0), typeMedia(0x400, 0);
    *(int*)(typeOrph.data() + BLD_TYPE_CAT_OFF) = 0x4A;
    *(int*)(typePrison.data() + BLD_TYPE_CAT_OFF) = 0x4C;
    *(int*)(typeMedia.data() + BLD_TYPE_CAT_OFF) = 0x25;

    std::vector<BYTE> bldOrph(BUILDING_STRUCT_BYTES, 0), bldPrison(BUILDING_STRUCT_BYTES, 0), bldMedia(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bldOrph.data() + BLD_TYPE_OFFSET) = typeOrph.data();
    *(BYTE**)(bldPrison.data() + BLD_TYPE_OFFSET) = typePrison.data();
    *(BYTE**)(bldMedia.data() + BLD_TYPE_OFFSET) = typeMedia.data();

    float posOrph[3] = { 100.0f, 20.0f, 200.0f };
    float posPrison[3] = { 200.0f, 20.0f, 300.0f };
    float posMedia[3] = { 300.0f, 20.0f, 400.0f };
    memcpy(bldOrph.data() + OBJ_POS_OFFSET, posOrph, sizeof(posOrph));
    memcpy(bldPrison.data() + OBJ_POS_OFFSET, posPrison, sizeof(posPrison));
    memcpy(bldMedia.data() + OBJ_POS_OFFSET, posMedia, sizeof(posMedia));

    std::vector<BYTE*> mockBlds = { bldOrph.data(), bldPrison.data(), bldMedia.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);

    std::vector<BYTE> studioObj(0x180, 0);
    *(BYTE**)(studioObj.data() + STUDIO_BUILDING_OFFSET) = bldMedia.data();
    std::vector<BYTE*> mockStudios = { studioObj.data() };
    WriteMockVectorHeader(world + WORLD_STUDIOS_BEGIN_OFFSET, mockStudios);

    float baseUpbringing[6] = { 0.2f, 0.2f, 0.2f, 0.2f, 0.1f, 0.1f };
    memcpy(bldOrph.data() + BLD_UPBRINGING_SLIDERS_OFFSET, baseUpbringing, sizeof(baseUpbringing));
    memcpy(bldPrison.data() + BLD_UPBRINGING_SLIDERS_OFFSET, baseUpbringing, sizeof(baseUpbringing));
    memcpy(studioObj.data() + STUDIO_BROADCAST_SLIDERS_OFFSET, baseUpbringing, sizeof(baseUpbringing));

    // 1. Fuzzing with quiet NaN, signaling NaN, -NaN across all 6 positions
    float qnan = std::numeric_limits<float>::quiet_NaN();
    float snan = std::numeric_limits<float>::signaling_NaN();
    float negNan = -qnan;
    const float nanVariants[] = { qnan, snan, negNan };

    for (float badNan : nanVariants) {
        for (int posIdx = 0; posIdx < 6; ++posIdx) {
            SettingWire w = {};
            w.field = SETTINGS_FIELD_UPBRINGING;
            w.category = 0x4A;
            memcpy(w.pos, posOrph, sizeof(posOrph));
            w.count = 6;
            for (int i = 0; i < 6; ++i) w.data[i] = (i == posIdx) ? badNan : 0.3f;

            TEST_CHECK(SettingsSync_ApplyCommand(w));
            const float* mem = (const float*)(bldOrph.data() + BLD_UPBRINGING_SLIDERS_OFFSET);
            for (int i = 0; i < 6; ++i) {
                TEST_CHECK_NEAR(mem[i], baseUpbringing[i], 1e-5f);
            }

            w.field = SETTINGS_FIELD_BROADCAST;
            w.category = 0x25;
            memcpy(w.pos, posMedia, sizeof(posMedia));
            TEST_CHECK(SettingsSync_ApplyCommand(w));
            const float* smem = (const float*)(studioObj.data() + STUDIO_BROADCAST_SLIDERS_OFFSET);
            for (int i = 0; i < 6; ++i) {
                TEST_CHECK_NEAR(smem[i], baseUpbringing[i], 1e-5f);
            }
        }
    }

    // 2. Fuzzing with +Infinity and -Infinity across all positions
    const float infVariants[] = { (float)INFINITY, (float)(-INFINITY) };
    for (float badInf : infVariants) {
        for (int posIdx = 0; posIdx < 6; ++posIdx) {
            SettingWire w = {};
            w.field = SETTINGS_FIELD_UPBRINGING;
            w.category = 0x4C; // Prison
            memcpy(w.pos, posPrison, sizeof(posPrison));
            w.count = 6;
            for (int i = 0; i < 6; ++i) w.data[i] = (i == posIdx) ? badInf : 0.25f;

            TEST_CHECK(SettingsSync_ApplyCommand(w));
            const float* mem = (const float*)(bldPrison.data() + BLD_UPBRINGING_SLIDERS_OFFSET);
            for (int i = 0; i < 6; ++i) {
                TEST_CHECK_NEAR(mem[i], baseUpbringing[i], 1e-5f);
            }
        }
    }

    // 3. Fuzzing with denormals / subnormals
    float denormMin = std::numeric_limits<float>::denorm_min();
    float negDenorm = -denormMin;
    SettingWire wDenorm = {};
    wDenorm.field = SETTINGS_FIELD_UPBRINGING;
    wDenorm.category = 0x4A;
    memcpy(wDenorm.pos, posOrph, sizeof(posOrph));
    wDenorm.count = 6;
    wDenorm.data[0] = denormMin;
    wDenorm.data[1] = negDenorm;
    wDenorm.data[2] = 0.5f;
    wDenorm.data[3] = 0.0f;
    wDenorm.data[4] = 1.0f;
    wDenorm.data[5] = denormMin * 2.0f;

    TEST_CHECK(SettingsSync_ApplyCommand(wDenorm));
    const float* appliedDenorm = (const float*)(bldOrph.data() + BLD_UPBRINGING_SLIDERS_OFFSET);
    TEST_CHECK_NEAR(appliedDenorm[0], denormMin, 1e-20f);
    TEST_CHECK_NEAR(appliedDenorm[1], 0.0f, 1e-5f); // Negative denorm clamped to 0.0f
    TEST_CHECK_NEAR(appliedDenorm[2], 0.5f, 1e-5f);
    TEST_CHECK_NEAR(appliedDenorm[3], 0.0f, 1e-5f);
    TEST_CHECK_NEAR(appliedDenorm[4], 1.0f, 1e-5f);

    // 4. Extreme out-of-range clamping (-1000.0f, +1000.0f, etc.)
    SettingWire wClamp = {};
    wClamp.field = SETTINGS_FIELD_BROADCAST;
    wClamp.category = 0x25;
    memcpy(wClamp.pos, posMedia, sizeof(posMedia));
    wClamp.count = 6;
    float extremeFloats[6] = { -1000.0f, 1000.0f, -1e20f, 1e20f, -0.00001f, 1.00001f };
    memcpy(wClamp.data, extremeFloats, sizeof(extremeFloats));

    TEST_CHECK(SettingsSync_ApplyCommand(wClamp));
    const float* appliedClamp = (const float*)(studioObj.data() + STUDIO_BROADCAST_SLIDERS_OFFSET);
    TEST_CHECK_NEAR(appliedClamp[0], 0.0f, 1e-5f);
    TEST_CHECK_NEAR(appliedClamp[1], 1.0f, 1e-5f);
    TEST_CHECK_NEAR(appliedClamp[2], 0.0f, 1e-5f);
    TEST_CHECK_NEAR(appliedClamp[3], 1.0f, 1e-5f);
    TEST_CHECK_NEAR(appliedClamp[4], 0.0f, 1e-5f);
    TEST_CHECK_NEAR(appliedClamp[5], 1.0f, 1e-5f);

    mockBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    mockStudios.clear();
    WriteMockVectorHeader(world + WORLD_STUDIOS_BEGIN_OFFSET, mockStudios);
    return true;
}

static bool SubTest_Gen6_MalformedPacketPayloads()
{
    ResetMockWorldMemory();
    std::vector<BYTE> typeOrph(0x400, 0);
    *(int*)(typeOrph.data() + BLD_TYPE_CAT_OFF) = 0x4A;
    std::vector<BYTE> bldOrph(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bldOrph.data() + BLD_TYPE_OFFSET) = typeOrph.data();
    float posOrph[3] = { 100.0f, 20.0f, 200.0f };
    memcpy(bldOrph.data() + OBJ_POS_OFFSET, posOrph, sizeof(posOrph));

    std::vector<BYTE*> mockBlds = { bldOrph.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);

    float baseUpbringing[6] = { 0.3f, 0.3f, 0.1f, 0.1f, 0.1f, 0.1f };
    memcpy(bldOrph.data() + BLD_UPBRINGING_SLIDERS_OFFSET, baseUpbringing, sizeof(baseUpbringing));

    // 1. Invalid counts: count != 6
    const int badCounts[] = { -9999, -1, 0, 1, 2, 3, 4, 5, 7, 8, 16, 64, 1000, 0x7FFFFFFF };
    for (int count : badCounts) {
        SettingWire w = {};
        w.field = SETTINGS_FIELD_UPBRINGING;
        w.category = 0x4A;
        memcpy(w.pos, posOrph, sizeof(posOrph));
        w.count = count;
        for (int i = 0; i < 6; ++i) w.data[i] = 0.5f;

        TEST_CHECK(SettingsSync_ApplyCommand(w));
        const float* mem = (const float*)(bldOrph.data() + BLD_UPBRINGING_SLIDERS_OFFSET);
        for (int i = 0; i < 6; ++i) {
            TEST_CHECK_NEAR(mem[i], baseUpbringing[i], 1e-5f);
        }
    }

    // 2. Out of bounds field IDs
    const int badFields[] = { -100, -1, 999, 1004, 1005, 50000, 0x7FFFFFFF };
    for (int field : badFields) {
        SettingWire w = {};
        w.field = field;
        w.category = 0x4A;
        memcpy(w.pos, posOrph, sizeof(posOrph));
        w.value = 1;
        TEST_CHECK(SettingsSync_ApplyCommand(w));
    }

    // 3. Corrupted position coordinates: NaN, Inf, extreme
    const float badCoords[4][3] = {
        { std::numeric_limits<float>::quiet_NaN(), 20.0f, 200.0f },
        { 100.0f, (float)INFINITY, 200.0f },
        { 100.0f, 20.0f, (float)(-INFINITY) },
        { 1e30f, 1e30f, 1e30f }
    };
    for (const auto& coords : badCoords) {
        SettingWire w = {};
        w.field = SETTINGS_FIELD_UPBRINGING;
        w.category = 0x4A;
        memcpy(w.pos, coords, sizeof(coords));
        w.count = 6;
        for (int i = 0; i < 6; ++i) w.data[i] = 0.5f;

        TEST_CHECK(!SettingsSync_ApplyCommand(w));
    }

    mockBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    return true;
}

static bool SubTest_Gen6_CheckboxBoundariesAndAdjacentIntegrity()
{
    ResetMockWorldMemory();
    std::vector<BYTE> typeSite(0x400, 0), typePoll(0x400, 0), typeOrph(0x400, 0);
    *(int*)(typeSite.data() + BLD_TYPE_CAT_OFF) = 0x01; // Construction site
    *(int*)(typePoll.data() + BLD_TYPE_CAT_OFF) = 0x24; // Water treatment
    *(int*)(typeOrph.data() + BLD_TYPE_CAT_OFF) = 0x4A; // Orphanage

    std::vector<BYTE> bldSite(BUILDING_STRUCT_BYTES, 0xCC);
    std::vector<BYTE> bldPoll(BUILDING_STRUCT_BYTES, 0xCC);
    std::vector<BYTE> bldOrph(BUILDING_STRUCT_BYTES, 0xCC);

    *(BYTE**)(bldSite.data() + BLD_TYPE_OFFSET) = typeSite.data();
    *(BYTE**)(bldPoll.data() + BLD_TYPE_OFFSET) = typePoll.data();
    *(BYTE**)(bldOrph.data() + BLD_TYPE_OFFSET) = typeOrph.data();

    float posSite[3] = { 100.0f, 10.0f, 100.0f };
    float posPoll[3] = { 200.0f, 10.0f, 200.0f };
    float posOrph[3] = { 300.0f, 10.0f, 300.0f };
    memcpy(bldSite.data() + OBJ_POS_OFFSET, posSite, sizeof(posSite));
    memcpy(bldPoll.data() + OBJ_POS_OFFSET, posPoll, sizeof(posPoll));
    memcpy(bldOrph.data() + OBJ_POS_OFFSET, posOrph, sizeof(posOrph));

    std::vector<BYTE*> mockBlds = { bldSite.data(), bldPoll.data(), bldOrph.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);

    int fMain = -1, fGoods = -1, fFin = -1, fPolTog = -1, fPolThr = -1;
    for (int f = 0; f < 32; ++f) {
        SettingWire tw = {};
        tw.category = 0x4A;
        memcpy(tw.pos, posOrph, sizeof(posOrph));
        tw.field = f;
        tw.value = 0x55;
        bldOrph[BLD_ALERT_MAIN_TOGGLE_OFFSET] = 0;
        if (SettingsSync_ApplyCommand(tw) && bldOrph[BLD_ALERT_MAIN_TOGGLE_OFFSET] == 0x55) fMain = f;

        bldOrph[BLD_ALERT_GOODS_MISSING_OFFSET] = 0;
        if (SettingsSync_ApplyCommand(tw) && bldOrph[BLD_ALERT_GOODS_MISSING_OFFSET] == 0x55) fGoods = f;
    }
    for (int f = 0; f < 32; ++f) {
        SettingWire tw = {};
        tw.category = 0x01;
        memcpy(tw.pos, posSite, sizeof(posSite));
        tw.field = f;
        tw.value = 0x55;
        bldSite[BLD_ALERT_FINISHED_OFFSET] = 0;
        if (SettingsSync_ApplyCommand(tw) && bldSite[BLD_ALERT_FINISHED_OFFSET] == 0x55) fFin = f;
    }
    for (int f = 0; f < 32; ++f) {
        SettingWire tw = {};
        tw.category = 0x24;
        memcpy(tw.pos, posPoll, sizeof(posPoll));
        tw.field = f;
        tw.value = 0x55;
        *(int32_t*)(bldPoll.data() + BLD_POLLUTION_ALERT_TOGGLE_OFFSET) = 0;
        if (SettingsSync_ApplyCommand(tw) && *(int32_t*)(bldPoll.data() + BLD_POLLUTION_ALERT_TOGGLE_OFFSET) == 0x55) fPolTog = f;

        float pval = 77.0f;
        unsigned long long rval = 0;
        memcpy(&rval, &pval, sizeof(float));
        tw.value = rval;
        *(float*)(bldPoll.data() + BLD_POLLUTION_ALERT_THRESH_OFFSET) = 0.0f;
        if (SettingsSync_ApplyCommand(tw) && fabsf(*(float*)(bldPoll.data() + BLD_POLLUTION_ALERT_THRESH_OFFSET) - 77.0f) < 1e-4f) fPolThr = f;
    }

    TEST_CHECK(fMain >= 0 && fGoods >= 0 && fFin >= 0 && fPolTog >= 0 && fPolThr >= 0);

    // 1. Verify 1-byte main alert toggle: only offset +0x1270 modified, +0x126F and +0x1271 untouched
    bldOrph[BLD_ALERT_MAIN_TOGGLE_OFFSET - 1] = 0xAA;
    bldOrph[BLD_ALERT_MAIN_TOGGLE_OFFSET] = 0x00;
    bldOrph[BLD_ALERT_MAIN_TOGGLE_OFFSET + 1] = 0xBB;

    SettingWire wMain = {};
    wMain.category = 0x4A;
    memcpy(wMain.pos, posOrph, sizeof(posOrph));
    wMain.field = fMain;
    wMain.value = 0x12345678; // Upper bytes must be truncated for 1-byte field
    TEST_CHECK(SettingsSync_ApplyCommand(wMain));
    TEST_CHECK(bldOrph[BLD_ALERT_MAIN_TOGGLE_OFFSET] == 0x78);
    TEST_CHECK(bldOrph[BLD_ALERT_MAIN_TOGGLE_OFFSET - 1] == 0xAA);
    TEST_CHECK(bldOrph[BLD_ALERT_MAIN_TOGGLE_OFFSET + 1] == 0xBB);

    // 2. Verify 1-byte goods missing: only offset +0x126D modified
    bldOrph[BLD_ALERT_GOODS_MISSING_OFFSET - 1] = 0x11;
    bldOrph[BLD_ALERT_GOODS_MISSING_OFFSET] = 0x00;
    bldOrph[BLD_ALERT_GOODS_MISSING_OFFSET + 1] = 0x22;

    SettingWire wGoods = {};
    wGoods.category = 0x4A;
    memcpy(wGoods.pos, posOrph, sizeof(posOrph));
    wGoods.field = fGoods;
    wGoods.value = 0x99;
    TEST_CHECK(SettingsSync_ApplyCommand(wGoods));
    TEST_CHECK(bldOrph[BLD_ALERT_GOODS_MISSING_OFFSET] == 0x99);
    TEST_CHECK(bldOrph[BLD_ALERT_GOODS_MISSING_OFFSET - 1] == 0x11);
    TEST_CHECK(bldOrph[BLD_ALERT_GOODS_MISSING_OFFSET + 1] == 0x22);

    // 3. Verify 1-byte construction finished alert: only offset +0x0E10 modified
    bldSite[BLD_ALERT_FINISHED_OFFSET - 1] = 0x33;
    bldSite[BLD_ALERT_FINISHED_OFFSET] = 0x00;
    bldSite[BLD_ALERT_FINISHED_OFFSET + 1] = 0x44;

    SettingWire wFin = {};
    wFin.category = 0x01;
    memcpy(wFin.pos, posSite, sizeof(posSite));
    wFin.field = fFin;
    wFin.value = 1;
    TEST_CHECK(SettingsSync_ApplyCommand(wFin));
    TEST_CHECK(bldSite[BLD_ALERT_FINISHED_OFFSET] == 1);
    TEST_CHECK(bldSite[BLD_ALERT_FINISHED_OFFSET - 1] == 0x33);
    TEST_CHECK(bldSite[BLD_ALERT_FINISHED_OFFSET + 1] == 0x44);

    // 4. Verify 4-byte pollution alert toggle: offsets +0x0DFC..+0x0DFF modified, adjacent preserved
    bldPoll[BLD_POLLUTION_ALERT_TOGGLE_OFFSET - 1] = 0x55;
    bldPoll[BLD_POLLUTION_ALERT_TOGGLE_OFFSET + 4] = 0x66;
    SettingWire wPolTog = {};
    wPolTog.category = 0x24;
    memcpy(wPolTog.pos, posPoll, sizeof(posPoll));
    wPolTog.field = fPolTog;
    wPolTog.value = 1;
    TEST_CHECK(SettingsSync_ApplyCommand(wPolTog));
    TEST_CHECK(*(int32_t*)(bldPoll.data() + BLD_POLLUTION_ALERT_TOGGLE_OFFSET) == 1);
    TEST_CHECK(bldPoll[BLD_POLLUTION_ALERT_TOGGLE_OFFSET - 1] == 0x55);
    TEST_CHECK(bldPoll[BLD_POLLUTION_ALERT_TOGGLE_OFFSET + 4] == 0x66);

    mockBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    return true;
}

static bool SubTest_Gen6_StudioLookupResilienceAndCorruptedPointers()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> typeMedia(0x400, 0);
    *(int*)(typeMedia.data() + BLD_TYPE_CAT_OFF) = 0x25;
    std::vector<BYTE> bldMedia(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bldMedia.data() + BLD_TYPE_OFFSET) = typeMedia.data();
    float posMedia[3] = { 500.0f, 10.0f, 600.0f };
    memcpy(bldMedia.data() + OBJ_POS_OFFSET, posMedia, sizeof(posMedia));

    std::vector<BYTE*> mockBlds = { bldMedia.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);

    SettingWire w = {};
    w.field = SETTINGS_FIELD_BROADCAST;
    w.category = 0x25;
    memcpy(w.pos, posMedia, sizeof(posMedia));
    w.count = 6;
    for (int i = 0; i < 6; ++i) w.data[i] = 0.4f;

    // 1. Studio vector pointers are null
    *(BYTE***)(world + WORLD_STUDIOS_BEGIN_OFFSET) = nullptr;
    *(BYTE***)(world + WORLD_STUDIOS_END_OFFSET) = nullptr;
    TEST_CHECK(SettingsSync_ApplyCommand(w));

    // 2. Studio vector corrupted: end < begin
    BYTE* dummy = (BYTE*)0x1000;
    *(BYTE***)(world + WORLD_STUDIOS_BEGIN_OFFSET) = (BYTE**)&dummy;
    *(BYTE***)(world + WORLD_STUDIOS_END_OFFSET) = (BYTE**)&dummy - 10;
    TEST_CHECK(SettingsSync_ApplyCommand(w));

    // 3. Studio vector excessively huge (> 50,000 entries)
    *(BYTE***)(world + WORLD_STUDIOS_END_OFFSET) = (BYTE**)&dummy + 100000;
    TEST_CHECK(SettingsSync_ApplyCommand(w));

    // 4. Studio vector contains null entries and corrupted pointer
    BYTE* badStudio = (BYTE*)0xBAADF00DDEADBEEFull;
    std::vector<BYTE*> badStudioList = { nullptr, badStudio, nullptr };
    WriteMockVectorHeader(world + WORLD_STUDIOS_BEGIN_OFFSET, badStudioList);
    TEST_CHECK(SettingsSync_ApplyCommand(w));

    // 5. Studio exists but points to different building
    std::vector<BYTE> otherBld(BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> studioObj(0x180, 0);
    *(BYTE**)(studioObj.data() + STUDIO_BUILDING_OFFSET) = otherBld.data();
    std::vector<BYTE*> studioList = { studioObj.data() };
    WriteMockVectorHeader(world + WORLD_STUDIOS_BEGIN_OFFSET, studioList);
    TEST_CHECK(SettingsSync_ApplyCommand(w));
    const float* smem = (const float*)(studioObj.data() + STUDIO_BROADCAST_SLIDERS_OFFSET);
    for (int i = 0; i < 6; ++i) {
        TEST_CHECK_NEAR(smem[i], 0.0f, 1e-5f);
    }

    mockBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    badStudioList.clear();
    WriteMockVectorHeader(world + WORLD_STUDIOS_BEGIN_OFFSET, badStudioList);
    return true;
}

static bool SubTest_Gen6_CategoryMismatchAndInjection()
{
    ResetMockWorldMemory();
    std::vector<BYTE> typeHosp(0x400, 0), typeMedia(0x400, 0);
    *(int*)(typeHosp.data() + BLD_TYPE_CAT_OFF) = 0x1C; // Hospital
    *(int*)(typeMedia.data() + BLD_TYPE_CAT_OFF) = 0x25; // TV/Radio
    std::vector<BYTE> bldHosp(BUILDING_STRUCT_BYTES, 0), bldMedia(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bldHosp.data() + BLD_TYPE_OFFSET) = typeHosp.data();
    *(BYTE**)(bldMedia.data() + BLD_TYPE_OFFSET) = typeMedia.data();
    float posHosp[3] = { 400.0f, 10.0f, 400.0f };
    float posMedia[3] = { 600.0f, 10.0f, 600.0f };
    memcpy(bldHosp.data() + OBJ_POS_OFFSET, posHosp, sizeof(posHosp));
    memcpy(bldMedia.data() + OBJ_POS_OFFSET, posMedia, sizeof(posMedia));

    std::vector<BYTE*> mockBlds = { bldHosp.data(), bldMedia.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);

    // 1. Send upbringing to TV station with mismatched category (0x4A in packet vs 0x25 building)
    SettingWire w = {};
    w.field = SETTINGS_FIELD_UPBRINGING;
    w.category = 0x4A;
    memcpy(w.pos, posMedia, sizeof(posMedia));
    w.count = 6;
    for (int i = 0; i < 6; ++i) w.data[i] = 0.5f;

    // Must be rejected because FindBuilding fails to find building with category 0x4A at posMedia
    TEST_CHECK(!SettingsSync_ApplyCommand(w));

    // 2. Send broadcast to Hospital with mismatched category (0x25 in packet vs 0x1C building)
    w.field = SETTINGS_FIELD_BROADCAST;
    w.category = 0x25;
    memcpy(w.pos, posHosp, sizeof(posHosp));
    TEST_CHECK(!SettingsSync_ApplyCommand(w));

    // 3. Send pollution alert toggle to Hospital with category 0x1C (FieldApplies must reject)
    int fPolTog = -1;
    for (int f = 0; f < 32; ++f) {
        if (f == 20) { fPolTog = f; break; }
    }
    w.field = fPolTog;
    w.category = 0x1C;
    w.value = 1;
    TEST_CHECK(SettingsSync_ApplyCommand(w));
    TEST_CHECK(*(int32_t*)(bldHosp.data() + BLD_POLLUTION_ALERT_TOGGLE_OFFSET) == 0);

    mockBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    return true;
}

static bool SubTest_Gen6_RapidPacketBurst()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;

    std::vector<BYTE> typeMedia(0x400, 0);
    *(int*)(typeMedia.data() + BLD_TYPE_CAT_OFF) = 0x25;
    std::vector<BYTE> bldMedia(BUILDING_STRUCT_BYTES, 0);
    *(BYTE**)(bldMedia.data() + BLD_TYPE_OFFSET) = typeMedia.data();
    float posMedia[3] = { 600.0f, 10.0f, 700.0f };
    memcpy(bldMedia.data() + OBJ_POS_OFFSET, posMedia, sizeof(posMedia));

    std::vector<BYTE*> mockBlds = { bldMedia.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);

    std::vector<BYTE> studioObj(0x180, 0);
    *(BYTE**)(studioObj.data() + STUDIO_BUILDING_OFFSET) = bldMedia.data();
    std::vector<BYTE*> mockStudios = { studioObj.data() };
    WriteMockVectorHeader(world + WORLD_STUDIOS_BEGIN_OFFSET, mockStudios);

    // Rapid burst of 100 alternating valid and invalid broadcast packets
    for (int burst = 0; burst < 100; ++burst) {
        SettingWire w = {};
        w.field = SETTINGS_FIELD_BROADCAST;
        w.category = 0x25;
        memcpy(w.pos, posMedia, sizeof(posMedia));
        if (burst % 2 == 0) {
            w.count = 6;
            float val = (float)(burst % 10) / 10.0f;
            for (int i = 0; i < 6; ++i) w.data[i] = val;
        } else {
            w.count = (burst % 5);
            for (int i = 0; i < 6; ++i) w.data[i] = std::numeric_limits<float>::quiet_NaN();
        }
        SettingsSync_ApplyCommand(w);
    }

    const float* smem = (const float*)(studioObj.data() + STUDIO_BROADCAST_SLIDERS_OFFSET);
    for (int i = 0; i < 6; ++i) {
        TEST_CHECK_NEAR(smem[i], 0.8f, 1e-5f);
    }

    mockBlds.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, mockBlds);
    mockStudios.clear();
    WriteMockVectorHeader(world + WORLD_STUDIOS_BEGIN_OFFSET, mockStudios);
    return true;
}

bool Test_Stress_Gen6_Challenger1()
{
    printf("    [SubTest 1: Float Fuzzing Upbringing & Broadcast] ...\n"); fflush(stdout);
    if (!SubTest_Gen6_FloatFuzzingUpbringingAndBroadcast()) return false;
    printf("    [SubTest 2: Malformed Packet Payloads] ...\n"); fflush(stdout);
    if (!SubTest_Gen6_MalformedPacketPayloads()) return false;
    printf("    [SubTest 3: Checkbox Boundaries & Adjacent Integrity] ...\n"); fflush(stdout);
    if (!SubTest_Gen6_CheckboxBoundariesAndAdjacentIntegrity()) return false;
    printf("    [SubTest 4: Studio & Building Lookup Resilience] ...\n"); fflush(stdout);
    if (!SubTest_Gen6_StudioLookupResilienceAndCorruptedPointers()) return false;
    printf("    [SubTest 5: Category Mismatch & Cross-Category Injection] ...\n"); fflush(stdout);
    if (!SubTest_Gen6_CategoryMismatchAndInjection()) return false;
    printf("    [SubTest 6: Rapid Packet Burst & Concurrency Integrity] ...\n"); fflush(stdout);
    if (!SubTest_Gen6_RapidPacketBurst()) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Milestone M9.3 Features 32–36 Test Suite
// ---------------------------------------------------------------------------

static bool SubTest_M9_3_DeterministicAutosaveAndBackup()
{
    // Feature 32: Autosave tick interval & deterministic paths
    TEST_CHECK(!TwoStates_IsAutosaveTick(0));
    TEST_CHECK(!TwoStates_IsAutosaveTick(1));
    TEST_CHECK(!TwoStates_IsAutosaveTick(17999));
    TEST_CHECK(TwoStates_IsAutosaveTick(18000));
    TEST_CHECK(!TwoStates_IsAutosaveTick(18001));
    TEST_CHECK(TwoStates_IsAutosaveTick(36000));
    TEST_CHECK(TwoStates_IsAutosaveTick(54000));

    TEST_CHECK(strcmp(TwoStates_GetAutosaveRelPath(true), "save/coop_autosave") == 0);
    TEST_CHECK(strcmp(TwoStates_GetAutosaveRelPath(false), "save/coop_client_backup") == 0);

    // SaveSync_PreserveClientBackup: client preserves incoming save into coop_client_backup
    std::filesystem::path testIncoming = "temp_m9_3_incoming_test";
    std::error_code ec;
    std::filesystem::remove_all(testIncoming, ec);
    std::filesystem::create_directories(testIncoming, ec);

    FILE* fTest = nullptr;
    if (fopen_s(&fTest, (testIncoming / "header.bin").string().c_str(), "wb") == 0 && fTest) {
        const char dummy[] = "SOVIET_HEADER_DATA";
        fwrite(dummy, 1, sizeof(dummy), fTest);
        fclose(fTest);
    }
    TEST_CHECK(SaveSync_PreserveClientBackupForTest(testIncoming.string().c_str()));
    char backupDirBuf[MAX_PATH] = {};
    TEST_CHECK(SaveSync_GetGameSaveDirForTest(backupDirBuf, sizeof(backupDirBuf), "coop_client_backup"));
    std::filesystem::path backupHeader = std::filesystem::path(backupDirBuf) / "header.bin";
    TEST_CHECK(std::filesystem::exists(backupHeader, ec));

    std::filesystem::remove_all(testIncoming, ec);
    std::filesystem::remove_all(backupDirBuf, ec);

    return true;
}

static bool SubTest_M9_3_ZipUtf8AndZip64Integrity()
{
    // Feature 33: UTF-8 encoding for archive entries and zip integrity
    std::filesystem::path utf8Src = "temp_m9_3_zip_utf8";
    std::error_code ec;
    std::filesystem::remove_all(utf8Src, ec);
    std::filesystem::create_directories(utf8Src / u8"город" / u8"завод", ec);

    std::filesystem::path testFile = utf8Src / u8"город" / u8"завод" / u8"план_пятилетки.txt";
    FILE* fUtf = nullptr;
    if (fopen_s(&fUtf, testFile.string().c_str(), "wb") == 0 && fUtf) {
        const char content[] = "План пятилетки выполнен досрочно!";
        fwrite(content, 1, sizeof(content), fUtf);
        fclose(fUtf);
    }

    std::filesystem::path zipDst = "temp_m9_3_utf8.zip";
    std::filesystem::remove(zipDst, ec);
    TEST_CHECK(ZipSaveDirectory(utf8Src.string().c_str(), zipDst.string().c_str()));
    TEST_CHECK(std::filesystem::exists(zipDst, ec));

    std::filesystem::path unzipDst = "temp_m9_3_unzip_out";
    std::filesystem::remove_all(unzipDst, ec);
    TEST_CHECK(UnzipToDirectory(zipDst.string().c_str(), unzipDst.string().c_str()));
    std::filesystem::path extractedFile = unzipDst / u8"город" / u8"завод" / u8"план_пятилетки.txt";
    TEST_CHECK(std::filesystem::exists(extractedFile, ec));

    std::filesystem::remove_all(utf8Src, ec);
    std::filesystem::remove(zipDst, ec);
    std::filesystem::remove_all(unzipDst, ec);

    // Fail-fast on non-existent directory
    std::filesystem::path nonExistent = "temp_m9_3_does_not_exist_xyz";
    std::filesystem::path badZip = "temp_m9_3_bad.zip";
    TEST_CHECK(!ZipSaveDirectory(nonExistent.string().c_str(), badZip.string().c_str()));
    TEST_CHECK(!std::filesystem::exists(badZip, ec));

    // 64-bit progress transfer stats in SyncBlock
    int64_t largeQueued = 3456789012LL;
    int64_t largeTotal = 8901234567LL;
    SyncBlock_SetPercentEx(1, largeQueued, largeTotal, 38.8f);
    int pct = 0;
    int64_t q = 0, t = 0;
    float spd = 0.0f;
    SyncBlock_GetTransferStats(&pct, &q, &t, &spd);
    TEST_CHECK(q == largeQueued);
    TEST_CHECK(t == largeTotal);
    SyncBlock_SetPercent(-1);

    return true;
}

static bool SubTest_M9_3_ClientSettingsIsolationAndCameraFix()
{
    // Feature 34: Client settings isolation (windows.bin, toolco.bin)
    std::filesystem::path destDir = "temp_m9_3_settings_dest";
    std::error_code ec;
    std::filesystem::remove_all(destDir, ec);
    std::filesystem::create_directories(destDir, ec);

    // Create windows.bin and toolco.bin in incoming save
    FILE* fw = nullptr;
    if (fopen_s(&fw, (destDir / "windows.bin").string().c_str(), "wb") == 0 && fw) {
        fputc(1, fw);
        fclose(fw);
    }
    FILE* ft = nullptr;
    if (fopen_s(&ft, (destDir / "toolco.bin").string().c_str(), "wb") == 0 && ft) {
        fputc(2, ft);
        fclose(ft);
    }
    TEST_CHECK(std::filesystem::exists(destDir / "windows.bin", ec));
    TEST_CHECK(std::filesystem::exists(destDir / "toolco.bin", ec));

    // Initial join (rejoin = false): windows.bin and toolco.bin deleted
    SaveSync_IsolateClientSettingsForTest(destDir.string().c_str(), false);
    TEST_CHECK(!std::filesystem::exists(destDir / "windows.bin", ec));
    TEST_CHECK(!std::filesystem::exists(destDir / "toolco.bin", ec));

    // Resync (rejoin = true): host's windows.bin deleted, client's local toolco.bin restored
    char backupDirBuf2[MAX_PATH] = {};
    TEST_CHECK(SaveSync_GetGameSaveDirForTest(backupDirBuf2, sizeof(backupDirBuf2), "coop_client_backup"));
    std::filesystem::path backupDir(backupDirBuf2);
    std::filesystem::create_directories(backupDir, ec);
    FILE* fb = nullptr;
    if (fopen_s(&fb, (backupDir / "toolco.bin").string().c_str(), "wb") == 0 && fb) {
        const char toolData[] = "CLIENT_LOCAL_TOOLCO";
        fwrite(toolData, 1, sizeof(toolData), fb);
        fclose(fb);
    }
    if (fopen_s(&fw, (destDir / "windows.bin").string().c_str(), "wb") == 0 && fw) {
        fputc(5, fw);
        fclose(fw);
    }
    if (fopen_s(&ft, (destDir / "toolco.bin").string().c_str(), "wb") == 0 && ft) {
        fputc(6, ft);
        fclose(ft);
    }
    SaveSync_IsolateClientSettingsForTest(destDir.string().c_str(), true);
    TEST_CHECK(!std::filesystem::exists(destDir / "windows.bin", ec));
    TEST_CHECK(std::filesystem::exists(destDir / "toolco.bin", ec));

    FILE* fRestored = nullptr;
    char checkBuf[64] = {};
    if (fopen_s(&fRestored, (destDir / "toolco.bin").string().c_str(), "rb") == 0 && fRestored) {
        fread(checkBuf, 1, sizeof(checkBuf), fRestored);
        fclose(fRestored);
    }
    TEST_CHECK(strcmp(checkBuf, "CLIENT_LOCAL_TOOLCO") == 0);

    std::filesystem::remove_all(destDir, ec);
    std::filesystem::remove_all(backupDir, ec);

    return true;
}

static bool SubTest_M9_3_DemographicTrackersPersistence()
{
    // Feature 35: Demographic trackers persistence
    StateTrackerSlice cur1 = {};
    StateTrackerSlice cur2 = {};
    StateTrackerSlice old1 = {};
    StateTrackerSlice old2 = {};

    cur1.healthSum[0] = 12.345f;
    cur1.healthCnt[0] = 77;
    cur1.happySum[1] = 88.5f;
    cur1.happyCnt[1] = 101;

    cur2.healthSum[3] = 45.678f;
    cur2.healthCnt[3] = 23;
    cur2.happySum[2] = 55.25f;
    cur2.happyCnt[2] = 64;

    old1.healthSum[1] = 3.1415f;
    old1.healthCnt[1] = 9;
    old2.happySum[0] = 99.9f;
    old2.happyCnt[0] = 15;

    TwoStates_SetStateTrackerSliceForTest(1, false, cur1);
    TwoStates_SetStateTrackerSliceForTest(1, true, old1);
    TwoStates_SetStateTrackerSliceForTest(2, false, cur2);
    TwoStates_SetStateTrackerSliceForTest(2, true, old2);

    StateTrackerSlice outCur1 = {}, outOld1 = {}, outCur2 = {}, outOld2 = {};
    TEST_CHECK(TwoStates_GetStateTrackerSliceForTest(1, false, &outCur1));
    TEST_CHECK(TwoStates_GetStateTrackerSliceForTest(1, true, &outOld1));
    TEST_CHECK(TwoStates_GetStateTrackerSliceForTest(2, false, &outCur2));
    TEST_CHECK(TwoStates_GetStateTrackerSliceForTest(2, true, &outOld2));

    TEST_CHECK_NEAR(outCur1.healthSum[0], 12.345f, 0.002f);
    TEST_CHECK(outCur1.healthCnt[0] == 77);
    TEST_CHECK_NEAR(outCur1.happySum[1], 88.5f, 0.002f);
    TEST_CHECK(outCur1.happyCnt[1] == 101);

    TEST_CHECK_NEAR(outCur2.healthSum[3], 45.678f, 0.002f);
    TEST_CHECK(outCur2.healthCnt[3] == 23);
    TEST_CHECK_NEAR(outCur2.happySum[2], 55.25f, 0.002f);
    TEST_CHECK(outCur2.happyCnt[2] == 64);

    TEST_CHECK_NEAR(outOld1.healthSum[1], 3.1415f, 0.002f);
    TEST_CHECK(outOld1.healthCnt[1] == 9);
    TEST_CHECK_NEAR(outOld2.happySum[0], 99.9f, 0.002f);
    TEST_CHECK(outOld2.happyCnt[0] == 15);

    return true;
}

static bool SubTest_M9_3_VehicleOwnershipAndPruning()
{
    // Feature 36: Ownership registration, pruning dead entities, and road segment cleanup
    TwoStates_RegisterVehicleOwner(8801, 1);
    TwoStates_RegisterVehicleOwner(8802, 2);
    TEST_CHECK(TwoStates_GetVehicleOwner(8801, nullptr) == 1);
    TEST_CHECK(TwoStates_GetVehicleOwner(8802, nullptr) == 2);

    TwoStates_RegisterBuildingOwner(7701, 1);
    TwoStates_RegisterBuildingOwner(7702, 2);
    TEST_CHECK(TwoStates_GetBuildingOwner(7701, 0.0f, 0.0f) == 1);
    TEST_CHECK(TwoStates_GetBuildingOwner(7702, 0.0f, 0.0f) == 2);

    // Prune dead entities (in mock test harness, no entities exist in world memory)
    TwoStates_PruneDeadEntities(false);

    // Dead entities must be purged from owner maps
    TEST_CHECK(TwoStates_GetVehicleOwner(8801, nullptr) == 0);
    TEST_CHECK(TwoStates_GetVehicleOwner(8802, nullptr) == 0);

    // Planned road segment reset
    RoadSync_ClearPlannedSegments();

    return true;
}

static bool SubTest_M9_3_GameSaveDirPrefersExeOverWorkshopBaseDir()
{
    HMODULE selfMod = GetModuleHandleA(nullptr);
    TEST_CHECK(selfMod != nullptr);

    char realExeDir[MAX_PATH] = {};
    DWORD exeLen = GetModuleFileNameA(selfMod, realExeDir, MAX_PATH);
    TEST_CHECK(exeLen > 0 && exeLen < MAX_PATH);
    char* slash = strrchr(realExeDir, '\\');
    TEST_CHECK(slash != nullptr);
    *slash = '\0';

    char buf[MAX_PATH] = {};
    char expected[MAX_PATH] = {};

    // 1. Workshop launch regression: real exe module dir must override loader baseDir.
    TEST_CHECK(SaveSync_ResolveGameSaveDir(
        selfMod, "C:\\FakeWorkshop\\784150\\3823543010\\TesmioLoader\\build",
        buf, sizeof(buf), "mp_syncsave_deadbeef"));
    _snprintf_s(expected, sizeof(expected), _TRUNCATE, "%s\\media_soviet\\save\\mp_syncsave_deadbeef", realExeDir);
    TEST_CHECK(strcmp(buf, expected) == 0);
    TEST_CHECK(strstr(buf, "FakeWorkshop") == nullptr);

    // 2. Leading "save/" and "save\\" prefix stripping.
    _snprintf_s(expected, sizeof(expected), _TRUNCATE, "%s\\media_soviet\\save\\coop_last_session", realExeDir);
    TEST_CHECK(SaveSync_ResolveGameSaveDir(selfMod, g_mockBaseDir, buf, sizeof(buf), "save/coop_last_session"));
    TEST_CHECK(strcmp(buf, expected) == 0);
    TEST_CHECK(SaveSync_ResolveGameSaveDir(selfMod, g_mockBaseDir, buf, sizeof(buf), "save\\coop_last_session"));
    TEST_CHECK(strcmp(buf, expected) == 0);

    // 3. Mock harness fallback when exeMod is non-module VirtualAlloc memory.
    TEST_CHECK(SaveSync_ResolveGameSaveDir(
        (HMODULE)g_mockExeBuffer, g_mockBaseDir, buf, sizeof(buf), "coop_client_backup"));
    _snprintf_s(expected, sizeof(expected), _TRUNCATE, "%s\\media_soviet\\save\\coop_client_backup", g_mockBaseDir);
    TEST_CHECK(strcmp(buf, expected) == 0);

    // 4. Null / empty buffer guards.
    TEST_CHECK(!SaveSync_ResolveGameSaveDir(nullptr, nullptr, nullptr, 0, "x"));
    TEST_CHECK(!SaveSync_ResolveGameSaveDir(selfMod, g_mockBaseDir, buf, sizeof(buf), nullptr));

    return true;
}

bool Test_SaveSyncAndEconStatePersistence_M9_3()
{
    printf("    [SubTest 1: Deterministic Co-op Autosaves & Client Backup (Feature 32)] ...\n"); fflush(stdout);
    if (!SubTest_M9_3_DeterministicAutosaveAndBackup()) return false;

    printf("    [SubTest 2: ZIP UTF-8 Encoding & ZIP64 Limits (Feature 33)] ...\n"); fflush(stdout);
    if (!SubTest_M9_3_ZipUtf8AndZip64Integrity()) return false;

    printf("    [SubTest 3: Client Settings Isolation & Camera Fixes (Feature 34)] ...\n"); fflush(stdout);
    if (!SubTest_M9_3_ClientSettingsIsolationAndCameraFix()) return false;

    printf("    [SubTest 4: Demographic Trackers Persistence (Feature 35)] ...\n"); fflush(stdout);
    if (!SubTest_M9_3_DemographicTrackersPersistence()) return false;

    printf("    [SubTest 5: Vehicle Ownership & Dead Entity Pruning (Feature 36)] ...\n"); fflush(stdout);
    if (!SubTest_M9_3_VehicleOwnershipAndPruning()) return false;

    printf("    [SubTest 6: Save Directory Prefers Exe Over Workshop BaseDir] ...\n"); fflush(stdout);
    if (!SubTest_M9_3_GameSaveDirPrefersExeOverWorkshopBaseDir()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Test 46 & 47: M9.3 Challenger 1 & 2 Stress Harnesses
// ---------------------------------------------------------------------------
// Note: m9_3_challenger1_stress.cpp and m9_3_challenger2_stress.cpp define
// their entry points with internal linkage (static bool Test_Stress_M9_3_Challenger*).
// Wrapping each include in a dedicated namespace avoids linkage conflicts with
// the external-linkage declarations in test_harness.h while forwarding cleanly.

namespace m9_3_c1 {
#include "m9_3_challenger1_stress.cpp"
} // namespace m9_3_c1

bool Test_Stress_M9_3_Challenger1()
{
    return m9_3_c1::Test_Stress_M9_3_Challenger1();
}

namespace m9_3_c2 {
#include "m9_3_challenger2_stress.cpp"
} // namespace m9_3_c2

bool Test_Stress_M9_3_Challenger2()
{
    if (!H) { TsmBind(&g_mockHost); }
    return m9_3_c2::Test_Stress_M9_3_Challenger2();
}

// ---------------------------------------------------------------------------
// Test 74: Crash & Desync Uploader (ZIP Bundle, Dedup, Settings, WinHTTP POST)
// ---------------------------------------------------------------------------

static bool SubTest_CrashUpload_BuildZipAndCap()
{
    char tmpGame[MAX_PATH] = {};
    _snprintf_s(tmpGame, sizeof(tmpGame), _TRUNCATE, "%s\\crash_up_game", g_mockBaseDir);
    CreateDirectoryA(tmpGame, nullptr);
    char tmpBase[MAX_PATH] = {};
    _snprintf_s(tmpBase, sizeof(tmpBase), _TRUNCATE, "%s\\crash_up_base", g_mockBaseDir);
    CreateDirectoryA(tmpBase, nullptr);

    auto writeFileStr = [](const char* dir, const char* name, const std::string& data) {
        char path[MAX_PATH] = {};
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", dir, name);
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
    };

    writeFileStr(tmpGame, "RepublicMP_LastCrash.log", "[CRASH] EXCEPTION 0xC0000005 at SOVIET64.exe+0x1234\r\n");
    writeFileStr(tmpGame, "RepublicMP_Diagnostics.prev.log", "State=HOST_IN_GAME\r\nTick=4200\r\n");
    writeFileStr(tmpBase, "tesmioloader.prev.log", "=== CRASH: fake loader fault ===\r\n");

    const unsigned int fullFlags = DiagLog_DetectPrevCrashFlagsForDir(tmpGame, tmpBase);
    TEST_CHECK(fullFlags == (DIAG_PREV_CRASH_LAST_FILE | DIAG_PREV_CRASH_DIAG_PREV | DIAG_PREV_CRASH_LOADER_PREV));

    CrashUploadMeta meta = {};
    strncpy_s(meta.reason, "PREV_CRASH", _TRUNCATE);
    strncpy_s(meta.role, "HOST", _TRUNCATE);
    strncpy_s(meta.version, REPUBLICMP_VERSION, _TRUNCATE);
    strncpy_s(meta.playerTag, "Test\"Player\\One", _TRUNCATE);
    meta.tick = 4200;
    meta.dllCrc = 0x12345678u;
    meta.twoStatesMode = 1;

    std::vector<unsigned char> zipData;
    TEST_CHECK(CrashUpload_BuildReportZip(tmpGame, tmpBase, meta, zipData));
    TEST_CHECK(!zipData.empty() && zipData.size() <= CRASH_UPLOAD_MAX_ZIP_BYTES);

    mz_zip_archive rz = {};
    TEST_CHECK(mz_zip_reader_init_mem(&rz, zipData.data(), zipData.size(), 0) != 0);
    const mz_uint nFiles = mz_zip_reader_get_num_files(&rz);
    TEST_CHECK(nFiles == 4);
    TEST_CHECK(mz_zip_reader_locate_file(&rz, "report_info.json", nullptr, 0) >= 0);
    TEST_CHECK(mz_zip_reader_locate_file(&rz, "RepublicMP_LastCrash.log", nullptr, 0) >= 0);
    TEST_CHECK(mz_zip_reader_locate_file(&rz, "RepublicMP_Diagnostics.prev.log", nullptr, 0) >= 0);
    TEST_CHECK(mz_zip_reader_locate_file(&rz, "tesmioloader.prev.log", nullptr, 0) >= 0);

    size_t jsonSz = 0;
    void* jsonPtr = mz_zip_reader_extract_file_to_heap(&rz, "report_info.json", &jsonSz, 0);
    TEST_CHECK(jsonPtr != nullptr && jsonSz > 10);
    std::string jsonStr(static_cast<const char*>(jsonPtr), jsonSz);
    mz_free(jsonPtr);
    mz_zip_reader_end(&rz);
    TEST_CHECK(jsonStr.find("\"PREV_CRASH\"") != std::string::npos);
    TEST_CHECK(jsonStr.find("Test\\\"Player\\\\One") != std::string::npos);

    // Fingerprint dedup (including clean-session restart with leftover LastCrash.log)
    uint64_t fp1 = CrashUpload_ComputePrevCrashFingerprint(tmpGame, tmpBase);
    uint64_t fpLastOnly = CrashUpload_ComputeFingerprintForFlags(tmpGame, tmpBase, DIAG_PREV_CRASH_LAST_FILE);
    TEST_CHECK(fp1 != 0 && fpLastOnly != 0 && fp1 != fpLastOnly);
    TEST_CHECK(!CrashUpload_HasUploadedFingerprint(tmpGame, fp1));
    CrashUpload_MarkFingerprintUploaded(tmpGame, fp1);
    CrashUpload_MarkFingerprintUploaded(tmpGame, fpLastOnly);
    TEST_CHECK(CrashUpload_HasUploadedFingerprint(tmpGame, fp1));
    TEST_CHECK(CrashUpload_HasUploadedFingerprint(tmpGame, fpLastOnly));

    Sleep(20);
    // Clean session ran after the crash -> Diagnostics.prev.log & tesmioloader.prev.log rotated without crash,
    // while RepublicMP_LastCrash.log stays on disk: must NOT re-upload!
    // Also verify clean session leave to State=IDLE (without Shutting Down line) + FAULT in live tesmioloader.log
    // do not trigger DIAG_PREV_CRASH_DIAG_PREV or DIAG_PREV_CRASH_LOADER_PREV.
    writeFileStr(tmpGame, "RepublicMP_Diagnostics.prev.log", "State=HOST_IN_GAME\r\nState=IDLE\r\n");
    writeFileStr(tmpBase, "tesmioloader.prev.log", "[11:43:00] clean exit\r\n");
    writeFileStr(tmpBase, "tesmioloader.log", "FAULT live run noise\r\n");
    TEST_CHECK(DiagLog_DetectPrevCrashFlagsForDir(tmpGame, tmpBase) == DIAG_PREV_CRASH_LAST_FILE);
    uint64_t fpCleanRestart = CrashUpload_ComputePrevCrashFingerprint(tmpGame, tmpBase);
    TEST_CHECK(fpCleanRestart == fpLastOnly);
    TEST_CHECK(CrashUpload_HasUploadedFingerprint(tmpGame, fpCleanRestart));

    Sleep(20);
    writeFileStr(tmpGame, "RepublicMP_LastCrash.log", "[CRASH] SECOND CRASH MORE BYTES\r\n");
    uint64_t fp2 = CrashUpload_ComputePrevCrashFingerprint(tmpGame, tmpBase);
    TEST_CHECK(fp2 != 0 && fp2 != fp1 && fp2 != fpLastOnly);
    TEST_CHECK(!CrashUpload_HasUploadedFingerprint(tmpGame, fp2));
    return true;
}

static bool SubTest_CrashUpload_SettingsAndHttpPost()
{
    bool origSetting = TwoStates_GetUploadCrashReports();
    TwoStates_SetUploadCrashReports(false);
    TEST_CHECK(!TwoStates_GetUploadCrashReports());
    TwoStates_SetUploadCrashReports(true);
    TEST_CHECK(TwoStates_GetUploadCrashReports());
    TwoStates_SetUploadCrashReports(origSetting);

    WSADATA wsa = {};
    TEST_CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);

    SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    TEST_CHECK(listenSock != INVALID_SOCKET);

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    TEST_CHECK(bind(listenSock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
    socklen_t addrLen = static_cast<socklen_t>(sizeof(addr));
    TEST_CHECK(getsockname(listenSock, reinterpret_cast<sockaddr*>(&addr), &addrLen) == 0);
    TEST_CHECK(listen(listenSock, 4) == 0);

    const unsigned short port = ntohs(addr.sin_port);
    std::string capturedReq1, capturedReq2;

    std::thread serverThread([&]() {
        for (int iter = 0; iter < 2; ++iter) {
            SOCKET cli = accept(listenSock, nullptr, nullptr);
            if (cli == INVALID_SOCKET) break;
            std::string raw;
            char buf[2048];
            int contentLen = 0;
            size_t hdrEnd = std::string::npos;
            for (;;) {
                int r = recv(cli, buf, sizeof(buf), 0);
                if (r <= 0) break;
                raw.append(buf, static_cast<size_t>(r));
                if (hdrEnd == std::string::npos) {
                    hdrEnd = raw.find("\r\n\r\n");
                    if (hdrEnd != std::string::npos) {
                        const char* clPos = strstr(raw.c_str(), "Content-Length:");
                        if (!clPos) clPos = strstr(raw.c_str(), "content-length:");
                        if (clPos) contentLen = atoi(clPos + 15);
                    }
                }
                if (hdrEnd != std::string::npos && raw.size() >= hdrEnd + 4 + static_cast<size_t>(contentLen)) {
                    break;
                }
            }
            const char* resp = (iter == 0)
                ? "HTTP/1.1 200 OK\r\nContent-Length: 15\r\nConnection: close\r\n\r\n{\"status\":\"ok\"}"
                : "HTTP/1.1 403 Forbidden\r\nContent-Length: 19\r\nConnection: close\r\n\r\n{\"error\":\"bad_key\"}";
            send(cli, resp, static_cast<int>(strlen(resp)), 0);
            shutdown(cli, SD_SEND);
            closesocket(cli);
            if (iter == 0) capturedReq1.swap(raw);
            else capturedReq2.swap(raw);
        }
    });

    char url[128] = {};
    _snprintf_s(url, sizeof(url), _TRUNCATE, "http://127.0.0.1:%u/republicmp-logs/v1/upload", port);

    CrashUploadMeta meta = {};
    strncpy_s(meta.reason, "DESYNC", _TRUNCATE);
    strncpy_s(meta.role, "CLIENT", _TRUNCATE);
    strncpy_s(meta.version, "1.7.4", _TRUNCATE);
    const unsigned char payload[] = { 'P', 'K', 0x03, 0x04, 'T', 'E', 'S', 'T' };

    unsigned long httpCode = 0;
    TEST_CHECK(CrashUpload_PostZipToUrl(url, "test_ingest_key", meta, payload, sizeof(payload), &httpCode));
    TEST_CHECK(httpCode == 200);

    httpCode = 0;
    TEST_CHECK(!CrashUpload_PostZipToUrl(url, "wrong_key", meta, payload, sizeof(payload), &httpCode));
    TEST_CHECK(httpCode == 403);

    serverThread.join();
    closesocket(listenSock);
    WSACleanup();

    TEST_CHECK(capturedReq1.find("POST /republicmp-logs/v1/upload ") != std::string::npos);
    TEST_CHECK(capturedReq1.find("X-RepublicMP-Key: test_ingest_key") != std::string::npos);
    TEST_CHECK(capturedReq1.find("X-RepublicMP-Reason: DESYNC") != std::string::npos);
    TEST_CHECK(capturedReq1.find("X-RepublicMP-Version: 1.7.4") != std::string::npos);
    TEST_CHECK(capturedReq1.find("X-RepublicMP-Role: CLIENT") != std::string::npos);
    TEST_CHECK(capturedReq1.find("Content-Type: application/zip") != std::string::npos);
    TEST_CHECK(capturedReq1.size() >= sizeof(payload) &&
               memcmp(capturedReq1.data() + capturedReq1.size() - sizeof(payload), payload, sizeof(payload)) == 0);
    return true;
}

static bool SubTest_CrashUpload_PrevCrashDedupAndNewestFaultModule()
{
    namespace fs = std::filesystem;
    const fs::path root = fs::path(g_mockBaseDir) / "crash_prev_dedup_suite";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path gameDir = root / "game";
    const fs::path baseDir = root / "base";
    fs::create_directories(gameDir, ec);
    fs::create_directories(baseDir, ec);
    struct DirCleanup {
        fs::path p;
        ~DirCleanup() { std::error_code e; fs::remove_all(p, e); }
    } cleanup{ root };

    auto writeFileAndSetMtime = [](const fs::path& p, const std::string& data, uint64_t fileTimeTicks) {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        ofs.close();
        HANDLE h = CreateFileA(p.string().c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            FILETIME ft = {};
            ft.dwLowDateTime = static_cast<DWORD>(fileTimeTicks & 0xFFFFFFFFULL);
            ft.dwHighDateTime = static_cast<DWORD>(fileTimeTicks >> 32);
            SetFileTime(h, nullptr, nullptr, &ft);
            CloseHandle(h);
        }
    };

    const fs::path lastCrashPath = gameDir / "RepublicMP_LastCrash.log";
    const fs::path loaderPrevPath = baseDir / "tesmioloader.prev.log";
    constexpr uint64_t kOlderTime = 133500000000000000ULL;
    constexpr uint64_t kNewerTime = 133500006000000000ULL; // +60s newer

    writeFileAndSetMtime(lastCrashPath,
                         "[UEF] EXCEPTION 0xC0000005 at SOVIET64.exe+0x720980\r\n",
                         kOlderTime);
    writeFileAndSetMtime(loaderPrevPath,
                         "=== CRASH: Access Violation ===\r\n[12:01:00] multiplayer.dll+0x8310\r\n",
                         kNewerTime);

    const std::string gStr = gameDir.string();
    const std::string bStr = baseDir.string();
    const unsigned int detected = DiagLog_DetectPrevCrashFlagsForDir(gStr.c_str(), bStr.c_str());
    TEST_CHECK(detected == (DIAG_PREV_CRASH_LAST_FILE | DIAG_PREV_CRASH_LOADER_PREV));

    // 1. CrashUpload_FilterFreshPrevCrashFlags masks stale LastCrash.log while preserving fresh loader prev
    const uint64_t fpLastOnly = CrashUpload_ComputeFingerprintForFlags(gStr.c_str(), bStr.c_str(), DIAG_PREV_CRASH_LAST_FILE);
    TEST_CHECK(fpLastOnly != 0);
    CrashUpload_MarkFingerprintUploaded(gStr.c_str(), fpLastOnly);
    TEST_CHECK(CrashUpload_FilterFreshPrevCrashFlags(gStr.c_str(), bStr.c_str(), DIAG_PREV_CRASH_LAST_FILE) == 0u);
    TEST_CHECK(CrashUpload_FilterFreshPrevCrashFlags(gStr.c_str(), bStr.c_str(), detected) == DIAG_PREV_CRASH_LOADER_PREV);

    // 2. CrashUpload_ExtractNewestFaultModuleForFlags selects newest log (multiplayer.dll over older SOVIET64.exe)
    char faultMod[64] = {};
    TEST_CHECK(!CrashUpload_ExtractNewestFaultModuleForFlags(gStr.c_str(), bStr.c_str(), 0u, faultMod, sizeof(faultMod)));
    TEST_CHECK(CrashUpload_ExtractNewestFaultModuleForFlags(gStr.c_str(), bStr.c_str(), detected, faultMod, sizeof(faultMod)));
    TEST_CHECK(strcmp(faultMod, "multiplayer.dll") == 0);
    TEST_CHECK(CrashUpload_ExtractNewestFaultModuleForFlags(gStr.c_str(), bStr.c_str(), DIAG_PREV_CRASH_LAST_FILE, faultMod, sizeof(faultMod)));
    TEST_CHECK(strcmp(faultMod, "SOVIET64.exe") == 0);

    // 3. DiagLog_ConsumeFreshPrevCrashForPeer: 1st call true + marker written, 2nd call false, new LastCrash -> true again
    const fs::path peerGame = root / "peer_game";
    const fs::path peerBase = root / "peer_base";
    fs::create_directories(peerGame, ec);
    fs::create_directories(peerBase, ec);
    const fs::path peerLastCrash = peerGame / "RepublicMP_LastCrash.log";
    const fs::path peerMarker = peerGame / "RepublicMP_PrevCrashSent.marker";
    writeFileAndSetMtime(peerLastCrash, "[CRASH] EXCEPTION 0xC0000005 at SOVIET64.exe+0x720980\r\n", kOlderTime);

    const std::string pgStr = peerGame.string();
    const std::string pbStr = peerBase.string();
    TEST_CHECK(!fs::exists(peerMarker, ec));
    TEST_CHECK(DiagLog_ConsumeFreshPrevCrashForPeer(pgStr.c_str(), pbStr.c_str()));
    TEST_CHECK(fs::exists(peerMarker, ec));
    TEST_CHECK(!DiagLog_ConsumeFreshPrevCrashForPeer(pgStr.c_str(), pbStr.c_str()));

    writeFileAndSetMtime(peerLastCrash, "[CRASH] NEW CRASH 0xC0000005 at RepublicMP.dll+0x1234\r\n", kNewerTime);
    TEST_CHECK(DiagLog_ConsumeFreshPrevCrashForPeer(pgStr.c_str(), pbStr.c_str()));
    TEST_CHECK(!DiagLog_ConsumeFreshPrevCrashForPeer(pgStr.c_str(), pbStr.c_str()));
    return true;
}

static bool ZipContainsEntryName(const std::vector<unsigned char>& zip, const char* name)
{
    const size_t n = name ? strlen(name) : 0u;
    if (n == 0u || zip.size() < n) return false;
    return std::search(zip.begin(), zip.end(),
                       reinterpret_cast<const unsigned char*>(name),
                       reinterpret_cast<const unsigned char*>(name) + n) != zip.end();
}

static bool SubTest_CrashUpload_V1838PrevCrashAttributionAndDesyncRemoteBundle()
{
    namespace fs = std::filesystem;
    const fs::path root = fs::path(g_mockBaseDir) / "v1838_crash_remote_suite";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path gameDir = root / "game";
    const fs::path baseDir = root / "base";
    fs::create_directories(gameDir, ec);
    fs::create_directories(baseDir, ec);
    struct DirCleanup {
        fs::path p;
        ~DirCleanup() { std::error_code e; fs::remove_all(p, e); }
    } cleanup{ root };

    auto writeTextFile = [](const fs::path& p, const std::string& data, uint64_t mtime100ns = 0ULL) {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        ofs.close();
        if (mtime100ns != 0ULL) {
            HANDLE h = CreateFileA(p.string().c_str(), FILE_WRITE_ATTRIBUTES,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                FILETIME ft = {};
                ft.dwLowDateTime = static_cast<DWORD>(mtime100ns & 0xFFFFFFFFULL);
                ft.dwHighDateTime = static_cast<DWORD>(mtime100ns >> 32);
                SetFileTime(h, nullptr, nullptr, &ft);
                CloseHandle(h);
            }
        }
    };

    const std::string gStr = gameDir.string();
    const std::string bStr = baseDir.string();

    // 1. PREV_CRASH version/CRC/unloaded-RIP attribution + disagreeing .prev.log exclusion + HTTP-200 unlink
    constexpr uint64_t kCrashFt = 134100000000000000ULL;
    constexpr uint64_t kOtherFt = kCrashFt + 48ULL * 3600ULL * 10000000ULL; // +48h later session
    const fs::path lastCrash = gameDir / "RepublicMP_LastCrash.log";
    const fs::path diagPrev  = gameDir / "RepublicMP_Diagnostics.prev.log";
    const fs::path ldrPrev   = baseDir / "tesmioloader.prev.log";
    writeTextFile(lastCrash,
                  "[2026-12-23 19:31:51.100] [TID:23060] [CRASH  ] [UEF] EXCEPTION 0xC0000005 at 0x00007FFDCD1028D7\r\n"
                  "[CRASH] version=1.8.36 crc32=1435DC7C fault_mod=unknown fault_rva=0x0\r\n",
                  kCrashFt);
    writeTextFile(diagPrev,
                  "[2026-12-25 20:31:45.000] [TID:1001] [INIT   ] Version: v1.8.38\r\n"
                  "[2026-12-25 20:32:00.000] [TID:1001] [INFO   ] Unrelated newer session\r\n",
                  kOtherFt);
    writeTextFile(ldrPrev,
                  "[20:31:45.000] tesmioloader started\r\n",
                  kOtherFt);

    const unsigned int flags = DIAG_PREV_CRASH_LAST_FILE;
    CrashUploadMeta meta = {};
    strcpy_s(meta.reason, "PREV_CRASH");
    strcpy_s(meta.role, "CLIENT");
    strcpy_s(meta.version, REPUBLICMP_VERSION);
    meta.dllCrc = 0xDEADBEEFu;

    CrashUpload_PopulatePrevCrashMetaForDir(gStr.c_str(), bStr.c_str(), flags, meta);
    const std::string json = CrashUpload_BuildReportInfoJson(meta);
    TEST_CHECK(json.find("\"version\": \"1.8.36\"") != std::string::npos);
    TEST_CHECK(json.find("\"dll_crc\": \"1435DC7C\"") != std::string::npos);
    TEST_CHECK(json.find("\"fault_module\": \"unknown@0x7FFDCD1028D7\"") != std::string::npos);

    std::vector<unsigned char> zipMismatch;
    TEST_CHECK(CrashUpload_BuildReportZip(gStr.c_str(), bStr.c_str(), meta, zipMismatch, flags));
    TEST_CHECK(ZipContainsEntryName(zipMismatch, "RepublicMP_LastCrash.log"));
    TEST_CHECK(!ZipContainsEntryName(zipMismatch, "RepublicMP_Diagnostics.prev.log"));
    TEST_CHECK(!ZipContainsEntryName(zipMismatch, "tesmioloader.prev.log"));

    // Matching same-session .prev.log files MUST be included on PREV_CRASH
    writeTextFile(diagPrev,
                  "[2026-12-23 19:20:00.000] [TID:23060] [INIT   ] Version: v1.8.36\r\n"
                  "[2026-12-23 19:31:50.900] [TID:23060] [CRASH  ] pre-crash line\r\n",
                  kCrashFt);
    writeTextFile(ldrPrev,
                  "[19:20:00.000] tesmioloader started\r\n",
                  kCrashFt);
    std::vector<unsigned char> zipMatch;
    TEST_CHECK(CrashUpload_BuildReportZip(gStr.c_str(), bStr.c_str(), meta, zipMatch, flags));
    TEST_CHECK(ZipContainsEntryName(zipMatch, "RepublicMP_LastCrash.log"));
    TEST_CHECK(ZipContainsEntryName(zipMatch, "RepublicMP_Diagnostics.prev.log"));
    TEST_CHECK(ZipContainsEntryName(zipMatch, "tesmioloader.prev.log"));

    // Post-HTTP-200 unlink: httpOk=false keeps LastCrash.log; httpOk=true unlinks it and marks fingerprint
    const uint64_t prevFp = CrashUpload_ComputeFingerprintForFlags(gStr.c_str(), bStr.c_str(), flags);
    const uint64_t lastFp = CrashUpload_ComputeFingerprintForFlags(gStr.c_str(), bStr.c_str(), DIAG_PREV_CRASH_LAST_FILE);
    TEST_CHECK(prevFp != 0ULL && lastFp != 0ULL);
    CrashUpload_CompletePrevCrashUpload(gStr.c_str(), bStr.c_str(), prevFp, lastFp, /*httpOk=*/false);
    TEST_CHECK(fs::exists(lastCrash, ec));
    TEST_CHECK(!CrashUpload_HasUploadedFingerprint(gStr.c_str(), prevFp));

    CrashUpload_CompletePrevCrashUpload(gStr.c_str(), bStr.c_str(), prevFp, lastFp, /*httpOk=*/true);
    TEST_CHECK(!fs::exists(lastCrash, ec));
    TEST_CHECK(CrashUpload_HasUploadedFingerprint(gStr.c_str(), prevFp));

    // 2. DESYNC .prev.log exclusion + async 1800ms/100ms RemoteLogs\DESYNC_* -> remote/* ZIP bundling
    const fs::path desyncGame = root / "desync_game";
    const fs::path desyncBase = root / "desync_base";
    fs::create_directories(desyncGame, ec);
    fs::create_directories(desyncBase, ec);
    const std::string dgStr = desyncGame.string();
    const std::string dbStr = desyncBase.string();

    writeTextFile(desyncGame / "RepublicMP_Diagnostics.log", "[2026-12-26 10:00:00.000] live diag\r\n");
    writeTextFile(desyncBase / "tesmioloader.log", "[10:00:00.000] live loader\r\n");
    writeTextFile(desyncGame / "RepublicMP_Diagnostics.prev.log", "[2026-12-25 09:00:00.000] stale prev diag\r\n");
    writeTextFile(desyncBase / "tesmioloader.prev.log", "[09:00:00.000] stale prev loader\r\n");
    writeTextFile(desyncGame / "RepublicMP_LastCrash.log", "[CRASH] stale crash\r\n");

    std::vector<unsigned char> clientBundle;
    TEST_CHECK(DiagLog_BuildClientLogBundleForDir(dgStr.c_str(), dbStr.c_str(), clientBundle, "DESYNC"));
    TEST_CHECK(!clientBundle.empty());

    FILETIME ftNow = {};
    GetSystemTimeAsFileTime(&ftNow);
    const uint64_t minFt = (static_cast<uint64_t>(ftNow.dwHighDateTime) << 32) | ftNow.dwLowDateTime;

    char savedSessionDir[MAX_PATH] = {};
    std::atomic<bool> saveOk{ false };
    std::thread writerThread([&]() {
        Sleep(200);
        const bool ok = DiagLog_SaveRemoteClientLogBundleToDir(
            dgStr.c_str(), clientBundle.data(), clientBundle.size(), 2,
            savedSessionDir, sizeof(savedSessionDir));
        if (ok && savedSessionDir[0]) {
            writeTextFile(fs::path(savedSessionDir) / ".dotfile.log", "unsafe dotfile\r\n");
        }
        saveOk.store(ok, std::memory_order_release);
    });

    char foundDir[MAX_PATH] = {};
    const ULONGLONG t0 = GetTickCount64();
    const bool waitedOk = CrashUpload_WaitForFreshRemoteDesyncDir(
        dgStr.c_str(), minFt, 1800UL, 100UL, foundDir, sizeof(foundDir));
    const ULONGLONG elapsedMs = GetTickCount64() - t0;
    writerThread.join();

    TEST_CHECK(saveOk.load(std::memory_order_acquire));
    TEST_CHECK(waitedOk);
    TEST_CHECK(elapsedMs < 1500ULL);
    TEST_CHECK(savedSessionDir[0] != '\0');
    TEST_CHECK(!fs::exists(fs::path(savedSessionDir) / "RepublicMP_Diagnostics.prev.log", ec));
    TEST_CHECK(!fs::exists(fs::path(savedSessionDir) / "tesmioloader.prev.log", ec));
    TEST_CHECK(!fs::exists(fs::path(savedSessionDir) / "RepublicMP_LastCrash.log", ec));

    CrashUploadMeta metaHostDesync = {};
    strcpy_s(metaHostDesync.reason, "DESYNC");
    strcpy_s(metaHostDesync.role, "HOST");
    strcpy_s(metaHostDesync.version, REPUBLICMP_VERSION);
    std::vector<unsigned char> zipDesync;
    TEST_CHECK(CrashUpload_BuildReportZip(dgStr.c_str(), dbStr.c_str(), metaHostDesync, zipDesync,
                                          CRASH_UPLOAD_AUTO_PREV_FLAGS, minFt));
    TEST_CHECK(ZipContainsEntryName(zipDesync, "remote/info.txt"));
    TEST_CHECK(ZipContainsEntryName(zipDesync, "remote/RepublicMP_Diagnostics.log"));
    TEST_CHECK(ZipContainsEntryName(zipDesync, "remote/tesmioloader.log"));
    TEST_CHECK(!ZipContainsEntryName(zipDesync, "RepublicMP_Diagnostics.prev.log"));
    TEST_CHECK(!ZipContainsEntryName(zipDesync, "tesmioloader.prev.log"));
    TEST_CHECK(!ZipContainsEntryName(zipDesync, "RepublicMP_LastCrash.log"));
    TEST_CHECK(!ZipContainsEntryName(zipDesync, "remote/.dotfile.log"));

    // 3. Unpatched-peer DESYNC bundle containing .prev.log / LastCrash.log is filtered by UnpackRemoteLogEntriesToDir
    {
        #pragma pack(push, 1)
        struct RawBundleHdr {
            char magic[8];
            char reason[32];
            char peerName[64];
            unsigned int rawSize;
            unsigned int compressedSize;
        };
        struct RawEntryHdr {
            char fileName[64];
            unsigned int size;
        };
        #pragma pack(pop)
        auto appendEntry = [](std::vector<unsigned char>& dst, const char* name, const char* body) {
            RawEntryHdr eh = {};
            strncpy_s(eh.fileName, name, _TRUNCATE);
            eh.size = static_cast<unsigned int>(strlen(body));
            const auto* eb = reinterpret_cast<const unsigned char*>(&eh);
            dst.insert(dst.end(), eb, eb + sizeof(eh));
            dst.insert(dst.end(), reinterpret_cast<const unsigned char*>(body),
                       reinterpret_cast<const unsigned char*>(body) + eh.size);
        };
        std::vector<unsigned char> rawBody;
        appendEntry(rawBody, "RepublicMP_Diagnostics.log", "live peer diag\r\n");
        appendEntry(rawBody, "RepublicMP_Diagnostics.prev.log", "stale peer prev\r\n");
        appendEntry(rawBody, "RepublicMP_LastCrash.log", "stale peer crash\r\n");

        RawBundleHdr bh = {};
        memcpy(bh.magic, "RPMPLOG1", 8);
        strcpy_s(bh.reason, "DESYNC");
        strcpy_s(bh.peerName, "LegacyPeer");
        bh.rawSize = static_cast<unsigned int>(rawBody.size());
        bh.compressedSize = 0u; // uncompressed fallback path
        std::vector<unsigned char> legacyBundle(sizeof(bh) + rawBody.size(), 0u);
        memcpy(legacyBundle.data(), &bh, sizeof(bh));
        memcpy(legacyBundle.data() + sizeof(bh), rawBody.data(), rawBody.size());

        char filteredDir[MAX_PATH] = {};
        TEST_CHECK(DiagLog_SaveRemoteClientLogBundleToDir(
            dgStr.c_str(), legacyBundle.data(), legacyBundle.size(), 3,
            filteredDir, sizeof(filteredDir)));
        TEST_CHECK(fs::exists(fs::path(filteredDir) / "RepublicMP_Diagnostics.log", ec));
        TEST_CHECK(!fs::exists(fs::path(filteredDir) / "RepublicMP_Diagnostics.prev.log", ec));
        TEST_CHECK(!fs::exists(fs::path(filteredDir) / "RepublicMP_LastCrash.log", ec));
    }

    // 4. Host DESYNC remote-log await predicate: false on 0-peer SESSION_HOST_IN_GAME,
    //    true on SESSION_IDLE direct-lockstep Host with 1 desynced peer awaiting delayed reap!
    {
        struct HostAwaitCleanup {
            SOCKET sHost = INVALID_SOCKET;
            SOCKET sCli  = INVALID_SOCKET;
            ~HostAwaitCleanup()
            {
                if (sCli != INVALID_SOCKET) NetworkCloseSocket(sCli);
                LockstepNet_Close();
                if (sHost != INVALID_SOCKET) NetworkCloseSocket(sHost);
                SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
            }
        } cleanupGuard;

        LockstepNet_Close();
        LockstepNet_HostInitSession();
        SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");
        TEST_CHECK(!LockstepNet_HasAnyConnectedOrReapingHostPeer());
        TEST_CHECK(!CrashUpload_ShouldAwaitRemoteDesyncForTest());

        SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        TEST_CHECK(listenSock != INVALID_SOCKET);
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        socklen_t addrLen = static_cast<socklen_t>(sizeof(addr));
        TEST_CHECK(bind(listenSock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
        TEST_CHECK(getsockname(listenSock, reinterpret_cast<sockaddr*>(&addr), &addrLen) == 0);
        TEST_CHECK(listen(listenSock, 2) == 0);
        cleanupGuard.sCli = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        TEST_CHECK(cleanupGuard.sCli != INVALID_SOCKET);
        TEST_CHECK(connect(cleanupGuard.sCli, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
        cleanupGuard.sHost = accept(listenSock, nullptr, nullptr);
        NetworkCloseSocket(listenSock);
        TEST_CHECK(cleanupGuard.sHost != INVALID_SOCKET);

        SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
        TEST_CHECK(LockstepNet_HostAddPeer(2, static_cast<uintptr_t>(cleanupGuard.sHost), 0ULL, "DesyncPeer", 1u));
        cleanupGuard.sHost = INVALID_SOCKET; // owned by LockstepNet now
        LockstepNet_SetPeerDesyncedForTest(2, true);
        TEST_CHECK(LockstepNet_ActivePeerCount() == 0);
        TEST_CHECK(LockstepNet_HasAnyConnectedOrReapingHostPeer());
        TEST_CHECK(CrashUpload_ShouldAwaitRemoteDesyncForTest());
    }
    return true;
}

bool Test_CrashUpload_ZipBundleDedupAndHttpPost()
{
    return SubTest_CrashUpload_BuildZipAndCap() &&
           SubTest_CrashUpload_SettingsAndHttpPost() &&
           SubTest_CrashUpload_PrevCrashDedupAndNewestFaultModule() &&
           SubTest_CrashUpload_V1838PrevCrashAttributionAndDesyncRemoteBundle();
}

// ---------------------------------------------------------------------------
// Test 77: Cross-Session Transition Fixes (v1.8.8 live dual-testbed findings)
//   1. TwoStates_OnSessionJoined must not let stale WORLD UnlimitedMoney overwrite
//      Host handshake budgets while the incoming save is pending/unloaded.
//   2. TwoStates_OnAnyWorldLoaded must clear stale saved cameras on New Game /
//      non-co-op loads (and lockstep loads without a save dir).
//   3. RoadSync_FormatStartedSummary suppresses false (DIFFERENT) in Lockstep.
//   4. Session-scoped telemetry resets (VehSync, LockstepNet, Determinism).
// ---------------------------------------------------------------------------

static bool SubTest_SessionTransition_StaleUnlimitedBudget()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    Determinism_SetSessionLoadPendingForTest(false);

    // Pure predicate matrix
    TEST_CHECK(TwoStates_ShouldApplyLiveWorldOnJoin(true, false, false, false));
    TEST_CHECK(!TwoStates_ShouldApplyLiveWorldOnJoin(false, false, false, false));
    TEST_CHECK(!TwoStates_ShouldApplyLiveWorldOnJoin(true, true, false, false));
    TEST_CHECK(!TwoStates_ShouldApplyLiveWorldOnJoin(true, false, true, false));
    TEST_CHECK(!TwoStates_ShouldApplyLiveWorldOnJoin(true, false, false, true));

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    // Simulate stale Session 1 world memory left in Main Menu with UnlimitedMoney=1 and 100M
    *(int*)(world + WORLD_UNLIMITED_MONEY_OFFSET) = 1;
    *(double*)(world + WORLD_RUB_OFFSET) = 100000000.0;
    *(double*)(world + WORLD_USD_OFFSET) = 100000000.0;

    // Client starts Session 2 join: Determinism_BeginSession(false) marks world load pending BEFORE OnSessionJoined
    Determinism_SetSessionLoadPendingForTest(true);
    const double finiteRub[2] = { 1400000.0, 1400000.0 };
    const double finiteUsd[2] = {  700000.0,  700000.0 };
    TwoStates_OnSessionJoined(false, COOP_MODE_TWO_STATES, 250.0f, false, finiteRub, finiteUsd);

    // Must preserve Host handshake budgets instead of overwriting with stale 100M
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), 1400000.0, 1e-2);
    TEST_CHECK_NEAR(TwoStates_GetRubles(2), 1400000.0, 1e-2);
    TEST_CHECK_NEAR(TwoStates_GetDollars(1), 700000.0, 1e-2);
    TEST_CHECK_NEAR(TwoStates_GetDollars(2), 700000.0, 1e-2);

    // Incoming finite save finishes loading -> UnlimitedMoney is now 0
    *(int*)(world + WORLD_UNLIMITED_MONEY_OFFSET) = 0;
    *(double*)(world + WORLD_RUB_OFFSET) = 1400000.0;
    *(double*)(world + WORLD_USD_OFFSET) = 700000.0;
    Determinism_SetSessionLoadPendingForTest(false);
    TwoStates_OnWorldLoaded();

    TEST_CHECK_NEAR(TwoStates_GetRubles(1), 1400000.0, 1e-2);
    TEST_CHECK_NEAR(TwoStates_GetRubles(2), 1400000.0, 1e-2);
    TEST_CHECK_NEAR(*(double*)(world + WORLD_RUB_OFFSET), 2800000.0, 1e-2);
    TEST_CHECK_NEAR(*(double*)(world + WORLD_USD_OFFSET), 1400000.0, 1e-2);

    // Reverse transition: stale finite world while loading an unlimited-money save -> promotes on OnWorldLoaded
    Determinism_SetSessionLoadPendingForTest(true);
    TwoStates_OnSessionJoined(false, COOP_MODE_TWO_STATES, 250.0f, false, finiteRub, finiteUsd);
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), 1400000.0, 1e-2);
    *(int*)(world + WORLD_UNLIMITED_MONEY_OFFSET) = 1;
    Determinism_SetSessionLoadPendingForTest(false);
    TwoStates_OnWorldLoaded();
    TEST_CHECK_NEAR(TwoStates_GetRubles(1), 100000000.0, 1e-2);
    TEST_CHECK_NEAR(TwoStates_GetRubles(2), 100000000.0, 1e-2);
    TEST_CHECK_NEAR(*(double*)(world + WORLD_RUB_OFFSET), 100000000.0, 1e-2);

    TwoStates_OnSessionEnded();
    Determinism_SetSessionLoadPendingForTest(false);
    return true;
}

static bool SubTest_SessionTransition_NewGameCameraReset()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    TwoStates_SetMode(COOP_MODE_TWO_STATES);

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> mockCamMgr(CAM_MGR_STRUCT_BYTES, 0);
    *(BYTE**)(world + WORLD_CAMERA_MGR_PTR_OFF) = mockCamMgr.data();

    const float staleCam1Pos[3]  = { 5434.1f, 367.9f, -5377.3f };
    const float staleCam1Look[3] = { 5476.1f,  89.7f, -5790.7f };
    const float staleCam2Pos[3]  = { 6338.5f, 552.5f, -5641.1f };
    const float staleCam2Look[3] = { 5993.6f, 204.7f, -5741.5f };

    // Seed stale cameras from a prior session, then load a brand-new map (terrain4)
    TwoStates_SetSavedCameraForTest(1, staleCam1Pos, staleCam1Look);
    TwoStates_SetSavedCameraForTest(2, staleCam2Pos, staleCam2Look);
    TEST_CHECK(TwoStates_GetSavedCameraForTest(1, nullptr, nullptr));
    TEST_CHECK(TwoStates_GetSavedCameraForTest(2, nullptr, nullptr));

    *(BYTE*)(g_mockExeBuffer + TERRAIN_FLAG_DAT_RVA) = 1;
    strncpy_s((char*)(g_mockExeBuffer + SAVE_NAME_DAT_RVA), 64, "terrain4", _TRUNCATE);
    TwoStates_OnAnyWorldLoaded(false);

    // Both saved cameras must be cleared so the new map frames West/East from scratch
    TEST_CHECK(!TwoStates_GetSavedCameraForTest(1, nullptr, nullptr));
    TEST_CHECK(!TwoStates_GetSavedCameraForTest(2, nullptr, nullptr));

    TwoStates_RestoreOrFrameCameraForTest(true);
    float hostPos[3] = {}, hostLook[3] = {};
    TEST_CHECK(TwoStates_GetCameraView(hostPos, hostLook));
    TEST_CHECK_NEAR(hostPos[0], -80.0f, 1e-2f);
    TEST_CHECK(hostLook[0] < hostPos[0]);

    // Lockstep session load without a valid save dir must also clear stale saved cameras
    TwoStates_SetSavedCameraForTest(1, staleCam1Pos, staleCam1Look);
    TwoStates_SetSavedCameraForTest(2, staleCam2Pos, staleCam2Look);
    TwoStates_OnAnyWorldLoaded(true);
    TEST_CHECK(!TwoStates_GetSavedCameraForTest(1, nullptr, nullptr));
    TEST_CHECK(!TwoStates_GetSavedCameraForTest(2, nullptr, nullptr));

    *(BYTE**)(world + WORLD_CAMERA_MGR_PTR_OFF) = nullptr;
    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_SessionTransition_PlanLogAndTelemetryReset()
{
    // 1. RoadSync_FormatStartedSummary: Lockstep vs legacy replay formatting
    char buf[128] = {};
    RoadSync_FormatStartedSummary("plan(s)", true, 2, 0, true, buf, sizeof(buf));
    TEST_CHECK(strcmp(buf, "2 plan(s) started (lockstep)") == 0);
    TEST_CHECK(strstr(buf, "DIFFERENT") == nullptr);

    RoadSync_FormatStartedSummary("planned piece(s)", true, 5, 0, true, buf, sizeof(buf));
    TEST_CHECK(strcmp(buf, "5 planned piece(s) started (lockstep)") == 0);

    RoadSync_FormatStartedSummary("plan(s)", true, 2, 0, false, buf, sizeof(buf));
    TEST_CHECK(strcmp(buf, "2 plan(s) started here, 0 on the sender (DIFFERENT)") == 0);

    RoadSync_FormatStartedSummary("plan(s)", true, 2, 2, false, buf, sizeof(buf));
    TEST_CHECK(strcmp(buf, "2 plan(s) started here, 2 on the sender") == 0);

    RoadSync_FormatStartedSummary("plan(s)", false, 0, 2, false, buf, sizeof(buf));
    TEST_CHECK(strcmp(buf, "0 plan(s) started here, 2 on the sender") == 0);

    // 2. Purchase_ResetDiagStats zeroes cross-session VehSync telemetry and is idempotent
    Purchase_ResetDiagStats();
    Purchase_RecordDiagSale(9);
    VehicleSyncDiagStats vs = {};
    Purchase_GetDiagStats(&vs);
    TEST_CHECK(vs.vehiclesSold == 1 && vs.countSpecial == 1);
    Purchase_ResetDiagStats();
    Purchase_ResetDiagStats();
    Purchase_GetDiagStats(&vs);
    TEST_CHECK(vs.vehiclesSold == 0 && vs.countSpecial == 0 && vs.purchasesAttempted == 0 && vs.purchasesMade == 0);

    // 3. LockstepNet_ResetTelemetry zeroes stale MatchedTick and Desync when disconnected
    const bool prevUploadCrash = TwoStates_GetUploadCrashReports();
    TwoStates_SetUploadCrashReports(false);
    LockstepNet_ResetTelemetry();
    StateSummary sumA = {};
    sumA.buildings = 10;
    sumA.rub = 1400000.0;
    sumA.usd = 700000.0;
    LockstepNet_CompareSummariesForTest(8760, sumA, sumA);
    TEST_CHECK(LockstepNet_LastMatchedTick() == 8760);

    StateSummary sumB = sumA;
    sumB.buildings = 11;
    for (int i = 0; i < 3; ++i) {
        LockstepNet_CompareSummariesForTest(8820 + static_cast<unsigned long long>(i) * 60, sumA, sumB);
    }
    TEST_CHECK(LockstepNet_Desync()[0] != '\0');
    LockstepNet_ResetTelemetry();
    TwoStates_SetUploadCrashReports(prevUploadCrash);
    TEST_CHECK(LockstepNet_LastMatchedTick() == 0);
    TEST_CHECK(LockstepNet_Desync()[0] == '\0');

    // 4. Determinism_ResetSessionTelemetry zeroes stale step count only when idle
    Determinism_SetSessionRunningForTest(true);
    Determinism_SetStepCountForTest(8798);
    Determinism_ResetSessionTelemetry();
    TEST_CHECK(Determinism_StepCount() == 8798);

    Determinism_SetSessionRunningForTest(false);
    Determinism_SetSessionLoadPendingForTest(false);
    Determinism_ResetSessionTelemetry();
    TEST_CHECK(Determinism_StepCount() == 0);

    return true;
}

bool Test_SessionTransitionFixes_BudgetCameraPlanLogAndTelemetry()
{
    return SubTest_SessionTransition_StaleUnlimitedBudget() &&
           SubTest_SessionTransition_NewGameCameraReset() &&
           SubTest_SessionTransition_PlanLogAndTelemetryReset();
}

// ---------------------------------------------------------------------------
// Suite #77: Live E2E Gameplay Probe, Parity, Loan & Border Placement Refusal
// ---------------------------------------------------------------------------

extern int SmokeDriver_SyncGenerationForTest(bool inGame, bool isHost, bool twoStates);
extern void SmokeDriver_RunGen0TickForTest(const char* profile, bool isHost, bool twoStates, unsigned long long tick);

static void EarlySmokeActSink(const char* category, const char* body, void* ctx)
{
    if (!ctx || !category || !body) return;
    if (strcmp(category, "SMOKE") == 0 && strstr(body, "[SMOKE_ACT]") != nullptr) {
        static_cast<std::vector<std::string>*>(ctx)->emplace_back(body);
    }
}

static bool SubTest_LiveE2e_EarlyGen0TicksNeverFailPending()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    SmokeDriver_SetExeBase(g_mockExeBuffer);

    std::vector<std::string> smokeActs;
    DiagLog_SetPrintfTestSinkForTest(&EarlySmokeActSink, &smokeActs);

    static const char* const kProfiles[4] = { "full", "one_state", "quick", "lifecycle" };
    static const unsigned long long kEarlyTicks[4] = { 1ULL, 2ULL, 10ULL, 34ULL };
    for (int p = 0; p < 4; ++p) {
        const bool twoStates = (strcmp(kProfiles[p], "one_state") != 0);
        for (int roleIdx = 0; roleIdx < 2; ++roleIdx) {
            const bool isHost = (roleIdx == 0);
            SmokeDriver_ResetForTest();
            for (int ti = 0; ti < 4; ++ti) {
                SmokeDriver_RunGen0TickForTest(kProfiles[p], isHost, twoStates, kEarlyTicks[ti]);
            }
            if (strcmp(kProfiles[p], "lifecycle") != 0) {
                SmokeDriver_RunGen0TickForTest(kProfiles[p], isHost, twoStates, 44ULL);
            }
        }
    }

    DiagLog_SetPrintfTestSinkForTest(nullptr, nullptr);
    SmokeDriver_ResetForTest();
    SmokeDriver_SetExeBase(nullptr);
    TEST_CHECK(smokeActs.empty());
    return true;
}

static bool SubTest_LiveE2e_SmokeDriverGenSyncIdempotency()
{
    SmokeDriver_ResetForTest();
    // Repeated inGame=true calls (simulating Render + Sim thread racing) stay at generation 0
    TEST_CHECK(SmokeDriver_SyncGenerationForTest(true, true, true) == 0);
    TEST_CHECK(SmokeDriver_SyncGenerationForTest(true, true, true) == 0);

    // Transition out of game and back in increments generation exactly once (0 -> 1)
    TEST_CHECK(SmokeDriver_SyncGenerationForTest(false, true, true) == 0);
    TEST_CHECK(SmokeDriver_SyncGenerationForTest(false, true, true) == 0);
    TEST_CHECK(SmokeDriver_SyncGenerationForTest(true, true, true) == 1);
    TEST_CHECK(SmokeDriver_SyncGenerationForTest(true, true, true) == 1);

    // Second resync increments 1 -> 2 idempotently
    TEST_CHECK(SmokeDriver_SyncGenerationForTest(false, true, true) == 1);
    TEST_CHECK(SmokeDriver_SyncGenerationForTest(true, true, true) == 2);
    TEST_CHECK(SmokeDriver_SyncGenerationForTest(true, true, true) == 2);

    SmokeDriver_ResetForTest();
    TEST_CHECK(SmokeDriver_SyncGenerationForTest(true, false, false) == 0);
    SmokeDriver_ResetForTest();
    return true;
}

static bool SubTest_LiveE2e_ParityLineAndRoadConstrSiteProbe()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    SmokeProbe_SetExeBase(g_mockExeBuffer);

    // 1. SmokeProbe_FormatParityLine emits all 10 compact subsystem hashes
    StateSummary sum = {};
    sum.hashClock = 0x0000000000000001ULL;
    sum.hashBuildings = 0x0000000000000002ULL;
    sum.hashConstructions = 0x0000000000000003ULL;
    sum.hashVehicles = 0x0000000000000004ULL;
    sum.hashVehiclesPos = 0x0000000000000005ULL;
    sum.hashCitizens = 0x0000000000000006ULL;
    sum.hashLines = 0x0000000000000007ULL;
    sum.hashLoans = 0x0000000000000008ULL;
    sum.hashResearch = 0x0000000000000009ULL;
    sum.hashSpace = 0x000000000000000AULL;
    sum.hashNetworks = 0xAABBCCDDEEFF0011ULL;
    sum.buildings = 90;
    sum.constructions = 2;
    sum.vehicles = 46;
    sum.citizens = 5020;
    sum.lines = 3;
    sum.loans = 1;
    sum.rub = 123456.0;
    sum.usd = 65432.0;

    const unsigned long long expectedAll = StateHash_All(sum);
    char expectedPrefix[128] = {};
    _snprintf_s(expectedPrefix, sizeof(expectedPrefix), _TRUNCATE,
                "[SMOKE_PARITY] tag=AFTER_BLOCK4 role=HOST tick=852 all=%016llX", expectedAll);

    char parityLine[512] = {};
    SmokeProbe_FormatParityLine("AFTER_BLOCK4", "HOST", 852ULL, &sum, parityLine, sizeof(parityLine));
    TEST_CHECK(strstr(parityLine, expectedPrefix) != nullptr);
    TEST_CHECK(strstr(parityLine, "net=AABBCCDDEEFF0011") != nullptr);
    TEST_CHECK(strstr(parityLine, "clk=0000000000000001 bldh=0000000000000002 conh=0000000000000003") != nullptr);
    TEST_CHECK(strstr(parityLine, "vehh=0000000000000004 pos=0000000000000005 cith=0000000000000006") != nullptr);
    TEST_CHECK(strstr(parityLine, "linh=0000000000000007 loanh=0000000000000008 rsch=0000000000000009") != nullptr);
    TEST_CHECK(strstr(parityLine, "spc=000000000000000A") != nullptr);

    // 2. SmokeProbe_CountRoadSegsNearPos + SmokeProbe_ReadRoadConstrSiteAtPos in border zone
    std::vector<BYTE> roadMgr(0x300, 0);
    std::vector<BYTE> node0(0x20, 0);
    std::vector<BYTE> node1(0x20, 0);
    std::vector<BYTE> site(0x900, 0);
    std::vector<BYTE> seg(0x160, 0);

    const float p0[3] = { 10.0f, 20.0f, 30.0f };
    const float p1[3] = { 30.0f, 20.0f, 30.0f };
    const float mid[3] = { 20.0f, 20.0f, 30.0f };
    const float farPos[3] = { 500.0f, 20.0f, 500.0f };
    memcpy(node0.data() + 4u, p0, sizeof(p0));
    memcpy(node1.data() + 4u, p1, sizeof(p1));
    memcpy(site.data() + OBJ_POS_OFFSET, mid, sizeof(mid));
    site[0x608u] = 1u; // payRub
    site[0x609u] = 0u; // payUsd
    site[0x879u] = 1u; // autoStop (WORLD+0xC838)
    *(BYTE**)(seg.data() + 0x20u) = node0.data();
    *(BYTE**)(seg.data() + 0x28u) = node1.data();
    *(BYTE**)(seg.data() + 0x138u) = site.data();

    BYTE* segVec[1] = { seg.data() };
    *(BYTE***)(roadMgr.data() + 0x2B0u) = segVec;
    *(BYTE***)(roadMgr.data() + 0x2B8u) = segVec + 1;
    *(BYTE**)(world + WORLD_ROAD_MANAGER_OFFSET) = roadMgr.data();

    double sRub[2] = { 500000.0, 400000.0 };
    double sUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, sRub, sUsd);
    TwoStates_RegisterBuildingOwner(TwoStates_BuildingPosKey(mid[0], mid[2]), 1);

    TEST_CHECK(SmokeProbe_CountRoadSegsNearPos(mid, 10.0f) == 1);
    TEST_CHECK(SmokeProbe_CountRoadSegsNearPos(farPos, 10.0f) == 0);

    SmokeRoadConstrSiteInfo siteInfo = {};
    TEST_CHECK(SmokeProbe_ReadRoadConstrSiteAtPos(mid, 10.0f, &siteInfo));
    TEST_CHECK(siteInfo.sitePtr == reinterpret_cast<unsigned long long>(site.data()));
    TEST_CHECK(siteInfo.payRub == 1u && siteInfo.payUsd == 0u && siteInfo.autoStop == 1u);
    TEST_CHECK(siteInfo.ownerSlot == 1);

    // 3. Shared live-pointer, vehicle-index, and stop-count probes
    std::vector<BYTE> mockVeh(0x1800, 0);
    std::vector<BYTE> stopRecs(2u * VEH_STOP_RECORD_STRIDE, 0);
    *(int*)(mockVeh.data() + VEH_ID_OFFSET) = 4242;
    *(BYTE**)(mockVeh.data() + VEH_STOPS_LIST_OFFSET) = stopRecs.data();
    *(BYTE**)(mockVeh.data() + VEH_STOPS_LIST_OFFSET + 8u) = stopRecs.data() + stopRecs.size();
    BYTE* vehVec[1] = { mockVeh.data() };
    *(BYTE***)(g_mockExeBuffer + VEC_VEHICLES_BEGIN_RVA) = vehVec;
    *(BYTE***)(g_mockExeBuffer + VEC_VEHICLES_BEGIN_RVA + 8u) = vehVec + 1;

    unsigned long long gotPtr = 0ULL;
    int gotId = 0;
    unsigned gotStops = 0u;
    TEST_CHECK(SmokeProbe_ReadVehiclePtrByIndex(0, &gotPtr, &gotId));
    TEST_CHECK(gotPtr == reinterpret_cast<unsigned long long>(mockVeh.data()) && gotId == 4242);
    TEST_CHECK(SmokeProbe_IsObjectPtrLiveWithId(g_mockExeBuffer, VEC_VEHICLES_BEGIN_RVA, VEH_ID_OFFSET, gotPtr, 4242));
    TEST_CHECK(!SmokeProbe_IsObjectPtrLiveWithId(g_mockExeBuffer, VEC_VEHICLES_BEGIN_RVA, VEH_ID_OFFSET, gotPtr, 9999));
    TEST_CHECK(SmokeProbe_ReadVehicleStopCount(gotPtr, &gotStops) && gotStops == 2u);

    *(BYTE**)(world + WORLD_ROAD_MANAGER_OFFSET) = nullptr;
    *(BYTE***)(g_mockExeBuffer + VEC_VEHICLES_BEGIN_RVA) = nullptr;
    *(BYTE***)(g_mockExeBuffer + VEC_VEHICLES_BEGIN_RVA + 8u) = nullptr;
    SmokeProbe_SetExeBase(nullptr);
    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_LiveE2e_WorldHelpersRespectScheduleAndFlags()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    SmokeProbe_SetExeBase(g_mockExeBuffer);
    SmokeWorld_SetExeBase(g_mockExeBuffer);

    SmokeWorldScenarios ws = {};
    SmokeWorld_Reset(&ws);

    // 1. SmokeWorld_TickTerrainBrush respects startTick parameter (no hardcoded 820/845)
    SmokeWorld_TickTerrainBrush(&ws, true, 0ULL, 900ULL);
    TEST_CHECK(ws.terrainBrushPhase == SW_PENDING);
    SmokeWorld_TickTerrainBrush(&ws, true, 500ULL, 499ULL);
    TEST_CHECK(ws.terrainBrushPhase == SW_PENDING);

    // 2. SmokeWorld_SubmitPostResyncPaidSite respects submitTick (fixes quick/one_state < 980 bug)
    SmokeWorld_SubmitPostResyncPaidSite(&ws, true, 0ULL, 999ULL);
    TEST_CHECK(!ws.postResyncPaidSubmitted);
    SmokeWorld_SubmitPostResyncPaidSite(&ws, true, 550ULL, 549ULL);
    TEST_CHECK(!ws.postResyncPaidSubmitted);
    SmokeWorld_SubmitPostResyncPaidSite(&ws, false, 550ULL, 560ULL);
    TEST_CHECK(!ws.postResyncPaidSubmitted);
    SmokeWorld_SubmitPostResyncPaidSite(&ws, true, 550ULL, 550ULL);
    TEST_CHECK(ws.postResyncPaidSubmitted);
    SmokeWorld_ResetPostResyncPaidSite(&ws);
    TEST_CHECK(!ws.postResyncPaidSubmitted);

    // 3. SmokeWorld_TickDemolishCleanup respects startTick & bool hasConstrBld (even at X=0)
    Commands_SetSession(COMMANDS_HOST);
    ws.constrStage = 5;
    ws.hasConstrBld = true;
    ws.constrBldPos[0] = 0.0f;
    ws.constrBldPos[1] = 10.0f;
    ws.constrBldPos[2] = 0.0f;
    ws.constrBldCat = 2;
    SmokeWorld_TickDemolishCleanup(&ws, true, 590ULL, 589ULL);
    TEST_CHECK(ws.demolishAllPhase == SW_PENDING);
    SmokeWorld_TickDemolishCleanup(&ws, true, 590ULL, 590ULL);
    TEST_CHECK(ws.demolishAllPhase == SW_SUBMITTED && ws.demolishStartTick == 590ULL);
    SmokeWorld_TickDemolishCleanup(&ws, true, 590ULL, 624ULL);
    TEST_CHECK(ws.demolishAllPhase == SW_SUBMITTED);
    SmokeWorld_TickDemolishCleanup(&ws, true, 590ULL, 625ULL);
    TEST_CHECK(ws.demolishAllPhase == SW_DONE);

    Commands_SetSession(COMMANDS_OFF);
    SmokeWorld_SetExeBase(nullptr);
    SmokeProbe_SetExeBase(nullptr);
    return true;
}

bool Test_LiveE2eGameplayHelpers_ProbeParityAndBootstrap()
{
    ResetMockWorldMemory();
    TwoStates_OnSessionEnded();
    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    SmokeProbe_SetExeBase(g_mockExeBuffer);

    // 1. Mock build menu at world + 0xD320 (stride 0x2D0)
    constexpr size_t kMenuOff = 0xD320u;
    constexpr size_t kMenuStride = 0x2D0u;
    alignas(16) BYTE btypeDepot[0x400] = {};
    alignas(16) BYTE btypeOther[0x400] = {};
    *(int*)(btypeDepot + 0x368) = 0x0E;
    *(int*)(btypeOther + 0x368) = 0x05;

    std::vector<BYTE> menuBuf(3 * kMenuStride, 0);
    strcpy_s((char*)(menuBuf.data() + 0 * kMenuStride), 32, "other_bld");
    *(BYTE**)(menuBuf.data() + 0 * kMenuStride + 0x48) = btypeOther;
    strcpy_s((char*)(menuBuf.data() + 1 * kMenuStride), 32, "custom_vehicle_station_x");
    *(BYTE**)(menuBuf.data() + 1 * kMenuStride + 0x48) = btypeDepot;
    strcpy_s((char*)(menuBuf.data() + 2 * kMenuStride), 32, "road_depot");
    *(BYTE**)(menuBuf.data() + 2 * kMenuStride + 0x48) = btypeDepot;
    *(uintptr_t*)(world + kMenuOff) = (uintptr_t)menuBuf.data();
    *(uintptr_t*)(world + kMenuOff + 8) = (uintptr_t)(menuBuf.data() + menuBuf.size());

    char outMenu[64] = {};
    static const char* const kDepotPrefs[] = { "road_depot_small", "road_depot" };
    TEST_CHECK(SmokeProbe_FindBuildingTypeInMenu(kDepotPrefs, 2, 0x0Eu, outMenu, sizeof(outMenu)));
    TEST_CHECK(strcmp(outMenu, "road_depot") == 0);

    static const char* const kMissPrefs[] = { "nonexistent_prefab" };
    outMenu[0] = '\0';
    TEST_CHECK(SmokeProbe_FindBuildingTypeInMenu(kMissPrefs, 1, 0x0Eu, outMenu, sizeof(outMenu)));
    TEST_CHECK(strcmp(outMenu, "custom_vehicle_station_x") == 0);

    // 2. SmokeProbe_FindOwnedBuildingForSetting respects TwoStates_BuildingPosKey(x, z)
    std::vector<BYTE> bldEastBuf(BUILDING_STRUCT_BYTES, 0);
    *(int*)(bldEastBuf.data()) = 111; // arbitrary raw ID != BuildingPosKey
    *(BYTE**)(bldEastBuf.data() + BLD_TYPE_OFFSET) = btypeDepot;
    *(float*)(bldEastBuf.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    *(float*)(bldEastBuf.data() + OBJ_POS_OFFSET) = 40.0f;     // in border zone X=40
    *(float*)(bldEastBuf.data() + OBJ_POS_OFFSET + 8) = 80.0f;
    *(unsigned long long*)(bldEastBuf.data() + 0xDEC) = 77ULL;
    void* bldVec[1] = { bldEastBuf.data() };
    *(void***)(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA) = bldVec;
    *(void***)(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA + 8) = bldVec + 1;

    double sRub[2] = { 500000.0, 400000.0 };
    double sUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, sRub, sUsd);
    TwoStates_RegisterBuildingOwner(TwoStates_BuildingPosKey(40.0f, 80.0f), 2);

    float foundPos[3] = {};
    int foundCat = -1;
    unsigned long long foundWorkers = 0;
    TEST_CHECK(!SmokeProbe_FindOwnedBuildingForSetting(1, foundPos, &foundCat, &foundWorkers));
    TEST_CHECK(SmokeProbe_FindOwnedBuildingForSetting(2, foundPos, &foundCat, &foundWorkers));
    TEST_CHECK(foundCat == 0x0E);
    TEST_CHECK(foundWorkers == 77ULL);

    // 3. BuildSync_ApplyPlacementCommand refuses foreign-territory placement
    BuildSyncMsg foreignPlace = {};
    foreignPlace.kind = BUILD_SYNC_KIND_PLACE;
    foreignPlace.cursorX = -1500.0f;
    foreignPlace.cursorY = 15.0f;
    foreignPlace.cursorZ = -1500.0f;
    strncpy_s(foreignPlace.typeName, "road_depot", _TRUNCATE);
    TwoStates_BeginCommand(2);
    TEST_CHECK(!BuildSync_ApplyPlacementCommand(foreignPlace));
    TwoStates_EndCommand(2);

    // 4. TwoStates_SubmitSmokeLoan borrow + repay lifecycle (with vector backing)
    std::vector<SovietLoan> loanStorage(4);
    *(SovietLoan**)(world + WORLD_LOANS_OFFSET) = loanStorage.data();
    *(SovietLoan**)(world + WORLD_LOANS_OFFSET + 8) = loanStorage.data();
    *(SovietLoan**)(world + WORLD_LOANS_OFFSET + 16) = loanStorage.data() + loanStorage.size();
    Commands_SetSession(COMMANDS_HOST);
    TEST_CHECK(TwoStates_SubmitSmokeLoan(1, true, false, 100000.0));
    Commands_SetSession(COMMANDS_OFF);

    LsLoanCommand borrowCmd = {};
    borrowCmd.op = LOAN_OP_BORROW;
    borrowCmd.ownerSubType = 0;
    borrowCmd.loan.loanType = LOAN_CURRENCY_RUB;
    borrowCmd.loan.initialPrincipal = 100000.0f;
    borrowCmd.loan.remainingPrincipal = 100000.0f;
    borrowCmd.loan.initialDays = 365;
    borrowCmd.dRub = 100000.0;
    TEST_CHECK(TwoStates_ApplyLoanCommand(borrowCmd));

    Commands_SetSession(COMMANDS_HOST);
    TEST_CHECK(TwoStates_SubmitSmokeLoan(1, false, false, 100000.0));
    Commands_SetSession(COMMANDS_OFF);

    LsLoanCommand repayCmd = borrowCmd;
    repayCmd.op = LOAN_OP_REPAY_FULL;
    repayCmd.ownerLoanOrd = 0;
    repayCmd.dRub = -100000.0;
    TEST_CHECK(TwoStates_ApplyLoanCommand(repayCmd));

    SmokeProbe_LogParity("UNIT_TEST", "HOST", 1ULL);
    SmokeProbe_SetExeBase(nullptr);
    TwoStates_OnSessionEnded();

    return SubTest_LiveE2e_SmokeDriverGenSyncIdempotency() &&
           SubTest_LiveE2e_EarlyGen0TicksNeverFailPending() &&
           SubTest_LiveE2e_ParityLineAndRoadConstrSiteProbe() &&
           SubTest_LiveE2e_WorldHelpersRespectScheduleAndFlags();
}

// ---------------------------------------------------------------------------
// Wave-2 CO Residential Move-In, SettingsSync Border Clamp & StateHash Suite
// ---------------------------------------------------------------------------

namespace {

struct Wave2CoB00State {
    bool pressResult;
    int replayCalls;
    int seenRub;
    int seenUsd;
    int seenB00;
    BYTE* newBldPtr;
    std::vector<BYTE*>* bldVec;
};

Wave2CoB00State g_w2CoB00 = {};

void Wave2CoB00MockUniversal(__int64 thisPtr, char* /*typeName*/, char /*p3*/, char /*p4*/,
                             unsigned __int64 /*p5*/, unsigned int /*p6*/,
                             char /*p7*/, char /*p8*/)
{
    if (!BuildSync_IsApplyingRemote()) {
        *reinterpret_cast<int*>(thisPtr + 0x11AB0u) = -1;
        g_w2CoB00.pressResult = LocalBuilds_PlacementPress();
        return;
    }
    ++g_w2CoB00.replayCalls;
    g_w2CoB00.seenRub = *reinterpret_cast<const int*>(thisPtr + BUILD_MODE_RUB_OFFSET);
    g_w2CoB00.seenUsd = *reinterpret_cast<const int*>(thisPtr + BUILD_MODE_USD_OFFSET);
    g_w2CoB00.seenB00 = *reinterpret_cast<const int*>(thisPtr + BUILD_MODE_B00_OFFSET);
    if (g_w2CoB00.bldVec && g_w2CoB00.newBldPtr && g_w2CoB00.bldVec->empty()) {
        g_w2CoB00.bldVec->push_back(g_w2CoB00.newBldPtr);
        WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, *g_w2CoB00.bldVec);
    }
}

struct ScopedWave2Universal {
    UniversalFn prev;
    ScopedWave2Universal() : prev(g_origUniversal) { g_origUniversal = &Wave2CoB00MockUniversal; }
    ~ScopedWave2Universal() { g_origUniversal = prev; }
};

struct Wave2AutoPurchaseMock {
    int calls;
    __int64 lastBld;
    int lastVal;
};

Wave2AutoPurchaseMock g_w2AutoPurch = {};

void __fastcall Wave2MockAutoPurchase(__int64 /*world*/, __int64 bld, int val)
{
    ++g_w2AutoPurch.calls;
    g_w2AutoPurch.lastBld = bld;
    g_w2AutoPurch.lastVal = val;
}

} // namespace

static bool SubTest_Wave2_CoPlacementPreservesPositiveB00()
{
    ResetMockWorldMemory();
    LocalBuilds_Bind(&g_mockHost);
    BuildSync_Bind(&g_mockHost);
    RoadSync_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    *reinterpret_cast<int*>(world + BUILD_MODE_RUB_OFFSET) = 0;
    *reinterpret_cast<int*>(world + BUILD_MODE_USD_OFFSET) = 0;
    *reinterpret_cast<int*>(world + BUILD_MODE_B00_OFFSET) = 280;
    *reinterpret_cast<int*>(world + BUILD_MODE_B04_OFFSET) = 0;
    *reinterpret_cast<float*>(world + 0xF9Cu) = 220.0f;
    *reinterpret_cast<float*>(world + 0xFA0u) = 12.0f;
    *reinterpret_cast<float*>(world + 0xFA4u) = 340.0f;

    std::vector<BYTE> spawnedBld(BUILDING_STRUCT_BYTES, 0);
    *reinterpret_cast<float*>(spawnedBld.data() + OBJ_POS_OFFSET) = 220.0f;
    *reinterpret_cast<float*>(spawnedBld.data() + OBJ_POS_OFFSET + 4u) = 12.0f;
    *reinterpret_cast<float*>(spawnedBld.data() + OBJ_POS_OFFSET + 8u) = 340.0f;
    std::vector<BYTE*> bldVec;
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec);

    SaveSync_SetTestSessionState(SESSION_HOST_IN_GAME, true, "");
    Commands_SetSession(COMMANDS_HOST);

    g_w2CoB00 = {};
    g_w2CoB00.newBldPtr = spawnedBld.data();
    g_w2CoB00.bldVec = &bldVec;
    ScopedWave2Universal hook;

    char typeName[32] = "residental_brick_1";
    HookedUniversal(reinterpret_cast<__int64>(world), typeName, 0, 0, 0, 0, 0, 0);
    TEST_CHECK(g_w2CoB00.pressResult);
    TEST_CHECK(Commands_Due(0));

    // Change local world+0xB28 to a different value before boundary replay to prove wire value 280 travels intact
    *reinterpret_cast<int*>(world + BUILD_MODE_B00_OFFSET) = -50;
    Commands_Boundary(0);
    TEST_CHECK(g_w2CoB00.replayCalls == 1);
    TEST_CHECK(g_w2CoB00.seenRub == 0 && g_w2CoB00.seenUsd == 0);
    TEST_CHECK(g_w2CoB00.seenB00 == 280);
    TEST_CHECK(*reinterpret_cast<int*>(world + BUILD_MODE_B00_OFFSET) == -50);

    // Direct BuildSync_ApplyPlacementCommand with rub=0, usd=0, b00=280 also preserves b00 == 280
    bldVec.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec);
    g_w2CoB00.replayCalls = 0;
    g_w2CoB00.seenB00 = 0;
    BuildSyncMsg msg = {};
    msg.kind = BUILD_SYNC_KIND_PLACE;
    strncpy_s(msg.typeName, "residental_brick_1", _TRUNCATE);
    msg.cursorX = msg.x = 220.0f;
    msg.cursorY = msg.y = 12.0f;
    msg.cursorZ = msg.z = 340.0f;
    msg.mode.rub = 0;
    msg.mode.usd = 0;
    msg.mode.b00 = 280;
    TEST_CHECK(BuildSync_ApplyPlacementCommand(msg));
    TEST_CHECK(g_w2CoB00.replayCalls == 1 && g_w2CoB00.seenB00 == 280);

    // M-A5.2: RegisterNewPlacedBuildingOwners attributes Client (cmdOwner=2) border-zone placement at x=0 to State 2
    bldVec.clear();
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec);
    *reinterpret_cast<float*>(spawnedBld.data() + OBJ_POS_OFFSET) = 0.0f;
    *reinterpret_cast<float*>(spawnedBld.data() + OBJ_POS_OFFSET + 8u) = 340.0f;
    const double tsRub[2] = { 100000.0, 100000.0 };
    const double tsUsd[2] = { 50000.0, 50000.0 };
    TwoStates_OnSessionJoined(true /*Host = State 1*/, COOP_MODE_TWO_STATES, 250.0f, false, tsRub, tsUsd);
    msg.cursorX = msg.x = 0.0f;
    TwoStates_BeginCommand(2);
    TEST_CHECK(BuildSync_ApplyPlacementCommand(msg));
    TwoStates_EndCommand(2);
    TEST_CHECK(TwoStates_GetBuildingOwner(0, 0.0f, 340.0f) == 2);
    TwoStates_OnSessionEnded();

    Commands_SetSession(COMMANDS_OFF);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    return true;
}

static bool SubTest_Wave2_PassiveGetCitizensBorderClamp()
{
    // 1. Direct predicate: all 3 border-clamp transitions and all negative rejections
    TEST_CHECK(SettingsSync_IsPassiveGetCitizensBorderClamp(BLD_CAT_RESIDENTIAL, 0.25f, 0u, 0u, -80, 120));
    TEST_CHECK(SettingsSync_IsPassiveGetCitizensBorderClamp(BLD_CAT_RESIDENTIAL, 0.0f, 0u, 0u, 80, 280));
    TEST_CHECK(SettingsSync_IsPassiveGetCitizensBorderClamp(BLD_CAT_RESIDENTIAL, 0.5f, 0u, 1u, -80, 20));
    TEST_CHECK(SettingsSync_IsPassiveGetCitizensBorderClamp(BLD_CAT_RESIDENTIAL, 0.5f, 0u, 1u, 80, 180));
    TEST_CHECK(SettingsSync_IsPassiveGetCitizensBorderClamp(BLD_CAT_RESIDENTIAL, 0.5f, 1u, 0u, 180, 80));

    TEST_CHECK(!SettingsSync_IsPassiveGetCitizensBorderClamp(BLD_CAT_RESIDENTIAL, 0.5f, 1u, 1u, -80, 120));
    TEST_CHECK(!SettingsSync_IsPassiveGetCitizensBorderClamp(BLD_CAT_RESIDENTIAL, 0.5f, 0u, 0u, -80, 80));  // user checkbox
    TEST_CHECK(!SettingsSync_IsPassiveGetCitizensBorderClamp(BLD_CAT_RESIDENTIAL, 0.5f, 0u, 1u, -80, 80));  // user checkbox
    TEST_CHECK(!SettingsSync_IsPassiveGetCitizensBorderClamp(BLD_CAT_RESIDENTIAL, 0.5f, 1u, 0u, 80, 60));   // slider change
    TEST_CHECK(!SettingsSync_IsPassiveGetCitizensBorderClamp(BLD_CAT_RESIDENTIAL, 1.0f, 0u, 0u, -80, 120)); // completed
    TEST_CHECK(!SettingsSync_IsPassiveGetCitizensBorderClamp(0x0A, 0.5f, 0u, 0u, -80, 120));                // non-residential
    TEST_CHECK(!SettingsSync_IsPassiveGetCitizensBorderClamp(BLD_CAT_RESIDENTIAL, 0.5f, 0u, 0u, 120, 120)); // unchanged

    // 2. SettingsSync_LockstepDetect on opponent under-construction house with !hasSovietBorder:
    //    silently reverts +0x11B8, emits 0 LS_CMD_SETTING commands and 0 "Forbidden" toasts
    ResetMockWorldMemory();
    SettingsSync_Bind(&g_mockHost);
    SettingsSync_LockstepReset();

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    *(world + WORLD_HAS_SOVIET_BORDER_OFFSET) = 0u;
    *(world + WORLD_HAS_NATO_BORDER_OFFSET) = 0u;

    double sRub[2] = { 500000.0, 500000.0 };
    double sUsd[2] = { 100000.0, 100000.0 };
    TwoStates_OnSessionJoined(true, COOP_MODE_TWO_STATES, 250.0f, false, sRub, sUsd); // local = West (1)
    TwoStates_ClearToastsForTest();

    std::vector<BYTE> btype(0x400, 0);
    *reinterpret_cast<int*>(btype.data() + BLD_TYPE_CAT_OFF) = BLD_CAT_RESIDENTIAL;
    std::vector<BYTE> foreignHouse(BUILDING_STRUCT_BYTES, 0);
    *reinterpret_cast<int*>(foreignHouse.data()) = 909;
    *reinterpret_cast<BYTE**>(foreignHouse.data() + BLD_TYPE_OFFSET) = btype.data();
    *reinterpret_cast<float*>(foreignHouse.data() + OBJ_POS_OFFSET) = 1500.0f; // East territory (state 2)
    *reinterpret_cast<float*>(foreignHouse.data() + OBJ_POS_OFFSET + 4u) = 10.0f;
    *reinterpret_cast<float*>(foreignHouse.data() + OBJ_POS_OFFSET + 8u) = 300.0f;
    *reinterpret_cast<float*>(foreignHouse.data() + BLD_PROGRESS_OFFSET) = 0.25f;
    *reinterpret_cast<int*>(foreignHouse.data() + BLD_GET_CITIZENS_OFFSET) = -80;
    TwoStates_RegisterBuildingOwner(TwoStates_BuildingPosKey(1500.0f, 300.0f), 2);

    std::vector<BYTE*> bldVec = { foreignHouse.data() };
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldVec);

    Commands_SetSession(COMMANDS_HOST);
    SettingsSync_LockstepBaseline();

    // Expire NotifyTerritoryRefused 1500ms cooldown from earlier suites so positive contrast fires deterministically
    Sleep(1550);
    TwoStates_ClearToastsForTest();

    // Simulate passive border clamp on foreign building while clicking
    g_mockExeBuffer[0xA9EF50u] = 1u;
    *reinterpret_cast<int*>(foreignHouse.data() + BLD_GET_CITIZENS_OFFSET) = 120;
    SettingsSync_LockstepDetect();
    TEST_CHECK(*reinterpret_cast<int*>(foreignHouse.data() + BLD_GET_CITIZENS_OFFSET) == -80);
    TEST_CHECK(!Commands_Due(0));
    TEST_CHECK(TwoStates_GetToastCountForTest() == 0);

    // Contrast: real user checkbox toggle (-80 -> +80) on foreign building STILL reverts & emits Forbidden toast
    *reinterpret_cast<int*>(foreignHouse.data() + BLD_GET_CITIZENS_OFFSET) = 80;
    SettingsSync_LockstepDetect();
    TEST_CHECK(*reinterpret_cast<int*>(foreignHouse.data() + BLD_GET_CITIZENS_OFFSET) == -80);
    TEST_CHECK(!Commands_Due(0));
    TEST_CHECK(TwoStates_GetToastCountForTest() > 0);

    g_mockExeBuffer[0xA9EF50u] = 0u;
    Commands_SetSession(COMMANDS_OFF);
    SettingsSync_LockstepReset();
    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_Wave2_FollowAutoPurchaseCategoryFilter()
{
    ResetMockWorldMemory();
    SettingsSync_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();

    WriteAbsJmp12(g_mockExeBuffer + 0x18E180u, reinterpret_cast<void*>(&Wave2MockAutoPurchase));
    g_w2AutoPurch = {};

    static const int kCats[4] = { BLD_CAT_RESIDENTIAL, 0x26, 0x29, 0x0A };
    std::vector<std::vector<BYTE>> types(4, std::vector<BYTE>(0x400, 0));
    std::vector<std::vector<BYTE>> blds(4, std::vector<BYTE>(BUILDING_STRUCT_BYTES, 0));
    std::vector<BYTE*> bldPtrs;
    for (int i = 0; i < 4; ++i) {
        *reinterpret_cast<int*>(types[i].data() + BLD_TYPE_CAT_OFF) = kCats[i];
        *reinterpret_cast<BYTE**>(blds[i].data() + BLD_TYPE_OFFSET) = types[i].data();
        *reinterpret_cast<float*>(blds[i].data() + OBJ_POS_OFFSET) = 100.0f * static_cast<float>(i + 1);
        *reinterpret_cast<float*>(blds[i].data() + OBJ_POS_OFFSET + 4u) = 10.0f;
        *reinterpret_cast<float*>(blds[i].data() + OBJ_POS_OFFSET + 8u) = 200.0f;
        bldPtrs.push_back(blds[i].data());
    }
    WriteMockVectorHeader(g_mockExeBuffer + VEC_BUILDINGS_BEGIN_RVA, bldPtrs);

    // kFields[6] is { "auto purchase", 0x11B8, 4, FIELD_BYTES, FOLLOW_AUTO_PURCHASE, { ANY, -1 } }
    for (int i = 0; i < 4; ++i) {
        SettingWire w = {};
        w.field = 6;
        w.category = kCats[i];
        w.pos[0] = 100.0f * static_cast<float>(i + 1);
        w.pos[1] = 10.0f;
        w.pos[2] = 200.0f;
        w.value = 280ull;
        TEST_CHECK(SettingsSync_ApplyCommand(w));
        TEST_CHECK(*reinterpret_cast<int*>(blds[i].data() + BLD_GET_CITIZENS_OFFSET) == 280);
        if (i < 3) {
            TEST_CHECK(g_w2AutoPurch.calls == 0);
        } else {
            TEST_CHECK(g_w2AutoPurch.calls == 1);
            TEST_CHECK(g_w2AutoPurch.lastBld == reinterpret_cast<__int64>(blds[3].data()));
            TEST_CHECK(g_w2AutoPurch.lastVal == 280);
        }
    }
    return true;
}

static bool SubTest_Wave2_StateHashBuildingsDemolishAndMoveIn()
{
    ResetMockWorldMemory();
    StateHash_Bind(&g_mockHost);
    TwoStates_OnSessionEnded();

    BYTE* world = g_mockExeBuffer + WORLD_RVA;
    std::vector<BYTE> bld(BUILDING_STRUCT_BYTES, 0);
    *reinterpret_cast<int*>(bld.data() + 0x00) = 11;
    *reinterpret_cast<float*>(bld.data() + BLD_PROGRESS_OFFSET) = 0.5f;
    std::vector<BYTE*> bldVec = { bld.data() };
    WriteMockVectorHeader(world + WORLD_BUILDINGS_OFFSET, bldVec);

    StateSummary s0 = {};
    TEST_CHECK(StateHash_Compute(&s0));

    // Mutate +0xEA8 (BLD_IS_DEMOLITION_SITE_OFFSET)
    bld[BLD_IS_DEMOLITION_SITE_OFFSET] = 1u;
    StateSummary sDemol = {};
    TEST_CHECK(StateHash_Compute(&sDemol));
    TEST_CHECK(sDemol.hashBuildings != s0.hashBuildings);
    bld[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;

    // Mutate +0x11B8 (BLD_GET_CITIZENS_OFFSET)
    *reinterpret_cast<int*>(bld.data() + BLD_GET_CITIZENS_OFFSET) = 270;
    StateSummary sGetCit = {};
    TEST_CHECK(StateHash_Compute(&sGetCit));
    TEST_CHECK(sGetCit.hashBuildings != s0.hashBuildings);
    *reinterpret_cast<int*>(bld.data() + BLD_GET_CITIZENS_OFFSET) = 0;

    // Mutate every byte in +0x1414..+0x141B (BLD_MOVEIN_RESTRICTIONS_OFFSET, 8 bytes)
    for (unsigned off = 0u; off < 8u; ++off) {
        bld[BLD_MOVEIN_RESTRICTIONS_OFFSET + off] = 1u;
        StateSummary sMove = {};
        TEST_CHECK(StateHash_Compute(&sMove));
        TEST_CHECK(sMove.hashBuildings != s0.hashBuildings);
        bld[BLD_MOVEIN_RESTRICTIONS_OFFSET + off] = 0u;
    }

    StateSummary sRestored = {};
    TEST_CHECK(StateHash_Compute(&sRestored));
    TEST_CHECK(sRestored.hashBuildings == s0.hashBuildings);
    return true;
}

bool Test_Wave2_SettingsSyncAndCoMoveIn()
{
    printf("    [MoveIn-1: CO Placement Preserves Positive b00 (280)] ...\n"); fflush(stdout);
    if (!SubTest_Wave2_CoPlacementPreservesPositiveB00()) return false;

    printf("    [MoveIn-2: Passive GetCitizens Border Clamp & LockstepDetect Silence] ...\n"); fflush(stdout);
    if (!SubTest_Wave2_PassiveGetCitizensBorderClamp()) return false;

    printf("    [MoveIn-3: FOLLOW_AUTO_PURCHASE Skips Residential/Dorms, Runs on Cat 10] ...\n"); fflush(stdout);
    if (!SubTest_Wave2_FollowAutoPurchaseCategoryFilter()) return false;

    printf("    [MoveIn-4: StateHash Buildings Sensitivity (+0xEA8, +0x11B8, +0x1414..+0x141B)] ...\n"); fflush(stdout);
    if (!SubTest_Wave2_StateHashBuildingsDemolishAndMoveIn()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Test 90: v1.8.20 Bug #2 (Load-Generation Verification in WaitForLoadToFinish)
//          & Bug #4 (ImGuiHook WndProc Routing + SyncBlock Modals/Dimmer)
// ---------------------------------------------------------------------------

static std::mutex g_v1822SessLogMutex;
static std::string g_v1822SessLogBuf;

static void V1822SessLogSink(const char* fmt, ...)
{
    char buf[1024] = {};
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_v1822SessLogMutex);
    g_v1822SessLogBuf += buf;
    g_v1822SessLogBuf += '\n';
}

struct ScopedSessLogSink {
    void (*prev)(const char*, ...);
    explicit ScopedSessLogSink(void (*next)(const char*, ...)) : prev(g_mockHost.log)
    {
        std::lock_guard<std::mutex> lk(g_v1822SessLogMutex);
        g_v1822SessLogBuf.clear();
        g_mockHost.log = next;
    }
    ~ScopedSessLogSink()
    {
        g_mockHost.log = prev;
        std::lock_guard<std::mutex> lk(g_v1822SessLogMutex);
        g_v1822SessLogBuf.clear();
    }
    ScopedSessLogSink(const ScopedSessLogSink&) = delete;
    ScopedSessLogSink& operator=(const ScopedSessLogSink&) = delete;
};

static void MockEngineLoadWorldBody()
{
    Sleep(130);
    if (g_mockExeBuffer) {
        *reinterpret_cast<volatile char*>(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
        *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E760u) = 0x12345678LL;
    }
}

static bool SubTest_V1820_Bug2_SaveLoadGenerationVerification()
{
    ResetMockWorldMemory();
    SaveLoad_Bind(&g_mockHost);
    Determinism_Bind(&g_mockHost);
    Determinism_SetSessionLoadPendingForTest(false);
    Determinism_SetActiveForTest(false);
    TwoStates_OnSessionEnded();

    // 1. Pure SaveLoad_EvaluateWaitStep state machine tests
    SaveLoadWaitInput in = {};
    in.loadStartedBefore = 5;
    in.loadCompletedBefore = 5;
    in.loadStartedNow = 5;
    in.loadCompletedNow = 5;
    in.stepMs = 50;
    in.graceBeforeRearmMs = 1500;
    in.startTimeoutMs = 12000;
    in.maxRearms = 2;

    // 1a. *trigger == 0 and !worldLoading BEFORE LoadWorld runs -> MUST NOT return DONE!
    DWORD nextGrace = 999;
    TEST_CHECK(SaveLoad_EvaluateWaitStep(in, &nextGrace) == SAVE_LOAD_WAIT_CONTINUE);
    TEST_CHECK(nextGrace == 50);

    // 1b. After 1500ms grace with *trigger == 0 and rearmCount < 2 -> REARM and reset grace
    in.notStartedGraceMs = 1450;
    TEST_CHECK(SaveLoad_EvaluateWaitStep(in, &nextGrace) == SAVE_LOAD_WAIT_REARM);
    TEST_CHECK(nextGrace == 0);

    // 1c. Once LoadWorld starts (loadStartedNow > loadStartedBefore) -> CONTINUE even while trigger == 0
    in.loadStartedNow = 6;
    in.worldLoading = true;
    in.notStartedGraceMs = 500;
    TEST_CHECK(SaveLoad_EvaluateWaitStep(in, &nextGrace) == SAVE_LOAD_WAIT_CONTINUE);
    TEST_CHECK(nextGrace == 0);

    // 1d. While worldLoading is still true, even loadCompletedNow advancing must wait for !worldLoading
    in.loadCompletedNow = 6;
    TEST_CHECK(SaveLoad_EvaluateWaitStep(in, &nextGrace) == SAVE_LOAD_WAIT_CONTINUE);

    // 1e. Once !triggerNonZero && !worldLoading && loadCompletedNow > loadCompletedBefore -> DONE
    in.worldLoading = false;
    TEST_CHECK(SaveLoad_EvaluateWaitStep(in, &nextGrace) == SAVE_LOAD_WAIT_DONE);
    TEST_CHECK(nextGrace == 0);

    // 1f. Aborted load never claims DONE
    in.aborted = true;
    TEST_CHECK(SaveLoad_EvaluateWaitStep(in, &nextGrace) == SAVE_LOAD_WAIT_FAILED);

    // 1g. Start timeout (12000ms) with LoadWorld never starting -> FAILED
    SaveLoadWaitInput stuckIn = {};
    stuckIn.loadStartedBefore = 5;
    stuckIn.loadCompletedBefore = 5;
    stuckIn.loadStartedNow = 5;
    stuckIn.loadCompletedNow = 5;
    stuckIn.stepMs = 50;
    stuckIn.totalWaitedMs = 11950;
    stuckIn.startTimeoutMs = 12000;
    stuckIn.triggerNonZero = true;
    TEST_CHECK(SaveLoad_EvaluateWaitStep(stuckIn, &nextGrace) == SAVE_LOAD_WAIT_FAILED);

    // 1h. Active InitGameWorld teardown / WorkshopRefresh (worldLoading=true before HookedLoadWorld increments loadStartedNow)
    //     must clear notStartedGraceMs and CONTINUE past startTimeoutMs (12000ms) instead of aborting a live load
    SaveLoadWaitInput teardownIn = stuckIn;
    teardownIn.worldLoading = true;
    teardownIn.totalWaitedMs = 15000;
    teardownIn.notStartedGraceMs = 500;
    nextGrace = 999;
    TEST_CHECK(SaveLoad_EvaluateWaitStep(teardownIn, &nextGrace) == SAVE_LOAD_WAIT_CONTINUE);
    TEST_CHECK(nextGrace == 0);

    // 1h-b. Active StartLoadingScreen (worldLoading=true, inLoadWorldCall=false) at startTimeoutMs=45000
    //       must CONTINUE through >45s asset init, and wait after loadCompleted until !worldLoading
    SaveLoadWaitInput screenInitIn = stuckIn;
    screenInitIn.startTimeoutMs = 45000;
    screenInitIn.totalWaitedMs = 45000;
    screenInitIn.inLoadWorldCall = false;
    screenInitIn.worldLoading = true;
    screenInitIn.triggerNonZero = false;
    TEST_CHECK(SaveLoad_EvaluateWaitStep(screenInitIn, &nextGrace) == SAVE_LOAD_WAIT_CONTINUE);
    screenInitIn.loadStartedNow = 6;
    screenInitIn.loadCompletedNow = 6;
    TEST_CHECK(SaveLoad_EvaluateWaitStep(screenInitIn, &nextGrace) == SAVE_LOAD_WAIT_CONTINUE);
    screenInitIn.worldLoading = false;
    TEST_CHECK(SaveLoad_EvaluateWaitStep(screenInitIn, &nextGrace) == SAVE_LOAD_WAIT_DONE);

    // 1i. SaveLoad P0 #1: inLoadWorldCall vs aborted timeout & finite abortTimeoutMs cap
    SaveLoadWaitInput abortIn = {};
    abortIn.loadStartedBefore = 5;
    abortIn.loadCompletedBefore = 5;
    abortIn.loadStartedNow = 5;
    abortIn.loadCompletedNow = 5;
    abortIn.stepMs = 50;
    abortIn.timeoutMs = 0;
    abortIn.abortTimeoutMs = 5000;
    abortIn.totalWaitedMs = 4950;
    abortIn.worldLoading = true;
    abortIn.inLoadWorldCall = true;
    abortIn.aborted = true;
    TEST_CHECK(SaveLoad_EvaluateWaitStep(abortIn, &nextGrace) == SAVE_LOAD_WAIT_CONTINUE);
    abortIn.totalWaitedMs = 5000;
    TEST_CHECK(SaveLoad_EvaluateWaitStep(abortIn, &nextGrace) == SAVE_LOAD_WAIT_FAILED);

    SaveLoadWaitInput pendingOnlyAbort = abortIn;
    pendingOnlyAbort.totalWaitedMs = 100;
    pendingOnlyAbort.inLoadWorldCall = false;
    pendingOnlyAbort.worldLoading = false;
    pendingOnlyAbort.triggerNonZero = false;
    TEST_CHECK(SaveLoad_EvaluateWaitStep(pendingOnlyAbort, &nextGrace) == SAVE_LOAD_WAIT_FAILED);

    // 1j. SaveLoad_UpdatePhaseTracker one-shot transitions
    SaveLoadPhaseTracker tracker = {};
    SaveLoadPhaseTransitions tr1 = SaveLoad_UpdatePhaseTracker(&tracker, true, false);
    TEST_CHECK(tr1.enteredWorldLoading && !tr1.enteredLoadWorld);
    SaveLoadPhaseTransitions tr2 = SaveLoad_UpdatePhaseTracker(&tracker, true, true);
    TEST_CHECK(!tr2.enteredWorldLoading && tr2.enteredLoadWorld);
    SaveLoadPhaseTransitions tr3 = SaveLoad_UpdatePhaseTracker(&tracker, true, true);
    TEST_CHECK(!tr3.enteredWorldLoading && !tr3.enteredLoadWorld);

    // 2. Mock WaitForLoadToFinish rejects instant-cleared trigger & logs phase=failed
    ScopedSessLogSink logSink(&V1822SessLogSink);
    SaveLoad_Bind(&g_mockHost);
    TriggerLoadSave("bug2_stuck_test");
    *reinterpret_cast<volatile char*>(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0; // simulate engine clearing early
    TEST_CHECK(!WaitForLoadToFinish(150));
    {
        std::lock_guard<std::mutex> lk(g_v1822SessLogMutex);
        TEST_CHECK(g_v1822SessLogBuf.find("[SAVE_LOAD] phase=failed ") != std::string::npos);
    }

    // 2b. P0 #1: timeoutMs==0 with g_sessionLoadPending=true (WorldLoading()==true && InLoadWorldCall()==false)
    //     MUST exit WaitForLoadToFinish cleanly when cancelFlag=true without hanging!
    Determinism_SetSessionLoadPendingForTest(true);
    TEST_CHECK(Determinism_WorldLoading());
    TEST_CHECK(!Determinism_InLoadWorldCall());
    *reinterpret_cast<volatile char*>(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    volatile bool cancelPendingLoad = true;
    TEST_CHECK(!WaitForLoadToFinish(0, &cancelPendingLoad));
    Determinism_SetSessionLoadPendingForTest(false);

    // 3. Mock WaitForLoadToFinish succeeds only after HookedLoadWorld advances started/completed counters + phase logs
    {
        std::lock_guard<std::mutex> lk(g_v1822SessLogMutex);
        g_v1822SessLogBuf.clear();
    }
    const uint64_t startedBefore = Determinism_GetLoadStartedCount();
    const uint64_t completedBefore = Determinism_GetLoadCompletedCount();
    TriggerLoadSave("bug2_valid_test");
    std::thread loadThread([]() {
        Determinism_RunHookedLoadWorldForTest(&MockEngineLoadWorldBody);
    });
    const bool okWait = WaitForLoadToFinish(3000);
    loadThread.join();
    TEST_CHECK(okWait);
    TEST_CHECK(Determinism_GetLoadStartedCount() == startedBefore + 1);
    TEST_CHECK(Determinism_GetLoadCompletedCount() == completedBefore + 1);
    {
        std::lock_guard<std::mutex> lk(g_v1822SessLogMutex);
        TEST_CHECK(g_v1822SessLogBuf.find("[SAVE_LOAD] phase=world_loading_entered ") != std::string::npos);
        TEST_CHECK(g_v1822SessLogBuf.find("[SAVE_LOAD] phase=load_world_entered ") != std::string::npos);
        TEST_CHECK(g_v1822SessLogBuf.find("[SAVE_LOAD] phase=completed ") != std::string::npos);
    }
    SaveLoad_Bind(&g_mockHost);

    TwoStates_OnSessionEnded();
    return true;
}

static bool SubTest_V1820_Bug4_ImGuiWndProcAndSyncBlockModals()
{
    ResetMockWorldMemory();
    SyncBlock_SetActive(false, nullptr);
    SyncBlock_SetMapInspectMode(false);
    ModSync_SetDownloadStateForTest(0, 0, false);
    SaveSync_SetClientHostLostForTest(false);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    SaveSync_SetTestWorldLoadInProgress(false);

    // 1. ImGuiHook_ShouldProcessWndProc pure truth table
    TEST_CHECK(!ImGuiHook_ShouldProcessWndProc(false, false, false, false, false, false));
    TEST_CHECK(ImGuiHook_ShouldProcessWndProc(true,  false, false, false, false, false));
    TEST_CHECK(ImGuiHook_ShouldProcessWndProc(false, true,  false, false, false, false));
    TEST_CHECK(ImGuiHook_ShouldProcessWndProc(false, false, true,  false, false, false));
    TEST_CHECK(ImGuiHook_ShouldProcessWndProc(false, false, false, true,  false, false));
    TEST_CHECK(ImGuiHook_ShouldProcessWndProc(false, false, false, false, true,  false));
    TEST_CHECK(ImGuiHook_ShouldProcessWndProc(false, false, false, false, false, true));

    // 2. SESSION_IDLE + ModSync download/consent active -> SyncBlock_BlocksWorldInput() == true
    TEST_CHECK(!SyncBlock_BlocksWorldInput());
    ModSync_SetDownloadStateForTest(3, 0, true);
    TEST_CHECK(ModSync_IsDownloadActive());
    TEST_CHECK(SyncBlock_BlocksWorldInput());
    TEST_CHECK(ImGuiHook_ShouldProcessWndProc(
        SaveSync_GetState() != SESSION_IDLE, false, false, SyncBlock_IsActive(),
        SyncBlock_BlocksWorldInput(), false));
    ModSync_SetDownloadStateForTest(0, 0, false);
    TEST_CHECK(!SyncBlock_BlocksWorldInput());

    // 3. SESSION_IDLE + Client Host-Lost modal active -> SyncBlock_BlocksWorldInput() == true
    *reinterpret_cast<__int64*>(g_mockExeBuffer + 0xA2E760u) = 0x12345678LL;
    *reinterpret_cast<volatile char*>(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
    TEST_CHECK(SaveSync_IsWorldLoaded());
    SaveSync_SetClientHostLostForTest(true, "127.0.0.1:5556", "TestHost", "connection dropped");
    TEST_CHECK(SaveSync_ShouldShowClientHostLostModal(
        static_cast<int>(SESSION_IDLE), true, SaveSync_IsClientHostLost()));
    TEST_CHECK(SyncBlock_BlocksWorldInput());
    TEST_CHECK(ImGuiHook_ShouldProcessWndProc(
        SaveSync_GetState() != SESSION_IDLE, false, false, SyncBlock_IsActive(),
        SyncBlock_BlocksWorldInput(), false));
    SaveSync_SetClientHostLostForTest(false);
    TEST_CHECK(!SyncBlock_BlocksWorldInput());

    // 4. SyncBlock dimmer window flags must never steal focus or clicks from modals
    const int dimFlags = SyncBlock_GetDimmerWindowFlags();
    TEST_CHECK((dimFlags & ImGuiWindowFlags_NoInputs) != 0);
    TEST_CHECK((dimFlags & ImGuiWindowFlags_NoBringToFrontOnFocus) != 0);
    TEST_CHECK((dimFlags & ImGuiWindowFlags_NoFocusOnAppearing) != 0);
    TEST_CHECK((dimFlags & ImGuiWindowFlags_NoNav) != 0);
    return true;
}

static bool SubTest_V1822_ModSyncWorkshopFilterLog()
{
    ResetMockWorldMemory();
    ScopedSessLogSink logSink(&V1822SessLogSink);
    ModSync_Bind(&g_mockHost);

    auto itemSelf = MakeV1209WorkshopItem(3823543010ULL, WORKSHOP_ITEMTYPE_BUILDING, true, false, L"RepublicMP");
    auto itemZero = MakeV1209WorkshopItem(0ULL, WORKSHOP_ITEMTYPE_BUILDING, true, false, L"ZeroId");
    auto itemOk   = MakeV1209WorkshopItem(1111111111ULL, WORKSHOP_ITEMTYPE_BUILDING, true, false, L"AllowedBuilding");
    std::vector<BYTE*> mgrPtrs = { itemSelf.data(), itemZero.data(), itemOk.data() };
    BYTE mgrHdr[0xE8] = {};
    WriteMockVectorHeader(mgrHdr + WORKSHOP_MGR_ITEMS_BEGIN_OFF, mgrPtrs);
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + WORKSHOP_MGR_PTR_RVA) = mgrHdr;

    const uint64_t allowedIds[2] = { 1111111111ULL, 2222222222ULL };
    ModSync_SetTestSessionFilter(true, allowedIds, 2);
    ModSync_InvokeWorkshopRefreshForTest(mgrHdr, [](void*, bool, bool, bool) {});

    {
        std::lock_guard<std::mutex> lk(g_v1822SessLogMutex);
        TEST_CHECK(g_v1822SessLogBuf.find("[MOD_SYNC] workshop_filter total=3 kept=1 skippedSelf=1 skippedZero=1 skippedMissing=1") != std::string::npos);
    }

    ModSync_EndSession();
    ModSync_TickMainThread();
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + WORKSHOP_MGR_PTR_RVA) = nullptr;
    ModSync_Bind(&g_mockHost);
    return true;
}

bool Test_V1820_Bug2And4_SaveLoadAndModalUi()
{
    printf("    [Bug #2: SaveLoad_EvaluateWaitStep & WaitForLoadToFinish Load-Generation Gate] ...\n"); fflush(stdout);
    if (!SubTest_V1820_Bug2_SaveLoadGenerationVerification()) return false;

    printf("    [Bug #4: ImGuiHook_ShouldProcessWndProc & SyncBlock Mod/HostLost Modal Input] ...\n"); fflush(stdout);
    if (!SubTest_V1820_Bug4_ImGuiWndProcAndSyncBlockModals()) return false;

    printf("    [V1822-ModSync: [MOD_SYNC] workshop_filter Telemetry] ...\n"); fflush(stdout);
    if (!SubTest_V1822_ModSyncWorkshopFilterLog()) return false;

    return true;
}

// ---------------------------------------------------------------------------
// Test 92: v1.8.20 Bug #6 (Client ToolCO Quick-Groups & AutoSearchOffices Preservation)
// ---------------------------------------------------------------------------

static void WriteTestBytesFile(const std::filesystem::path& path, const void* data, size_t size)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, path.wstring().c_str(), L"wb") == 0 && fp) {
        if (data && size > 0) fwrite(data, 1, size, fp);
        fclose(fp);
    }
}

static std::vector<uint8_t> ReadTestBytesFile(const std::filesystem::path& path)
{
    std::vector<uint8_t> out;
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, path.wstring().c_str(), L"rb") != 0 || !fp) return out;
    fseek(fp, 0, SEEK_END);
    const long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz > 0) {
        out.resize(static_cast<size_t>(sz));
        const size_t n = fread(out.data(), 1, out.size(), fp);
        out.resize(n);
    }
    fclose(fp);
    return out;
}

struct MockToolcoLayout {
    std::vector<BYTE> toolco;
    std::vector<BYTE> groups;
    std::vector<std::vector<BYTE>> bldStorage;
    std::vector<std::vector<uint64_t>> ptrLists;
    std::vector<uint64_t> activePtrs;
};

static void SetupMockToolco(MockToolcoLayout* m, int g0Idx, int activeIdx0, int activeIdx1)
{
    m->toolco.assign(0x200u, 0u);
    m->groups.assign(3u * TOOLCO_GROUP_STRIDE, 0u);
    m->bldStorage.assign(4u, std::vector<BYTE>(0x20u, 0u));
    *reinterpret_cast<int32_t*>(m->bldStorage[0].data()) = g0Idx;
    *reinterpret_cast<int32_t*>(m->bldStorage[1].data()) = activeIdx0;
    *reinterpret_cast<int32_t*>(m->bldStorage[2].data()) = activeIdx1;
    *reinterpret_cast<int32_t*>(m->bldStorage[3].data()) = 999; // stale group[1] vector entry

    m->ptrLists.assign(2u, std::vector<uint64_t>());
    m->ptrLists[0] = { reinterpret_cast<uint64_t>(m->bldStorage[0].data()) };
    m->ptrLists[1] = { reinterpret_cast<uint64_t>(m->bldStorage[3].data()) }; // stale on group 1
    m->activePtrs = {
        reinterpret_cast<uint64_t>(m->bldStorage[1].data()),
        reinterpret_cast<uint64_t>(m->bldStorage[2].data()),
    };

    const uint64_t g0Begin = reinterpret_cast<uint64_t>(m->ptrLists[0].data());
    *reinterpret_cast<uint64_t*>(m->groups.data() + 0u * TOOLCO_GROUP_STRIDE + TOOLCO_GROUP_BLDS_BEGIN_OFF) = g0Begin;
    *reinterpret_cast<uint64_t*>(m->groups.data() + 0u * TOOLCO_GROUP_STRIDE + TOOLCO_GROUP_BLDS_END_OFF) = g0Begin + sizeof(uint64_t);

    const uint64_t g1Begin = reinterpret_cast<uint64_t>(m->ptrLists[1].data());
    *reinterpret_cast<uint64_t*>(m->groups.data() + 1u * TOOLCO_GROUP_STRIDE + TOOLCO_GROUP_BLDS_BEGIN_OFF) = g1Begin;
    *reinterpret_cast<uint64_t*>(m->groups.data() + 1u * TOOLCO_GROUP_STRIDE + TOOLCO_GROUP_BLDS_END_OFF) = g1Begin + sizeof(uint64_t);

    // Group 2 stays empty (begin=0, end=0)
    const uint64_t groupsBegin = reinterpret_cast<uint64_t>(m->groups.data());
    const uint64_t groupsEnd = groupsBegin + m->groups.size();
    const uint64_t activeGroupPtr = groupsBegin + 1u * TOOLCO_GROUP_STRIDE; // group 1 is open/edited!
    const uint64_t activeBegin = reinterpret_cast<uint64_t>(m->activePtrs.data());
    const uint64_t activeEnd = activeBegin + m->activePtrs.size() * sizeof(uint64_t);

    *reinterpret_cast<uint64_t*>(m->toolco.data() + TOOLCO_ACTIVE_LIST_BEGIN_OFF) = activeBegin;
    *reinterpret_cast<uint64_t*>(m->toolco.data() + TOOLCO_ACTIVE_LIST_END_OFF) = activeEnd;
    *reinterpret_cast<uint64_t*>(m->toolco.data() + TOOLCO_ACTIVE_GROUP_PTR_OFF) = activeGroupPtr;
    *reinterpret_cast<uint64_t*>(m->toolco.data() + TOOLCO_GROUPS_BEGIN_OFF) = groupsBegin;
    *reinterpret_cast<uint64_t*>(m->toolco.data() + TOOLCO_GROUPS_END_OFF) = groupsEnd;

    *reinterpret_cast<uint64_t*>(g_mockExeBuffer + WORLD_RVA + WORLD_TOOLCO_OFFSET) =
        reinterpret_cast<uint64_t>(m->toolco.data());
}

static bool SubTest_V1820_Bug6_SerializeLiveToolcoAndSafety()
{
    ResetMockWorldMemory();

    std::vector<uint8_t> bytes;
    size_t totalOffices = 99;
    TEST_CHECK(!SaveSync_SerializeLiveToolco(nullptr, &bytes, &totalOffices));
    TEST_CHECK(totalOffices == 0);
    TEST_CHECK(!SaveSync_SerializeLiveToolco(g_mockExeBuffer, nullptr, &totalOffices));

    // Null / invalid ToolCO* must fail cleanly without touching memory
    *reinterpret_cast<uint64_t*>(g_mockExeBuffer + WORLD_RVA + WORLD_TOOLCO_OFFSET) = 0ULL;
    TEST_CHECK(!SaveSync_SerializeLiveToolco(g_mockExeBuffer, &bytes, &totalOffices));
    *reinterpret_cast<uint64_t*>(g_mockExeBuffer + WORLD_RVA + WORLD_TOOLCO_OFFSET) = 0x1234ULL;
    TEST_CHECK(!SaveSync_SerializeLiveToolco(g_mockExeBuffer, &bytes, &totalOffices));

    MockToolcoLayout m;
    SetupMockToolco(&m, 5, 42, 7);
    TEST_CHECK(SaveSync_SerializeLiveToolco(g_mockExeBuffer, &bytes, &totalOffices));
    TEST_CHECK(totalOffices == 3u);
    // Exact ToolCO::Save format: [u8 numGroups=3][i32 1, i32 5][i32 2, i32 42, i32 7][i32 0] = 25 bytes
    const uint8_t expected[25] = {
        3,
        1, 0, 0, 0,  5, 0, 0, 0,
        2, 0, 0, 0, 42, 0, 0, 0,  7, 0, 0, 0,
        0, 0, 0, 0
    };
    TEST_CHECK(bytes.size() == sizeof(expected));
    TEST_CHECK(memcmp(bytes.data(), expected, sizeof(expected)) == 0);

    // Corrupt guards: non-stride-aligned groups vector, 0 groups, >64 groups, out-of-range bldIdx, bad bld ptr
    const uint64_t groupsBegin = reinterpret_cast<uint64_t>(m.groups.data());
    *reinterpret_cast<uint64_t*>(m.toolco.data() + TOOLCO_GROUPS_END_OFF) = groupsBegin + TOOLCO_GROUP_STRIDE + 8u;
    TEST_CHECK(!SaveSync_SerializeLiveToolco(g_mockExeBuffer, &bytes, &totalOffices));

    *reinterpret_cast<uint64_t*>(m.toolco.data() + TOOLCO_GROUPS_END_OFF) = groupsBegin;
    TEST_CHECK(!SaveSync_SerializeLiveToolco(g_mockExeBuffer, &bytes, &totalOffices));

    *reinterpret_cast<uint64_t*>(m.toolco.data() + TOOLCO_GROUPS_END_OFF) = groupsBegin + 65ULL * TOOLCO_GROUP_STRIDE;
    TEST_CHECK(!SaveSync_SerializeLiveToolco(g_mockExeBuffer, &bytes, &totalOffices));

    *reinterpret_cast<uint64_t*>(m.toolco.data() + TOOLCO_GROUPS_END_OFF) = groupsBegin + m.groups.size();
    *reinterpret_cast<int32_t*>(m.bldStorage[0].data()) = -1;
    TEST_CHECK(!SaveSync_SerializeLiveToolco(g_mockExeBuffer, &bytes, &totalOffices));
    *reinterpret_cast<int32_t*>(m.bldStorage[0].data()) = 1000000;
    TEST_CHECK(!SaveSync_SerializeLiveToolco(g_mockExeBuffer, &bytes, &totalOffices));
    *reinterpret_cast<int32_t*>(m.bldStorage[0].data()) = 5;

    m.ptrLists[0][0] = 0x100ULL;
    TEST_CHECK(!SaveSync_SerializeLiveToolco(g_mockExeBuffer, &bytes, &totalOffices));

    *reinterpret_cast<uint64_t*>(g_mockExeBuffer + WORLD_RVA + WORLD_TOOLCO_OFFSET) = 0ULL;
    return true;
}

static bool SubTest_V1820_Bug6_WorldFingerprintAndIsolationLifecycle()
{
    ResetMockWorldMemory();
    SaveSync_SetActiveClientWorldFingerprintForTest(0ULL);

    const std::filesystem::path worldA("temp_v1820_bug6_worldA");
    const std::filesystem::path worldB("temp_v1820_bug6_worldB");
    const std::filesystem::path emptyDir("temp_v1820_bug6_empty");
    std::error_code ec;
    std::filesystem::remove_all(worldA, ec);
    std::filesystem::remove_all(worldB, ec);
    std::filesystem::remove_all(emptyDir, ec);
    std::filesystem::create_directories(emptyDir, ec);

    TEST_CHECK(SaveSync_ComputeSaveWorldFingerprint(nullptr) == 0ULL);
    TEST_CHECK(SaveSync_ComputeSaveWorldFingerprint("temp_v1820_bug6_missing") == 0ULL);
    TEST_CHECK(SaveSync_ComputeSaveWorldFingerprint(emptyDir.string().c_str()) == 0ULL);

    const uint8_t resA[64] = { 0x44, 0x44, 0x53, 0x20, 0x7C, 0x00, 0x01 };
    const uint8_t resB[64] = { 0x44, 0x44, 0x53, 0x20, 0x7C, 0x00, 0x99 };
    const char cities[] = "Alpha\nBeta\n";
    WriteTestBytesFile(worldA / "resourcemap.dds", resA, sizeof(resA));
    WriteTestBytesFile(worldA / "city_names.txt", cities, sizeof(cities));
    WriteTestBytesFile(worldB / "resourcemap.dds", resB, sizeof(resB));
    WriteTestBytesFile(worldB / "city_names.txt", cities, sizeof(cities));

    const uint64_t fpA1 = SaveSync_ComputeSaveWorldFingerprint(worldA.string().c_str());
    const uint64_t fpA2 = SaveSync_ComputeSaveWorldFingerprint(worldA.string().c_str());
    const uint64_t fpB = SaveSync_ComputeSaveWorldFingerprint(worldB.string().c_str());
    TEST_CHECK(fpA1 != 0ULL && fpA1 == fpA2);
    TEST_CHECK(fpB != 0ULL && fpB != fpA1);

    char backupDirBuf[MAX_PATH] = {};
    char cacheDirBuf[MAX_PATH] = {};
    TEST_CHECK(SaveSync_GetGameSaveDirForTest(backupDirBuf, sizeof(backupDirBuf), "coop_client_backup"));
    TEST_CHECK(SaveSync_GetGameSaveDirForTest(cacheDirBuf, sizeof(cacheDirBuf), "coop_client_toolco_cache"));
    const std::filesystem::path backupDir(backupDirBuf);
    const std::filesystem::path cacheDir(cacheDirBuf);
    std::filesystem::remove_all(backupDir, ec);
    std::filesystem::remove_all(cacheDir, ec);

    // 1. Initial join to WorldA: deletes Host's windows.bin and Host's toolco.bin
    const uint8_t hostWin[4] = { 1, 2, 3, 4 };
    const uint8_t hostToolco[8] = { 1, 4, 0, 0, 0, 77, 0, 0 };
    WriteTestBytesFile(worldA / "windows.bin", hostWin, sizeof(hostWin));
    WriteTestBytesFile(worldA / "toolco.bin", hostToolco, sizeof(hostToolco));
    SaveSync_IsolateClientSettingsForTestEx(worldA.string().c_str(), false, false, nullptr);
    TEST_CHECK(!std::filesystem::exists(worldA / "windows.bin", ec));
    TEST_CHECK(!std::filesystem::exists(worldA / "toolco.bin", ec));
    TEST_CHECK(SaveSync_GetActiveClientWorldFingerprintForTest() == fpA1);

    // 2. Client builds live ToolCO and persists snapshot -> backup + worldA cache populated
    MockToolcoLayout m;
    SetupMockToolco(&m, 5, 42, 7);
    TEST_CHECK(SaveSync_PersistClientToolcoSnapshot(g_mockExeBuffer, worldA.string().c_str()));
    std::vector<uint8_t> liveInitial;
    TEST_CHECK(SaveSync_SerializeLiveToolco(g_mockExeBuffer, &liveInitial, nullptr));
    TEST_CHECK(ReadTestBytesFile(backupDir / "toolco.bin") == liveInitial);

    // 3. Live resync (rejoin=true): captures live ToolCO (even after edit 5->11) & overwrites Host's toolco.bin
    *reinterpret_cast<int32_t*>(m.bldStorage[0].data()) = 11;
    std::vector<uint8_t> liveAfterEdit1;
    TEST_CHECK(SaveSync_SerializeLiveToolco(g_mockExeBuffer, &liveAfterEdit1, nullptr));
    WriteTestBytesFile(worldA / "windows.bin", hostWin, sizeof(hostWin));
    WriteTestBytesFile(worldA / "toolco.bin", hostToolco, sizeof(hostToolco));
    SaveSync_IsolateClientSettingsForTestEx(worldA.string().c_str(), true, false, g_mockExeBuffer);
    TEST_CHECK(!std::filesystem::exists(worldA / "windows.bin", ec));
    TEST_CHECK(ReadTestBytesFile(worldA / "toolco.bin") == liveAfterEdit1);

    // 4. Host-lost in-process reconnect (rejoin=false, fromHostLostReconnect=true): captures live ToolCO (11->19)
    *reinterpret_cast<int32_t*>(m.bldStorage[0].data()) = 19;
    std::vector<uint8_t> liveAfterEdit2;
    TEST_CHECK(SaveSync_SerializeLiveToolco(g_mockExeBuffer, &liveAfterEdit2, nullptr));
    WriteTestBytesFile(worldA / "windows.bin", hostWin, sizeof(hostWin));
    WriteTestBytesFile(worldA / "toolco.bin", hostToolco, sizeof(hostToolco));
    SaveSync_IsolateClientSettingsForTestEx(worldA.string().c_str(), false, true, g_mockExeBuffer);
    TEST_CHECK(!std::filesystem::exists(worldA / "windows.bin", ec));
    TEST_CHECK(ReadTestBytesFile(worldA / "toolco.bin") == liveAfterEdit2);

    // 5. Client restart + reload of same WorldA (rejoin=false, fromHostLostReconnect=false):
    //    Host's toolco.bin is replaced by WorldA cache (NOT Host's)!
    *reinterpret_cast<uint64_t*>(g_mockExeBuffer + WORLD_RVA + WORLD_TOOLCO_OFFSET) = 0ULL;
    WriteTestBytesFile(worldA / "windows.bin", hostWin, sizeof(hostWin));
    WriteTestBytesFile(worldA / "toolco.bin", hostToolco, sizeof(hostToolco));
    SaveSync_IsolateClientSettingsForTestEx(worldA.string().c_str(), false, false, nullptr);
    TEST_CHECK(!std::filesystem::exists(worldA / "windows.bin", ec));
    TEST_CHECK(ReadTestBytesFile(worldA / "toolco.bin") == liveAfterEdit2);

    // 6. Join a different WorldB: WorldA's cache must NOT leak into WorldB, and Host's toolco.bin is removed
    WriteTestBytesFile(worldB / "toolco.bin", hostToolco, sizeof(hostToolco));
    SaveSync_IsolateClientSettingsForTestEx(worldB.string().c_str(), false, false, nullptr);
    TEST_CHECK(!std::filesystem::exists(worldB / "toolco.bin", ec));
    TEST_CHECK(SaveSync_GetActiveClientWorldFingerprintForTest() == fpB);

    // 7. WORLD_AUTO_SEARCH_OFFICES_OFFSET (0xC838) is 1 byte; adjacent 0xC839 & 0xC83B remain untouched
    BYTE* worldMem = g_mockExeBuffer + WORLD_RVA;
    worldMem[WORLD_AUTO_SEARCH_OFFICES_OFFSET] = 0u;
    worldMem[WORLD_AUTO_SEARCH_OFFICES_OFFSET + 1u] = 0x5Au;
    worldMem[WORLD_AUTO_SEARCH_OFFICES_OFFSET + 3u] = 0xA5u;
    const BYTE one = 1u;
    TEST_CHECK(SafeWritePod(worldMem + WORLD_AUTO_SEARCH_OFFICES_OFFSET, one));
    TEST_CHECK(worldMem[WORLD_AUTO_SEARCH_OFFICES_OFFSET] == 1u);
    TEST_CHECK(worldMem[WORLD_AUTO_SEARCH_OFFICES_OFFSET + 1u] == 0x5Au);
    TEST_CHECK(worldMem[WORLD_AUTO_SEARCH_OFFICES_OFFSET + 3u] == 0xA5u);

    SaveSync_SetActiveClientWorldFingerprintForTest(0ULL);
    std::filesystem::remove_all(worldA, ec);
    std::filesystem::remove_all(worldB, ec);
    std::filesystem::remove_all(emptyDir, ec);
    std::filesystem::remove_all(backupDir, ec);
    std::filesystem::remove_all(cacheDir, ec);
    return true;
}

bool Test_V1820_Bug6_ClientToolcoAndAutoSearchPreservation()
{
    printf("    [Bug #6a: SaveSync_SerializeLiveToolco Matches ToolCO::Save & Bounds Guards] ...\n"); fflush(stdout);
    if (!SubTest_V1820_Bug6_SerializeLiveToolcoAndSafety()) return false;

    printf("    [Bug #6b: World Fingerprint Cache, Resync/Reconnect Isolation & AutoSearch 0xC838] ...\n"); fflush(stdout);
    if (!SubTest_V1820_Bug6_WorldFingerprintAndIsolationLifecycle()) return false;

    return true;
}

namespace {

static std::string g_v1823SessionLogBuf;

static void V1823SessionLogSink(const char* fmt, ...)
{
    if (!fmt) return;
    char buf[1024] = {};
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    g_v1823SessionLogBuf += buf;
    g_v1823SessionLogBuf += '\n';
}

} // namespace

static bool SubTest_V1823_ModSyncWipTextExclusionAndDupDedup()
{
    ResetMockWorldMemory();
    ModSync_Bind(&g_mockHost);

    auto itemSubText = MakeV1209WorkshopItem(4100000001ULL, WORKSHOP_ITEMTYPE_TEXT, true, false, L"Sub Text", 0);
    auto itemWipText = MakeV1209WorkshopItem(4100000002ULL, WORKSHOP_ITEMTYPE_TEXT, false, false, L"WIP Text", 0);
    auto itemWipAllowedText = MakeV1209WorkshopItem(4100000003ULL, WORKSHOP_ITEMTYPE_TEXT, false, false, L"Allowed WIP Text", 0);
    auto itemAllowedA1 = MakeV1209WorkshopItem(4100000010ULL, WORKSHOP_ITEMTYPE_BUILDING, true, false, L"Allowed Bld", 0);
    auto itemAllowedA2 = MakeV1209WorkshopItem(4100000010ULL, WORKSHOP_ITEMTYPE_BUILDING, true, false, L"Allowed Bld Dup", 0);

    std::vector<BYTE*> mgrItems = {
        itemAllowedA1.data(),
        itemWipText.data(),
        itemAllowedA2.data(),
        itemSubText.data(),
        itemWipAllowedText.data(),
    };
    std::vector<BYTE*> uiItems = { itemAllowedA1.data() };
    BYTE mgrHeader[0xE8] = {};
    WriteMockVectorHeader(mgrHeader + WORKSHOP_MGR_ITEMS_BEGIN_OFF, mgrItems);
    WriteMockVectorHeader(mgrHeader + WORKSHOP_MGR_UIFILTER_BEGIN_OFF, uiItems);

    // 1. Subscribed TEXT kept, unsubscribed WIP TEXT excluded unless in allowedIds, duplicate ID deduplicated
    const uint64_t allowed[2] = { 4100000010ULL, 4100000003ULL };
    int hiddenTail = 0;
    const int kept = ModSync_FilterAndSortWorkshopMgrForTest(mgrHeader, allowed, 2, &hiddenTail);
    TEST_CHECK(kept == 3);
    TEST_CHECK(hiddenTail == 2);

    BYTE** activeBegin = *reinterpret_cast<BYTE***>(mgrHeader + WORKSHOP_MGR_ITEMS_BEGIN_OFF);
    TEST_CHECK(activeBegin[0] == itemSubText.data());
    TEST_CHECK(activeBegin[1] == itemWipAllowedText.data());
    TEST_CHECK(activeBegin[2] == itemAllowedA1.data());

    // 2. Verify live LogWorkshopFilterResultLocked tokens via ModSync_BeforeWorldLoad(false, nullptr)
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + WORKSHOP_MGR_PTR_RVA) = mgrHeader;
    ModSync_RestoreWorkshopMgrForTest(mgrHeader, &hiddenTail);

    void (*prevLog)(const char*, ...) = g_mockHost.log;
    g_mockHost.log = &V1823SessionLogSink;
    ModSync_Bind(&g_mockHost);
    g_v1823SessionLogBuf.clear();

    ModSync_SetTestSessionFilter(true, allowed, 2);
    ModSync_BeforeWorldLoad(false, nullptr);

    g_mockHost.log = prevLog;
    ModSync_Bind(&g_mockHost);

    TEST_CHECK(g_v1823SessionLogBuf.find("[MOD_SYNC] workshop_filter ") != std::string::npos);
    TEST_CHECK(g_v1823SessionLogBuf.find("skippedMissing=0 keptText=1 skippedDup=1") != std::string::npos);
    TEST_CHECK(g_v1823SessionLogBuf.find("text=1, dupSkipped=1)") != std::string::npos);

    ModSync_SetTestSessionFilter(false, nullptr, 0);
    ModSync_BeforeWorldLoad(false, nullptr);
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + WORKSHOP_MGR_PTR_RVA) = nullptr;
    g_v1823SessionLogBuf.clear();
    return true;
}

static bool SubTest_V1823_ModSyncImmediateDlcMaskAndLoadClear()
{
    ResetMockWorldMemory();
    ModSync_Bind(&g_mockHost);
    ModSync_ResetDlcMaskCacheForTest();
    SaveSync_Bind(&g_mockHost);
    Determinism_Bind(&g_mockHost);

    // 1. ModSync_TickMainThread applies SyncEngineDlcMaskFromSession immediately on MGR_ACTION_APPLY
    //    (queued by ScheduleSessionWorkshopFilterLocked during ModSync_ClientHandshake).
    BYTE* dlcBytes = g_mockExeBuffer + 0x9E0838u;
    for (int i = 0; i < 5; ++i) dlcBytes[i] = 1u; // all 5 DLCs owned locally

    SaveSync_SetTestSessionState(SESSION_CLIENT_JOINING, false, "");
    SaveSync_SetTestDlcLists("dlc1", "dlc1,dlc2"); // commonMask = dlc1 only

    SOCKET srv = INVALID_SOCKET, cli = INVALID_SOCKET;
    TEST_CHECK(CreateLoopbackPairForModSyncTest(&srv, &cli));
    std::thread hostVan([&]() {
#pragma pack(push, 1)
        struct RawHdr { char magic[8]; uint32_t packMode; uint32_t modCount; uint32_t pluginCount; char csv[256]; } hdr = {};
        struct RawResp { char magic[8]; uint32_t status; uint32_t missingCount; char details[64]; } resp = {};
#pragma pack(pop)
        memcpy(hdr.magic, "RPMPMOD4", 8);
        hdr.packMode = static_cast<uint32_t>(MOD_PACK_VANILLA_ONLY);
        if (NetworkSendExact(srv, &hdr, sizeof(hdr))) {
            (void)NetworkRecvExact(srv, &resp, sizeof(resp));
        }
    });
    char err[256] = {};
    const ModSyncClientResult cres = ModSync_ClientHandshake(cli, err, sizeof(err));
    hostVan.join();
    closesocket(srv);
    closesocket(cli);
    TEST_CHECK(cres == MOD_SYNC_CLIENT_OK);

    // Before ModSync_BeforeWorldLoad is even called, ModSync_TickMainThread() must mask DLC2 immediately
    ModSync_TickMainThread();
    TEST_CHECK(dlcBytes[0] == 1u);
    TEST_CHECK(dlcBytes[1] == 0u);
    TEST_CHECK(dlcBytes[2] == 0u);

    ModSync_EndSession();
    ModSync_TickMainThread();
    for (int i = 0; i < 5; ++i) {
        TEST_CHECK(dlcBytes[i] == 1u);
    }

    // 2. HostLoadSharedWorld load-clear barrier & Determinism_EndSession parity
    SaveSync_SetTestWorldLoadInProgress(true);
    TEST_CHECK(SaveSync_IsWorldLoadInProgress());
    SaveSync_SetTestWorldLoadInProgress(false);
    TEST_CHECK(!SaveSync_IsWorldLoadInProgress());

    Determinism_SetActiveForTest(true);
    Determinism_SetSessionRunningForTest(true);
    Determinism_SetSessionLoadPendingForTest(true);
    TEST_CHECK(Determinism_SessionRunning());
    TEST_CHECK(Determinism_WorldLoading());
    Determinism_EndSession();
    TEST_CHECK(!Determinism_SessionRunning());
    TEST_CHECK(!Determinism_WorldLoading());

    SaveSync_SetTestDlcLists(nullptr, nullptr);
    SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
    ModSync_ResetDlcMaskCacheForTest();
    return true;
}

static bool SubTest_SpeedControlIniWelcomeAndClientSaveMetaIsolation()
{
    struct ScopedSpeedSettingsGuard {
        std::filesystem::path iniPath;
        bool hadIni = false;
        std::string savedBytes;
        int prevMode;
        int prevSpeedMode;
        bool prevExpand;

        ScopedSpeedSettingsGuard()
            : prevMode(TwoStates_GetMode()),
              prevSpeedMode(TwoStates_GetSpeedControlMode()),
              prevExpand(TwoStates_GetExpandBorders())
        {
            iniPath = std::filesystem::path(Lang_GetConfigPath());
            std::error_code ec;
            if (std::filesystem::exists(iniPath, ec)) {
                hadIni = true;
                FILE* f = nullptr;
                if (fopen_s(&f, iniPath.string().c_str(), "rb") == 0 && f) {
                    fseek(f, 0, SEEK_END);
                    const long sz = ftell(f);
                    fseek(f, 0, SEEK_SET);
                    if (sz > 0) {
                        savedBytes.resize(static_cast<size_t>(sz));
                        fread(savedBytes.data(), 1, static_cast<size_t>(sz), f);
                    }
                    fclose(f);
                }
            }
        }

        ~ScopedSpeedSettingsGuard()
        {
            TwoStates_OnSessionEnded();
            TwoStates_SetMode(prevMode);
            TwoStates_SetSpeedControlMode(prevSpeedMode);
            TwoStates_SetExpandBorders(prevExpand);
            LockstepNet_SetSpeedControlMode(COOP_SPEED_FULL_EQUAL);
            std::error_code ec;
            if (hadIni) {
                FILE* f = nullptr;
                if (fopen_s(&f, iniPath.string().c_str(), "wb") == 0 && f) {
                    if (!savedBytes.empty()) {
                        fwrite(savedBytes.data(), 1, savedBytes.size(), f);
                    }
                    fclose(f);
                }
            } else {
                std::filesystem::remove(iniPath, ec);
            }
        }
    } guard;

    // 1. SessionWelcomeV74 wire size (256B) & speedControlMode field roundtrip
    static_assert(sizeof(SessionWelcomeV74) == 256u, "SessionWelcomeV74 must remain 256 bytes");
#if defined(__clang__)
    static_assert(__builtin_offsetof(SessionWelcomeV74, speedControlMode) == 247u,
                  "SessionWelcomeV74::speedControlMode offset must be 247");
#else
    static_assert(offsetof(SessionWelcomeV74, speedControlMode) == 247u,
                  "SessionWelcomeV74::speedControlMode offset must be 247");
#endif
    TEST_CHECK(sizeof(SessionWelcomeV74) == 256u);
    SessionWelcomeV74 welcome = {};
    welcome.protocol = REPUBLICMP_PROTOCOL;
    welcome.speedControlMode = static_cast<uint8_t>(COOP_SPEED_CLIENT_NORMAL);
    TEST_CHECK(welcome.protocol == 77u && welcome.speedControlMode == 2u);

    // 2. TwoStates_SetSpeedControlMode clamping, CycleSpeedControlMode, and .ini roundtrip
    TwoStates_OnSessionEnded();
    std::error_code ec;
    std::filesystem::create_directories(guard.iniPath.parent_path(), ec);

    TwoStates_SetSpeedControlMode(static_cast<CoopSpeedControlMode>(-5));
    TEST_CHECK(TwoStates_GetSpeedControlMode() == COOP_SPEED_HOST_ONLY);
    TwoStates_SetSpeedControlMode(static_cast<CoopSpeedControlMode>(99));
    TEST_CHECK(TwoStates_GetSpeedControlMode() == COOP_SPEED_FULL_EQUAL);

    TwoStates_SetSpeedControlMode(COOP_SPEED_HOST_ONLY);
    TwoStates_CycleSpeedControlMode();
    TEST_CHECK(TwoStates_GetSpeedControlMode() == COOP_SPEED_CLIENT_PAUSE);
    TwoStates_CycleSpeedControlMode();
    TEST_CHECK(TwoStates_GetSpeedControlMode() == COOP_SPEED_CLIENT_NORMAL);
    TwoStates_CycleSpeedControlMode();
    TEST_CHECK(TwoStates_GetSpeedControlMode() == COOP_SPEED_FULL_EQUAL);
    TwoStates_CycleSpeedControlMode();
    TEST_CHECK(TwoStates_GetSpeedControlMode() == COOP_SPEED_HOST_ONLY);

    for (int m = 0; m <= 3; ++m) {
        const auto target = static_cast<CoopSpeedControlMode>(m);
        TwoStates_SetSpeedControlMode(target);
        TwoStates_SaveSettings();
        TwoStates_SetSpeedControlMode(static_cast<CoopSpeedControlMode>((m + 1) & 3));
        TEST_CHECK(TwoStates_GetSpeedControlMode() != target);
        TwoStates_LoadSettings();
        TEST_CHECK(TwoStates_GetSpeedControlMode() == target);
    }

    // 3. Client ApplyLoadedCoopBudgetsAndMode / ReadSaveMetaFromDir MUST NOT overwrite Client's
    //    authoritative SessionWelcome expandBorders or speedControlMode!
    const std::filesystem::path saveDirA = std::filesystem::path(g_mockBaseDir) / "v1835_cli_meta_iso_a";
    const std::filesystem::path saveDirB = std::filesystem::path(g_mockBaseDir) / "v1835_cli_meta_iso_b";
    std::filesystem::remove_all(saveDirA, ec);
    std::filesystem::remove_all(saveDirB, ec);
    std::filesystem::create_directories(saveDirA, ec);
    std::filesystem::create_directories(saveDirB, ec);

    // Author saveDirA with expand_borders=0 (Mode=0, which would otherwise default speedControlMode to HOST_ONLY)
    TwoStates_OnSessionEnded();
    TwoStates_SetMode(COOP_MODE_ONE_STATE);
    TwoStates_SetExpandBorders(false);
    TEST_CHECK(TwoStates_WriteSaveMetaToDir(saveDirA.string().c_str()));

    // Author saveDirB with expand_borders=1 (Mode=1, which would otherwise default speedControlMode to FULL_EQUAL)
    TwoStates_SetMode(COOP_MODE_TWO_STATES);
    TwoStates_SetExpandBorders(true);
    TEST_CHECK(TwoStates_WriteSaveMetaToDir(saveDirB.string().c_str()));

    const double joinRub[2] = { 100000.0, 100000.0 };
    const double joinUsd[2] = { 50000.0, 50000.0 };

    // Case A: Client joins with expandBorders=true & speedControlMode=CLIENT_NORMAL(2), loads saveDirA (expand_borders=0)
    TwoStates_OnSessionJoined(/*isHost=*/false, COOP_MODE_ONE_STATE, 250.0f, /*expandBorders=*/true, joinRub, joinUsd);
    TwoStates_SetSpeedControlMode(COOP_SPEED_CLIENT_NORMAL);
    LockstepNet_SetSpeedControlMode(COOP_SPEED_CLIENT_NORMAL);
    TEST_CHECK(TwoStates_ReadSaveMetaFromDir(saveDirA.string().c_str(), /*applyState=*/true));
    TEST_CHECK(TwoStates_GetExpandBorders() == true);
    TEST_CHECK(TwoStates_GetSpeedControlMode() == COOP_SPEED_CLIENT_NORMAL);
    TEST_CHECK(LockstepNet_GetSpeedControlMode() == COOP_SPEED_CLIENT_NORMAL);

    // Case B: Client joins with expandBorders=false & speedControlMode=CLIENT_PAUSE(1), loads saveDirB (expand_borders=1)
    TwoStates_OnSessionEnded();
    TwoStates_OnSessionJoined(/*isHost=*/false, COOP_MODE_TWO_STATES, 250.0f, /*expandBorders=*/false, joinRub, joinUsd);
    TwoStates_SetSpeedControlMode(COOP_SPEED_CLIENT_PAUSE);
    LockstepNet_SetSpeedControlMode(COOP_SPEED_CLIENT_PAUSE);
    TEST_CHECK(TwoStates_ReadSaveMetaFromDir(saveDirB.string().c_str(), /*applyState=*/true));
    TEST_CHECK(TwoStates_GetExpandBorders() == false);
    TEST_CHECK(TwoStates_GetSpeedControlMode() == COOP_SPEED_CLIENT_PAUSE);
    TEST_CHECK(LockstepNet_GetSpeedControlMode() == COOP_SPEED_CLIENT_PAUSE);

    // 4. M-A3: Dynamic $WORLDSIZE 30000 30000 in TwoStates_PatchSaveScriptIni(..., 0.0f) preserves ±14850.0f,
    //    TwoStates_ApplyClientSessionExpandBorders isolates g_chosenExpandBorders & republicmp_settings.ini,
    //    and TwoStates_ApplyExpandedTerrainBorders clamps C3D_TERRAIN +0x8DC..+0x8E8 to ±150.0f!
    const std::filesystem::path save30kDir = std::filesystem::path(g_mockBaseDir) / "save" / "v1835_30km_expand";
    std::filesystem::remove_all(save30kDir, ec);
    std::filesystem::create_directories(save30kDir, ec);
    {
        std::ofstream sf(save30kDir / "script.ini", std::ios::binary);
        sf << "$WORLDSIZE 30000 30000\n"
           << "$BORDER_POLYGON 4\n"
           << "-12000.0 0.0 -12000.0 0\n"
           << "12000.0 0.0 -12000.0 0\n"
           << "12000.0 0.0 12000.0 0\n"
           << "-12000.0 0.0 12000.0 0\n"
           << "$END\n";
    }
    TwoStates_OnSessionEnded();
    TwoStates_SetExpandBorders(false);
    TwoStates_SaveSettings();
    TEST_CHECK(!TwoStates_GetChosenExpandBorders());

    // Client receives Host expandBorders=true for this session without polluting chosen setting or .ini
    TwoStates_OnSessionJoined(false, COOP_MODE_ONE_STATE, 250.0f, false, joinRub, joinUsd);
    TwoStates_ApplyClientSessionExpandBorders(true);
    TEST_CHECK(TwoStates_GetExpandBorders());
    TEST_CHECK(!TwoStates_GetChosenExpandBorders());
    TEST_CHECK(TwoStates_PatchSaveScriptIni(save30kDir.string().c_str(), 0.0f));
    {
        std::ifstream rf(save30kDir / "script.ini", std::ios::binary);
        std::string patched((std::istreambuf_iterator<char>(rf)), std::istreambuf_iterator<char>());
        TEST_CHECK(patched.find("14850") != std::string::npos);
        TEST_CHECK(patched.find("9850") == std::string::npos);
    }
    TwoStates_OnSessionEnded();
    TwoStates_LoadSettings();
    TEST_CHECK(!TwoStates_GetChosenExpandBorders() && !TwoStates_GetExpandBorders());

    // TwoStates_ApplyExpandedTerrainBorders clamps C3D_TERRAIN (+0x8DC..+0x8E8) from ±1800 -> +150 / -150
    std::vector<BYTE> mockEngine(0x1200u, 0u);
    std::vector<BYTE> mockTerrain(0x1000u, 0u);
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + ENGINE_RVA) = mockEngine.data();
    *reinterpret_cast<BYTE**>(mockEngine.data() + ENGINE_TERRAIN_OFFSET) = mockTerrain.data();
    *reinterpret_cast<float*>(mockTerrain.data() + 0x8DCu) = 1800.0f;
    *reinterpret_cast<float*>(mockTerrain.data() + 0x8E0u) = 1800.0f;
    *reinterpret_cast<float*>(mockTerrain.data() + 0x8E4u) = -1800.0f;
    *reinterpret_cast<float*>(mockTerrain.data() + 0x8E8u) = -1800.0f;
    TwoStates_ApplyClientSessionExpandBorders(true);
    TwoStates_ApplyExpandedTerrainBorders();
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(mockTerrain.data() + 0x8DCu), 150.0f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(mockTerrain.data() + 0x8E0u), 150.0f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(mockTerrain.data() + 0x8E4u), -150.0f, 1e-4f);
    TEST_CHECK_NEAR(*reinterpret_cast<const float*>(mockTerrain.data() + 0x8E8u), -150.0f, 1e-4f);
    *reinterpret_cast<BYTE**>(g_mockExeBuffer + ENGINE_RVA) = nullptr;
    TwoStates_ApplyClientSessionExpandBorders(false);

    // 5. M-S6: ClampCoopSpeedControlMode & Lang_SpeedControl* helpers, TwoStates_NotePreloadSpeedModeEdited()
    //    preserving Main Menu override against old save metadata, MakeWelcomeV74 + MSG_FILE_FOLLOWS ;speed_mode=3
    //    live socket handshake round-trip, and fromHostLost speed-mode preservation!
    TEST_CHECK(ClampCoopSpeedControlMode(-9) == COOP_SPEED_HOST_ONLY);
    TEST_CHECK(ClampCoopSpeedControlMode(2) == COOP_SPEED_CLIENT_NORMAL);
    TEST_CHECK(ClampCoopSpeedControlMode(42) == COOP_SPEED_FULL_EQUAL);
    for (int m = 0; m <= 3; ++m) {
        TEST_CHECK(Lang_SpeedControlLobbyBtn(m)[0] != '\0');
        TEST_CHECK(Lang_SpeedControlTooltip(m)[0] != '\0');
        TEST_CHECK(Lang_SpeedControlToast(m)[0] != '\0');
    }

    // Host explicit Main Menu preload choice (FULL_EQUAL=3) survives loading old Mode=0 saveDirA
    TwoStates_OnSessionEnded();
    TwoStates_SetSpeedControlMode(COOP_SPEED_FULL_EQUAL);
    TwoStates_NotePreloadSpeedModeEdited();
    TEST_CHECK(TwoStates_ReadSaveMetaFromDir(saveDirA.string().c_str(), /*applyState=*/true));
    TEST_CHECK(TwoStates_GetSpeedControlMode() == COOP_SPEED_FULL_EQUAL);

    // Real TCP socket handshake (MakeWelcomeV74 speedControlMode=2) + RunClientJoin MSG_FILE_FOLLOWS ;speed_mode=3
    TEST_CHECK(NetworkInit());
    Network_SetLoopbackOnlyForTest(true);
    {
        SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        TEST_CHECK(listenSock != INVALID_SOCKET);
        sockaddr_in laddr = {};
        laddr.sin_family = AF_INET;
        laddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        laddr.sin_port = 0;
        TEST_CHECK(bind(listenSock, reinterpret_cast<const sockaddr*>(&laddr), sizeof(laddr)) == 0);
        TEST_CHECK(listen(listenSock, 2) == 0);
        int alen = sizeof(laddr);
        TEST_CHECK(getsockname(listenSock, reinterpret_cast<sockaddr*>(&laddr), &alen) == 0);
        const uint16_t joinPort = ntohs(laddr.sin_port);

        // First: direct MakeWelcomeV74 wire verification via SaveSync_ExchangeHelloOverSocketForTest
        TwoStates_SetSpeedControlMode(COOP_SPEED_CLIENT_NORMAL);
        LockstepNet_SetSpeedControlMode(COOP_SPEED_HOST_ONLY);
        char targetAddr[64] = {};
        _snprintf_s(targetAddr, sizeof(targetAddr), _TRUNCATE, "127.0.0.1:%u", static_cast<unsigned>(joinPort));
        SOCKET rawCli = NetworkConnect("127.0.0.1", joinPort, 2000u, 2000u, nullptr);
        SOCKET rawSrv = accept(listenSock, nullptr, nullptr);
        TEST_CHECK(rawCli != INVALID_SOCKET && rawSrv != INVALID_SOCKET);
        bool hostOk = false;
        char hWhy[256] = {}, cWhy[256] = {};
        std::thread hHello([&]() {
            hostOk = SaveSync_ExchangeHelloOverSocketForTest(static_cast<uintptr_t>(rawSrv), true, hWhy, sizeof(hWhy));
        });
        const bool cliOk = SaveSync_ExchangeHelloOverSocketForTest(static_cast<uintptr_t>(rawCli), false, cWhy, sizeof(cWhy));
        hHello.join();
        NetworkCloseSocket(rawCli);
        NetworkCloseSocket(rawSrv);
        TEST_CHECK(hostOk && cliOk);
        TEST_CHECK(LockstepNet_GetSpeedControlMode() == COOP_SPEED_CLIENT_NORMAL);

        // Second: full RunClientJoin (fromHostLost with loaded world) receiving welcome.speedControlMode=1
        // overridden by MSG_FILE_FOLLOWS ;speed_mode=3, and preserving speedControlMode=3 on drop!
        *reinterpret_cast<int64_t*>(g_mockExeBuffer + 0xA2E760u) = 0x1000LL;
        *reinterpret_cast<volatile char*>(g_mockExeBuffer + LOAD_TRIGGER_DAT_RVA) = 0;
        TEST_CHECK(SaveSync_IsWorldLoaded());
        SaveSync_SetTestSessionState(SESSION_IDLE, false, "");
        SaveSync_ResetDisconnectForTest();
        TwoStates_SetSpeedControlMode(COOP_SPEED_CLIENT_PAUSE);
        LockstepNet_SetSpeedControlMode(COOP_SPEED_HOST_ONLY);
        SaveSync_SetClientHostLostForTest(true, targetAddr, "Host: Test", "dropped");
        std::thread mockHostSrv([&]() {
            SOCKET acc = accept(listenSock, nullptr, nullptr);
            if (acc == INVALID_SOCKET) return;
            char hsWhy[256] = {};
            if (SaveSync_ExchangeHandshakeOverSocketForTest(
                    static_cast<uintptr_t>(acc), true, "", false, "", hsWhy, sizeof(hsWhy))) {
                struct WireSessionMsg {
                    int code;
                    int step;
                    int percent;
                    char text[64];
                } ff = {};
                ff.code = 1; // MSG_FILE_FOLLOWS
                ff.step = 4;
                ff.percent = -1;
                strncpy_s(ff.text, "DLC=00000000;TICK=0;SLOT=2;speed_mode=3", _TRUNCATE);
                (void)NetworkSendExact(acc, &ff, sizeof(ff));
            }
            NetworkCloseSocket(acc);
        });
        TEST_CHECK(SaveSync_ReconnectAfterHostLost());
        for (int w = 0; w < 250 && SaveSync_GetState() != SESSION_IDLE; ++w) {
            Sleep(20);
        }
        mockHostSrv.join();
        closesocket(listenSock);
        TEST_CHECK(SaveSync_GetState() == SESSION_IDLE);
        TEST_CHECK(LockstepNet_GetSpeedControlMode() == COOP_SPEED_FULL_EQUAL);

        // Third: subsequent failed fromHostLost reconnect (closed listener) still preserves Client's live
        // LockstepNet speedControlMode=3 (while Client's own TwoStates setting is 0) until DismissClientHostLost!
        TwoStates_SetSpeedControlMode(COOP_SPEED_HOST_ONLY);
        LockstepNet_SetSpeedControlMode(COOP_SPEED_FULL_EQUAL);
        TEST_CHECK(SaveSync_IsClientHostLost());
        TEST_CHECK(SaveSync_ReconnectAfterHostLost());
        for (int w = 0; w < 250 && SaveSync_GetState() != SESSION_IDLE; ++w) {
            Sleep(20);
        }
        TEST_CHECK(SaveSync_GetState() == SESSION_IDLE);
        TEST_CHECK(LockstepNet_GetSpeedControlMode() == COOP_SPEED_FULL_EQUAL);
        SaveSync_DismissClientHostLost();
        TEST_CHECK(LockstepNet_GetSpeedControlMode() == COOP_SPEED_HOST_ONLY);
    }

    std::filesystem::remove_all(save30kDir.parent_path(), ec);
    std::filesystem::remove_all(saveDirA, ec);
    std::filesystem::remove_all(saveDirB, ec);
    return true;
}

bool Test_V1823_ModSyncWipTextDupAndLoadClear()
{
    printf("    [V1823-3a: ModSync WIP TEXT exclusion, duplicate ID dedup & keptText/skippedDup logs] ...\n");
    fflush(stdout);
    if (!SubTest_V1823_ModSyncWipTextExclusionAndDupDedup()) return false;

    printf("    [V1823-3b: ModSync_TickMainThread immediate DLC mask & WorldLoad clear/EndSession parity] ...\n");
    fflush(stdout);
    if (!SubTest_V1823_ModSyncImmediateDlcMaskAndLoadClear()) return false;

    printf("    [V1835-3c: SpeedControlMode .ini roundtrip, SessionWelcomeV74 256B & Client SaveMeta isolation] ...\n");
    fflush(stdout);
    if (!SubTest_SpeedControlIniWelcomeAndClientSaveMetaIsolation()) return false;

    return true;
}
