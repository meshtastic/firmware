/*
 * Native coverage for the StoreForwardPlusPlusModule archive path in
 * src/modules/Native/StoreForwardPlusPlus.cpp: the first automated test that runs SF++ module code.
 *
 * The module is normally only constructed by meshtasticd's module setup, which a test binary never
 * runs, and the native runner passes -s, which turns SF++ off. These cases therefore construct the
 * module directly against a throwaway sqlite store and drive its handlers.
 *
 * What is pinned:
 *   - a text message is ingested into channel_messages as its ciphertext and wire hashes, with no
 *     plaintext at rest;
 *   - runOnce() announces the tip of that stored chain, and a LINK_REQUEST for the first link reads
 *     the stored ciphertext back out;
 *   - an old Store & Forward CLIENT_HISTORY (portnum 65) is not claimed and gets no reply.
 *
 * The regression guarded: without this suite nothing executes the module at all, so a change that
 * made ingest, announce or read-back silently stop working would pass every other
 * native test.
 */

#include "configuration.h" // first: the portduino runner links setup()/loop()

#include "TestUtil.h"
#include "UptimeClock.h"
#include "gps/RTC.h"
#include "mesh/Channels.h"
#include "mesh/CryptoEngine.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "mesh/RadioInterface.h"
#include "mesh/Router.h"
#include "modules/Native/SfppClock.h"
#include "modules/Native/SfppInternal.h"
#include "modules/Native/StoreForwardPlusPlus.h"
#include "modules/RoutingModule.h"
#include "sfpp/SfppFrame.h"
#include "support/MockMeshService.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <iterator>
#include <memory>
#include <sqlite3.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unity.h>
#include <vector>

#if ARCH_PORTDUINO && !ARCH_PORTDUINO_WASM && !MESHTASTIC_EXCLUDE_SFPP

namespace
{
constexpr NodeNum LOCAL_NODE = 0x11112222;
constexpr NodeNum REMOTE_NODE = 0x33334444;
constexpr PacketId TEXT_ID = 0x01020304;
constexpr uint32_t LEGACY_RETENTION_S = 48 * 60 * 60;

// The stored auth_class values, by number so the schema is pinned independently of the C++ enum.
constexpr int kAuthVerified = 0;
constexpr int kAuthAead = 1;
constexpr int kAuthUnsigned = 2;
constexpr int kAuthTooLong = 3;

class TestNodeDB : public NodeDB
{
};

class TestRadio : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }

    uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) override
    {
        (void)totalPacketLen;
        (void)received;
        return 0;
    }
};

// Router::send is the seam every non-local SF++ packet crosses, so it is where replies are observed.
// Like a real interface it takes ownership rather than releasing the packet: MeshService::sendToMesh
// still reads it after sendLocal() to make the phone copy.
class CapturingRouter : public Router
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        sent.push_back(*p);
        owned.push_back(p);
        return ERRNO_OK;
    }

    std::vector<meshtastic_MeshPacket> sent;
    std::vector<meshtastic_MeshPacket *> owned;
};

class TestRoutingModule : public RoutingModule
{
  public:
    void sendAckNak(meshtastic_Routing_Error err, NodeNum to, PacketId idFrom, ChannelIndex chIndex, uint8_t hopLimit = 0,
                    bool ackWantsAck = false, const meshtastic_MeshPacket *relaySource = nullptr) override
    {
        (void)err;
        (void)to;
        (void)idFrom;
        (void)chIndex;
        (void)hopLimit;
        (void)ackWantsAck;
        (void)relaySource;
    }

  protected:
    bool wantPacket(const meshtastic_MeshPacket *p) override
    {
        (void)p;
        return false;
    }
};

// Exposes the protected handlers and supplies the encrypted copy MeshModule::callModules() would.
class TestSfppModule : public StoreForwardPlusPlusModule
{
  public:
    using StoreForwardPlusPlusModule::buildBucketSummary;
    using StoreForwardPlusPlusModule::handleReceived;
    using StoreForwardPlusPlusModule::handleReceivedProtobuf;
    using StoreForwardPlusPlusModule::runOnce;

    ProcessMessage ingest(const meshtastic_MeshPacket &mp, const meshtastic_MeshPacket *encrypted)
    {
        currentEncrypted = encrypted;
        ProcessMessage result = handleReceived(mp);
        currentEncrypted = nullptr;
        return result;
    }

    ProcessMessage dispatch(const meshtastic_MeshPacket &mp)
    {
        currentEncrypted = nullptr;
        return handleReceived(mp);
    }
};

TestNodeDB *testNodeDB;
CapturingRouter *testRouter;
MockMeshService *testService;
TestRoutingModule *testRoutingModule;
TestSfppModule *testSfpp;
std::string dbDir;

std::string dbFile()
{
    return dbDir + "/storeforwardpp.db";
}

meshtastic_MeshPacket makeText(NodeNum from, PacketId id, const char *text, uint32_t rxTime)
{
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = from;
    mp.to = NODENUM_BROADCAST;
    mp.id = id;
    mp.channel = 0;
    mp.rx_time = rxTime;
    mp.hop_limit = 3;
    mp.hop_start = 3;
    mp.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    size_t len = strlen(text);
    memcpy(mp.decoded.payload.bytes, text, len);
    mp.decoded.payload.size = len;
    return mp;
}

meshtastic_MeshPacket makeEncryptedCopy(const meshtastic_MeshPacket &mp)
{
    uint8_t plain[256];
    const size_t len = pb_encode_to_bytes(plain, sizeof(plain), &meshtastic_Data_msg, &mp.decoded);
    crypto->setKey(channels.getKey(0));
    crypto->encryptPacket(mp.from, mp.id, len, plain);

    meshtastic_MeshPacket enc = meshtastic_MeshPacket_init_zero;
    enc.from = mp.from;
    enc.to = mp.to;
    enc.id = mp.id;
    enc.channel = channels.getHash(0);
    enc.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    enc.encrypted.size = len;
    memcpy(enc.encrypted.bytes, plain, len);
    return enc;
}

// A second ciphertext of one text: the same Data plus a field this build does not know, as a relay
// that re-encoded an old frame leaves behind. It decrypts to the same message but a different hash.
meshtastic_MeshPacket makeEncryptedCopyWithUnknownField(const meshtastic_MeshPacket &mp, uint8_t value)
{
    uint8_t plain[256];
    size_t len = pb_encode_to_bytes(plain, sizeof(plain), &meshtastic_Data_msg, &mp.decoded);
    TEST_ASSERT_LESS_OR_EQUAL_UINT(sizeof(plain) - 3, len);
    plain[len++] = 0xA0; // field 100, varint
    plain[len++] = 0x06;
    plain[len++] = value;
    crypto->setKey(channels.getKey(0));
    crypto->encryptPacket(mp.from, mp.id, len, plain);

    meshtastic_MeshPacket enc = meshtastic_MeshPacket_init_zero;
    enc.from = mp.from;
    enc.to = mp.to;
    enc.id = mp.id;
    enc.channel = channels.getHash(0);
    enc.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    enc.encrypted.size = len;
    memcpy(enc.encrypted.bytes, plain, len);
    return enc;
}

meshtastic_MeshPacket makeEncryptedCopyCCM(const meshtastic_MeshPacket &mp)
{
    uint8_t plain[256];
    const size_t len = pb_encode_to_bytes(plain, sizeof(plain), &meshtastic_Data_msg, &mp.decoded);

    meshtastic_MeshPacket enc = meshtastic_MeshPacket_init_zero;
    enc.from = mp.from;
    enc.to = mp.to;
    enc.id = mp.id;
    enc.channel = channels.getHash(0);
    enc.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    TEST_ASSERT_TRUE(crypto->encryptPacketCCM(channels.getKey(0), mp.from, mp.to, mp.id, len, plain, enc.encrypted.bytes));
    enc.encrypted.size = len + CryptoEngine::AEAD_TAG_SIZE;
    return enc;
}

meshtastic_MeshPacket makeHistoryRequest(NodeNum from, NodeNum to, PacketId id, uint32_t windowMinutes, uint32_t cursor = 0)
{
    meshtastic_StoreAndForward request = meshtastic_StoreAndForward_init_zero;
    request.rr = meshtastic_StoreAndForward_RequestResponse_CLIENT_HISTORY;
    if (windowMinutes > 0 || cursor > 0) {
        request.which_variant = meshtastic_StoreAndForward_history_tag;
        request.variant.history.window = windowMinutes;
        request.variant.history.last_request = cursor;
    }

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = from;
    mp.to = to;
    mp.id = id;
    mp.channel = 0;
    mp.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_API;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_APP;
    mp.decoded.payload.size =
        pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes), &meshtastic_StoreAndForward_msg, &request);
    return mp;
}

// Pulls every MeshPacket the archive queued for its own attached phone.
std::vector<meshtastic_MeshPacket> drainPhoneQueue()
{
    std::vector<meshtastic_MeshPacket> out;
    while (meshtastic_MeshPacket *p = testService->getForPhone()) {
        out.push_back(*p);
        testService->releaseToPool(p);
    }
    return out;
}

const meshtastic_MeshPacket *findPort(const std::vector<meshtastic_MeshPacket> &packets, meshtastic_PortNum port)
{
    for (const auto &p : packets) {
        if (p.which_payload_variant == meshtastic_MeshPacket_decoded_tag && p.decoded.portnum == port)
            return &p;
    }
    return nullptr;
}

bool decodeSfpp(const meshtastic_MeshPacket &p, meshtastic_StoreForwardPlusPlus &out)
{
    return p.which_payload_variant == meshtastic_MeshPacket_decoded_tag &&
           pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, &meshtastic_StoreForwardPlusPlus_msg, &out);
}

struct StoredRow {
    std::vector<uint8_t> root;
    std::vector<uint8_t> encrypted;
    std::vector<uint8_t> messageHash;
    uint32_t rxTime = 0;
    uint64_t shortId = 0;
    uint64_t checksum = 0;
    uint32_t bucket = 0;
    uint8_t timeBasis = 0;
    uint32_t bootId = 0;
    uint32_t ageMargin = 0;
};

bool readStoredRow(PacketId id, StoredRow &row)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return false;
    }

    sqlite3_stmt *stmt = nullptr;
    bool found = false;
    if (sqlite3_prepare_v2(db,
                           "select root_hash, encrypted_bytes, rx_time, message_hash, short_id, checksum, bucket, "
                           "time_basis, boot_id, age_margin from channel_messages where packet_id=? limit 1;",
                           -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, id);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const uint8_t *root = (const uint8_t *)sqlite3_column_blob(stmt, 0);
            int rootLen = sqlite3_column_bytes(stmt, 0);
            row.root.assign(root, root + rootLen);
            const uint8_t *enc = (const uint8_t *)sqlite3_column_blob(stmt, 1);
            int encLen = sqlite3_column_bytes(stmt, 1);
            row.encrypted.assign(enc, enc + encLen);
            row.rxTime = (uint32_t)sqlite3_column_int64(stmt, 2);
            const uint8_t *hash = (const uint8_t *)sqlite3_column_blob(stmt, 3);
            int hashLen = sqlite3_column_bytes(stmt, 3);
            row.messageHash.assign(hash, hash + hashLen);
            row.shortId = (uint64_t)sqlite3_column_int64(stmt, 4);
            row.checksum = (uint64_t)sqlite3_column_int64(stmt, 5);
            row.bucket = (uint32_t)sqlite3_column_int64(stmt, 6);
            row.timeBasis = (uint8_t)sqlite3_column_int(stmt, 7);
            row.bootId = (uint32_t)sqlite3_column_int64(stmt, 8);
            row.ageMargin = (uint32_t)sqlite3_column_int64(stmt, 9);
            found = true;
        }
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return found;
}

// True when the table carries a column of this name.
bool tableHasColumn(const char *table, const char *column)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return true;
    }
    sqlite3_stmt *stmt = nullptr;
    bool found = false;
    const std::string sql = std::string("PRAGMA table_info(") + table + ");";
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *name = (const char *)sqlite3_column_text(stmt, 1);
            if (name && strcmp(name, column) == 0) {
                found = true;
                break;
            }
        }
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return found;
}

// True when any stored field of the row contains the given text.
bool storedRowHoldsText(PacketId id, const std::string &text)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return true;
    }
    sqlite3_stmt *stmt = nullptr;
    bool holds = false;
    if (sqlite3_prepare_v2(db, "select * from channel_messages where packet_id=? limit 1;", -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, id);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const int columns = sqlite3_column_count(stmt);
            for (int i = 0; i < columns && !holds; i++) {
                const unsigned char *value = sqlite3_column_text(stmt, i);
                const int length = sqlite3_column_bytes(stmt, i);
                if (value && length > 0)
                    holds = std::string((const char *)value, (size_t)length).find(text) != std::string::npos;
            }
        }
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return holds;
}

uint32_t storedBucket(PacketId id)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return 0;
    }
    sqlite3_stmt *stmt = nullptr;
    uint32_t bucket = 0;
    if (sqlite3_prepare_v2(db, "select bucket from channel_messages where packet_id=? limit 1;", -1, &stmt, nullptr) ==
        SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, id);
        if (sqlite3_step(stmt) == SQLITE_ROW)
            bucket = (uint32_t)sqlite3_column_int64(stmt, 0);
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return bucket;
}

// The auth_class the row for this packet was stored with, or -1 when there is no row or column.
int storedAuthClass(PacketId id)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return -1;
    }
    sqlite3_stmt *stmt = nullptr;
    int authClass = -1;
    if (sqlite3_prepare_v2(db, "select auth_class from channel_messages where packet_id=? limit 1;", -1, &stmt, nullptr) ==
        SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, id);
        if (sqlite3_step(stmt) == SQLITE_ROW)
            authClass = sqlite3_column_int(stmt, 0);
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return authClass;
}

std::vector<uint8_t> mappingRoot();

uint32_t storedRowCount(PacketId id)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return 0;
    }
    sqlite3_stmt *stmt = nullptr;
    uint32_t count = 0;
    if (sqlite3_prepare_v2(db, "select count(*) from channel_messages where packet_id=?;", -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, id);
        if (sqlite3_step(stmt) == SQLITE_ROW)
            count = (uint32_t)sqlite3_column_int64(stmt, 0);
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return count;
}

uint32_t storedRowCountInBucket(PacketId id, uint32_t bucket)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return 0;
    }
    sqlite3_stmt *stmt = nullptr;
    uint32_t count = 0;
    if (sqlite3_prepare_v2(db, "select count(*) from channel_messages where packet_id=? and bucket=?;", -1, &stmt, nullptr) ==
        SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, id);
        sqlite3_bind_int64(stmt, 2, bucket);
        if (sqlite3_step(stmt) == SQLITE_ROW)
            count = (uint32_t)sqlite3_column_int64(stmt, 0);
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return count;
}

uint32_t storedScratchRowCount(PacketId id)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return 0;
    }
    sqlite3_stmt *stmt = nullptr;
    uint32_t count = 0;
    if (sqlite3_prepare_v2(db, "select count(*) from local_messages where packet_id=?;", -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, id);
        if (sqlite3_step(stmt) == SQLITE_ROW)
            count = (uint32_t)sqlite3_column_int64(stmt, 0);
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return count;
}

bool readScratchEncrypted(PacketId id, std::vector<uint8_t> &out)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return false;
    }
    sqlite3_stmt *stmt = nullptr;
    bool found = false;
    if (sqlite3_prepare_v2(db, "select encrypted_bytes from local_messages where packet_id=? limit 1;", -1, &stmt, nullptr) ==
        SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, id);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const uint8_t *enc = (const uint8_t *)sqlite3_column_blob(stmt, 0);
            const int len = sqlite3_column_bytes(stmt, 0);
            out.assign(enc, enc + len);
            found = true;
        }
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return found;
}

void insertScratchRow(uint32_t to, uint32_t from, PacketId id, const uint8_t *cipher, size_t len, const uint8_t *hash)
{
    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());
    sqlite3 *db = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(dbFile().c_str(), &db));
    sqlite3_stmt *stmt = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(db,
                                                        "insert into local_messages (destination, sender, packet_id, root_hash, "
                                                        "encrypted_bytes, message_hash, rx_time) values (?, ?, ?, ?, ?, ?, ?);",
                                                        -1, &stmt, nullptr));
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)to);
    sqlite3_bind_int64(stmt, 2, (sqlite3_int64)from);
    sqlite3_bind_int64(stmt, 3, (sqlite3_int64)id);
    sqlite3_bind_blob(stmt, 4, root.data(), SFPP_HASH_SIZE, NULL);
    sqlite3_bind_blob(stmt, 5, cipher, (int)len, NULL);
    sqlite3_bind_blob(stmt, 6, hash, SFPP_HASH_SIZE, NULL);
    sqlite3_bind_int64(stmt, 7, getValidTime(RTCQualityNTP, true));
    TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(stmt));
    sqlite3_finalize(stmt);
    sqlite3_close(db);
}

void insertRawCanonRow(PacketId id, const uint8_t *hash)
{
    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());
    uint8_t cipher[2] = {0x5A, 0x5A};
    sqlite3 *db = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(dbFile().c_str(), &db));
    sqlite3_stmt *stmt = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                          sqlite3_prepare_v2(db,
                                             "insert into channel_messages (destination, sender, packet_id, rx_time, root_hash, "
                                             "encrypted_bytes, message_hash, short_id, checksum, bucket) "
                                             "values (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
                                             -1, &stmt, nullptr));
    sqlite3_bind_int64(stmt, 1, NODENUM_BROADCAST);
    sqlite3_bind_int64(stmt, 2, REMOTE_NODE);
    sqlite3_bind_int64(stmt, 3, id);
    sqlite3_bind_int64(stmt, 4, getValidTime(RTCQualityNTP, true));
    sqlite3_bind_blob(stmt, 5, root.data(), SFPP_HASH_SIZE, NULL);
    sqlite3_bind_blob(stmt, 6, cipher, sizeof(cipher), NULL);
    sqlite3_bind_blob(stmt, 7, hash, SFPP_HASH_SIZE, NULL);
    sqlite3_bind_int64(stmt, 8, (sqlite3_int64)sfppsr::shortId(hash, SFPP_HASH_SIZE));
    sqlite3_bind_int64(stmt, 9, (sqlite3_int64)sfppsr::checksumContribution(hash, SFPP_HASH_SIZE));
    sqlite3_bind_int(stmt, 10, (int)sfppsr::contentBucket(hash, SFPP_HASH_SIZE));
    TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(stmt));
    sqlite3_finalize(stmt);
    sqlite3_close(db);
}

void setStoredRxTime(PacketId id, uint32_t rxTime)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return;
    }
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "update channel_messages set rx_time=? where packet_id=?;", -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, rxTime);
        sqlite3_bind_int64(stmt, 2, id);
        sqlite3_step(stmt);
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
}

void setStoredMargin(PacketId id, uint32_t margin)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return;
    }
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "update channel_messages set age_margin=? where packet_id=?;", -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, margin);
        sqlite3_bind_int64(stmt, 2, id);
        sqlite3_step(stmt);
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
}

// Rewrites a row's authentication class and state, as recovery would.
void setStoredAuth(PacketId id, uint8_t authClass, uint8_t authState)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return;
    }
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "update channel_messages set auth_class=?, auth_state=? where packet_id=?;", -1, &stmt, nullptr) ==
        SQLITE_OK) {
        sqlite3_bind_int(stmt, 1, authClass);
        sqlite3_bind_int(stmt, 2, authState);
        sqlite3_bind_int64(stmt, 3, id);
        sqlite3_step(stmt);
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
}

void updateStoredEncrypted(PacketId id, const uint8_t *data, size_t len)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return;
    }
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "update channel_messages set encrypted_bytes=? where packet_id=?;", -1, &stmt, nullptr) ==
        SQLITE_OK) {
        sqlite3_bind_blob(stmt, 1, data, (int)len, NULL);
        sqlite3_bind_int64(stmt, 2, id);
        sqlite3_step(stmt);
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
}

bool ingestOneText(const char *text)
{
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, TEXT_ID, text, getValidTime(RTCQualityNTP, true));
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    return testSfpp->ingest(mp, &enc) == ProcessMessage::CONTINUE;
}

bool ingestNumberedTexts(uint32_t count)
{
    const uint32_t now = getValidTime(RTCQualityNTP, true);
    for (uint32_t i = 0; i < count; i++) {
        meshtastic_MeshPacket mp = makeText(REMOTE_NODE, TEXT_ID + i, "paged text", now - (count - i));
        meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
        if (testSfpp->ingest(mp, &enc) != ProcessMessage::CONTINUE)
            return false;
    }
    return true;
}

// The root this store maps the primary channel to, or empty when it has no mapping yet.
std::vector<uint8_t> mappingRoot()
{
    std::vector<uint8_t> out;
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return out;
    }
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "select root_hash from mappings limit 1;", -1, &stmt, nullptr) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW) {
        const uint8_t *root = (const uint8_t *)sqlite3_column_blob(stmt, 0);
        const int len = sqlite3_column_bytes(stmt, 0);
        if (root && len == (int)SFPP_HASH_SIZE)
            out.assign(root, root + SFPP_HASH_SIZE);
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return out;
}

std::vector<std::vector<uint8_t>> mappingRoots()
{
    std::vector<std::vector<uint8_t>> out;
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return out;
    }
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "select root_hash from mappings order by rowid;", -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const uint8_t *root = (const uint8_t *)sqlite3_column_blob(stmt, 0);
            const int len = sqlite3_column_bytes(stmt, 0);
            if (root && len == (int)SFPP_HASH_SIZE)
                out.emplace_back(root, root + SFPP_HASH_SIZE);
        }
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return out;
}

bool writeMappingRoot(const uint8_t *root)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbFile().c_str(), &db) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return false;
    }
    // A store built by the old rule has only the stale channel mapping, so drop the new one first.
    sqlite3_exec(db, "delete from mappings;", nullptr, nullptr, nullptr);
    sqlite3_stmt *stmt = nullptr;
    bool ok = false;
    if (sqlite3_prepare_v2(db, "insert into mappings (chain_type, identifier, root_hash) values(0, ?, ?);", -1, &stmt, nullptr) ==
        SQLITE_OK) {
        sqlite3_bind_int(stmt, 1, channels.getHash(0));
        sqlite3_bind_blob(stmt, 2, root, SFPP_HASH_SIZE, NULL);
        ok = sqlite3_step(stmt) == SQLITE_DONE;
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

// A fresh empty store for the channel, run once with the given node identity and clock, returning the
// root it mapped. Used to show the root depends on neither.
std::vector<uint8_t> freshDerivedRoot(NodeNum node, uint32_t nowMs)
{
    delete testSfpp;
    testSfpp = nullptr;
    std::remove(dbFile().c_str());
    std::remove((dbFile() + "-journal").c_str());

    myNodeInfo.my_node_num = node;
    Time::setTestMillis(nowMs);
    portduino_config.sfpp_repair = SFPP_REPAIR_ENUM;
    testSfpp = new TestSfppModule();
    testSfpp->runOnce();
    return mappingRoot();
}

void setTestClock(RTCQuality quality, uint32_t epoch, uint32_t uptimeSecs)
{
    Time::setTestMillis(uptimeSecs * 1000);
    resetRTCStateForTests();
    if (quality == RTCQualityNone) {
        setBootRelativeTimeForUnitTest(uptimeSecs);
    } else {
        struct timeval tv;
        tv.tv_sec = epoch;
        tv.tv_usec = 0;
        perhapsSetRTC(quality, &tv);
    }
}

bool loadSfppYaml(const std::string &body)
{
    char path[] = "/tmp/meshtastic-sfpp-archive-XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0)
        return false;
    const ssize_t written = write(fd, body.data(), body.size());
    close(fd);
    const bool loaded = written == (ssize_t)body.size() && loadConfig(path);
    unlink(path);
    return loaded;
}

// The row cap is owner config; setting it through YAML keeps the store tests independent of the struct.
void setRowCap(uint32_t cap)
{
    char body[512];
    snprintf(body, sizeof(body), "StoreAndForward:\n  Enabled: true\n  DBPath: %s/\n  MaxRows: %u\n", dbDir.c_str(), cap);
    TEST_ASSERT_TRUE(loadSfppYaml(body));
}

void recreateModule()
{
    delete testSfpp;
    testSfpp = new TestSfppModule();
}

// A restart into an empty store: the same clock, a new database file.
void clearArchiveAndRecreate()
{
    delete testSfpp;
    testSfpp = nullptr;
    std::remove(dbFile().c_str());
    std::remove((dbFile() + "-journal").c_str());
    testSfpp = new TestSfppModule();
}

void setPrimaryChannel(const char *name, const uint8_t *psk, size_t pskLen)
{
    meshtastic_Channel &channel = channelFile.channels[0];
    memset(channel.settings.name, 0, sizeof(channel.settings.name));
    strncpy(channel.settings.name, name, sizeof(channel.settings.name) - 1);
    channel.settings.psk.size = pskLen;
    if (pskLen > 0)
        memcpy(channel.settings.psk.bytes, psk, pskLen);
    channels.onConfigChanged();
}

} // namespace

void setUp(void)
{
    config = meshtastic_LocalConfig_init_zero;
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    channelFile = meshtastic_ChannelFile_init_zero;
    owner = meshtastic_User_init_zero;

    testNodeDB = new TestNodeDB();
    nodeDB = testNodeDB;
    myNodeInfo.my_node_num = LOCAL_NODE;

    channels.initDefaults();
    channels.onConfigChanged();

    testService = new MockMeshService();
    service = testService;

    testRouter = new CapturingRouter();
    testRouter->addInterface(std::unique_ptr<RadioInterface>(new TestRadio()));
    router = testRouter;

    testRoutingModule = new TestRoutingModule();
    routingModule = testRoutingModule;

    char tmpl[] = "/tmp/meshtastic-sfpp-XXXXXX";
    char *dir = mkdtemp(tmpl);
    dbDir = dir ? dir : "/tmp";
    portduino_config.sfpp_db_path = dbDir + "/";
    portduino_config.sfpp_enabled = true;
    portduino_config.sfpp_hops = 3;
    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_NO;
    portduino_config.sfpp_channel_stats = false;
    portduino_config.sfpp_retention_hours = 48;
    portduino_config.sfpp_window_hours = 24;

    testSfpp = new TestSfppModule();
}

void tearDown(void)
{
    delete testSfpp;
    testSfpp = nullptr;

    if (!dbDir.empty() && dbDir != "/tmp") {
        std::remove(dbFile().c_str());
        std::remove((dbFile() + "-journal").c_str());
        rmdir(dbDir.c_str());
    }

    delete testRoutingModule;
    testRoutingModule = nullptr;
    routingModule = nullptr;

    // Broadcast sends are copied to the phone queue; both pools must be drained before teardown.
    drainPhoneQueue();
    while (meshtastic_QueueStatus *q = testService->getQueueStatusForPhone())
        testService->releaseQueueStatusToPool(q);
    for (meshtastic_MeshPacket *p : testRouter->owned)
        packetPool.release(p);
    testRouter->owned.clear();

    delete testRouter;
    testRouter = nullptr;
    router = nullptr;

    delete testService;
    testService = nullptr;
    service = nullptr;

    delete testNodeDB;
    testNodeDB = nullptr;
    nodeDB = nullptr;
}

// --- Archive store, announce and read-back ---

// Proves handleReceived() ingests a broadcast text into channel_messages as the ciphertext and the
// hashes LINK_PROVIDE/ADVERT depend on, and that the decrypted text is never written to the store.
void test_ingestStoresTextWithoutPlaintext()
{
    const std::string text = "hello archive";
    TEST_ASSERT_TRUE(ingestOneText(text.c_str()));

    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, row.root.size());
    TEST_ASSERT_TRUE(row.shortId != 0);
    TEST_ASSERT_TRUE(row.encrypted.size() > 0);
    TEST_ASSERT_TRUE(row.messageHash.size() > 0);

    TEST_ASSERT_FALSE(tableHasColumn("channel_messages", "payload"));
    TEST_ASSERT_FALSE(tableHasColumn("local_messages", "payload"));
    TEST_ASSERT_FALSE(tableHasColumn("direct_messages", "payload"));
    TEST_ASSERT_FALSE(storedRowHoldsText(TEXT_ID, text));
}

// A text the router verified carries the router's own flag into the store: that flag, not any
// inbound signature field, is the capture-time evidence.
void test_liveCaptureMarksVerifiedText()
{
    const uint32_t now = getValidTime(RTCQualityNTP, true);
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, TEXT_ID, "verified live", now);
    mp.xeddsa_signed = true;
    mp.decoded.xeddsa_signature.size = XEDDSA_SIGNATURE_SIZE;
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);

    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &enc));
    TEST_ASSERT_EQUAL_INT(kAuthVerified, storedAuthClass(TEXT_ID));
}

// A short non-AEAD text with no verified signature is unsigned, not too long.
void test_liveCaptureMarksUnsignedText()
{
    TEST_ASSERT_TRUE(ingestOneText("unsigned live"));
    TEST_ASSERT_EQUAL_INT(kAuthUnsigned, storedAuthClass(TEXT_ID));
}

// A non-AEAD Data that cannot fit a 64-byte signature is too_long: no sender could have signed it.
void test_liveCaptureMarksTooLongText()
{
    const std::string text(200, 'x');
    const uint32_t now = getValidTime(RTCQualityNTP, true);
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, TEXT_ID, text.c_str(), now);
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);

    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &enc));
    TEST_ASSERT_EQUAL_INT(kAuthTooLong, storedAuthClass(TEXT_ID));
}

// An AES-CCM channel's tag authenticates the text whatever its length, so an overlong Data is aead,
// not too_long.
void test_liveAeadOverlongTextIsAeadNotTooLong()
{
    channelFile.channels[0].settings.use_aead = true;
    channels.onConfigChanged();
    TEST_ASSERT_TRUE(channels.isAEADEnabled(0));

    const std::string text(200, 'a');
    const uint32_t now = getValidTime(RTCQualityNTP, true);
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, TEXT_ID, text.c_str(), now);
    meshtastic_MeshPacket enc = makeEncryptedCopyCCM(mp);

    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &enc));
    TEST_ASSERT_EQUAL_INT(kAuthAead, storedAuthClass(TEXT_ID));
}

// Every archive stores the channel texts it hears directly, with no writer role to opt into.
void test_text_is_canonical_without_stratum0()
{
    TEST_ASSERT_TRUE(ingestOneText("canonical without a flag"));

    TEST_ASSERT_EQUAL_UINT32(1, storedRowCount(TEXT_ID));
    TEST_ASSERT_EQUAL_UINT32(0, storedScratchRowCount(TEXT_ID));
    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_TRUE(row.encrypted.size() > 0);
}

// The emitted config and the shipped config name no writer role.
void test_default_config_has_no_stratum0()
{
    portduino_config.sfpp_enabled = true;
    TEST_ASSERT_EQUAL(std::string::npos, portduino_config.emit_yaml().find("Stratum0"));

    std::ifstream config("bin/config-dist.yaml");
    TEST_ASSERT_TRUE(config.good());
    const std::string text((std::istreambuf_iterator<char>(config)), std::istreambuf_iterator<char>());
    TEST_ASSERT_EQUAL(std::string::npos, text.find("Stratum0"));
}

// One message heard as two ciphertexts is one object; the sender's copy replaces a relay's copy.
void test_archive_keeps_one_object_for_two_ciphertexts()
{
    const PacketId id = TEXT_ID + 0x200;
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, id, "one message, two copies", getValidTime(RTCQualityNTP, true));

    mp.relay_node = 0x5b;
    meshtastic_MeshPacket relay = makeEncryptedCopy(mp);
    relay.encrypted.bytes[0] ^= 0xFF;
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &relay));
    TEST_ASSERT_EQUAL_UINT32(1, storedRowCount(id));

    mp.relay_node = nodeDB->getLastByteOfNodeNum(REMOTE_NODE);
    meshtastic_MeshPacket sender = makeEncryptedCopy(mp);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &sender));

    TEST_ASSERT_EQUAL_UINT32(1, storedRowCount(id));
    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(id, row));
    TEST_ASSERT_EQUAL_UINT(sender.encrypted.size, row.encrypted.size());
    TEST_ASSERT_EQUAL_MEMORY(sender.encrypted.bytes, row.encrypted.data(), row.encrypted.size());
}

// Replacing the hash moves the row out of the relay's content bucket into the sender's.
void test_sender_copy_moves_the_content_bucket()
{
    const PacketId id = TEXT_ID + 0x201;
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, id, "bucket move", getValidTime(RTCQualityNTP, true));

    meshtastic_MeshPacket sender = makeEncryptedCopy(mp);
    uint8_t senderHash[SFPP_HASH_SIZE];
    sfppframe::messageHash(sender.encrypted.bytes, sender.encrypted.size, mp.to, mp.from, id, senderHash);
    const uint32_t senderBucket = sfppsr::contentBucket(senderHash, SFPP_HASH_SIZE);

    meshtastic_MeshPacket relay = makeEncryptedCopy(mp);
    uint32_t relayBucket = senderBucket;
    uint8_t relayHash[SFPP_HASH_SIZE];
    for (uint16_t i = 0; i < 256 && relayBucket == senderBucket; i++) {
        relay = makeEncryptedCopy(mp);
        relay.encrypted.bytes[1] ^= (uint8_t)i;
        sfppframe::messageHash(relay.encrypted.bytes, relay.encrypted.size, mp.to, mp.from, id, relayHash);
        relayBucket = sfppsr::contentBucket(relayHash, SFPP_HASH_SIZE);
    }
    TEST_ASSERT_NOT_EQUAL_UINT32(senderBucket, relayBucket);

    mp.relay_node = 0x5b;
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &relay));
    TEST_ASSERT_EQUAL_UINT32(relayBucket, storedBucket(id));

    mp.relay_node = nodeDB->getLastByteOfNodeNum(REMOTE_NODE);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &sender));

    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(id, row));
    TEST_ASSERT_EQUAL_UINT32(senderBucket, row.bucket);
    TEST_ASSERT_EQUAL_MEMORY(sender.encrypted.bytes, row.encrypted.data(), row.encrypted.size());
    TEST_ASSERT_EQUAL_UINT32(0, storedRowCountInBucket(id, relayBucket));
}

// A relay's later copy never displaces the sender's copy.
void test_relay_copy_does_not_replace_the_sender_copy()
{
    const PacketId id = TEXT_ID + 0x202;
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, id, "sender first", getValidTime(RTCQualityNTP, true));

    mp.relay_node = nodeDB->getLastByteOfNodeNum(REMOTE_NODE);
    meshtastic_MeshPacket sender = makeEncryptedCopy(mp);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &sender));

    mp.relay_node = 0x5b;
    meshtastic_MeshPacket relay = makeEncryptedCopy(mp);
    relay.encrypted.bytes[0] ^= 0xAA;
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &relay));

    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(id, row));
    TEST_ASSERT_EQUAL_UINT32(1, storedRowCount(id));
    TEST_ASSERT_EQUAL_MEMORY(sender.encrypted.bytes, row.encrypted.data(), row.encrypted.size());
}

// Guards the base's isInDB path; not a RED parent test for the identity change.
void test_identity_collision_never_adds_a_second_row()
{
    const PacketId id = TEXT_ID + 0x203;
    const PacketId other = TEXT_ID + 0x204;
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, id, "collision", getValidTime(RTCQualityNTP, true));

    mp.relay_node = 0x5b;
    meshtastic_MeshPacket relay = makeEncryptedCopy(mp);
    relay.encrypted.bytes[0] ^= 0x11;
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &relay));
    StoredRow relayRow;
    TEST_ASSERT_TRUE(readStoredRow(id, relayRow));
    const uint32_t relayTime = relayRow.rxTime;

    mp.relay_node = nodeDB->getLastByteOfNodeNum(REMOTE_NODE);
    meshtastic_MeshPacket sender = makeEncryptedCopy(mp);
    uint8_t senderHash[SFPP_HASH_SIZE];
    sfppframe::messageHash(sender.encrypted.bytes, sender.encrypted.size, mp.to, mp.from, id, senderHash);
    insertRawCanonRow(other, senderHash);

    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &sender));
    TEST_ASSERT_EQUAL_UINT32(1, storedRowCount(id));
    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(id, row));
    TEST_ASSERT_EQUAL_MEMORY(relay.encrypted.bytes, row.encrypted.data(), row.encrypted.size());
    TEST_ASSERT_EQUAL_UINT32(relayTime, row.rxTime);
    TEST_ASSERT_EQUAL_UINT32(1, storedRowCount(other));
}

// A recovered item frame for the same identity does not add a second row.
void test_recovered_item_with_the_same_identity_is_one_object()
{
    const PacketId id = TEXT_ID + 0x205;
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, id, "recovered copy", getValidTime(RTCQualityNTP, true));

    mp.relay_node = 0x5b;
    meshtastic_MeshPacket relay = makeEncryptedCopy(mp);
    relay.encrypted.bytes[0] ^= 0x22;
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &relay));
    TEST_ASSERT_EQUAL_UINT32(1, storedRowCount(id));

    meshtastic_MeshPacket sender = makeEncryptedCopy(mp);
    std::vector<meshtastic_StoreForwardPlusPlus> frames;
    TEST_ASSERT_TRUE(sfppframe::split(sender.encrypted.bytes, sender.encrypted.size, mp.to, mp.from, id, 0, false, frames));
    for (const auto &frame : frames) {
        meshtastic_MeshPacket item = meshtastic_MeshPacket_init_zero;
        item.from = REMOTE_NODE;
        item.to = LOCAL_NODE;
        item.id = 0x70000000 + id;
        item.channel = 0;
        item.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
        item.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        item.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
        item.decoded.payload.size = pb_encode_to_bytes(item.decoded.payload.bytes, sizeof(item.decoded.payload.bytes),
                                                       &meshtastic_StoreForwardPlusPlus_msg, &frame);
        meshtastic_MeshPacket enc = meshtastic_MeshPacket_init_zero;
        enc.id = item.id;
        TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(item, &enc));
    }

    TEST_ASSERT_EQUAL_UINT32(1, storedRowCount(id));
    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(id, row));
    TEST_ASSERT_EQUAL_MEMORY(relay.encrypted.bytes, row.encrypted.data(), row.encrypted.size());
}

// Every heard text is canonical: one row, and the sender's copy replaces a relay's.
void test_live_text_keeps_one_object_for_two_ciphertexts()
{
    const PacketId id = TEXT_ID + 0x206;
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, id, "canonical identity", getValidTime(RTCQualityNTP, true));

    mp.relay_node = 0x5b;
    meshtastic_MeshPacket relay = makeEncryptedCopy(mp);
    relay.encrypted.bytes[0] ^= 0x33;
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &relay));
    TEST_ASSERT_EQUAL_UINT32(1, storedRowCount(id));
    TEST_ASSERT_EQUAL_UINT32(0, storedScratchRowCount(id));

    mp.relay_node = nodeDB->getLastByteOfNodeNum(REMOTE_NODE);
    meshtastic_MeshPacket sender = makeEncryptedCopy(mp);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &sender));

    TEST_ASSERT_EQUAL_UINT32(1, storedRowCount(id));
    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(id, row));
    TEST_ASSERT_EQUAL_UINT(sender.encrypted.size, row.encrypted.size());
    TEST_ASSERT_EQUAL_MEMORY(sender.encrypted.bytes, row.encrypted.data(), row.encrypted.size());
}

// One text heard as two ciphertexts (an old relay's re-encoding lost an unknown field) is one
// message whichever copy arrives first; the lower hash is the canonical copy either way.
void test_one_text_under_two_ciphertexts_is_one_canonical_row()
{
    constexpr uint32_t EPOCH = 1800000000;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    const PacketId id = TEXT_ID + 0x220;
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, id, "one text, two ciphertexts", getValidTime(RTCQualityNTP, true));
    meshtastic_MeshPacket stripped = makeEncryptedCopy(mp);
    uint8_t strippedHash[SFPP_HASH_SIZE];
    sfppframe::messageHash(stripped.encrypted.bytes, stripped.encrypted.size, mp.to, mp.from, id, strippedHash);

    // Make the relay-stripped copy the second hash the canonical rule sees as well as hears, so the
    // old first-copy rule cannot pass by accident.
    meshtastic_MeshPacket reencoded = makeEncryptedCopyWithUnknownField(mp, 0);
    uint8_t reencodedHash[SFPP_HASH_SIZE];
    for (uint16_t value = 0; value < 256; value++) {
        reencoded = makeEncryptedCopyWithUnknownField(mp, (uint8_t)value);
        sfppframe::messageHash(reencoded.encrypted.bytes, reencoded.encrypted.size, mp.to, mp.from, id, reencodedHash);
        if (memcmp(reencodedHash, strippedHash, SFPP_HASH_SIZE) < 0)
            break;
    }
    TEST_ASSERT_TRUE(memcmp(reencodedHash, strippedHash, SFPP_HASH_SIZE) < 0);
    const meshtastic_MeshPacket &canonical = reencoded;
    const uint8_t *canonicalHash = reencodedHash;

    clearArchiveAndRecreate();
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &stripped));
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &reencoded));
    TEST_ASSERT_EQUAL_UINT32(1, storedRowCount(id));
    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(id, row));
    TEST_ASSERT_EQUAL_UINT(canonical.encrypted.size, row.encrypted.size());
    TEST_ASSERT_EQUAL_MEMORY(canonical.encrypted.bytes, row.encrypted.data(), row.encrypted.size());
    TEST_ASSERT_EQUAL_MEMORY(canonicalHash, row.messageHash.data(), SFPP_HASH_SIZE);

    clearArchiveAndRecreate();
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &reencoded));
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &stripped));
    TEST_ASSERT_EQUAL_UINT32(1, storedRowCount(id));
    TEST_ASSERT_TRUE(readStoredRow(id, row));
    TEST_ASSERT_EQUAL_UINT(canonical.encrypted.size, row.encrypted.size());
    TEST_ASSERT_EQUAL_MEMORY(canonical.encrypted.bytes, row.encrypted.data(), row.encrypted.size());
    TEST_ASSERT_EQUAL_MEMORY(canonicalHash, row.messageHash.data(), SFPP_HASH_SIZE);
}

// Two archives that each heard a different ciphertext converge on the same canonical row and the
// same summary after one exchange of copies.
void test_archives_that_heard_different_copies_converge()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t WINDOW_S = 24 * 60 * 60;
    constexpr uint32_t MARGIN_S = 300;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    const PacketId id = TEXT_ID + 0x221;
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, id, "one message, two archives", getValidTime(RTCQualityNTP, true) - 1000);
    meshtastic_MeshPacket stripped = makeEncryptedCopy(mp);
    meshtastic_MeshPacket reencoded = makeEncryptedCopyWithUnknownField(mp, 9);

    uint8_t strippedHash[SFPP_HASH_SIZE];
    uint8_t reencodedHash[SFPP_HASH_SIZE];
    sfppframe::messageHash(stripped.encrypted.bytes, stripped.encrypted.size, mp.to, mp.from, id, strippedHash);
    sfppframe::messageHash(reencoded.encrypted.bytes, reencoded.encrypted.size, mp.to, mp.from, id, reencodedHash);
    const bool strippedWins = memcmp(strippedHash, reencodedHash, SFPP_HASH_SIZE) < 0;
    const meshtastic_MeshPacket &lower = strippedWins ? stripped : reencoded;
    const meshtastic_MeshPacket &higher = strippedWins ? reencoded : stripped;
    const uint8_t *lowerHash = strippedWins ? strippedHash : reencodedHash;
    const uint8_t *higherHash = strippedWins ? reencodedHash : strippedHash;

    clearArchiveAndRecreate();
    std::string dirB = dbDir + "-b";
    TEST_ASSERT_EQUAL_INT(0, mkdir(dirB.c_str(), 0700));
    const std::string savedPath = portduino_config.sfpp_db_path;
    portduino_config.sfpp_db_path = dirB + "/";
    TestSfppModule *archiveB = new TestSfppModule();
    portduino_config.sfpp_db_path = savedPath;

    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &lower));
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, archiveB->ingest(mp, &higher));

    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());
    sfppsr::BucketSummary beforeA(8);
    sfppsr::BucketSummary beforeB(8);
    TEST_ASSERT_TRUE(testSfpp->testStore().buildWindowSummary(root.data(), root.size(), 8, WINDOW_S, MARGIN_S, beforeA));
    TEST_ASSERT_TRUE(archiveB->testStore().buildWindowSummary(root.data(), root.size(), 8, WINDOW_S, MARGIN_S, beforeB));
    TEST_ASSERT_TRUE(beforeA.count() != beforeB.count() || beforeA.checksum() != beforeB.checksum());

    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &higher));
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, archiveB->ingest(mp, &lower));

    sfppsr::BucketSummary afterA(8);
    sfppsr::BucketSummary afterB(8);
    TEST_ASSERT_TRUE(testSfpp->testStore().buildWindowSummary(root.data(), root.size(), 8, WINDOW_S, MARGIN_S, afterA));
    TEST_ASSERT_TRUE(archiveB->testStore().buildWindowSummary(root.data(), root.size(), 8, WINDOW_S, MARGIN_S, afterB));
    TEST_ASSERT_EQUAL_UINT32(afterA.count(), afterB.count());
    TEST_ASSERT_EQUAL_UINT64(afterA.checksum(), afterB.checksum());
    TEST_ASSERT_TRUE(testSfpp->testStore().isInDB(lowerHash, SFPP_HASH_SIZE));
    TEST_ASSERT_TRUE(archiveB->testStore().isInDB(lowerHash, SFPP_HASH_SIZE));
    TEST_ASSERT_FALSE(testSfpp->testStore().isInDB(higherHash, SFPP_HASH_SIZE));
    TEST_ASSERT_FALSE(archiveB->testStore().isInDB(higherHash, SFPP_HASH_SIZE));

    delete archiveB;
    std::remove((dirB + "/storeforwardpp.db").c_str());
    std::remove((dirB + "/storeforwardpp.db-journal").c_str());
    rmdir(dirB.c_str());
}

// Two different texts under one from/id stay different messages: the canonical rule must not merge
// a lower hash that carries other content.
void test_different_plaintexts_under_one_identity_are_not_merged()
{
    constexpr uint32_t EPOCH = 1800000000;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    const PacketId id = TEXT_ID + 0x222;
    const uint32_t now = getValidTime(RTCQualityNTP, true);
    meshtastic_MeshPacket first = makeText(REMOTE_NODE, id, "first content", now);
    meshtastic_MeshPacket firstCopy = makeEncryptedCopy(first);
    uint8_t firstHash[SFPP_HASH_SIZE];
    sfppframe::messageHash(firstCopy.encrypted.bytes, firstCopy.encrypted.size, first.to, first.from, id, firstHash);

    meshtastic_MeshPacket second = first;
    meshtastic_MeshPacket secondCopy = firstCopy;
    uint8_t secondHash[SFPP_HASH_SIZE];
    char text[32];
    bool lower = false;
    for (uint32_t i = 0; i < 256 && !lower; i++) {
        snprintf(text, sizeof(text), "second content %u", (unsigned)i);
        second = makeText(REMOTE_NODE, id, text, now);
        secondCopy = makeEncryptedCopy(second);
        sfppframe::messageHash(secondCopy.encrypted.bytes, secondCopy.encrypted.size, second.to, second.from, id, secondHash);
        lower = memcmp(secondHash, firstHash, SFPP_HASH_SIZE) < 0;
    }
    TEST_ASSERT_TRUE(lower);

    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(first, &firstCopy));
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(second, &secondCopy));
    TEST_ASSERT_EQUAL_UINT32(1, storedRowCount(id));
    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(id, row));
    TEST_ASSERT_EQUAL_MEMORY(firstCopy.encrypted.bytes, row.encrypted.data(), row.encrypted.size());
}

// A scratch row is promoted only under its own content bucket; a short-ID request for another
// bucket must not move it there.
void test_scratch_collision_across_buckets_is_not_promoted()
{
    const PacketId id = TEXT_ID + 0x207;
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, id, "other bucket", getValidTime(RTCQualityNTP, true));
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    uint8_t hash[SFPP_HASH_SIZE];
    sfppframe::messageHash(enc.encrypted.bytes, enc.encrypted.size, mp.to, mp.from, id, hash);
    testSfpp->runOnce(); // derive the channel root before seeding the row
    insertScratchRow(mp.to, mp.from, id, enc.encrypted.bytes, enc.encrypted.size, hash);
    TEST_ASSERT_EQUAL_UINT32(1, storedScratchRowCount(id));
    const uint32_t ownBucket = sfppsr::contentBucket(hash, SFPP_HASH_SIZE);
    const uint32_t otherBucket = (ownBucket + 1) % 256;
    std::vector<pinsketch::Element> ids{sfppsr::shortId(hash, SFPP_HASH_SIZE)};
    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());

    testSfpp->testPromoteScratchMatches(root.data(), otherBucket, ids);
    TEST_ASSERT_EQUAL_UINT32(1, storedScratchRowCount(id));
    TEST_ASSERT_EQUAL_UINT32(0, storedRowCount(id));
}

// The store and the frame splitter must hash a message identically; if they drift, a frame's key
// stops matching the row it came from and no replay can ever verify.
void test_storedMessageHashMatchesTheFrameHash()
{
    TEST_ASSERT_TRUE(ingestOneText("hash me"));

    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, row));

    uint8_t expected[sfppframe::kMessageHashBytes];
    sfppframe::messageHash(row.encrypted.data(), row.encrypted.size(), NODENUM_BROADCAST, REMOTE_NODE, TEXT_ID, expected);
    TEST_ASSERT_EQUAL_UINT32(sfppframe::kMessageHashBytes, (uint32_t)row.messageHash.size());
    TEST_ASSERT_EQUAL_MEMORY(expected, row.messageHash.data(), sfppframe::kMessageHashBytes);
}

// runOnce() in stratum-0 mode must announce the stored tip: CANON_ANNOUNCE with the full root, the
// short message and commit hashes and a non-zero chain count. A quiet module here means a peer can
// never learn the archive has anything.

// A LINK_REQUEST with an empty commit hash asks for the first link. The answer must carry the
// original ciphertext and sender/id back, i.e. the archive can serve what it stored.

// --- Old Store & Forward requests ---

// The old Store & Forward protocol is gone: a CLIENT_HISTORY from the attached phone or from the
// mesh is not claimed by SF++, and nothing answers it, now or on a later tick.
void test_oldStoreForwardRequestGetsNoReply()
{
    TEST_ASSERT_TRUE(ingestOneText("archived text"));
    drainPhoneQueue();
    testRouter->sent.clear();

    const meshtastic_MeshPacket fromPhone = makeHistoryRequest(0, LOCAL_NODE, 0x0B0B0B0B, 60);
    meshtastic_MeshPacket fromMesh = makeHistoryRequest(REMOTE_NODE, LOCAL_NODE, 0x0C0C0C0C, 60);
    fromMesh.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    for (const meshtastic_MeshPacket &request : {fromPhone, fromMesh}) {
        TEST_ASSERT_FALSE(testSfpp->wantPacket(&request));
        TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->dispatch(request));
    }
    testSfpp->runOnce();

    TEST_ASSERT_EQUAL_UINT(0, drainPhoneQueue().size());
    TEST_ASSERT_NULL(findPort(testRouter->sent, meshtastic_PortNum_STORE_FORWARD_APP));
}

// An adopted broadcast text keeps its unsigned broadcast destination.
void test_adoptedBroadcastTextIsStoredUnsigned()
{
    TEST_ASSERT_TRUE(ingestOneText("adopted broadcast"));

    sqlite3 *db = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(dbFile().c_str(), &db));
    sqlite3_stmt *stmt = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                          sqlite3_prepare_v2(db, "select destination from channel_messages limit 1;", -1, &stmt, nullptr));
    TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(stmt));
    TEST_ASSERT_EQUAL_INT64((sqlite3_int64)NODENUM_BROADCAST, sqlite3_column_int64(stmt, 0));
    sqlite3_finalize(stmt);
    sqlite3_close(db);
}

// Repair: a negative destination from an old store is converted and served on restart;
// a peers collision is resolved rather than left half-converted.
int storedSchemaVersion();
std::vector<std::string> filesMovedAside();

void test_oldVersionStoreIsSetAsideAndNewRowsAreUnsigned()
{
    // Simulate an old store: the v2 layout with a negative broadcast destination.
    TEST_ASSERT_TRUE(ingestOneText("old version row"));
    sqlite3 *db = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(dbFile().c_str(), &db));
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(db, "update channel_messages set destination=-1; pragma user_version=2;",
                                                  nullptr, nullptr, nullptr));
    sqlite3_close(db);

    delete testSfpp;
    testSfpp = new TestSfppModule(); // the version check moves the old store aside

    StoredRow oldRow;
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID, oldRow));
    TEST_ASSERT_EQUAL_INT(StoreForwardPlusPlusModule::kSchemaVersion, storedSchemaVersion());
    TEST_ASSERT_EQUAL_UINT(1, filesMovedAside().size());

    // A new broadcast row is stored unsigned.
    TEST_ASSERT_TRUE(ingestOneText("new broadcast row"));
    db = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(dbFile().c_str(), &db));
    sqlite3_stmt *stmt = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                          sqlite3_prepare_v2(db, "select destination from channel_messages limit 1;", -1, &stmt, nullptr));
    TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(stmt));
    TEST_ASSERT_EQUAL_INT64((sqlite3_int64)NODENUM_BROADCAST, sqlite3_column_int64(stmt, 0));
    sqlite3_finalize(stmt);
    sqlite3_close(db);
}

int storedSchemaVersion()
{
    sqlite3 *db = nullptr;
    int version = -1;
    if (sqlite3_open(dbFile().c_str(), &db) == SQLITE_OK) {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db, "PRAGMA user_version;", -1, &stmt, nullptr) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW)
            version = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return version;
}

// Every file in the test's DB directory other than the live store and its journal.
std::vector<std::string> filesMovedAside()
{
    std::vector<std::string> out;
    if (DIR *d = opendir(dbDir.c_str())) {
        while (dirent *e = readdir(d)) {
            const std::string name = e->d_name;
            if (name != "." && name != ".." && name != "storeforwardpp.db" && name != "storeforwardpp.db-journal")
                out.push_back(dbDir + "/" + name);
        }
        closedir(d);
    }
    return out;
}

// A new store is stamped with the current schema, and a restart keeps what it holds.
void test_storeIsStampedAndKeptAcrossRestart()
{
    TEST_ASSERT_EQUAL_INT(StoreForwardPlusPlusModule::kSchemaVersion, storedSchemaVersion());
    TEST_ASSERT_TRUE(ingestOneText("kept across restart"));

    delete testSfpp;
    testSfpp = new TestSfppModule();

    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, row.messageHash.size());
    TEST_ASSERT_EQUAL_UINT(0, filesMovedAside().size());
}

// A store from before the stamp (user_version 0) is moved aside whole and replaced by an empty one,
// so a schema change never meets old rows.
void test_unstampedStoreIsMovedAsideAndStartsEmpty()
{
    TEST_ASSERT_TRUE(ingestOneText("from the old schema"));
    delete testSfpp;
    testSfpp = nullptr;

    sqlite3 *db = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(dbFile().c_str(), &db));
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(db, "PRAGMA user_version = 0;", nullptr, nullptr, nullptr));
    sqlite3_close(db);

    testSfpp = new TestSfppModule();

    StoredRow row;
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_EQUAL_INT(StoreForwardPlusPlusModule::kSchemaVersion, storedSchemaVersion());

    const std::vector<std::string> aside = filesMovedAside();
    TEST_ASSERT_EQUAL_UINT(1, aside.size());
    TEST_ASSERT_NOT_NULL(strstr(aside[0].c_str(), "storeforwardpp.db.v0-"));
    for (const std::string &f : aside)
        std::remove(f.c_str());
}

// The root is derived from the channel, so a follower with no stratum 0 gets one on its first run.
// Two archives with different node numbers and clocks derive the same root, which is what makes
// the stores comparable without an authority.
void test_root_is_derived_on_two_archives_without_stratum0()
{
    const std::vector<uint8_t> rootA = freshDerivedRoot(LOCAL_NODE, 1000);
    const std::vector<uint8_t> rootB = freshDerivedRoot(REMOTE_NODE, 123456789);

    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, rootA.size());
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, rootB.size());
    TEST_ASSERT_EQUAL_MEMORY(rootA.data(), rootB.data(), SFPP_HASH_SIZE);
}

// A different name or key is a different channel and must not share a store.
void test_root_changes_when_the_channel_identity_changes()
{
    const std::vector<uint8_t> base = freshDerivedRoot(LOCAL_NODE, 1000);
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, base.size());

    const std::string name = channels.getName(0);
    CryptoKey key = channels.getKey(0);
    setPrimaryChannel("sfpp-other", key.bytes, key.length);
    const std::vector<uint8_t> renamed = freshDerivedRoot(LOCAL_NODE, 1000);
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, renamed.size());
    TEST_ASSERT_TRUE(memcmp(base.data(), renamed.data(), SFPP_HASH_SIZE) != 0);

    uint8_t otherKey[16];
    memset(otherKey, 0xA5, sizeof(otherKey));
    setPrimaryChannel(name.c_str(), otherKey, sizeof(otherKey));
    const std::vector<uint8_t> rekeyed = freshDerivedRoot(LOCAL_NODE, 1000);
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, rekeyed.size());
    TEST_ASSERT_TRUE(memcmp(base.data(), rekeyed.data(), SFPP_HASH_SIZE) != 0);
}

// A mapping left by the old generated-root rule is not used: a v2 store whose channel mapping does
// not match the derived root is moved aside and a fresh store is created under the derived root.
void test_stale_mapping_moves_the_store_aside()
{
    portduino_config.sfpp_repair = SFPP_REPAIR_ENUM;
    testSfpp->runOnce();
    const std::vector<uint8_t> derived = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, derived.size());

    delete testSfpp;
    testSfpp = nullptr;
    uint8_t stale[SFPP_HASH_SIZE];
    memset(stale, 0x5C, sizeof(stale));
    TEST_ASSERT_TRUE(writeMappingRoot(stale));

    testSfpp = new TestSfppModule(); // the ctor sees the stale channel mapping and moves the file
    testSfpp->runOnce();

    const std::vector<uint8_t> after = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, after.size());
    TEST_ASSERT_EQUAL_MEMORY(derived.data(), after.data(), SFPP_HASH_SIZE);
    TEST_ASSERT_TRUE(memcmp(after.data(), stale, SFPP_HASH_SIZE) != 0);

    const std::vector<std::string> aside = filesMovedAside();
    TEST_ASSERT_EQUAL_UINT(1, aside.size());
    TEST_ASSERT_NOT_NULL(strstr(aside[0].c_str(), "storeforwardpp.db.root-"));
    for (const std::string &f : aside)
        std::remove(f.c_str());
}

// A later v2 PSK/name change is not a schema change: the old store is moved aside and the archive
// starts empty under the new channel root. The old rows are not served.
void test_channel_change_moves_the_v2_store_aside()
{
    portduino_config.sfpp_repair = SFPP_REPAIR_ENUM;
    TEST_ASSERT_TRUE(ingestOneText("served under the old channel"));
    const std::vector<uint8_t> oldRoot = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, oldRoot.size());
    delete testSfpp;
    testSfpp = nullptr;

    uint8_t otherKey[16];
    memset(otherKey, 0xA5, sizeof(otherKey));
    setPrimaryChannel("sfpp-new-key", otherKey, sizeof(otherKey));

    testSfpp = new TestSfppModule(); // the ctor sees a channel mapping for another root
    testSfpp->runOnce();
    const std::vector<uint8_t> newRoot = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, newRoot.size());
    TEST_ASSERT_TRUE(memcmp(oldRoot.data(), newRoot.data(), SFPP_HASH_SIZE) != 0);

    StoredRow row;
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID, row));
    const std::vector<std::string> aside = filesMovedAside();
    TEST_ASSERT_EQUAL_UINT(1, aside.size());
    TEST_ASSERT_NOT_NULL(strstr(aside[0].c_str(), "storeforwardpp.db.root-"));
    for (const std::string &f : aside)
        std::remove(f.c_str());
}

// Two channels that share the 1-byte hash must keep separate mapping rows in one store; keying the
// mapping by the hash would replace the first with the second.
void test_two_channels_sharing_a_hash_keep_two_mappings()
{
    portduino_config.sfpp_repair = SFPP_REPAIR_ENUM;
    testSfpp->runOnce();
    const std::vector<uint8_t> rootA = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, rootA.size());

    std::string name = channels.getName(0);
    TEST_ASSERT_GREATER_OR_EQUAL(2, name.size());
    std::swap(name[0], name[1]); // XOR hash is position-independent
    CryptoKey key = channels.getKey(0);
    TEST_ASSERT_EQUAL_INT(channels.getHash(0), channels.hashFor(0, name.c_str()));
    setPrimaryChannel(name.c_str(), key.bytes, key.length);

    testSfpp->runOnce();
    const std::vector<std::vector<uint8_t>> roots = mappingRoots();
    TEST_ASSERT_EQUAL_UINT(2, roots.size());
    bool sawA = false, sawB = false;
    for (const auto &root : roots) {
        sawA = sawA || memcmp(root.data(), rootA.data(), SFPP_HASH_SIZE) == 0;
        sawB = sawB || memcmp(root.data(), rootA.data(), SFPP_HASH_SIZE) != 0;
    }
    TEST_ASSERT_TRUE(sawA);
    TEST_ASSERT_TRUE(sawB);
}

// The root rule changes the store's identity, so the schema stamp moves to 2 and a v1 store is
// moved aside whole rather than served under the new root.
// The row is filed under the first byte of its message hash, the content bucket.
void test_stored_row_carries_the_content_bucket()
{
    TEST_ASSERT_TRUE(ingestOneText("bucket me"));

    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_EQUAL_UINT32(row.messageHash[0], storedBucket(TEXT_ID));
}

void test_versionOneStoreIsMovedAside()
{
    TEST_ASSERT_TRUE(ingestOneText("from version one"));
    delete testSfpp;
    testSfpp = nullptr;

    sqlite3 *db = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(dbFile().c_str(), &db));
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(db, "PRAGMA user_version = 1;", nullptr, nullptr, nullptr));
    sqlite3_close(db);

    testSfpp = new TestSfppModule();

    StoredRow row;
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_EQUAL_INT(StoreForwardPlusPlusModule::kSchemaVersion, storedSchemaVersion());

    const std::vector<std::string> aside = filesMovedAside();
    TEST_ASSERT_EQUAL_UINT(1, aside.size());
    TEST_ASSERT_NOT_NULL(strstr(aside[0].c_str(), "storeforwardpp.db.v1-"));
    for (const std::string &f : aside)
        std::remove(f.c_str());
}

// --- channel isolation ---

// Adds a secondary channel with the primary's name and a byte-swapped primary key: the XOR hash is
// the same, the key and so the root are not.
void addSecondaryChannelSharingPrimaryHash()
{
    const CryptoKey primary = channels.getKey(0);
    TEST_ASSERT_GREATER_THAN(1, primary.length);
    meshtastic_Channel &ch = channels.getByIndex(1);
    ch = meshtastic_Channel_init_zero;
    ch.index = 1;
    ch.role = meshtastic_Channel_Role_SECONDARY;
    ch.has_settings = true;
    strncpy(ch.settings.name, channels.getName(0), sizeof(ch.settings.name) - 1);
    ch.settings.psk.size = primary.length;
    memcpy(ch.settings.psk.bytes, primary.bytes, primary.length);
    uint8_t *key = ch.settings.psk.bytes;
    int swapWith = 1;
    while (swapWith < primary.length && key[swapWith] == key[0])
        swapWith++;
    TEST_ASSERT_LESS_THAN(primary.length, swapWith);
    std::swap(key[0], key[swapWith]);
    if (channelFile.channels_count < 2)
        channelFile.channels_count = 2;
    channels.onConfigChanged();
    TEST_ASSERT_EQUAL_INT(channels.getHash(0), channels.getHash(1));
}

// A text decoded on a secondary channel that shares the primary's 1-byte hash is not archived
// under the primary's root; the same text on the primary is.
void test_textOnAHashSharingSecondaryChannelIsNotArchived()
{
    addSecondaryChannelSharingPrimaryHash();
    const uint32_t now = getValidTime(RTCQualityNTP, true);

    meshtastic_MeshPacket secondary = makeText(REMOTE_NODE, TEXT_ID, "secondary channel", now);
    secondary.channel = 1;
    meshtastic_MeshPacket enc = makeEncryptedCopy(secondary);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(secondary, &enc));
    StoredRow row;
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID, row));

    meshtastic_MeshPacket primary = makeText(REMOTE_NODE, TEXT_ID + 1, "primary channel", now);
    enc = makeEncryptedCopy(primary);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(primary, &enc));
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID + 1, row));
}

// A text this node sends to one node is not channel history: without PKI it travels under the
// channel key, so archiving and replaying it would show it to the whole channel.
void test_localTextToOneNodeIsNotArchived()
{
    const uint32_t now = getValidTime(RTCQualityNTP, true);
    meshtastic_MeshPacket direct = makeText(LOCAL_NODE, TEXT_ID, "to one node", now);
    direct.to = REMOTE_NODE;
    meshtastic_MeshPacket enc = makeEncryptedCopy(direct);
    testSfpp->handleEncrypted(&direct, &enc);
    StoredRow row;
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID, row));

    meshtastic_MeshPacket broadcast = makeText(LOCAL_NODE, TEXT_ID + 1, "to everyone", now);
    enc = makeEncryptedCopy(broadcast);
    testSfpp->handleEncrypted(&broadcast, &enc);
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID + 1, row));
}

// --- channel stats ---

// The per-channel counts are opt-in. On, a packet this node cannot decode is counted by its wire
// hash, and a broadcast text by the hash of the channel it was decoded on; a text to one node is not.
void test_channelStatsCountTextsPerChannelAndOpaquePackets()
{
    meshtastic_MeshPacket opaque = meshtastic_MeshPacket_init_zero;
    opaque.from = REMOTE_NODE;
    opaque.to = NODENUM_BROADCAST;
    opaque.id = 0x0A0A0A0A;
    opaque.channel = 0x1F;
    opaque.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    opaque.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    opaque.encrypted.size = 8;
    TEST_ASSERT_FALSE(testSfpp->wantPacket(&opaque));

    portduino_config.sfpp_channel_stats = true;
    TEST_ASSERT_TRUE(testSfpp->wantPacket(&opaque));
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->dispatch(opaque));
    TEST_ASSERT_EQUAL_UINT32(1, testSfpp->testOpaquePackets(0x1F));

    TEST_ASSERT_TRUE(ingestOneText("counted text"));
    const uint8_t primary = (uint8_t)channels.getHash(0);
    TEST_ASSERT_EQUAL_UINT32(1, testSfpp->testChannelTexts(primary));

    meshtastic_MeshPacket direct = makeText(REMOTE_NODE, TEXT_ID + 1, "to one node", getValidTime(RTCQualityNTP, true));
    direct.to = LOCAL_NODE;
    meshtastic_MeshPacket enc = makeEncryptedCopy(direct);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(direct, &enc));
    TEST_ASSERT_EQUAL_UINT32(1, testSfpp->testChannelTexts(primary));
}

// --- relative stamps and margins ---

// No proper clock: the row is stamped in uptime seconds, with no epoch passed off as wall time.
void test_noClockIngestAndServe()
{
    setTestClock(RTCQualityNone, 0, 5000);
    recreateModule();

    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, TEXT_ID, "no clock", 0);
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &enc));

    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_EQUAL_UINT8(1, row.timeBasis);
    TEST_ASSERT_NOT_EQUAL_UINT32(0, row.bootId);
    TEST_ASSERT_EQUAL_UINT32(5000, row.rxTime);
}

// Mesh time is not a proper clock: the row stays boot-relative.
void test_meshTimeOnlyIngestStaysBootRelative()
{
    constexpr uint32_t EPOCH = 1800000000;
    setTestClock(RTCQualityFromNet, EPOCH, 5000);
    recreateModule();

    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, TEXT_ID, "mesh time", 0);
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &enc));

    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_EQUAL_UINT8(1, row.timeBasis);
    TEST_ASSERT_EQUAL_UINT32(5000, row.rxTime);
}

// A packet that arrived 400 s ago keeps that age; it is not stamped "now" on the way into the store.
void test_receivedAgeIsKept()
{
    constexpr uint32_t EPOCH = 1800000000;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();

    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, TEXT_ID, "aged text", EPOCH - 400);
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &enc));

    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_EQUAL_UINT8(0, row.timeBasis);
    TEST_ASSERT_EQUAL_UINT32(EPOCH - 400, row.rxTime);
}

// The first proper clock heals a boot-relative row to an epoch with its age intact, so the 48 h trim
// does not mistake the uptime stamp for an ancient epoch.
void test_healOnFirstProperClockDoesNotTrim()
{
    constexpr uint32_t EPOCH = 1800000000;
    setTestClock(RTCQualityNone, 0, 5000);
    recreateModule();

    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, TEXT_ID, "heal me", 4000);
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &enc));

    setTestClock(RTCQualityNTP, EPOCH, 5000);
    testSfpp->runOnce();

    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_EQUAL_UINT8(0, row.timeBasis);
    TEST_ASSERT_EQUAL_UINT32(EPOCH - 1000, row.rxTime);
}

// A restart keeps the age of a boot-relative row and widens its margin because the downtime is
// unknown.
void test_restartKeepsAgeWithWidenedMargin()
{
    setTestClock(RTCQualityNone, 0, 5000);
    recreateModule();

    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, TEXT_ID, "restart me", 4000);
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &enc));

    setTestClock(RTCQualityNone, 0, 0); // a power cycle: uptime restarts
    recreateModule();

    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_EQUAL_UINT8(2, row.timeBasis);
    TEST_ASSERT_EQUAL_UINT32(1000, row.rxTime);
    TEST_ASSERT_EQUAL_UINT32(LEGACY_RETENTION_S, row.ageMargin);
}

// A second restart with unknown downtime keeps the margin at the 48 h retention horizon, not
// another 48 h wider.
void test_unknownDowntimeMarginIsCapped()
{
    setTestClock(RTCQualityNone, 0, 5000);
    recreateModule();

    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, TEXT_ID, "margin cap", 4000);
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &enc));

    setTestClock(RTCQualityNone, 0, 0); // first power cycle, downtime unknown
    recreateModule();
    StoredRow first;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, first));
    TEST_ASSERT_EQUAL_UINT32(LEGACY_RETENTION_S, first.ageMargin);

    setTestClock(RTCQualityNone, 0, 0); // second power cycle, downtime still unknown
    recreateModule();
    StoredRow second;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, second));
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(LEGACY_RETENTION_S, second.ageMargin);
}

// Mixed bases are aged through the one helper: the old epoch row goes, the fresh epoch and the
// boot-relative rows stay.
void test_mixedBasesTrimCorrectly()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr PacketId FRESH_ID = TEXT_ID + 1;
    constexpr PacketId BOOT_ID = TEXT_ID + 2;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();

    meshtastic_MeshPacket old = makeText(REMOTE_NODE, TEXT_ID, "old epoch", EPOCH - LEGACY_RETENTION_S - 100);
    meshtastic_MeshPacket oldEnc = makeEncryptedCopy(old);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(old, &oldEnc));
    meshtastic_MeshPacket fresh = makeText(REMOTE_NODE, FRESH_ID, "fresh epoch", EPOCH);
    meshtastic_MeshPacket freshEnc = makeEncryptedCopy(fresh);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(fresh, &freshEnc));

    setTestClock(RTCQualityFromNet, EPOCH, 5000);
    recreateModule();
    meshtastic_MeshPacket boot = makeText(REMOTE_NODE, BOOT_ID, "boot row", 4940);
    meshtastic_MeshPacket bootEnc = makeEncryptedCopy(boot);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(boot, &bootEnc));

    // Keep the host's timedatectl from promoting in this no-proper-clock run.
    const char *path = getenv("PATH");
    const std::string savedPath = path ? path : "";
    setenv("PATH", "/nonexistent", 1);
    testSfpp->runOnce();
    setenv("PATH", savedPath.c_str(), 1);

    StoredRow oldRow, freshRow, bootRow;
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID, oldRow));
    TEST_ASSERT_TRUE(readStoredRow(FRESH_ID, freshRow));
    TEST_ASSERT_TRUE(readStoredRow(BOOT_ID, bootRow));
    TEST_ASSERT_EQUAL_UINT8(1, bootRow.timeBasis);
}

// A stamp in the future is not aged as a negative interval; the future age is rejected, not stored.
void test_futureLookingAgeIsRejected()
{
    constexpr uint32_t EPOCH = 1800000000;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();

    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, TEXT_ID, "future text", EPOCH + 500);
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &enc));

    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_EQUAL_UINT8(0, row.timeBasis);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(EPOCH, row.rxTime);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(EPOCH - 5, row.rxTime);
}

// The content-bucket schema bumps the stamp again; a v3 store is served history and is moved aside.
void test_v3StoreIsMovedAside()
{
    TEST_ASSERT_TRUE(ingestOneText("from version three"));
    delete testSfpp;
    testSfpp = nullptr;

    sqlite3 *db = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(dbFile().c_str(), &db));
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(db, "PRAGMA user_version = 3;", nullptr, nullptr, nullptr));
    sqlite3_close(db);

    testSfpp = new TestSfppModule();

    StoredRow row;
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_EQUAL_INT(StoreForwardPlusPlusModule::kSchemaVersion, storedSchemaVersion());

    const std::vector<std::string> aside = filesMovedAside();
    TEST_ASSERT_EQUAL_UINT(1, aside.size());
    TEST_ASSERT_NOT_NULL(strstr(aside[0].c_str(), "storeforwardpp.db.v3-"));
    for (const std::string &f : aside)
        std::remove(f.c_str());
}

// The mapping type column keeps its stored name, so an archive already on disk opens with its rows.
void test_mapping_column_keeps_its_stored_name()
{
    TEST_ASSERT_TRUE(ingestOneText("kept as stored"));
    delete testSfpp;
    testSfpp = nullptr;

    sqlite3 *db = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(dbFile().c_str(), &db));
    sqlite3_stmt *st = nullptr;
    bool storedName = false;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(db, "PRAGMA table_info(mappings);", -1, &st, nullptr));
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(st, 1);
        storedName = storedName || (name && strcmp(name, "chain_type") == 0);
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    TEST_ASSERT_TRUE(storedName);

    testSfpp = new TestSfppModule();
    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, row));
}

// The content summary is a function of the held objects, not of a local counter or arrival order:
// two evaluations over the same holding agree.
void test_content_summary_matches_for_the_same_holding()
{
    // Two archives hold the same text; one also holds a row in another bucket. A counter-keyed
    // summary would select different rows, the content summary must not.
    TEST_ASSERT_TRUE(ingestOneText("same holding"));
    StoredRow target;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, target));
    const uint32_t bucket = target.bucket;

    PacketId paddingId = TEXT_ID + 1;
    uint32_t paddingBucket = bucket;
    for (int i = 0; i < 32 && paddingBucket == bucket; i++, paddingId++) {
        meshtastic_MeshPacket mp = makeText(REMOTE_NODE, paddingId, "padding", getValidTime(RTCQualityNTP, true));
        meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
        uint8_t hash[SFPP_HASH_SIZE];
        sfppframe::messageHash(enc.encrypted.bytes, enc.encrypted.size, mp.to, mp.from, mp.id, hash);
        paddingBucket = sfppsr::contentBucket(hash, SFPP_HASH_SIZE);
        if (paddingBucket != bucket)
            TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &enc));
    }
    TEST_ASSERT_TRUE(bucket != paddingBucket);

    char tmpl[] = "/tmp/meshtastic-sfpp-b-XXXXXX";
    char *dir = mkdtemp(tmpl);
    TEST_ASSERT_NOT_NULL(dir);
    const std::string secondDir = dir;
    const std::string savedPath = portduino_config.sfpp_db_path;
    portduino_config.sfpp_db_path = secondDir + "/";
    TestSfppModule *secondModule = new TestSfppModule();
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, TEXT_ID, "same holding", getValidTime(RTCQualityNTP, true));
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, secondModule->ingest(mp, &enc));

    const std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());

    sfppsr::BucketSummary a(4);
    sfppsr::BucketSummary b(4);
    TEST_ASSERT_TRUE(testSfpp->buildBucketSummary(root.data(), root.size(), bucket, a));
    TEST_ASSERT_TRUE(secondModule->buildBucketSummary(root.data(), root.size(), bucket, b));
    TEST_ASSERT_EQUAL_UINT32(1, a.count());
    TEST_ASSERT_EQUAL_UINT32(a.count(), b.count());
    TEST_ASSERT_EQUAL_UINT64(a.checksum(), b.checksum());

    sfppsr::AdvertScope storeScope;
    storeScope.retentionHours = 48;
    meshtastic_StoreForwardPlusPlus advertA = meshtastic_StoreForwardPlusPlus_init_zero;
    meshtastic_StoreForwardPlusPlus advertB = meshtastic_StoreForwardPlusPlus_init_zero;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(storeScope, a, advertA));
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(storeScope, b, advertB));
    TEST_ASSERT_EQUAL_UINT32(advertA.message.size, advertB.message.size);
    TEST_ASSERT_EQUAL_MEMORY(advertA.message.bytes, advertB.message.bytes, advertA.message.size);

    delete secondModule;
    portduino_config.sfpp_db_path = savedPath;
    std::remove((secondDir + "/storeforwardpp.db").c_str());
    std::remove((secondDir + "/storeforwardpp.db-journal").c_str());
    rmdir(secondDir.c_str());
}

// --- whole-window store queries ---

// Ingests a text and moves its stamp back by the given age, so the window queries see a known age.
void ingestAtAge(PacketId id, const char *text, uint32_t ageS)
{
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, id, text, getValidTime(RTCQualityNTP, true));
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &enc));
    setStoredRxTime(id, getValidTime(RTCQualityNTP, true) - ageS);
}

// Ingests a text at a known uptime age, for a store that has no clock.
void ingestUptimeAtAge(PacketId id, const char *text, uint32_t ageS)
{
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, id, text, 0);
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &enc));
    setStoredRxTime(id, Time::getMillis() / 1000 - ageS);
}

// Ingests a text claiming the given receive time, so the store derives the age and base on its own.
void ingestAtRx(PacketId id, const char *text, uint32_t rxTime)
{
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, id, text, rxTime);
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, testSfpp->ingest(mp, &enc));
}

// Files a recovered object heard the given age ago, as an item frame would. A heard age past the
// current uptime lands on the age base, which plain ingest cannot reach.
void recoverAtAge(PacketId id, const char *text, uint32_t heardAgoS)
{
    meshtastic_MeshPacket mp = makeText(REMOTE_NODE, id, text, 0);
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    sfppframe::Replay replay;
    replay.to = mp.to;
    replay.from = mp.from;
    replay.id = mp.id;
    replay.heardAgoS = heardAgoS;
    replay.ciphertext.assign(enc.encrypted.bytes, enc.encrypted.bytes + enc.encrypted.size);
    uint8_t hash[SFPP_HASH_SIZE];
    sfppframe::messageHash(replay.ciphertext.data(), replay.ciphertext.size(), replay.to, replay.from, replay.id, hash);
    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());
    TEST_ASSERT_TRUE(testSfpp->testStore().storeRecoveredObject(replay, root.data(), sfppsr::contentBucket(hash, SFPP_HASH_SIZE),
                                                                SfppStore::AuthUnsigned, SfppStore::AuthStateActive, 0));
}

// A configured retention shorter than the default bounds the trim: a row past 24 h is dropped.
void test_retention_hours_trim_at_the_configured_age()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t HOUR = 60 * 60;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();
    portduino_config.sfpp_retention_hours = 24;

    TEST_ASSERT_TRUE(ingestOneText("past the shorter retention"));
    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());
    setStoredRxTime(TEXT_ID, EPOCH - 25 * HOUR);

    testSfpp->testStore().trimCanonByRetention(root.data(), root.size());

    StoredRow row;
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID, row));
}

// One summary covers every content bucket inside the window, not one bucket at a time.
void test_window_summary_spans_content_buckets()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t WINDOW_S = 24 * 60 * 60;
    constexpr uint32_t MARGIN_S = 5 * 60;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();

    const PacketId ids[] = {TEXT_ID + 0x300, TEXT_ID + 0x301, TEXT_ID + 0x302, TEXT_ID + 0x303};
    const char *texts[] = {"window alpha", "window bravo", "window charlie", "window delta"};
    for (int i = 0; i < 4; i++)
        ingestAtAge(ids[i], texts[i], 600 + (uint32_t)i);

    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());

    std::vector<uint32_t> buckets;
    for (PacketId id : ids) {
        StoredRow row;
        TEST_ASSERT_TRUE(readStoredRow(id, row));
        if (std::find(buckets.begin(), buckets.end(), row.bucket) == buckets.end())
            buckets.push_back(row.bucket);
    }
    TEST_ASSERT_TRUE(buckets.size() >= 2);

    sfppsr::BucketSummary summary(8);
    TEST_ASSERT_TRUE(testSfpp->testStore().buildWindowSummary(root.data(), root.size(), 8, WINDOW_S, MARGIN_S, summary));
    TEST_ASSERT_EQUAL_UINT32(4, summary.count());
}

// The window is the age interval [margin, W]. A row at W is not settled: its own clock margin
// makes its age uncertain past the far edge, so the summary leaves it out.
void test_window_summary_stops_at_window_and_margin()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t WINDOW_S = 24 * 60 * 60;
    constexpr uint32_t MARGIN_S = 5 * 60;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();

    const PacketId ids[] = {TEXT_ID + 0x310, TEXT_ID + 0x311, TEXT_ID + 0x312, TEXT_ID + 0x313, TEXT_ID + 0x314};
    const char *texts[] = {"too old", "at window", "edge inside margin", "inside", "too fresh"};
    const uint32_t ages[] = {25 * 60 * 60, 24 * 60 * 60, 24 * 60 * 60 - 300, 60 * 60, 60};
    for (int i = 0; i < 5; i++)
        ingestAtAge(ids[i], texts[i], ages[i]);

    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());

    sfppsr::BucketSummary summary(8);
    TEST_ASSERT_TRUE(testSfpp->testStore().buildWindowSummary(root.data(), root.size(), 8, WINDOW_S, MARGIN_S, summary));
    TEST_ASSERT_EQUAL_UINT32(2, summary.count());
}

// The IDs a peer is asked for are exactly the IDs the summary was built from.
void test_window_ids_match_the_summary()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t WINDOW_S = 24 * 60 * 60;
    constexpr uint32_t MARGIN_S = 5 * 60;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();

    const PacketId ids[] = {TEXT_ID + 0x320, TEXT_ID + 0x321, TEXT_ID + 0x322, TEXT_ID + 0x323, TEXT_ID + 0x324, TEXT_ID + 0x325};
    const char *texts[] = {"match a", "match b", "match c", "match d", "match e", "match f"};
    const uint32_t ages[] = {600, 3600, 7200, 24 * 60 * 60 + 1, 25 * 60 * 60, 60};
    for (int i = 0; i < 6; i++)
        ingestAtAge(ids[i], texts[i], ages[i]);

    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());

    sfppsr::BucketSummary expected(8);
    std::vector<pinsketch::Element> expectedIds;
    for (int i = 0; i < 6; i++) {
        if (ages[i] < MARGIN_S || ages[i] + MARGIN_S > WINDOW_S)
            continue;
        StoredRow row;
        TEST_ASSERT_TRUE(readStoredRow(ids[i], row));
        expected.add(row.messageHash.data(), row.messageHash.size());
        expectedIds.push_back(sfppsr::shortId(row.messageHash.data(), row.messageHash.size()));
    }
    TEST_ASSERT_EQUAL_UINT32(3, expected.count());

    sfppsr::BucketSummary summary(8);
    TEST_ASSERT_TRUE(testSfpp->testStore().buildWindowSummary(root.data(), root.size(), 8, WINDOW_S, MARGIN_S, summary));
    std::vector<pinsketch::Element> windowIds;
    TEST_ASSERT_TRUE(testSfpp->testStore().collectWindowIds(root.data(), root.size(), WINDOW_S, MARGIN_S, windowIds));

    TEST_ASSERT_EQUAL_UINT32(expected.count(), summary.count());
    TEST_ASSERT_EQUAL_UINT64(expected.checksum(), summary.checksum());
    TEST_ASSERT_EQUAL_UINT(expectedIds.size(), windowIds.size());
    std::sort(expectedIds.begin(), expectedIds.end());
    std::sort(windowIds.begin(), windowIds.end());
    TEST_ASSERT_EQUAL_MEMORY(expectedIds.data(), windowIds.data(), expectedIds.size() * sizeof(pinsketch::Element));
}

// The store size is every canonical row, not just the ones inside the advert window.
void test_store_size_counts_rows_not_just_the_window()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t WINDOW_S = 24 * 60 * 60;
    constexpr uint32_t MARGIN_S = 5 * 60;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();

    const PacketId ids[] = {TEXT_ID + 0x330, TEXT_ID + 0x331, TEXT_ID + 0x332, TEXT_ID + 0x333};
    const char *texts[] = {"size inside", "size older", "size too old", "size too fresh"};
    const uint32_t ages[] = {600, 3600, 25 * 60 * 60, 60};
    for (int i = 0; i < 4; i++)
        ingestAtAge(ids[i], texts[i], ages[i]);

    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());

    sfppsr::BucketSummary summary(8);
    TEST_ASSERT_TRUE(testSfpp->testStore().buildWindowSummary(root.data(), root.size(), 8, WINDOW_S, MARGIN_S, summary));
    TEST_ASSERT_EQUAL_UINT32(2, summary.count());
    TEST_ASSERT_EQUAL_UINT32(4, testSfpp->testStore().countCanonObjects(root.data(), root.size()));
}

// An age at retention plus the clock margin is plausible; one second more is not.
void test_age_at_the_retention_plus_margin_bound()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t RETENTION_S = 48 * 60 * 60;
    constexpr uint32_t MARGIN_S = 300;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();

    SfppStore::RowTime time;
    TEST_ASSERT_TRUE(testSfpp->testStore().timeFromAge(RETENTION_S + MARGIN_S, time));
    TEST_ASSERT_FALSE(testSfpp->testStore().timeFromAge(RETENTION_S + MARGIN_S + 1, time));
}

// The store's age model, summaries, settled set and retention are pinned together: rows on all
// three time bases reach the store through its own ingest paths, two are evicted by the cap, one is
// quarantined and one matched settled entry.
void test_store_rows_across_time_bases_and_settled_reasons()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t WINDOW_S = 24 * 60 * 60;
    constexpr uint32_t MARGIN_S = 300;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();
    setRowCap(4);

    // Four epoch rows, each already carrying its age on the wire.
    const uint32_t epochAges[] = {600, 900, 7000, 8000};
    const char *epochTexts[] = {"epoch fresh", "epoch fresh two", "epoch old", "epoch oldest"};
    for (uint32_t i = 0; i < 4; i++)
        ingestAtRx(TEXT_ID + i, epochTexts[i], EPOCH - epochAges[i]);

    // One uptime row: the same ingest path with no wall clock and a receive time on the boot base.
    setTestClock(RTCQualityNone, 0, 5000);
    ingestAtRx(TEXT_ID + 4, "uptime base", 3800);

    // One age-basis row: recovered as heard longer ago than this boot has run.
    recoverAtAge(TEXT_ID + 5, "age base", 5500);
    setTestClock(RTCQualityNTP, EPOCH, 5000);

    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());

    // The cap evicts the oldest two: the 8000 s and 7000 s epoch rows.
    StoredRow evictedOldest;
    StoredRow evictedNext;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID + 3, evictedOldest));
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID + 2, evictedNext));
    TEST_ASSERT_TRUE(testSfpp->testStore().enforceRowCap(root.data(), root.size()));
    TEST_ASSERT_EQUAL_UINT32(4, testSfpp->testStore().countCanonObjects(root.data(), root.size()));
    StoredRow gone;
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID + 3, gone));
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID + 2, gone));
    TEST_ASSERT_TRUE(testSfpp->testStore().isSettledHash(root.data(), root.size(), evictedOldest.messageHash.data()));
    TEST_ASSERT_TRUE(testSfpp->testStore().isSettledHash(root.data(), root.size(), evictedNext.messageHash.data()));

    // One quarantined hole and one matched alias, both inside the window.
    const pinsketch::Element quarantinedId = 0x3101;
    const pinsketch::Element matchedId = 0x3102;
    SfppStore::RowTime settledTime;
    settledTime.basis = kTimeBasisEpoch;
    settledTime.stamp = EPOCH - 300;
    testSfpp->testStore().settleHole(root.data(), root.size(), quarantinedId, 0xABC, SfppStore::SettledReason::Quarantined,
                                     settledTime);
    settledTime.stamp = EPOCH - 400;
    testSfpp->testStore().settleHole(root.data(), root.size(), matchedId, 0xDEF, SfppStore::SettledReason::Matched, settledTime);
    TEST_ASSERT_TRUE(
        testSfpp->testStore().hasSettledHole(root.data(), root.size(), quarantinedId, SfppStore::SettledReason::Quarantined));
    TEST_ASSERT_FALSE(
        testSfpp->testStore().hasSettledHole(root.data(), root.size(), matchedId, SfppStore::SettledReason::Quarantined));
    std::vector<SfppStore::SettledRef> quarantined;
    testSfpp->testStore().collectSettledQuarantined(quarantined);
    TEST_ASSERT_EQUAL_UINT(1, quarantined.size());
    TEST_ASSERT_EQUAL_UINT32(quarantinedId, quarantined[0].id);

    // The advert is the servable set: the four the cap kept, on all three time bases.
    sfppsr::BucketSummary advert(16);
    TEST_ASSERT_TRUE(testSfpp->testStore().buildAdvertSummary(root.data(), root.size(), 16, WINDOW_S, MARGIN_S, advert));
    sfppsr::BucketSummary expectedAdvert(16);
    std::vector<pinsketch::Element> expectedIds;
    const PacketId kept[] = {TEXT_ID, TEXT_ID + 1, TEXT_ID + 4, TEXT_ID + 5};
    const uint32_t keptAges[] = {600, 900, 1200, 5500};
    for (size_t i = 0; i < 4; i++) {
        StoredRow row;
        TEST_ASSERT_TRUE(readStoredRow(kept[i], row));
        expectedAdvert.add(row.messageHash.data(), row.messageHash.size());
        expectedIds.push_back(sfppsr::shortId(row.messageHash.data(), row.messageHash.size()));
    }
    TEST_ASSERT_EQUAL_UINT32(expectedAdvert.count(), advert.count());
    TEST_ASSERT_EQUAL_UINT64(expectedAdvert.checksum(), advert.checksum());

    // The window set adds both evicted hashes and the two settled entries.
    sfppsr::BucketSummary window(16);
    TEST_ASSERT_TRUE(testSfpp->testStore().buildWindowSummary(root.data(), root.size(), 16, WINDOW_S, MARGIN_S, window));
    sfppsr::BucketSummary expectedWindow = expectedAdvert;
    expectedWindow.add(sfppsr::shortId(evictedOldest.messageHash.data(), evictedOldest.messageHash.size()),
                       evictedOldest.checksum);
    expectedWindow.add(sfppsr::shortId(evictedNext.messageHash.data(), evictedNext.messageHash.size()), evictedNext.checksum);
    expectedWindow.add(quarantinedId, 0xABC);
    expectedWindow.add(matchedId, 0xDEF);
    TEST_ASSERT_EQUAL_UINT32(expectedWindow.count(), window.count());
    TEST_ASSERT_EQUAL_UINT64(expectedWindow.checksum(), window.checksum());

    // Each collected ID carries the age its base works out to, the age-basis row included.
    std::vector<pinsketch::Element> ids;
    std::vector<uint32_t> collectedAges;
    TEST_ASSERT_TRUE(testSfpp->testStore().collectWindowIds(root.data(), root.size(), WINDOW_S, MARGIN_S, ids, &collectedAges));
    TEST_ASSERT_EQUAL_UINT(expectedIds.size(), ids.size());
    for (size_t i = 0; i < expectedIds.size(); i++) {
        const auto it = std::find(ids.begin(), ids.end(), expectedIds[i]);
        TEST_ASSERT_TRUE(it != ids.end());
        TEST_ASSERT_EQUAL_UINT32(keptAges[i], collectedAges[(size_t)(it - ids.begin())]);
    }

    // Auth stats count the class for an active row and the state for a held one.
    setStoredAuth(TEXT_ID, SfppStore::AuthVerified, SfppStore::AuthStateActive);
    setStoredAuth(TEXT_ID + 1, SfppStore::AuthAead, SfppStore::AuthStateActive);
    setStoredAuth(TEXT_ID + 4, SfppStore::AuthUnsigned, SfppStore::AuthStateHeld);
    const SfppStore::AuthStats stats = testSfpp->testStore().authStats(root.data(), root.size());
    TEST_ASSERT_EQUAL_UINT32(1, stats.verified);
    TEST_ASSERT_EQUAL_UINT32(1, stats.aead);
    TEST_ASSERT_EQUAL_UINT32(1, stats.held);
    TEST_ASSERT_EQUAL_UINT32(0, stats.hole);

    // The window edges are inclusive at the near and far ends and need a reference.
    SfppStore::RowAge edge;
    edge.age = MARGIN_S;
    edge.margin = 0;
    TEST_ASSERT_TRUE(SfppStore::withinWindow(edge, WINDOW_S, MARGIN_S));
    edge.age = MARGIN_S - 1;
    TEST_ASSERT_FALSE(SfppStore::withinWindow(edge, WINDOW_S, MARGIN_S));
    edge.age = WINDOW_S - MARGIN_S;
    edge.margin = MARGIN_S;
    TEST_ASSERT_TRUE(SfppStore::withinWindow(edge, WINDOW_S, MARGIN_S));
    edge.age += 1;
    TEST_ASSERT_FALSE(SfppStore::withinWindow(edge, WINDOW_S, MARGIN_S));
    edge.age = 100;
    edge.margin = 0;
    edge.has_reference = false;
    TEST_ASSERT_FALSE(SfppStore::withinWindow(edge, WINDOW_S, MARGIN_S));

    // A shorter retention trims the rows past it; the cap result above stays.
    portduino_config.sfpp_retention_hours = 1;
    setStoredRxTime(TEXT_ID, EPOCH - 2 * 60 * 60);
    testSfpp->testStore().trimCanonByRetention(root.data(), root.size());
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID, gone));
    TEST_ASSERT_EQUAL_UINT32(2, testSfpp->testStore().countCanonObjects(root.data(), root.size()));
}

// Every row keeps the time base its stamp came from: epoch rows wall time, uptime rows this boot's
// stamp and boot id, and rows older than the boot their age when it began.
void test_store_stamps_the_time_basis_of_each_row()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t UPTIME_S = 5000;
    constexpr uint32_t EPOCH_AGE_S = 600;
    constexpr uint32_t UPTIME_STAMP_S = 3800;
    constexpr uint32_t AGE_AT_BOOT_S = 500;

    setTestClock(RTCQualityNTP, EPOCH, UPTIME_S);
    recreateModule();
    ingestAtRx(TEXT_ID, "epoch basis", EPOCH - EPOCH_AGE_S);

    setTestClock(RTCQualityNone, 0, UPTIME_S);
    ingestAtRx(TEXT_ID + 1, "uptime basis", UPTIME_STAMP_S);
    recoverAtAge(TEXT_ID + 2, "age basis", UPTIME_S + AGE_AT_BOOT_S);
    setTestClock(RTCQualityNTP, EPOCH, UPTIME_S);

    StoredRow epochRow;
    StoredRow uptimeRow;
    StoredRow ageRow;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, epochRow));
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID + 1, uptimeRow));
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID + 2, ageRow));

    TEST_ASSERT_EQUAL_UINT8(kTimeBasisEpoch, epochRow.timeBasis);
    TEST_ASSERT_EQUAL_UINT32(EPOCH - EPOCH_AGE_S, epochRow.rxTime);
    TEST_ASSERT_EQUAL_UINT32(0, epochRow.bootId);
    TEST_ASSERT_EQUAL_UINT32(0, epochRow.ageMargin);

    TEST_ASSERT_EQUAL_UINT8(kTimeBasisUptime, uptimeRow.timeBasis);
    TEST_ASSERT_EQUAL_UINT32(UPTIME_STAMP_S, uptimeRow.rxTime);
    TEST_ASSERT_TRUE(uptimeRow.bootId != 0);
    TEST_ASSERT_EQUAL_UINT32(0, uptimeRow.ageMargin);

    TEST_ASSERT_EQUAL_UINT8(kTimeBasisAge, ageRow.timeBasis);
    TEST_ASSERT_EQUAL_UINT32(AGE_AT_BOOT_S, ageRow.rxTime);
    TEST_ASSERT_EQUAL_UINT32(0, ageRow.bootId);
    TEST_ASSERT_EQUAL_UINT32(0, ageRow.ageMargin);
}

// Each basis ages through rowAge with the same fixed margin, and its estimate_epoch is the clock
// minus the row's age: an epoch row keeps its stamp, an uptime row counts from this boot, and an
// age row adds its age at boot to this boot's uptime.
void test_store_row_age_margin_and_estimate_for_each_basis()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t UPTIME_S = 5000;
    constexpr uint32_t EPOCH_AGE_S = 600;
    constexpr uint32_t UPTIME_AGE_S = 1200;
    constexpr uint32_t BOOT_AGE_S = 5500;

    setTestClock(RTCQualityNTP, EPOCH, UPTIME_S);
    recreateModule();
    ingestAtRx(TEXT_ID, "epoch age", EPOCH - EPOCH_AGE_S);

    setTestClock(RTCQualityNone, 0, UPTIME_S);
    ingestAtRx(TEXT_ID + 1, "uptime age", UPTIME_S - UPTIME_AGE_S);
    recoverAtAge(TEXT_ID + 2, "boot age", BOOT_AGE_S);
    setTestClock(RTCQualityNTP, EPOCH, UPTIME_S);

    StoredRow epochRow;
    StoredRow uptimeRow;
    StoredRow ageRow;
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID, epochRow));
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID + 1, uptimeRow));
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID + 2, ageRow));

    const SfppStore::RowAge epochAge = testSfpp->testStore().rowAge(
        SfppStore::RowTime{epochRow.rxTime, epochRow.timeBasis, epochRow.bootId, epochRow.ageMargin});
    TEST_ASSERT_EQUAL_UINT32(EPOCH_AGE_S, epochAge.age);
    TEST_ASSERT_EQUAL_UINT32(kTimeMarginS, epochAge.margin);
    TEST_ASSERT_TRUE(epochAge.has_epoch);
    TEST_ASSERT_TRUE(epochAge.has_reference);
    TEST_ASSERT_EQUAL_UINT32(EPOCH - EPOCH_AGE_S, epochAge.estimate_epoch);

    const SfppStore::RowAge uptimeAge = testSfpp->testStore().rowAge(
        SfppStore::RowTime{uptimeRow.rxTime, uptimeRow.timeBasis, uptimeRow.bootId, uptimeRow.ageMargin});
    TEST_ASSERT_EQUAL_UINT32(UPTIME_AGE_S, uptimeAge.age);
    TEST_ASSERT_EQUAL_UINT32(kTimeMarginS, uptimeAge.margin);
    TEST_ASSERT_FALSE(uptimeAge.has_epoch);
    TEST_ASSERT_TRUE(uptimeAge.has_reference);
    TEST_ASSERT_EQUAL_UINT32(EPOCH - UPTIME_AGE_S, uptimeAge.estimate_epoch);

    const SfppStore::RowAge bootAge =
        testSfpp->testStore().rowAge(SfppStore::RowTime{ageRow.rxTime, ageRow.timeBasis, ageRow.bootId, ageRow.ageMargin});
    TEST_ASSERT_EQUAL_UINT32(BOOT_AGE_S, bootAge.age);
    TEST_ASSERT_EQUAL_UINT32(kTimeMarginS, bootAge.margin);
    TEST_ASSERT_FALSE(bootAge.has_epoch);
    TEST_ASSERT_TRUE(bootAge.has_reference);
    TEST_ASSERT_EQUAL_UINT32(EPOCH - BOOT_AGE_S, bootAge.estimate_epoch);
}

// --- row cap ---

// The owner's cap keeps the newest rows and evicts the oldest first.
void test_row_cap_evicts_the_oldest_rows()
{
    constexpr uint32_t EPOCH = 1800000000;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();
    setRowCap(3);

    const char *texts[] = {"cap oldest", "cap old", "cap middle", "cap new", "cap newest"};
    for (uint32_t i = 0; i < 5; i++)
        ingestAtAge(TEXT_ID + i, texts[i], 5000 - i * 500);

    std::vector<uint8_t> root = mappingRoot();
    testSfpp->runOnce();

    TEST_ASSERT_EQUAL_UINT32(3, testSfpp->testStore().countCanonObjects(root.data(), root.size()));
    StoredRow row;
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID + 1, row));
    for (uint32_t i = 2; i < 5; i++)
        TEST_ASSERT_TRUE(readStoredRow(TEXT_ID + i, row));
}

// No cap is the default: time retention stays the only limit.
void test_row_cap_is_off_by_default()
{
    constexpr uint32_t EPOCH = 1800000000;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();
    setRowCap(0);

    for (uint32_t i = 0; i < 5; i++)
        ingestAtAge(TEXT_ID + i, "uncapped", 4000 - i * 500);

    std::vector<uint8_t> root = mappingRoot();
    testSfpp->runOnce();
    TEST_ASSERT_EQUAL_UINT32(5, testSfpp->testStore().countCanonObjects(root.data(), root.size()));
}

// An evicted row still contributes to the window summary, so a peer sees the set as matched.
void test_evicted_hash_is_counted_matched_in_the_summary()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t WINDOW_S = 24 * 60 * 60;
    constexpr uint32_t MARGIN_S = 300;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();
    setRowCap(2);

    for (uint32_t i = 0; i < 4; i++)
        ingestAtAge(TEXT_ID + i, "summary capped", 4000 - i * 500);

    std::vector<uint8_t> root = mappingRoot();
    sfppsr::BucketSummary before(8);
    TEST_ASSERT_TRUE(testSfpp->testStore().buildWindowSummary(root.data(), root.size(), 8, WINDOW_S, MARGIN_S, before));
    TEST_ASSERT_EQUAL_UINT32(4, before.count());

    testSfpp->runOnce();

    sfppsr::BucketSummary after(8);
    TEST_ASSERT_TRUE(testSfpp->testStore().buildWindowSummary(root.data(), root.size(), 8, WINDOW_S, MARGIN_S, after));
    TEST_ASSERT_EQUAL_UINT32(2, testSfpp->testStore().countCanonObjects(root.data(), root.size()));
    TEST_ASSERT_EQUAL_UINT32(before.count(), after.count());
    TEST_ASSERT_EQUAL_UINT64(before.checksum(), after.checksum());
}

// The settled set has no fixed count cap: every eviction stays in the summary until retention
// removes it, so a long run cannot lose an entry at an arbitrary count.
void test_settled_entries_are_not_capped_at_a_hundred_and_twenty_eight()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t WINDOW_S = 24 * 60 * 60;
    constexpr uint32_t MARGIN_S = 300;
    constexpr uint32_t ROWS = 150;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();
    setRowCap(1);

    for (uint32_t i = 0; i < ROWS; i++)
        ingestAtAge(TEXT_ID + i, "uncapped settled", 1000 + i * 10);

    std::vector<uint8_t> root = mappingRoot();
    // The cap now evicts a bounded batch per tick, so a large store reaches the cap over several.
    for (uint32_t i = 0; i < 20 && testSfpp->testStore().countCanonObjects(root.data(), root.size()) > 1; i++)
        testSfpp->runOnce();

    TEST_ASSERT_EQUAL_UINT32(1, testSfpp->testStore().countCanonObjects(root.data(), root.size()));
    sfppsr::BucketSummary summary(256);
    TEST_ASSERT_TRUE(testSfpp->testStore().buildWindowSummary(root.data(), root.size(), 256, WINDOW_S, MARGIN_S, summary));
    TEST_ASSERT_EQUAL_UINT32(ROWS, summary.count());
}

// A settled entry is written to the archive only when the node has a proper clock; one made without
// one stays in memory, so a restart cannot resurrect it with a guessed time.
void test_only_settled_entries_made_with_good_time_survive_a_restart()
{
    constexpr uint32_t EPOCH = 1800000000;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();
    TEST_ASSERT_TRUE(ingestOneText("settled root"));
    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());

    const pinsketch::Element goodId = 0x2001;
    const pinsketch::Element badId = 0x2002;
    const SfppStore::RowTime goodTime = testSfpp->testStore().nowTime();
    testSfpp->testStore().settleHole(root.data(), root.size(), goodId, 11, SfppStore::SettledReason::Quarantined, goodTime);

    setTestClock(RTCQualityNone, 0, 6000);
    const SfppStore::RowTime badTime = testSfpp->testStore().nowTime();
    testSfpp->testStore().settleHole(root.data(), root.size(), badId, 12, SfppStore::SettledReason::Quarantined, badTime);

    setTestClock(RTCQualityNTP, EPOCH + 3600, 9600);
    recreateModule();
    TEST_ASSERT_TRUE(
        testSfpp->testStore().hasSettledHole(root.data(), root.size(), goodId, SfppStore::SettledReason::Quarantined));
    TEST_ASSERT_FALSE(
        testSfpp->testStore().hasSettledHole(root.data(), root.size(), badId, SfppStore::SettledReason::Quarantined));
}

// An entry whose time is uptime-based (a row first heard before the clock arrived) is not written,
// even with a proper clock now: its stamp belongs to this boot and would mis-age after a restart.
void test_settled_entry_with_an_uptime_stamp_is_not_persisted()
{
    constexpr uint32_t EPOCH = 1800000000;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();
    TEST_ASSERT_TRUE(ingestOneText("uptime root"));
    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());

    const pinsketch::Element uptimeId = 0x2201;
    SfppStore::RowTime uptimeTime = testSfpp->testStore().nowTime();
    uptimeTime.basis = kTimeBasisUptime;
    uptimeTime.stamp = 4000;
    testSfpp->testStore().settleHole(root.data(), root.size(), uptimeId, 31, SfppStore::SettledReason::Quarantined, uptimeTime);
    TEST_ASSERT_TRUE(
        testSfpp->testStore().hasSettledHole(root.data(), root.size(), uptimeId, SfppStore::SettledReason::Quarantined));

    recreateModule();
    TEST_ASSERT_FALSE(
        testSfpp->testStore().hasSettledHole(root.data(), root.size(), uptimeId, SfppStore::SettledReason::Quarantined));
}

// Loading the persisted set drops anything already past the archive's retention, exactly as the row
// trim would.
void test_settled_entries_past_retention_are_dropped_at_load()
{
    constexpr uint32_t EPOCH = 1800000000;
    const uint32_t retentionS = portduino_config.sfpp_retention_hours * 60 * 60;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();
    TEST_ASSERT_TRUE(ingestOneText("retention root"));
    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());

    const pinsketch::Element oldId = 0x2101;
    const pinsketch::Element freshId = 0x2102;
    SfppStore::RowTime now = testSfpp->testStore().nowTime();
    SfppStore::RowTime old = now;
    old.stamp -= retentionS + 60;
    SfppStore::RowTime fresh = now;
    fresh.stamp -= 600;
    // The fresh one first, so the old one's own settle does not prune it before the restart.
    testSfpp->testStore().settleHole(root.data(), root.size(), freshId, 22, SfppStore::SettledReason::Quarantined, fresh);
    testSfpp->testStore().settleHole(root.data(), root.size(), oldId, 21, SfppStore::SettledReason::Quarantined, old);

    recreateModule();
    TEST_ASSERT_FALSE(
        testSfpp->testStore().hasSettledHole(root.data(), root.size(), oldId, SfppStore::SettledReason::Quarantined));
    TEST_ASSERT_TRUE(
        testSfpp->testStore().hasSettledHole(root.data(), root.size(), freshId, SfppStore::SettledReason::Quarantined));
}

// With a proper clock the settled set is persisted: a restart keeps an evicted row settled, so the
// summary still counts it.
void test_evicted_row_stays_settled_across_a_restart()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t WINDOW_S = 24 * 60 * 60;
    constexpr uint32_t MARGIN_S = 300;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();
    setRowCap(1);
    ingestAtAge(TEXT_ID, "kept", 1000);
    ingestAtAge(TEXT_ID + 1, "evicted", 2000);

    std::vector<uint8_t> root = mappingRoot();
    testSfpp->runOnce(); // the cap evicts the older row and settles it
    TEST_ASSERT_EQUAL_UINT32(1, testSfpp->testStore().countCanonObjects(root.data(), root.size()));
    sfppsr::BucketSummary before(8);
    TEST_ASSERT_TRUE(testSfpp->testStore().buildWindowSummary(root.data(), root.size(), 8, WINDOW_S, MARGIN_S, before));
    TEST_ASSERT_EQUAL_UINT32(2, before.count());

    recreateModule(); // restart on the same store file
    sfppsr::BucketSummary after(8);
    TEST_ASSERT_TRUE(testSfpp->testStore().buildWindowSummary(root.data(), root.size(), 8, WINDOW_S, MARGIN_S, after));
    TEST_ASSERT_EQUAL_UINT32(2, after.count());
}

// A row stays out of the window while its own clock margin reaches past the far edge.
void test_window_summary_respects_a_widened_row_margin()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t WINDOW_S = 24 * 60 * 60;
    constexpr uint32_t MARGIN_S = 300;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();

    const PacketId ids[] = {TEXT_ID + 0x340, TEXT_ID + 0x341, TEXT_ID + 0x342};
    const char *texts[] = {"settled", "crosses", "widened"};
    const uint32_t ages[] = {WINDOW_S - 1000, WINDOW_S - 100, WINDOW_S - 2000};
    for (int i = 0; i < 3; i++)
        ingestAtAge(ids[i], texts[i], ages[i]);
    setStoredMargin(ids[2], 1800); // row margin 2100; age + margin passes the far edge

    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());

    sfppsr::BucketSummary summary(8);
    TEST_ASSERT_TRUE(testSfpp->testStore().buildWindowSummary(root.data(), root.size(), 8, WINDOW_S, MARGIN_S, summary));
    TEST_ASSERT_EQUAL_UINT32(1, summary.count());

    StoredRow row;
    TEST_ASSERT_TRUE(readStoredRow(ids[0], row));
    TEST_ASSERT_EQUAL_UINT64(row.checksum, summary.checksum());

    std::vector<pinsketch::Element> windowIds;
    TEST_ASSERT_TRUE(testSfpp->testStore().collectWindowIds(root.data(), root.size(), WINDOW_S, MARGIN_S, windowIds));
    TEST_ASSERT_EQUAL_UINT(1, windowIds.size());
    TEST_ASSERT_EQUAL_UINT64(row.shortId, windowIds[0]);
}

// A row with no time reference has no elapsed-age estimate: it is never compared, and age 0
// keeps it out of the retention trim as before.
void test_window_summary_excludes_a_row_with_no_time_reference()
{
    constexpr uint32_t WINDOW_S = 24 * 60 * 60;
    setTestClock(RTCQualityNone, 0, 5000);
    recreateModule();
    TEST_ASSERT_TRUE(ingestOneText("no time reference"));

    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());

    sfppsr::BucketSummary summary(8);
    TEST_ASSERT_FALSE(testSfpp->testStore().buildWindowSummary(root.data(), root.size(), 8, WINDOW_S, 0, summary));
    TEST_ASSERT_EQUAL_UINT32(0, summary.count());

    std::vector<pinsketch::Element> windowIds;
    TEST_ASSERT_FALSE(testSfpp->testStore().collectWindowIds(root.data(), root.size(), WINDOW_S, 0, windowIds));
    TEST_ASSERT_TRUE(windowIds.empty());

    testSfpp->testStore().trimCanonByRetention(root.data(), root.size());
    TEST_ASSERT_EQUAL_UINT32(1, testSfpp->testStore().countCanonObjects(root.data(), root.size()));
}

// A row with no clock reference is still trimmed at the retention horizon from when it was stored: a
// restart without a clock dates a previous boot's epoch row from the last epoch the store saw.
void test_undatable_row_is_trimmed_at_its_stored_age()
{
    constexpr uint32_t EPOCH = 1800000000;
    constexpr uint32_t RETENTION_S = 48 * 60 * 60;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();
    ingestAtAge(TEXT_ID, "undatable old", RETENTION_S + 100);
    ingestAtAge(TEXT_ID + 1, "undatable fresh", 100);

    setTestClock(RTCQualityNone, 0, 0); // restart with no clock: the epoch row has no current reference
    recreateModule();
    std::vector<uint8_t> root = mappingRoot();
    testSfpp->testStore().trimCanonByRetention(root.data(), root.size());

    StoredRow row;
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID, row));
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID + 1, row));
}

// A row no clock can date is evicted before a row that still has an age, even when it is younger.
void test_undatable_row_is_evicted_before_datable_rows()
{
    constexpr uint32_t EPOCH = 1800000000;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();
    setRowCap(2);                           // before the rows, so the reload cannot move the root under them
    ingestAtAge(TEXT_ID, "undatable", 100); // an epoch row

    setTestClock(RTCQualityNone, 0, 3000); // restart with no clock
    recreateModule();
    ingestUptimeAtAge(TEXT_ID + 1, "uptime old", 1000);
    ingestUptimeAtAge(TEXT_ID + 2, "uptime older", 2000);

    std::vector<uint8_t> root = mappingRoot();
    testSfpp->testStore().trimCanonByRetention(root.data(), root.size());
    testSfpp->testStore().enforceRowCap(root.data(), root.size());

    StoredRow row;
    TEST_ASSERT_FALSE(readStoredRow(TEXT_ID, row)); // dateless, evicted first
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID + 1, row));
    TEST_ASSERT_TRUE(readStoredRow(TEXT_ID + 2, row));
}

void loop() {}

// SF++ deadlines run on the monotonic clock, not on Time::getMillis(), which follows the wall clock on
// Linux and jumps with an NTP step.
void test_sfpp_schedule_clock_is_monotonic()
{
    const uint32_t testNow = Time::getMillis();
    Time::useRealClock();
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint32_t monotonicMs = (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
    const uint32_t sfppMs = SfppClock().monoNowMs();
    Time::setTestMillis(testNow);
    TEST_ASSERT_TRUE((uint32_t)(sfppMs - monotonicMs) < 1000);
}

// The seam's monotonic and boot reads are the same kernel timebases the free helpers used.
void test_clock_reads_the_kernel_timebases()
{
    const uint32_t testNow = Time::getMillis();
    Time::useRealClock();
    SfppClock clock;
    struct timespec mono;
    clock_gettime(CLOCK_MONOTONIC, &mono);
    const uint32_t monoMs = (uint32_t)((uint64_t)mono.tv_sec * 1000u + (uint64_t)mono.tv_nsec / 1000000u);
    const uint32_t seamMs = clock.monoNowMs();
    struct timespec boot;
#ifdef CLOCK_BOOTTIME
    clock_gettime(CLOCK_BOOTTIME, &boot);
#else
    clock_gettime(CLOCK_MONOTONIC, &boot);
#endif
    const uint32_t bootS = (uint32_t)boot.tv_sec;
    const uint32_t seamUptime = clock.uptimeSecs();
    Time::setTestMillis(testNow);
    TEST_ASSERT_TRUE((uint32_t)(seamMs - monoMs) < 1000);
    TEST_ASSERT_TRUE((uint32_t)(seamUptime - bootS) <= 1);
}

// The seam follows the test clock, so no timestamp or deadline in a test reads the real time.
void test_clock_follows_the_test_clock()
{
    Time::resetMonotonicForTests();
    Time::setTestMillis(123456);
    SfppClock clock;
    TEST_ASSERT_EQUAL_UINT32(123456, clock.monoNowMs());
    TEST_ASSERT_EQUAL_UINT32(123, clock.uptimeSecs());
    TEST_ASSERT_TRUE(clock.elapsed(123456 - 5001, 5000));
    TEST_ASSERT_FALSE(clock.elapsed(123456 - 4999, 5000));
}

// elapsed() compares a difference, so a deadline set just before the 32-bit millis wrap still
// elapses just after it.
void test_clock_elapsed_across_a_32_bit_wrap()
{
    constexpr uint32_t SINCE_MS = 0xFFFFF000u;
    constexpr uint32_t INTERVAL_MS = 5000;
    Time::resetMonotonicForTests();
    SfppClock clock;
    Time::setTestMillis(SINCE_MS);
    TEST_ASSERT_FALSE(clock.elapsed(SINCE_MS, INTERVAL_MS));
    Time::setTestMillis(0x00000387u); // 4999 ms after SINCE_MS, across the wrap
    TEST_ASSERT_FALSE(clock.elapsed(SINCE_MS, INTERVAL_MS));
    Time::setTestMillis(0x00000388u); // exactly 5000 ms
    TEST_ASSERT_TRUE(clock.elapsed(SINCE_MS, INTERVAL_MS));
    Time::setTestMillis(0x00000500u);
    TEST_ASSERT_TRUE(clock.elapsed(SINCE_MS, INTERVAL_MS));
}

// The wall seam keeps the two RTC thresholds apart: a proper clock stamps rows, device time only ages.
void test_clock_wall_reads_follow_the_rtc_quality()
{
    constexpr uint32_t EPOCH = 1800000000;
    SfppClock clock;
    setTestClock(RTCQualityNone, 0, 5000);
    TEST_ASSERT_EQUAL_UINT32(0, clock.wallNowS());
    TEST_ASSERT_EQUAL_UINT32(0, clock.epochNowS());

    setTestClock(RTCQualityDevice, EPOCH, 5000);
    TEST_ASSERT_EQUAL_UINT32(0, clock.wallNowS());
    TEST_ASSERT_EQUAL_UINT32(EPOCH, clock.epochNowS());

    setTestClock(RTCQualityNTP, EPOCH + 60, 5000);
    TEST_ASSERT_EQUAL_UINT32(EPOCH + 60, clock.wallNowS());
    TEST_ASSERT_EQUAL_UINT32(EPOCH + 60, clock.epochNowS());
}

// A database that cannot be opened turns SF++ off instead of stopping the daemon: the module is
// constructed, wants no packets and sends nothing.
void test_unopenable_database_disables_sfpp_and_keeps_running()
{
    delete testSfpp;
    portduino_config.sfpp_db_path = dbDir + "/missing-subdirectory/";
    testSfpp = new TestSfppModule();
    portduino_config.sfpp_db_path = dbDir + "/";
    TEST_ASSERT_FALSE(testSfpp->testStore().usable());

    meshtastic_MeshPacket text = meshtastic_MeshPacket_init_zero;
    text.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    text.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    TEST_ASSERT_FALSE(testSfpp->wantPacket(&text));
    testRouter->sent.clear();
    testSfpp->runOnce();
    TEST_ASSERT_EQUAL_UINT(0, testRouter->sent.size());
}

// A database file that cannot be written opens read-only; SF++ turns off instead of writing into it
// or stopping the daemon.
void test_read_only_database_disables_sfpp_and_keeps_running()
{
    delete testSfpp;
    testSfpp = nullptr;
    TEST_ASSERT_EQUAL_INT(0, chmod(dbFile().c_str(), 0444));
    testSfpp = new TestSfppModule();
    TEST_ASSERT_FALSE(testSfpp->testStore().usable());
    TEST_ASSERT_EQUAL_INT(0, chmod(dbFile().c_str(), 0644));

    meshtastic_MeshPacket text = meshtastic_MeshPacket_init_zero;
    text.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    text.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    TEST_ASSERT_FALSE(testSfpp->wantPacket(&text));
    testRouter->sent.clear();
    testSfpp->runOnce();
    TEST_ASSERT_EQUAL_UINT(0, testRouter->sent.size());
}

// A store whose directory cannot be written opens but cannot record its schema version; SF++ turns
// off rather than running against an unversioned store.
void test_unwritable_store_disables_sfpp_when_the_schema_cannot_be_stamped()
{
    delete testSfpp;
    testSfpp = nullptr;
    TEST_ASSERT_EQUAL_INT(0, chmod(dbDir.c_str(), 0555));
    testSfpp = new TestSfppModule();
    TEST_ASSERT_FALSE(testSfpp->testStore().usable());
    TEST_ASSERT_EQUAL_INT(0, chmod(dbDir.c_str(), 0700));
}

// A table that cannot be created turns SF++ off instead of leaving a half-built store stamped current.
void test_failed_table_create_disables_sfpp()
{
    delete testSfpp;
    testSfpp = nullptr;
    std::remove(dbFile().c_str());
    std::remove((dbFile() + "-journal").c_str());

    sqlite3 *db = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(dbFile().c_str(), &db));
    const std::string sql = "create table base(a); create index channel_messages on base(a); pragma user_version = " +
                            std::to_string(StoreForwardPlusPlusModule::kSchemaVersion) + ";";
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr));
    sqlite3_close(db);

    testSfpp = new TestSfppModule();
    TEST_ASSERT_FALSE(testSfpp->testStore().usable());
}

// A statement that cannot be prepared turns SF++ off rather than turning every later use into a
// silent no-op.
void test_failed_statement_prepare_disables_sfpp()
{
    delete testSfpp;
    testSfpp = nullptr;
    std::remove(dbFile().c_str());
    std::remove((dbFile() + "-journal").c_str());

    sqlite3 *db = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(dbFile().c_str(), &db));
    const std::string sql =
        "create table settled(bogus int); pragma user_version = " + std::to_string(StoreForwardPlusPlusModule::kSchemaVersion) +
        ";";
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr));
    sqlite3_close(db);

    testSfpp = new TestSfppModule();
    TEST_ASSERT_FALSE(testSfpp->testStore().usable());
}

// A mapping row whose root blob is shorter than a full hash is refused instead of copying past it.
void test_lookup_of_a_short_root_blob_is_refused()
{
    sqlite3 *db = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(dbFile().c_str(), &db));
    sqlite3_stmt *stmt = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(db,
                                                        "insert into mappings (chain_type, identifier, root_hash) "
                                                        "values (0, 0, ?);",
                                                        -1, &stmt, nullptr));
    uint8_t partial[4] = {0x11, 0x22, 0x33, 0x44};
    const uint8_t shortRoot[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    sqlite3_bind_blob(stmt, 1, shortRoot, sizeof(shortRoot), SQLITE_STATIC);
    TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(stmt));
    sqlite3_finalize(stmt);
    sqlite3_close(db);

    uint8_t full[SFPP_HASH_SIZE] = {0};
    TEST_ASSERT_FALSE(testSfpp->testStore().lookUpFullRootHash(partial, sizeof(partial), full));
}

// A scratch row whose stored hash is shorter than a full hash is skipped instead of comparing or
// copying past the blob.
void test_scratch_reader_skips_a_short_stored_hash()
{
    const std::vector<uint8_t> root(SFPP_HASH_SIZE, 0xAB);
    sqlite3 *db = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(dbFile().c_str(), &db));
    sqlite3_stmt *stmt = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                          sqlite3_prepare_v2(db,
                                             "insert into local_messages (destination, sender, packet_id, root_hash, "
                                             "encrypted_bytes, message_hash, rx_time, time_basis, boot_id, age_margin) "
                                             "values (?, ?, ?, ?, ?, ?, ?, 0, 0, 0);",
                                             -1, &stmt, nullptr));
    const uint8_t cipher[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    const uint8_t shortHash[4] = {0x01, 0x02, 0x03, 0x04};
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)NODENUM_BROADCAST);
    sqlite3_bind_int64(stmt, 2, (sqlite3_int64)REMOTE_NODE);
    sqlite3_bind_int64(stmt, 3, 0x4242);
    sqlite3_bind_blob(stmt, 4, root.data(), (int)root.size(), SQLITE_STATIC);
    sqlite3_bind_blob(stmt, 5, cipher, sizeof(cipher), SQLITE_STATIC);
    sqlite3_bind_blob(stmt, 6, shortHash, sizeof(shortHash), SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 7, (sqlite3_int64)Time::getMillis() / 1000);
    TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(stmt));
    sqlite3_finalize(stmt);
    sqlite3_close(db);

    std::vector<SfppStore::ScratchRow> matches;
    std::vector<std::vector<uint8_t>> corrupt;
    std::vector<pinsketch::Element> ids;
    testSfpp->testStore().collectScratchMatches(root.data(), 0, ids, matches, corrupt);
    TEST_ASSERT_TRUE(matches.empty());
    TEST_ASSERT_TRUE(corrupt.empty());
}

// Without a clock, a recovered object older than this OS boot is kept as its age when the boot began,
// not refused as implausible.
void test_object_older_than_the_boot_is_dated_without_a_clock()
{
    setTestClock(RTCQualityNone, 0, 600); // up ten minutes, no clock
    recreateModule();
    SfppStore::RowTime t;
    TEST_ASSERT_TRUE(testSfpp->testStore().timeFromAge(40000, t));
    TEST_ASSERT_EQUAL_UINT8(2, t.basis); // the age at the restart that stamped it
    TEST_ASSERT_EQUAL_UINT32(40000, testSfpp->testStore().rowAge(t).age);
}

// A settled entry read back from disk with a boot-relative stamp is dropped: only an epoch stamp ages
// correctly across a restart, and a store written before that rule may still hold one.
void test_boot_relative_settled_entry_on_disk_is_not_loaded()
{
    constexpr uint32_t EPOCH = 1800000000;
    setTestClock(RTCQualityNTP, EPOCH, 5000);
    recreateModule();
    TEST_ASSERT_TRUE(ingestOneText("disk root"));
    std::vector<uint8_t> root = mappingRoot();
    TEST_ASSERT_EQUAL_UINT(SFPP_HASH_SIZE, root.size());

    const pinsketch::Element id = 0x2202;
    SfppStore::RowTime epochTime = testSfpp->testStore().nowTime();
    testSfpp->testStore().settleHole(root.data(), root.size(), id, 31, SfppStore::SettledReason::Quarantined, epochTime);
    sqlite3 *db = nullptr;
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(dbFile().c_str(), &db));
    TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(db, "update settled set time_basis=1;", nullptr, nullptr, nullptr));
    sqlite3_close(db);

    recreateModule();
    TEST_ASSERT_FALSE(testSfpp->testStore().hasSettledHole(root.data(), root.size(), id, SfppStore::SettledReason::Quarantined));
}

void setup()
{
    initializeTestEnvironment();

    UNITY_BEGIN();
    RUN_TEST(test_ingestStoresTextWithoutPlaintext);
    RUN_TEST(test_liveCaptureMarksVerifiedText);
    RUN_TEST(test_liveCaptureMarksUnsignedText);
    RUN_TEST(test_liveCaptureMarksTooLongText);
    RUN_TEST(test_liveAeadOverlongTextIsAeadNotTooLong);
    RUN_TEST(test_text_is_canonical_without_stratum0);
    RUN_TEST(test_default_config_has_no_stratum0);
    RUN_TEST(test_archive_keeps_one_object_for_two_ciphertexts);
    RUN_TEST(test_sender_copy_moves_the_content_bucket);
    RUN_TEST(test_relay_copy_does_not_replace_the_sender_copy);
    RUN_TEST(test_identity_collision_never_adds_a_second_row);
    RUN_TEST(test_recovered_item_with_the_same_identity_is_one_object);
    RUN_TEST(test_live_text_keeps_one_object_for_two_ciphertexts);
    RUN_TEST(test_one_text_under_two_ciphertexts_is_one_canonical_row);
    RUN_TEST(test_archives_that_heard_different_copies_converge);
    RUN_TEST(test_different_plaintexts_under_one_identity_are_not_merged);
    RUN_TEST(test_scratch_collision_across_buckets_is_not_promoted);
    RUN_TEST(test_storedMessageHashMatchesTheFrameHash);
    RUN_TEST(test_oldStoreForwardRequestGetsNoReply);
    RUN_TEST(test_adoptedBroadcastTextIsStoredUnsigned);
    RUN_TEST(test_oldVersionStoreIsSetAsideAndNewRowsAreUnsigned);
    RUN_TEST(test_storeIsStampedAndKeptAcrossRestart);
    RUN_TEST(test_unstampedStoreIsMovedAsideAndStartsEmpty);
    RUN_TEST(test_root_is_derived_on_two_archives_without_stratum0);
    RUN_TEST(test_root_changes_when_the_channel_identity_changes);
    RUN_TEST(test_stale_mapping_moves_the_store_aside);
    RUN_TEST(test_channel_change_moves_the_v2_store_aside);
    RUN_TEST(test_two_channels_sharing_a_hash_keep_two_mappings);
    RUN_TEST(test_stored_row_carries_the_content_bucket);
    RUN_TEST(test_content_summary_matches_for_the_same_holding);
    RUN_TEST(test_versionOneStoreIsMovedAside);
    RUN_TEST(test_noClockIngestAndServe);
    RUN_TEST(test_meshTimeOnlyIngestStaysBootRelative);
    RUN_TEST(test_receivedAgeIsKept);
    RUN_TEST(test_textOnAHashSharingSecondaryChannelIsNotArchived);
    RUN_TEST(test_localTextToOneNodeIsNotArchived);
    RUN_TEST(test_channelStatsCountTextsPerChannelAndOpaquePackets);
    RUN_TEST(test_healOnFirstProperClockDoesNotTrim);
    RUN_TEST(test_restartKeepsAgeWithWidenedMargin);
    RUN_TEST(test_unknownDowntimeMarginIsCapped);
    RUN_TEST(test_mixedBasesTrimCorrectly);
    RUN_TEST(test_futureLookingAgeIsRejected);

    RUN_TEST(test_v3StoreIsMovedAside);
    RUN_TEST(test_mapping_column_keeps_its_stored_name);
    RUN_TEST(test_retention_hours_trim_at_the_configured_age);
    RUN_TEST(test_window_summary_spans_content_buckets);
    RUN_TEST(test_window_summary_stops_at_window_and_margin);
    RUN_TEST(test_window_ids_match_the_summary);
    RUN_TEST(test_store_size_counts_rows_not_just_the_window);
    RUN_TEST(test_age_at_the_retention_plus_margin_bound);
    RUN_TEST(test_store_rows_across_time_bases_and_settled_reasons);
    RUN_TEST(test_store_stamps_the_time_basis_of_each_row);
    RUN_TEST(test_store_row_age_margin_and_estimate_for_each_basis);
    RUN_TEST(test_row_cap_evicts_the_oldest_rows);
    RUN_TEST(test_row_cap_is_off_by_default);
    RUN_TEST(test_evicted_hash_is_counted_matched_in_the_summary);
    RUN_TEST(test_settled_entries_are_not_capped_at_a_hundred_and_twenty_eight);
    RUN_TEST(test_only_settled_entries_made_with_good_time_survive_a_restart);
    RUN_TEST(test_settled_entries_past_retention_are_dropped_at_load);
    RUN_TEST(test_settled_entry_with_an_uptime_stamp_is_not_persisted);
    RUN_TEST(test_evicted_row_stays_settled_across_a_restart);
    RUN_TEST(test_window_summary_respects_a_widened_row_margin);
    RUN_TEST(test_window_summary_excludes_a_row_with_no_time_reference);
    RUN_TEST(test_undatable_row_is_trimmed_at_its_stored_age);
    RUN_TEST(test_undatable_row_is_evicted_before_datable_rows);
    RUN_TEST(test_sfpp_schedule_clock_is_monotonic);
    RUN_TEST(test_clock_reads_the_kernel_timebases);
    RUN_TEST(test_clock_follows_the_test_clock);
    RUN_TEST(test_clock_elapsed_across_a_32_bit_wrap);
    RUN_TEST(test_clock_wall_reads_follow_the_rtc_quality);
    RUN_TEST(test_unopenable_database_disables_sfpp_and_keeps_running);
    RUN_TEST(test_read_only_database_disables_sfpp_and_keeps_running);
    RUN_TEST(test_unwritable_store_disables_sfpp_when_the_schema_cannot_be_stamped);
    RUN_TEST(test_failed_table_create_disables_sfpp);
    RUN_TEST(test_failed_statement_prepare_disables_sfpp);
    RUN_TEST(test_lookup_of_a_short_root_blob_is_refused);
    RUN_TEST(test_scratch_reader_skips_a_short_stored_hash);
    RUN_TEST(test_object_older_than_the_boot_is_dated_without_a_clock);
    RUN_TEST(test_boot_relative_settled_entry_on_disk_is_not_loaded);
    sqlite3_shutdown();
    exit(UNITY_END());
}

#endif // ARCH_PORTDUINO && !ARCH_PORTDUINO_WASM && !MESHTASTIC_EXCLUDE_SFPP