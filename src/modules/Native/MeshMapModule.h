#pragma once

#include "SqliteDb.h"

#if ARCH_PORTDUINO && HAS_SQLITE3

#include "Observer.h"
#include "concurrency/LockGuard.h"
#include "concurrency/OSThread.h"
#include "mesh/generated/meshtastic/deviceonly.pb.h"
#include "mesh/generated/meshtastic/mesh.pb.h"
#include <cmath>
#include <deque>
#include <stdint.h>
#include <string>
#include <vector>

class NodeDB;

// Codes stored in meshmap.db columns. Append only: rows written by older builds keep their meaning.

/// rx_frame.our_action
enum class MeshMapAction : uint8_t { NONE = 0, RELAYED = 1, RELAY_CANCELLED = 2, FILTERED = 3 };

/// rx_frame.decoded
/// The instantaneous RSSI samples taken while one frame was arriving; n == 0 when none were.
struct MeshMapFrameRssi {
    uint16_t n = 0;
    int16_t min = 0, max = 0; // dBm, antenna-referred like a packet's RSSI
    float mean = 0;
};

enum class MeshMapDecode : uint8_t { NO_CHANNEL = 0, DECODED = 1, FAILED = 2 };

/// route_hop.direction
enum class MeshMapRouteDirection : uint8_t { TOWARDS = 0, BACK = 1 };

/**
 * Native-only passive map of the mesh: who hears whom, how well, and where nodes report themselves, kept in its
 * own SQLite database rather than NodeDB. Node numbers are stored as unsigned 32-bit values in
 * INTEGER columns - bind them with sqlite3_bind_int64, never sqlite3_bind_int.
 *
 * observeRx() sees every received frame before duplicate filtering and decodes its own copy with the
 * channel keys, so each copy of a flood is recorded. It never writes back to the packet or to any
 * routing state. Rows are queued and written in one transaction per flush.
 */
class MeshMapModule : private concurrency::OSThread
{
  public:
    static constexpr const char *DB_FILE_NAME = "meshmap.db";
    static constexpr size_t MAX_QUEUED = 4096;
    static constexpr int32_t FLUSH_INTERVAL_MS = 5000;
    static constexpr uint32_t DEFAULT_RETENTION_DAYS = 30;
    static constexpr int32_t PRUNE_INTERVAL_MS = 60 * 60 * 1000;
    static constexpr int PRUNE_BATCH = 2000; // rows per table per pass, so a large backlog never stalls the main loop
    static constexpr int32_t NODEDB_SNAPSHOT_INTERVAL_MS = 5 * 60 * 1000;

    /// Opens dbPath and migrates it; on failure the module stays inert and isReady() is false.
    /// Rows older than retentionDays are pruned hourly; 0 keeps everything.
    explicit MeshMapModule(const std::string &dbPath, uint32_t retentionDays = DEFAULT_RETENTION_DAYS);
    ~MeshMapModule();

    bool isReady() const { return db.isOpen(); }
    SqliteDb &database() { return db; }

    static int schemaVersion();

    /// Record one received frame. Called for every frame, duplicates included; p is not modified.
    void observeRx(const meshtastic_MeshPacket &p);

    /// How long a noteLoraRx() waits for the observeRx() of its packet, and how many can wait at once.
    static constexpr uint32_t LORA_NOTE_MAX_AGE_MS = 5000;
    static constexpr size_t LORA_NOTE_SLOTS = 16;

    /// From the radio, before it hands p on: the coding-rate denominator and airtime (0 = unknown) observeRx() stores
    /// for this copy. Keyed by the packet's address as well as from and id, since every copy of a flood shares those.
    /// freqErrorHz is the chip's frequency error estimate, NAN when unknown.
    void noteLoraRx(const meshtastic_MeshPacket *p, uint8_t codingRate, uint32_t airtimeMs, float freqErrorHz = NAN,
                    const MeshMapFrameRssi &inFrame = {});

    /// The longest LoRa frame, PacketHeader included, as RadioBuffer holds it.
    static constexpr size_t MAX_FRAME_LEN = 256;

    /// Record a frame the radio read and rejected. Only copies; nothing in it is decoded or routed.
    /// headerValid is 1, 0 or -1 (unknown); bytes is null where the read never filled the buffer.
    void observeCorruptRx(int64_t rxTimeMs, const uint8_t *bytes, size_t len, float snr, int32_t rssi, uint32_t airtimeMs,
                          int16_t error, int8_t headerValid, float freqErrorHz = NAN, const MeshMapFrameRssi &inFrame = {});

    /// The noise table's width: instantaneous RSSI samples are kept as one row per bucket of this many milliseconds.
    static constexpr int64_t NOISE_BUCKET_MS = 10000;

    /// One instantaneous RSSI sample (antenna-referred dBm) taken at rxTimeMs, for the noise table.
    void noteRssiSample(int64_t rxTimeMs, int16_t dbm);

    /// Epoch milliseconds now, as rx_time_ms is stamped.
    static int64_t nowMs();

    /// Write everything queued so far. Returns the number of observations written.
    size_t flush();

    /// Flush, checkpoint the WAL into the main file and close. Idempotent; the module is inert afterwards.
    void shutdown();

    size_t queued();
    uint32_t droppedCount() const { return dropped; }

    /// Who we are and how the radio is set; recorded once per start and again whenever it changes.
    struct SessionParams {
        uint32_t ourNodenum = 0;
        std::string firmware;
        int region = 0;
        int modemPreset = -1; // -1 for custom modem settings
        float frequencyMhz = 0;
        float bandwidthKhz = 0;
        uint8_t spreadFactor = 0, codingRate = 0;
        uint16_t preambleSymbols = 0;
        bool operator==(const SessionParams &o) const
        {
            return ourNodenum == o.ourNodenum && firmware == o.firmware && region == o.region && modemPreset == o.modemPreset &&
                   frequencyMhz == o.frequencyMhz && bandwidthKhz == o.bandwidthKhz && spreadFactor == o.spreadFactor &&
                   codingRate == o.codingRate && preambleSymbols == o.preambleSymbols;
        }
    };
    /// Insert a session row unless p matches the last one recorded by this process. True when a row was written.
    bool recordSession(const SessionParams &p, int64_t nowMs);

    struct PruneResult {
        size_t removed; // rows deleted this pass
        bool more;      // a batch limit was hit; older rows remain
    };
    /// Delete one pass of rows older than the retention window, measured back from nowMs (epoch ms).
    PruneResult prune(int64_t nowMs);

    /// One NodeDB entry and the position NodeDB holds for it, as snapshotNodes() copies them.
    struct NodeSnapshot {
        NodeSnapshot(const meshtastic_NodeInfoLite *node) : node(node) {}
        const meshtastic_NodeInfoLite *node;
        bool hasPosition = false;
        meshtastic_PositionLite position = meshtastic_PositionLite_init_zero;
    };

    /// Upsert these NodeDB entries into the nodedb table, skipping any last heard before the retention window.
    /// Returns the number of rows inserted or changed; unchanged entries are not rewritten.
    size_t snapshotNodes(const std::vector<NodeSnapshot> &nodes, int64_t nowMs);

    /// snapshotNodes() over every entry in nodeDb, our own included, with each one's stored position.
    size_t snapshotNodeDB(NodeDB &nodeDb, int64_t nowMs);

  protected:
    int32_t runOnce() override;

  public:
    /// One received frame as the map keeps it until the next flush.
    struct Observation {
        int64_t rxTimeMs;
        uint32_t sender, destination, packetId, requestId;
        int16_t channelHash; // -1 when the frame arrived already decoded
        uint8_t hopStart, hopLimit, relayByte, nextHopByte, transport;
        uint8_t codingRate; // the x in 4/x from this copy's LoRa header; 0 when unknown
        uint32_t airtimeMs; // as the radio timed this copy; 0 when unknown
        float freqErrorHz;  // the chip's frequency error estimate for this copy; NAN when unknown
        MeshMapFrameRssi inFrame;
        bool wantAck, viaMqtt, hasRssi;
        float snr;
        int32_t rssi;
        uint16_t size;
        MeshMapDecode decoded;
        meshtastic_PortNum portnum;
        uint16_t payloadSize; // 0 unless the port is one the map parses or keeps
        uint8_t payload[meshtastic_Constants_DATA_PAYLOAD_LEN];
        bool hasAirPayload; // a LoRa copy: airPayload holds its size bytes as received
        uint8_t airPayload[sizeof(meshtastic_MeshPacket_encrypted_t::bytes)];
    };

    /// One rejected frame as the map keeps it until the next flush.
    struct CorruptObservation {
        int64_t rxTimeMs;
        float snr;
        int32_t rssi;
        uint32_t airtimeMs; // 0 when unknown
        float freqErrorHz;  // NAN when unknown
        MeshMapFrameRssi inFrame;
        int16_t error;
        int8_t headerValid;
        bool hasRaw;
        uint16_t size;
        uint8_t raw[MAX_FRAME_LEN];
    };

  private:
    enum Stmt {
        INSERT_FRAME,
        INSERT_CORRUPT,
        PRUNE_CORRUPT,
        UPSERT_NODE,
        UPDATE_NODE_USER,
        INSERT_REPORT,
        INSERT_HOP,
        INSERT_POSITION,
        PRUNE_FRAME,
        PRUNE_REPORT,
        PRUNE_HOP,
        PRUNE_POSITION,
        PRUNE_NODE,
        INSERT_SESSION,
        UPSERT_NODEDB,
        PRUNE_NODEDB,
        INSERT_NOISE,
        PRUNE_NOISE,
        STMT_COUNT
    };

    struct LoraNote {
        const meshtastic_MeshPacket *packet; // null when the slot is free
        uint32_t from, id, notedAtMs, airtimeMs;
        uint8_t codingRate;
        float freqErrorHz;
        MeshMapFrameRssi inFrame;
    };

    /// One noise row: the samples taken in the bucket starting at startMs.
    struct NoiseBucket {
        int64_t startMs;
        uint32_t n;
        int16_t min, max;
        int64_t sum;
    };
    void writeNoise(const NoiseBucket &b);
    static void bindFrameRssi(sqlite3_stmt *s, int first, const MeshMapFrameRssi &r);
    /// Consume the note for this copy into o, if one is fresh enough. Call with queueLock held.
    void takeLoraNote(const meshtastic_MeshPacket &p, Observation &o);

    void write(const Observation &o);
    void writeCorrupt(const CorruptObservation &c);
    void writeRoute(const Observation &o, const meshtastic_RouteDiscovery &r, MeshMapRouteDirection dir);
    void writePosition(const Observation &o, const meshtastic_Position &pos);
    bool prepareStatements();
    bool pruneTable(sqlite3_stmt *s, int64_t cutoff, size_t &removed);
    void finalizeStatements();
    int onReboot(void *);

    SqliteDb db;
    sqlite3_stmt *stmts[STMT_COUNT] = {};
    concurrency::Lock queueLock;
    std::deque<Observation> pending;
    std::deque<CorruptObservation> pendingCorrupt; // shares queueLock and MAX_QUEUED with pending
    LoraNote loraNotes[LORA_NOTE_SLOTS] = {};      // also under queueLock
    NoiseBucket noiseBucket = {};                  // the bucket filling now, also under queueLock; n == 0 when empty
    std::deque<NoiseBucket> pendingNoise;          // finished buckets, also under queueLock
    uint32_t dropped = 0;
    uint32_t droppedReported = 0;
    uint32_t retentionDays;
    int32_t msUntilPrune = 0; // counts down in flush ticks, so the first prune runs shortly after start
    int32_t msUntilNodeSnapshot = 0;
    CallbackObserver<MeshMapModule, void *> rebootObserver{this, &MeshMapModule::onReboot};
    SessionParams lastSession;
    bool hasSession = false;
};

extern MeshMapModule *meshMapModule;

#endif
