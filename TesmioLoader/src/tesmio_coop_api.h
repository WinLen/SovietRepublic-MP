// tesmio_coop_api.h - Public Pure-C Tier-2 Co-op SDK for TesmioLoader plugins.
//
// Zero STL, zero C++ types, zero cross-CRT allocation ownership (/MT-safe).
// A plugin queries this optional service in TsmPluginStart via:
//
//   const TsmCoopSyncApi_v1* coop = (const TsmCoopSyncApi_v1*)
//       host->consume(TSM_SERVICE_COOP_SYNC, TSM_COOP_SYNC_VERSION);
//
// When RepublicMP.dll is absent, consume() returns NULL and the plugin runs
// standalone in singleplayer. When RepublicMP.dll is present, sendCommand()
// executes immediately in singleplayer and routes deterministically through
// Lockstep (with TwoStates territory/treasury checks) during Co-op sessions.

#ifndef TESMIO_COOP_API_H
#define TESMIO_COOP_API_H

#include <stddef.h>

#define TSM_SERVICE_COOP_SYNC     "tesmio.coop_sync.v1"
#define TSM_COOP_SYNC_VERSION     1u
#define TSM_COOP_MAX_CMD_PAYLOAD  4096u
#define TSM_COOP_MAX_STATE_BYTES  (256u * 1024u)

// Command validation & TwoStates policy flags for TsmCoopCmdMeta::flags
#define TSM_COOP_CMD_DEFAULT         0u
#define TSM_COOP_CMD_HOST_ONLY       (1u << 0)
#define TSM_COOP_CMD_CHECK_TERRITORY (1u << 1)
#define TSM_COOP_CMD_CHARGE_TREASURY (1u << 2)

#ifdef __cplusplus
extern "C" {
#endif

typedef struct TsmCoopCmdMeta
{
    float    worldX;
    float    worldZ;
    double   costRub;
    double   costUsd;
    unsigned flags;
} TsmCoopCmdMeta;

typedef struct TsmCoopPluginCallbacks_v1
{
    unsigned    structSize;        // sizeof(TsmCoopPluginCallbacks_v1)
    const char* pluginId;          // canonical ASCII plugin stem (e.g. "cities")
    unsigned    pluginNetVersion;  // plugin's own wire/state schema version

    // Invoked on deterministic session start / world load so static caches reset.
    void (*onSessionReset)(unsigned long long sessionSeed, int isCoop, int gameMode);

    // Invoked synchronously on tick boundary (both Host & Client) or immediately offline.
    // senderRole: 0 = Host, 1 = Client. senderStateIdx: 0 = West/Shared, 1 = East.
    void (*onCommand)(int senderRole, int senderStateIdx, unsigned short cmdId,
                      const void* payload, unsigned payloadLen);

    // Serializes deterministic plugin state into save_coop / SaveDelta (<= TSM_COOP_MAX_STATE_BYTES).
    // Returns bytes written (0 when stateless). Never serialize raw pointers!
    unsigned (*saveState)(void* outBuf, unsigned maxLen);
    int      (*loadState)(const void* buf, unsigned len);

    // Fast deterministic 64-bit hash of plugin simulation state for StateHash & DESYNC_DUMP.
    unsigned long long (*hashState)(void);
} TsmCoopPluginCallbacks_v1;

typedef struct TsmCoopSyncApi_v1
{
    unsigned structSize;           // sizeof(TsmCoopSyncApi_v1)
    int      (*registerPlugin)(const TsmCoopPluginCallbacks_v1* cb);
    int      (*unregisterPlugin)(const char* pluginId);
    int      (*isCoopSessionActive)(void);
    int      (*sendCommand)(const char* pluginId, unsigned short cmdId,
                            const void* payload, unsigned payloadLen,
                            const TsmCoopCmdMeta* meta);
    unsigned (*simRandU32)(const char* pluginId, unsigned siteTag);
} TsmCoopSyncApi_v1;

#ifdef __cplusplus
}
#endif

#endif // TESMIO_COOP_API_H
