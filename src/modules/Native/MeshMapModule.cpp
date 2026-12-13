#include "MeshMapModule.h"

#if ARCH_PORTDUINO && HAS_SQLITE3

#include "MeshTypes.h"
#include "NodeDB.h"
#include "RadioInterface.h"
#include "UptimeClock.h"
#include "mesh/CryptoEngine.h"
#include "mesh/Router.h"
#include "mesh/Throttle.h"
#include "mesh/mesh-pb-constants.h"
#include "sleep.h"
#include <cmath>
#include <cstdlib>
#include <sys/time.h>

MeshMapModule *meshMapModule;

// Each entry upgrades the schema by one version; never edit one that has shipped, append a new one.
// Times are epoch seconds, except the *_ms columns (milliseconds, to order copies of one flood).
static const char *const MIGRATIONS[] = {
    // v1
    "CREATE TABLE rx_frame("
    "  rx_time_ms INTEGER NOT NULL,"
    "  sender INTEGER NOT NULL,"
    "  destination INTEGER NOT NULL,"
    "  packet_id INTEGER NOT NULL,"
    "  channel_hash INTEGER,"
    "  hop_start INTEGER,"
    "  hop_limit INTEGER,"
    "  relay_byte INTEGER,"
    "  next_hop_byte INTEGER,"
    "  want_ack INTEGER NOT NULL DEFAULT 0,"
    "  via_mqtt INTEGER NOT NULL DEFAULT 0,"
    "  transport INTEGER NOT NULL DEFAULT 0,"
    "  snr REAL,"
    "  rssi INTEGER,"
    "  size INTEGER NOT NULL,"
    "  airtime_ms INTEGER," // as the radio timed this copy; NULL when unknown or not LoRa
    "  cr INTEGER,"         // coding-rate denominator 5-8 from the received LoRa header; NULL when unknown or not LoRa
    "  portnum INTEGER,"
    "  our_action INTEGER NOT NULL DEFAULT 0," // MeshMapAction
    "  decoded INTEGER NOT NULL DEFAULT 0,"    // MeshMapDecode
    "  payload BLOB"                           // encrypted, as received after the 16-byte PacketHeader; NULL when not over LoRa
    ");"
    "CREATE INDEX rx_frame_packet ON rx_frame(sender, packet_id);"
    "CREATE INDEX rx_frame_time ON rx_frame(rx_time_ms);"

    // Frames that failed their CRC or header check. Nothing here is trusted, so raw is left unparsed.
    "CREATE TABLE rx_corrupt("
    "  rx_time_ms INTEGER NOT NULL,"
    "  size INTEGER NOT NULL,"
    "  snr REAL,"
    "  rssi INTEGER,"
    "  airtime_ms INTEGER,"
    "  error INTEGER NOT NULL," // RadioLib state
    "  header_valid INTEGER,"   // 1 valid LoRa header, 0 header error, NULL unknown
    "  raw BLOB"                // the whole frame as read, PacketHeader included; NULL when header_valid = 0
    ");"
    "CREATE INDEX rx_corrupt_time ON rx_corrupt(rx_time_ms);"

    "CREATE TABLE node("
    "  nodenum INTEGER PRIMARY KEY,"
    "  first_heard INTEGER NOT NULL,"
    "  last_heard INTEGER NOT NULL,"
    "  role INTEGER,"
    "  hw_model INTEGER"
    ");"

    // One row per copy heard, so a traceroute's partial routes are all kept and replies pair with requests.
    "CREATE TABLE remote_report("
    "  rx_time_ms INTEGER NOT NULL,"
    "  sender INTEGER NOT NULL,"
    "  destination INTEGER NOT NULL,"
    "  packet_id INTEGER NOT NULL,"
    "  request_id INTEGER NOT NULL DEFAULT 0,"
    "  portnum INTEGER NOT NULL,"
    "  payload BLOB NOT NULL"
    ");"
    "CREATE INDEX remote_report_packet ON remote_report(sender, packet_id);"
    "CREATE INDEX remote_report_time ON remote_report(rx_time_ms);"

    "CREATE TABLE route_hop("
    "  sender INTEGER NOT NULL,"
    "  packet_id INTEGER NOT NULL,"
    "  rx_time_ms INTEGER NOT NULL,"
    "  direction INTEGER NOT NULL," // MeshMapRouteDirection
    "  idx INTEGER NOT NULL,"
    "  nodenum INTEGER," // the receiving node; NULL = a relay that forwarded without decoding (NODENUM_BROADCAST)
    "  snr_q4 INTEGER,"  // SNR x4 as carried; NULL = unknown (INT8_MIN on the wire)
    "  PRIMARY KEY (sender, packet_id, rx_time_ms, direction, idx)"
    ") WITHOUT ROWID;"
    "CREATE INDEX route_hop_node ON route_hop(nodenum);"
    "CREATE INDEX route_hop_time ON route_hop(rx_time_ms);"

    // One row per POSITION_APP packet, from the first copy heard.
    "CREATE TABLE position("
    "  nodenum INTEGER NOT NULL,"
    "  packet_id INTEGER NOT NULL,"
    "  rx_time_ms INTEGER NOT NULL,"
    "  pos_time INTEGER," // s, the sender's own fix time; NULL when unset
    "  latitude_i INTEGER NOT NULL,"
    "  longitude_i INTEGER NOT NULL,"
    "  altitude INTEGER,"        // m MSL; NULL when unset
    "  precision_bits INTEGER,"  // NULL when unset
    "  location_source INTEGER," // meshtastic_Position_LocSource; NULL when unset
    "  ground_speed INTEGER,"    // m/s; NULL when unset
    "  PRIMARY KEY (nodenum, packet_id)"
    ") WITHOUT ROWID;"
    "CREATE INDEX position_time ON position(rx_time_ms);"

    // Who we were and how the radio was set, so readers can drop our own echoes and compute airtime.
    "CREATE TABLE session("
    "  started_at INTEGER NOT NULL," // one row per daemon start or radio reconfiguration
    "  our_nodenum INTEGER NOT NULL,"
    "  firmware TEXT NOT NULL,"
    "  region INTEGER NOT NULL,"
    "  modem_preset INTEGER," // NULL with custom modem settings
    "  frequency_mhz REAL,"
    "  bandwidth_khz REAL NOT NULL,"
    "  spread_factor INTEGER NOT NULL,"
    "  coding_rate INTEGER NOT NULL," // the x in 4/x
    "  preamble_symbols INTEGER NOT NULL"
    ");"
    "CREATE INDEX session_time ON session(started_at);"

    // Our NodeDB as last copied, so relays that never send in a window can still be named and placed.
    "CREATE TABLE nodedb("
    "  nodenum INTEGER PRIMARY KEY,"
    "  updated_at INTEGER NOT NULL," // ms, when this row last changed
    "  last_heard INTEGER,"          // NodeDB's, seconds; NULL when NodeDB never stamped it
    "  long_name TEXT,"              // NULL when NodeDB has no user for the node
    "  short_name TEXT,"
    "  hw_model INTEGER,"
    "  role INTEGER,"
    "  hops_away INTEGER," // NULL unknown
    "  next_hop INTEGER,"  // low byte; NULL when none chosen
    "  snr REAL,"          // dB of the last frame heard from it; NULL when never measured
    "  via_mqtt INTEGER NOT NULL,"
    "  heard_rf INTEGER NOT NULL," // ever heard over our own radio
    "  latitude_i INTEGER,"        // NodeDB's stored position; all NULL when it has none
    "  longitude_i INTEGER,"
    "  altitude INTEGER,"
    "  position_time INTEGER," // s
    "  location_source INTEGER,"
    "  precision_bits INTEGER"
    ");"
    "CREATE INDEX nodedb_heard ON nodedb(last_heard);",

    // v2: the chip's frequency error estimate in Hz for each frame, NULL when unknown
    "ALTER TABLE rx_frame ADD COLUMN fei_hz REAL;"
    "ALTER TABLE rx_corrupt ADD COLUMN fei_hz REAL;",

    // v3: instantaneous RSSI (antenna-referred dBm) sampled while each frame arrived, all NULL when no sample fell in its
    // airtime; and noise, every sample in each NOISE_BUCKET_MS bucket starting at t_ms, frames included.
    "ALTER TABLE rx_frame ADD COLUMN rssi_n INTEGER;"
    "ALTER TABLE rx_frame ADD COLUMN rssi_min INTEGER;"
    "ALTER TABLE rx_frame ADD COLUMN rssi_max INTEGER;"
    "ALTER TABLE rx_frame ADD COLUMN rssi_mean REAL;"
    "ALTER TABLE rx_corrupt ADD COLUMN rssi_n INTEGER;"
    "ALTER TABLE rx_corrupt ADD COLUMN rssi_min INTEGER;"
    "ALTER TABLE rx_corrupt ADD COLUMN rssi_max INTEGER;"
    "ALTER TABLE rx_corrupt ADD COLUMN rssi_mean REAL;"
    "CREATE TABLE noise("
    "  t_ms INTEGER NOT NULL,"
    "  n INTEGER NOT NULL,"
    "  min INTEGER NOT NULL,"
    "  mean REAL NOT NULL,"
    "  max INTEGER NOT NULL"
    ");"
    "CREATE INDEX noise_time ON noise(t_ms);",
};

int MeshMapModule::schemaVersion()
{
    return sizeof(MIGRATIONS) / sizeof(MIGRATIONS[0]);
}

// Ports whose decoded payload the map keeps (remote_report) or parses (node, route_hop, position).
static bool keepsPayload(meshtastic_PortNum port)
{
    switch (port) {
    case meshtastic_PortNum_TRACEROUTE_APP:
    case meshtastic_PortNum_NEIGHBORINFO_APP:
    case meshtastic_PortNum_TELEMETRY_APP:
    case meshtastic_PortNum_ROUTING_APP:
    case meshtastic_PortNum_NODEINFO_APP:
    case meshtastic_PortNum_POSITION_APP:
        return true;
    default:
        return false;
    }
}

static bool storesReport(meshtastic_PortNum port)
{
    return keepsPayload(port) && port != meshtastic_PortNum_NODEINFO_APP && port != meshtastic_PortNum_POSITION_APP;
}

static bool isLora(uint8_t transport)
{
    return transport >= meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA &&
           transport <= meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA_ALT3;
}

static void bindU32(sqlite3_stmt *s, int i, uint32_t v)
{
    sqlite3_bind_int64(s, i, (sqlite3_int64)v);
}

int64_t MeshMapModule::nowMs()
{
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

MeshMapModule::MeshMapModule(const std::string &dbPath, uint32_t retentionDays)
    : concurrency::OSThread("MeshMap", FLUSH_INTERVAL_MS), retentionDays(retentionDays)
{
    if (!db.open(dbPath) || !db.migrate(MIGRATIONS, schemaVersion()) || !prepareStatements()) {
        finalizeStatements();
        db.close();
        LOG_ERROR("MeshMap: disabled, database unavailable");
        disable();
        return;
    }
    // Admin reboot execv()s and admin shutdown exit()s; neither runs this object's destructor.
    rebootObserver.observe(&notifyReboot);
    static bool atExitRegistered = false;
    if (!atExitRegistered) {
        atExitRegistered = true;
        std::atexit([] {
            if (meshMapModule)
                meshMapModule->shutdown();
        });
    }
    LOG_INFO("MeshMap: ready, schema v%d, keeping %u days", schemaVersion(), retentionDays);
}

MeshMapModule::~MeshMapModule()
{
    shutdown();
}

void MeshMapModule::finalizeStatements()
{
    for (auto &stmt : stmts) {
        sqlite3_finalize(stmt);
        stmt = nullptr;
    }
}

void MeshMapModule::shutdown()
{
    if (!isReady())
        return;
    {
        // The bucket still filling is written as it stands
        concurrency::LockGuard g(&queueLock);
        if (noiseBucket.n)
            pendingNoise.push_back(noiseBucket);
        noiseBucket.n = 0;
    }
    const size_t written = flush();
    finalizeStatements();
    db.exec("PRAGMA wal_checkpoint(TRUNCATE);");
    db.close();
    disable();
    LOG_INFO("MeshMap: closed, %u queued observations written", (unsigned)written);
}

int MeshMapModule::onReboot(void *)
{
    shutdown();
    return 0;
}

bool MeshMapModule::prepareStatements()
{
    static const char *const SQL[STMT_COUNT] = {
        "INSERT INTO rx_frame(rx_time_ms, sender, destination, packet_id, channel_hash, hop_start, hop_limit, relay_byte,"
        " next_hop_byte, want_ack, via_mqtt, transport, snr, rssi, size, airtime_ms, cr, portnum, our_action, decoded,"
        " payload, fei_hz, rssi_n, rssi_min, rssi_max, rssi_mean) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13,"
        " ?14, ?15, ?19, ?20, ?16, 0, ?17, ?18, ?21, ?22, ?23, ?24, ?25);",
        "INSERT INTO rx_corrupt(rx_time_ms, size, snr, rssi, airtime_ms, error, header_valid, raw, fei_hz, rssi_n, rssi_min,"
        " rssi_max, rssi_mean) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13);",
        "DELETE FROM rx_corrupt WHERE rowid IN (SELECT rowid FROM rx_corrupt WHERE rx_time_ms < ?1 LIMIT ?2);",
        "INSERT INTO node(nodenum, first_heard, last_heard) VALUES(?1, ?2, ?2) ON CONFLICT(nodenum) DO UPDATE SET"
        " first_heard = min(first_heard, excluded.first_heard), last_heard = max(last_heard, excluded.last_heard);",
        "UPDATE node SET role = ?2, hw_model = ?3 WHERE nodenum = ?1;",
        "INSERT INTO remote_report(rx_time_ms, sender, destination, packet_id, request_id, portnum, payload)"
        " VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7);",
        // Two copies can share a millisecond (LoRa and MQTT at once); keeping the first is enough.
        "INSERT OR IGNORE INTO route_hop(sender, packet_id, rx_time_ms, direction, idx, nodenum, snr_q4)"
        " VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7);",
        // Every copy of a packet carries the same position; the first one heard is kept.
        "INSERT OR IGNORE INTO position(nodenum, packet_id, rx_time_ms, pos_time, latitude_i, longitude_i, altitude,"
        " precision_bits, location_source, ground_speed) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10);",
        // Prune: ?1 is the cutoff (ms for *_ms columns, else seconds); ?2 the batch size where the table can be large.
        "DELETE FROM rx_frame WHERE rowid IN (SELECT rowid FROM rx_frame WHERE rx_time_ms < ?1 LIMIT ?2);",
        "DELETE FROM remote_report WHERE rowid IN (SELECT rowid FROM remote_report WHERE rx_time_ms < ?1 LIMIT ?2);",
        // Traceroutes are rate limited, so route_hop's backlog is small enough to delete in one pass.
        "DELETE FROM route_hop WHERE rx_time_ms < ?1;",
        "DELETE FROM position WHERE (nodenum, packet_id) IN"
        " (SELECT nodenum, packet_id FROM position WHERE rx_time_ms < ?1 LIMIT ?2);",
        "DELETE FROM node WHERE last_heard < ?1;",
        "INSERT INTO session(started_at, our_nodenum, firmware, region, modem_preset, frequency_mhz, bandwidth_khz,"
        " spread_factor, coding_rate, preamble_symbols) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10);",
        // Rewrites a row only when something besides updated_at differs.
        "INSERT INTO nodedb(nodenum, updated_at, last_heard, long_name, short_name, hw_model, role, hops_away, next_hop, snr,"
        " via_mqtt, heard_rf, latitude_i, longitude_i, altitude, position_time, location_source, precision_bits)"
        " VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, ?17, ?18)"
        " ON CONFLICT(nodenum) DO UPDATE SET"
        " updated_at = excluded.updated_at, last_heard = excluded.last_heard, long_name = excluded.long_name,"
        " short_name = excluded.short_name, hw_model = excluded.hw_model, role = excluded.role,"
        " hops_away = excluded.hops_away, next_hop = excluded.next_hop, snr = excluded.snr, via_mqtt = excluded.via_mqtt,"
        " heard_rf = excluded.heard_rf, latitude_i = excluded.latitude_i, longitude_i = excluded.longitude_i,"
        " altitude = excluded.altitude, position_time = excluded.position_time, location_source = excluded.location_source,"
        " precision_bits = excluded.precision_bits"
        " WHERE (last_heard, long_name, short_name, hw_model, role, hops_away, next_hop, snr, via_mqtt, heard_rf, latitude_i,"
        " longitude_i, altitude, position_time, location_source, precision_bits) IS NOT (excluded.last_heard,"
        " excluded.long_name, excluded.short_name, excluded.hw_model, excluded.role, excluded.hops_away, excluded.next_hop,"
        " excluded.snr, excluded.via_mqtt, excluded.heard_rf, excluded.latitude_i, excluded.longitude_i, excluded.altitude,"
        " excluded.position_time, excluded.location_source, excluded.precision_bits);",
        // updated_at covers entries NodeDB has never stamped (last_heard NULL).
        "DELETE FROM nodedb WHERE max(coalesce(last_heard, 0) * 1000, updated_at) < ?1;",
        "INSERT INTO noise(t_ms, n, min, mean, max) VALUES(?1, ?2, ?3, ?4, ?5);",
        "DELETE FROM noise WHERE rowid IN (SELECT rowid FROM noise WHERE t_ms < ?1 LIMIT ?2);",
    };
    for (int i = 0; i < STMT_COUNT; i++) {
        if (sqlite3_prepare_v2(db.handle(), SQL[i], -1, &stmts[i], nullptr) != SQLITE_OK) {
            LOG_ERROR("MeshMap: prepare failed: %s", sqlite3_errmsg(db.handle()));
            return false;
        }
    }
    return true;
}

void MeshMapModule::observeRx(const meshtastic_MeshPacket &p)
{
    if (!isReady())
        return;
    {
        concurrency::LockGuard g(&queueLock);
        if (pending.size() + pendingCorrupt.size() >= MAX_QUEUED) {
            dropped++;
            return;
        }
    }

    Observation o = {};
    o.rxTimeMs = nowMs();
    o.sender = p.from;
    o.destination = p.to;
    o.packetId = p.id;
    o.hopStart = p.hop_start;
    o.hopLimit = p.hop_limit;
    o.relayByte = p.relay_node;
    o.nextHopByte = p.next_hop;
    o.wantAck = p.want_ack;
    o.viaMqtt = p.via_mqtt;
    o.transport = p.transport_mechanism;
    o.snr = p.rx_snr;
    o.hasRssi = p.has_rx_rssi;
    o.rssi = p.rx_rssi;
    o.freqErrorHz = NAN;

    meshtastic_Data data;
    if (p.which_payload_variant == meshtastic_MeshPacket_encrypted_tag) {
        o.channelHash = p.channel; // the hash until something decodes it
        o.size = p.encrypted.size;
        // For LoRa, the radio copied the frame after its PacketHeader into encrypted verbatim; nothing changes it before here
        o.hasAirPayload = isLora(o.transport);
        if (o.hasAirPayload)
            memcpy(o.airPayload, p.encrypted.bytes, p.encrypted.size);
        ChannelIndex chIndex;
        ChannelDecodeResult result;
        {
            concurrency::LockGuard g(cryptLock);
            result = decodeWithChannelKeys(p, data, chIndex, true);
        }
        o.decoded = result == ChannelDecodeResult::DECODED       ? MeshMapDecode::DECODED
                    : result == ChannelDecodeResult::NOT_DECODED ? MeshMapDecode::FAILED
                                                                 : MeshMapDecode::NO_CHANNEL;
    } else {
        o.channelHash = -1;
        data = p.decoded;
        o.decoded = MeshMapDecode::DECODED;
    }

    if (o.decoded == MeshMapDecode::DECODED) {
        o.portnum = data.portnum;
        o.requestId = data.request_id;
        if (keepsPayload(data.portnum)) {
            o.payloadSize = data.payload.size;
            memcpy(o.payload, data.payload.bytes, data.payload.size);
        }
    }

    concurrency::LockGuard g(&queueLock);
    if (isLora(o.transport))
        takeLoraNote(p, o);
    pending.push_back(o);
}

void MeshMapModule::noteLoraRx(const meshtastic_MeshPacket *p, uint8_t codingRate, uint32_t airtimeMs, float freqErrorHz,
                               const MeshMapFrameRssi &inFrame)
{
    if (!isReady())
        return;
    const uint32_t now = Time::getMillis();
    concurrency::LockGuard g(&queueLock);
    // The same key noted again (its pool slot reused after a drop) replaces its note; else a free slot, else the oldest.
    LoraNote *slot = &loraNotes[0];
    for (LoraNote &n : loraNotes) {
        if (n.packet == p && n.from == p->from && n.id == p->id) {
            slot = &n;
            break;
        }
        if (slot->packet && (!n.packet || now - n.notedAtMs > now - slot->notedAtMs))
            slot = &n;
    }
    *slot = {p, p->from, p->id, now, airtimeMs, codingRate, freqErrorHz, inFrame};
}

void MeshMapModule::takeLoraNote(const meshtastic_MeshPacket &p, Observation &o)
{
    for (LoraNote &n : loraNotes) {
        if (n.packet != &p || n.from != p.from || n.id != p.id)
            continue;
        // A note left by a packet dropped before observeRx() must not lend its facts to a later one in that pool slot
        if (Throttle::isWithinTimespanMs(n.notedAtMs, LORA_NOTE_MAX_AGE_MS)) {
            o.codingRate = n.codingRate;
            o.airtimeMs = n.airtimeMs;
            o.freqErrorHz = n.freqErrorHz;
            o.inFrame = n.inFrame;
        }
        n.packet = nullptr;
        return;
    }
}

void MeshMapModule::observeCorruptRx(int64_t rxTimeMs, const uint8_t *bytes, size_t len, float snr, int32_t rssi,
                                     uint32_t airtimeMs, int16_t error, int8_t headerValid, float freqErrorHz,
                                     const MeshMapFrameRssi &inFrame)
{
    if (!isReady())
        return;
    CorruptObservation c;
    c.rxTimeMs = rxTimeMs;
    c.snr = snr;
    c.rssi = rssi;
    c.airtimeMs = airtimeMs;
    c.freqErrorHz = freqErrorHz;
    c.inFrame = inFrame;
    c.error = error;
    c.headerValid = headerValid;
    c.size = (uint16_t)len;
    // After a header error the length is stale and the buffer junk; an unknown header is still kept
    c.hasRaw = bytes && headerValid != 0;
    if (c.hasRaw)
        memcpy(c.raw, bytes, len < sizeof(c.raw) ? len : sizeof(c.raw));

    concurrency::LockGuard g(&queueLock);
    if (pending.size() + pendingCorrupt.size() >= MAX_QUEUED) {
        dropped++;
        return;
    }
    pendingCorrupt.push_back(c);
}

void MeshMapModule::noteRssiSample(int64_t rxTimeMs, int16_t dbm)
{
    if (!isReady())
        return;
    const int64_t start = rxTimeMs - rxTimeMs % NOISE_BUCKET_MS;
    concurrency::LockGuard g(&queueLock);
    if (noiseBucket.n && noiseBucket.startMs != start) {
        if (pendingNoise.size() >= MAX_QUEUED)
            dropped++;
        else
            pendingNoise.push_back(noiseBucket);
        noiseBucket.n = 0;
    }
    if (noiseBucket.n == 0) {
        noiseBucket = {start, 0, dbm, dbm, 0};
    }
    noiseBucket.min = dbm < noiseBucket.min ? dbm : noiseBucket.min;
    noiseBucket.max = dbm > noiseBucket.max ? dbm : noiseBucket.max;
    noiseBucket.sum += dbm;
    noiseBucket.n++;
}

size_t MeshMapModule::queued()
{
    concurrency::LockGuard g(&queueLock);
    return pending.size() + pendingCorrupt.size() + pendingNoise.size();
}

bool MeshMapModule::recordSession(const SessionParams &p, int64_t nowMs)
{
    if (!isReady() || (hasSession && p == lastSession))
        return false;
    sqlite3_stmt *s = stmts[INSERT_SESSION];
    sqlite3_bind_int64(s, 1, nowMs / 1000);
    bindU32(s, 2, p.ourNodenum);
    sqlite3_bind_text(s, 3, p.firmware.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(s, 4, p.region);
    if (p.modemPreset >= 0)
        sqlite3_bind_int(s, 5, p.modemPreset);
    if (p.frequencyMhz > 0)
        sqlite3_bind_double(s, 6, p.frequencyMhz);
    sqlite3_bind_double(s, 7, p.bandwidthKhz);
    sqlite3_bind_int(s, 8, p.spreadFactor);
    sqlite3_bind_int(s, 9, p.codingRate);
    sqlite3_bind_int(s, 10, p.preambleSymbols);
    const int rc = sqlite3_step(s);
    sqlite3_reset(s);
    sqlite3_clear_bindings(s);
    if (rc != SQLITE_DONE) {
        LOG_WARN("MeshMap: session write failed: %s", sqlite3_errstr(rc));
        return false;
    }
    lastSession = p;
    hasSession = true;
    return true;
}

int32_t MeshMapModule::runOnce()
{
    // Modules start before the radio, so the session is recorded from the first tick that has one.
    if (RadioInterface::active && nodeDB) {
        RadioInterface *radio = RadioInterface::active;
        SessionParams p;
        p.ourNodenum = nodeDB->getNodeNum();
        p.firmware = optstr(APP_VERSION);
        p.region = config.lora.region;
        p.modemPreset = config.lora.use_preset ? (int)config.lora.modem_preset : -1;
        p.frequencyMhz = radio->getFreq();
        p.bandwidthKhz = radio->getBandwidthKhz();
        p.spreadFactor = radio->getSpreadFactor();
        p.codingRate = radio->getCodingRate();
        p.preambleSymbols = radio->getPreambleLength();
        recordSession(p, nowMs());
    }
    flush();
    msUntilNodeSnapshot -= FLUSH_INTERVAL_MS;
    if (msUntilNodeSnapshot <= 0 && nodeDB) {
        snapshotNodeDB(*nodeDB, nowMs());
        msUntilNodeSnapshot = NODEDB_SNAPSHOT_INTERVAL_MS;
    }
    if (dropped != droppedReported) {
        LOG_WARN("MeshMap: %u observations dropped, queue full", dropped - droppedReported);
        droppedReported = dropped;
    }
    msUntilPrune -= FLUSH_INTERVAL_MS;
    if (msUntilPrune <= 0) {
        PruneResult r = prune(nowMs());
        if (r.removed)
            LOG_INFO("MeshMap: pruned %u rows older than %u days", (unsigned)r.removed, retentionDays);
        // A backlog drains one batch per flush tick instead of all at once.
        msUntilPrune = r.more ? 0 : PRUNE_INTERVAL_MS;
        // Keep the main file current and the WAL small; a copy of meshmap.db alone is then at most an hour stale.
        if (!r.more)
            db.exec("PRAGMA wal_checkpoint(TRUNCATE);");
    }
    return FLUSH_INTERVAL_MS;
}

// Earliest wall-clock time treated as set; before it, a cutoff would be meaningless.
static constexpr int64_t CLOCK_SET_AFTER_MS = 1704067200000LL; // 2024-01-01

// Returns true when the statement deleted a full batch, so older rows may remain.
bool MeshMapModule::pruneTable(sqlite3_stmt *s, int64_t cutoff, size_t &removed)
{
    sqlite3_bind_int64(s, 1, cutoff);
    if (sqlite3_bind_parameter_count(s) >= 2)
        sqlite3_bind_int(s, 2, PRUNE_BATCH);
    int rc = sqlite3_step(s);
    int changes = rc == SQLITE_DONE ? sqlite3_changes(db.handle()) : 0;
    if (rc != SQLITE_DONE)
        LOG_WARN("MeshMap: prune failed: %s", sqlite3_errstr(rc));
    sqlite3_reset(s);
    sqlite3_clear_bindings(s);
    removed += changes;
    return sqlite3_bind_parameter_count(s) >= 2 && changes >= PRUNE_BATCH;
}

MeshMapModule::PruneResult MeshMapModule::prune(int64_t nowMs)
{
    PruneResult r = {0, false};
    if (!isReady() || retentionDays == 0 || nowMs < CLOCK_SET_AFTER_MS)
        return r;
    const int64_t cutoffMs = nowMs - (int64_t)retentionDays * 24 * 60 * 60 * 1000;
    const int64_t cutoffS = cutoffMs / 1000;

    if (!db.exec("BEGIN;"))
        return r;
    r.more |= pruneTable(stmts[PRUNE_FRAME], cutoffMs, r.removed);
    r.more |= pruneTable(stmts[PRUNE_REPORT], cutoffMs, r.removed);
    r.more |= pruneTable(stmts[PRUNE_CORRUPT], cutoffMs, r.removed);
    r.more |= pruneTable(stmts[PRUNE_POSITION], cutoffMs, r.removed);
    r.more |= pruneTable(stmts[PRUNE_NOISE], cutoffMs, r.removed);
    pruneTable(stmts[PRUNE_HOP], cutoffMs, r.removed);
    pruneTable(stmts[PRUNE_NODE], cutoffS, r.removed);
    pruneTable(stmts[PRUNE_NODEDB], cutoffMs, r.removed);
    if (!db.exec("COMMIT;")) {
        db.exec("ROLLBACK;");
        return {0, false};
    }
    return r;
}

size_t MeshMapModule::snapshotNodeDB(NodeDB &nodeDb, int64_t nowMs)
{
    std::vector<NodeSnapshot> nodes;
    // Our own entry too: it is the only place our own names and location are kept.
    for (size_t i = 0; i < nodeDb.getNumMeshNodes(); i++) {
        const meshtastic_NodeInfoLite *n = nodeDb.getMeshNodeByIndex(i);
        if (!n)
            continue;
        nodes.emplace_back(n);
        nodes.back().hasPosition = nodeDb.copyNodePosition(n->num, nodes.back().position);
        // set_fixed_position stores the client's position without a source; sendOurPosition() marks it manual the same way.
        if (n->num == nodeDb.getNodeNum() && config.position.fixed_position && nodes.back().hasPosition)
            nodes.back().position.location_source = meshtastic_Position_LocSource_LOC_MANUAL;
    }
    return snapshotNodes(nodes, nowMs);
}

size_t MeshMapModule::snapshotNodes(const std::vector<NodeSnapshot> &nodes, int64_t nowMs)
{
    if (!isReady() || nodes.empty() || !db.exec("BEGIN;"))
        return 0;
    // Same window as prune(), so a pruned row is not written straight back.
    const bool clockSet = retentionDays != 0 && nowMs >= CLOCK_SET_AFTER_MS;
    const int64_t cutoffS = (nowMs - (int64_t)retentionDays * 24 * 60 * 60 * 1000) / 1000;
    size_t changed = 0;
    sqlite3_stmt *s = stmts[UPSERT_NODEDB];
    for (const NodeSnapshot &entry : nodes) {
        const meshtastic_NodeInfoLite *n = entry.node;
        // last_heard 0 is "never stamped", not old: such nodes can still be heard directly.
        if (clockSet && n->last_heard != 0 && (int64_t)n->last_heard < cutoffS)
            continue;
        bindU32(s, 1, n->num);
        sqlite3_bind_int64(s, 2, nowMs);
        if (n->last_heard)
            bindU32(s, 3, n->last_heard);
        if (nodeInfoLiteHasUser(n)) {
            sqlite3_bind_text(s, 4, n->long_name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(s, 5, n->short_name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(s, 6, n->hw_model);
            sqlite3_bind_int(s, 7, n->role);
        }
        if (n->has_hops_away)
            sqlite3_bind_int(s, 8, n->hops_away);
        if (n->next_hop)
            sqlite3_bind_int(s, 9, n->next_hop);
        // Records loaded from before the presence bit carry a nonzero SNR without it.
        if ((n->bitfield & NODEINFO_BITFIELD_HAS_SNR_MASK) || n->snr != 0)
            sqlite3_bind_double(s, 10, n->snr);
        sqlite3_bind_int(s, 11, nodeInfoLiteViaMqtt(n) ? 1 : 0);
        sqlite3_bind_int(s, 12, (n->bitfield & NODEINFO_BITFIELD_HAS_RF_HEAR_MASK) ? 1 : 0);
        const meshtastic_PositionLite &pos = entry.position;
        // PositionLite has no presence flags: 0 is unset (a real 0 m altitude is stored as 1).
        if (entry.hasPosition && (pos.latitude_i != 0 || pos.longitude_i != 0)) {
            sqlite3_bind_int(s, 13, pos.latitude_i);
            sqlite3_bind_int(s, 14, pos.longitude_i);
            if (pos.altitude != 0)
                sqlite3_bind_int(s, 15, pos.altitude);
            if (pos.time != 0)
                bindU32(s, 16, pos.time);
            if (pos.location_source != meshtastic_Position_LocSource_LOC_UNSET)
                sqlite3_bind_int(s, 17, pos.location_source);
            if (pos.precision_bits != 0)
                bindU32(s, 18, pos.precision_bits);
        }
        const int rc = sqlite3_step(s);
        if (rc == SQLITE_DONE)
            changed += sqlite3_changes(db.handle());
        else
            LOG_WARN("MeshMap: nodedb write failed: %s", sqlite3_errstr(rc));
        sqlite3_reset(s);
        sqlite3_clear_bindings(s);
    }
    if (!db.exec("COMMIT;")) {
        db.exec("ROLLBACK;");
        return 0;
    }
    return changed;
}

size_t MeshMapModule::flush()
{
    std::deque<Observation> batch;
    std::deque<CorruptObservation> corrupt;
    std::deque<NoiseBucket> noise;
    {
        concurrency::LockGuard g(&queueLock);
        batch.swap(pending);
        corrupt.swap(pendingCorrupt);
        noise.swap(pendingNoise);
    }
    if ((batch.empty() && corrupt.empty() && noise.empty()) || !isReady())
        return 0;

    if (!db.exec("BEGIN;"))
        return 0;
    for (const auto &o : batch)
        write(o);
    for (const auto &c : corrupt)
        writeCorrupt(c);
    for (const auto &b : noise)
        writeNoise(b);
    if (!db.exec("COMMIT;")) {
        db.exec("ROLLBACK;");
        return 0;
    }
    return batch.size() + corrupt.size() + noise.size();
}

static void step(sqlite3_stmt *s)
{
    int rc = sqlite3_step(s);
    if (rc != SQLITE_DONE)
        LOG_WARN("MeshMap: write failed: %s", sqlite3_errstr(rc));
    sqlite3_reset(s);
    sqlite3_clear_bindings(s);
}

// Our copy is taken before TraceRouteModule::insertUnknownHops runs on it, so a relay that forwarded it to us without
// decoding is not in it yet. Add it the same way - it is the one hop whose relay byte we hold.
static void padUnknownHops(const MeshMapModule::Observation &o, meshtastic_RouteDiscovery &r)
{
    if (o.hopStart == 0 || o.hopStart < o.hopLimit)
        return;
    const bool towards = o.requestId == 0; // the direction this copy is travelling
    pb_size_t *routeCount = towards ? &r.route_count : &r.route_back_count;
    uint32_t *route = towards ? r.route : r.route_back;
    pb_size_t *snrCount = towards ? &r.snr_towards_count : &r.snr_back_count;
    int8_t *snr = towards ? r.snr_towards : r.snr_back;
    const pb_size_t cap = sizeof(r.route) / sizeof(r.route[0]);

    const int hopsTaken = o.hopStart - o.hopLimit;
    while ((int)*routeCount < hopsTaken && *routeCount < cap)
        route[(*routeCount)++] = NODENUM_BROADCAST;
    while (*snrCount < *routeCount && *snrCount < cap)
        snr[(*snrCount)++] = INT8_MIN;
}

void MeshMapModule::write(const Observation &o)
{
    const bool decoded = o.decoded == MeshMapDecode::DECODED;

    sqlite3_stmt *s = stmts[INSERT_FRAME];
    sqlite3_bind_int64(s, 1, o.rxTimeMs);
    bindU32(s, 2, o.sender);
    bindU32(s, 3, o.destination);
    bindU32(s, 4, o.packetId);
    if (o.channelHash >= 0)
        sqlite3_bind_int(s, 5, o.channelHash);
    // hop_start 0 marks a pre-2.3 sender, whose hop and relay fields carry nothing
    if (o.hopStart != 0) {
        sqlite3_bind_int(s, 6, o.hopStart);
        sqlite3_bind_int(s, 7, o.hopLimit);
        sqlite3_bind_int(s, 8, o.relayByte);
        sqlite3_bind_int(s, 9, o.nextHopByte);
    }
    sqlite3_bind_int(s, 10, o.wantAck);
    sqlite3_bind_int(s, 11, o.viaMqtt);
    sqlite3_bind_int(s, 12, o.transport);
    // SNR and RSSI only mean something for a frame our own radio heard
    if (isLora(o.transport)) {
        sqlite3_bind_double(s, 13, o.snr);
        if (o.hasRssi)
            sqlite3_bind_int(s, 14, o.rssi);
    }
    sqlite3_bind_int(s, 15, o.size);
    if (o.airtimeMs)
        sqlite3_bind_int64(s, 19, o.airtimeMs);
    if (o.codingRate)
        sqlite3_bind_int(s, 20, o.codingRate);
    if (!std::isnan(o.freqErrorHz))
        sqlite3_bind_double(s, 21, o.freqErrorHz);
    bindFrameRssi(s, 22, o.inFrame);
    if (decoded)
        sqlite3_bind_int(s, 16, o.portnum);
    sqlite3_bind_int(s, 17, (int)o.decoded);
    if (o.hasAirPayload)
        sqlite3_bind_blob(s, 18, o.airPayload, o.size, SQLITE_STATIC);
    step(s);

    s = stmts[UPSERT_NODE];
    bindU32(s, 1, o.sender);
    sqlite3_bind_int64(s, 2, o.rxTimeMs / 1000);
    step(s);

    if (!decoded || o.payloadSize == 0)
        return;

    if (storesReport(o.portnum)) {
        s = stmts[INSERT_REPORT];
        sqlite3_bind_int64(s, 1, o.rxTimeMs);
        bindU32(s, 2, o.sender);
        bindU32(s, 3, o.destination);
        bindU32(s, 4, o.packetId);
        bindU32(s, 5, o.requestId);
        sqlite3_bind_int(s, 6, o.portnum);
        sqlite3_bind_blob(s, 7, o.payload, o.payloadSize, SQLITE_STATIC);
        step(s);
    }

    if (o.portnum == meshtastic_PortNum_NODEINFO_APP) {
        meshtastic_User user = meshtastic_User_init_zero;
        if (pb_decode_from_bytes(o.payload, o.payloadSize, &meshtastic_User_msg, &user)) {
            s = stmts[UPDATE_NODE_USER];
            bindU32(s, 1, o.sender);
            sqlite3_bind_int(s, 2, user.role);
            sqlite3_bind_int(s, 3, user.hw_model);
            step(s);
        }
    } else if (o.portnum == meshtastic_PortNum_TRACEROUTE_APP) {
        meshtastic_RouteDiscovery route = meshtastic_RouteDiscovery_init_zero;
        if (pb_decode_from_bytes(o.payload, o.payloadSize, &meshtastic_RouteDiscovery_msg, &route)) {
            padUnknownHops(o, route);
            writeRoute(o, route, MeshMapRouteDirection::TOWARDS);
            if (o.requestId != 0)
                writeRoute(o, route, MeshMapRouteDirection::BACK);
        }
    } else if (o.portnum == meshtastic_PortNum_POSITION_APP) {
        meshtastic_Position pos = meshtastic_Position_init_zero;
        if (pb_decode_from_bytes(o.payload, o.payloadSize, &meshtastic_Position_msg, &pos))
            writePosition(o, pos);
    }
}

// Requests and replies both carry the sender's own position; one without coordinates is a bare request.
void MeshMapModule::writePosition(const Observation &o, const meshtastic_Position &pos)
{
    if (!pos.has_latitude_i || !pos.has_longitude_i || (pos.latitude_i == 0 && pos.longitude_i == 0))
        return;
    sqlite3_stmt *s = stmts[INSERT_POSITION];
    bindU32(s, 1, o.sender);
    bindU32(s, 2, o.packetId);
    sqlite3_bind_int64(s, 3, o.rxTimeMs);
    if (pos.time != 0)
        bindU32(s, 4, pos.time);
    sqlite3_bind_int(s, 5, pos.latitude_i);
    sqlite3_bind_int(s, 6, pos.longitude_i);
    if (pos.has_altitude)
        sqlite3_bind_int(s, 7, pos.altitude);
    if (pos.precision_bits != 0)
        bindU32(s, 8, pos.precision_bits);
    if (pos.location_source != meshtastic_Position_LocSource_LOC_UNSET)
        sqlite3_bind_int(s, 9, pos.location_source);
    if (pos.has_ground_speed)
        bindU32(s, 10, pos.ground_speed);
    step(s);
}

void MeshMapModule::writeCorrupt(const CorruptObservation &c)
{
    sqlite3_stmt *s = stmts[INSERT_CORRUPT];
    sqlite3_bind_int64(s, 1, c.rxTimeMs);
    sqlite3_bind_int(s, 2, c.size);
    sqlite3_bind_double(s, 3, c.snr);
    sqlite3_bind_int(s, 4, c.rssi);
    if (c.airtimeMs)
        sqlite3_bind_int64(s, 5, c.airtimeMs);
    sqlite3_bind_int(s, 6, c.error);
    if (c.headerValid >= 0)
        sqlite3_bind_int(s, 7, c.headerValid);
    if (c.hasRaw)
        sqlite3_bind_blob(s, 8, c.raw, c.size < sizeof(c.raw) ? c.size : sizeof(c.raw), SQLITE_STATIC);
    if (!std::isnan(c.freqErrorHz))
        sqlite3_bind_double(s, 9, c.freqErrorHz);
    bindFrameRssi(s, 10, c.inFrame);
    step(s);
}

// n, min, max and mean at first..first+3; all left NULL when no sample fell in the frame
void MeshMapModule::bindFrameRssi(sqlite3_stmt *s, int first, const MeshMapFrameRssi &r)
{
    if (!r.n)
        return;
    sqlite3_bind_int(s, first, r.n);
    sqlite3_bind_int(s, first + 1, r.min);
    sqlite3_bind_int(s, first + 2, r.max);
    sqlite3_bind_double(s, first + 3, r.mean);
}

void MeshMapModule::writeNoise(const NoiseBucket &b)
{
    sqlite3_stmt *s = stmts[INSERT_NOISE];
    sqlite3_bind_int64(s, 1, b.startMs);
    sqlite3_bind_int64(s, 2, b.n);
    sqlite3_bind_int(s, 3, b.min);
    sqlite3_bind_double(s, 4, (double)b.sum / b.n);
    sqlite3_bind_int(s, 5, b.max);
    step(s);
}

// Row idx < route length is the relay route[idx]; the row after it, when the SNR list is one longer, is the endpoint's
// own receive SNR. Each SNR was measured by the node on its row, receiving from the row before.
void MeshMapModule::writeRoute(const Observation &o, const meshtastic_RouteDiscovery &r, MeshMapRouteDirection dir)
{
    const bool towards = dir == MeshMapRouteDirection::TOWARDS;
    const pb_size_t routeCount = towards ? r.route_count : r.route_back_count;
    const uint32_t *route = towards ? r.route : r.route_back;
    const pb_size_t snrCount = towards ? r.snr_towards_count : r.snr_back_count;
    const int8_t *snr = towards ? r.snr_towards : r.snr_back;

    // A request travels sender -> destination. A reply comes from the original destination, so its forward route ends at
    // the reply's sender and its return route at the reply's destination.
    const bool isReply = o.requestId != 0;
    const uint32_t endpoint = towards ? (isReply ? o.sender : o.destination) : o.destination;

    const pb_size_t rows = snrCount > routeCount ? routeCount + 1 : routeCount;
    for (pb_size_t i = 0; i < rows; i++) {
        const uint32_t node = i < routeCount ? route[i] : endpoint;
        sqlite3_stmt *s = stmts[INSERT_HOP];
        bindU32(s, 1, o.sender);
        bindU32(s, 2, o.packetId);
        sqlite3_bind_int64(s, 3, o.rxTimeMs);
        sqlite3_bind_int(s, 4, (int)dir);
        sqlite3_bind_int(s, 5, i);
        if (node != NODENUM_BROADCAST)
            bindU32(s, 6, node);
        if (i < snrCount && snr[i] != INT8_MIN)
            sqlite3_bind_int(s, 7, snr[i]);
        step(s);
    }
}

#endif
