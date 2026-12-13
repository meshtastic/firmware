// Covers decodeWithChannelKeys() in src/mesh/Router.cpp and MeshMapModule::observeRx()/flush()/prune() in
// src/modules/Native/MeshMapModule.cpp - the passive receive tap that records every copy of every frame,
// and the retention pruning that keeps its database from growing without bound.
//
// Why: the mesh map's value is in the duplicates. Each copy of a flood carries a different relay byte,
// hop count and SNR, and each copy of a traceroute a different partial route, but the router drops
// every copy after the first before any module sees it. The tap therefore sits ahead of duplicate
// filtering and decodes its own copy with the channel keys. That copy must stay its own:
// decodeWithChannelKeys() is shared with perhapsDecode(), and neither it nor observeRx() may write to
// the packet the router goes on to route. A traceroute relay that forwarded without decoding (old
// firmware, no channel key, or a skip-decoding rebroadcast mode) shows as an unknown hop; when that
// relay is the one we heard, our copy predates TraceRouteModule::insertUnknownHops, so the map must
// add the hop itself or lose the one case where the relay byte identifies it.
//
// Regressions guarded: only the first copy of a flood recorded; the tap decrypting in place and
// handing the router a decoded packet; a decrypt failure on a channel we hold reported as "no
// channel" (or the reverse); hop and relay fields stored for pre-2.3 senders, where they mean
// nothing; unknown hops dropped instead of stored as NULL; the reply's endpoint SNR attributed to
// the wrong node; the queue growing without bound when the database falls behind.
//
// Pruning runs on the cooperative main loop, so a large backlog (a lowered RetentionDays, or a node
// back after weeks offline) must drain in bounded batches rather than one long DELETE. Tables mix
// millisecond and second columns, and a Pi without an RTC can boot with its clock at 1970. Guarded:
// a unit mismatch that prunes fresh rows or keeps stale ones; pruning with an unset clock or with
// retention 0; a backlog deleted in one pass, or reported finished while rows remain.
//
// The session table is how a reader tells our own echoes from other traffic and turns frame sizes
// into airtime. Guarded: a row per flush tick instead of per change (the table would grow every 5 s);
// a radio reconfiguration not recorded, leaving later frames timed with the old modem settings; our
// node number stored signed; custom modem settings stored as preset 0 (LONG_FAST) instead of NULL.
//
// meshtasticd leaves by execv() on an admin reboot and by exit() on an admin shutdown, so the module's
// destructor never runs. Guarded: frames still in the queue lost on the way out, and the WAL left
// unmerged so that a copy of meshmap.db alone holds no data.
//
// The nodedb table copies our NodeDB, because a relay usually never sends a frame of its own in a window and its
// relay byte can then only be matched against what NodeDB knows. Guarded: a node without a user, hop count or
// SNR stored as empty name, hops 0 (a direct neighbour) or 0 dB instead of NULL; every row rewritten each snapshot;
// a changed hop count not written; nodes outside the retention window written back straight after a prune; an
// entry NodeDB never stamped (last_heard 0) read as 1970 and dropped, or stored as 0 rather than NULL.
//
// Positions: write() decodes each decoded POSITION_APP copy into the position table, keyed (nodenum, packet_id) and
// inserted OR IGNORE, so a flood heard five times is one fix, not five. The sender is `from`, whether the packet is a
// request or a reply. A field the sender left out is NULL; lat 0 / lon 0 together is "no fix" and writes nothing.
// snapshotNodeDB() copies NodeDB's own stored position (the nodePositions satellite map, via copyNodePosition())
// into nodedb, our own entry included - nothing else records where this node is. Regressions guarded: a row per copy;
// positions not written at all, or only for one of request/reply; an unset field stored as 0 (a fix at 1970, a node
// at sea level, LOC_UNSET); a no-fix 0,0 stored as a point in the Gulf of Guinea, or a real point on the equator or
// prime meridian dropped; the parsed part of a copy that failed to decode trusted; position outside the ms cutoff or
// the batching rx_frame gets; nodedb missing our own location or a peer's; a moved node's nodedb row not rewritten,
// or every row rewritten each snapshot. Coordinates are synthetic.
//
// Raw frames: RadioLibInterface::handleReceiveInterrupt() in src/mesh/RadioLibInterface.cpp hands a frame that failed
// readData() to MeshMapModule::observeCorruptRx() (native builds with SQLite only), and observeRx() keeps each LoRa
// copy's encrypted bytes in rx_frame.payload. Channel encryption is AES-CTR and relays forward the ciphertext byte for
// byte, so a corrupt copy XORed with a good copy of the same packet shows exactly which bits the channel flipped; a
// separate tool does that comparison, and these tests pin that the bytes it gets are the ones the radio read. The
// tests drive the real receive handler through a PhysicalLayer fake that answers IRQ flags, a length and readData(),
// and a Router that only records what reaches it - the Router is the only way into NodeDB or any decode path.
// Header validity comes from the IRQ flags the handler already reads before readData() clears them, using RadioLib's
// own test (HEADER_ERR without HEADER_VALID); the readout task's captured frames carry no flags, so there only the
// driver's LORA_HEADER_DAMAGED says anything and a CRC mismatch is stored as unknown.
//
// Regressions guarded: a corrupt frame reaching the router (and through it NodeDB and the decoders) or rx_frame; the
// error path no longer counting rxBad, clearing IRQ flags readData() already cleared, or firing the hook more than
// once; stored bytes, size, SNR, RSSI, airtime, error or header validity differing from what the radio read; a
// header-error frame's stale buffer stored as if it were the frame, or an unknown header's bytes thrown away; the
// buffer of an earlier frame stored for a read that never filled it; rx_frame.payload missing, rebuilt from decoded
// data, or set for a copy that did not come over LoRa; rx_corrupt outside retention pruning or its batching.
//
// Coding rate and airtime: rx_frame.cr and rx_frame.airtime_ms hold the x in 4/x from each LoRa copy's own header and the
// airtime the radio logged for it (the rxMsec handleReceiveInterrupt() computes from that header). A reader timing frames
// on our own session's coding rate understates a neighbour that moved to a higher one by up to ~60%. MeshPacket has no
// field for either, so the radio hands them to MeshMapModule::noteLoraRx() just before deliverToReceiver(), keyed by
// the pool packet's address, from and id, and observeRx() takes the note for that same packet. Every copy of a flood
// shares from and id and may arrive at a different rate, hence the address. A note older than LORA_NOTE_MAX_AGE_MS is
// ignored: the fromRadio queue drops its oldest packet when full, before observeRx() sees it, and the next packet in
// that pool slot must not inherit its facts. Regressions guarded: cr or airtime_ms left NULL for a LoRa copy; the
// thread path reading the chip's header status twice, or a captured frame's taken from the chip; duplicate copies
// given one another's rate; a value stored for a copy no radio noted, for a non-LoRa copy, or for an unknown or bogus
// header rate (airtime is still known there); a stale, already used or superseded note taken; the newest note evicted
// instead of the oldest.
//
// Frequency error: rx_frame.fei_hz and rx_corrupt.fei_hz hold the chip's frequency error estimate for each frame, read
// once with the header info on the thread path, or by the readout task for a captured frame, and NULL where the driver
// has none. It travels with the coding rate in the same note. Regressions guarded: a corrupt frame stored without it; a
// captured frame's taken from the chip after the fact; NAN stored as a number instead of NULL.
//
// RSSI during a frame: with MeshMap.RssiSampleMs set, the radio samples the chip's instantaneous RSSI from the main loop
// and each frame row, good or corrupt, gets the count, min, max and mean of the samples inside its airtime, ending when
// its status was read. A burst of interference partway through a frame shows as rssi_max well above the packet's RSSI.
// Every sample also goes into noise, one row per NOISE_BUCKET_MS bucket. Regressions guarded: samples from before a
// frame's airtime counted in it; a frame with no sample in its airtime stored with zeros instead of NULLs; a bucket
// written before it closes, or the open bucket lost at shutdown; noise outside retention pruning.
#include "TestUtil.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unity.h>

#include "modules/Native/MeshMapModule.h"

#if ARCH_PORTDUINO && HAS_SQLITE3

#include "MeshTypes.h"
#include "RadioLibInterface.h"
#include "UptimeClock.h"
#include "airtime.h"
#include "mesh/Channels.h"
#include "mesh/CryptoEngine.h"
#include "mesh/MeshRadio.h"
#include "mesh/NodeDB.h"
#include "mesh/Router.h"
#include "mesh/mesh-pb-constants.h"
#include "sleep.h"
#include <ctime>
#include <sys/stat.h>
#include <vector>

static constexpr NodeNum SENDER = 0x11223344;
static constexpr NodeNum DEST = 0x55667788;
static constexpr NodeNum RELAY_A = 0x0000aa01;
static constexpr NodeNum RELAY_B = 0x0000bb02;

static std::string dbPath;

static void removeDbFiles()
{
    for (const char *suffix : {"", "-wal", "-shm", "-journal"})
        std::remove((dbPath + suffix).c_str());
}

static meshtastic_Data makeData(meshtastic_PortNum port, const uint8_t *payload, size_t len, uint32_t requestId = 0)
{
    meshtastic_Data d = meshtastic_Data_init_zero;
    d.portnum = port;
    d.request_id = requestId;
    d.payload.size = len;
    memcpy(d.payload.bytes, payload, len);
    return d;
}

// Encrypts raw bytes on the primary channel the way a remote node would put them on the air.
static meshtastic_MeshPacket encryptBytes(NodeNum from, NodeNum to, PacketId id, const uint8_t *plain, size_t len)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = from;
    p.to = to;
    p.id = id;
    uint8_t buf[MAX_LORA_PAYLOAD_LEN + 1] = {};
    memcpy(buf, plain, len);
    const int16_t hash = channels.setActiveByIndex(0);
    TEST_ASSERT_GREATER_OR_EQUAL(0, hash);
    crypto->encryptPacket(from, id, len, buf);
    memcpy(p.encrypted.bytes, buf, len);
    p.encrypted.size = len;
    p.channel = hash;
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    p.hop_start = 3;
    p.hop_limit = 3;
    p.relay_node = from & 0xff;
    p.next_hop = NO_NEXT_HOP_PREFERENCE;
    p.rx_snr = 5.25f;
    p.rx_rssi = -97;
    p.has_rx_rssi = true;
    return p;
}

static meshtastic_MeshPacket encryptData(NodeNum from, NodeNum to, PacketId id, const meshtastic_Data &d)
{
    uint8_t plain[MAX_LORA_PAYLOAD_LEN + 1] = {};
    const size_t len = pb_encode_to_bytes(plain, sizeof(plain), &meshtastic_Data_msg, &d);
    TEST_ASSERT_GREATER_THAN(0, len);
    return encryptBytes(from, to, id, plain, len);
}

static meshtastic_MeshPacket encryptRoute(NodeNum from, NodeNum to, PacketId id, const meshtastic_RouteDiscovery &r,
                                          uint32_t requestId)
{
    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN] = {};
    const size_t len = pb_encode_to_bytes(buf, sizeof(buf), &meshtastic_RouteDiscovery_msg, &r);
    TEST_ASSERT_GREATER_THAN(0, len);
    return encryptData(from, to, id, makeData(meshtastic_PortNum_TRACEROUTE_APP, buf, len, requestId));
}

// Synthetic coordinates only: 10.0 N, 20.0 E.
static constexpr int32_t TEST_LAT_I = 100000000;
static constexpr int32_t TEST_LON_I = 200000000;

static meshtastic_Position positionAt(int32_t lat, int32_t lon)
{
    meshtastic_Position pos = meshtastic_Position_init_zero;
    pos.has_latitude_i = pos.has_longitude_i = true;
    pos.latitude_i = lat;
    pos.longitude_i = lon;
    return pos;
}

static meshtastic_Data positionData(const meshtastic_Position &pos, uint32_t requestId = 0)
{
    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN] = {};
    const size_t len = pb_encode_to_bytes(buf, sizeof(buf), &meshtastic_Position_msg, &pos);
    return makeData(meshtastic_PortNum_POSITION_APP, buf, len, requestId);
}

static meshtastic_MeshPacket encryptPosition(NodeNum from, NodeNum to, PacketId id, const meshtastic_Position &pos,
                                             uint32_t requestId = 0)
{
    return encryptData(from, to, id, positionData(pos, requestId));
}

static int64_t scalar(MeshMapModule &map, const char *sql)
{
    sqlite3_stmt *stmt = nullptr;
    TEST_ASSERT_EQUAL_INT_MESSAGE(SQLITE_OK, sqlite3_prepare_v2(map.database().handle(), sql, -1, &stmt, nullptr), sql);
    TEST_ASSERT_EQUAL_INT_MESSAGE(SQLITE_ROW, sqlite3_step(stmt), sql);
    const int64_t v = sqlite3_column_type(stmt, 0) == SQLITE_NULL ? -1 : sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return v;
}

// The column's bytes; NULL reads as empty with isNull set.
static std::vector<uint8_t> blob(MeshMapModule &map, const char *sql, bool *isNull = nullptr)
{
    sqlite3_stmt *stmt = nullptr;
    TEST_ASSERT_EQUAL_INT_MESSAGE(SQLITE_OK, sqlite3_prepare_v2(map.database().handle(), sql, -1, &stmt, nullptr), sql);
    TEST_ASSERT_EQUAL_INT_MESSAGE(SQLITE_ROW, sqlite3_step(stmt), sql);
    if (isNull)
        *isNull = sqlite3_column_type(stmt, 0) == SQLITE_NULL;
    const uint8_t *p = static_cast<const uint8_t *>(sqlite3_column_blob(stmt, 0));
    std::vector<uint8_t> out(p, p + sqlite3_column_bytes(stmt, 0));
    sqlite3_finalize(stmt);
    return out;
}

void setUp(void)
{
    const char *home = getenv("HOME");
    dbPath = SqliteDb::pathIn(home ? home : ".", "test_meshmap_tap.db");
    removeDbFiles();
    // The Router's constructor creates this in the daemon; no Router is built here.
    if (!cryptLock)
        cryptLock = new concurrency::Lock();
    channels.initDefaults();
    channels.onConfigChanged();
}

void tearDown(void)
{
    removeDbFiles();
    Time::useRealClock();
}

void test_decodeWithChannelKeys_decodes_and_leaves_packet_untouched(void)
{
    const uint8_t body[] = {1, 2, 3};
    const meshtastic_MeshPacket p = encryptData(SENDER, DEST, 0x1001, makeData(meshtastic_PortNum_POSITION_APP, body, 3));
    const meshtastic_MeshPacket before = p;

    meshtastic_Data out;
    ChannelIndex ch = 99;
    ChannelDecodeResult r;
    {
        concurrency::LockGuard g(cryptLock);
        r = decodeWithChannelKeys(p, out, ch, true);
    }

    TEST_ASSERT_TRUE(r == ChannelDecodeResult::DECODED);
    TEST_ASSERT_EQUAL_INT(0, ch);
    TEST_ASSERT_EQUAL_INT(meshtastic_PortNum_POSITION_APP, out.portnum);
    TEST_ASSERT_EQUAL_INT(3, out.payload.size);
    TEST_ASSERT_EQUAL_MEMORY(body, out.payload.bytes, 3);
    TEST_ASSERT_EQUAL_MEMORY(&before, &p, sizeof(p));
}

void test_decodeWithChannelKeys_unknown_hash_is_no_matching_channel(void)
{
    const uint8_t body[] = {1};
    meshtastic_MeshPacket p = encryptData(SENDER, DEST, 0x1002, makeData(meshtastic_PortNum_POSITION_APP, body, 1));
    p.channel ^= 0x55;

    meshtastic_Data out;
    ChannelIndex ch;
    concurrency::LockGuard g(cryptLock);
    TEST_ASSERT_TRUE(decodeWithChannelKeys(p, out, ch, true) == ChannelDecodeResult::NO_MATCHING_CHANNEL);
}

// Our hash, our key, but the plaintext is not a Data message - a sender with the wrong PSK on a
// colliding hash looks exactly like this, and must not be reported as traffic we have no key for.
void test_decodeWithChannelKeys_matched_hash_bad_payload_is_not_decoded(void)
{
    const uint8_t junk[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const meshtastic_MeshPacket p = encryptBytes(SENDER, DEST, 0x1003, junk, sizeof(junk));

    meshtastic_Data out;
    ChannelIndex ch;
    concurrency::LockGuard g(cryptLock);
    TEST_ASSERT_TRUE(decodeWithChannelKeys(p, out, ch, true) == ChannelDecodeResult::NOT_DECODED);
}

void test_every_duplicate_copy_is_recorded(void)
{
    MeshMapModule map(dbPath);
    TEST_ASSERT_TRUE(map.isReady());

    const uint8_t body[] = {9, 9};
    meshtastic_MeshPacket p = encryptData(SENDER, NODENUM_BROADCAST, 0x2001, makeData(meshtastic_PortNum_POSITION_APP, body, 2));
    const uint8_t relays[] = {0x11, 0x22, 0x33};
    const uint8_t hopLimits[] = {2, 2, 1};
    for (int i = 0; i < 3; i++) {
        p.relay_node = relays[i];
        p.hop_limit = hopLimits[i];
        map.observeRx(p);
    }
    TEST_ASSERT_EQUAL_INT(3, map.flush());

    TEST_ASSERT_EQUAL_INT64(3, scalar(map, "SELECT count(*) FROM rx_frame WHERE packet_id = 8193 AND decoded = 1;"));
    TEST_ASSERT_EQUAL_INT64(3, scalar(map, "SELECT count(DISTINCT relay_byte) FROM rx_frame;"));
    TEST_ASSERT_EQUAL_INT64(meshtastic_PortNum_POSITION_APP, scalar(map, "SELECT min(portnum) FROM rx_frame;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM node WHERE nodenum = 287454020;"));
    // Unsigned node numbers survive as int64, and the broadcast address is not truncated to -1.
    TEST_ASSERT_EQUAL_INT64(4294967295LL, scalar(map, "SELECT min(destination) FROM rx_frame;"));
}

void test_observeRx_does_not_modify_packet(void)
{
    MeshMapModule map(dbPath);
    const uint8_t body[] = {4, 5, 6};
    const meshtastic_MeshPacket p = encryptData(SENDER, DEST, 0x2002, makeData(meshtastic_PortNum_TELEMETRY_APP, body, 3));
    const meshtastic_MeshPacket before = p;

    map.observeRx(p);

    TEST_ASSERT_EQUAL_MEMORY(&before, &p, sizeof(p));
    TEST_ASSERT_EQUAL_INT(meshtastic_MeshPacket_encrypted_tag, p.which_payload_variant);
}

void test_frames_we_cannot_decode_keep_their_header(void)
{
    MeshMapModule map(dbPath);
    const uint8_t body[] = {1};
    meshtastic_MeshPacket foreign = encryptData(SENDER, DEST, 0x2003, makeData(meshtastic_PortNum_POSITION_APP, body, 1));
    foreign.channel ^= 0x55;
    const uint8_t junk[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const meshtastic_MeshPacket garbled = encryptBytes(SENDER, DEST, 0x2004, junk, sizeof(junk));

    map.observeRx(foreign);
    map.observeRx(garbled);
    map.flush();

    TEST_ASSERT_EQUAL_INT64((int)MeshMapDecode::NO_CHANNEL, scalar(map, "SELECT decoded FROM rx_frame WHERE packet_id = 8195;"));
    TEST_ASSERT_EQUAL_INT64(-1, scalar(map, "SELECT portnum FROM rx_frame WHERE packet_id = 8195;"));
    TEST_ASSERT_EQUAL_INT64(foreign.channel, scalar(map, "SELECT channel_hash FROM rx_frame WHERE packet_id = 8195;"));
    TEST_ASSERT_EQUAL_INT64(3, scalar(map, "SELECT hop_start FROM rx_frame WHERE packet_id = 8195;"));
    TEST_ASSERT_EQUAL_INT64((int)MeshMapDecode::FAILED, scalar(map, "SELECT decoded FROM rx_frame WHERE packet_id = 8196;"));
}

void test_pre_2_3_sender_has_no_hop_or_relay_fields(void)
{
    MeshMapModule map(dbPath);
    const uint8_t body[] = {1};
    meshtastic_MeshPacket p = encryptData(SENDER, DEST, 0x2005, makeData(meshtastic_PortNum_POSITION_APP, body, 1));
    p.hop_start = 0;
    p.hop_limit = 2;

    map.observeRx(p);
    map.flush();

    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM rx_frame WHERE hop_start IS NULL AND hop_limit IS NULL"
                                           " AND relay_byte IS NULL AND next_hop_byte IS NULL;"));
}

// Request S -> D overheard after three hops. A added itself, a second relay left an unknown hop, and
// the relay we heard it from did not decode, so our copy is one hop short of hop_start - hop_limit.
void test_traceroute_request_records_unknown_hops_including_the_one_we_heard(void)
{
    MeshMapModule map(dbPath);
    meshtastic_RouteDiscovery r = meshtastic_RouteDiscovery_init_zero;
    r.route_count = 2;
    r.route[0] = RELAY_A;
    r.route[1] = NODENUM_BROADCAST;
    r.snr_towards_count = 2;
    r.snr_towards[0] = 8;
    r.snr_towards[1] = INT8_MIN;
    meshtastic_MeshPacket p = encryptRoute(SENDER, DEST, 0x3001, r, 0);
    p.hop_start = 5;
    p.hop_limit = 2;
    p.relay_node = 0xcc;

    map.observeRx(p);
    map.flush();

    TEST_ASSERT_EQUAL_INT64(3, scalar(map, "SELECT count(*) FROM route_hop WHERE direction = 0;"));
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT count(*) FROM route_hop WHERE direction = 1;"));
    TEST_ASSERT_EQUAL_INT64(RELAY_A, scalar(map, "SELECT nodenum FROM route_hop WHERE idx = 0;"));
    TEST_ASSERT_EQUAL_INT64(8, scalar(map, "SELECT snr_q4 FROM route_hop WHERE idx = 0;"));
    TEST_ASSERT_EQUAL_INT64(2, scalar(map, "SELECT count(*) FROM route_hop WHERE nodenum IS NULL AND snr_q4 IS NULL;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM remote_report WHERE portnum = 70 AND request_id = 0;"));
    TEST_ASSERT_EQUAL_INT64(0xcc, scalar(map, "SELECT relay_byte FROM rx_frame;"));
}

// Reply D -> S: the forward route is complete, with D's own receive SNR as the extra entry; the return
// route is in flight and one hop short.
void test_traceroute_reply_records_both_directions_and_endpoint(void)
{
    MeshMapModule map(dbPath);
    meshtastic_RouteDiscovery r = meshtastic_RouteDiscovery_init_zero;
    r.route_count = 2;
    r.route[0] = RELAY_A;
    r.route[1] = RELAY_B;
    r.snr_towards_count = 3;
    r.snr_towards[0] = 10;
    r.snr_towards[1] = 12;
    r.snr_towards[2] = 14;
    r.route_back_count = 1;
    r.route_back[0] = RELAY_B;
    r.snr_back_count = 1;
    r.snr_back[0] = 6;
    meshtastic_MeshPacket p = encryptRoute(DEST, SENDER, 0x3002, r, 0x3001);
    p.hop_start = 3;
    p.hop_limit = 1;

    map.observeRx(p);
    map.flush();

    TEST_ASSERT_EQUAL_INT64(3, scalar(map, "SELECT count(*) FROM route_hop WHERE direction = 0;"));
    TEST_ASSERT_EQUAL_INT64(DEST, scalar(map, "SELECT nodenum FROM route_hop WHERE direction = 0 AND idx = 2;"));
    TEST_ASSERT_EQUAL_INT64(14, scalar(map, "SELECT snr_q4 FROM route_hop WHERE direction = 0 AND idx = 2;"));
    TEST_ASSERT_EQUAL_INT64(RELAY_B, scalar(map, "SELECT nodenum FROM route_hop WHERE direction = 1 AND idx = 0;"));
    TEST_ASSERT_EQUAL_INT64(6, scalar(map, "SELECT snr_q4 FROM route_hop WHERE direction = 1 AND idx = 0;"));
    TEST_ASSERT_EQUAL_INT64(-1, scalar(map, "SELECT nodenum FROM route_hop WHERE direction = 1 AND idx = 1;"));
    TEST_ASSERT_EQUAL_INT64(0x3001, scalar(map, "SELECT request_id FROM remote_report;"));
}

void test_nodeinfo_fills_role_and_hw_model(void)
{
    MeshMapModule map(dbPath);
    meshtastic_User user = meshtastic_User_init_zero;
    user.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    user.hw_model = meshtastic_HardwareModel_RAK4631;
    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN] = {};
    const size_t len = pb_encode_to_bytes(buf, sizeof(buf), &meshtastic_User_msg, &user);

    map.observeRx(encryptData(SENDER, NODENUM_BROADCAST, 0x4001, makeData(meshtastic_PortNum_NODEINFO_APP, buf, len)));
    map.flush();

    TEST_ASSERT_EQUAL_INT64(meshtastic_Config_DeviceConfig_Role_ROUTER, scalar(map, "SELECT role FROM node;"));
    TEST_ASSERT_EQUAL_INT64(meshtastic_HardwareModel_RAK4631, scalar(map, "SELECT hw_model FROM node;"));
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT count(*) FROM remote_report;"));
}

void test_position_copy_writes_one_row_with_the_exact_fields(void)
{
    MeshMapModule map(dbPath);
    meshtastic_Position pos = positionAt(TEST_LAT_I, -TEST_LON_I);
    pos.has_altitude = true;
    pos.altitude = 123;
    pos.time = 1780000000;
    pos.precision_bits = 13;
    pos.location_source = meshtastic_Position_LocSource_LOC_INTERNAL;
    pos.has_ground_speed = true;
    pos.ground_speed = 7;
    const int64_t before = MeshMapModule::nowMs();

    map.observeRx(encryptPosition(0xe66788f0, NODENUM_BROADCAST, 0x9a001, pos));
    map.flush();

    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM position;"));
    // The sender reads back unsigned, and every field is the one the packet carried.
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM position WHERE nodenum = 3865544944 AND packet_id = 0x9a001"
                                           " AND pos_time = 1780000000 AND latitude_i = 100000000 AND longitude_i = -200000000"
                                           " AND altitude = 123 AND precision_bits = 13 AND location_source = 2"
                                           " AND ground_speed = 7;"));
    TEST_ASSERT_INT64_WITHIN(5000, before, scalar(map, "SELECT rx_time_ms FROM position;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT rx_time_ms = (SELECT rx_time_ms FROM rx_frame) FROM position;"));
    TEST_ASSERT_EQUAL_INT64_MESSAGE(0, scalar(map, "SELECT count(*) FROM remote_report;"), "positions have their own table");
}

// A position request carries the requester's own position and the reply the responder's; each is from its sender.
void test_position_request_and_reply_each_record_their_sender(void)
{
    MeshMapModule map(dbPath);
    meshtastic_Data request = positionData(positionAt(TEST_LAT_I, TEST_LON_I));
    request.want_response = true;
    map.observeRx(encryptData(SENDER, DEST, 0x9a101, request));
    map.observeRx(encryptPosition(DEST, SENDER, 0x9a102, positionAt(-TEST_LAT_I, TEST_LON_I), 0x9a101));
    map.flush();

    TEST_ASSERT_EQUAL_INT64(TEST_LAT_I, scalar(map, "SELECT latitude_i FROM position WHERE nodenum = 0x11223344"
                                                    " AND packet_id = 0x9a101;"));
    TEST_ASSERT_EQUAL_INT64(-TEST_LAT_I, scalar(map, "SELECT latitude_i FROM position WHERE nodenum = 0x55667788"
                                                     " AND packet_id = 0x9a102;"));
}

// Three copies of one flood: two relays over LoRa and one over MQTT. rx_frame keeps every copy; position keeps one.
void test_position_second_copy_of_the_same_packet_adds_no_row(void)
{
    MeshMapModule map(dbPath);
    meshtastic_MeshPacket p = encryptPosition(SENDER, NODENUM_BROADCAST, 0x9a201, positionAt(TEST_LAT_I, TEST_LON_I));
    // Copies a few ms apart, so the row's rx_time_ms shows which copy was kept.
    map.observeRx(p);
    testDelay(3);
    p.relay_node = 0x44;
    p.hop_limit = 2;
    map.observeRx(p);
    testDelay(3);
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT;
    p.via_mqtt = true;
    map.observeRx(p);
    TEST_ASSERT_EQUAL_INT(3, map.flush());

    TEST_ASSERT_EQUAL_INT64(3, scalar(map, "SELECT count(DISTINCT rx_time_ms) FROM rx_frame WHERE packet_id = 0x9a201;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM position;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT rx_time_ms = (SELECT min(rx_time_ms) FROM rx_frame) FROM position;"));

    // The same copy in a later flush is still the same packet.
    map.observeRx(p);
    map.flush();
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM position;"));
}

// A sender that leaves a field out must read as unknown, not as 0 - except altitude, where a present 0 is sea level.
void test_position_unset_optionals_are_null(void)
{
    MeshMapModule map(dbPath);
    map.observeRx(encryptPosition(SENDER, NODENUM_BROADCAST, 0x9a301, positionAt(TEST_LAT_I, TEST_LON_I)));
    meshtastic_Position seaLevel = positionAt(TEST_LAT_I, TEST_LON_I);
    seaLevel.has_altitude = true;
    seaLevel.altitude = 0;
    seaLevel.has_ground_speed = true;
    seaLevel.ground_speed = 0;
    map.observeRx(encryptPosition(SENDER, NODENUM_BROADCAST, 0x9a302, seaLevel));
    map.flush();

    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM position WHERE packet_id = 0x9a301 AND pos_time IS NULL"
                                           " AND altitude IS NULL AND precision_bits IS NULL AND location_source IS NULL"
                                           " AND ground_speed IS NULL AND latitude_i = 100000000 AND longitude_i = 200000000;"));
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT altitude FROM position WHERE packet_id = 0x9a302;"));
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT ground_speed FROM position WHERE packet_id = 0x9a302;"));
}

// 0,0 is what a node without a fix sends, and a bare request carries no coordinates at all. Either axis alone at 0 is a
// real place on the equator or the prime meridian.
void test_position_at_lat_0_lon_0_writes_nothing(void)
{
    MeshMapModule map(dbPath);
    map.observeRx(encryptPosition(SENDER, NODENUM_BROADCAST, 0x9a401, positionAt(0, 0)));
    meshtastic_Position bare = meshtastic_Position_init_zero;
    bare.time = 1780000000;
    map.observeRx(encryptPosition(SENDER, DEST, 0x9a402, bare));
    map.observeRx(encryptPosition(SENDER, NODENUM_BROADCAST, 0x9a403, positionAt(0, TEST_LON_I)));
    map.observeRx(encryptPosition(SENDER, NODENUM_BROADCAST, 0x9a404, positionAt(TEST_LAT_I, 0)));
    map.flush();

    TEST_ASSERT_EQUAL_INT64(4, scalar(map, "SELECT count(*) FROM rx_frame WHERE portnum = 3;"));
    TEST_ASSERT_EQUAL_INT64(2, scalar(map, "SELECT count(*) FROM position;"));
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT count(*) FROM position WHERE packet_id IN (0x9a401, 0x9a402);"));
}

// A copy on a channel we hold whose Data stops parsing after its portnum and payload: what was parsed must not be
// trusted. Also a copy on a channel we have no key for.
void test_position_undecodable_copy_writes_nothing(void)
{
    MeshMapModule map(dbPath);
    const meshtastic_Data data = positionData(positionAt(TEST_LAT_I, TEST_LON_I));
    uint8_t plain[MAX_LORA_PAYLOAD_LEN + 1] = {};
    size_t len = pb_encode_to_bytes(plain, sizeof(plain), &meshtastic_Data_msg, &data);
    TEST_ASSERT_GREATER_THAN(0, len);
    plain[len++] = 0x27; // field 4 with wire type 7, which does not exist
    map.observeRx(encryptBytes(SENDER, NODENUM_BROADCAST, 0x9a501, plain, len));
    meshtastic_MeshPacket foreign = encryptPosition(SENDER, NODENUM_BROADCAST, 0x9a502, positionAt(TEST_LAT_I, TEST_LON_I));
    foreign.channel ^= 0x55;
    map.observeRx(foreign);
    map.flush();

    TEST_ASSERT_EQUAL_INT64((int)MeshMapDecode::FAILED, scalar(map, "SELECT decoded FROM rx_frame WHERE packet_id = 0x9a501;"));
    TEST_ASSERT_EQUAL_INT64((int)MeshMapDecode::NO_CHANNEL,
                            scalar(map, "SELECT decoded FROM rx_frame WHERE packet_id = 0x9a502;"));
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT count(*) FROM position;"));
}

void test_queue_is_bounded_and_counts_drops(void)
{
    MeshMapModule map(dbPath);
    const uint8_t body[] = {1};
    // A port the map does not parse: thousands of unparseable positions would each log a decode error.
    const meshtastic_MeshPacket p = encryptData(SENDER, DEST, 0x5001, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 1));

    for (size_t i = 0; i < MeshMapModule::MAX_QUEUED + 5; i++)
        map.observeRx(p);

    TEST_ASSERT_EQUAL_INT(MeshMapModule::MAX_QUEUED, map.queued());
    TEST_ASSERT_EQUAL_INT(5, map.droppedCount());
    TEST_ASSERT_EQUAL_INT(MeshMapModule::MAX_QUEUED, map.flush());
    TEST_ASSERT_EQUAL_INT(0, map.queued());
}

static constexpr int64_t DAY_MS = 24LL * 60 * 60 * 1000;
static constexpr int64_t PRUNE_NOW_MS = 1780272000000LL; // 2026-06-01T00:00:00Z

static void exec(MeshMapModule &map, const std::string &sql)
{
    TEST_ASSERT_TRUE_MESSAGE(map.database().exec(sql.c_str()), sql.c_str());
}

// One row in every table at the given epoch milliseconds, using each table's own time unit.
static void insertRowsAt(MeshMapModule &map, int64_t ms, uint32_t tag)
{
    const std::string t = std::to_string(ms), s = std::to_string(ms / 1000), n = std::to_string(tag);
    exec(map,
         "INSERT INTO rx_frame(rx_time_ms, sender, destination, packet_id, size) VALUES(" + t + "," + n + ",1," + n + ",10);");
    exec(map, "INSERT INTO remote_report(rx_time_ms, sender, destination, packet_id, portnum, payload) VALUES(" + t + "," + n +
                  ",1," + n + ",70,x'00');");
    exec(map, "INSERT INTO route_hop(sender, packet_id, rx_time_ms, direction, idx) VALUES(" + n + "," + n + "," + t + ",0,0);");
    exec(map, "INSERT INTO position(nodenum, packet_id, rx_time_ms, latitude_i, longitude_i) VALUES(" + n + "," + n + "," + t +
                  ",100000000,200000000);");
    exec(map, "INSERT INTO node(nodenum, first_heard, last_heard) VALUES(" + n + "," + s + "," + s + ");");
    exec(map, "INSERT INTO rx_corrupt(rx_time_ms, size, error) VALUES(" + t + ",20,-7);");
}

static const char *const PRUNED_TABLES[] = {"rx_frame", "remote_report", "route_hop", "position", "node", "rx_corrupt"};

void test_prune_removes_only_rows_older_than_retention(void)
{
    MeshMapModule map(dbPath, 30);
    insertRowsAt(map, PRUNE_NOW_MS - 31 * DAY_MS, 1);
    insertRowsAt(map, PRUNE_NOW_MS - 29 * DAY_MS, 2);

    const MeshMapModule::PruneResult r = map.prune(PRUNE_NOW_MS);

    TEST_ASSERT_EQUAL_INT(6, r.removed);
    TEST_ASSERT_FALSE(r.more);
    for (const char *table : PRUNED_TABLES) {
        TEST_ASSERT_EQUAL_INT64_MESSAGE(1, scalar(map, ("SELECT count(*) FROM " + std::string(table) + ";").c_str()), table);
    }
    TEST_ASSERT_EQUAL_INT64(2, scalar(map, "SELECT sender FROM rx_frame;"));
    TEST_ASSERT_EQUAL_INT64(2, scalar(map, "SELECT nodenum FROM node;"));
    TEST_ASSERT_EQUAL_INT64(2, scalar(map, "SELECT nodenum FROM position;"));
}

void test_prune_follows_the_times_observeRx_writes(void)
{
    MeshMapModule map(dbPath, 30);
    meshtastic_RouteDiscovery route = meshtastic_RouteDiscovery_init_zero;
    route.route_count = 1;
    route.route[0] = RELAY_A;
    map.observeRx(encryptRoute(SENDER, DEST, 0x6001, route, 0));
    map.observeRx(encryptPosition(SENDER, NODENUM_BROADCAST, 0x6002, positionAt(TEST_LAT_I, TEST_LON_I)));
    const uint8_t frame[20] = {};
    map.observeCorruptRx(MeshMapModule::nowMs(), frame, sizeof(frame), -3.0f, -110, 50, RADIOLIB_ERR_CRC_MISMATCH, 1);
    map.flush();
    const int64_t nowMs = (int64_t)time(nullptr) * 1000;

    TEST_ASSERT_EQUAL_INT(0, map.prune(nowMs).removed);
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM node;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM position;"));

    map.prune(nowMs + 31 * DAY_MS);
    for (const char *table : PRUNED_TABLES) {
        TEST_ASSERT_EQUAL_INT64_MESSAGE(0, scalar(map, ("SELECT count(*) FROM " + std::string(table) + ";").c_str()), table);
    }
}

void test_prune_drains_a_backlog_in_batches(void)
{
    MeshMapModule map(dbPath, 30);
    const int extra = 10;
    exec(map, "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < " +
                  std::to_string(MeshMapModule::PRUNE_BATCH + extra) +
                  ") INSERT INTO rx_frame(rx_time_ms, sender, destination, packet_id, size) SELECT " +
                  std::to_string(PRUNE_NOW_MS - 40 * DAY_MS) + ", 1, 2, x, 10 FROM c;");

    MeshMapModule::PruneResult r = map.prune(PRUNE_NOW_MS);
    TEST_ASSERT_EQUAL_INT(MeshMapModule::PRUNE_BATCH, r.removed);
    TEST_ASSERT_TRUE(r.more);

    r = map.prune(PRUNE_NOW_MS);
    TEST_ASSERT_EQUAL_INT(extra, r.removed);
    TEST_ASSERT_FALSE(r.more);
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT count(*) FROM rx_frame;"));
}

// rx_corrupt fills fastest on the noisiest channels, so it drains in batches like rx_frame.
void test_prune_drains_an_rx_corrupt_backlog_in_batches(void)
{
    MeshMapModule map(dbPath, 30);
    const int extra = 10;
    exec(map, "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < " +
                  std::to_string(MeshMapModule::PRUNE_BATCH + extra) +
                  ") INSERT INTO rx_corrupt(rx_time_ms, size, error) SELECT " + std::to_string(PRUNE_NOW_MS - 40 * DAY_MS) +
                  ", 20, -7 FROM c;");

    MeshMapModule::PruneResult r = map.prune(PRUNE_NOW_MS);
    TEST_ASSERT_EQUAL_INT(MeshMapModule::PRUNE_BATCH, r.removed);
    TEST_ASSERT_TRUE(r.more);

    r = map.prune(PRUNE_NOW_MS);
    TEST_ASSERT_EQUAL_INT(extra, r.removed);
    TEST_ASSERT_FALSE(r.more);
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT count(*) FROM rx_corrupt;"));
}

// position is a WITHOUT ROWID table, so its batched DELETE goes through the key rather than rowid.
void test_prune_drains_a_position_backlog_in_batches(void)
{
    MeshMapModule map(dbPath, 30);
    const int extra = 10;
    exec(map, "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < " +
                  std::to_string(MeshMapModule::PRUNE_BATCH + extra) +
                  ") INSERT INTO position(nodenum, packet_id, rx_time_ms, latitude_i, longitude_i) SELECT 1, x, " +
                  std::to_string(PRUNE_NOW_MS - 40 * DAY_MS) + ", 100000000, 200000000 FROM c;");
    insertRowsAt(map, PRUNE_NOW_MS - 29 * DAY_MS, 0x7fffffff);

    MeshMapModule::PruneResult r = map.prune(PRUNE_NOW_MS);
    TEST_ASSERT_EQUAL_INT(MeshMapModule::PRUNE_BATCH, r.removed);
    TEST_ASSERT_TRUE(r.more);

    r = map.prune(PRUNE_NOW_MS);
    TEST_ASSERT_EQUAL_INT(extra, r.removed);
    TEST_ASSERT_FALSE(r.more);
    TEST_ASSERT_EQUAL_INT64(0x7fffffff, scalar(map, "SELECT group_concat(nodenum) FROM position;"));
}

void test_prune_does_nothing_with_retention_zero_or_an_unset_clock(void)
{
    {
        MeshMapModule keepAll(dbPath, 0);
        insertRowsAt(keepAll, PRUNE_NOW_MS - 400 * DAY_MS, 1);
        TEST_ASSERT_EQUAL_INT(0, keepAll.prune(PRUNE_NOW_MS).removed);
    }
    MeshMapModule map(dbPath, 30);
    // A Pi with no RTC before NTP: every real row would look decades old against this cutoff.
    insertRowsAt(map, 0, 2);
    TEST_ASSERT_EQUAL_INT(0, map.prune(60 * 1000).removed);
    TEST_ASSERT_EQUAL_INT64(2, scalar(map, "SELECT count(*) FROM rx_frame;"));
}

static MeshMapModule::SessionParams longFast()
{
    MeshMapModule::SessionParams p;
    p.ourNodenum = 0xcd9e2dda;
    p.firmware = "2.8.3.test";
    p.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    p.modemPreset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    p.frequencyMhz = 906.875f;
    p.bandwidthKhz = 250;
    p.spreadFactor = 11;
    p.codingRate = 5;
    p.preambleSymbols = 16;
    return p;
}

void test_session_is_recorded_once_and_again_on_change(void)
{
    MeshMapModule map(dbPath);
    MeshMapModule::SessionParams p = longFast();

    TEST_ASSERT_TRUE(map.recordSession(p, PRUNE_NOW_MS));
    TEST_ASSERT_FALSE(map.recordSession(p, PRUNE_NOW_MS + 5000));
    p.spreadFactor = 12;
    TEST_ASSERT_TRUE(map.recordSession(p, PRUNE_NOW_MS + 10000));

    TEST_ASSERT_EQUAL_INT64(2, scalar(map, "SELECT count(*) FROM session;"));
    TEST_ASSERT_EQUAL_INT64(0xcd9e2dda, scalar(map, "SELECT our_nodenum FROM session LIMIT 1;"));
    TEST_ASSERT_EQUAL_INT64(PRUNE_NOW_MS / 1000, scalar(map, "SELECT min(started_at) FROM session;"));
    TEST_ASSERT_EQUAL_INT64(12, scalar(map, "SELECT spread_factor FROM session ORDER BY started_at DESC LIMIT 1;"));
}

void test_custom_modem_settings_store_no_preset(void)
{
    MeshMapModule map(dbPath);
    MeshMapModule::SessionParams p = longFast();
    p.modemPreset = -1;

    TEST_ASSERT_TRUE(map.recordSession(p, PRUNE_NOW_MS));

    TEST_ASSERT_EQUAL_INT64(-1, scalar(map, "SELECT modem_preset FROM session;")); // scalar() reads NULL as -1
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT count(*) FROM session WHERE modem_preset IS NOT NULL;"));
}

static meshtastic_NodeInfoLite nodeInfo(NodeNum num, uint32_t lastHeard)
{
    meshtastic_NodeInfoLite n = meshtastic_NodeInfoLite_init_zero;
    n.num = num;
    n.last_heard = lastHeard;
    return n;
}

void test_nodedb_snapshot_stores_what_nodedb_knows_and_null_for_what_it_does_not(void)
{
    MeshMapModule map(dbPath);
    meshtastic_NodeInfoLite known = nodeInfo(0x0e807cf0, PRUNE_NOW_MS / 1000 - 60);
    known.bitfield = NODEINFO_BITFIELD_HAS_USER_MASK | NODEINFO_BITFIELD_HAS_SNR_MASK | NODEINFO_BITFIELD_HAS_RF_HEAR_MASK;
    strcpy(known.long_name, "Office");
    strcpy(known.short_name, "OFC");
    known.hw_model = meshtastic_HardwareModel_RAK4631;
    known.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    known.has_hops_away = true;
    known.hops_away = 0;
    known.next_hop = 0xf0;
    known.snr = -20.25f;
    // Heard only via MQTT: no user, hop count or SNR yet.
    meshtastic_NodeInfoLite bare = nodeInfo(0xe66788f0, PRUNE_NOW_MS / 1000 - 120);
    bare.bitfield = NODEINFO_BITFIELD_VIA_MQTT_MASK;

    TEST_ASSERT_EQUAL_INT(2, map.snapshotNodes({&known, &bare}, PRUNE_NOW_MS));

    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT hops_away FROM nodedb WHERE nodenum = 0x0e807cf0;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM nodedb WHERE nodenum = 0x0e807cf0 AND long_name = 'Office'"
                                           " AND short_name = 'OFC' AND role = 2 AND next_hop = 240 AND snr = -20.25"
                                           " AND heard_rf = 1 AND via_mqtt = 0;"));
    TEST_ASSERT_EQUAL_INT64(PRUNE_NOW_MS, scalar(map, "SELECT updated_at FROM nodedb WHERE nodenum = 0x0e807cf0;"));
    // 0xe66788f0 reads back unsigned, and every unknown is NULL rather than a value that means something.
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM nodedb WHERE nodenum = 3865544944 AND long_name IS NULL"
                                           " AND short_name IS NULL AND hw_model IS NULL AND role IS NULL AND hops_away IS NULL"
                                           " AND next_hop IS NULL AND snr IS NULL AND via_mqtt = 1 AND heard_rf = 0;"));
}

void test_nodedb_snapshot_rewrites_only_rows_that_changed(void)
{
    MeshMapModule map(dbPath);
    meshtastic_NodeInfoLite a = nodeInfo(0x0e807cf0, PRUNE_NOW_MS / 1000 - 60);
    meshtastic_NodeInfoLite b = nodeInfo(0x692c1c7a, PRUNE_NOW_MS / 1000 - 60);
    a.has_hops_away = b.has_hops_away = true;
    a.hops_away = 1;
    TEST_ASSERT_EQUAL_INT(2, map.snapshotNodes({&a, &b}, PRUNE_NOW_MS));

    TEST_ASSERT_EQUAL_INT(0, map.snapshotNodes({&a, &b}, PRUNE_NOW_MS + 300000));
    TEST_ASSERT_EQUAL_INT64(PRUNE_NOW_MS, scalar(map, "SELECT max(updated_at) FROM nodedb;"));

    a.hops_away = 0;
    TEST_ASSERT_EQUAL_INT(1, map.snapshotNodes({&a, &b}, PRUNE_NOW_MS + 600000));
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT hops_away FROM nodedb WHERE nodenum = 0x0e807cf0;"));
    TEST_ASSERT_EQUAL_INT64(PRUNE_NOW_MS + 600000, scalar(map, "SELECT updated_at FROM nodedb WHERE nodenum = 0x0e807cf0;"));
    TEST_ASSERT_EQUAL_INT64(PRUNE_NOW_MS, scalar(map, "SELECT updated_at FROM nodedb WHERE nodenum = 0x692c1c7a;"));
}

void test_nodedb_rows_outside_retention_are_skipped_and_pruned(void)
{
    MeshMapModule map(dbPath, 30);
    meshtastic_NodeInfoLite fresh = nodeInfo(0x0e807cf0, PRUNE_NOW_MS / 1000 - 29 * DAY_MS / 1000);
    meshtastic_NodeInfoLite stale = nodeInfo(0x692c1c7a, PRUNE_NOW_MS / 1000 - 31 * DAY_MS / 1000);

    // With the clock unset there is no window, so both are kept until a prune can judge them.
    TEST_ASSERT_EQUAL_INT(2, map.snapshotNodes({&fresh, &stale}, 60 * 1000));
    map.prune(PRUNE_NOW_MS);
    TEST_ASSERT_EQUAL_INT64(0x0e807cf0, scalar(map, "SELECT group_concat(nodenum) FROM nodedb;"));

    TEST_ASSERT_EQUAL_INT(0, map.snapshotNodes({&fresh, &stale}, PRUNE_NOW_MS));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM nodedb;"));
}

// A field node heard directly over RF had last_heard 0 in NodeDB; reading 0 as 1970 dropped its row and its name.
void test_nodedb_entry_never_stamped_is_kept_until_unchanged_for_the_retention_window(void)
{
    MeshMapModule map(dbPath, 30);
    meshtastic_NodeInfoLite unstamped = nodeInfo(0xf693bd54, 0);

    TEST_ASSERT_EQUAL_INT(1, map.snapshotNodes({&unstamped}, PRUNE_NOW_MS));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM nodedb WHERE last_heard IS NULL;"));
    map.prune(PRUNE_NOW_MS + 29 * DAY_MS);
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM nodedb;"));

    // Unchanged for longer than the window: pruned, and the next snapshot writes it back fresh.
    map.prune(PRUNE_NOW_MS + 31 * DAY_MS);
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT count(*) FROM nodedb;"));
    TEST_ASSERT_EQUAL_INT(1, map.snapshotNodes({&unstamped}, PRUNE_NOW_MS + 31 * DAY_MS));
}

static MeshMapModule::NodeSnapshot withPosition(const meshtastic_NodeInfoLite *n, int32_t lat, int32_t lon)
{
    MeshMapModule::NodeSnapshot s(n);
    s.hasPosition = true;
    s.position.latitude_i = lat;
    s.position.longitude_i = lon;
    return s;
}

static constexpr const char *NODEDB_POSITION = "SELECT coalesce(latitude_i, 'N') || ',' || coalesce(longitude_i, 'N') || ',' ||"
                                               " coalesce(altitude, 'N') || ',' || coalesce(position_time, 'N') || ',' ||"
                                               " coalesce(location_source, 'N') || ',' || coalesce(precision_bits, 'N')"
                                               " FROM nodedb WHERE nodenum = ";

static std::string nodedbPosition(MeshMapModule &map, NodeNum num)
{
    const std::string sql = std::string(NODEDB_POSITION) + std::to_string(num) + ";";
    sqlite3_stmt *stmt = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(map.database().handle(), sql.c_str(), -1, &stmt, nullptr));
    TEST_ASSERT_EQUAL_INT_MESSAGE(SQLITE_ROW, sqlite3_step(stmt), sql.c_str());
    const std::string out = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
    sqlite3_finalize(stmt);
    return out;
}

// PositionLite has no presence flags: NodeDB stores an unset altitude, time, source or precision as 0 (a real 0 m as
// 1 m).
void test_nodedb_snapshot_carries_stored_position_and_null_without_one(void)
{
    MeshMapModule map(dbPath);
    const meshtastic_NodeInfoLite full = nodeInfo(0x0e807cf0, PRUNE_NOW_MS / 1000 - 60);
    const meshtastic_NodeInfoLite partial = nodeInfo(0xe66788f0, PRUNE_NOW_MS / 1000 - 60);
    const meshtastic_NodeInfoLite noFix = nodeInfo(0x692c1c7a, PRUNE_NOW_MS / 1000 - 60);
    const meshtastic_NodeInfoLite none = nodeInfo(0xf693bd54, PRUNE_NOW_MS / 1000 - 60);
    MeshMapModule::NodeSnapshot a = withPosition(&full, TEST_LAT_I, -TEST_LON_I);
    a.position.altitude = 321;
    a.position.time = 1780000000;
    a.position.location_source = meshtastic_Position_LocSource_LOC_EXTERNAL;
    a.position.precision_bits = 32;

    TEST_ASSERT_EQUAL_INT(
        4, map.snapshotNodes({a, withPosition(&partial, 0, TEST_LON_I), withPosition(&noFix, 0, 0), &none}, PRUNE_NOW_MS));

    TEST_ASSERT_EQUAL_STRING("100000000,-200000000,321,1780000000,3,32", nodedbPosition(map, 0x0e807cf0).c_str());
    TEST_ASSERT_EQUAL_STRING("0,200000000,N,N,N,N", nodedbPosition(map, 0xe66788f0).c_str());
    TEST_ASSERT_EQUAL_STRING("N,N,N,N,N,N", nodedbPosition(map, 0x692c1c7a).c_str());
    TEST_ASSERT_EQUAL_STRING("N,N,N,N,N,N", nodedbPosition(map, 0xf693bd54).c_str());
}

// Each position column on its own must count as a change, and an unchanged position must not.
void test_nodedb_snapshot_rewrites_a_row_only_when_its_position_changes(void)
{
    MeshMapModule map(dbPath);
    const meshtastic_NodeInfoLite n = nodeInfo(0x0e807cf0, PRUNE_NOW_MS / 1000 - 60);
    MeshMapModule::NodeSnapshot s = withPosition(&n, TEST_LAT_I, TEST_LON_I);
    s.position.altitude = 50;
    s.position.time = 1780000000;
    s.position.location_source = meshtastic_Position_LocSource_LOC_MANUAL;
    s.position.precision_bits = 16;
    int64_t now = PRUNE_NOW_MS;
    TEST_ASSERT_EQUAL_INT(1, map.snapshotNodes({s}, now));
    TEST_ASSERT_EQUAL_INT(0, map.snapshotNodes({s}, now += 300000));
    TEST_ASSERT_EQUAL_INT64(PRUNE_NOW_MS, scalar(map, "SELECT updated_at FROM nodedb;"));

    const struct {
        const char *field;
        void (*change)(meshtastic_PositionLite &);
        const char *expect;
    } changes[] = {
        {"latitude_i", [](meshtastic_PositionLite &p) { p.latitude_i += 1; }, "100000001,200000000,50,1780000000,1,16"},
        {"longitude_i", [](meshtastic_PositionLite &p) { p.longitude_i += 1; }, "100000001,200000001,50,1780000000,1,16"},
        {"altitude", [](meshtastic_PositionLite &p) { p.altitude += 1; }, "100000001,200000001,51,1780000000,1,16"},
        {"time", [](meshtastic_PositionLite &p) { p.time += 1; }, "100000001,200000001,51,1780000001,1,16"},
        {"location_source", [](meshtastic_PositionLite &p) { p.location_source = meshtastic_Position_LocSource_LOC_INTERNAL; },
         "100000001,200000001,51,1780000001,2,16"},
        {"precision_bits", [](meshtastic_PositionLite &p) { p.precision_bits = 13; }, "100000001,200000001,51,1780000001,2,13"},
    };
    for (const auto &c : changes) {
        c.change(s.position);
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, map.snapshotNodes({s}, now += 300000), c.field);
        TEST_ASSERT_EQUAL_STRING_MESSAGE(c.expect, nodedbPosition(map, 0x0e807cf0).c_str(), c.field);
        TEST_ASSERT_EQUAL_INT64_MESSAGE(now, scalar(map, "SELECT updated_at FROM nodedb;"), c.field);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, map.snapshotNodes({s}, now + 1), c.field);
    }

    // Losing the position is a change too.
    s.hasPosition = false;
    TEST_ASSERT_EQUAL_INT(1, map.snapshotNodes({s}, now += 300000));
    TEST_ASSERT_EQUAL_STRING("N,N,N,N,N,N", nodedbPosition(map, 0x0e807cf0).c_str());
}

// The real NodeDB, so the position comes from where NodeDB keeps it (the nodePositions satellite map, through
// copyNodePosition) and our own entry - the only record of where we are - is included.
static NodeDB *positionNodeDB = nullptr;

void test_snapshotNodeDB_carries_our_own_position_and_a_peers(void)
{
    if (!positionNodeDB)
        positionNodeDB = new NodeDB();
    NodeDB *saved = nodeDB;
    nodeDB = positionNodeDB;
    const NodeNum us = positionNodeDB->getNodeNum();
    const NodeNum peer = 0x0e807cf0;
    meshtastic_Position ours = positionAt(-TEST_LAT_I, -TEST_LON_I);
    ours.has_altitude = true;
    ours.altitude = 0; // NodeDB keeps a real sea level as 1 m
    ours.time = 1780000000;
    ours.location_source = meshtastic_Position_LocSource_LOC_INTERNAL;
    ours.precision_bits = 32;
    positionNodeDB->updatePosition(us, ours, RX_SRC_LOCAL);
    meshtastic_Position theirs = positionAt(TEST_LAT_I, TEST_LON_I);
    theirs.has_altitude = true;
    theirs.altitude = 75;
    theirs.time = 1780000100;
    positionNodeDB->updatePosition(peer, theirs, RX_SRC_RADIO);
    const NodeNum unplaced = 0x692c1c7a;
    positionNodeDB->getOrCreateMeshNode(unplaced);

    MeshMapModule map(dbPath);
    const int64_t now = MeshMapModule::nowMs();
    const size_t written = map.snapshotNodeDB(*positionNodeDB, now);
    nodeDB = saved;

    TEST_ASSERT_EQUAL_INT(positionNodeDB->getNumMeshNodes(), written);
    TEST_ASSERT_GREATER_OR_EQUAL(3, written);
    TEST_ASSERT_EQUAL_STRING("-100000000,-200000000,1,1780000000,2,32", nodedbPosition(map, us).c_str());
    TEST_ASSERT_EQUAL_STRING("100000000,200000000,75,1780000100,N,N", nodedbPosition(map, peer).c_str());
    TEST_ASSERT_EQUAL_STRING("N,N,N,N,N,N", nodedbPosition(map, unplaced).c_str());
    TEST_ASSERT_EQUAL_INT(0, map.snapshotNodeDB(*positionNodeDB, now + 300000));
}

// Under test: snapshotNodeDB() marks our own stored position LOC_MANUAL while config.position.fixed_position is set.
// Why: set_fixed_position (AdminModule) stores the client's Position as sent, and clients leave location_source
// unset, so a node with a fixed position read as "source unknown" in nodedb even though sendOurPosition() reports it
// manual on the air. Readers use manual as the strongest "stationary" hint. Regression guarded: our fixed position
// stored with a NULL source, or a peer's (or a non-fixed) unset source rewritten as manual.
void test_snapshotNodeDB_marks_our_fixed_position_manual_and_nothing_else(void)
{
    if (!positionNodeDB)
        positionNodeDB = new NodeDB();
    NodeDB *saved = nodeDB;
    nodeDB = positionNodeDB;
    const bool savedFixed = config.position.fixed_position;
    const NodeNum us = positionNodeDB->getNodeNum();
    const NodeNum peer = 0x0e807cf0;
    meshtastic_Position ours = positionAt(-TEST_LAT_I, -TEST_LON_I); // as a client sends it: no location_source
    positionNodeDB->updatePosition(us, ours, RX_SRC_LOCAL);
    positionNodeDB->updatePosition(peer, positionAt(TEST_LAT_I, TEST_LON_I), RX_SRC_RADIO);

    config.position.fixed_position = false;
    MeshMapModule map(dbPath);
    const int64_t now = MeshMapModule::nowMs();
    map.snapshotNodeDB(*positionNodeDB, now);
    const int64_t unfixed =
        scalar(map, ("SELECT coalesce(location_source, -1) FROM nodedb WHERE nodenum = " + std::to_string(us)).c_str());

    config.position.fixed_position = true;
    map.snapshotNodeDB(*positionNodeDB, now + 300000);
    const int64_t fixed =
        scalar(map, ("SELECT coalesce(location_source, -1) FROM nodedb WHERE nodenum = " + std::to_string(us)).c_str());
    const int64_t peerSource =
        scalar(map, ("SELECT coalesce(location_source, -1) FROM nodedb WHERE nodenum = " + std::to_string(peer)).c_str());
    config.position.fixed_position = savedFixed;
    nodeDB = saved;

    TEST_ASSERT_EQUAL_INT64(-1, unfixed);
    TEST_ASSERT_EQUAL_INT64(meshtastic_Position_LocSource_LOC_MANUAL, fixed);
    TEST_ASSERT_EQUAL_INT64(-1, peerSource);
}

static bool fileExists(const std::string &path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

static int64_t countRowsInFile(const char *sql)
{
    MeshMapModule reopened(dbPath);
    return scalar(reopened, sql);
}

void test_shutdown_writes_the_queue_and_merges_the_wal(void)
{
    {
        MeshMapModule map(dbPath);
        const uint8_t body[] = {1};
        for (PacketId id = 0x7001; id < 0x7004; id++)
            map.observeRx(encryptData(SENDER, DEST, id, makeData(meshtastic_PortNum_POSITION_APP, body, 1)));
        TEST_ASSERT_EQUAL_INT(3, map.queued());
        TEST_ASSERT_TRUE(fileExists(dbPath + "-wal"));

        map.shutdown();

        TEST_ASSERT_FALSE(map.isReady());
        TEST_ASSERT_FALSE_MESSAGE(fileExists(dbPath + "-wal"), "WAL left behind; meshmap.db alone would be stale");
        map.observeRx(encryptData(SENDER, DEST, 0x7009, makeData(meshtastic_PortNum_POSITION_APP, body, 1)));
        TEST_ASSERT_EQUAL_INT(0, map.queued());
        map.shutdown(); // a second call, then the destructor's, must be harmless
    }
    TEST_ASSERT_EQUAL_INT64(3, countRowsInFile("SELECT count(*) FROM rx_frame;"));
}

void test_reboot_notification_closes_the_database(void)
{
    {
        MeshMapModule map(dbPath);
        const uint8_t body[] = {1};
        map.observeRx(encryptData(SENDER, DEST, 0x7101, makeData(meshtastic_PortNum_POSITION_APP, body, 1)));

        notifyReboot.notifyObservers(NULL);

        TEST_ASSERT_FALSE(map.isReady());
        TEST_ASSERT_FALSE(fileExists(dbPath + "-wal"));
    }
    TEST_ASSERT_EQUAL_INT64(1, countRowsInFile("SELECT count(*) FROM rx_frame;"));
}

// A PhysicalLayer holding one received frame: the IRQ flags the handler reads, the length, and what readData() does,
// which like SX126x copies the frame, clears every flag itself and only then reports a CRC mismatch.
class FakeRxRadio : public PhysicalLayer
{
  public:
    uint32_t irqFlags = 0;
    uint8_t frame[MeshMapModule::MAX_FRAME_LEN] = {};
    size_t frameLen = 0;
    int16_t readState = RADIOLIB_ERR_NONE;
    bool readFillsBuffer = true; // false: readData() fails before it reads, as on an SPI error
    float snr = 0, rssi = 0;
    uint32_t clearedIrqFlags = 0; // cleared by the interface, beyond readData()'s own clear

    FakeRxRadio()
    {
        for (uint8_t i = 0; i < sizeof(irqMap) / sizeof(irqMap[0]); i++)
            irqMap[i] = 1UL << i;
    }

    uint32_t getIrqFlags() override { return irqFlags; }
    int16_t clearIrqFlags(uint32_t irq) override
    {
        clearedIrqFlags |= irq;
        irqFlags &= ~irq;
        return RADIOLIB_ERR_NONE;
    }
    size_t getPacketLength(bool) override { return frameLen; }
    int16_t readData(uint8_t *data, size_t len) override
    {
        if (!readFillsBuffer)
            return readState;
        memcpy(data, frame, len < frameLen ? len : frameLen);
        irqFlags = 0;
        return readState;
    }
    float getSNR() override { return snr; }
    float getRSSI() override { return rssi; }
    Module *getMod() override { return nullptr; }
};

// Test shim: the real receive handler, on either path, with the chip-specific hooks stubbed.
class TapRadio : public RadioLibInterface
{
  public:
    explicit TapRadio(FakeRxRadio *phy)
        : RadioLibInterface(nullptr, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, phy), phy(phy)
    {
    }

    uint32_t packetTimeMs = 0;
    // What the chip reports of the frame's LoRa header on the thread path: valid, and the raw coding rate
    bool headerInfoValid = false;
    uint8_t headerRawCr = 0;
    uint32_t headerInfoReads = 0;
    // What the chip reports as the frame's frequency error on the thread path; NAN where the driver has none
    float freqErrorHz = NAN;
    uint32_t freqErrorReads = 0;

    // The radio thread's path: RX_DONE has been raised and the frame is still in the chip.
    void receive()
    {
        isReceiving = true;
        handleReceiveInterrupt();
    }

    // The readout task's path: the frame was already taken into radioBuffer, with its state and metadata.
    void receiveCaptured(const uint8_t *bytes, size_t len, int16_t state, float snr, int32_t rssi, bool headerValid = false,
                         uint8_t rawCr = 0, float capturedFreqErrorHz = NAN)
    {
        memcpy(&radioBuffer, bytes, len);
        CapturedRxInfo info = {};
        info.state = state;
        info.len = (uint16_t)len;
        info.snr = snr;
        info.rssi = rssi;
        info.headerInfoValid = headerValid;
        info.rxCR = rawCr;
        info.freqErrorHz = capturedFreqErrorHz;
        handleReceiveInterrupt(&info);
    }

    bool readRxHeaderInfo(uint8_t &cr, bool &hasCRC) override
    {
        headerInfoReads++;
        cr = headerRawCr;
        hasCRC = true;
        return headerInfoValid;
    }

    // Stands in for the sampler: one instantaneous RSSI reading at ms
    void sampleRssi(uint32_t ms, int16_t dbm) { recordRssiSample(ms, dbm); }

    float readFrequencyError() override
    {
        freqErrorReads++;
        return freqErrorHz;
    }

    uint32_t getPacketTime(uint32_t, bool) override { return packetTimeMs; }
    int16_t getCurrentRSSI() override { return 0; }
    bool isChannelActive() override { return false; }
    bool isActivelyReceiving() override { return false; }
    void addReceiveMetadata(meshtastic_MeshPacket *mp) override
    {
        mp->rx_snr = phy->snr;
        mp->rx_rssi = lround(phy->rssi);
        mp->has_rx_rssi = true;
    }
    void setRadioIsr(void (*)()) override {}
    void clearRadioIsr() override {}

  private:
    FakeRxRadio *phy;
};

// Records every packet the radio delivers; nothing reaches NodeDB, modules or the decoders except through here. With
// hold set it also keeps each pool packet, as the fromRadio queue does until Router::perhapsHandleReceived() takes it.
class CaptureRouter : public Router
{
  public:
    void enqueueReceivedMessage(meshtastic_MeshPacket *p) override
    {
        received.push_back(*p);
        if (hold)
            held.push_back(p);
        else
            packetPool.release(p);
    }
    ~CaptureRouter()
    {
        for (meshtastic_MeshPacket *p : held)
            packetPool.release(p);
    }
    std::vector<meshtastic_MeshPacket> received;
    bool hold = false;
    std::vector<meshtastic_MeshPacket *> held;
};

// The region the radio's constructor and receive handler read, set before either runs.
struct UsRegion {
    UsRegion()
    {
        config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
        initRegion();
    }
};

// The receive path wired to a map, a recording router and an airtime log, as meshtasticd wires them.
struct RxRig {
    UsRegion region;
    FakeRxRadio phy;
    TapRadio radio{&phy};
    CaptureRouter capture;
    AirTime air;

    explicit RxRig(MeshMapModule &map)
    {
        router = &capture;
        airTime = &air;
        meshMapModule = &map;
        radio.packetTimeMs = 371;
    }
    ~RxRig()
    {
        meshMapModule = nullptr;
        airTime = nullptr;
        router = nullptr;
    }
};

static constexpr uint32_t IRQ_RX_DONE = 1UL << RADIOLIB_IRQ_RX_DONE;
static constexpr uint32_t IRQ_CRC_ERR = 1UL << RADIOLIB_IRQ_CRC_ERR;
static constexpr uint32_t IRQ_HEADER_VALID = 1UL << RADIOLIB_IRQ_HEADER_VALID;
static constexpr uint32_t IRQ_HEADER_ERR = 1UL << RADIOLIB_IRQ_HEADER_ERR;
static constexpr uint32_t IRQ_PREAMBLE = 1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED;

// The frame as a remote node puts it on the air: PacketHeader, then the channel-encrypted payload.
static size_t airFrame(uint8_t *out, const meshtastic_MeshPacket &p)
{
    PacketHeader h = {};
    h.to = p.to;
    h.from = p.from;
    h.id = p.id;
    h.flags = (p.hop_limit & PACKET_FLAGS_HOP_LIMIT_MASK) | (p.hop_start << PACKET_FLAGS_HOP_START_SHIFT);
    h.channel = p.channel;
    h.next_hop = p.next_hop;
    h.relay_node = p.relay_node;
    memcpy(out, &h, sizeof(h));
    memcpy(out + sizeof(h), p.encrypted.bytes, p.encrypted.size);
    return sizeof(h) + p.encrypted.size;
}

static void loadFrame(FakeRxRadio &phy, const uint8_t *bytes, size_t len)
{
    memcpy(phy.frame, bytes, len);
    phy.frameLen = len;
}

// A known frame with bits flipped in its header and payload, as a noisy channel would leave it.
void test_crc_failed_frame_is_stored_exactly_and_goes_nowhere_else(void)
{
    MeshMapModule map(dbPath);
    RxRig rig(map);
    const uint8_t body[] = {7, 7, 7, 7, 7, 7, 7, 7};
    uint8_t frame[MeshMapModule::MAX_FRAME_LEN];
    const size_t len = airFrame(frame, encryptData(SENDER, DEST, 0x8001, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 8)));
    frame[5] ^= 0x10; // the sender, so a decoder would credit a node that does not exist
    frame[sizeof(PacketHeader) + 3] ^= 0x81;
    loadFrame(rig.phy, frame, len);
    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_CRC_ERR | IRQ_HEADER_VALID | IRQ_PREAMBLE;
    rig.phy.readState = RADIOLIB_ERR_CRC_MISMATCH;
    rig.phy.snr = -7.25f;
    rig.phy.rssi = -118.0f;

    rig.radio.receive();

    TEST_ASSERT_EQUAL_UINT32(1, rig.radio.rxBad);
    TEST_ASSERT_EQUAL_UINT32(0, rig.radio.rxGood);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, rig.phy.clearedIrqFlags, "readData() cleared the flags; clearing again drops a frame");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, rig.capture.received.size(), "a corrupt frame must never reach the router");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, map.queued(), "the hook fires once per corrupt frame");
    TEST_ASSERT_EQUAL_INT(1, map.flush());

    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM rx_corrupt;"));
    TEST_ASSERT_EQUAL_INT64((int64_t)len, scalar(map, "SELECT size FROM rx_corrupt;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT snr = -7.25 FROM rx_corrupt;"));
    TEST_ASSERT_EQUAL_INT64(-118, scalar(map, "SELECT rssi FROM rx_corrupt;"));
    TEST_ASSERT_EQUAL_INT64(371, scalar(map, "SELECT airtime_ms FROM rx_corrupt;"));
    TEST_ASSERT_EQUAL_INT64(RADIOLIB_ERR_CRC_MISMATCH, scalar(map, "SELECT error FROM rx_corrupt;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT header_valid FROM rx_corrupt;"));
    const std::vector<uint8_t> raw = blob(map, "SELECT raw FROM rx_corrupt;");
    TEST_ASSERT_EQUAL_INT(len, raw.size());
    TEST_ASSERT_EQUAL_MEMORY(frame, raw.data(), len);
    const int64_t now = MeshMapModule::nowMs();
    TEST_ASSERT_INT64_WITHIN(5000, now, scalar(map, "SELECT rx_time_ms FROM rx_corrupt;"));

    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT count(*) FROM rx_frame;"));
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT count(*) FROM node;"));

    // With the map off the radio behaves exactly as before: counted, not delivered, nothing queued
    meshMapModule = nullptr;
    loadFrame(rig.phy, frame, len);
    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_CRC_ERR | IRQ_HEADER_VALID;
    rig.radio.receive();
    TEST_ASSERT_EQUAL_UINT32(2, rig.radio.rxBad);
    TEST_ASSERT_EQUAL_INT(0, rig.capture.received.size());
    TEST_ASSERT_EQUAL_INT(0, map.queued());
}

// No RX_DONE and a header error without a valid header: RadioLib reports CRC_MISMATCH, but the length it read is the
// previous frame's and the buffer junk, so only the fact of the reception is kept.
void test_header_error_frame_stores_header_valid_0_and_no_raw(void)
{
    MeshMapModule map(dbPath);
    RxRig rig(map);
    uint8_t junk[40];
    memset(junk, 0xa5, sizeof(junk));
    loadFrame(rig.phy, junk, sizeof(junk));
    rig.phy.irqFlags = IRQ_HEADER_ERR | IRQ_PREAMBLE;
    rig.phy.readState = RADIOLIB_ERR_CRC_MISMATCH;
    rig.phy.snr = -19.5f;
    rig.phy.rssi = -126.0f;

    rig.radio.receive();
    map.flush();

    TEST_ASSERT_EQUAL_UINT32(1, rig.radio.rxBad);
    TEST_ASSERT_EQUAL_INT(0, rig.capture.received.size());
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT header_valid FROM rx_corrupt;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM rx_corrupt WHERE raw IS NULL;"));
    TEST_ASSERT_EQUAL_INT64(40, scalar(map, "SELECT size FROM rx_corrupt;"));
    TEST_ASSERT_EQUAL_INT64(RADIOLIB_ERR_CRC_MISMATCH, scalar(map, "SELECT error FROM rx_corrupt;"));
    TEST_ASSERT_EQUAL_INT64(-126, scalar(map, "SELECT rssi FROM rx_corrupt;"));
}

// The readout task's frames carry no IRQ flags. A driver that reports LORA_HEADER_DAMAGED says the header failed; a
// plain CRC mismatch leaves it unknown, and an unknown header's bytes are kept, not thrown away as junk.
void test_captured_frame_header_validity_comes_from_the_driver_state(void)
{
    MeshMapModule map(dbPath);
    RxRig rig(map);
    uint8_t frame[48];
    for (size_t i = 0; i < sizeof(frame); i++)
        frame[i] = (uint8_t)(i * 37);

    rig.radio.receiveCaptured(frame, sizeof(frame), RADIOLIB_ERR_CRC_MISMATCH, 4.5f, -101);
    rig.radio.receiveCaptured(frame, 30, RADIOLIB_ERR_LORA_HEADER_DAMAGED, -2.0f, -115);
    map.flush();

    TEST_ASSERT_EQUAL_UINT32(2, rig.radio.rxBad);
    TEST_ASSERT_EQUAL_INT(0, rig.capture.received.size());
    TEST_ASSERT_EQUAL_INT64(-1, scalar(map, "SELECT header_valid FROM rx_corrupt WHERE error = -7;")); // NULL
    const std::vector<uint8_t> raw = blob(map, "SELECT raw FROM rx_corrupt WHERE error = -7;");
    TEST_ASSERT_EQUAL_INT(sizeof(frame), raw.size());
    TEST_ASSERT_EQUAL_MEMORY(frame, raw.data(), sizeof(frame));
    TEST_ASSERT_EQUAL_INT64(-101, scalar(map, "SELECT rssi FROM rx_corrupt WHERE error = -7;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT snr = 4.5 FROM rx_corrupt WHERE error = -7;"));
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT header_valid FROM rx_corrupt WHERE error = -24;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM rx_corrupt WHERE error = -24 AND raw IS NULL;"));
}

// A read that fails before it reaches the buffer (an SPI error) leaves the previous frame there. Stored as raw, it would
// compare clean against that frame's good copies and pass for a reception with no bit errors.
void test_read_that_never_filled_the_buffer_stores_no_raw(void)
{
    MeshMapModule map(dbPath);
    RxRig rig(map);
    const uint8_t body[] = {1, 2, 3, 4};
    uint8_t frame[MeshMapModule::MAX_FRAME_LEN];
    const size_t len = airFrame(frame, encryptData(SENDER, DEST, 0x8101, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 4)));
    loadFrame(rig.phy, frame, len);
    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_HEADER_VALID;
    rig.radio.receive(); // a good frame, left in radioBuffer
    TEST_ASSERT_EQUAL_INT(1, rig.capture.received.size());

    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_HEADER_VALID;
    rig.phy.readState = RADIOLIB_ERR_SPI_CMD_FAILED;
    rig.phy.readFillsBuffer = false;
    rig.radio.receive();
    map.flush();

    TEST_ASSERT_EQUAL_UINT32(1, rig.radio.rxBad);
    TEST_ASSERT_EQUAL_INT(1, rig.capture.received.size());
    TEST_ASSERT_EQUAL_INT64(RADIOLIB_ERR_SPI_CMD_FAILED, scalar(map, "SELECT error FROM rx_corrupt;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM rx_corrupt WHERE raw IS NULL;"));
}

// Two LoRa copies of one flood (relayed byte for byte, different relay byte) and an MQTT copy. Each LoRa row holds the
// exact bytes after the frame's 16-byte PacketHeader; the MQTT row holds none.
void test_rx_frame_payload_is_the_over_the_air_bytes(void)
{
    MeshMapModule map(dbPath);
    RxRig rig(map);
    const uint8_t body[] = {0x42, 0x13, 0x37, 0x00, 0xff};
    meshtastic_MeshPacket sent =
        encryptData(SENDER, NODENUM_BROADCAST, 0x8201, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 5));
    uint8_t frame[MeshMapModule::MAX_FRAME_LEN];
    const size_t len = airFrame(frame, sent);
    const size_t payloadLen = len - sizeof(PacketHeader);

    for (uint8_t relay : {(uint8_t)0x44, (uint8_t)0x9e}) {
        frame[offsetof(PacketHeader, relay_node)] = relay;
        loadFrame(rig.phy, frame, len);
        rig.phy.irqFlags = IRQ_RX_DONE | IRQ_HEADER_VALID;
        rig.phy.readState = RADIOLIB_ERR_NONE;
        rig.radio.receive();
    }
    TEST_ASSERT_EQUAL_INT(2, rig.capture.received.size());
    // What Router::perhapsHandleReceived() hands the tap, ahead of duplicate filtering
    for (const meshtastic_MeshPacket &p : rig.capture.received)
        map.observeRx(p);
    meshtastic_MeshPacket mqtt = rig.capture.received[0];
    mqtt.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT;
    map.observeRx(mqtt);
    TEST_ASSERT_EQUAL_INT(3, map.flush());

    TEST_ASSERT_EQUAL_INT64(3, scalar(map, "SELECT count(*) FROM rx_frame WHERE packet_id = 0x8201 AND decoded = 1;"));
    const std::vector<uint8_t> first = blob(map, "SELECT payload FROM rx_frame WHERE relay_byte = 0x44 AND transport = 1;");
    const std::vector<uint8_t> second = blob(map, "SELECT payload FROM rx_frame WHERE relay_byte = 0x9e;");
    TEST_ASSERT_EQUAL_INT(payloadLen, first.size());
    TEST_ASSERT_EQUAL_MEMORY(frame + sizeof(PacketHeader), first.data(), payloadLen);
    TEST_ASSERT_EQUAL_INT(payloadLen, second.size());
    TEST_ASSERT_EQUAL_MEMORY(frame + sizeof(PacketHeader), second.data(), payloadLen);
    TEST_ASSERT_EQUAL_MEMORY(sent.encrypted.bytes, first.data(), payloadLen);
    bool isNull = false;
    blob(map, "SELECT payload FROM rx_frame WHERE transport = 5;", &isNull);
    TEST_ASSERT_TRUE_MESSAGE(isNull, "a copy that did not come over LoRa has no over-the-air bytes");
    TEST_ASSERT_EQUAL_INT64(0, scalar(map, "SELECT count(*) FROM rx_corrupt;"));
}

// The good-frame path notes each LoRa copy's coding rate and airtime for the observeRx() of that same pool packet: on
// the thread path from the chip, read once; on the readout task's path from what the task read with the frame.
void test_lora_copy_rx_frame_gets_the_coding_rate_and_airtime_the_radio_noted(void)
{
    MeshMapModule map(dbPath);
    RxRig rig(map);
    rig.capture.hold = true;
    const uint8_t body[] = {1, 2, 3};
    uint8_t frame[MeshMapModule::MAX_FRAME_LEN];
    size_t len = airFrame(frame, encryptData(SENDER, DEST, 0x8301, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 3)));
    loadFrame(rig.phy, frame, len);
    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_HEADER_VALID;
    rig.radio.headerInfoValid = true;
    rig.radio.headerRawCr = 2; // 4/6
    rig.radio.packetTimeMs = 371;
    rig.radio.receive();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, rig.radio.headerInfoReads, "the chip's header status is read once per frame");

    len = airFrame(frame, encryptData(SENDER, DEST, 0x8302, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 3)));
    rig.radio.packetTimeMs = 512;
    rig.radio.receiveCaptured(frame, len, RADIOLIB_ERR_NONE, 3.0f, -90, true, 4); // 4/8; the chip still says 4/6
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, rig.radio.headerInfoReads, "a captured frame's header comes from the capture");
    TEST_ASSERT_EQUAL_INT(2, rig.capture.held.size());

    for (meshtastic_MeshPacket *p : rig.capture.held)
        map.observeRx(*p);
    TEST_ASSERT_EQUAL_INT(2, map.flush());

    TEST_ASSERT_EQUAL_INT64(6, scalar(map, "SELECT cr FROM rx_frame WHERE packet_id = 0x8301;"));
    TEST_ASSERT_EQUAL_INT64(371, scalar(map, "SELECT airtime_ms FROM rx_frame WHERE packet_id = 0x8301;"));
    TEST_ASSERT_EQUAL_INT64(8, scalar(map, "SELECT cr FROM rx_frame WHERE packet_id = 0x8302;"));
    TEST_ASSERT_EQUAL_INT64(512, scalar(map, "SELECT airtime_ms FROM rx_frame WHERE packet_id = 0x8302;"));
}

// Two copies of one flood relayed at different coding rates: same from and id, different pool packets. Observed in the
// reverse of their arrival, each row still gets its own copy's rate and airtime.
void test_duplicate_copies_each_keep_their_own_coding_rate(void)
{
    MeshMapModule map(dbPath);
    RxRig rig(map);
    rig.capture.hold = true;
    const uint8_t body[] = {0x42, 0x13};
    uint8_t frame[MeshMapModule::MAX_FRAME_LEN];
    const size_t len =
        airFrame(frame, encryptData(SENDER, NODENUM_BROADCAST, 0x8311, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 2)));
    rig.radio.headerInfoValid = true;
    const struct {
        uint8_t relay, rawCr;
        uint32_t ms;
    } copies[] = {{0x44, 1, 300}, {0x9e, 4, 400}};
    for (const auto &c : copies) {
        frame[offsetof(PacketHeader, relay_node)] = c.relay;
        loadFrame(rig.phy, frame, len);
        rig.phy.irqFlags = IRQ_RX_DONE | IRQ_HEADER_VALID;
        rig.radio.headerRawCr = c.rawCr;
        rig.radio.packetTimeMs = c.ms;
        rig.radio.receive();
    }
    TEST_ASSERT_EQUAL_INT(2, rig.capture.held.size());
    TEST_ASSERT_TRUE(rig.capture.held[0] != rig.capture.held[1]);

    map.observeRx(*rig.capture.held[1]);
    map.observeRx(*rig.capture.held[0]);
    map.flush();

    TEST_ASSERT_EQUAL_INT64(5, scalar(map, "SELECT cr FROM rx_frame WHERE relay_byte = 0x44;"));
    TEST_ASSERT_EQUAL_INT64(300, scalar(map, "SELECT airtime_ms FROM rx_frame WHERE relay_byte = 0x44;"));
    TEST_ASSERT_EQUAL_INT64(8, scalar(map, "SELECT cr FROM rx_frame WHERE relay_byte = 0x9e;"));
    TEST_ASSERT_EQUAL_INT64(400, scalar(map, "SELECT airtime_ms FROM rx_frame WHERE relay_byte = 0x9e;"));
}

// NULL where nothing measured it: a copy no radio noted, and a copy that did not come over LoRa even though a note
// matches it. A LoRa copy whose header rate is unreadable or bogus keeps its airtime, with cr NULL.
void test_copy_without_a_note_or_not_over_lora_stores_null_coding_rate_and_airtime(void)
{
    MeshMapModule map(dbPath);
    const uint8_t body[] = {5};
    const meshtastic_MeshPacket unnoted =
        encryptData(SENDER, DEST, 0x8321, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 1));
    map.observeRx(unnoted);
    meshtastic_MeshPacket mqtt = encryptData(SENDER, DEST, 0x8322, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 1));
    map.noteLoraRx(&mqtt, 7, 250);
    mqtt.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT;
    map.observeRx(mqtt);

    RxRig rig(map);
    rig.capture.hold = true;
    rig.radio.packetTimeMs = 371;
    uint8_t frame[MeshMapModule::MAX_FRAME_LEN];
    size_t len = airFrame(frame, encryptData(SENDER, DEST, 0x8323, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 1)));
    loadFrame(rig.phy, frame, len);
    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_HEADER_VALID;
    rig.radio.headerInfoValid = false; // the chip would not say
    rig.radio.headerRawCr = 2;
    rig.radio.receive();
    len = airFrame(frame, encryptData(SENDER, DEST, 0x8324, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 1)));
    loadFrame(rig.phy, frame, len);
    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_HEADER_VALID;
    rig.radio.headerInfoValid = true;
    rig.radio.headerRawCr = 0; // reserved
    rig.radio.receive();
    len = airFrame(frame, encryptData(SENDER, DEST, 0x8325, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 1)));
    rig.radio.receiveCaptured(frame, len, RADIOLIB_ERR_NONE, 1.0f, -100, true, 9); // above 7
    TEST_ASSERT_EQUAL_INT(3, rig.capture.held.size());
    for (meshtastic_MeshPacket *p : rig.capture.held)
        map.observeRx(*p);
    TEST_ASSERT_EQUAL_INT(5, map.flush());

    TEST_ASSERT_EQUAL_INT64(-1, scalar(map, "SELECT cr FROM rx_frame WHERE packet_id = 0x8321;")); // NULL
    TEST_ASSERT_EQUAL_INT64(-1, scalar(map, "SELECT airtime_ms FROM rx_frame WHERE packet_id = 0x8321;"));
    TEST_ASSERT_EQUAL_INT64(-1, scalar(map, "SELECT cr FROM rx_frame WHERE packet_id = 0x8322;"));
    TEST_ASSERT_EQUAL_INT64(-1, scalar(map, "SELECT airtime_ms FROM rx_frame WHERE packet_id = 0x8322;"));
    TEST_ASSERT_EQUAL_INT64(3, scalar(map, "SELECT count(*) FROM rx_frame WHERE packet_id IN (0x8323, 0x8324, 0x8325)"
                                           " AND cr IS NULL AND airtime_ms = 371;"));
}

// A note waits LORA_NOTE_MAX_AGE_MS for its observeRx() and is taken once. The fromRadio queue drops its oldest packet
// when full, before observeRx() sees it, so a later packet in that pool slot must not inherit the note left behind.
void test_stale_or_used_note_is_not_taken(void)
{
    MeshMapModule map(dbPath);
    const uint8_t body[] = {6};
    Time::setTestMillis(100000);
    meshtastic_MeshPacket fresh = encryptData(SENDER, DEST, 0x8331, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 1));
    map.noteLoraRx(&fresh, 6, 300);
    Time::advanceTestMillis(MeshMapModule::LORA_NOTE_MAX_AGE_MS - 1);
    map.observeRx(fresh);
    map.observeRx(fresh); // the note is spent
    meshtastic_MeshPacket stale = encryptData(SENDER, DEST, 0x8332, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 1));
    map.noteLoraRx(&stale, 7, 400);
    Time::advanceTestMillis(MeshMapModule::LORA_NOTE_MAX_AGE_MS);
    map.observeRx(stale);
    TEST_ASSERT_EQUAL_INT(3, map.flush());

    TEST_ASSERT_EQUAL_INT64(6, scalar(map, "SELECT cr FROM rx_frame WHERE packet_id = 0x8331 ORDER BY rowid LIMIT 1;"));
    TEST_ASSERT_EQUAL_INT64(300, scalar(map, "SELECT airtime_ms FROM rx_frame WHERE packet_id = 0x8331 ORDER BY rowid LIMIT 1;"));
    TEST_ASSERT_EQUAL_INT64(
        1, scalar(map, "SELECT cr IS NULL AND airtime_ms IS NULL FROM rx_frame WHERE packet_id = 0x8331 ORDER BY rowid DESC;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT cr IS NULL AND airtime_ms IS NULL FROM rx_frame WHERE packet_id = 0x8332;"));
}

// The pool packet of a copy dropped before observeRx(), reused for the next copy of the same flood, is noted twice
// under one key: only the later note may stand.
void test_note_for_a_reused_pool_slot_replaces_the_dropped_copys(void)
{
    MeshMapModule map(dbPath);
    const uint8_t body[] = {7};
    meshtastic_MeshPacket p = encryptData(SENDER, DEST, 0x8341, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 1));
    map.noteLoraRx(&p, 5, 200); // the copy the router dropped
    map.noteLoraRx(&p, 8, 350); // the next copy, in the same pool slot
    map.observeRx(p);
    map.observeRx(p);
    map.flush();

    TEST_ASSERT_EQUAL_INT64(8, scalar(map, "SELECT cr FROM rx_frame WHERE packet_id = 0x8341 ORDER BY rowid LIMIT 1;"));
    TEST_ASSERT_EQUAL_INT64(350, scalar(map, "SELECT airtime_ms FROM rx_frame WHERE packet_id = 0x8341 ORDER BY rowid LIMIT 1;"));
    TEST_ASSERT_EQUAL_INT64_MESSAGE(-1, scalar(map, "SELECT cr FROM rx_frame WHERE packet_id = 0x8341 ORDER BY rowid DESC;"),
                                    "the dropped copy's note must not be left for a later packet");
}

// With every slot waiting, one more note evicts the oldest, not the newest.
void test_full_note_ring_evicts_the_oldest_note(void)
{
    MeshMapModule map(dbPath);
    const uint8_t body[] = {8};
    Time::setTestMillis(200000);
    std::vector<meshtastic_MeshPacket> packets;
    for (size_t i = 0; i <= MeshMapModule::LORA_NOTE_SLOTS; i++)
        packets.push_back(
            encryptData(SENDER, DEST, 0x8400 + (PacketId)i, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 1)));
    for (const meshtastic_MeshPacket &p : packets) {
        map.noteLoraRx(&p, 5, 100 + p.id - 0x8400);
        Time::advanceTestMillis(1);
    }
    for (const meshtastic_MeshPacket &p : packets)
        map.observeRx(p);
    map.flush();

    TEST_ASSERT_EQUAL_INT64(-1, scalar(map, "SELECT airtime_ms FROM rx_frame WHERE packet_id = 0x8400;"));
    TEST_ASSERT_EQUAL_INT64((int64_t)MeshMapModule::LORA_NOTE_SLOTS,
                            scalar(map, "SELECT count(*) FROM rx_frame WHERE airtime_ms = 100 + packet_id - 0x8400;"));
}

// A good frame on the thread path, a captured one and a CRC failure: each row has its own frame's frequency error, the
// captured frame's from the capture, and the chip is read once per thread-path frame.
void test_frequency_error_is_stored_for_good_and_corrupt_frames(void)
{
    MeshMapModule map(dbPath);
    RxRig rig(map);
    rig.capture.hold = true;
    const uint8_t body[] = {1, 2, 3};
    uint8_t frame[MeshMapModule::MAX_FRAME_LEN];
    size_t len = airFrame(frame, encryptData(SENDER, DEST, 0x8501, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 3)));
    loadFrame(rig.phy, frame, len);
    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_HEADER_VALID;
    rig.radio.freqErrorHz = -1234.5f;
    rig.radio.receive();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, rig.radio.freqErrorReads, "the chip's frequency error is read once per frame");

    len = airFrame(frame, encryptData(SENDER, DEST, 0x8502, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 3)));
    rig.radio.receiveCaptured(frame, len, RADIOLIB_ERR_NONE, 3.0f, -90, true, 1, 2500.0f);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, rig.radio.freqErrorReads, "a captured frame's frequency error comes from the capture");

    len = airFrame(frame, encryptData(SENDER, DEST, 0x8503, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 3)));
    frame[sizeof(PacketHeader) + 1] ^= 0x40;
    loadFrame(rig.phy, frame, len);
    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_CRC_ERR | IRQ_HEADER_VALID;
    rig.phy.readState = RADIOLIB_ERR_CRC_MISMATCH;
    rig.radio.freqErrorHz = 4321.0f;
    rig.radio.receive();

    for (meshtastic_MeshPacket *p : rig.capture.held)
        map.observeRx(*p);
    TEST_ASSERT_EQUAL_INT(3, map.flush());

    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT fei_hz = -1234.5 FROM rx_frame WHERE packet_id = 0x8501;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT fei_hz = 2500 FROM rx_frame WHERE packet_id = 0x8502;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT fei_hz = 4321 FROM rx_corrupt;"));
}

// A driver with no frequency error leaves NULL on both tables, not NaN or 0; so does a copy no radio noted.
void test_frequency_error_the_driver_lacks_is_stored_as_null(void)
{
    MeshMapModule map(dbPath);
    RxRig rig(map);
    rig.capture.hold = true;
    const uint8_t body[] = {1, 2, 3};
    uint8_t frame[MeshMapModule::MAX_FRAME_LEN];
    size_t len = airFrame(frame, encryptData(SENDER, DEST, 0x8511, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 3)));
    loadFrame(rig.phy, frame, len);
    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_HEADER_VALID;
    rig.radio.receive();

    len = airFrame(frame, encryptData(SENDER, DEST, 0x8512, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 3)));
    loadFrame(rig.phy, frame, len);
    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_CRC_ERR | IRQ_HEADER_VALID;
    rig.phy.readState = RADIOLIB_ERR_CRC_MISMATCH;
    rig.radio.receive();

    for (meshtastic_MeshPacket *p : rig.capture.held)
        map.observeRx(*p);
    meshtastic_MeshPacket unnoted = encryptData(SENDER, DEST, 0x8513, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 3));
    map.observeRx(unnoted);
    TEST_ASSERT_EQUAL_INT(3, map.flush());

    TEST_ASSERT_EQUAL_INT64(2, scalar(map, "SELECT count(*) FROM rx_frame WHERE fei_hz IS NULL;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT fei_hz IS NULL FROM rx_corrupt;"));
}

// Samples 500, 250 and 100 ms before the frame ends, with airtime 371 ms: only the last two fall inside it. A good frame
// and a CRC failure each get those two.
void test_frame_rows_carry_the_rssi_sampled_while_they_arrived(void)
{
    MeshMapModule map(dbPath);
    RxRig rig(map);
    rig.capture.hold = true;
    const uint32_t now = Time::getMillis();
    rig.radio.sampleRssi(now - 500, -70); // before the frame: a strong neighbour that ended
    rig.radio.sampleRssi(now - 250, -90); // a burst partway through
    rig.radio.sampleRssi(now - 100, -100);

    const uint8_t body[] = {1, 2, 3};
    uint8_t frame[MeshMapModule::MAX_FRAME_LEN];
    size_t len = airFrame(frame, encryptData(SENDER, DEST, 0x8601, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 3)));
    loadFrame(rig.phy, frame, len);
    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_HEADER_VALID;
    rig.radio.receive();

    len = airFrame(frame, encryptData(SENDER, DEST, 0x8602, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 3)));
    frame[sizeof(PacketHeader) + 1] ^= 0x40;
    loadFrame(rig.phy, frame, len);
    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_CRC_ERR | IRQ_HEADER_VALID;
    rig.phy.readState = RADIOLIB_ERR_CRC_MISMATCH;
    rig.radio.receive();

    for (meshtastic_MeshPacket *p : rig.capture.held)
        map.observeRx(*p);
    TEST_ASSERT_EQUAL_INT(2, map.flush());

    TEST_ASSERT_EQUAL_INT64(
        1, scalar(map, "SELECT rssi_n = 2 AND rssi_min = -100 AND rssi_max = -90 AND rssi_mean = -95 FROM rx_frame;"));
    TEST_ASSERT_EQUAL_INT64(
        1, scalar(map, "SELECT rssi_n = 2 AND rssi_min = -100 AND rssi_max = -90 AND rssi_mean = -95 FROM rx_corrupt;"));
}

// Sampling off, or every sample older than the frame: all four columns NULL, not a count of 0 with zero dBm.
void test_frame_with_no_rssi_sample_in_its_airtime_stores_null(void)
{
    MeshMapModule map(dbPath);
    RxRig rig(map);
    rig.capture.hold = true;
    rig.radio.sampleRssi(Time::getMillis() - 2000, -80);

    const uint8_t body[] = {1, 2, 3};
    uint8_t frame[MeshMapModule::MAX_FRAME_LEN];
    size_t len = airFrame(frame, encryptData(SENDER, DEST, 0x8611, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 3)));
    loadFrame(rig.phy, frame, len);
    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_CRC_ERR | IRQ_HEADER_VALID;
    rig.phy.readState = RADIOLIB_ERR_CRC_MISMATCH;
    rig.radio.receive();
    len = airFrame(frame, encryptData(SENDER, DEST, 0x8612, makeData(meshtastic_PortNum_TEXT_MESSAGE_APP, body, 3)));
    loadFrame(rig.phy, frame, len);
    rig.phy.irqFlags = IRQ_RX_DONE | IRQ_HEADER_VALID;
    rig.phy.readState = RADIOLIB_ERR_NONE;
    rig.radio.receive();

    for (meshtastic_MeshPacket *p : rig.capture.held)
        map.observeRx(*p);
    TEST_ASSERT_EQUAL_INT(2, map.flush());

    const char *nulls = " WHERE rssi_n IS NULL AND rssi_min IS NULL AND rssi_max IS NULL AND rssi_mean IS NULL;";
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, (std::string("SELECT count(*) FROM rx_frame") + nulls).c_str()));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, (std::string("SELECT count(*) FROM rx_corrupt") + nulls).c_str()));
}

// Three samples in one bucket and one in the next: the first is written once the second opens, and the second, still
// open, at shutdown.
void test_noise_samples_are_bucketed_and_the_open_bucket_written_at_shutdown(void)
{
    const int64_t b = 1800000000000LL; // a bucket boundary
    {
        MeshMapModule map(dbPath);
        map.noteRssiSample(b + 100, -110);
        map.noteRssiSample(b + 5000, -80);
        map.noteRssiSample(b + 9999, -104);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, map.flush(), "a bucket still filling is not written");
        map.noteRssiSample(b + MeshMapModule::NOISE_BUCKET_MS + 1, -100);
        TEST_ASSERT_EQUAL_INT(1, map.flush());
        TEST_ASSERT_EQUAL_INT64(1, scalar(map, ("SELECT t_ms = " + std::to_string(b) +
                                                " AND n = 3 AND min = -110 AND max = -80 AND mean = -98 FROM noise;")
                                                   .c_str()));
        map.shutdown();
    }
    MeshMapModule reopened(dbPath);
    TEST_ASSERT_EQUAL_INT64(2, scalar(reopened, "SELECT count(*) FROM noise;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(reopened, ("SELECT n = 1 AND min = -100 FROM noise WHERE t_ms = " +
                                                 std::to_string(b + MeshMapModule::NOISE_BUCKET_MS) + ";")
                                                    .c_str()));
}

void test_prune_removes_noise_outside_retention(void)
{
    MeshMapModule map(dbPath, 1);
    const int64_t now = MeshMapModule::nowMs();
    const int64_t day = 24LL * 60 * 60 * 1000;
    exec(map, "INSERT INTO noise(t_ms, n, min, mean, max) VALUES(" + std::to_string(now - 2 * day) + ", 1, -100, -100, -100);");
    exec(map, "INSERT INTO noise(t_ms, n, min, mean, max) VALUES(" + std::to_string(now - day / 2) + ", 1, -100, -100, -100);");
    map.prune(now);
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, "SELECT count(*) FROM noise;"));
    TEST_ASSERT_EQUAL_INT64(1, scalar(map, ("SELECT t_ms = " + std::to_string(now - day / 2) + " FROM noise;").c_str()));
}

#else

void setUp(void) {}
void tearDown(void) {}

#endif

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
#if ARCH_PORTDUINO && HAS_SQLITE3
    RUN_TEST(test_decodeWithChannelKeys_decodes_and_leaves_packet_untouched);
    RUN_TEST(test_decodeWithChannelKeys_unknown_hash_is_no_matching_channel);
    RUN_TEST(test_decodeWithChannelKeys_matched_hash_bad_payload_is_not_decoded);
    RUN_TEST(test_every_duplicate_copy_is_recorded);
    RUN_TEST(test_observeRx_does_not_modify_packet);
    RUN_TEST(test_frames_we_cannot_decode_keep_their_header);
    RUN_TEST(test_pre_2_3_sender_has_no_hop_or_relay_fields);
    RUN_TEST(test_traceroute_request_records_unknown_hops_including_the_one_we_heard);
    RUN_TEST(test_traceroute_reply_records_both_directions_and_endpoint);
    RUN_TEST(test_nodeinfo_fills_role_and_hw_model);
    RUN_TEST(test_position_copy_writes_one_row_with_the_exact_fields);
    RUN_TEST(test_position_request_and_reply_each_record_their_sender);
    RUN_TEST(test_position_second_copy_of_the_same_packet_adds_no_row);
    RUN_TEST(test_position_unset_optionals_are_null);
    RUN_TEST(test_position_at_lat_0_lon_0_writes_nothing);
    RUN_TEST(test_position_undecodable_copy_writes_nothing);
    RUN_TEST(test_queue_is_bounded_and_counts_drops);
    RUN_TEST(test_prune_removes_only_rows_older_than_retention);
    RUN_TEST(test_prune_follows_the_times_observeRx_writes);
    RUN_TEST(test_prune_drains_a_backlog_in_batches);
    RUN_TEST(test_prune_drains_an_rx_corrupt_backlog_in_batches);
    RUN_TEST(test_prune_drains_a_position_backlog_in_batches);
    RUN_TEST(test_prune_does_nothing_with_retention_zero_or_an_unset_clock);
    RUN_TEST(test_session_is_recorded_once_and_again_on_change);
    RUN_TEST(test_custom_modem_settings_store_no_preset);
    RUN_TEST(test_nodedb_snapshot_stores_what_nodedb_knows_and_null_for_what_it_does_not);
    RUN_TEST(test_nodedb_snapshot_rewrites_only_rows_that_changed);
    RUN_TEST(test_nodedb_rows_outside_retention_are_skipped_and_pruned);
    RUN_TEST(test_nodedb_entry_never_stamped_is_kept_until_unchanged_for_the_retention_window);
    RUN_TEST(test_nodedb_snapshot_carries_stored_position_and_null_without_one);
    RUN_TEST(test_nodedb_snapshot_rewrites_a_row_only_when_its_position_changes);
    RUN_TEST(test_snapshotNodeDB_carries_our_own_position_and_a_peers);
    RUN_TEST(test_snapshotNodeDB_marks_our_fixed_position_manual_and_nothing_else);
    RUN_TEST(test_shutdown_writes_the_queue_and_merges_the_wal);
    RUN_TEST(test_reboot_notification_closes_the_database);
    RUN_TEST(test_crc_failed_frame_is_stored_exactly_and_goes_nowhere_else);
    RUN_TEST(test_header_error_frame_stores_header_valid_0_and_no_raw);
    RUN_TEST(test_captured_frame_header_validity_comes_from_the_driver_state);
    RUN_TEST(test_read_that_never_filled_the_buffer_stores_no_raw);
    RUN_TEST(test_rx_frame_payload_is_the_over_the_air_bytes);
    RUN_TEST(test_lora_copy_rx_frame_gets_the_coding_rate_and_airtime_the_radio_noted);
    RUN_TEST(test_duplicate_copies_each_keep_their_own_coding_rate);
    RUN_TEST(test_copy_without_a_note_or_not_over_lora_stores_null_coding_rate_and_airtime);
    RUN_TEST(test_stale_or_used_note_is_not_taken);
    RUN_TEST(test_note_for_a_reused_pool_slot_replaces_the_dropped_copys);
    RUN_TEST(test_full_note_ring_evicts_the_oldest_note);
    RUN_TEST(test_frequency_error_is_stored_for_good_and_corrupt_frames);
    RUN_TEST(test_frequency_error_the_driver_lacks_is_stored_as_null);
    RUN_TEST(test_frame_rows_carry_the_rssi_sampled_while_they_arrived);
    RUN_TEST(test_frame_with_no_rssi_sample_in_its_airtime_stores_null);
    RUN_TEST(test_noise_samples_are_bucketed_and_the_open_bucket_written_at_shutdown);
    RUN_TEST(test_prune_removes_noise_outside_retention);
#endif
    exit(UNITY_END());
}

void loop() {}
