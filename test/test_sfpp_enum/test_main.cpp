/*
 * Native coverage for the SF++ repair exchange (adverts, listings, item requests and frames) in
 * src/modules/Native and the wire helpers in src/sfpp.
 *
 * Two in-process archives share one channel root: the provider ingests texts; the learner is built
 * from a file copy of the provider's store with objects removed. The test routes the captured
 * packets between the module instances, which is the on-air exchange without a radio.
 *
 * What is pinned:
 *   - a matching advert sends nothing (d = 0);
 *   - a learner missing d = 1, 4, 16 or three middle objects converges through
 *     ENUM_REQUEST -> ENUM_PROVIDE -> ITEM_REQUEST -> ITEM_FRAME, with the exact message counts;
 *   - a short-ID collision (two objects, one short ID) is resolved by requesting the shared IDs and
 *     serving every stored row for them;
 *   - a collision that cannot resolve is probed once, logged, and suppressed until the advert
 *     changes, instead of re-running forever.
 *
 * The regression guarded: if the advert, the listing exchange or the by-short-ID object lookup
 * stops working, an archive silently never catches up while every other suite still passes.
 */

#include "configuration.h" // first: the portduino runner links setup()/loop()

#include "TestUtil.h"
#include "UptimeClock.h"
#include "airtime.h"
#include "gps/RTC.h"
#include "mesh/Channels.h"
#include "mesh/CryptoEngine.h"
#include "mesh/MeshRadio.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "mesh/RadioInterface.h"
#include "mesh/Router.h"
#include "modules/Native/SfppHoleLedger.h"
#include "modules/Native/SfppInternal.h"
#include "modules/Native/StoreForwardPlusPlus.h"
#include "modules/RoutingModule.h"
#include "platform/portduino/PortduinoGlue.h"
#include "sfpp/SfppFrame.h"
#include "sfpp/SketchIndex.h"
#include "sfpp/SketchWire.h"
#include "sfpp_fixture.h"
#include "support/MockMeshService.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sqlite3.h>
#include <string>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <unity.h>
#include <vector>

#if ARCH_PORTDUINO && !ARCH_PORTDUINO_WASM && !MESHTASTIC_EXCLUDE_SFPP

namespace
{
constexpr NodeNum PROVIDER_NODE = 0x11112222;
constexpr NodeNum LEARNER_NODE = 0x33334444;
constexpr NodeNum LEARNER2_NODE = 0x44445555;
constexpr NodeNum SENDER_NODE = 0x55556666;
constexpr NodeNum UNKNOWN_NODE = 0x88889999;
constexpr PacketId BASE_ID = 0x1000;

// The stored auth_class values, by number so the schema is pinned independently of the C++ enum.
constexpr int kAuthVerified = 0;
constexpr int kAuthAead = 1;
constexpr int kAuthUnsigned = 2;
constexpr int kAuthTooLong = 3;
constexpr int kAuthUnverifiable = 4;

// Rows older than the shared edge margin take part in a window comparison; fresh rows wait.
constexpr uint32_t TEST_EPOCH = 1800000000;
constexpr uint32_t TEST_AGE_S = 600;
constexpr uint32_t kTestAgeSlackS = 60; // the edge margin and clock steps a stored age may lose

uint32_t agedNow()
{
    const uint32_t now = getValidTime(RTCQualityNTP, true);
    return now > TEST_AGE_S ? now - TEST_AGE_S : now;
}

void setTestEpoch(uint32_t epoch)
{
    resetRTCStateForTests();
    struct timeval tv;
    tv.tv_sec = epoch;
    tv.tv_usec = 0;
    perhapsSetRTC(RTCQualityNTP, &tv);
}

AirTime *savedAirTime = nullptr;
bool airtimeSaved = false;
std::vector<std::unique_ptr<AirTime>> gateAirtimes;

// Install a real AirTime with a chosen channel utilisation. A fresh object per set keeps each
// case independent of the 60 s window it would otherwise share.
void setChannelUtil(uint32_t percent)
{
    if (!airtimeSaved) {
        savedAirTime = airTime;
        airtimeSaved = true;
    }
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();
    auto meter = std::make_unique<AirTime>();
    meter->logAirtime(RX_LOG, percent * 600); // 60 s window: 600 ms per percent
    airTime = meter.get();
    gateAirtimes.push_back(std::move(meter));
}

void restoreAirTime()
{
    airTime = savedAirTime;
    savedAirTime = nullptr;
    airtimeSaved = false;
    gateAirtimes.clear();
}

class TestNodeDB : public NodeDB
{
  public:
    // An authoritative key for a peer, as a received NodeInfo would leave it.
    void installPublicKey(NodeNum num, const uint8_t *pubKey)
    {
        meshtastic_NodeInfoLite *node = getOrCreateMeshNode(num);
        TEST_ASSERT_NOT_NULL(node);
        node->public_key.size = 32;
        memcpy(node->public_key.bytes, pubKey, 32);
    }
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

class CapturingRouter : public Router
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        if (rejectNext > 0) {
            rejectNext--;
            rejected++;
            packetPool.release(p);
            return ERRNO_NO_INTERFACES;
        }
        sent.push_back(*p);
        if (freeOnSend) {
            // A real radio takes ownership and may free the packet during send.
            packetPool.release(p);
            return ERRNO_OK;
        }
        owned.push_back(p);
        return ERRNO_OK;
    }

    std::vector<meshtastic_MeshPacket> sent;
    std::vector<meshtastic_MeshPacket *> owned;
    int rejectNext = 0;
    uint32_t rejected = 0;
    bool freeOnSend = false;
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

class TestSfppModule : public StoreForwardPlusPlusModule
{
  public:
    using StoreForwardPlusPlusModule::handleReceived;
    using StoreForwardPlusPlusModule::handleReceivedProtobuf;
    using StoreForwardPlusPlusModule::runOnce;
    using StoreForwardPlusPlusModule::wantPacket;

    meshtastic_PortNum registeredPort() const { return ourPortNum; }
    bool promiscuous() const { return isPromiscuous; }

    ProcessMessage ingest(const meshtastic_MeshPacket &mp, const meshtastic_MeshPacket *encrypted)
    {
        currentEncrypted = encrypted;
        ProcessMessage result = handleReceived(mp);
        currentEncrypted = nullptr;
        return result;
    }
};

TestNodeDB *testNodeDB;
CapturingRouter *testRouter;
MockMeshService *testService;
TestRoutingModule *testRoutingModule;
TestSfppModule *provider;
TestSfppModule *learner;
TestSfppModule *learner2;
std::string dirA;
std::string dirB;
std::string dirC;

std::string dbFile(const std::string &dir)
{
    return dir + "/storeforwardpp.db";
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

meshtastic_MeshPacket ingestText(TestSfppModule *module, NodeNum from, PacketId id, const char *text)
{
    meshtastic_MeshPacket mp = makeText(from, id, text, agedNow());
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, module->ingest(mp, &enc));
    return mp;
}

// Ingests a live text as `node`, committed to the canonical store.
meshtastic_MeshPacket ingestOn(TestSfppModule *module, NodeNum node, PacketId id, const char *text)
{
    meshtastic_MeshPacket mp = makeText(SENDER_NODE, id, text, agedNow());
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    myNodeInfo.my_node_num = node;
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, module->ingest(mp, &enc));
    return mp;
}

// Ingests a live text heard `ageS` ago, so the row can be younger than agedNow()'s 600 s.
meshtastic_MeshPacket ingestAtAge(TestSfppModule *module, NodeNum node, NodeNum from, PacketId id, const char *text,
                                  uint32_t ageS)
{
    const uint32_t now = getValidTime(RTCQualityNTP, true);
    meshtastic_MeshPacket mp = makeText(from, id, text, now > ageS ? now - ageS : 0);
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    myNodeInfo.my_node_num = node;
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, module->ingest(mp, &enc));
    return mp;
}

// Ingests a live text carrying a real XEdDSA signature over its from/id/to and Data envelope, as
// the router passes a verified text to the module.
meshtastic_MeshPacket ingestSignedText(TestSfppModule *module, NodeNum from, PacketId id, const char *text)
{
    meshtastic_MeshPacket mp = makeText(from, id, text, agedNow());
    TEST_ASSERT_TRUE(crypto->xeddsa_sign(mp.from, mp.id, mp.to, &mp.decoded, mp.decoded.xeddsa_signature.bytes));
    mp.decoded.xeddsa_signature.size = XEDDSA_SIGNATURE_SIZE;
    mp.xeddsa_signed = true;
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, module->ingest(mp, &enc));
    return mp;
}

bool openDb(const std::string &dir, sqlite3 **db)
{
    return sqlite3_open(dbFile(dir).c_str(), db) == SQLITE_OK;
}

bool copyDb(const std::string &fromDir, const std::string &toDir)
{
    sqlite3 *src = nullptr;
    sqlite3 *dst = nullptr;
    bool ok = openDb(fromDir, &src) && openDb(toDir, &dst);
    if (ok) {
        sqlite3_backup *backup = sqlite3_backup_init(dst, "main", src, "main");
        ok = backup && sqlite3_backup_step(backup, -1) == SQLITE_DONE;
        if (backup)
            sqlite3_backup_finish(backup);
    }
    if (dst)
        sqlite3_close(dst);
    if (src)
        sqlite3_close(src);
    return ok;
}

bool execSql(const std::string &dir, const char *sql)
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return false;
    const bool ok = sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(db);
    return ok;
}

// Runs one statement with up to two integer binds; -1 leaves a bind unset.
bool execBound(const std::string &dir, const char *sql, int64_t first = -1, int64_t second = -1)
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return false;
    sqlite3_stmt *stmt = nullptr;
    bool ok = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK;
    if (ok) {
        if (first >= 0)
            sqlite3_bind_int64(stmt, 1, (sqlite3_int64)first);
        if (second >= 0)
            sqlite3_bind_int64(stmt, 2, (sqlite3_int64)second);
        ok = sqlite3_step(stmt) == SQLITE_DONE;
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

bool deleteObject(const std::string &dir, const uint8_t hash[SFPP_HASH_SIZE])
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return false;
    sqlite3_stmt *stmt = nullptr;
    bool ok = sqlite3_prepare_v2(db, "delete from channel_messages where message_hash=?;", -1, &stmt, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_blob(stmt, 1, hash, SFPP_HASH_SIZE, SQLITE_STATIC);
        ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) == 1;
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

// The `count` most recently inserted objects of one content bucket. The learner is a file copy of
// the provider, so rowid order is the provider's insertion order.
bool deleteNewest(const std::string &dir, uint32_t bucket, uint32_t count)
{
    return execBound(dir,
                     "delete from channel_messages where rowid in (select rowid from channel_messages where "
                     "hex(substr(message_hash,1,1))=printf('%02X', ?) order by rowid desc limit ?);",
                     bucket, count);
}

bool deleteBucket(const std::string &dir, uint32_t bucket)
{
    return execBound(dir, "delete from channel_messages where hex(substr(message_hash,1,1))=printf('%02X', ?);", bucket);
}

// The content bucket (first message-hash byte) a stored packet was filed under, or -1 when it is not
// stored. Ingest no longer writes the legacy bucket column.
int64_t storedBucket(const std::string &dir, PacketId id)
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return -1;
    sqlite3_stmt *stmt = nullptr;
    int64_t bucket = -1;
    if (sqlite3_prepare_v2(db, "select hex(substr(message_hash,1,1)) from channel_messages where packet_id=?;", -1, &stmt,
                           nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char *hex = sqlite3_column_text(stmt, 0);
            if (hex)
                bucket = (int64_t)strtoul((const char *)hex, nullptr, 16);
        }
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return bucket;
}

// The auth_class the row for this packet was stored with, or -1 when there is no row or column.
int storedAuthClass(const std::string &dir, PacketId id)
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return -1;
    sqlite3_stmt *stmt = nullptr;
    int authClass = -1;
    if (sqlite3_prepare_v2(db, "select auth_class from channel_messages where packet_id=? limit 1;", -1, &stmt, nullptr) ==
        SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
        if (sqlite3_step(stmt) == SQLITE_ROW)
            authClass = sqlite3_column_int(stmt, 0);
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return authClass;
}

// The auth_state the row for this packet was stored with, or -1 when there is no row or column.
int storedAuthState(const std::string &dir, PacketId id)
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return -1;
    sqlite3_stmt *stmt = nullptr;
    int state = -1;
    if (sqlite3_prepare_v2(db, "select auth_state from channel_messages where packet_id=? limit 1;", -1, &stmt, nullptr) ==
        SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
        if (sqlite3_step(stmt) == SQLITE_ROW)
            state = sqlite3_column_int(stmt, 0);
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return state;
}

// True when the table carries a column of this name.
bool tableHasColumn(const std::string &dir, const char *table, const char *column)
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return true;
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
bool rowHoldsText(const std::string &dir, PacketId id, const std::string &text)
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return true;
    sqlite3_stmt *stmt = nullptr;
    bool holds = false;
    if (sqlite3_prepare_v2(db, "select * from channel_messages where packet_id=? limit 1;", -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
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

// The rx_time the row for this packet was stamped with, or 0 when it is not stored.
uint32_t storedRxTime(const std::string &dir, PacketId id)
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return 0;
    sqlite3_stmt *stmt = nullptr;
    uint32_t stamp = 0;
    if (sqlite3_prepare_v2(db, "select rx_time from channel_messages where packet_id=? limit 1;", -1, &stmt, nullptr) ==
        SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
        if (sqlite3_step(stmt) == SQLITE_ROW)
            stamp = (uint32_t)sqlite3_column_int64(stmt, 0);
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return stamp;
}

std::vector<meshtastic_MeshPacket> drainPhoneQueue()
{
    std::vector<meshtastic_MeshPacket> out;
    while (meshtastic_MeshPacket *p = testService->getForPhone()) {
        out.push_back(*p);
        testService->releaseToPool(p);
    }
    return out;
}

// The content bucket (first message-hash byte) a text would be filed under.
uint32_t textBucket(NodeNum from, PacketId id, const char *text)
{
    meshtastic_MeshPacket enc = makeEncryptedCopy(makeText(from, id, text, 0));
    uint8_t hash[SFPP_HASH_SIZE];
    sfppframe::messageHash(enc.encrypted.bytes, enc.encrypted.size, enc.to, enc.from, enc.id, hash);
    return hash[0];
}

// The first packet ID at or after `start` whose text lands in `bucket`; about 256 tries.
PacketId idForBucket(NodeNum from, const char *text, uint32_t bucket, PacketId start)
{
    for (PacketId id = start; id < start + 0x10000; id++)
        if (textBucket(from, id, text) == bucket)
            return id;
    TEST_FAIL_MESSAGE("no packet ID reaches the bucket");
    return 0;
}

// Content buckets used as a test partition (the first byte of the message hash). kBucket is the
// collision pair's own bucket; kLowBucket and kHighBucket sit below and above it for multi-partition cases.
constexpr uint32_t kLowBucket = 0x05;
constexpr uint32_t kBucket = 0x1D;
constexpr uint32_t kHighBucket = 0xC0;

struct IngestedText {
    PacketId id;
    char text[16];
    uint32_t bucket;
};
std::vector<IngestedText> ingested; // the provider's texts in insertion order
PacketId nextTextId = BASE_ID;

// The provider ingests `count` texts, each tagged with `bucket` as the test's partition tag.
void ingestIntoBucket(uint32_t bucket, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        IngestedText t;
        snprintf(t.text, sizeof(t.text), "msg %u", (unsigned)ingested.size() + 1);
        t.id = idForBucket(SENDER_NODE, t.text, bucket, nextTextId);
        t.bucket = bucket;
        nextTextId = t.id + 1;
        ingestText(provider, SENDER_NODE, t.id, t.text);
        TEST_ASSERT_EQUAL_INT64((int64_t)bucket, storedBucket(dirA, t.id));
        ingested.push_back(t);
    }
}

// The n-th (1-based) text the provider ingested, removed from `dir` by its message hash.
bool deleteIngested(const std::string &dir, uint32_t n)
{
    if (n == 0 || n > ingested.size())
        return false;
    const IngestedText &t = ingested[n - 1];
    meshtastic_MeshPacket enc = makeEncryptedCopy(makeText(SENDER_NODE, t.id, t.text, 0));
    uint8_t hash[SFPP_HASH_SIZE];
    sfppframe::messageHash(enc.encrypted.bytes, enc.encrypted.size, enc.to, enc.from, enc.id, hash);
    return deleteObject(dir, hash);
}

bool readRoot(const std::string &dir, uint8_t out[SFPP_HASH_SIZE]);
meshtastic_StoreForwardPlusPlus decodeSfpp(const meshtastic_MeshPacket &p);

// Moves a stored row's age back, so a window comparison sees it as older than the edge margin.
bool setStoredAge(const std::string &dir, PacketId id, uint32_t ageS)
{
    const uint32_t now = getValidTime(RTCQualityNTP, true);
    const uint32_t stamp = now > ageS ? now - ageS : 0;
    return execBound(dir, "update channel_messages set rx_time=?, time_basis=0, boot_id=0 where packet_id=?;", stamp, id);
}

uint32_t shortIdFor(PacketId id, const char *text)
{
    meshtastic_MeshPacket enc = makeEncryptedCopy(makeText(SENDER_NODE, id, text, 0));
    uint8_t hash[SFPP_HASH_SIZE];
    sfppframe::messageHash(enc.encrypted.bytes, enc.encrypted.size, enc.to, enc.from, enc.id, hash);
    return sfppsr::shortId(hash, sizeof(hash));
}

bool containsId(const std::vector<pinsketch::Element> &ids, uint32_t id)
{
    return std::find(ids.begin(), ids.end(), (pinsketch::Element)id) != ids.end();
}

std::vector<pinsketch::Element> listedIds(const std::vector<meshtastic_MeshPacket> &provides)
{
    std::vector<pinsketch::Element> ids;
    for (const auto &provide : provides) {
        const meshtastic_StoreForwardPlusPlus msg = decodeSfpp(provide);
        ids.insert(ids.end(), msg.sr_short_ids, msg.sr_short_ids + msg.sr_short_ids_count);
    }
    return ids;
}

struct CollisionCandidate {
    uint8_t cipher[16] = {0};
    uint8_t hash[SFPP_HASH_SIZE] = {0};
    uint32_t shortId = 0;
    uint32_t id = 0;
};

constexpr uint32_t kCollisionShortId = 0xf85c66f4; // the checked-in pair's shared short ID, below

void makeCandidate(const uint8_t cipher[16], uint32_t id, CollisionCandidate &out)
{
    memcpy(out.cipher, cipher, sizeof(out.cipher));
    out.id = id;
    sfppframe::messageHash(out.cipher, sizeof(out.cipher), NODENUM_BROADCAST, SENDER_NODE, out.id, out.hash);
    out.shortId = sfppsr::shortId(out.hash, sizeof(out.hash));
    // A wrong checked-in pair fails here, plainly, rather than in the exchanges that rely on it.
    TEST_ASSERT_EQUAL_HEX32(kCollisionShortId, out.shortId);
    TEST_ASSERT_EQUAL_UINT32(kBucket, out.hash[0]);
}

// A real pair sharing a truncated short ID and a content bucket, found offline by a birthday search
// over the 16-byte message hash and checked in: the reassembler recomputes both from the ciphertext,
// so forced columns could not survive the trip. Each is a text Data ("000001533cf7" and "00000016f36e") from
// SENDER_NODE, AES-CTR encrypted under the default primary key, so it passes the channel filing
// check. Both hash to shortId 0xf85c66f4 in content bucket 0x1D; makeCandidate asserts it.
const uint8_t kCollisionACipher[16] = {0xbd, 0x3a, 0x8d, 0x2b, 0xf7, 0x07, 0x6b, 0x28,
                                       0xb0, 0xd0, 0x78, 0xcf, 0xce, 0x61, 0xa4, 0xb4};
const uint8_t kCollisionBCipher[16] = {0x65, 0x0a, 0x1b, 0xea, 0x94, 0x31, 0xd2, 0x3e,
                                       0x1d, 0xb0, 0xc1, 0x6c, 0xba, 0x2e, 0x8d, 0x1d};
constexpr uint32_t kCollisionAId = 0x000094eb;
constexpr uint32_t kCollisionBId = 0x00009524;

// Inserts a canonical row with the current columns; the bucket column is left at 0 like production.
bool insertCanonRow(const std::string &dir, uint32_t id, const uint8_t *cipher, size_t cipherLen,
                    const uint8_t hash[SFPP_HASH_SIZE], uint32_t shortId)
{
    uint8_t root[SFPP_HASH_SIZE];
    if (!readRoot(dir, root))
        return false;

    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return false;
    sqlite3_stmt *stmt = nullptr;
    bool ok = sqlite3_prepare_v2(db,
                                 "insert into channel_messages (destination, sender, packet_id, root_hash, encrypted_bytes, "
                                 "message_hash, rx_time, short_id, checksum, time_basis, boot_id, age_margin) "
                                 "values (?,?,?,?,?,?,?,?,?,0,0,0);",
                                 -1, &stmt, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)NODENUM_BROADCAST);
        sqlite3_bind_int64(stmt, 2, (sqlite3_int64)SENDER_NODE);
        sqlite3_bind_int64(stmt, 3, (sqlite3_int64)id);
        sqlite3_bind_blob(stmt, 4, root, SFPP_HASH_SIZE, SQLITE_STATIC);
        sqlite3_bind_blob(stmt, 5, cipher, (int)cipherLen, SQLITE_STATIC);
        sqlite3_bind_blob(stmt, 6, hash, SFPP_HASH_SIZE, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 7, (sqlite3_int64)agedNow());
        sqlite3_bind_int64(stmt, 8, (sqlite3_int64)shortId);
        sqlite3_bind_int64(stmt, 9, (sqlite3_int64)sfppsr::checksumContribution(hash, SFPP_HASH_SIZE));
        ok = sqlite3_step(stmt) == SQLITE_DONE;
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

bool insertCandidateRow(const std::string &dir, const CollisionCandidate &candidate)
{
    return insertCanonRow(dir, candidate.id, candidate.cipher, sizeof(candidate.cipher), candidate.hash, candidate.shortId);
}

bool readRoot(const std::string &dir, uint8_t out[SFPP_HASH_SIZE])
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return false;
    sqlite3_stmt *stmt = nullptr;
    bool ok = false;
    if (sqlite3_prepare_v2(db, "select root_hash from channel_messages limit 1;", -1, &stmt, nullptr) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW) {
        const uint8_t *root = (const uint8_t *)sqlite3_column_blob(stmt, 0);
        const int len = sqlite3_column_bytes(stmt, 0);
        if (root && len == (int)SFPP_HASH_SIZE) {
            memcpy(out, root, SFPP_HASH_SIZE);
            ok = true;
        }
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

// The root mapped to the primary channel, whether or not the store holds any rows yet.
bool readMappingRoot(const std::string &dir, uint8_t out[SFPP_HASH_SIZE])
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return false;
    sqlite3_stmt *stmt = nullptr;
    bool ok = false;
    if (sqlite3_prepare_v2(db, "select root_hash from mappings limit 1;", -1, &stmt, nullptr) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW) {
        const uint8_t *root = (const uint8_t *)sqlite3_column_blob(stmt, 0);
        const int len = sqlite3_column_bytes(stmt, 0);
        if (root && len == (int)SFPP_HASH_SIZE) {
            memcpy(out, root, SFPP_HASH_SIZE);
            ok = true;
        }
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

// A fabricated row whose hash starts with kBucket, so it files under kBucket by content, carrying a
// forced short ID that its hash does not produce.
bool insertExtraRow(const std::string &dir, uint32_t shortId)
{
    uint8_t hash[SFPP_HASH_SIZE];
    for (size_t i = 0; i < sizeof(hash); i++)
        hash[i] = (uint8_t)(0xE0 + i);
    hash[0] = (uint8_t)kBucket;
    const uint8_t cipher[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    return insertCanonRow(dir, 0x7777, cipher, sizeof(cipher), hash, shortId);
}

struct BucketView {
    uint32_t count = 0;
    uint64_t checksum = 0;
};

// One content bucket's count and XOR checksum, bucketed by the stored hash; a negative bucket reads
// the whole store. The legacy bucket column is not written on ingest or recovery.
BucketView readBucket(const std::string &dir, int64_t bucket)
{
    BucketView view;
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return view;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "select short_id, checksum, message_hash from channel_messages where short_id is not null;", -1,
                           &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            if (bucket >= 0) {
                const uint8_t *hash = (const uint8_t *)sqlite3_column_blob(stmt, 2);
                if (hash == nullptr || sqlite3_column_bytes(stmt, 2) <= 0 || hash[0] != (uint8_t)bucket)
                    continue;
            }
            view.count++;
            view.checksum ^= (uint64_t)sqlite3_column_int64(stmt, 1);
        }
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return view;
}

BucketView readStore(const std::string &dir)
{
    return readBucket(dir, -1);
}

// Builds a whole-window advert from everything a directory holds, so a test can choose the root
// width without waiting for the full-root cadence.
bool buildWindowAdvertFromDir(const std::string &dir, bool fullRoot, meshtastic_MeshPacket &out)
{
    uint8_t root[SFPP_HASH_SIZE];
    if (!readRoot(dir, root))
        return false;

    sfppsr::SetSummary summary(sfppsr::kMaxSketchCapacity);
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "select short_id, checksum from channel_messages where short_id is not null;", -1, &stmt,
                           nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW)
            summary.add((pinsketch::Element)sqlite3_column_int64(stmt, 0), (uint64_t)sqlite3_column_int64(stmt, 1));
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);

    sfppsr::AdvertScope storeScope;
    storeScope.version = sfppsr::kAdvertSchemaVersion;
    storeScope.retentionHours = 48;
    storeScope.windowEighths = 0;
    storeScope.storeSize = (uint16_t)summary.count();

    meshtastic_StoreForwardPlusPlus msg;
    if (!sfppsr::buildWindowAdvert(storeScope, summary, msg))
        return false;

    out = meshtastic_MeshPacket_init_zero;
    out.from = PROVIDER_NODE;
    out.to = NODENUM_BROADCAST;
    out.channel = 0;
    out.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    out.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    out.decoded.payload.size = pb_encode_to_bytes(out.decoded.payload.bytes, sizeof(out.decoded.payload.bytes),
                                                  &meshtastic_StoreForwardPlusPlus_msg, &msg);
    return out.decoded.payload.size > 0;
}

bool readShortIds(const std::string &dir, uint32_t bucket, std::vector<pinsketch::Element> &out)
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return false;
    sqlite3_stmt *stmt = nullptr;
    bool ok = sqlite3_prepare_v2(db,
                                 "select short_id from channel_messages where "
                                 "hex(substr(message_hash,1,1))=printf('%02X', ?) and short_id is not null order by rowid;",
                                 -1, &stmt, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)bucket);
        while (sqlite3_step(stmt) == SQLITE_ROW)
            out.push_back((pinsketch::Element)sqlite3_column_int64(stmt, 0));
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

bool readAllShortIds(const std::string &dir, std::vector<pinsketch::Element> &out)
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return false;
    sqlite3_stmt *stmt = nullptr;
    const bool ok = sqlite3_prepare_v2(db, "select short_id from channel_messages where short_id is not null order by short_id;",
                                       -1, &stmt, nullptr) == SQLITE_OK;
    if (ok) {
        while (sqlite3_step(stmt) == SQLITE_ROW)
            out.push_back((pinsketch::Element)sqlite3_column_int64(stmt, 0));
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

// An advert for a one-object set this node does not hold, on the primary channel.
bool buildOneObjectAdvert(meshtastic_MeshPacket &out)
{
    sfppsr::SetSummary summary(4);
    summary.add(0x1234, 0x5678);
    sfppsr::AdvertScope storeScope;
    storeScope.retentionHours = 48;
    storeScope.storeSize = (uint16_t)summary.count();
    meshtastic_StoreForwardPlusPlus msg;
    if (!sfppsr::buildWindowAdvert(storeScope, summary, msg))
        return false;
    out = meshtastic_MeshPacket_init_zero;
    out.from = PROVIDER_NODE;
    out.to = NODENUM_BROADCAST;
    out.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    out.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    out.decoded.payload.size = pb_encode_to_bytes(out.decoded.payload.bytes, sizeof(out.decoded.payload.bytes),
                                                  &meshtastic_StoreForwardPlusPlus_msg, &msg);
    return out.decoded.payload.size > 0;
}

// One page of a whole-window listing for the given short IDs, as an archive would send it.
meshtastic_MeshPacket buildWholeWindowListingPage(const uint8_t root[SFPP_HASH_SIZE], const std::vector<pinsketch::Element> &ids,
                                                  size_t begin, size_t count, uint8_t frameIndex, uint8_t frameTotal)
{
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(ids.size(), begin + count);
    std::vector<pinsketch::Element> slice(ids.begin() + begin, ids.begin() + begin + count);

    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildEnumProvide(slice, frameIndex, frameTotal, msg));

    meshtastic_MeshPacket out = meshtastic_MeshPacket_init_zero;
    out.from = PROVIDER_NODE;
    out.to = NODENUM_BROADCAST;
    out.channel = 0;
    out.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    out.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    out.decoded.payload.size = pb_encode_to_bytes(out.decoded.payload.bytes, sizeof(out.decoded.payload.bytes),
                                                  &meshtastic_StoreForwardPlusPlus_msg, &msg);
    return out;
}

uint32_t countRows(const std::string &dir, PacketId id)
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return 0;
    sqlite3_stmt *stmt = nullptr;
    uint32_t count = 0;
    if (sqlite3_prepare_v2(db, "select count(*) from channel_messages where packet_id=?;", -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
        if (sqlite3_step(stmt) == SQLITE_ROW)
            count = (uint32_t)sqlite3_column_int64(stmt, 0);
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return count;
}

std::vector<meshtastic_MeshPacket> takeSent()
{
    std::vector<meshtastic_MeshPacket> out = testRouter->sent;
    testRouter->sent.clear();
    for (meshtastic_MeshPacket *p : testRouter->owned)
        packetPool.release(p);
    testRouter->owned.clear();
    return out;
}

// The provider's texts, all in kBucket, so one advert covers every object.
void ingestProvider(uint32_t count)
{
    ingestIntoBucket(kBucket, count);
}

void buildLearnerFromCopy()
{
    TEST_ASSERT_TRUE(copyDb(dirA, dirB));
    portduino_config.sfpp_db_path = dirB + "/";
    learner = new TestSfppModule();
}

void buildSecondLearnerFromCopy()
{
    TEST_ASSERT_TRUE(copyDb(dirA, dirC));
    portduino_config.sfpp_db_path = dirC + "/";
    learner2 = new TestSfppModule();
}

bool deliver(TestSfppModule *target, NodeNum targetNode, const meshtastic_MeshPacket &p)
{
    myNodeInfo.my_node_num = targetNode;
    meshtastic_StoreForwardPlusPlus msg;
    if (!pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, &meshtastic_StoreForwardPlusPlus_msg, &msg))
        return false;
    return target->handleReceivedProtobuf(p, &msg);
}

meshtastic_StoreForwardPlusPlus decodeSfpp(const meshtastic_MeshPacket &p)
{
    meshtastic_StoreForwardPlusPlus msg = meshtastic_StoreForwardPlusPlus_init_zero;
    pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, &meshtastic_StoreForwardPlusPlus_msg, &msg);
    return msg;
}

// A text encrypted under another channel key, ready to split: the target's channel cannot read it.
size_t foreignCipher(uint8_t *cipher, size_t cap)
{
    meshtastic_MeshPacket foreign = makeText(SENDER_NODE, 0x7300, "poison", agedNow());
    const size_t len = pb_encode_to_bytes(cipher, cap, &meshtastic_Data_msg, &foreign.decoded);
    CryptoKey otherKey = channels.getKey(0);
    otherKey.bytes[0] ^= 0xFF;
    crypto->setKey(otherKey);
    crypto->encryptPacket(SENDER_NODE, 0x7300, len, cipher);
    return len;
}

// A text under another channel key, sent by `from` to `target`: the target's pull refuses it.
void deliverForeignText(TestSfppModule *target, NodeNum targetNode, NodeNum from)
{
    uint8_t cipher[256];
    const size_t len = foreignCipher(cipher, sizeof(cipher));

    std::vector<meshtastic_StoreForwardPlusPlus> frames;
    TEST_ASSERT_TRUE(
        sfppframe::split(cipher, len, NODENUM_BROADCAST, SENDER_NODE, 0x7300, TEST_AGE_S, false, frames, sfppwire::WireLimits{}));
    for (const auto &msg : frames) {
        meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
        p.from = from;
        p.to = targetNode;
        p.channel = 0;
        p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        p.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
        p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes),
                                                    &meshtastic_StoreForwardPlusPlus_msg, &msg);
        TEST_ASSERT_TRUE(deliver(target, targetNode, p));
    }
}

meshtastic_MeshPacket runProviderOnce()
{
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    if (!sfppHarness(*provider).advertAnswerPending())
        sfppHarness(*provider).advertNow(); // the advert interval has passed
    TEST_ASSERT_GREATER_THAN(0, provider->runOnce());
    std::vector<meshtastic_MeshPacket> sent = takeSent();
    meshtastic_MeshPacket advert = meshtastic_MeshPacket_init_zero;
    bool found = false;
    for (const auto &p : sent) {
        if (decodeSfpp(p).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT)
            continue; // a serve frame may share the tick now that adverts keep their own schedule
        TEST_ASSERT_FALSE(found);
        advert = p;
        found = true;
    }
    TEST_ASSERT_TRUE(found);
    return advert;
}

// Runs one full pull from the advert to the last item frame. Returns the number of item frames the
// provider sent and leaves the learner's sends in the returned vectors for count assertions.
struct Exchange {
    std::vector<meshtastic_MeshPacket> learnerSends;
    uint32_t enumRequests = 0;
    uint32_t itemRequests = 0;
    uint32_t itemFrames = 0;
    uint32_t maxFramesPerDrain = 0;
};

std::vector<meshtastic_MeshPacket> drainProviderOne(uint32_t advanceMs);

// A requester's ledger sends only from its own tick, never from a handler: advance one pacer slot,
// run it, and keep its pull traffic (an idle requester also advertises).
std::vector<meshtastic_MeshPacket> stepPuller(TestSfppModule *requester, NodeNum node, uint32_t advanceMs = 2000)
{
    Time::setTestMillis(Time::getMillis() + advanceMs);
    myNodeInfo.my_node_num = node;
    requester->runOnce();
    std::vector<meshtastic_MeshPacket> pulls;
    for (const auto &p : takeSent())
        if (decodeSfpp(p).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT)
            pulls.push_back(p);
    return pulls;
}

// The pulls of `ticks` consecutive requester ticks; the ledger sends one request per pacer slot.
std::vector<meshtastic_MeshPacket> stepPullerTicks(TestSfppModule *requester, NodeNum node, uint32_t ticks)
{
    std::vector<meshtastic_MeshPacket> pulls;
    for (uint32_t i = 0; i < ticks; i++)
        for (const auto &p : stepPuller(requester, node))
            pulls.push_back(p);
    return pulls;
}

Exchange runExchangeFor(TestSfppModule *requester, NodeNum node, const meshtastic_MeshPacket *advertOverride = nullptr)
{
    Exchange result;
    meshtastic_MeshPacket advert = advertOverride ? *advertOverride : runProviderOnce();

    TEST_ASSERT_TRUE(deliver(requester, node, advert));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size()); // an advert never sends by itself
    result.learnerSends = stepPuller(requester, node);
    if (result.learnerSends.empty())
        return result; // in sync, nothing to pull

    TEST_ASSERT_EQUAL_UINT(1, result.learnerSends.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST,
                      decodeSfpp(result.learnerSends[0]).sfpp_message_type);
    result.enumRequests = (uint32_t)result.learnerSends.size();

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, result.learnerSends[0]));
    std::vector<meshtastic_MeshPacket> provides = drainProviderOne(2000); // the provide is queued too
    TEST_ASSERT_EQUAL_UINT(1, provides.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE, decodeSfpp(provides[0]).sfpp_message_type);

    TEST_ASSERT_TRUE(deliver(requester, node, provides[0]));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());
    std::vector<meshtastic_MeshPacket> requests = stepPuller(requester, node);
    for (const auto &request : requests)
        if (decodeSfpp(request).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST)
            result.itemRequests++;
    TEST_ASSERT_EQUAL_UINT(1, result.itemRequests);

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, requests[0]));
    // The provider queues the item frames and answers runOnce one frame at a time, so a large
    // request never fills the radio's 16-entry TX queue.
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());

    for (uint32_t guard = 0; guard < 512; guard++) {
        Time::setTestMillis(Time::getMillis() + 2000); // one drain interval
        myNodeInfo.my_node_num = PROVIDER_NODE;
        testRouter->sent.clear();
        provider->runOnce();
        std::vector<meshtastic_MeshPacket> sent = takeSent();
        if (sent.empty())
            continue;
        if (decodeSfpp(sent[0]).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
            break; // the queue drained and the advert cadence resumed
        if (sent.size() > result.maxFramesPerDrain)
            result.maxFramesPerDrain = (uint32_t)sent.size();
        for (const auto &frame : sent) {
            TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME, decodeSfpp(frame).sfpp_message_type);
            TEST_ASSERT_TRUE(deliver(requester, node, frame));
            result.itemFrames++;
        }
    }
    return result;
}

Exchange runExchange()
{
    return runExchangeFor(learner, LEARNER_NODE);
}

void assertConverged(uint32_t bucket = kBucket, const std::string &dir = dirB)
{
    const BucketView a = readBucket(dirA, bucket);
    const BucketView b = readBucket(dir, bucket);
    TEST_ASSERT_GREATER_THAN_UINT32(0, a.count);
    TEST_ASSERT_EQUAL_UINT32(a.count, b.count);
    TEST_ASSERT_EQUAL_UINT64(a.checksum, b.checksum);
}

// Runs the exchange up to (and including) the provider accepting an ITEM_REQUEST, which queues
// the item frames without sending them.
void driveToItemRequest(TestSfppModule *requester, NodeNum requesterNode)
{
    meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(requester, requesterNode, advert));
    std::vector<meshtastic_MeshPacket> requests = stepPuller(requester, requesterNode);
    TEST_ASSERT_EQUAL_UINT(1, requests.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, requests[0]));

    std::vector<meshtastic_MeshPacket> provides = drainProviderOne(2000); // the provide is queued
    TEST_ASSERT_EQUAL_UINT(1, provides.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE, decodeSfpp(provides[0]).sfpp_message_type);
    TEST_ASSERT_TRUE(deliver(requester, requesterNode, provides[0]));

    std::vector<meshtastic_MeshPacket> wanted = stepPuller(requester, requesterNode);
    TEST_ASSERT_EQUAL_UINT(1, wanted.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, wanted[0]));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size()); // queued, not sent in one burst
}

std::vector<meshtastic_MeshPacket> drainProviderOne(uint32_t advanceMs)
{
    Time::setTestMillis(Time::getMillis() + advanceMs);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    provider->runOnce();
    std::vector<meshtastic_MeshPacket> out;
    for (const auto &p : takeSent())
        if (decodeSfpp(p).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT)
            out.push_back(p); // the scheduled advert shares a tick with serving now
    return out;
}

// Drains the provider's queued item frames into one learner and returns how many arrived.
uint32_t drainItemFramesToLearner(uint32_t expected)
{
    uint32_t frames = 0;
    for (uint32_t guard = 0; guard < 1000 && frames < expected; guard++) {
        for (const auto &out : drainProviderOne(2000)) {
            if (decodeSfpp(out).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                continue;
            TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
            frames++;
        }
    }
    return frames;
}

bool loadSfppYaml(const std::string &body)
{
    char path[] = "/tmp/meshtastic-sfpp-enum-XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0)
        return false;
    const ssize_t written = write(fd, body.data(), body.size());
    close(fd);
    const bool loaded = written == (ssize_t)body.size() && loadConfig(path);
    unlink(path);
    return loaded;
}

std::string sfppBlock(const std::string &yaml)
{
    const size_t begin = yaml.find("StoreAndForward:");
    if (begin == std::string::npos)
        return "";
    const size_t end = yaml.find("\nGeneral:", begin);
    return yaml.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
}

std::string sfppYamlWithRowCap(const std::string &dir, uint32_t maxRows)
{
    return "StoreAndForward:\n  Enabled: true\n  DBPath: " + dir + "/\n  MaxRows: " + std::to_string(maxRows) + "\n";
}

} // namespace

meshtastic_MeshPacket advertRequestTo(NodeNum to);
meshtastic_MeshPacket itemRequestTo(NodeNum from, NodeNum to, pinsketch::Element id, uint8_t channel);
meshtastic_MeshPacket itemFrameFrom(NodeNum sender, PacketId id, const uint8_t *cipher, size_t len, uint8_t channel = 0);
meshtastic_StoreForwardPlusPlus_SFPP_message_type typeOf(const meshtastic_MeshPacket &p);

void setUp(void)
{
    config = meshtastic_LocalConfig_init_zero;
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    channelFile = meshtastic_ChannelFile_init_zero;
    owner = meshtastic_User_init_zero;

    testNodeDB = new TestNodeDB();
    nodeDB = testNodeDB;
    myNodeInfo.my_node_num = PROVIDER_NODE;

    channels.initDefaults();
    channels.onConfigChanged();

    testService = new MockMeshService();
    service = testService;

    testRouter = new CapturingRouter();
    testRouter->addInterface(std::unique_ptr<RadioInterface>(new TestRadio()));
    router = testRouter;

    testRoutingModule = new TestRoutingModule();
    routingModule = testRoutingModule;

    char tmplA[] = "/tmp/meshtastic-sfpp-enum-a-XXXXXX";
    char tmplB[] = "/tmp/meshtastic-sfpp-enum-b-XXXXXX";
    char tmplC[] = "/tmp/meshtastic-sfpp-enum-c-XXXXXX";
    char *a = mkdtemp(tmplA);
    char *b = mkdtemp(tmplB);
    char *c = mkdtemp(tmplC);
    dirA = a ? a : "/tmp";
    dirB = b ? b : "/tmp";
    dirC = c ? c : "/tmp";

    portduino_config.sfpp_enabled = true;
    portduino_config.sfpp_mode = sfppmode::Mode::Archive;
    portduino_config.sfpp_hops = 3;
    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_NO;
    portduino_config.sfpp_sign_frames = true;
    portduino_config.sfpp_repair = SFPP_REPAIR_ENUM;
    portduino_config.sfpp_enum_interval = 60; // adverts on their own schedule; cases force one with runProviderOnce()
    portduino_config.sfpp_enum_drain_ms = 2000;
    portduino_config.sfpp_mode = sfppmode::Mode::Archive;
    // Storm controls off: the cases below pin the per-requester paths; the storm tests turn them on.
    portduino_config.sfpp_serve_cooldown_s = 0;
    portduino_config.sfpp_listing_cooldown_s = 0;
    portduino_config.sfpp_window_capacity = false;
    portduino_config.sfpp_max_rows = 0;
    portduino_config.sfpp_max_ids_per_frame = 40;
    portduino_config.sfpp_item_body_max = sfppframe::kMaxFrameBodyBytes;
    portduino_config.sfpp_retention_hours = 48;
    portduino_config.sfpp_window_hours = 24;
    portduino_config.sfpp_hold_unattested = true;
    portduino_config.sfpp_db_path = dirA + "/";

    Time::setTestMillis(1000);
    setenv("TZ", "UTC", 1); // a case may set another zone; none leaks into the next
    tzset();
    resetRTCStateForTests();
    struct timeval tv;
    tv.tv_sec = TEST_EPOCH;
    tv.tv_usec = 0;
    perhapsSetRTC(RTCQualityNTP, &tv);
    ingested.clear();
    nextTextId = BASE_ID;

    provider = new TestSfppModule();
    learner = nullptr;
    learner2 = nullptr;
}

void tearDown(void)
{
    delete learner2;
    learner2 = nullptr;
    delete learner;
    learner = nullptr;
    delete provider;
    provider = nullptr;

    for (const std::string &dir : {dirA, dirB, dirC}) {
        if (dir.empty() || dir == "/tmp")
            continue;
        std::remove(dbFile(dir).c_str());
        std::remove((dbFile(dir) + "-journal").c_str());
        rmdir(dir.c_str());
    }

    delete testRoutingModule;
    testRoutingModule = nullptr;
    routingModule = nullptr;

    while (meshtastic_MeshPacket *p = testService->getForPhone())
        testService->releaseToPool(p);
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

    restoreAirTime();
    resetRTCStateForTests();
    Time::useRealClock();
}

// d = 0: the learner already agrees, so the advert triggers no exchange at all.
void test_matchingAdvertSendsNothing()
{
    ingestProvider(20);
    buildLearnerFromCopy();

    meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
}

void runTailCase(uint32_t total, uint32_t missing)
{
    ingestProvider(total);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, missing));

    Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(1, exchange.enumRequests);
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemRequests);
    TEST_ASSERT_EQUAL_UINT(missing, exchange.itemFrames);
    // Pacing: a request for many objects is answered one frame per drain, never in one burst that
    // would overflow the 16-entry TX queue.
    TEST_ASSERT_TRUE(exchange.maxFramesPerDrain <= 1);
    assertConverged();

    // A second identical advert is a no-op once converged.
    meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
}

// The 1, 4 and 16 most recently inserted objects are missing; each converges with the exact
// one-request-per-kind exchange.
void test_missingTail1Converges()
{
    runTailCase(20, 1);
}

void test_missingTail4Converges()
{
    runTailCase(20, 4);
}

void test_missingTail16Converges()
{
    runTailCase(20, 16);
}

// The learner lacks every object of one content bucket while holding another bucket: its local
// bucket is empty, which must classify as count 0 / checksum 0 and pull rather than be skipped.
void test_wholeBucketMissingConverges()
{
    ingestIntoBucket(kLowBucket, 4);
    ingestProvider(8);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteBucket(dirB, kBucket));
    TEST_ASSERT_EQUAL_UINT32(0, readBucket(dirB, kBucket).count);
    TEST_ASSERT_EQUAL_UINT32(4, readBucket(dirB, kLowBucket).count);

    Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(8, exchange.itemFrames);
    assertConverged();
    assertConverged(kLowBucket);
}

// A gap in the middle, not just the tail: the 5th, 9th and 17th of 20 objects are missing, none of
// them first or last. Recovered objects file under their content bucket on arrival.
void test_middleGapConverges()
{
    ingestProvider(20);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteIngested(dirB, 5));
    TEST_ASSERT_TRUE(deleteIngested(dirB, 9));
    TEST_ASSERT_TRUE(deleteIngested(dirB, 17));

    Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(3, exchange.itemFrames);
    assertConverged();
}

// One unusable object from the source we asked must not strike the other IDs of the same request:
// the frame names its own short ID, and only that ID is struck.
void test_one_bad_frame_does_not_strike_the_whole_pull()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 3));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    driveToItemRequest(learner, LEARNER_NODE); // the request for all three is in flight
    std::vector<pinsketch::Element> wanted;
    for (const auto &t : ingested) {
        const pinsketch::Element id = shortIdFor(t.id, t.text);
        wanted.push_back(id);
        TEST_ASSERT_NOT_NULL(sfppHarness(*learner).ledger().find(root, id));
        TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().quarantined(root, id));
    }

    deliverForeignText(learner, LEARNER_NODE, PROVIDER_NODE);

    // The foreign object names an ID that is not in the request, so no requested ID is struck.
    for (pinsketch::Element id : wanted)
        TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().quarantined(root, id));
}

// A refused object whose short ID is one we asked for strikes only that ID: the request keeps the
// rest, completes when they arrive, and the refused ID is charged as one lost sample.
void test_refused_object_in_the_pull_strikes_only_its_id()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 3));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    uint8_t cipher[256];
    const size_t cipherLen = foreignCipher(cipher, sizeof(cipher));
    uint8_t foreignHash[SFPP_HASH_SIZE];
    sfppframe::messageHash(cipher, cipherLen, NODENUM_BROADCAST, SENDER_NODE, 0x7300, foreignHash);
    const pinsketch::Element refusedId = sfppsr::shortId(foreignHash, sizeof(foreignHash));

    std::vector<pinsketch::Element> wanted;
    for (const auto &t : ingested) {
        const pinsketch::Element id = shortIdFor(t.id, t.text);
        wanted.push_back(id);
        TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, id, PROVIDER_NODE, 0, Time::getMillis()));
    }
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, refusedId, PROVIDER_NODE, 0, Time::getMillis()));

    std::vector<meshtastic_MeshPacket> requests = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, requests.size());
    TEST_ASSERT_EQUAL_UINT32(wanted.size() + 1, decodeSfpp(requests[0]).sr_short_ids_count);
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight());

    // The provider serves an object it cannot decrypt: its ID was asked for, but it is refused.
    meshtastic_MeshPacket refused = itemFrameFrom(PROVIDER_NODE, 0x7300, cipher, cipherLen);
    refused.to = LEARNER_NODE;
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, refused));

    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, refusedId));
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight());
    for (pinsketch::Element id : wanted) {
        TEST_ASSERT_NOT_NULL(sfppHarness(*learner).ledger().find(root, id));
        TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().quarantined(root, id));
    }

    // The rest of the request arrives and ends it; the refused ID counts as a lost sample.
    for (const auto &t : ingested) {
        meshtastic_MeshPacket enc = makeEncryptedCopy(makeText(SENDER_NODE, t.id, t.text, 0));
        meshtastic_MeshPacket frame = itemFrameFrom(PROVIDER_NODE, t.id, enc.encrypted.bytes, enc.encrypted.size);
        frame.to = LEARNER_NODE;
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, frame));
    }
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());
    const sfpplink::PeerLink *link = sfppHarness(*learner).peerLinks().find(PROVIDER_NODE);
    TEST_ASSERT_NOT_NULL(link);
    TEST_ASSERT_EQUAL_UINT16(1, link->roundTripSamples);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.25f, link->roundTripLoss);
}

// Two messages really share a truncated short ID. The learner holds one and lacks the other, so
// the short-ID lists match but the checksum differs. The probe requests the shared IDs, the
// provider serves every row for them, and the unknown hash is stored.
void test_shortIdCollisionConverges()
{
    ingestProvider(1); // establishes the root and a non-colliding filler row in the pair's bucket
    CollisionCandidate held;
    CollisionCandidate missingObject;
    makeCandidate(kCollisionACipher, kCollisionAId, held);
    makeCandidate(kCollisionBCipher, kCollisionBId, missingObject);
    TEST_ASSERT_EQUAL_UINT32(held.shortId, missingObject.shortId);
    TEST_ASSERT_TRUE(memcmp(held.hash, missingObject.hash, SFPP_HASH_SIZE) != 0);
    TEST_ASSERT_EQUAL_UINT32(kBucket, held.hash[0]);
    TEST_ASSERT_EQUAL_UINT32(kBucket, missingObject.hash[0]);
    TEST_ASSERT_TRUE(insertCandidateRow(dirA, held));
    TEST_ASSERT_TRUE(insertCandidateRow(dirA, missingObject));
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteObject(dirB, missingObject.hash)); // the learner holds `held` only

    Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(1, exchange.enumRequests);
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemRequests);             // the probe, not a normal missing request
    TEST_ASSERT_EQUAL_UINT(1, countRows(dirB, missingObject.id)); // the collided object arrived
    assertConverged();
}

// Characterises the collision probe with no scratch rows: the learner holds one of two objects
// sharing a short ID, the probe names that ID, and the hidden object arrives with nothing quarantined.
void test_collision_probe_names_a_shared_short_id()
{
    ingestProvider(1);
    CollisionCandidate held;
    CollisionCandidate missingObject;
    makeCandidate(kCollisionACipher, kCollisionAId, held);
    makeCandidate(kCollisionBCipher, kCollisionBId, missingObject);
    TEST_ASSERT_EQUAL_UINT32(held.shortId, missingObject.shortId);
    TEST_ASSERT_TRUE(insertCandidateRow(dirA, held));
    TEST_ASSERT_TRUE(insertCandidateRow(dirA, missingObject));
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteObject(dirB, missingObject.hash)); // the learner holds `held` only
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    // The matching short-ID lists force a listing; the listing then names the shared ID for the probe.
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, runProviderOnce()));
    std::vector<meshtastic_MeshPacket> listingRequest = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listingRequest.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listingRequest[0]));
    std::vector<meshtastic_MeshPacket> listing = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, listing.size());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, listing[0]));

    std::vector<meshtastic_MeshPacket> probe = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, probe.size());
    const meshtastic_StoreForwardPlusPlus probeMsg = decodeSfpp(probe[0]);
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, probeMsg.sfpp_message_type);
    bool namesShared = false;
    for (size_t i = 0; i < probeMsg.sr_short_ids_count; i++)
        namesShared = namesShared || probeMsg.sr_short_ids[i] == held.shortId;
    TEST_ASSERT_TRUE(namesShared);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, probe[0]));

    // Drain every item frame the probe caused; the queue is empty when a tick sends none.
    for (uint32_t guard = 0; guard < 512; guard++) {
        bool sawFrame = false;
        for (const auto &out : drainProviderOne(2000)) {
            if (decodeSfpp(out).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                continue;
            TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
            sawFrame = true;
        }
        if (!sawFrame)
            break;
    }
    TEST_ASSERT_EQUAL_UINT(1, countRows(dirB, missingObject.id));
    TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().quarantined(root, held.shortId));
    assertConverged();
}

// The learner holds an extra object under the same short ID that the provider does not have.
// The probe cannot make the checksums agree, so it must stop after one attempt and add no traffic
// for the unchanged advert.
void test_unresolvableCollisionIsSuppressed()
{
    ingestProvider(1);
    CollisionCandidate held;
    CollisionCandidate missingObject;
    makeCandidate(kCollisionACipher, kCollisionAId, held);
    makeCandidate(kCollisionBCipher, kCollisionBId, missingObject);
    TEST_ASSERT_EQUAL_UINT32(held.shortId, missingObject.shortId);
    TEST_ASSERT_TRUE(insertCandidateRow(dirA, held));
    TEST_ASSERT_TRUE(insertCandidateRow(dirA, missingObject));
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteObject(dirB, missingObject.hash)); // learner lacks the second of the pair
    // ... and holds an extra row in the same bucket whose short ID is the same, keeping the lists
    // equal while the checksums cannot converge.
    TEST_ASSERT_TRUE(insertExtraRow(dirB, held.shortId));

    Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemRequests);             // one probe
    TEST_ASSERT_EQUAL_UINT(1, countRows(dirB, missingObject.id)); // the collided object arrived
    TEST_ASSERT_EQUAL_UINT(1, countRows(dirB, 0x7777));           // the extra row is still there
    TEST_ASSERT_TRUE(readBucket(dirB, kBucket).count != readBucket(dirA, kBucket).count);

    // Let the probe's progress deadline pass, then present the unchanged advert again.
    Time::setTestMillis(Time::getMillis() + 40000);
    meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
}

// An advert in the old layout (sr_version set) is dropped without a reply.
void test_unknownScopeAdvertIsDropped()
{
    ingestProvider(8);
    buildLearnerFromCopy();

    meshtastic_StoreForwardPlusPlus msg = meshtastic_StoreForwardPlusPlus_init_default;
    msg.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT;
    msg.sr_version = sfppsr::kDerivationVersion;
    msg.bucket = 0;
    msg.sr_count = 4;
    msg.sr_checksum = 0x1234;
    msg.message.size = 16; // a capacity-4 sketch of zeros still parses

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = PROVIDER_NODE;
    mp.to = NODENUM_BROADCAST;
    mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.payload.size = pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes),
                                                 &meshtastic_StoreForwardPlusPlus_msg, &msg);

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, mp));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
}

// An oversized short-ID list is refused at the wire boundary, so nothing is emitted for it. The
// struct is handed to the handler directly, because encoding a 41-entry list would read past the
// generated 40-entry array; the parser refuses on the count before touching the array.
void test_oversizedItemRequestIsRefused()
{
    ingestProvider(8);
    buildLearnerFromCopy();

    meshtastic_StoreForwardPlusPlus msg = meshtastic_StoreForwardPlusPlus_init_default;
    msg.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST;
    msg.sr_version = sfppsr::kDerivationVersion;
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    msg.bucket = 0;
    for (pb_size_t i = 0; i < sfppsr::kMaxShortIds; i++)
        msg.sr_short_ids[i] = 0x1000 + i;
    msg.sr_short_ids_count = sfppsr::kMaxShortIds + 1;

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = LEARNER_NODE;
    mp.to = PROVIDER_NODE;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    mp.decoded.payload.size = 0;

    myNodeInfo.my_node_num = PROVIDER_NODE;
    TEST_ASSERT_TRUE(provider->handleReceivedProtobuf(mp, &msg));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());
}

// An object request for a short ID the archive does not hold serves no object; it is answered with a
// not-held reply naming the ID.
void test_unknownShortIdRequestIsNotHeld()
{
    ingestProvider(8);
    buildLearnerFromCopy();

    meshtastic_StoreForwardPlusPlus msg = meshtastic_StoreForwardPlusPlus_init_default;
    msg.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST;
    msg.sr_version = sfppsr::kDerivationVersion;
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    msg.sr_short_ids[0] = 0xDEADBEEF;
    msg.sr_short_ids_count = 1;

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = LEARNER_NODE;
    mp.to = PROVIDER_NODE;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    mp.decoded.payload.size = pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes),
                                                 &meshtastic_StoreForwardPlusPlus_msg, &msg);

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, mp));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size()); // queued, never a burst
    std::vector<meshtastic_MeshPacket> reply = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, reply.size());
    TEST_ASSERT_EQUAL(sfppsr::kNotHeldType, decodeSfpp(reply[0]).sfpp_message_type);
    TEST_ASSERT_NOT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_REQUEST_DONE,
                          decodeSfpp(reply[0]).sfpp_message_type); // its own type, not the old placeholder
    TEST_ASSERT_EQUAL_UINT32(LEARNER_NODE, reply[0].to);
    TEST_ASSERT_TRUE(containsId(listedIds(reply), 0xDEADBEEF));
}

// A mixed request is answered with the not-held reply ahead of the item frames queued for the same
// request, so the refusal is not stranded behind the whole object reply.
void test_not_held_reply_precedes_item_frames_in_a_mixed_request()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    const pinsketch::Element servedId = shortIdFor(ingested[0].id, ingested[0].text);
    constexpr pinsketch::Element kGhost = 0x0BADBEEF;

    meshtastic_StoreForwardPlusPlus req;
    TEST_ASSERT_TRUE(sfppsr::buildItemRequest({servedId, kGhost}, req));
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = LEARNER_NODE;
    mp.to = PROVIDER_NODE;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    mp.decoded.payload.size = pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes),
                                                 &meshtastic_StoreForwardPlusPlus_msg, &req);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, mp));

    std::vector<meshtastic_MeshPacket> first = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, first.size());
    TEST_ASSERT_EQUAL(sfppsr::kNotHeldType, typeOf(first[0]));
    TEST_ASSERT_TRUE(containsId(listedIds(first), kGhost));

    bool sawItem = false;
    for (int i = 0; i < 8 && !sawItem; i++)
        for (const auto &out : drainProviderOne(2000))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                sawItem = true;
    TEST_ASSERT_TRUE(sawItem);
}

// --- advert and drain robustness ---

// The advert carries no root: a receiver takes it from the channel the advert was decoded on.
void test_advert_carries_no_root()
{
    ingestProvider(4);
    buildLearnerFromCopy();

    meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_EQUAL_UINT(0, decodeSfpp(advert).root_hash.size);
}

// A queued frame goes on the next drain tick without waiting out a full interval.
// The first item frame goes on the next paced drain step, sharing the one last-send
// timestamp with the provide that was just served.
void test_firstItemFrameDrainsOnNextStep()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    driveToItemRequest(learner, LEARNER_NODE);

    std::vector<meshtastic_MeshPacket> sent = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME, decodeSfpp(sent[0]).sfpp_message_type);
}

// A rejected send leaves the frame queued and the next drain sends it.
void test_rejectedItemFrameIsRequeued()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    driveToItemRequest(learner, LEARNER_NODE);

    testRouter->rejectNext = 1;
    std::vector<meshtastic_MeshPacket> rejected = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, testRouter->rejected);
    TEST_ASSERT_EQUAL_UINT(0, rejected.size());

    std::vector<meshtastic_MeshPacket> retry = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, retry.size());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, retry[0]));
    assertConverged();
}

// A lost ITEM_FRAME is asked for again: the request fails at its progress deadline and the hole is
// retried after the first backoff.
void test_lostItemFrameIsRetried()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    driveToItemRequest(learner, LEARNER_NODE);

    std::vector<meshtastic_MeshPacket> lost = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, lost.size());
    // Do not deliver it; the learner still wants the object.

    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 170000).size());           // past the deadline: failed
    std::vector<meshtastic_MeshPacket> retries = stepPuller(learner, LEARNER_NODE, 30000); // the backoff ends
    TEST_ASSERT_EQUAL_UINT(1, retries.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, decodeSfpp(retries[0]).sfpp_message_type);

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, retries[0]));
    std::vector<meshtastic_MeshPacket> frame = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, frame.size());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, frame[0]));
    assertConverged();
}

// Two requesters each get their frames; the per-requester queues are served round-robin.
void test_twoRequestersBothComplete()
{
    ingestProvider(4);
    buildLearnerFromCopy();
    buildSecondLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteIngested(dirB, 3));
    TEST_ASSERT_TRUE(deleteIngested(dirC, 4));

    meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> bRequest = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, bRequest.size());
    TEST_ASSERT_TRUE(deliver(learner2, LEARNER2_NODE, advert));
    std::vector<meshtastic_MeshPacket> cRequest = stepPuller(learner2, LEARNER2_NODE);
    TEST_ASSERT_EQUAL_UINT(1, cRequest.size());

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, bRequest[0]));
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, cRequest[0]));
    // Both provides are queued and drained round-robin, one per step.
    std::vector<meshtastic_MeshPacket> bProvide = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, bProvide.size());
    TEST_ASSERT_EQUAL(NODENUM_BROADCAST, bProvide[0].to); // the listing is broadcast; requester order is kept
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE, decodeSfpp(bProvide[0]).sfpp_message_type);
    std::vector<meshtastic_MeshPacket> cProvide = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, cProvide.size());
    TEST_ASSERT_EQUAL(NODENUM_BROADCAST, cProvide[0].to);
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE, decodeSfpp(cProvide[0]).sfpp_message_type);

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, bProvide[0]));
    std::vector<meshtastic_MeshPacket> bItem = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, bItem.size());
    TEST_ASSERT_TRUE(deliver(learner2, LEARNER2_NODE, cProvide[0]));
    std::vector<meshtastic_MeshPacket> cItem = stepPuller(learner2, LEARNER2_NODE);
    TEST_ASSERT_EQUAL_UINT(1, cItem.size());

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, bItem[0]));
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, cItem[0]));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());

    uint32_t bFrames = 0;
    uint32_t cFrames = 0;
    for (uint32_t guard = 0; guard < 8 && (bFrames == 0 || cFrames == 0); guard++) {
        std::vector<meshtastic_MeshPacket> sent = drainProviderOne(2000);
        for (const auto &frame : sent) {
            if (decodeSfpp(frame).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                continue; // the advert that follows the drained queues
            if (frame.to == LEARNER_NODE) {
                TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, frame));
                bFrames++;
            } else if (frame.to == LEARNER2_NODE) {
                TEST_ASSERT_TRUE(deliver(learner2, LEARNER2_NODE, frame));
                cFrames++;
            }
        }
    }
    TEST_ASSERT_EQUAL_UINT(1, bFrames);
    TEST_ASSERT_EQUAL_UINT(1, cFrames);

    assertConverged(kBucket, dirB);
    assertConverged(kBucket, dirC);
}

// --- wrong sketch decode ---

// --- send and advert robustness ---

// sendToMesh may free the packet during send; the module must not touch it afterwards. Run
// this under -e coverage (ASan) to catch a use-after-free.
void test_sendFreesPacketSafely()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    testRouter->freeOnSend = true; // every send frees the packet, as a real radio may

    Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemFrames);
    assertConverged();
}

// A blank learner derives the channel's root itself, so any advert on that channel lets it join
// and pull.
void test_blankLearnerPullsFromFullRootAdvert()
{
    ingestProvider(3);

    // A fresh store: no rows and no root.
    portduino_config.sfpp_db_path = dirB + "/";
    learner = new TestSfppModule();

    meshtastic_MeshPacket advert;
    TEST_ASSERT_TRUE(buildWindowAdvertFromDir(dirA, true, advert));
    TEST_ASSERT_EQUAL_UINT(0, decodeSfpp(advert).root_hash.size);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));

    std::vector<meshtastic_MeshPacket> requests = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, requests.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, decodeSfpp(requests[0]).sfpp_message_type);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, requests[0]));

    std::vector<meshtastic_MeshPacket> provides = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, provides.size());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provides[0]));

    std::vector<meshtastic_MeshPacket> items = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, items.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, items[0]));

    uint32_t frames = 0;
    for (uint32_t guard = 0; guard < 32; guard++) {
        std::vector<meshtastic_MeshPacket> out = drainProviderOne(2000);
        if (out.empty())
            continue;
        if (decodeSfpp(out[0]).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
            break;
        for (const auto &frame : out) {
            TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, frame));
            frames++;
        }
    }
    TEST_ASSERT_EQUAL_UINT(3, frames);
    assertConverged();
}

// At production pacing (20 s) with two requesters, a learner missing 20 converges,
// receiving exactly its 20 frames and no duplicates from retries it should not have made.
void test_pacedDeliveryConverges()
{
    portduino_config.sfpp_enum_drain_ms = 20000;
    ingestProvider(20);
    buildLearnerFromCopy();
    buildSecondLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteBucket(dirB, kBucket));    // empty
    TEST_ASSERT_TRUE(deleteNewest(dirC, kBucket, 4)); // missing the newest 4

    meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> bRequest = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, bRequest.size());
    TEST_ASSERT_TRUE(deliver(learner2, LEARNER2_NODE, advert));
    std::vector<meshtastic_MeshPacket> cRequest = stepPuller(learner2, LEARNER2_NODE);
    TEST_ASSERT_EQUAL_UINT(1, cRequest.size());

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, bRequest[0]));
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, cRequest[0]));

    // Two provides, one per requester, both broadcast: each learner hears both. The second copy
    // names IDs already wanted, so it adds no request. Take each reply before the next drain clears it.
    std::vector<meshtastic_MeshPacket> bItem;
    std::vector<meshtastic_MeshPacket> cItem;
    for (uint32_t i = 0; i < 2; i++) {
        std::vector<meshtastic_MeshPacket> provide = drainProviderOne(20000);
        TEST_ASSERT_EQUAL_UINT(1, provide.size());
        TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE,
                          decodeSfpp(provide[0]).sfpp_message_type);
        TEST_ASSERT_EQUAL_UINT32(NODENUM_BROADCAST, provide[0].to);
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provide[0]));
        for (const auto &out : stepPuller(learner, LEARNER_NODE))
            bItem.push_back(out);
        TEST_ASSERT_TRUE(deliver(learner2, LEARNER2_NODE, provide[0]));
        for (const auto &out : stepPuller(learner2, LEARNER2_NODE))
            cItem.push_back(out);
    }
    TEST_ASSERT_EQUAL_UINT(1, bItem.size());
    TEST_ASSERT_EQUAL_UINT(1, cItem.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, decodeSfpp(bItem[0]).sfpp_message_type);
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, decodeSfpp(cItem[0]).sfpp_message_type);
    TEST_ASSERT_EQUAL_UINT(20, (uint32_t)decodeSfpp(bItem[0]).sr_short_ids_count);
    TEST_ASSERT_EQUAL_UINT(4, (uint32_t)decodeSfpp(cItem[0]).sr_short_ids_count);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, bItem[0]));
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, cItem[0]));

    uint32_t bFrames = 0;
    uint32_t cFrames = 0;
    for (uint32_t guard = 0; guard < 96; guard++) {
        std::vector<meshtastic_MeshPacket> out = drainProviderOne(20000);
        if (out.empty())
            continue;
        if (decodeSfpp(out[0]).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
            break; // the advert after the queues drained
        for (const auto &frame : out) {
            if (frame.to == LEARNER_NODE) {
                TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, frame));
                bFrames++;
            } else if (frame.to == LEARNER2_NODE) {
                TEST_ASSERT_TRUE(deliver(learner2, LEARNER2_NODE, frame));
                cFrames++;
            }
        }
    }
    TEST_ASSERT_EQUAL_UINT(20, bFrames); // no retry-induced duplicates
    TEST_ASSERT_EQUAL_UINT(4, cFrames);

    assertConverged(kBucket, dirB);
    assertConverged(kBucket, dirC);
}

// Item frames addressed to one requester still serve a listener that never requests: a listen-only
// archive overhears another learner's exchange, files every frame and sends nothing.
void test_addressedFramesServeAnOverhearingListenOnlyLearner()
{
    ingestProvider(20);
    buildLearnerFromCopy();
    buildSecondLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteBucket(dirB, kBucket));
    TEST_ASSERT_TRUE(deleteBucket(dirC, kBucket));
    // An overheard listing opens no hole, so seed the holes a listen-only archive knows it lacks.
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    for (const auto &t : ingested)
        TEST_ASSERT_TRUE(
            sfppHarness(*learner2).ledger().noteHole(root, shortIdFor(t.id, t.text), PROVIDER_NODE, 0, Time::getMillis()));

    meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> bRequest = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, bRequest.size());

    portduino_config.sfpp_mode = sfppmode::Mode::Collect;
    TEST_ASSERT_TRUE(deliver(learner2, LEARNER2_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner2, LEARNER2_NODE).size()); // listen-only: learns the provider, sends nothing
    portduino_config.sfpp_mode = sfppmode::Mode::Archive;

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, bRequest[0]));
    std::vector<meshtastic_MeshPacket> provide = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, provide.size());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provide[0]));
    std::vector<meshtastic_MeshPacket> itemRequest = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, itemRequest.size());
    portduino_config.sfpp_mode = sfppmode::Mode::Collect;
    TEST_ASSERT_TRUE(deliver(learner2, LEARNER2_NODE, provide[0]));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner2, LEARNER2_NODE).size());
    portduino_config.sfpp_mode = sfppmode::Mode::Archive;
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, itemRequest[0]));

    uint32_t frames = 0;
    // The listing page spends one reply slot, so the last item frame waits for the next window.
    for (uint32_t guard = 0; guard < 400; guard++) {
        std::vector<meshtastic_MeshPacket> out = drainProviderOne(2000);
        if (out.empty())
            continue;
        if (decodeSfpp(out[0]).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
            break;
        for (const auto &frame : out) {
            TEST_ASSERT_EQUAL_UINT32(LEARNER_NODE, frame.to);
            TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, frame));
            portduino_config.sfpp_mode = sfppmode::Mode::Collect;
            TEST_ASSERT_TRUE(deliver(learner2, LEARNER2_NODE, frame));
            TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner2, LEARNER2_NODE).size()); // still sends nothing
            portduino_config.sfpp_mode = sfppmode::Mode::Archive;
            frames++;
        }
    }
    TEST_ASSERT_EQUAL_UINT(20, frames);

    assertConverged(kBucket, dirB);
    assertConverged(kBucket, dirC);
}

// --- listen-only silence ---

// Finishes a pull the requester opened: the provider answers `request` with a provide, the
// requester asks for its missing objects, and the paced item frames are delivered. Returns the
// number of item frames.
uint32_t finishPull(TestSfppModule *requester, NodeNum node, const meshtastic_MeshPacket &request)
{
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request));
    // A listing may span several pages, sized from the signed frame budget; deliver every page.
    uint32_t total = 1;
    uint32_t pages = 0;
    for (uint32_t guard = 0; guard < 16 && pages < total; guard++) {
        for (const auto &p : drainProviderOne(2000)) {
            const meshtastic_StoreForwardPlusPlus msg = decodeSfpp(p);
            if (msg.sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
                continue;
            if (pages == 0)
                total = msg.sr_frame != 0 ? ((msg.sr_frame >> 8) & 0xFF) : 1;
            TEST_ASSERT_TRUE(deliver(requester, node, p));
            pages++;
        }
    }
    TEST_ASSERT_GREATER_THAN_UINT32(0, pages);
    TEST_ASSERT_EQUAL_UINT32(total, pages);
    std::vector<meshtastic_MeshPacket> item = stepPuller(requester, node);
    TEST_ASSERT_EQUAL_UINT(1, item.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, item[0]));

    uint32_t frames = 0;
    for (uint32_t guard = 0; guard < 16; guard++) {
        std::vector<meshtastic_MeshPacket> out = drainProviderOne(2000);
        if (out.empty())
            continue;
        if (decodeSfpp(out[0]).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
            break;
        for (const auto &frame : out) {
            TEST_ASSERT_TRUE(deliver(requester, node, frame));
            frames++;
        }
    }
    return frames;
}

// --- advert rotation ---

// One whole-window advert covers a changed bucket along with the rest, so a learner behind in it
// catches up on the next advert rather than after a rotation turn.
void test_whole_window_advert_covers_a_changed_bucket()
{
    ingestIntoBucket(kHighBucket, 30);
    ingestProvider(8);
    buildLearnerFromCopy(); // B has both buckets
    ingestProvider(2);      // A's kBucket gains two objects (now 10)

    meshtastic_MeshPacket advert = runProviderOnce();
    const meshtastic_StoreForwardPlusPlus advertMsg = decodeSfpp(advert);
    TEST_ASSERT_EQUAL_UINT(0, advertMsg.sr_version);
    TEST_ASSERT_EQUAL_UINT32(40, advertMsg.sr_count); // both buckets in one advert

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));

    std::vector<meshtastic_MeshPacket> request = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, request.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, decodeSfpp(request[0]).sfpp_message_type);
    TEST_ASSERT_EQUAL_UINT32(0, decodeSfpp(request[0]).bucket); // no bucket on the wire

    TEST_ASSERT_EQUAL_UINT(2, finishPull(learner, LEARNER_NODE, request[0]));
    TEST_ASSERT_EQUAL_UINT32(10, readBucket(dirA, kBucket).count);
    assertConverged(kBucket);
}

// --- pacer and per-peer budget ---

// The one pacer has a 30-frame/10-min window across all sends, of which replies may spend 20.
void test_windowBudgetCapsServedFrames()
{
    portduino_config.sfpp_enum_drain_ms = 100;
    ingestProvider(40);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteBucket(dirB, kBucket));

    meshtastic_MeshPacket advert;
    TEST_ASSERT_TRUE(buildWindowAdvertFromDir(dirA, false, advert));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    myNodeInfo.my_node_num = LEARNER_NODE;
    learner->runOnce();
    std::vector<meshtastic_MeshPacket> initial = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, initial.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, initial[0]));
    // The 40-object listing spans several pages now that a page is sized to the signed budget.
    uint32_t total = 1;
    uint32_t pages = 0;
    for (uint32_t guard = 0; guard < 8 && pages < total; guard++) {
        for (const auto &p : drainProviderOne(100)) {
            const meshtastic_StoreForwardPlusPlus msg = decodeSfpp(p);
            if (msg.sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
                continue;
            if (pages == 0)
                total = msg.sr_frame != 0 ? ((msg.sr_frame >> 8) & 0xFF) : 1;
            TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, p));
            pages++;
        }
    }
    TEST_ASSERT_GREATER_THAN_UINT32(0, pages);
    std::vector<meshtastic_MeshPacket> wanted = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, wanted.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, wanted[0]));

    uint32_t served = 0;
    for (uint32_t i = 0; i < 64; i++) {
        for (const auto &out : drainProviderOne(100))
            if (decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                served++;
    }
    TEST_ASSERT_GREATER_THAN_UINT32(0, served);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(kServeReplyFrames, served);

    // Rolling boundary: still inside 10 min of the first send, so no frame beyond the reply budget.
    Time::setTestMillis(Time::getMillis() + 9 * 60 * 1000);
    uint32_t blocked = 0;
    for (uint32_t i = 0; i < 3; i++)
        for (const auto &out : drainProviderOne(100))
            if (decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                blocked++;
    TEST_ASSERT_EQUAL_UINT32(0, blocked);

    // Past 10 min from the first send the window rolls, so a fresh request is served again.
    Time::setTestMillis(Time::getMillis() + 2 * 60 * 1000);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, wanted[0]));
    uint32_t resumed = 0;
    for (uint32_t i = 0; i < 3; i++)
        for (const auto &out : drainProviderOne(100))
            if (decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                resumed++;
    TEST_ASSERT_GREATER_THAN_UINT32(0, resumed);
}

// A single requester gets a per-peer window budget, not the whole global pacer.
void test_fourRequestersShareTheServingWindow()
{
    portduino_config.sfpp_enum_drain_ms = 100;
    ingestProvider(32);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    TEST_ASSERT_EQUAL_UINT(32, ids.size());
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    constexpr NodeNum peers[4] = {0xA0000001, 0xA0000002, 0xA0000003, 0xA0000004};
    for (uint32_t p = 0; p < 4; p++) {
        meshtastic_StoreForwardPlusPlus msg = meshtastic_StoreForwardPlusPlus_init_default;
        msg.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST;
        msg.sr_version = sfppsr::kDerivationVersion;
        for (pb_size_t i = 0; i < 8; i++)
            msg.sr_short_ids[i] = ids[p * 8 + i];
        msg.sr_short_ids_count = 8;
        meshtastic_MeshPacket request = meshtastic_MeshPacket_init_zero;
        request.from = peers[p];
        request.to = PROVIDER_NODE;
        request.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        request.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
        myNodeInfo.my_node_num = PROVIDER_NODE;
        TEST_ASSERT_TRUE(provider->handleReceivedProtobuf(request, &msg));
    }
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());

    uint32_t frames[4] = {0, 0, 0, 0};
    for (uint32_t i = 0; i < 30; i++) {
        for (const auto &out : drainProviderOne(100)) {
            if (decodeSfpp(out).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                continue;
            for (uint32_t p = 0; p < 4; p++)
                if (out.to == peers[p])
                    frames[p]++;
        }
    }
    for (uint32_t p = 0; p < 4; p++)
        TEST_ASSERT_LESS_OR_EQUAL_UINT32(kServeReplyFrames / 4, frames[p]); // the reply budget, split four ways
}

void requestOneItemFrom(NodeNum peer, const uint8_t *root, pinsketch::Element id, ChannelIndex channel = 0)
{
    meshtastic_StoreForwardPlusPlus msg = meshtastic_StoreForwardPlusPlus_init_default;
    msg.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST;
    msg.sr_version = sfppsr::kDerivationVersion;
    msg.sr_short_ids[0] = id;
    msg.sr_short_ids_count = 1;
    meshtastic_MeshPacket request = meshtastic_MeshPacket_init_zero;
    request.from = peer;
    request.to = PROVIDER_NODE;
    request.channel = channel;
    request.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    request.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    myNodeInfo.my_node_num = PROVIDER_NODE;
    TEST_ASSERT_TRUE(provider->handleReceivedProtobuf(request, &msg));
}

bool drainReaches(NodeNum peer, uint32_t rounds)
{
    for (uint32_t i = 0; i < rounds; i++) {
        for (const auto &out : drainProviderOne(100)) {
            if (out.to == peer &&
                decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                return true;
        }
    }
    return false;
}

// A full table of idle (empty-queue) requesters yields one slot to a newcomer.
void test_fullIdleRequesterTableServesNewcomer()
{
    portduino_config.sfpp_enum_drain_ms = 100;
    ingestProvider(32);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    constexpr NodeNum first = 0xB0000001;
    for (uint32_t i = 0; i < 16; i++)
        requestOneItemFrom(first + i, root, ids[0]);
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());

    // Drain every queued frame so the requesters really are idle, not just quiet.
    for (uint32_t i = 0; i < 20; i++)
        drainProviderOne(100);

    Time::setTestMillis(Time::getMillis() + 2 * 100); // two drain intervals of idleness
    const NodeNum newcomer = first + 16;
    requestOneItemFrom(newcomer, root, ids[0]);
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());

    TEST_ASSERT_TRUE(drainReaches(newcomer, 20));
}

// A requester with frames still queued is busy even after a quiet drain interval: a newcomer
// must not take its slot, and every queued frame is still delivered.
void test_quietRequesterWithQueuedFramesKeepsItsSlot()
{
    portduino_config.sfpp_enum_drain_ms = 100;
    ingestProvider(32);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    constexpr NodeNum first = 0xD0000001;
    requestOneItemFrom(first, root, ids[0]);
    requestOneItemFrom(first, root, ids[1]); // a second frame still waiting its turn
    for (uint32_t i = 1; i < 16; i++)
        requestOneItemFrom(first + i, root, ids[0]);
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());

    Time::setTestMillis(Time::getMillis() + 2 * 100); // the whole table is quiet for a drain interval
    const NodeNum newcomer = first + 16;
    requestOneItemFrom(newcomer, root, ids[0]);
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());

    uint32_t victimFrames = 0;
    bool newcomerServed = false;
    for (uint32_t window = 0; window < 2; window++) {
        for (uint32_t i = 0; i < 32; i++) {
            for (const auto &out : drainProviderOne(100)) {
                if (decodeSfpp(out).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                    continue;
                if (out.to == newcomer)
                    newcomerServed = true;
                if (out.to == first)
                    victimFrames++;
            }
        }
        if (window == 0)
            Time::setTestMillis(Time::getMillis() + 10 * 60 * 1000); // the next serving window
    }

    TEST_ASSERT_FALSE(newcomerServed);
    TEST_ASSERT_EQUAL_UINT32(2, victimFrames);
}

// While every slot is active a newcomer is refused and no requester loses its slot.
void test_fullActiveRequesterTableKeepsSlots()
{
    portduino_config.sfpp_enum_drain_ms = 100;
    ingestProvider(32);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    constexpr NodeNum first = 0xC0000001;
    for (uint32_t i = 0; i < 16; i++)
        requestOneItemFrom(first + i, root, ids[0]);

    const NodeNum newcomer = first + 16;
    requestOneItemFrom(newcomer, root, ids[0]); // all 16 were heard from just now
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());

    uint32_t served = 0;
    bool newcomerServed = false;
    for (uint32_t i = 0; i < 30; i++) {
        for (const auto &out : drainProviderOne(100)) {
            if (decodeSfpp(out).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                continue;
            if (out.to == newcomer)
                newcomerServed = true;
            for (uint32_t p = 0; p < 16; p++)
                if (out.to == first + p)
                    served++;
        }
    }
    TEST_ASSERT_FALSE(newcomerServed);
    TEST_ASSERT_EQUAL_UINT32(16, served);
}

// --- sketch mode ---

// --- writer-missed recovery ---

void test_two_archives_derive_the_same_root()
{
    portduino_config.sfpp_db_path = dirB + "/";
    portduino_config.sfpp_repair = SFPP_REPAIR_ENUM;
    learner = new TestSfppModule();
    myNodeInfo.my_node_num = LEARNER_NODE;
    Time::setTestMillis(1000);
    learner->runOnce();

    uint8_t rootB[SFPP_HASH_SIZE] = {0};
    TEST_ASSERT_TRUE_MESSAGE(readMappingRoot(dirB, rootB), "a learner must derive its own root");

    portduino_config.sfpp_db_path = dirC + "/";
    learner2 = new TestSfppModule();
    myNodeInfo.my_node_num = LEARNER2_NODE;
    Time::setTestMillis(987654321);
    learner2->runOnce();

    uint8_t rootC[SFPP_HASH_SIZE] = {0};
    TEST_ASSERT_TRUE_MESSAGE(readMappingRoot(dirC, rootC), "a second learner must derive a root too");
    TEST_ASSERT_EQUAL_MEMORY(rootB, rootC, SFPP_HASH_SIZE);
}

// An advert decoded on another channel is not this channel's scope: it starts no pull, while the
// same advert on the primary does.
void test_advert_from_another_channel_is_ignored()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));

    meshtastic_MeshPacket advert = runProviderOnce();
    advert.channel = 1;
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
    advert.channel = 0;
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(1, stepPuller(learner, LEARNER_NODE).size());
}

void test_learner_advertises_its_derived_root()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    myNodeInfo.my_node_num = LEARNER_NODE;
    takeSent();

    learner->runOnce();

    std::vector<meshtastic_MeshPacket> sent = takeSent();
    TEST_ASSERT_EQUAL_UINT(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, decodeSfpp(sent[0]).sfpp_message_type);
}

// Every archive pulls from an advert; no role gates pulling.
void test_any_archive_pulls_from_an_advert()
{
    portduino_config.sfpp_db_path = dirB + "/";
    portduino_config.sfpp_repair = SFPP_REPAIR_ENUM;
    learner = new TestSfppModule();
    myNodeInfo.my_node_num = LEARNER_NODE;
    learner->runOnce(); // derive the root
    takeSent();

    meshtastic_MeshPacket advert;
    TEST_ASSERT_TRUE(buildOneObjectAdvert(advert));

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> sent = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, decodeSfpp(sent[0]).sfpp_message_type);
}

// --- broadcast listing ---

// Counts the packets of one SF++ type, optionally only those naming `bucket`.
uint32_t countType(const std::vector<meshtastic_MeshPacket> &sent, meshtastic_StoreForwardPlusPlus_SFPP_message_type type,
                   int64_t bucket = -1)
{
    uint32_t n = 0;
    for (const auto &p : sent) {
        const meshtastic_StoreForwardPlusPlus msg = decodeSfpp(p);
        if (msg.sfpp_message_type == type && (bucket < 0 || msg.bucket == (uint32_t)bucket))
            n++;
    }
    return n;
}

// Serves queued item frames from the provider and hands each to every listed archive that it is
// addressed to (a broadcast frame reaches them all). Returns the frames sent.
uint32_t serveItemsTo(std::vector<std::pair<TestSfppModule *, NodeNum>> hearers)
{
    uint32_t frames = 0;
    for (uint32_t guard = 0; guard < 64; guard++) {
        std::vector<meshtastic_MeshPacket> out = drainProviderOne(2000);
        if (out.empty())
            continue;
        if (decodeSfpp(out[0]).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
            break;
        for (const auto &frame : out) {
            for (auto &hearer : hearers)
                if (frame.to == NODENUM_BROADCAST || frame.to == hearer.second)
                    TEST_ASSERT_TRUE(deliver(hearer.first, hearer.second, frame));
            frames++;
        }
    }
    return frames;
}

// --- no provider ---

// Runs one archive's tick as that node and returns what it sent.
std::vector<meshtastic_MeshPacket> tick(TestSfppModule *module, NodeNum node, uint32_t advanceMs = 2000)
{
    Time::setTestMillis(Time::getMillis() + advanceMs);
    myNodeInfo.my_node_num = node;
    testRouter->sent.clear();
    module->runOnce();
    return takeSent();
}

struct Archive {
    TestSfppModule *module;
    NodeNum node;
};

// Ingests one text into `module`'s store, in `bucket`, with a fresh packet ID.
void ingestUnique(TestSfppModule *module, NodeNum node, uint32_t bucket, const char *text)
{
    IngestedText t;
    snprintf(t.text, sizeof(t.text), "%s", text);
    t.id = idForBucket(SENDER_NODE, t.text, bucket, nextTextId);
    t.bucket = bucket;
    nextTextId = t.id + 1;
    ingestOn(module, node, t.id, t.text);
    ingested.push_back(t);
}

// Ticks every archive in turn and hands each on-air packet to the others. Replies a receiver sends
// immediately are queued and delivered too, as a shared radio would carry them.
void runArchiveNetwork(const std::vector<Archive> &archives, uint32_t rounds)
{
    for (uint32_t round = 0; round < rounds; round++) {
        for (const auto &sender : archives) {
            sfppHarness(*sender.module).advertNow(); // this simulation has no minutes to wait between adverts
            std::vector<meshtastic_MeshPacket> pending = tick(sender.module, sender.node);
            for (size_t i = 0; i < pending.size() && i < 4096; i++) {
                const meshtastic_MeshPacket p = pending[i];
                for (const auto &hearer : archives) {
                    if (hearer.node == p.from)
                        continue;
                    deliver(hearer.module, hearer.node, p);
                    for (const auto &reply : takeSent())
                        pending.push_back(reply);
                }
            }
        }
    }
}

void assertSameStore(const std::string &one, const std::string &two)
{
    const BucketView a = readStore(one);
    const BucketView b = readStore(two);
    TEST_ASSERT_EQUAL_UINT32(a.count, b.count);
    TEST_ASSERT_EQUAL_UINT64(a.checksum, b.checksum);
}

// A hash-verified broadcast item frame carrying (from, id, cipher), sent by `sender`.
meshtastic_MeshPacket itemFrameFrom(NodeNum sender, PacketId id, const uint8_t *cipher, size_t len, uint8_t channel)
{
    std::vector<meshtastic_StoreForwardPlusPlus> frames;
    TEST_ASSERT_TRUE(sfppframe::split(cipher, len, NODENUM_BROADCAST, SENDER_NODE, id, 0, false, frames, sfppwire::WireLimits{}));
    TEST_ASSERT_EQUAL_UINT(1, frames.size());
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = sender;
    mp.to = NODENUM_BROADCAST;
    mp.channel = channel;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    mp.decoded.payload.size = pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes),
                                                 &meshtastic_StoreForwardPlusPlus_msg, &frames[0]);
    return mp;
}

// The learner is pulling the newest kBucket object from A and has asked for it. The item frame
// that answers arrives from another archive (UNKNOWN_NODE, which holds the same object and is
// serving someone else), and is stored: an object is accepted from any peer when it is one this
// archive asked for. An object nobody asked for, from the same peer, is still refused.
void test_objectFromAnyPeerIsAccepted()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    driveToItemRequest(learner, LEARNER_NODE);

    std::vector<meshtastic_MeshPacket> frames = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, frames.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME, decodeSfpp(frames[0]).sfpp_message_type);
    meshtastic_MeshPacket fromOther = frames[0];
    fromOther.from = UNKNOWN_NODE;
    fromOther.to = NODENUM_BROADCAST;
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, fromOther));
    assertConverged();

    const meshtastic_MeshPacket unasked = makeEncryptedCopy(makeText(SENDER_NODE, 0x7100, "nobody asked", agedNow()));
    TEST_ASSERT_TRUE(
        deliver(learner, LEARNER_NODE, itemFrameFrom(UNKNOWN_NODE, 0x7100, unasked.encrypted.bytes, unasked.encrypted.size)));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(3, readStore(dirB).count, "an object nobody asked for must not be stored");
}

// The derived root belongs to the primary channel, so an item frame that arrived on any other
// channel is not filed under it, even from the exchange peer with a wanted ID. The same frame on
// the primary channel is stored.
void test_itemFrameOnAnotherChannelIsRefused()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    driveToItemRequest(learner, LEARNER_NODE);

    std::vector<meshtastic_MeshPacket> frames = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, frames.size());
    meshtastic_MeshPacket onSecondary = frames[0];
    onSecondary.channel = 1;
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, onSecondary));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, readBucket(dirB, kBucket).count, "a frame from another channel must be refused");

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, frames[0]));
    assertConverged();
}

// A text that one archive heard and A missed reaches A through the ordinary advert and pull, with
// no push. The learner writes the text canonically and advertises kBucket; A pulls it from the
// learner. Mid-pull, A hears a third archive advertise a bucket they agree on; that advert names
// no leader, so the learner's item frames are still accepted.
void test_writer_missed_object_is_found_by_advert()
{
    ingestIntoBucket(kLowBucket, 1);
    ingestProvider(2);
    buildLearnerFromCopy();

    char text[24];
    snprintf(text, sizeof(text), "writer missed");
    const PacketId missedId = idForBucket(SENDER_NODE, text, kBucket, 0x60000);
    ingestOn(learner, LEARNER_NODE, missedId, text);
    TEST_ASSERT_EQUAL_UINT32(3, readBucket(dirB, kBucket).count);
    TEST_ASSERT_EQUAL_UINT32(2, readBucket(dirA, kBucket).count);

    std::vector<meshtastic_MeshPacket> sent = tick(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT32(0, countType(sent, meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)); // no push
    TEST_ASSERT_EQUAL_UINT32(1, countType(sent, meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT));
    meshtastic_MeshPacket advert;
    for (const auto &out : sent)
        if (decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT)
            advert = out;

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, advert));
    std::vector<meshtastic_MeshPacket> request = stepPuller(provider, PROVIDER_NODE);
    TEST_ASSERT_EQUAL_UINT32(1, countType(request, meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, 0));
    TEST_ASSERT_EQUAL_UINT32(LEARNER_NODE, decodeSfpp(request[0]).encapsulated_to);

    // A third archive's in-sync advert, heard mid-pull.
    meshtastic_MeshPacket thirdAdvert;
    TEST_ASSERT_TRUE(buildWindowAdvertFromDir(dirA, false, thirdAdvert));
    thirdAdvert.from = LEARNER2_NODE;
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, thirdAdvert));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, request[0]));
    std::vector<meshtastic_MeshPacket> provide = tick(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT32(1, countType(provide, meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE));
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, provide[0]));
    std::vector<meshtastic_MeshPacket> items = stepPuller(provider, PROVIDER_NODE);
    TEST_ASSERT_EQUAL_UINT32(1, countType(items, meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, items[0]));

    uint32_t frames = 0;
    for (uint32_t guard = 0; guard < 8; guard++) {
        for (const auto &out : tick(learner, LEARNER_NODE)) {
            if (decodeSfpp(out).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                continue;
            TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, out));
            frames++;
        }
    }
    TEST_ASSERT_EQUAL_UINT32(1, frames);
    TEST_ASSERT_EQUAL_UINT32(3, readBucket(dirA, kBucket).count);
    assertConverged(kBucket);
}

// Three archives each hold texts the others never heard. Every archive advertises, and each pulls
// a bucket it is behind on from whoever advertises it, until all three stores hold the same set.
void test_threeArchivesWithDifferentTextsConverge()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    buildSecondLearnerFromCopy();

    ingestUnique(provider, PROVIDER_NODE, kLowBucket, "alpha");
    ingestUnique(learner, LEARNER_NODE, kBucket, "bravo");
    ingestUnique(learner2, LEARNER2_NODE, kHighBucket, "charlie");

    runArchiveNetwork({{provider, PROVIDER_NODE}, {learner, LEARNER_NODE}, {learner2, LEARNER2_NODE}}, 240);

    assertSameStore(dirA, dirB);
    assertSameStore(dirA, dirC);
    TEST_ASSERT_EQUAL_UINT32(5, readStore(dirA).count);
    for (uint32_t bucket : {kLowBucket, kBucket, kHighBucket}) {
        const BucketView a = readBucket(dirA, bucket);
        TEST_ASSERT_EQUAL_UINT32(a.count, readBucket(dirB, bucket).count);
        TEST_ASSERT_EQUAL_UINT64(a.checksum, readBucket(dirB, bucket).checksum);
        TEST_ASSERT_EQUAL_UINT32(a.count, readBucket(dirC, bucket).count);
        TEST_ASSERT_EQUAL_UINT64(a.checksum, readBucket(dirC, bucket).checksum);
    }
}

// One archive is away while the other two exchange and converge. It returns and catches up from a
// present archive that is not the sender of the texts it missed; the other then catches up too.
void test_absentArchiveCatchesUpOnReturn()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    buildSecondLearnerFromCopy();

    ingestUnique(provider, PROVIDER_NODE, kLowBucket, "alpha");
    ingestUnique(learner, LEARNER_NODE, kBucket, "bravo");
    ingestUnique(learner2, LEARNER2_NODE, kHighBucket, "charlie");

    // C is away: A and B converge on their two stores.
    runArchiveNetwork({{provider, PROVIDER_NODE}, {learner, LEARNER_NODE}}, 240);
    assertSameStore(dirA, dirB);
    TEST_ASSERT_EQUAL_UINT32(4, readStore(dirA).count);
    TEST_ASSERT_EQUAL_UINT32(3, readStore(dirC).count);

    // C returns to B only. B holds alpha, which reached it from A, so C catches up from a holder
    // that did not send the text; B also picks up C's own text.
    runArchiveNetwork({{learner, LEARNER_NODE}, {learner2, LEARNER2_NODE}}, 240);
    assertSameStore(dirB, dirC);
    TEST_ASSERT_EQUAL_UINT32(5, readStore(dirC).count);
    TEST_ASSERT_EQUAL_UINT32(4, readStore(dirA).count);

    // A returns and converges with the other two.
    runArchiveNetwork({{provider, PROVIDER_NODE}, {learner, LEARNER_NODE}, {learner2, LEARNER2_NODE}}, 240);
    assertSameStore(dirA, dirB);
    assertSameStore(dirA, dirC);
    TEST_ASSERT_EQUAL_UINT32(5, readStore(dirA).count);
}

// An archive that never heard a text gets it while the only present holder is another archive,
// not the text's original sender.
void test_neverHeardTextArrivesFromAnotherArchive()
{
    ingestProvider(1);
    buildLearnerFromCopy();
    const IngestedText text = ingested[0];

    // C is empty but derives the same root, so it has heard no text at all.
    portduino_config.sfpp_db_path = dirC + "/";
    learner2 = new TestSfppModule();
    myNodeInfo.my_node_num = LEARNER2_NODE;
    learner2->runOnce();
    takeSent();
    TEST_ASSERT_EQUAL_UINT32(0, readStore(dirC).count);
    TEST_ASSERT_EQUAL_UINT32(1, readStore(dirB).count);

    // A is away. B is the only present holder and is not the original sender SENDER_NODE.
    runArchiveNetwork({{learner, LEARNER_NODE}, {learner2, LEARNER2_NODE}}, 120);

    TEST_ASSERT_EQUAL_UINT32(1, countRows(dirC, text.id));
    assertSameStore(dirB, dirC);
}

// --- configurable frame limits ---

// Ten short IDs per frame turns a 25-ID listing into three frames; the learner reassembles the
// whole listing and asks for all 25 missing objects, three item-request frames.
void test_maxIdsPerFrameSplitsListingIntoThreeFrames()
{
    const std::string yaml = "StoreAndForward:\n"
                             "  Enabled: true\n"
                             "  DBPath: " +
                             dirA +
                             "/\n"
                             "  Repair: enum\n"
                             "  EnumDrainMs: 100\n"
                             "  MaxIdsPerFrame: 10\n";
    TEST_ASSERT_TRUE(loadSfppYaml(yaml));

    ingestProvider(25);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 25));

    meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> requests = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, requests.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, requests[0]));

    std::vector<meshtastic_MeshPacket> provides;
    for (uint32_t i = 0; i < 20 && provides.size() < 3; i++) {
        for (const auto &out : drainProviderOne(100)) {
            if (decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
                provides.push_back(out);
        }
    }
    TEST_ASSERT_EQUAL_UINT(3, provides.size());

    uint32_t listed = 0;
    for (uint32_t i = 0; i < provides.size(); i++) {
        const meshtastic_StoreForwardPlusPlus msg = decodeSfpp(provides[i]);
        TEST_ASSERT_EQUAL_UINT32(3, msg.sr_frame >> 8);
        TEST_ASSERT_EQUAL_UINT32(i, msg.sr_frame & 0xFF);
        TEST_ASSERT_LESS_OR_EQUAL_UINT32(10, msg.sr_short_ids_count);
        listed += msg.sr_short_ids_count;
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provides[i]));
    }
    TEST_ASSERT_EQUAL_UINT32(25, listed);

    std::vector<meshtastic_MeshPacket> wanted = stepPullerTicks(learner, LEARNER_NODE, 3); // one per pacer slot
    uint32_t requested = 0;
    uint32_t requestFrames = 0;
    for (const auto &out : wanted) {
        const meshtastic_StoreForwardPlusPlus msg = decodeSfpp(out);
        if (msg.sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST)
            continue;
        requestFrames++;
        TEST_ASSERT_LESS_OR_EQUAL_UINT32(10, msg.sr_short_ids_count);
        requested += msg.sr_short_ids_count;
    }
    TEST_ASSERT_EQUAL_UINT32(3, requestFrames);
    TEST_ASSERT_EQUAL_UINT32(25, requested);
}

// The frame-limit key survives a parse -> emit -> parse -> emit round trip.
void test_frameLimitConfigRoundTrips()
{
    TEST_ASSERT_TRUE(loadSfppYaml("StoreAndForward:\n"
                                  "  Enabled: true\n"
                                  "  MaxIdsPerFrame: 12\n"));
    const std::string first = sfppBlock(portduino_config.emit_yaml());
    TEST_ASSERT_NOT_EQUAL(std::string::npos, first.find("MaxIdsPerFrame: 12"));

    TEST_ASSERT_TRUE(loadSfppYaml(first));
    const std::string second = sfppBlock(portduino_config.emit_yaml());
    TEST_ASSERT_EQUAL_STRING(first.c_str(), second.c_str());
}

// --- whole-window advert (Wdd) ---

// One advert names the whole window, not a rotating bucket: its count spans every content bucket.
void test_whole_window_advert_replaces_the_bucket_advert()
{
    ingestIntoBucket(kLowBucket, 3);
    ingestProvider(5);
    ingestIntoBucket(kHighBucket, 2);

    const meshtastic_StoreForwardPlusPlus advert = decodeSfpp(runProviderOnce());
    TEST_ASSERT_EQUAL_UINT(0, advert.sr_version); // the legacy per-bucket advert sets sr_version=1
    TEST_ASSERT_EQUAL_UINT32(10, advert.sr_count);
    TEST_ASSERT_TRUE(advert.scope != 0); // field 9 carries the packed scope now
}

// One advert per tick, and the wire names no bucket: the whole window is the unit.
void test_one_advert_per_tick_and_no_bucket_index()
{
    ingestIntoBucket(kLowBucket, 2);
    ingestProvider(3);
    ingestIntoBucket(kHighBucket, 1);

    const meshtastic_StoreForwardPlusPlus advert = decodeSfpp(runProviderOnce());
    TEST_ASSERT_EQUAL_UINT(0, advert.sr_version);
    TEST_ASSERT_EQUAL_UINT32(0, advert.bucket);
    TEST_ASSERT_EQUAL_UINT32(6, advert.sr_count);

    const meshtastic_StoreForwardPlusPlus second = decodeSfpp(runProviderOnce());
    TEST_ASSERT_EQUAL_UINT(0, second.sr_version);
    TEST_ASSERT_EQUAL_UINT32(0, second.bucket);
}

// Consecutive adverts each cover the whole window, including objects written since the last one.
void test_consecutive_adverts_cover_the_whole_window()
{
    ingestIntoBucket(kLowBucket, 2);
    ingestProvider(3);
    const meshtastic_StoreForwardPlusPlus first = decodeSfpp(runProviderOnce());
    TEST_ASSERT_EQUAL_UINT32(5, first.sr_count);
    TEST_ASSERT_EQUAL_UINT32(0, first.bucket);

    ingestIntoBucket(kHighBucket, 2);
    const meshtastic_StoreForwardPlusPlus second = decodeSfpp(runProviderOnce());
    TEST_ASSERT_EQUAL_UINT32(7, second.sr_count);
    TEST_ASSERT_EQUAL_UINT32(0, second.bucket);
    TEST_ASSERT_EQUAL_UINT(0, second.sr_version);

    sfppsr::Advert parsed;
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(second, parsed));
    TEST_ASSERT_EQUAL_UINT32(sfppsr::kWholeSetBucket, parsed.scope.bucket);
}

// The sketch capacity follows the writes since the previous advert: c = clamp(ceil(1.5 x writes), 4,
// the largest capacity a signed advert holds).
void test_advert_capacity_follows_writes_and_caps_at_48()
{
    ingestProvider(8); // ceil(1.5 x 8) = 12
    TEST_ASSERT_EQUAL_UINT(12 * 4, decodeSfpp(runProviderOnce()).message.size);

    // Nothing written since: the floor.
    TEST_ASSERT_EQUAL_UINT(4 * 4, decodeSfpp(runProviderOnce()).message.size);

    ingestProvider(40); // 1.5 x 40 = 60, capped to the signed ceiling
    TEST_ASSERT_EQUAL_UINT(sfppsr::maxAdvertCapacity() * 4, decodeSfpp(runProviderOnce()).message.size);
}

// The new advert carries the packed scope in field 9, declares the store, and omits sr_version.
void test_new_advert_carries_scope_and_no_sr_version()
{
    portduino_config.sfpp_retention_hours = 48;
    portduino_config.sfpp_window_hours = 24;
    ingestProvider(4);

    const meshtastic_StoreForwardPlusPlus msg = decodeSfpp(runProviderOnce());
    TEST_ASSERT_EQUAL_UINT(0, msg.sr_version);
    TEST_ASSERT_EQUAL_UINT(0, msg.root_hash.size);

    sfppsr::Advert advert;
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(msg, advert));
    TEST_ASSERT_EQUAL_UINT8(sfppsr::kAdvertSchemaVersion, advert.storeScope.version);
    TEST_ASSERT_EQUAL_UINT8(48, advert.storeScope.retentionHours);
    TEST_ASSERT_EQUAL_UINT8(4, advert.storeScope.windowEighths);
    TEST_ASSERT_EQUAL_UINT16(4, advert.storeScope.storeSize);
}

// A count gap larger than the advert's capacity cannot decode; the receiver goes straight to the
// whole-window listing instead of asking for a sketch it cannot resolve.
void test_whole_window_sketch_over_capacity_falls_back_to_listing()
{
    portduino_config.sfpp_repair = SFPP_REPAIR_SKETCH;
    ingestProvider(60); // ceil(1.5 x 60) caps at the signed ceiling
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(execSql(dirB, "delete from channel_messages;"));

    const meshtastic_MeshPacket advert = runProviderOnce();
    sfppsr::Advert parsed;
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(decodeSfpp(advert), parsed));
    TEST_ASSERT_EQUAL_UINT(sfppsr::maxAdvertCapacity(), parsed.sketch.capacity());
    TEST_ASSERT_GREATER_THAN_UINT32(parsed.sketch.capacity(), parsed.count);

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> sent = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, decodeSfpp(sent[0]).sfpp_message_type);
    TEST_ASSERT_EQUAL_UINT32(0, decodeSfpp(sent[0]).bucket); // no bucket on the wire
}

// The whole-window sketch resolves a difference of one, four, sixteen and forty-eight objects
// without falling back to a listing.
void test_whole_window_sketch_resolves_one_four_sixteen_and_forty_eight()
{
    portduino_config.sfpp_repair = SFPP_REPAIR_SKETCH;
    for (uint32_t missing : {1u, 4u, 16u, (uint32_t)sfppsr::maxAdvertCapacity()}) {
        ingestProvider(missing);
        delete learner;
        buildLearnerFromCopy();
        TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, missing));

        const meshtastic_MeshPacket advert = runProviderOnce();
        sfppsr::Advert parsed;
        TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(decodeSfpp(advert), parsed));
        TEST_ASSERT_TRUE(parsed.sketch.capacity() >= missing);

        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
        std::vector<meshtastic_MeshPacket> requests = stepPullerTicks(learner, LEARNER_NODE, 2); // 48 IDs take two frames
        TEST_ASSERT_EQUAL_UINT32(0, countType(requests, meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST));

        uint32_t asked = 0;
        for (const auto &request : requests) {
            const meshtastic_StoreForwardPlusPlus msg = decodeSfpp(request);
            TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, msg.sfpp_message_type);
            TEST_ASSERT_EQUAL_UINT32(0, msg.bucket); // no bucket on the wire
            asked += msg.sr_short_ids_count;
            TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request));
        }
        TEST_ASSERT_EQUAL_UINT32(missing, asked);
        TEST_ASSERT_EQUAL_UINT32(missing, drainItemFramesToLearner(missing));
        assertConverged();
    }
}

// IDs already in flight are not asked for again when a complete listing names them.
void test_item_in_flight_is_not_requested_twice_across_the_window()
{
    portduino_config.sfpp_repair = SFPP_REPAIR_SKETCH;
    ingestProvider(8);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 4));

    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> requests = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, requests.size());
    TEST_ASSERT_EQUAL_UINT32(4, decodeSfpp(requests[0]).sr_short_ids_count);

    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readAllShortIds(dirA, ids));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, buildWholeWindowListingPage(root, ids, 0, ids.size(), 0, 1)));

    TEST_ASSERT_EQUAL_UINT32(
        0, countType(stepPuller(learner, LEARNER_NODE), meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST));
}

// A sketch result larger than one request frame is split without repeating an ID, and a complete
// listing afterwards asks for neither the in-flight IDs nor the ones already held.
void test_split_or_fallback_skips_requested_and_held_items()
{
    portduino_config.sfpp_repair = SFPP_REPAIR_SKETCH;
    portduino_config.sfpp_max_ids_per_frame = 8; // several request frames, still inside one advert's sketch
    ingestProvider(28);
    buildLearnerFromCopy();
    const uint32_t missing = 20;
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, missing)); // eight held, twenty missing
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(sfppsr::maxAdvertCapacity(), missing);

    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    const size_t perFrame = sfppwire::maxShortIdsPerFrame(sfppWireLimits());
    const uint32_t requestFrames = (missing + (uint32_t)perFrame - 1) / (uint32_t)perFrame;
    TEST_ASSERT_GREATER_THAN_UINT32(1, requestFrames);
    std::vector<meshtastic_MeshPacket> requests = stepPullerTicks(learner, LEARNER_NODE, requestFrames);
    TEST_ASSERT_EQUAL_UINT(requestFrames, requests.size());

    std::vector<pinsketch::Element> asked;
    for (const auto &request : requests) {
        const meshtastic_StoreForwardPlusPlus msg = decodeSfpp(request);
        TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, msg.sfpp_message_type);
        asked.insert(asked.end(), msg.sr_short_ids, msg.sr_short_ids + msg.sr_short_ids_count);
        TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request));
    }
    std::sort(asked.begin(), asked.end());
    asked.erase(std::unique(asked.begin(), asked.end()), asked.end());
    TEST_ASSERT_EQUAL_UINT32(missing, asked.size());

    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readAllShortIds(dirA, ids));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, buildWholeWindowListingPage(root, ids, 0, perFrame, 0, 2)));
    TEST_ASSERT_TRUE(
        deliver(learner, LEARNER_NODE, buildWholeWindowListingPage(root, ids, perFrame, ids.size() - perFrame, 1, 2)));

    TEST_ASSERT_EQUAL_UINT32(
        0, countType(stepPuller(learner, LEARNER_NODE), meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST));
}

// An item frame for someone else, heard on the shared channel, fills the in-flight hole and is not
// asked for again.
void test_overheard_item_cancels_the_in_flight_request()
{
    portduino_config.sfpp_repair = SFPP_REPAIR_SKETCH;
    ingestProvider(2);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 2));

    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> requests = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, requests.size());
    TEST_ASSERT_EQUAL_UINT32(2, decodeSfpp(requests[0]).sr_short_ids_count);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, requests[0]));

    std::vector<meshtastic_MeshPacket> frames = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, frames.size());
    meshtastic_MeshPacket overheard = frames[0];
    overheard.from = UNKNOWN_NODE;
    overheard.to = LEARNER2_NODE; // served to another requester
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, overheard));

    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 240000).size());           // past the deadline: failed
    std::vector<meshtastic_MeshPacket> retries = stepPuller(learner, LEARNER_NODE, 30000); // the backoff ends
    TEST_ASSERT_EQUAL_UINT(1, retries.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, decodeSfpp(retries[0]).sfpp_message_type);
    TEST_ASSERT_EQUAL_UINT32(1, decodeSfpp(retries[0]).sr_short_ids_count);
}

// --- transport: channel encryption only ---

// SF++ frames are never PKI-encrypted, even addressed to one node with our key in place, so every
// node on the channel can read and file them. A text to one node is still PKI-encrypted.
void test_sfppFrameToOneNodeIsNotPkiEncrypted()
{
    config.security.private_key.size = 32;
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = 0;
    p.to = LEARNER_NODE;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    TEST_ASSERT_FALSE(wouldEncryptWithPKC(&p, 0, true));
    TEST_ASSERT_FALSE(wouldEncryptWithPKC(&p, 0, false));

    p.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    TEST_ASSERT_TRUE(wouldEncryptWithPKC(&p, 0, true));
}

// The module sees packets addressed to other nodes, so overheard item frames reach it.
void test_moduleIsPromiscuous()
{
    TEST_ASSERT_TRUE(provider->promiscuous());
}

// A PKI-encrypted frame comes from an old build; it is refused, so an advert that would start a
// pull starts nothing.
void test_pkiEncryptedFrameIsRefused()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));

    meshtastic_MeshPacket advert = runProviderOnce();
    advert.pki_encrypted = true;
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());

    advert.pki_encrypted = false;
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(1, stepPuller(learner, LEARNER_NODE).size()); // the same advert on the channel starts the pull
}

// Overheard adverts and item requests addressed to another node are not answered.
void test_overheardRequestOrAdvertForAnotherNodeIsNotAnswered()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));

    meshtastic_MeshPacket advert = runProviderOnce();
    advert.to = LEARNER2_NODE;
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());

    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    meshtastic_StoreForwardPlusPlus msg = meshtastic_StoreForwardPlusPlus_init_default;
    msg.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST;
    msg.sr_version = sfppsr::kDerivationVersion;
    msg.sr_short_ids[0] = ids[0];
    msg.sr_short_ids_count = 1;
    meshtastic_MeshPacket request = meshtastic_MeshPacket_init_zero;
    request.from = LEARNER_NODE;
    request.to = LEARNER2_NODE;
    request.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    request.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    myNodeInfo.my_node_num = PROVIDER_NODE;
    TEST_ASSERT_TRUE(provider->handleReceivedProtobuf(request, &msg));
    for (int i = 0; i < 4; i++)
        for (const auto &out : drainProviderOne(2000))
            TEST_ASSERT_NOT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME,
                                  decodeSfpp(out).sfpp_message_type);
}

// --- channel isolation ---

// A text addressed to one node is not channel history even when it is channel-encrypted (no PKI
// key, or ham mode): served as an item frame, it is not filed.
void test_recovered_text_to_one_node_is_not_filed()
{
    ingestProvider(1);
    buildLearnerFromCopy();
    const meshtastic_MeshPacket direct = makeEncryptedCopy([] {
        meshtastic_MeshPacket mp = makeText(SENDER_NODE, 0x7300, "to one node", agedNow());
        mp.to = LEARNER2_NODE;
        return mp;
    }());
    std::vector<meshtastic_StoreForwardPlusPlus> frames;
    TEST_ASSERT_TRUE(sfppframe::split(direct.encrypted.bytes, direct.encrypted.size, LEARNER2_NODE, SENDER_NODE, 0x7300, 0, false,
                                      frames, sfppwire::WireLimits{}));
    TEST_ASSERT_EQUAL_UINT(1, frames.size());
    uint8_t hash[SFPP_HASH_SIZE];
    sfppframe::messageHash(direct.encrypted.bytes, direct.encrypted.size, LEARNER2_NODE, SENDER_NODE, 0x7300, hash);
    const uint32_t id = sfppsr::shortId(hash, sizeof(hash));
    // A hole names it, so only the filing check stands between it and the store.
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirB, root));
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, id, UNKNOWN_NODE, 0, Time::getMillis()));
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = UNKNOWN_NODE;
    mp.to = NODENUM_BROADCAST;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    mp.decoded.payload.size = pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes),
                                                 &meshtastic_StoreForwardPlusPlus_msg, &frames[0]);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, mp));
    std::vector<pinsketch::Element> held;
    TEST_ASSERT_TRUE(readAllShortIds(dirB, held));
    TEST_ASSERT_FALSE_MESSAGE(containsId(held, id), "a text to one node must not be filed");
}

// Live capture takes only NODENUM_BROADCAST. A recovered object addressed to the no-LoRa broadcast -
// which isBroadcast also accepts - must not be filed, or recovery files what capture would not.
void test_recovered_no_lora_broadcast_text_is_not_filed()
{
    ingestProvider(1);
    buildLearnerFromCopy();
    const meshtastic_MeshPacket noLora = makeEncryptedCopy([] {
        meshtastic_MeshPacket mp = makeText(SENDER_NODE, 0x7301, "no lora", agedNow());
        mp.to = NODENUM_BROADCAST_NO_LORA;
        return mp;
    }());
    std::vector<meshtastic_StoreForwardPlusPlus> frames;
    TEST_ASSERT_TRUE(sfppframe::split(noLora.encrypted.bytes, noLora.encrypted.size, NODENUM_BROADCAST_NO_LORA, SENDER_NODE,
                                      0x7301, 0, false, frames, sfppwire::WireLimits{}));
    TEST_ASSERT_EQUAL_UINT(1, frames.size());
    uint8_t hash[SFPP_HASH_SIZE];
    sfppframe::messageHash(noLora.encrypted.bytes, noLora.encrypted.size, NODENUM_BROADCAST_NO_LORA, SENDER_NODE, 0x7301, hash);
    const uint32_t id = sfppsr::shortId(hash, sizeof(hash));
    // A hole names it, so only the filing check stands between it and the store.
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirB, root));
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, id, UNKNOWN_NODE, 0, Time::getMillis()));
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = UNKNOWN_NODE;
    mp.to = NODENUM_BROADCAST;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    mp.decoded.payload.size = pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes),
                                                 &meshtastic_StoreForwardPlusPlus_msg, &frames[0]);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, mp));
    std::vector<pinsketch::Element> held;
    TEST_ASSERT_TRUE(readAllShortIds(dirB, held));
    TEST_ASSERT_FALSE_MESSAGE(containsId(held, id), "a no-LoRa broadcast must not be filed");
}

// An archive files an object only if it is a text under the channel's key. A peer that holds a text
// encrypted under another key (as an archive with the old 1-byte-hash rule could) serves it under
// the primary's root; the learner files the real text it asked for and refuses that one.
void test_objectEncryptedUnderAnotherKeyIsRefused()
{
    ingestProvider(2);
    meshtastic_MeshPacket foreign = makeText(SENDER_NODE, 0x7200, "another channel", agedNow());
    uint8_t cipher[256];
    const size_t len = pb_encode_to_bytes(cipher, sizeof(cipher), &meshtastic_Data_msg, &foreign.decoded);
    CryptoKey otherKey = channels.getKey(0);
    otherKey.bytes[0] ^= 0xFF;
    crypto->setKey(otherKey);
    crypto->encryptPacket(SENDER_NODE, 0x7200, len, cipher);
    uint8_t hash[SFPP_HASH_SIZE];
    sfppframe::messageHash(cipher, len, NODENUM_BROADCAST, SENDER_NODE, 0x7200, hash);
    const uint32_t foreignId = sfppsr::shortId(hash, sizeof(hash));
    TEST_ASSERT_TRUE(insertCanonRow(dirA, 0x7200, cipher, len, hash, foreignId));

    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteObject(dirB, hash));
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    std::vector<pinsketch::Element> before;
    TEST_ASSERT_TRUE(readAllShortIds(dirB, before));

    runExchange();
    std::vector<pinsketch::Element> after;
    TEST_ASSERT_TRUE(readAllShortIds(dirB, after));
    TEST_ASSERT_EQUAL_UINT(before.size() + 1, after.size()); // the real text arrived
    TEST_ASSERT_FALSE_MESSAGE(containsId(after, foreignId), "a text under another key must not be filed");
}

uint32_t itemFramesDrained(uint32_t rounds)
{
    uint32_t frames = 0;
    for (uint32_t i = 0; i < rounds; i++)
        for (const auto &out : drainProviderOne(2000))
            if (decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                frames++;
    return frames;
}

void changePrimaryKey()
{
    meshtastic_Channel &primary = channels.getByIndex(0);
    primary.settings.psk.size = 16;
    memset(primary.settings.psk.bytes, 0x5A, 16);
    channels.onConfigChanged();
}

// An item request decoded on another channel is not answered from the primary's store; the same
// request on the primary is.
void test_itemRequestOnAnotherChannelIsNotAnswered()
{
    ingestProvider(3);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    requestOneItemFrom(LEARNER_NODE, root, ids[0], 1);
    TEST_ASSERT_EQUAL_UINT32(0, itemFramesDrained(4));
    requestOneItemFrom(LEARNER_NODE, root, ids[0], 0);
    TEST_ASSERT_EQUAL_UINT32(1, itemFramesDrained(4));
}

// After the primary's key changes, rows under the old root are never served: a request naming the
// old root gets nothing, and frames queued before the change are dropped, not sent under the new key.
void test_oldRootIsNotServedAfterAPrimaryKeyChange()
{
    ingestProvider(3);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    uint8_t oldRoot[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, oldRoot));

    requestOneItemFrom(LEARNER_NODE, oldRoot, ids[0]); // queued under the old key
    changePrimaryKey();
    TEST_ASSERT_EQUAL_UINT32(0, itemFramesDrained(4));

    requestOneItemFrom(LEARNER2_NODE, oldRoot, ids[1]);
    TEST_ASSERT_EQUAL_UINT32(0, itemFramesDrained(4));
}

// --- hole ledger model ---

const uint8_t kLedgerRoot[SFPP_HASH_SIZE] = {0xA1, 0xB2, 0xC3, 0xD4};

class CountingLedgerStore : public sfppledger::LedgerStore
{
  public:
    bool loadHoles(std::vector<sfppledger::LedgerHoleRecord> &) override
    {
        loads++;
        return false;
    }
    void saveHole(const sfppledger::LedgerHoleRecord &) override { saves++; }
    void dropHole(const uint8_t *, pinsketch::Element) override { drops++; }

    int loads = 0;
    int saves = 0;
    int drops = 0;
};

int countTableRows(const std::string &dir, const char *name)
{
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return -1;
    sqlite3_stmt *stmt = nullptr;
    int count = -1;
    const std::string sql = "select count(*) from " + std::string(name) + ";";
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW)
        count = sqlite3_column_int(stmt, 0);
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);
    return count;
}

class RecordingLedgerStore : public sfppledger::LedgerStore
{
  public:
    bool loadHoles(std::vector<sfppledger::LedgerHoleRecord> &out) override
    {
        out = seeded;
        return true;
    }
    void saveHole(const sfppledger::LedgerHoleRecord &record) override { saved.push_back(record); }
    void dropHole(const uint8_t *, pinsketch::Element) override { drops++; }

    std::vector<sfppledger::LedgerHoleRecord> seeded;
    std::vector<sfppledger::LedgerHoleRecord> saved;
    int drops = 0;
};

// The persistence seam stays inert: every ledger mutation runs with a store attached, and the store
// is never asked to load, save or drop anything.
void test_ledger_store_seam_is_inert()
{
    CountingLedgerStore fake;
    sfppledger::HoleLedger ledger(8, 1000, 8000, &fake);
    TEST_ASSERT_TRUE(ledger.noteHole(kLedgerRoot, 1, LEARNER_NODE, 0, 0));
    TEST_ASSERT_TRUE(ledger.noteHole(kLedgerRoot, 2, LEARNER_NODE, 0, 0));
    ledger.strike(kLedgerRoot, 1, LEARNER_NODE, 0);
    ledger.filled(kLedgerRoot, 2);
    ledger.reviveQuarantinedOnSummary(kLedgerRoot, 1, 5000);
    TEST_ASSERT_TRUE(ledger.noteHole(kLedgerRoot, 3, LEARNER_NODE, 0, 0));
    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(ledger.nextDue(0, due));
    ledger.failed(kLedgerRoot, 3, 0);
    ledger.notHeld(kLedgerRoot, 3, LEARNER_NODE, 0);
    ledger.expire(1000000, 0);

    TEST_ASSERT_EQUAL_INT(0, fake.loads);
    TEST_ASSERT_EQUAL_INT(0, fake.saves);
    TEST_ASSERT_EQUAL_INT(0, fake.drops);
}

// An exchange mutates the ledger with an inert store attached, and the archive writes no hole.
void test_exchange_leaves_the_hole_table_empty()
{
    ingestProvider(1);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    CountingLedgerStore fake;
    sfppHarness(*learner).ledger().testAttachStore(&fake);

    const Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemFrames);

    TEST_ASSERT_EQUAL_INT(0, fake.loads);
    TEST_ASSERT_EQUAL_INT(0, fake.saves);
    TEST_ASSERT_EQUAL_INT(0, fake.drops);
    TEST_ASSERT_EQUAL_INT(0, countTableRows(dirB, "holes"));
    sfppHarness(*learner).ledger().testAttachStore(nullptr);
}

// Each mutation the ledger had left unhooked writes through the seam: a request in flight, a
// quarantine decided by nextDue, a released request, and an eviction at capacity.
void test_every_hole_mutation_reaches_the_store()
{
    using L = sfppledger::HoleLedger;

    RecordingLedgerStore fake;
    L ledger(8, 1000, 8000);
    ledger.attachStore(&fake);
    TEST_ASSERT_TRUE(ledger.noteHole(kLedgerRoot, 1, LEARNER_NODE, 0, 1000));
    const size_t afterNote = fake.saved.size();

    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(ledger.nextDue(2000, due));
    TEST_ASSERT_EQUAL_UINT(afterNote + 1, fake.saved.size());
    TEST_ASSERT_EQUAL(sfppledger::HoleState::InFlight, fake.saved.back().state);
    TEST_ASSERT_EQUAL_UINT32(LEARNER_NODE, fake.saved.back().inFlightPeer);

    ledger.release(kLedgerRoot, 1);
    TEST_ASSERT_EQUAL_UINT(afterNote + 2, fake.saved.size());
    TEST_ASSERT_EQUAL(sfppledger::HoleState::Open, fake.saved.back().state);
    TEST_ASSERT_EQUAL_UINT16(0, fake.saved.back().attempts);

    RecordingLedgerStore seeded;
    sfppledger::LedgerHoleRecord record;
    memcpy(record.root, kLedgerRoot, SFPP_HASH_SIZE);
    record.id = 9;
    record.sources.push_back({LEARNER_NODE, 0, true});
    record.state = sfppledger::HoleState::Open;
    seeded.seeded.push_back(record);
    L quarantining(8, 1000, 8000);
    quarantining.attachStore(&seeded);
    TEST_ASSERT_EQUAL_UINT(1, quarantining.size());
    TEST_ASSERT_FALSE(quarantining.nextDue(5000, due));
    TEST_ASSERT_EQUAL_UINT(1, seeded.saved.size());
    TEST_ASSERT_EQUAL(sfppledger::HoleState::Quarantined, seeded.saved.back().state);

    RecordingLedgerStore small;
    L evicting(1, 1000, 8000);
    evicting.attachStore(&small);
    TEST_ASSERT_TRUE(evicting.noteHole(kLedgerRoot, 1, LEARNER_NODE, 0, 0));
    TEST_ASSERT_TRUE(evicting.noteHole(kLedgerRoot, 2, LEARNER_NODE, 0, 0));
    TEST_ASSERT_EQUAL_INT(1, small.drops);
    TEST_ASSERT_EQUAL_UINT(1, evicting.size());
    TEST_ASSERT_NULL(evicting.find(kLedgerRoot, 1));
}

// A good-time archive restores its holes, sources, attempts and quarantine across a reopen. A
// request that was in flight when the process died comes back open and due, with its attempt kept.
void test_holes_survive_a_reopen()
{
    using L = sfppledger::HoleLedger;
    ingestProvider(1);
    buildLearnerFromCopy();

    L &ledger = sfppHarness(*learner).ledger();
    const uint32_t now = Time::getMillis();
    TEST_ASSERT_TRUE(ledger.noteHole(kLedgerRoot, 1, LEARNER_NODE, 100, now));
    TEST_ASSERT_TRUE(ledger.noteHole(kLedgerRoot, 2, LEARNER_NODE, 200, now));
    TEST_ASSERT_TRUE(ledger.noteHole(kLedgerRoot, 2, LEARNER2_NODE, 200, now));
    ledger.strike(kLedgerRoot, 2, LEARNER_NODE, now);
    ledger.strike(kLedgerRoot, 2, LEARNER2_NODE, now);
    TEST_ASSERT_TRUE(ledger.quarantined(kLedgerRoot, 2));
    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(ledger.nextDue(now, due));
    TEST_ASSERT_EQUAL_UINT32(1, due.id);

    delete learner;
    learner = nullptr;
    portduino_config.sfpp_db_path = dirB + "/";
    learner = new TestSfppModule();

    L &restored = sfppHarness(*learner).ledger();
    TEST_ASSERT_EQUAL_UINT(2, restored.size());
    const sfppledger::Hole *inflight = restored.find(kLedgerRoot, 1);
    TEST_ASSERT_NOT_NULL(inflight);
    TEST_ASSERT_EQUAL(sfppledger::HoleState::Open, inflight->state);
    TEST_ASSERT_EQUAL_UINT32(0, inflight->inFlightPeer);
    TEST_ASSERT_EQUAL_UINT16(1, inflight->attempts);
    TEST_ASSERT_EQUAL_UINT32(100, inflight->ageAtSeenS);
    TEST_ASSERT_EQUAL_UINT32(now, inflight->firstSeenMs);
    TEST_ASSERT_EQUAL_UINT32(now, inflight->nextRetryMs);
    TEST_ASSERT_EQUAL_UINT(1, inflight->sources.size());
    TEST_ASSERT_EQUAL_UINT32(LEARNER_NODE, inflight->sources[0].peer);
    TEST_ASSERT_EQUAL_UINT16(1, inflight->sources[0].attempts);
    const sfppledger::Hole *quarantined = restored.find(kLedgerRoot, 2);
    TEST_ASSERT_NOT_NULL(quarantined);
    TEST_ASSERT_EQUAL(sfppledger::HoleState::Quarantined, quarantined->state);
    TEST_ASSERT_EQUAL_UINT(2, quarantined->sources.size());
    TEST_ASSERT_EQUAL_UINT32(LEARNER_NODE, quarantined->sources[0].peer);
    TEST_ASSERT_EQUAL_UINT32(LEARNER2_NODE, quarantined->sources[1].peer);
    TEST_ASSERT_TRUE(quarantined->sources[0].struck);
    TEST_ASSERT_TRUE(quarantined->sources[1].struck);

    sfppledger::DueRequest due2;
    TEST_ASSERT_TRUE(restored.nextDue(now, due2));
    TEST_ASSERT_EQUAL_UINT32(1, due2.id);
}

// A clockless boot restores the holes a good-time session persisted, dating their wall stamps from
// the last epoch the store saw; a write made while clockless still stays in memory only.
void test_clockless_archive_restores_its_holes()
{
    ingestProvider(1);
    buildLearnerFromCopy();

    const uint32_t now = Time::getMillis();
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(kLedgerRoot, 1, LEARNER_NODE, 100, now));
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(kLedgerRoot, 2, LEARNER2_NODE, 200, now));
    TEST_ASSERT_EQUAL_INT(2, countTableRows(dirB, "holes"));

    delete learner;
    learner = nullptr;
    resetRTCStateForTests();
    portduino_config.sfpp_db_path = dirB + "/";
    learner = new TestSfppModule();

    const sfppledger::HoleLedger &restored = sfppHarness(*learner).ledger();
    TEST_ASSERT_EQUAL_UINT(2, restored.size());
    const sfppledger::Hole *first = restored.find(kLedgerRoot, 1);
    TEST_ASSERT_NOT_NULL(first);
    TEST_ASSERT_EQUAL_UINT32(100, first->ageAtSeenS);
    TEST_ASSERT_NOT_NULL(restored.find(kLedgerRoot, 2));

    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(kLedgerRoot, 3, LEARNER_NODE, 0, Time::getMillis()));
    TEST_ASSERT_EQUAL_INT(2, countTableRows(dirB, "holes"));
}

// A clockless boot with no epoch reference at all starts empty, and leaves the rows for a later
// boot that does have one.
void test_clockless_boot_without_a_reference_starts_empty()
{
    ingestProvider(1);
    buildLearnerFromCopy();

    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(kLedgerRoot, 1, LEARNER_NODE, 0, Time::getMillis()));
    TEST_ASSERT_EQUAL_INT(1, countTableRows(dirB, "holes"));

    delete learner;
    learner = nullptr;
    TEST_ASSERT_TRUE(execSql(dirB, "update time_state set last_epoch = 0;"));
    resetRTCStateForTests();
    Time::setTestMillis(3000);
    portduino_config.sfpp_db_path = dirB + "/";
    learner = new TestSfppModule();

    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).ledger().size());
    TEST_ASSERT_EQUAL_INT(1, countTableRows(dirB, "holes"));
}

// A saved hole can carry a wall stamp a few seconds past the last epoch the store recorded. On a
// clockless boot whose uptime is shorter than that gap the stamp maps into the future; the restore
// clamps it to now, so expiry keeps the hole.
void test_clockless_restore_clamps_a_future_stamp()
{
    ingestProvider(1);
    buildLearnerFromCopy();

    const uint32_t now = Time::getMillis();
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(kLedgerRoot, 1, LEARNER_NODE, 0, now));
    TEST_ASSERT_EQUAL_INT(1, countTableRows(dirB, "holes"));

    delete learner;
    learner = nullptr;
    TEST_ASSERT_TRUE(execSql(dirB, "update holes set first_seen = first_seen + 10;"));
    resetRTCStateForTests();
    Time::setTestMillis(3000); // the stamp is seven seconds ahead of this boot's uptime
    portduino_config.sfpp_db_path = dirB + "/";
    learner = new TestSfppModule();

    const uint32_t nowMono = Time::getMillis();
    const sfppledger::HoleLedger &restored = sfppHarness(*learner).ledger();
    TEST_ASSERT_EQUAL_UINT(1, restored.size());
    const sfppledger::Hole *hole = restored.find(kLedgerRoot, 1);
    TEST_ASSERT_NOT_NULL(hole);
    TEST_ASSERT_EQUAL_UINT32(nowMono, hole->firstSeenMs);

    sfppHarness(*learner).ledger().expire(nowMono, 48 * 60 * 60);
    TEST_ASSERT_NOT_NULL(restored.find(kLedgerRoot, 1));
}

// A hole whose only source never answers is quarantined after a bounded number of attempts instead
// of being asked until it ages out of the window; expiry still drops it past the window.
void test_sole_silent_source_is_quarantined()
{
    using L = sfppledger::HoleLedger;
    L ledger;
    TEST_ASSERT_TRUE(ledger.noteHole(kLedgerRoot, 0x1234, LEARNER_NODE, 3600, 0));
    uint32_t now = 0;
    for (uint16_t i = 0; i < L::kSoleSourceAttempts; i++) {
        sfppledger::DueRequest due;
        now += L::kMaxBackoffMs;
        TEST_ASSERT_FALSE(ledger.quarantined(kLedgerRoot, 0x1234));
        TEST_ASSERT_TRUE(ledger.nextDue(now, due));
        ledger.failed(kLedgerRoot, 0x1234, now);
    }
    TEST_ASSERT_TRUE(ledger.quarantined(kLedgerRoot, 0x1234));
    sfppledger::DueRequest due;
    TEST_ASSERT_FALSE(ledger.nextDue(now + L::kMaxBackoffMs, due));
    ledger.expire(now, now / 1000 + 3600 - 1);
    TEST_ASSERT_EQUAL_UINT(0, ledger.size());
}

// One peer's reply history is bounded on its own, and the global cap does not evict it for another.
void test_recent_replies_are_bounded_per_peer()
{
    SfppPuller &puller = sfppHarness(*provider).probe().puller();
    for (int i = 0; i < 100; i++)
        puller.testNoteInboundReply(PROVIDER_NODE);
    TEST_ASSERT_EQUAL_UINT(2 * kServeReplyFrames, puller.testRecentReplies(PROVIDER_NODE));

    puller.testNoteInboundReply(LEARNER_NODE);
    for (uint32_t peer = 100; peer < 106; peer++)
        for (int i = 0; i < 2 * kServeReplyFrames; i++)
            puller.testNoteInboundReply(peer);

    TEST_ASSERT_EQUAL_UINT(2 * kServeReplyFrames, puller.testRecentReplies(PROVIDER_NODE));
    TEST_ASSERT_EQUAL_UINT(1, puller.testRecentReplies(LEARNER_NODE));
    TEST_ASSERT_LESS_OR_EQUAL_UINT(256, puller.testRecentRepliesTotal());
}

// Each failure doubles the delay before the next request, up to the cap.
void test_backoff_doubles_to_the_cap()
{
    sfppledger::HoleLedger ledger(8, 1000, 4000);
    ledger.noteHole(kLedgerRoot, 7, LEARNER_NODE, 0, 0);
    uint32_t now = 0;
    const uint32_t expected[] = {1000, 2000, 4000, 4000}; // a sole source is quarantined after these
    for (uint32_t delay : expected) {
        sfppledger::DueRequest due;
        TEST_ASSERT_TRUE(ledger.nextDue(now, due));
        ledger.failed(kLedgerRoot, 7, now);
        TEST_ASSERT_FALSE(ledger.nextDue(now + delay - 1, due));
        now += delay;
    }
}

// A new source is added without touching the backoff; noting a hole never sends anything.
void test_advert_adds_a_source_without_resetting_backoff()
{
    sfppledger::HoleLedger ledger(8, 1000, 8000);
    ledger.noteHole(kLedgerRoot, 7, LEARNER_NODE, 0, 0);
    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(ledger.nextDue(0, due));
    TEST_ASSERT_EQUAL_UINT32(LEARNER_NODE, due.peer);
    ledger.failed(kLedgerRoot, 7, 0);
    ledger.nextDue(1000, due);
    ledger.failed(kLedgerRoot, 7, 1000); // next retry at 3000

    TEST_ASSERT_TRUE(ledger.noteHole(kLedgerRoot, 7, LEARNER2_NODE, 0, 1500));
    TEST_ASSERT_EQUAL_UINT(2, ledger.find(kLedgerRoot, 7)->sources.size());
    TEST_ASSERT_FALSE(ledger.nextDue(2999, due));
    TEST_ASSERT_TRUE(ledger.nextDue(3000, due));
    TEST_ASSERT_EQUAL_UINT32(LEARNER2_NODE, due.peer); // the source asked least so far
}

// A hole in flight is not handed out again until it fails or fills.
void test_one_request_in_flight_per_hole()
{
    sfppledger::HoleLedger ledger;
    ledger.noteHole(kLedgerRoot, 9, LEARNER_NODE, 0, 0);
    ledger.noteHole(kLedgerRoot, 9, LEARNER2_NODE, 0, 0);
    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(ledger.nextDue(0, due));
    TEST_ASSERT_FALSE(ledger.nextDue(10 * 60 * 1000, due));
    ledger.filled(kLedgerRoot, 9);
    TEST_ASSERT_EQUAL_UINT(0, ledger.size());
}

// Full: a quarantined hole is evicted before an open one; once every source is struck the hole is
// quarantined, and a new source reopens it once.
void test_ledger_bounds_evict_quarantined_first()
{
    sfppledger::HoleLedger ledger(2, 1000, 8000);
    ledger.noteHole(kLedgerRoot, 1, LEARNER_NODE, 100, 0);
    ledger.noteHole(kLedgerRoot, 2, LEARNER_NODE, 500, 0); // older, but stays open
    ledger.strike(kLedgerRoot, 1, LEARNER_NODE, 0);
    TEST_ASSERT_TRUE(ledger.quarantined(kLedgerRoot, 1));

    TEST_ASSERT_TRUE(ledger.noteHole(kLedgerRoot, 3, LEARNER_NODE, 0, 0));
    TEST_ASSERT_NULL(ledger.find(kLedgerRoot, 1));
    TEST_ASSERT_NOT_NULL(ledger.find(kLedgerRoot, 2));

    ledger.strike(kLedgerRoot, 3, LEARNER_NODE, 0);
    TEST_ASSERT_TRUE(ledger.quarantined(kLedgerRoot, 3));
    ledger.noteHole(kLedgerRoot, 3, LEARNER2_NODE, 0, 0);
    TEST_ASSERT_FALSE(ledger.quarantined(kLedgerRoot, 3)); // revived once for the new source
    ledger.strike(kLedgerRoot, 3, LEARNER2_NODE, 0);
    ledger.noteHole(kLedgerRoot, 3, UNKNOWN_NODE, 0, 0);
    TEST_ASSERT_TRUE(ledger.quarantined(kLedgerRoot, 3)); // only once
}

// A peer whose holes end struck gets fewer requests: twelve per window, halved per recent strike to a
// floor of one. A hole whose only source is out of budget waits (it is not quarantined), and the
// budget recovers as strikes decay.
void test_peer_advertising_unserved_ids_gets_a_reduced_budget()
{
    using L = sfppledger::HoleLedger;
    L ledger;
    const uint32_t peer = LEARNER_NODE;
    TEST_ASSERT_EQUAL_UINT8(L::kPeerRequestsPerWindow, ledger.peerBudgetLeft(peer, 0));
    for (pinsketch::Element id = 1; id <= 3; id++) {
        ledger.noteHole(kLedgerRoot, id, peer, 0, 0);
        ledger.strike(kLedgerRoot, id, peer, 0);
    }
    TEST_ASSERT_EQUAL_UINT8(L::kPeerRequestsPerWindow >> 3, ledger.peerBudgetLeft(peer, 0));

    ledger.noteHole(kLedgerRoot, 9, peer, 0, 0);
    for (uint8_t i = 0; i < (L::kPeerRequestsPerWindow >> 3); i++)
        ledger.chargePeer(peer, 0);
    TEST_ASSERT_EQUAL_UINT8(0, ledger.peerBudgetLeft(peer, 0));
    sfppledger::DueRequest due;
    TEST_ASSERT_FALSE(ledger.nextDue(0, due));
    TEST_ASSERT_FALSE(ledger.quarantined(kLedgerRoot, 9)); // waiting for budget, not given up
    uint32_t at = 0;
    TEST_ASSERT_TRUE(ledger.nextDueAt(at, 0));
    TEST_ASSERT_EQUAL_UINT32(L::kPeerWindowMs, at); // due when the window turns over

    TEST_ASSERT_TRUE(ledger.nextDue(L::kPeerWindowMs, due));
    TEST_ASSERT_EQUAL_UINT32(9, due.id);
    TEST_ASSERT_EQUAL_UINT8(L::kPeerRequestsPerWindow, ledger.peerBudgetLeft(peer, 3 * L::kStrikeDecayMs + 1));
}

// A request spends one unit of its peer's budget however many holes it carries, and only when it
// went on air.
void test_a_request_spends_one_unit_of_budget()
{
    ingestProvider(6);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 4));
    driveToItemRequest(learner, LEARNER_NODE); // a listing request, then one item request for four holes
    TEST_ASSERT_EQUAL_UINT8(sfppledger::HoleLedger::kPeerRequestsPerWindow - 2,
                            sfppHarness(*learner).ledger().peerBudgetLeft(PROVIDER_NODE, Time::getMillis()));
}

// A strike keeps its fractional hour: a second strike 15 minutes after the first does not restart
// the decay clock, so the first strike still decays an hour after it landed.
void test_strike_decay_keeps_fractional_hours()
{
    using L = sfppledger::HoleLedger;
    L ledger;
    const uint32_t peer = LEARNER_NODE;
    const uint32_t quarter = L::kStrikeDecayMs / 4;
    ledger.noteHole(kLedgerRoot, 1, peer, 0, 0);
    ledger.strike(kLedgerRoot, 1, peer, 0);
    ledger.noteHole(kLedgerRoot, 2, peer, 0, quarter);
    ledger.strike(kLedgerRoot, 2, peer, quarter);
    TEST_ASSERT_TRUE(ledger.isDemoted(peer, quarter));            // two strikes, so it is below the measured peers
    TEST_ASSERT_FALSE(ledger.isDemoted(peer, L::kStrikeDecayMs)); // the first strike's hour has passed
    TEST_ASSERT_EQUAL_UINT8(L::kPeerRequestsPerWindow >> 1, ledger.peerBudgetLeft(peer, L::kStrikeDecayMs));
}

// Eviction keeps a peer that has spent its window budget while an unspent record can go instead.
void test_eviction_keeps_a_peer_with_a_spent_budget()
{
    using L = sfppledger::HoleLedger;
    L ledger(2);
    const uint32_t spent = LEARNER_NODE;
    const uint32_t other = LEARNER2_NODE;
    ledger.chargePeer(spent, 0);
    TEST_ASSERT_EQUAL_UINT8(L::kPeerRequestsPerWindow - 1, ledger.peerBudgetLeft(spent, 0));
    ledger.setPeerLoss(other, 10, true);
    ledger.noteHole(kLedgerRoot, 1, other, 0, 1000);
    ledger.strike(kLedgerRoot, 1, other, 1000); // struck later, but its budget is untouched

    ledger.setPeerLoss(UNKNOWN_NODE, 10, true); // full: the unspent record goes, not the spent one
    TEST_ASSERT_EQUAL_UINT8(L::kPeerRequestsPerWindow - 1, ledger.peerBudgetLeft(spent, 0));
}

// --- peer loss measurement ---

// Adverts every 60 s, then a 180 s gap: two adverts were missed, so the inbound loss rises from zero.
// Nothing is counted until three gaps have shown the cadence.
void test_missed_adverts_estimate_inbound_loss()
{
    sfpplink::PeerLinks links;
    for (uint32_t t = 0; t <= 300; t += 60)
        links.noteAdvert(LEARNER_NODE, t * 1000);
    TEST_ASSERT_EQUAL_UINT32(60 * 1000, links.find(LEARNER_NODE)->baseIntervalMs);
    TEST_ASSERT_EQUAL_UINT16(3, links.find(LEARNER_NODE)->inboundSamples);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, links.find(LEARNER_NODE)->inboundLoss);
    links.noteAdvert(LEARNER_NODE, 480 * 1000); // three intervals: one heard, two missed
    TEST_ASSERT_EQUAL_UINT16(6, links.find(LEARNER_NODE)->inboundSamples);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 2.0f / 6.0f, links.find(LEARNER_NODE)->inboundLoss);
    TEST_ASSERT_EQUAL_UINT8(33, links.lossPercent(LEARNER_NODE));
}

// An extra advert soon after a regular one (an answer to a request, or a retry) is not the peer's
// cadence, so the regular gaps after it are not read as missed adverts.
void test_one_close_pair_does_not_set_the_cadence()
{
    sfpplink::PeerLinks links;
    for (uint32_t t = 0; t <= 2400; t += 600)
        links.noteAdvert(LEARNER_NODE, t * 1000);
    links.noteAdvert(LEARNER_NODE, 2410 * 1000); // 10 s later
    for (uint32_t t = 3000; t <= 6000; t += 600)
        links.noteAdvert(LEARNER_NODE, t * 1000);
    TEST_ASSERT_EQUAL_UINT32(600 * 1000, links.find(LEARNER_NODE)->baseIntervalMs);
    TEST_ASSERT_EQUAL_UINT8(0, links.lossPercent(LEARNER_NODE));
}

// A peer that slows its adverts is re-learned from its recent gaps, not rated lossy for ever.
void test_a_slower_cadence_is_learned()
{
    sfpplink::PeerLinks links;
    uint32_t t = 0;
    for (; t <= 600; t += 60)
        links.noteAdvert(LEARNER_NODE, t * 1000);
    for (int i = 0; i < 30; i++, t += 180)
        links.noteAdvert(LEARNER_NODE, t * 1000);
    TEST_ASSERT_EQUAL_UINT32(180 * 1000, links.find(LEARNER_NODE)->baseIntervalMs);
    TEST_ASSERT_TRUE(links.lossPercent(LEARNER_NODE) < 10);
}

// The object a request asked for arrives from another archive first: the asked peer delivered
// nothing, but it was not given the chance, so the request is no sample of its loss either way.
void test_objects_from_another_source_do_not_rate_the_asked_peer()
{
    portduino_config.sfpp_repair = SFPP_REPAIR_SKETCH;
    ingestProvider(2);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, runProviderOnce()));
    std::vector<meshtastic_MeshPacket> requests = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, requests.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, requests[0]));
    std::vector<meshtastic_MeshPacket> frames = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, frames.size());
    meshtastic_MeshPacket overheard = frames[0];
    overheard.from = UNKNOWN_NODE;
    overheard.to = LEARNER2_NODE;
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, overheard));

    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());
    const sfpplink::PeerLink *link = sfppHarness(*learner).peerLinks().find(PROVIDER_NODE);
    TEST_ASSERT_TRUE(link == nullptr || link->roundTripSamples == 0);
}

// Two requests answered in full and two not at all: half the round trips were lost.
void test_request_reply_ratio_estimates_round_trip_loss()
{
    sfpplink::PeerLinks links;
    links.noteExchange(LEARNER_NODE, 4, 4);
    links.noteExchange(LEARNER_NODE, 1, 0);
    links.noteExchange(LEARNER_NODE, 4, 4);
    links.noteExchange(LEARNER_NODE, 3, 0);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.5f, links.find(LEARNER_NODE)->roundTripLoss);
    links.noteExchange(LEARNER_NODE, 4, 2); // half of one request arrived
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.5f, links.find(LEARNER_NODE)->roundTripLoss);
}

// The average is a running mean for the first eight samples, then each sample moves it an eighth,
// so old behaviour decays rather than counting for ever.
void test_loss_average_decays_with_samples()
{
    sfpplink::PeerLinks links;
    for (int i = 0; i < 20; i++)
        links.noteExchange(LEARNER_NODE, 1, 1);
    links.noteExchange(LEARNER_NODE, 1, 0);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.125f, links.find(LEARNER_NODE)->roundTripLoss);
    for (int i = 0; i < 40; i++)
        links.noteExchange(LEARNER_NODE, 1, 1);
    TEST_ASSERT_TRUE(links.find(LEARNER_NODE)->roundTripLoss < 0.001f);
}

// A peer heard twice is not rated; a third sample rates it.
void test_two_samples_do_not_rate_a_peer()
{
    sfpplink::PeerLinks links;
    links.noteExchange(LEARNER_NODE, 1, 0);
    links.noteExchange(LEARNER_NODE, 1, 0);
    TEST_ASSERT_FALSE(links.rated(LEARNER_NODE));
    TEST_ASSERT_EQUAL_UINT8(0, links.lossPercent(LEARNER_NODE));
    links.noteExchange(LEARNER_NODE, 1, 0);
    TEST_ASSERT_TRUE(links.rated(LEARNER_NODE));
    TEST_ASSERT_EQUAL_UINT8(100, links.lossPercent(LEARNER_NODE));
}

// A hole is asked of its lowest-loss source first, even when that source has been asked more; an
// unrated source counts as middling.
void test_sources_are_ordered_by_loss()
{
    sfppledger::HoleLedger ledger;
    ledger.noteHole(kLedgerRoot, 5, LEARNER_NODE, 0, 0);
    ledger.noteHole(kLedgerRoot, 5, LEARNER2_NODE, 0, 0);
    ledger.noteHole(kLedgerRoot, 5, UNKNOWN_NODE, 0, 0);
    ledger.setPeerLoss(LEARNER_NODE, 80, true);
    ledger.setPeerLoss(LEARNER2_NODE, 10, true);
    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(ledger.nextDue(0, due));
    TEST_ASSERT_EQUAL_UINT32(LEARNER2_NODE, due.peer);
    ledger.failed(kLedgerRoot, 5, 0);
    TEST_ASSERT_TRUE(ledger.nextDue(10 * 60 * 1000, due));
    TEST_ASSERT_EQUAL_UINT32(LEARNER2_NODE, due.peer); // still the best, though asked once already
    ledger.failed(kLedgerRoot, 5, 10 * 60 * 1000);     // second failure with others left: struck
    TEST_ASSERT_TRUE(ledger.nextDue(20 * 60 * 1000, due));
    TEST_ASSERT_EQUAL_UINT32(UNKNOWN_NODE, due.peer); // unrated (50%) before the 80% one
}

// A measured server with the lower loss is asked before a lossier one.
void test_ranked_server_is_asked_first()
{
    sfppledger::HoleLedger ledger;
    ledger.noteHole(kLedgerRoot, 5, LEARNER_NODE, 0, 0);
    ledger.noteHole(kLedgerRoot, 5, LEARNER2_NODE, 0, 0);
    ledger.setPeerLoss(LEARNER_NODE, 20, true, 8);
    ledger.setPeerLoss(LEARNER2_NODE, 10, true, 8);

    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(ledger.nextDue(0, due));
    TEST_ASSERT_EQUAL_UINT32(LEARNER2_NODE, due.peer);
}

// Equal loss breaks on confidence: the server with more samples is asked first.
void test_rank_ties_break_on_samples()
{
    sfppledger::HoleLedger ledger;
    ledger.noteHole(kLedgerRoot, 5, LEARNER_NODE, 0, 0);
    ledger.noteHole(kLedgerRoot, 5, LEARNER2_NODE, 0, 0);
    ledger.setPeerLoss(LEARNER_NODE, 10, true, 2);
    ledger.setPeerLoss(LEARNER2_NODE, 10, true, 8);

    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(ledger.nextDue(0, due));
    TEST_ASSERT_EQUAL_UINT32(LEARNER2_NODE, due.peer);
}

// A lucky low loss on too few samples does not rank a server: only a rated one is ordered by loss.
void test_ranking_needs_enough_samples()
{
    sfppledger::HoleLedger ledger;
    ledger.noteHole(kLedgerRoot, 5, LEARNER_NODE, 0, 0);
    ledger.noteHole(kLedgerRoot, 5, LEARNER2_NODE, 0, 0);
    ledger.setPeerLoss(LEARNER_NODE, 0, false); // seen, but not enough samples to rate
    ledger.setPeerLoss(LEARNER2_NODE, 40, true);

    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(ledger.nextDue(0, due));
    TEST_ASSERT_EQUAL_UINT32(LEARNER2_NODE, due.peer);
}

// A server that stops serving is demoted below the others until it serves again.
void test_server_that_stops_serving_is_demoted()
{
    sfppledger::HoleLedger ledger;
    ledger.noteHole(kLedgerRoot, 1, LEARNER_NODE, 0, 0);
    ledger.setPeerLoss(LEARNER_NODE, 5, true, 8);
    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(ledger.nextDue(0, due));
    ledger.strike(kLedgerRoot, 1, LEARNER_NODE, 0); // its only source: the hole quarantines
    ledger.noteHole(kLedgerRoot, 4, LEARNER_NODE, 0, 0);
    ledger.strike(kLedgerRoot, 4, LEARNER_NODE, 0); // a second strike demotes the peer

    ledger.noteHole(kLedgerRoot, 2, LEARNER_NODE, 0, 0);
    ledger.noteHole(kLedgerRoot, 2, LEARNER2_NODE, 0, 0);
    ledger.setPeerLoss(LEARNER_NODE, 5, true, 8);
    ledger.setPeerLoss(LEARNER2_NODE, 20, true, 8);
    TEST_ASSERT_TRUE(ledger.nextDue(0, due));
    TEST_ASSERT_EQUAL_UINT32(LEARNER2_NODE, due.peer);

    ledger.notePeerServed(LEARNER_NODE);
    ledger.noteHole(kLedgerRoot, 3, LEARNER_NODE, 0, 0);
    ledger.noteHole(kLedgerRoot, 3, LEARNER2_NODE, 0, 0);
    TEST_ASSERT_TRUE(ledger.nextDue(0, due));
    TEST_ASSERT_EQUAL_UINT32(LEARNER_NODE, due.peer);
}

// One strike marks a bad object, not a bad server: the peer stays ahead of a lossier one.
void test_one_strike_does_not_demote_a_peer()
{
    sfppledger::HoleLedger ledger;
    ledger.noteHole(kLedgerRoot, 1, LEARNER_NODE, 0, 0);
    ledger.strike(kLedgerRoot, 1, LEARNER_NODE, 0); // one strike quarantines its only hole
    ledger.noteHole(kLedgerRoot, 2, LEARNER_NODE, 0, 0);
    ledger.noteHole(kLedgerRoot, 2, LEARNER2_NODE, 0, 0);
    ledger.setPeerLoss(LEARNER_NODE, 5, true, 8);
    ledger.setPeerLoss(LEARNER2_NODE, 20, true, 8);

    TEST_ASSERT_FALSE(ledger.isDemoted(LEARNER_NODE, 0));
    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(ledger.nextDue(0, due));
    TEST_ASSERT_EQUAL_UINT32(LEARNER_NODE, due.peer);
}

// The demotion follows the decayed strike count: a peer with two strikes leaves the demoted rank
// one decay interval later, without having to serve.
void test_demotion_decays_with_the_strike_count()
{
    sfppledger::HoleLedger ledger;
    ledger.noteHole(kLedgerRoot, 1, LEARNER_NODE, 0, 0);
    ledger.strike(kLedgerRoot, 1, LEARNER_NODE, 0);
    ledger.noteHole(kLedgerRoot, 2, LEARNER_NODE, 0, 0);
    ledger.strike(kLedgerRoot, 2, LEARNER_NODE, 0);
    TEST_ASSERT_TRUE(ledger.isDemoted(LEARNER_NODE, 0));
    TEST_ASSERT_FALSE(ledger.isDemoted(LEARNER_NODE, sfppledger::HoleLedger::kStrikeDecayMs));

    ledger.noteHole(kLedgerRoot, 3, LEARNER_NODE, 0, 0);
    ledger.noteHole(kLedgerRoot, 3, LEARNER2_NODE, 0, 0);
    ledger.setPeerLoss(LEARNER_NODE, 5, true, 8);
    ledger.setPeerLoss(LEARNER2_NODE, 20, true, 8);
    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(ledger.nextDue(0, due));
    TEST_ASSERT_EQUAL_UINT32(LEARNER2_NODE, due.peer); // still demoted at the current time
    ledger.release(kLedgerRoot, 3);
    TEST_ASSERT_TRUE(ledger.nextDue(sfppledger::HoleLedger::kStrikeDecayMs, due));
    TEST_ASSERT_EQUAL_UINT32(LEARNER_NODE, due.peer); // the decay lifts it
}

// A demoted peer is a last resort, never an exclusion: it is asked when it is the only source.
void test_a_demoted_peer_is_still_asked_as_the_only_source()
{
    sfppledger::HoleLedger ledger;
    ledger.noteHole(kLedgerRoot, 1, LEARNER_NODE, 0, 0);
    ledger.strike(kLedgerRoot, 1, LEARNER_NODE, 0);
    ledger.noteHole(kLedgerRoot, 2, LEARNER_NODE, 0, 0);
    ledger.strike(kLedgerRoot, 2, LEARNER_NODE, 0);
    ledger.noteHole(kLedgerRoot, 3, LEARNER_NODE, 0, 0);

    TEST_ASSERT_TRUE(ledger.isDemoted(LEARNER_NODE, 0));
    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(ledger.nextDue(0, due));
    TEST_ASSERT_EQUAL_UINT32(LEARNER_NODE, due.peer);
}

// Capacity eviction must not forget a demotion while a non-demoted record can go instead.
void test_eviction_keeps_a_demoted_peer_record()
{
    sfppledger::HoleLedger ledger(2); // holes and peer records share the bound
    ledger.noteHole(kLedgerRoot, 1, LEARNER_NODE, 0, 0);
    ledger.strike(kLedgerRoot, 1, LEARNER_NODE, 0);
    ledger.noteHole(kLedgerRoot, 2, LEARNER_NODE, 0, 0);
    ledger.strike(kLedgerRoot, 2, LEARNER_NODE, 0);
    TEST_ASSERT_TRUE(ledger.isDemoted(LEARNER_NODE, 0));

    // A non-demoted record struck later would be the old eviction choice; keep the demoted one.
    ledger.noteHole(kLedgerRoot, 3, LEARNER2_NODE, 0, 1000);
    ledger.strike(kLedgerRoot, 3, LEARNER2_NODE, 1000);
    ledger.setPeerLoss(UNKNOWN_NODE, 10, true);
    TEST_ASSERT_TRUE(ledger.isDemoted(LEARNER_NODE, 1000));
}

// Two strikes demote; a real pull in which the asked peer files an object lifts the demotion.
void test_a_served_pull_lifts_a_peer_demotion()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    const uint8_t otherRoot[SFPP_HASH_SIZE] = {0xDE, 0xAD, 0xBE, 0xEF};
    const uint32_t now = Time::getMillis();
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(otherRoot, 0x0A, PROVIDER_NODE, 0, now));
    sfppHarness(*learner).ledger().strike(otherRoot, 0x0A, PROVIDER_NODE, now);
    TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().isDemoted(PROVIDER_NODE, now)); // one strike is one bad object
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(otherRoot, 0x0B, PROVIDER_NODE, 0, now));
    sfppHarness(*learner).ledger().strike(otherRoot, 0x0B, PROVIDER_NODE, now);
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().isDemoted(PROVIDER_NODE, now));

    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    Exchange exchange = runExchangeFor(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemRequests);
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemFrames);
    TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().isDemoted(PROVIDER_NODE, Time::getMillis()));
}

// A failed request backs off in proportion to the source's measured loss, up to twice as long.
void test_backoff_scales_with_loss()
{
    sfppledger::HoleLedger ledger(8, 1000, 8000);
    ledger.noteHole(kLedgerRoot, 7, LEARNER_NODE, 0, 0);
    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(ledger.nextDue(0, due));
    ledger.failed(kLedgerRoot, 7, 0);
    TEST_ASSERT_EQUAL_UINT32(1000, ledger.find(kLedgerRoot, 7)->nextRetryMs); // unrated: the plain backoff

    ledger.setPeerLoss(LEARNER_NODE, 100, true);
    TEST_ASSERT_TRUE(ledger.nextDue(1000, due));
    ledger.failed(kLedgerRoot, 7, 1000);
    TEST_ASSERT_EQUAL_UINT32(1000 + 2 * 2000, ledger.find(kLedgerRoot, 7)->nextRetryMs);
    ledger.setPeerLoss(LEARNER_NODE, 50, true);
    TEST_ASSERT_TRUE(ledger.nextDue(5000, due));
    ledger.failed(kLedgerRoot, 7, 5000);
    TEST_ASSERT_EQUAL_UINT32(5000 + 4000 * 3 / 2, ledger.find(kLedgerRoot, 7)->nextRetryMs);
    ledger.setPeerLoss(LEARNER_NODE, 100, true);
    TEST_ASSERT_TRUE(ledger.nextDue(11000, due));
    ledger.failed(kLedgerRoot, 7, 11000);
    TEST_ASSERT_EQUAL_UINT32(11000 + 8000, ledger.find(kLedgerRoot, 7)->nextRetryMs); // 2 x 8000 capped at 8000
}

// Item frames carry no bucket; a frame that still does is from an older build and is not filed,
// while the same frame without it is.
void test_item_frame_with_a_bucket_is_refused()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    driveToItemRequest(learner, LEARNER_NODE);
    std::vector<meshtastic_MeshPacket> frames = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, frames.size());
    meshtastic_StoreForwardPlusPlus frame = decodeSfpp(frames[0]);
    TEST_ASSERT_EQUAL_UINT32(0, frame.bucket);

    meshtastic_MeshPacket bucketed = frames[0];
    frame.bucket = kBucket;
    bucketed.decoded.payload.size = pb_encode_to_bytes(bucketed.decoded.payload.bytes, sizeof(bucketed.decoded.payload.bytes),
                                                       &meshtastic_StoreForwardPlusPlus_msg, &frame);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, bucketed));
    TEST_ASSERT_EQUAL_UINT32(2, readBucket(dirB, kBucket).count);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, frames[0]));
    assertConverged();
}

// An item frame carrying an advert-only field was built for another reader; it is not filed.
void test_item_frame_with_an_advert_field_is_refused()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    driveToItemRequest(learner, LEARNER_NODE);
    std::vector<meshtastic_MeshPacket> frames = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, frames.size());
    meshtastic_StoreForwardPlusPlus frame = decodeSfpp(frames[0]);

    meshtastic_MeshPacket marked = frames[0];
    frame.signature_overhead = sfppsr::kXeddsaSignatureOverhead;
    marked.decoded.payload.size = pb_encode_to_bytes(marked.decoded.payload.bytes, sizeof(marked.decoded.payload.bytes),
                                                     &meshtastic_StoreForwardPlusPlus_msg, &frame);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, marked));
    TEST_ASSERT_EQUAL_UINT32(2, readBucket(dirB, kBucket).count);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, frames[0]));
    assertConverged();
}

// --- storm controls ---

// Serve-once: an object served to one requester is not served to another inside the cooldown (its
// neighbours overheard the first serve); the first requester may still re-ask, and after the
// cooldown the second is served.
void test_objectServedToOneRequesterIsNotServedToAnotherInTheCooldown()
{
    portduino_config.sfpp_serve_cooldown_s = 900;
    ingestProvider(3);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    requestOneItemFrom(LEARNER_NODE, root, ids[0]);
    TEST_ASSERT_EQUAL_UINT32(1, itemFramesDrained(4));
    requestOneItemFrom(LEARNER2_NODE, root, ids[0]);
    TEST_ASSERT_EQUAL_UINT32(0, itemFramesDrained(4));
    requestOneItemFrom(LEARNER_NODE, root, ids[0]); // a retry by the first requester
    TEST_ASSERT_EQUAL_UINT32(1, itemFramesDrained(4));

    Time::setTestMillis(Time::getMillis() + 901 * 1000);
    requestOneItemFrom(LEARNER2_NODE, root, ids[0]);
    TEST_ASSERT_EQUAL_UINT32(1, itemFramesDrained(4));
}

// A requester refused under serve-once that asks again has missed the overheard copy (bench T22: it
// otherwise waited out the whole cooldown and read the archive as stalled), so its second ask is served.
void test_requester_refused_under_serve_once_is_served_when_it_asks_again()
{
    portduino_config.sfpp_serve_cooldown_s = 900;
    ingestProvider(3);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    requestOneItemFrom(LEARNER_NODE, root, ids[0]);
    TEST_ASSERT_EQUAL_UINT32(1, itemFramesDrained(4));
    requestOneItemFrom(LEARNER2_NODE, root, ids[0]);
    TEST_ASSERT_EQUAL_UINT32(0, itemFramesDrained(4)); // the first ask: its neighbour's copy should do
    requestOneItemFrom(LEARNER2_NODE, root, ids[0]);
    TEST_ASSERT_EQUAL_UINT32(1, itemFramesDrained(4)); // asked again: it did not hear that copy
    requestOneItemFrom(LEARNER2_NODE, root, ids[0]);
    TEST_ASSERT_EQUAL_UINT32(0, itemFramesDrained(4)); // one more serve per refusal, not one per ask
    requestOneItemFrom(UNKNOWN_NODE, root, ids[0]);
    TEST_ASSERT_EQUAL_UINT32(0, itemFramesDrained(4)); // a third requester is still refused once
}

// One request naming the same ID twice is one ask: it cannot spend its own refusal and be served.
void test_an_id_named_twice_in_one_request_is_one_ask()
{
    portduino_config.sfpp_serve_cooldown_s = 900;
    ingestProvider(3);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    requestOneItemFrom(LEARNER_NODE, root, ids[0]);
    TEST_ASSERT_EQUAL_UINT32(1, itemFramesDrained(4));

    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildItemRequest({ids[0], ids[0]}, msg));
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = LEARNER2_NODE;
    mp.to = PROVIDER_NODE;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    mp.decoded.payload.size = pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes),
                                                 &meshtastic_StoreForwardPlusPlus_msg, &msg);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, mp));
    TEST_ASSERT_EQUAL_UINT32(0, itemFramesDrained(4));
}

// One listing per window per cooldown: the listing is broadcast, so a second requester's listing
// request for the same window inside the cooldown queues nothing.
void test_windowListedForOneRequesterIsNotListedAgainInTheCooldown()
{
    portduino_config.sfpp_listing_cooldown_s = 900;
    ingestProvider(6);
    buildLearnerFromCopy();
    buildSecondLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    TEST_ASSERT_TRUE(deleteNewest(dirC, kBucket, 2));

    meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> first = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, first.size());
    TEST_ASSERT_TRUE(deliver(learner2, LEARNER2_NODE, advert));
    std::vector<meshtastic_MeshPacket> second = stepPuller(learner2, LEARNER2_NODE);
    TEST_ASSERT_EQUAL_UINT(1, second.size());

    auto listingFrames = [] {
        uint32_t frames = 0;
        for (int i = 0; i < 4; i++)
            for (const auto &out : drainProviderOne(2000))
                if (decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
                    frames++;
        return frames;
    };
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, first[0]));
    TEST_ASSERT_EQUAL_UINT32(1, listingFrames());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, second[0]));
    TEST_ASSERT_EQUAL_UINT32(0, listingFrames());
}

// Window-aware capacity: with no writes since the last advert, the sketch is sized from the
// window's count, not the 4-slot floor; the write-driven rule keeps the floor.
void test_quietArchiveAdvertisesASketchSizedToItsWindow()
{
    portduino_config.sfpp_window_capacity = true;
    ingestProvider(20);
    TEST_ASSERT_EQUAL_UINT(20 * 4, decodeSfpp(runProviderOnce()).message.size);
    TEST_ASSERT_EQUAL_UINT(20 * 4, decodeSfpp(runProviderOnce()).message.size); // no writes since

    ingestProvider(40); // 60 in the window, capped to the signed ceiling
    TEST_ASSERT_EQUAL_UINT(sfppsr::maxAdvertCapacity() * 4, decodeSfpp(runProviderOnce()).message.size);

    portduino_config.sfpp_window_capacity = false;
    TEST_ASSERT_EQUAL_UINT(4 * 4, decodeSfpp(runProviderOnce()).message.size);
}

// A peer whose last difference exceeded the sketch, with a local set also larger than it, is not
// decoded again: an equal-count advert goes straight to the listing.
void test_decodeKnownToExceedTheSketchIsSkipped()
{
    portduino_config.sfpp_repair = SFPP_REPAIR_SKETCH;
    portduino_config.sfpp_window_capacity = true;
    portduino_config.sfpp_window_hours = 48; // the advert's 48 h window must fit ours for a decode at all
    ingestProvider(10);
    buildLearnerFromCopy();
    for (uint32_t i = 0; i < 50; i++) {
        ingestOn(provider, PROVIDER_NODE, 0x51000000 + i, "provider only");
        ingestOn(learner, LEARNER_NODE, 0x52000000 + i, "learner only");
    }

    // First advert: equal counts, so the sketch is tried; 100 differences do not fit 48 slots.
    meshtastic_MeshPacket advert;
    TEST_ASSERT_TRUE(buildWindowAdvertFromDir(dirA, true, advert));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> listRequest = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listRequest.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST,
                      decodeSfpp(listRequest[0]).sfpp_message_type);
    TEST_ASSERT_EQUAL_UINT32(0, sfppHarness(*learner).sketchSkips());

    // The listing records the difference with the provider.
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listRequest[0]));
    for (int i = 0; i < 8; i++)
        for (const auto &out : drainProviderOne(2000))
            if (decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
                TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
    takeSent();

    // The next advert skips the decode; the holes the listing noted are already being fetched, so no
    // second listing is asked for.
    Time::setTestMillis(Time::getMillis() + 16 * 60 * 1000);
    myNodeInfo.my_node_num = LEARNER_NODE;
    learner->runOnce();
    takeSent();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT32(1, sfppHarness(*learner).sketchSkips());
    TEST_ASSERT_EQUAL_UINT32(
        0, countType(stepPuller(learner, LEARNER_NODE), meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST));
}

// Objects missing from several content buckets converge from one whole-window advert and listing.
void test_whole_window_listing_converges()
{
    ingestIntoBucket(kLowBucket, 2);
    ingestIntoBucket(kBucket, 2);
    ingestIntoBucket(kHighBucket, 2);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteIngested(dirB, 1));
    TEST_ASSERT_TRUE(deleteIngested(dirB, 4));
    TEST_ASSERT_TRUE(deleteIngested(dirB, 6));

    Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(1, exchange.enumRequests);
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemRequests);
    TEST_ASSERT_EQUAL_UINT(3, exchange.itemFrames);
    assertSameStore(dirA, dirB);
}

// The whole-window listing is not truncated at eight provide frames; a 40-ID window at four IDs
// per frame arrives as ten frames and is reassembled into one request.
void test_whole_window_listing_splits_past_eight_frames()
{
    const std::string yaml = "StoreAndForward:\n"
                             "  Enabled: true\n"
                             "  DBPath: " +
                             dirA +
                             "/\n"
                             "  Repair: enum\n"
                             "  EnumDrainMs: 100\n"
                             "  MaxIdsPerFrame: 4\n";
    TEST_ASSERT_TRUE(loadSfppYaml(yaml));

    ingestProvider(40);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(execSql(dirB, "delete from channel_messages;"));

    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> requests = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, requests.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, decodeSfpp(requests[0]).sfpp_message_type);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, requests[0]));

    std::vector<meshtastic_MeshPacket> provides;
    for (uint32_t i = 0; i < 60 && provides.size() < 10; i++) {
        for (const auto &out : drainProviderOne(100)) {
            if (decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
                provides.push_back(out);
        }
    }
    TEST_ASSERT_EQUAL_UINT(10, provides.size());

    uint32_t listed = 0;
    for (const auto &provide : provides) {
        const meshtastic_StoreForwardPlusPlus msg = decodeSfpp(provide);
        TEST_ASSERT_EQUAL_UINT32(10, msg.sr_frame >> 8);
        TEST_ASSERT_EQUAL_UINT32(0, msg.bucket); // no bucket on the wire
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provide));
        listed += msg.sr_short_ids_count;
    }
    TEST_ASSERT_EQUAL_UINT(40, listed);

    uint32_t itemFrames = 0;
    uint32_t requested = 0;
    for (const auto &out : stepPullerTicks(learner, LEARNER_NODE, 10)) { // one per pacer slot
        const meshtastic_StoreForwardPlusPlus msg = decodeSfpp(out);
        if (msg.sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST)
            continue;
        itemFrames++;
        requested += msg.sr_short_ids_count;
    }
    TEST_ASSERT_EQUAL_UINT(10, itemFrames);
    TEST_ASSERT_EQUAL_UINT(40, requested);
}

// A whole-window pull of 60 missing objects needs two item-request frames; the request must not
// be dropped once it is larger than one frame.
void test_whole_window_pull_past_forty_ids_converges()
{
    ingestProvider(60);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(execSql(dirB, "delete from channel_messages;"));

    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> requests = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, requests.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, decodeSfpp(requests[0]).sfpp_message_type);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, requests[0]));

    std::vector<meshtastic_MeshPacket> provides;
    for (uint32_t i = 0; i < 60 && provides.size() < 2; i++) {
        for (const auto &out : drainProviderOne(100)) {
            if (decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
                provides.push_back(out);
        }
    }
    TEST_ASSERT_EQUAL_UINT(2, provides.size());

    uint32_t listed = 0;
    for (const auto &provide : provides) {
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provide));
        listed += decodeSfpp(provide).sr_short_ids_count;
    }
    TEST_ASSERT_EQUAL_UINT(60, listed);

    std::vector<meshtastic_MeshPacket> itemRequests = stepPullerTicks(learner, LEARNER_NODE, 2); // 40, then 20
    TEST_ASSERT_EQUAL_UINT(2, itemRequests.size());
    uint32_t requested = 0;
    for (const auto &request : itemRequests) {
        TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, decodeSfpp(request).sfpp_message_type);
        requested += decodeSfpp(request).sr_short_ids_count;
        TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request));
    }
    TEST_ASSERT_EQUAL_UINT(60, requested);

    // The serving pacer releases 20 reply frames per rolling 10 minutes, so the remainder needs
    // another window; keep draining across both until every object has arrived.
    uint32_t frames = 0;
    for (uint32_t guard = 0; guard < 1000 && frames < 60; guard++) {
        Time::setTestMillis(Time::getMillis() + 2000);
        myNodeInfo.my_node_num = PROVIDER_NODE;
        testRouter->sent.clear();
        provider->runOnce();
        for (const auto &out : takeSent()) {
            if (decodeSfpp(out).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                continue;
            TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
            frames++;
        }
    }
    TEST_ASSERT_EQUAL_UINT(60, frames);
    assertConverged();
}

// A per-bucket advert in the old shape, built by hand so the test outlives the old builder.
bool buildLegacyBucketAdvertFromDir(const std::string &dir, uint32_t bucket, meshtastic_MeshPacket &out)
{
    uint8_t root[SFPP_HASH_SIZE];
    if (!readRoot(dir, root))
        return false;

    sfppsr::SetSummary summary(4);
    sqlite3 *db = nullptr;
    if (!openDb(dir, &db))
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db,
                           "select short_id, checksum from channel_messages where "
                           "hex(substr(message_hash,1,1))=printf('%02X', ?) and short_id is not null;",
                           -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)bucket);
        while (sqlite3_step(stmt) == SQLITE_ROW)
            summary.add((pinsketch::Element)sqlite3_column_int64(stmt, 0), (uint64_t)sqlite3_column_int64(stmt, 1));
    }
    if (stmt)
        sqlite3_finalize(stmt);
    sqlite3_close(db);

    meshtastic_StoreForwardPlusPlus msg = meshtastic_StoreForwardPlusPlus_init_default;
    msg.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT;
    msg.sr_version = sfppsr::kDerivationVersion;
    msg.bucket = bucket;
    msg.sr_count = summary.count();
    msg.sr_checksum = summary.checksum();
    summary.sketch().serialize(msg.message.bytes);
    msg.message.size = summary.sketch().serializedSize();

    out = meshtastic_MeshPacket_init_zero;
    out.from = PROVIDER_NODE;
    out.to = NODENUM_BROADCAST;
    out.channel = 0;
    out.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    out.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    out.decoded.payload.size = pb_encode_to_bytes(out.decoded.payload.bytes, sizeof(out.decoded.payload.bytes),
                                                  &meshtastic_StoreForwardPlusPlus_msg, &msg);
    return out.decoded.payload.size > 0;
}

// New builds accept only the packed-scope advert; the old per-bucket shape starts no pull.
void test_old_bucket_advert_is_refused()
{
    ingestProvider(8);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));

    meshtastic_MeshPacket advert;
    TEST_ASSERT_TRUE(buildLegacyBucketAdvertFromDir(dirA, kBucket, advert));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
}

struct MixedWindow {
    std::vector<PacketId> youngIds;
    std::vector<PacketId> oldIds;
    std::vector<meshtastic_MeshPacket> provides;
    std::vector<meshtastic_MeshPacket> itemRequests;
};

// The provider covers 48 h, the learner 24 h. The learner lacks every old object and the
// newest `missingYoung` young ones. Stops after the learner has received the shared listing and
// turned it into item requests.
MixedWindow runMixedWindowListing(uint32_t young, uint32_t old, uint32_t missingYoung)
{
    MixedWindow run;
    portduino_config.sfpp_window_hours = 48;
    ingestProvider(young + old);
    for (uint32_t i = 0; i < young + old; i++) {
        if (i < young)
            run.youngIds.push_back(ingested[i].id);
        else
            run.oldIds.push_back(ingested[i].id);
    }
    for (PacketId id : run.oldIds)
        TEST_ASSERT_TRUE(setStoredAge(dirA, id, 30 * 60 * 60));

    const meshtastic_MeshPacket advert = runProviderOnce();
    buildLearnerFromCopy();
    for (uint32_t i = 0; i < old; i++)
        TEST_ASSERT_TRUE(deleteIngested(dirB, young + i + 1));
    for (uint32_t i = 0; i < missingYoung; i++)
        TEST_ASSERT_TRUE(deleteIngested(dirB, young - i));

    // The learner's own advert lets the provider learn the requester's 24 h window.
    portduino_config.sfpp_window_hours = 24;
    myNodeInfo.my_node_num = LEARNER_NODE;
    testRouter->sent.clear();
    learner->runOnce();
    const std::vector<meshtastic_MeshPacket> learnerAdverts = takeSent();
    portduino_config.sfpp_mode = sfppmode::Mode::Collect;
    for (const auto &learnerAdvert : learnerAdverts)
        TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, learnerAdvert));
    portduino_config.sfpp_mode = sfppmode::Mode::Archive;

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> requests = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, requests.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, decodeSfpp(requests[0]).sfpp_message_type);

    // The archive still advertises 48 h and lists the shared 24 h for this requester.
    portduino_config.sfpp_window_hours = 48;
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, requests[0]));
    for (uint32_t i = 0; i < 80 && run.provides.empty(); i++) {
        for (const auto &out : drainProviderOne(100)) {
            if (decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
                run.provides.push_back(out);
        }
    }
    TEST_ASSERT_FALSE(run.provides.empty());

    for (const auto &provide : run.provides)
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provide));
    run.itemRequests = stepPuller(learner, LEARNER_NODE);
    return run;
}

// The listing spans only the interval both sides cover: objects older than the learner's window
// are not listed, even though the archive still holds them.
void test_listing_covers_only_the_shared_window()
{
    MixedWindow run = runMixedWindowListing(4, 2, 1);
    const std::vector<pinsketch::Element> ids = listedIds(run.provides);
    TEST_ASSERT_EQUAL_UINT(4, ids.size());
    for (uint32_t i = 0; i < 4; i++)
        TEST_ASSERT_TRUE(containsId(ids, shortIdFor(ingested[i].id, ingested[i].text)));
    for (uint32_t i = 4; i < 6; i++)
        TEST_ASSERT_FALSE(containsId(ids, shortIdFor(ingested[i].id, ingested[i].text)));
}

// An item request is served over the interval both archives cover, not the responder's own: a
// 30 h row is inside the archive's 48 h window but outside the requester's 24 h share.
void test_item_request_serves_only_the_shared_window()
{
    runMixedWindowListing(4, 2, 1); // provider 48 h, learner 24 h, and the learner's scope cached

    const pinsketch::Element oldId = shortIdFor(ingested[4].id, ingested[4].text);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, itemRequestTo(LEARNER_NODE, PROVIDER_NODE, oldId, 0)));
    uint32_t oldFrames = 0;
    for (uint32_t guard = 0; guard < 20; guard++)
        for (const auto &out : drainProviderOne(2000))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                oldFrames++;
    TEST_ASSERT_EQUAL_UINT(0, oldFrames);

    const pinsketch::Element youngId = shortIdFor(ingested[0].id, ingested[0].text);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, itemRequestTo(LEARNER_NODE, PROVIDER_NODE, youngId, 0)));
    uint32_t youngFrames = 0;
    for (uint32_t guard = 0; guard < 20 && youngFrames == 0; guard++)
        for (const auto &out : drainProviderOne(2000))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                youngFrames++;
    TEST_ASSERT_EQUAL_UINT(1, youngFrames);
}

// An object older than the shorter side's window stays out of the exchange entirely.
void test_liminal_packet_is_outside_one_side_only()
{
    MixedWindow run = runMixedWindowListing(4, 2, 1);
    for (PacketId id : run.oldIds)
        TEST_ASSERT_EQUAL_UINT32(0, countRows(dirB, id));

    portduino_config.sfpp_window_hours = 24;
    for (const auto &request : run.itemRequests)
        TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request));
    uint32_t frames = 0;
    for (uint32_t guard = 0; guard < 200 && frames == 0; guard++) {
        for (const auto &out : drainProviderOne(2000)) {
            if (decodeSfpp(out).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                continue;
            TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
            frames++;
        }
    }
    TEST_ASSERT_EQUAL_UINT(1, frames);
    TEST_ASSERT_EQUAL_UINT32(1, countRows(dirB, run.youngIds.back()));
    for (PacketId id : run.oldIds)
        TEST_ASSERT_EQUAL_UINT32(0, countRows(dirB, id));
}

// Item requests name only the shared-window holes, never an object past the requester's window.
void test_request_drops_holes_past_own_window()
{
    MixedWindow run = runMixedWindowListing(4, 2, 1);
    std::vector<uint32_t> requested;
    for (const auto &request : run.itemRequests) {
        const meshtastic_StoreForwardPlusPlus msg = decodeSfpp(request);
        for (pb_size_t i = 0; i < msg.sr_short_ids_count; i++)
            requested.push_back((uint32_t)msg.sr_short_ids[i]);
    }
    TEST_ASSERT_EQUAL_UINT(1, requested.size());
    for (uint32_t i = 4; i < 6; i++)
        TEST_ASSERT_NOT_EQUAL_UINT32(shortIdFor(ingested[i].id, ingested[i].text), requested[0]);
}

// An item request for a row past the archive's own window is served with nothing.
void test_server_refuses_an_object_past_its_own_window()
{
    portduino_config.sfpp_window_hours = 1;
    ingestProvider(1);
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[0].id, 2 * 60 * 60));
    const uint32_t id = shortIdFor(ingested[0].id, ingested[0].text);

    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildItemRequest({id}, msg));

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = LEARNER_NODE;
    mp.to = PROVIDER_NODE;
    mp.channel = 0;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    mp.decoded.payload.size = pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes),
                                                 &meshtastic_StoreForwardPlusPlus_msg, &msg);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, mp));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());
}

// The served age carries the row's own clock margin, so the receiver dates the row over the same
// interval the archive does instead of dropping to the lower bound.
void test_served_age_keeps_the_row_margin()
{
    constexpr uint32_t kRowMarginS = 3600;
    ingestProvider(1);
    TEST_ASSERT_TRUE(execBound(dirA, "update channel_messages set age_margin=? where packet_id=?;", kRowMarginS, ingested[0].id));
    const pinsketch::Element id = shortIdFor(ingested[0].id, ingested[0].text);

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, itemRequestTo(LEARNER_NODE, PROVIDER_NODE, id, 0)));
    uint32_t age = 0;
    for (uint32_t guard = 0; guard < 20 && age == 0; guard++) {
        for (const auto &out : drainProviderOne(2000)) {
            if (typeOf(out) != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                continue;
            age = sfppframe::decodeAge14((uint16_t)decodeSfpp(out).age);
        }
    }
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(TEST_AGE_S + kRowMarginS, age);
    TEST_ASSERT_LESS_THAN_UINT32(TEST_AGE_S + kRowMarginS + kTestAgeSlackS, age);
}

// An item frame carrying an age past the receiver's window is refused before it is filed.
void test_receiver_rejects_age_past_its_own_window()
{
    portduino_config.sfpp_window_hours = 1;
    ingestProvider(1);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteIngested(dirB, 1));

    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> requests = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, requests.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, requests[0]));
    std::vector<meshtastic_MeshPacket> provides;
    for (uint32_t i = 0; i < 20 && provides.empty(); i++) {
        for (const auto &out : drainProviderOne(100))
            if (decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
                provides.push_back(out);
    }
    TEST_ASSERT_EQUAL_UINT(1, provides.size());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provides[0]));
    TEST_ASSERT_FALSE(stepPuller(learner, LEARNER_NODE).empty());

    const IngestedText &t = ingested[0];
    meshtastic_MeshPacket enc = makeEncryptedCopy(makeText(SENDER_NODE, t.id, t.text, 0));
    std::vector<meshtastic_StoreForwardPlusPlus> frames;
    TEST_ASSERT_TRUE(sfppframe::split(enc.encrypted.bytes, enc.encrypted.size, NODENUM_BROADCAST, SENDER_NODE, t.id, 2 * 60 * 60,
                                      false, frames, sfppwire::WireLimits{}));
    for (const auto &frame : frames) {
        meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
        mp.from = PROVIDER_NODE;
        mp.to = NODENUM_BROADCAST;
        mp.channel = 0;
        mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
        mp.decoded.payload.size = pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes),
                                                     &meshtastic_StoreForwardPlusPlus_msg, &frame);
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, mp));
    }
    TEST_ASSERT_EQUAL_UINT32(0, countRows(dirB, t.id));
}

// A short-window advert from a long-window archive is decoded against the intersection, not the
// receiver's longer window, so the extra old rows are not part of the difference.
void test_windows_compare_over_the_intersection()
{
    portduino_config.sfpp_repair = SFPP_REPAIR_SKETCH;
    portduino_config.sfpp_window_hours = 24;
    ingestProvider(54);
    for (uint32_t i = 0; i < 50; i++)
        TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[i].id, 30 * 60 * 60));
    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_EQUAL_UINT32(4, decodeSfpp(advert).sr_count);

    // The learner holds all 54 rows; decoding over its own 48 h window would exceed the
    // advert capacity with the 50 own-only rows and fall back to a listing.
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteIngested(dirB, 54));

    portduino_config.sfpp_window_hours = 48;
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> requests = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, requests.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, decodeSfpp(requests[0]).sfpp_message_type);
    TEST_ASSERT_EQUAL_UINT32(1, decodeSfpp(requests[0]).sr_short_ids_count);

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, requests[0]));
    uint32_t frames = 0;
    for (uint32_t guard = 0; guard < 200 && frames == 0; guard++) {
        for (const auto &out : drainProviderOne(2000)) {
            if (decodeSfpp(out).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                continue;
            TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
            frames++;
        }
    }
    TEST_ASSERT_EQUAL_UINT(1, frames);
    TEST_ASSERT_EQUAL_UINT32(1, countRows(dirB, ingested[53].id));
}

// A non-octave configured window is advertised and built over the same quantized span a peer reads
// back from the scope, so a 25 h sender and a 30 h learner compare the same set.
void test_advert_builds_over_the_quantized_scope_window()
{
    portduino_config.sfpp_window_hours = 25;
    ingestProvider(4);
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[1].id, 26 * 60 * 60));
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[2].id, 29 * 60 * 60));
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[3].id, 31 * 60 * 60));

    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_EQUAL_UINT32(3, decodeSfpp(advert).sr_count);

    buildLearnerFromCopy(); // it holds all four, including the 31 h row
    portduino_config.sfpp_window_hours = 30;
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
}

// With the clock off the quantum, the compared interval is [cut - W + margin, cut - margin], the cut
// being the last 300 s boundary, and a row's own clock margin insets the far edge once more. The clock
// is also off the hour by a different amount, so a whole-hour cut or a relative window each give
// another set.
void test_window_edges_follow_the_quantum_and_margin()
{
    constexpr uint32_t QUANTUM_OFFSET = 150;
    constexpr uint32_t HOUR_OFFSET = 1800 + QUANTUM_OFFSET;
    constexpr uint32_t MARGIN = 300;
    constexpr uint32_t WINDOW = 24 * 60 * 60;
    setTestEpoch(TEST_EPOCH + HOUR_OFFSET);
    portduino_config.sfpp_window_hours = 24;
    ingestProvider(5);

    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[0].id, QUANTUM_OFFSET + MARGIN - 1));
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[1].id, QUANTUM_OFFSET + MARGIN + 1)); // a whole-hour cut drops it
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[2].id, QUANTUM_OFFSET + WINDOW - 2 * MARGIN));
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[3].id, QUANTUM_OFFSET + WINDOW - 2 * MARGIN + 1));
    TEST_ASSERT_TRUE(
        setStoredAge(dirA, ingested[4].id, QUANTUM_OFFSET + WINDOW - 2 * MARGIN - 100)); // a relative window drops it

    const meshtastic_StoreForwardPlusPlus advert = decodeSfpp(runProviderOnce());
    TEST_ASSERT_EQUAL_UINT32(3, advert.sr_count);

    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    sfppsr::SetSummary expected(8);
    TEST_ASSERT_TRUE(sfppHarness(*provider).store().buildWindowSummary(root, SFPP_HASH_SIZE, 8, QUANTUM_OFFSET + WINDOW - MARGIN,
                                                                       QUANTUM_OFFSET + MARGIN, expected));
    TEST_ASSERT_EQUAL_UINT32(expected.count(), advert.sr_count);
    TEST_ASSERT_EQUAL_UINT64(expected.checksum(), advert.sr_checksum);
}

// A row younger than the shared edge margin is not advertised: it waits for the quantum.
void test_fresh_row_not_advertised()
{
    ingestAtAge(provider, PROVIDER_NODE, SENDER_NODE, BASE_ID, "fresh row", 60);
    sfppHarness(*provider).advertNow();
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    provider->runOnce();

    bool advertised = false;
    for (const auto &p : takeSent())
        advertised = advertised || typeOf(p) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT;
    TEST_ASSERT_FALSE_MESSAGE(advertised, "a fresh row must not be advertised before the edge margin");
}

// Once the row reaches the edge margin it is advertised with the rest of the window.
void test_fresh_row_advertised_at_margin()
{
    ingestAtAge(provider, PROVIDER_NODE, SENDER_NODE, BASE_ID, "rowed up", 320);
    sfppHarness(*provider).advertNow();
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    provider->runOnce();

    bool advertised = false;
    for (const auto &p : takeSent())
        if (typeOf(p) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT) {
            TEST_ASSERT_EQUAL_UINT32(1, decodeSfpp(p).sr_count);
            advertised = true;
        }
    TEST_ASSERT_TRUE_MESSAGE(advertised, "a row past the edge margin must be advertised");
}

// The listing uses the same window: a fresh row is absent from it.
void test_fresh_row_not_listed()
{
    ingestAtAge(provider, PROVIDER_NODE, SENDER_NODE, BASE_ID, "fresh row", 60);
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    const AgeWindow window = windowAges(sfppHarness(*provider).clock(), configuredWindowHours() * 60 * 60, kTimeMarginS);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_FALSE(sfppHarness(*provider).store().collectWindowIds(root, SFPP_HASH_SIZE, window.windowS, window.marginS, ids));
    TEST_ASSERT_EQUAL_UINT(0, ids.size());
}

// An explicit request for a fresh row is answered "not held"; the row is withheld until it ages.
void test_fresh_row_withheld()
{
    ingestAtAge(provider, PROVIDER_NODE, SENDER_NODE, BASE_ID, "fresh row", 60);
    const pinsketch::Element id = shortIdFor(BASE_ID, "fresh row");
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, itemRequestTo(LEARNER_NODE, PROVIDER_NODE, id, 0)));
    std::vector<meshtastic_MeshPacket> sent = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, sent.size());
    TEST_ASSERT_EQUAL(sfppsr::kNotHeldType, typeOf(sent[0]));
}

// A row past the edge margin is served on the same explicit request.
void test_fresh_row_served_at_margin()
{
    ingestAtAge(provider, PROVIDER_NODE, SENDER_NODE, BASE_ID, "rowed up", 320);
    const pinsketch::Element id = shortIdFor(BASE_ID, "rowed up");
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, itemRequestTo(LEARNER_NODE, PROVIDER_NODE, id, 0)));
    std::vector<meshtastic_MeshPacket> sent = drainProviderOne(2000);
    TEST_ASSERT_FALSE(sent.empty());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME, typeOf(sent[0]));
}

// Row stamps are the UTC epoch, not the host's local time: a timezone offset must not move them.
void test_row_stamp_is_utc_not_local_time()
{
    setenv("TZ", "UTC-5", 1);
    tzset();
    setTestEpoch(TEST_EPOCH);
    const uint32_t utc = getValidTime(RTCQualityNTP, false);
    TEST_ASSERT_EQUAL_UINT32(TEST_EPOCH, utc);
    TEST_ASSERT_NOT_EQUAL_UINT32(utc, getValidTime(RTCQualityNTP, true));

    meshtastic_MeshPacket mp = makeText(SENDER_NODE, BASE_ID, "utc stamp", 0);
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, provider->ingest(mp, &enc));

    TEST_ASSERT_EQUAL_UINT32(utc, storedRxTime(dirA, BASE_ID));
}

// An advert sent just before a quantum edge and heard just after it names the previous quantum's set;
// a learner holding the same rows matches it one quantum back instead of pulling. The edge is also an
// hour edge, where a whole-hour cut would see the fresh row jump in.
void test_advert_across_a_quantum_edge_still_matches()
{
    setTestEpoch(TEST_EPOCH + 3590);
    ingestProvider(3);
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[0].id, 300));  // too fresh for the sender's cut
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[1].id, 900));  // inside on both sides
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[2].id, 2000)); // inside on both sides
    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_EQUAL_UINT32(2, decodeSfpp(advert).sr_count);

    buildLearnerFromCopy();
    setTestEpoch(TEST_EPOCH + 3610); // the next quantum: the fresh row is now inside the learner's own cut
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).ledger().size());
}

// --- row cap ---

// The advertised store size follows the cap, while the summary still covers held plus settled.
void test_store_size_declares_the_cap()
{
    TEST_ASSERT_TRUE(loadSfppYaml(sfppYamlWithRowCap(dirA, 2)));
    ingestProvider(4);

    const meshtastic_StoreForwardPlusPlus msg = decodeSfpp(runProviderOnce());
    sfppsr::Advert advert;
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(msg, advert));
    TEST_ASSERT_EQUAL_UINT16(2, advert.storeScope.storeSize);
    TEST_ASSERT_EQUAL_UINT32(2, advert.count); // the two evicted rows are settled, not advertised
}

// A row evicted by the cap is settled, so the peer's matching advert starts no request.
void test_tombstone_suppresses_a_request()
{
    TEST_ASSERT_TRUE(loadSfppYaml(sfppYamlWithRowCap(dirA, 0)));
    ingestProvider(4);
    const meshtastic_MeshPacket advert = runProviderOnce();
    buildLearnerFromCopy();

    TEST_ASSERT_TRUE(loadSfppYaml(sfppYamlWithRowCap(dirB, 2)));
    myNodeInfo.my_node_num = LEARNER_NODE;
    testRouter->sent.clear();
    learner->runOnce();
    takeSent();
    TEST_ASSERT_EQUAL_UINT32(2, readStore(dirB).count);

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
}

// An item frame naming a settled hash is refused rather than resurrecting the evicted row.
void test_resurrection_is_suppressed()
{
    TEST_ASSERT_TRUE(loadSfppYaml(sfppYamlWithRowCap(dirA, 0)));
    ingestProvider(4);
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    buildLearnerFromCopy();

    TEST_ASSERT_TRUE(loadSfppYaml(sfppYamlWithRowCap(dirB, 2)));
    myNodeInfo.my_node_num = LEARNER_NODE;
    testRouter->sent.clear();
    learner->runOnce();
    takeSent();
    TEST_ASSERT_EQUAL_UINT32(2, readStore(dirB).count);

    const IngestedText &evicted = ingested[0];
    const uint32_t id = shortIdFor(evicted.id, evicted.text);
    const meshtastic_MeshPacket page = buildWholeWindowListingPage(root, {(pinsketch::Element)id}, 0, 1, 0, 1);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, page));
    takeSent();

    meshtastic_MeshPacket enc = makeEncryptedCopy(makeText(SENDER_NODE, evicted.id, evicted.text, 0));
    std::vector<meshtastic_StoreForwardPlusPlus> frames;
    TEST_ASSERT_TRUE(sfppframe::split(enc.encrypted.bytes, enc.encrypted.size, NODENUM_BROADCAST, SENDER_NODE, evicted.id,
                                      TEST_AGE_S, false, frames, sfppwire::WireLimits{}));
    for (const auto &frame : frames) {
        meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
        mp.from = PROVIDER_NODE;
        mp.to = NODENUM_BROADCAST;
        mp.channel = 0;
        mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
        mp.decoded.payload.size = pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes),
                                                     &meshtastic_StoreForwardPlusPlus_msg, &frame);
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, mp));
    }
    TEST_ASSERT_EQUAL_UINT32(0, countRows(dirB, evicted.id));
}

// MaxRows parses, emits and re-parses, and zero turns the cap off.
void test_row_cap_config_round_trips()
{
    TEST_ASSERT_TRUE(loadSfppYaml(sfppYamlWithRowCap(dirA, 12)));
    const std::string first = sfppBlock(portduino_config.emit_yaml());
    TEST_ASSERT_NOT_EQUAL(std::string::npos, first.find("MaxRows: 12"));

    TEST_ASSERT_TRUE(loadSfppYaml(first));
    const std::string second = sfppBlock(portduino_config.emit_yaml());
    TEST_ASSERT_EQUAL_STRING(first.c_str(), second.c_str());

    TEST_ASSERT_TRUE(loadSfppYaml(sfppYamlWithRowCap(dirA, 0)));
}

// --- utilisation gate ---

// With no AirTime installed the suite sends as before; the guard is what keeps native tests green.
void test_null_airtime_leaves_sfpp_ungated()
{
    TEST_ASSERT_NULL(airTime);
    ingestProvider(2);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    driveToItemRequest(learner, LEARNER_NODE);

    std::vector<meshtastic_MeshPacket> sent = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME, decodeSfpp(sent[0]).sfpp_message_type);
}

// Below the polite threshold an advert still goes out.
void test_advert_sends_below_the_polite_threshold()
{
    ingestProvider(2);
    setChannelUtil(20);
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, decodeSfpp(runProviderOnce()).sfpp_message_type);
}

// Between 25% and 40% the polite check blocks an advert even though the 40% send gate would pass.
void test_advert_blocked_between_polite_and_send_thresholds()
{
    ingestProvider(2);
    setChannelUtil(30);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    provider->runOnce();
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());
}

// An advert the polite gate refused is tried again a minute later, not a whole advert interval later,
// and goes out once the channel quietens.
void test_refused_advert_is_retried_soon()
{
    portduino_config.sfpp_enum_interval = 10;
    ingestProvider(2);
    setChannelUtil(30);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    TEST_ASSERT_EQUAL_INT32(60 * 1000, provider->runOnce());
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());
    setChannelUtil(20);
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, decodeSfpp(runProviderOnce()).sfpp_message_type);
}

// A serve send between 25% and 40% goes out; only the polite advert check is narrower.
void test_serve_send_allowed_between_polite_and_send_thresholds()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    driveToItemRequest(learner, LEARNER_NODE);

    setChannelUtil(30);
    std::vector<meshtastic_MeshPacket> sent = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME, decodeSfpp(sent[0]).sfpp_message_type);
}

// Above 40% no advert is sent; clearing the window lets the next tick send one.
void test_advert_blocked_above_the_send_threshold()
{
    ingestProvider(2);
    setChannelUtil(45);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    provider->runOnce();
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());

    setChannelUtil(20);
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, decodeSfpp(runProviderOnce()).sfpp_message_type);
}

// A queued item frame is held above 40% and goes out once the channel clears.
void test_serve_queue_holds_above_the_send_threshold_and_sends_when_it_clears()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    driveToItemRequest(learner, LEARNER_NODE);

    setChannelUtil(45);
    TEST_ASSERT_EQUAL_UINT(0, drainProviderOne(2000).size());

    setChannelUtil(20);
    std::vector<meshtastic_MeshPacket> sent = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME, decodeSfpp(sent[0]).sfpp_message_type);
}

// A refused serve send must not spend the rolling reply budget: after more refusals than the
// whole window, the first allowed send still goes out immediately.
void test_refused_serve_send_does_not_consume_the_serve_window()
{
    portduino_config.sfpp_enum_drain_ms = 100;
    ingestProvider(2);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    driveToItemRequest(learner, LEARNER_NODE);

    setChannelUtil(45);
    for (uint32_t i = 0; i < 40; i++) {
        for (const auto &out : drainProviderOne(100))
            TEST_ASSERT_NOT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME,
                                  decodeSfpp(out).sfpp_message_type);
    }

    setChannelUtil(20);
    uint32_t frames = 0;
    for (const auto &out : drainProviderOne(100))
        if (decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
            frames++;
    TEST_ASSERT_EQUAL_UINT32(1, frames);
}

void loop() {}

// --- the hole ledger is the only sender ---

constexpr pinsketch::Element kListingHole = sfppledger::HoleLedger::kListingId;

meshtastic_StoreForwardPlusPlus_SFPP_message_type typeOf(const meshtastic_MeshPacket &p)
{
    return decodeSfpp(p).sfpp_message_type;
}

// The learner lacks the provider's newest `missing` texts and has heard its advert.
void learnerHearsAdvertMissing(uint32_t total, uint32_t missing, uint8_t root[SFPP_HASH_SIZE])
{
    ingestProvider(total);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, missing));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, runProviderOnce()));
}

// A mismatching advert notes a listing hole and sends nothing; the learner's own tick asks.
void test_advert_does_not_launch_a_request()
{
    uint8_t root[SFPP_HASH_SIZE];
    learnerHearsAdvertMissing(5, 2, root);
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());
    const sfppledger::Hole *hole = sfppHarness(*learner).ledger().find(root, kListingHole);
    TEST_ASSERT_NOT_NULL(hole);
    TEST_ASSERT_EQUAL_UINT32(PROVIDER_NODE, hole->sources[0].peer);

    std::vector<meshtastic_MeshPacket> pulls = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, pulls.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, typeOf(pulls[0]));
    TEST_ASSERT_EQUAL_UINT32(PROVIDER_NODE, decodeSfpp(pulls[0]).encapsulated_to);
}

// Only a due hole sends: a request that stalls backs off, and nothing goes out until it ends.
void test_ledger_launches_only_a_due_hole()
{
    uint8_t root[SFPP_HASH_SIZE];
    learnerHearsAdvertMissing(5, 2, root);
    TEST_ASSERT_EQUAL_UINT(1, stepPuller(learner, LEARNER_NODE).size());

    // The listing never arrives: past the progress deadline the request fails and backs off 30 s.
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 170 * 1000).size());
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());
    TEST_ASSERT_EQUAL(sfppledger::HoleState::Open, sfppHarness(*learner).ledger().find(root, kListingHole)->state);
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 20 * 1000).size());

    std::vector<meshtastic_MeshPacket> retry = stepPuller(learner, LEARNER_NODE, 10 * 1000);
    TEST_ASSERT_EQUAL_UINT(1, retry.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, typeOf(retry[0]));
    TEST_ASSERT_EQUAL_UINT(2, sfppHarness(*learner).ledger().find(root, kListingHole)->attempts);
}

// Adverts heard during a backoff neither send nor reset it.
void test_backoff_survives_repeated_adverts()
{
    uint8_t root[SFPP_HASH_SIZE];
    learnerHearsAdvertMissing(5, 2, root);
    TEST_ASSERT_EQUAL_UINT(1, stepPuller(learner, LEARNER_NODE).size());
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 60 * 1000).size()); // failed, 30 s backoff
    const uint32_t retryAt = sfppHarness(*learner).ledger().find(root, kListingHole)->nextRetryMs;

    for (int i = 0; i < 5; i++) {
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, runProviderOnce()));
        TEST_ASSERT_EQUAL_UINT(0, takeSent().size());
        TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 4000).size());
    }
    const sfppledger::Hole *hole = sfppHarness(*learner).ledger().find(root, kListingHole);
    TEST_ASSERT_EQUAL_UINT32(retryAt, hole->nextRetryMs);
    TEST_ASSERT_EQUAL_UINT(1, hole->attempts);
    TEST_ASSERT_EQUAL_UINT(1, hole->sources.size());
}

// An item request that goes quiet part way keeps what arrived; after the backoff the ledger asks
// for the rest only, and the learner converges.
void test_stalled_exchange_suspends_and_resumes_with_frames()
{
    ingestProvider(6);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 4));
    const uint32_t before = readBucket(dirB, kBucket).count;
    driveToItemRequest(learner, LEARNER_NODE);

    // One frame arrives; the rest are lost.
    bool deliveredOne = false;
    for (int i = 0; i < 16; i++)
        for (const auto &out : drainProviderOne(2000))
            if (!deliveredOne && typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME) {
                TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
                deliveredOne = true;
            }
    TEST_ASSERT_TRUE(deliveredOne);
    TEST_ASSERT_EQUAL_UINT32(before + 1, readBucket(dirB, kBucket).count);

    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 360 * 1000).size()); // stalled, backing off
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());
    TEST_ASSERT_EQUAL_UINT(3, sfppHarness(*learner).ledger().size());
    TEST_ASSERT_EQUAL_UINT32(before + 1, readBucket(dirB, kBucket).count); // kept, not abandoned

    std::vector<meshtastic_MeshPacket> retry = stepPuller(learner, LEARNER_NODE, 30 * 1000);
    TEST_ASSERT_EQUAL_UINT(1, retry.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, typeOf(retry[0]));
    TEST_ASSERT_EQUAL_UINT(3, decodeSfpp(retry[0]).sr_short_ids_count);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, retry[0]));
    TEST_ASSERT_EQUAL_UINT(3, drainItemFramesToLearner(3));
    assertConverged();
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).ledger().size());
}

// A source that never answers is asked again and again under the backoff; the hole goes only
// when it ages past the window.
void test_hole_is_dropped_only_past_the_window()
{
    portduino_config.sfpp_window_hours = 1;
    uint8_t root[SFPP_HASH_SIZE];
    learnerHearsAdvertMissing(5, 2, root);
    uint32_t requests = 0;
    for (int minute = 0; minute < 58; minute += 2)
        requests += (uint32_t)stepPuller(learner, LEARNER_NODE, 2 * 60 * 1000).size();
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(4, requests);
    TEST_ASSERT_NOT_NULL(sfppHarness(*learner).ledger().find(root, kListingHole));

    stepPuller(learner, LEARNER_NODE, 4 * 60 * 1000);
    TEST_ASSERT_NULL(sfppHarness(*learner).ledger().find(root, kListingHole));
}

// PullRetry is gone from the config: a lone silent source is asked a bounded number of times and
// the hole is then quarantined, not parked indefinitely.
void test_pull_retry_option_and_park_are_gone()
{
    uint8_t root[SFPP_HASH_SIZE];
    learnerHearsAdvertMissing(5, 2, root);
    // Backoffs double to the 2 h cap; a sole source is struck and the hole quarantined after its
    // bounded attempts, so no request goes out afterwards.
    uint32_t requests = 0;
    for (int tick = 0; tick < 72; tick++)
        requests += (uint32_t)stepPuller(learner, LEARNER_NODE, 10 * 60 * 1000).size();
    TEST_ASSERT_EQUAL_UINT32(sfppledger::HoleLedger::kSoleSourceAttempts, requests);
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, kListingHole));
    TEST_ASSERT_EQUAL_UINT(requests, sfppHarness(*learner).ledger().find(root, kListingHole)->attempts);

    TEST_ASSERT_TRUE(loadSfppYaml("StoreAndForward:\n"
                                  "  Enabled: true\n"
                                  "  PullRetry: true\n"));
    TEST_ASSERT_EQUAL(std::string::npos, sfppBlock(portduino_config.emit_yaml()).find("PullRetry"));
}

// A listing overheard for another archive opens no hole: anyone can send one, so it only names a
// further source for a hole this archive already has.
void test_overheard_listing_opens_no_hole()
{
    ingestProvider(6);
    buildLearnerFromCopy();
    buildSecondLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 2));
    TEST_ASSERT_TRUE(deleteNewest(dirC, kBucket, 3));

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, runProviderOnce()));
    std::vector<meshtastic_MeshPacket> listingRequest = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listingRequest.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listingRequest[0]));
    std::vector<meshtastic_MeshPacket> provides = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, provides.size());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provides[0]));
    TEST_ASSERT_TRUE(deliver(learner2, LEARNER2_NODE, provides[0]));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner2).ledger().size());
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner2, LEARNER2_NODE).size());
}

// One forged listing page from a sender nobody asked opens no hole.
void test_forged_listing_page_opens_no_hole()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirB, root));
    std::vector<pinsketch::Element> ids;
    for (uint32_t i = 1; i <= 30; i++)
        ids.push_back(0x5A000000 + i);
    meshtastic_MeshPacket page = buildWholeWindowListingPage(root, ids, 0, ids.size(), 0, 1);
    page.from = UNKNOWN_NODE;
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, page));
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).ledger().size());
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
}

// A refusal at the utilisation gate is not an attempt: the hole stays due and keeps its count.
void test_gate_refusal_is_not_an_attempt()
{
    uint8_t root[SFPP_HASH_SIZE];
    learnerHearsAdvertMissing(5, 2, root);
    sfppHarness(*learner).refusePulls(2);
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
    const sfppledger::Hole *hole = sfppHarness(*learner).ledger().find(root, kListingHole);
    TEST_ASSERT_EQUAL_UINT(0, hole->attempts);
    TEST_ASSERT_EQUAL(sfppledger::HoleState::Open, hole->state);

    TEST_ASSERT_EQUAL_UINT(1, stepPuller(learner, LEARNER_NODE).size());
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).ledger().find(root, kListingHole)->attempts);
}

// A pull the radio refuses to send is not an attempt either: nothing stays in flight, the hole is
// due again at the next pacer slot, and its attempt count is unchanged.
void test_refused_pull_send_is_not_an_attempt()
{
    uint8_t root[SFPP_HASH_SIZE];
    learnerHearsAdvertMissing(5, 2, root);
    const uint8_t budget = sfppHarness(*learner).ledger().peerBudgetLeft(PROVIDER_NODE, Time::getMillis());
    testRouter->rejectNext = 1;
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
    TEST_ASSERT_EQUAL_UINT(1, testRouter->rejected);
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());
    const sfppledger::Hole *hole = sfppHarness(*learner).ledger().find(root, kListingHole);
    TEST_ASSERT_EQUAL_UINT(0, hole->attempts);
    TEST_ASSERT_EQUAL(sfppledger::HoleState::Open, hole->state);
    TEST_ASSERT_EQUAL_UINT8(budget, sfppHarness(*learner).ledger().peerBudgetLeft(PROVIDER_NODE, Time::getMillis()));

    std::vector<meshtastic_MeshPacket> retry = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, retry.size());
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).ledger().find(root, kListingHole)->attempts);
    TEST_ASSERT_EQUAL_UINT8(budget - 1, sfppHarness(*learner).ledger().peerBudgetLeft(PROVIDER_NODE, Time::getMillis()));
}

// A shared set too large to probe for a hidden collision is quarantined at once: the listing
// sends no item requests, and the same advert again starts nothing.
void test_oversized_collision_probe_is_quarantined()
{
    ingestProvider(70);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    // A second object behind one of the provider's short IDs, held only here: lists agree, checksums cannot.
    TEST_ASSERT_TRUE(insertExtraRow(dirB, shortIdFor(ingested[0].id, ingested[0].text)));

    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> listing = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listing.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listing[0]));
    for (int i = 0; i < 8; i++)
        for (const auto &out : drainProviderOne(2000))
            if (decodeSfpp(out).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
                TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));

    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, kListingHole));
    TEST_ASSERT_EQUAL_UINT(0, stepPullerTicks(learner, LEARNER_NODE, 3).size());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPullerTicks(learner, LEARNER_NODE, 3).size());

    // A changed peer summary is a new difference: the listing hole revives once.
    ingestProvider(1);
    const meshtastic_MeshPacket changed = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, changed));
    std::vector<meshtastic_MeshPacket> revived = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, revived.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, decodeSfpp(revived[0]).sfpp_message_type);

    // The same changed summary is absorbed; the revival happens once.
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, changed));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 60 * 1000).size());
}

// An item request the radio refuses releases every hole it carried: none stays in flight and none
// is charged an attempt; the next pacer slot asks for all of them again.
void test_refused_item_request_releases_every_hole()
{
    uint8_t root[SFPP_HASH_SIZE];
    learnerHearsAdvertMissing(5, 2, root);
    std::vector<meshtastic_MeshPacket> listing = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listing.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listing[0]));
    std::vector<meshtastic_MeshPacket> provides = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, provides.size());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provides[0]));

    testRouter->rejectNext = 1;
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());
    for (uint32_t n = 4; n <= 5; n++) {
        const sfppledger::Hole *hole =
            sfppHarness(*learner).ledger().find(root, shortIdFor(ingested[n - 1].id, ingested[n - 1].text));
        TEST_ASSERT_NOT_NULL(hole);
        TEST_ASSERT_EQUAL(sfppledger::HoleState::Open, hole->state);
        TEST_ASSERT_EQUAL_UINT(0, hole->attempts);
    }
    std::vector<meshtastic_MeshPacket> retry = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, retry.size());
    TEST_ASSERT_EQUAL_UINT(2, decodeSfpp(retry[0]).sr_short_ids_count);
}

// A hole offered by two archives keeps both sources when the item request to one is refused.
void test_refused_item_request_keeps_the_other_source()
{
    uint8_t root[SFPP_HASH_SIZE];
    learnerHearsAdvertMissing(5, 2, root);
    std::vector<meshtastic_MeshPacket> listing = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listing.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listing[0]));
    std::vector<meshtastic_MeshPacket> provides = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, provides.size());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provides[0]));

    const pinsketch::Element id = shortIdFor(ingested[4].id, ingested[4].text);
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, id, LEARNER2_NODE, 0, Time::getMillis()));

    testRouter->rejectNext = 1;
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());
    for (uint32_t n = 4; n <= 5; n++) {
        const sfppledger::Hole *hole =
            sfppHarness(*learner).ledger().find(root, shortIdFor(ingested[n - 1].id, ingested[n - 1].text));
        TEST_ASSERT_NOT_NULL(hole);
        TEST_ASSERT_EQUAL(sfppledger::HoleState::Open, hole->state);
        TEST_ASSERT_EQUAL_UINT(0, hole->attempts);
    }
    const sfppledger::Hole *two = sfppHarness(*learner).ledger().find(root, id);
    TEST_ASSERT_NOT_NULL(two);
    TEST_ASSERT_EQUAL_UINT(2, two->sources.size());
    for (const auto &source : two->sources) {
        TEST_ASSERT_FALSE(source.struck);
        TEST_ASSERT_EQUAL_UINT(0, source.attempts);
    }
}

// A due pull the real gate refuses is not an attempt: the hole stays open, and it goes once the
// channel clears.
void test_gate_refuses_a_due_pull_and_it_goes_when_the_channel_clears()
{
    uint8_t root[SFPP_HASH_SIZE];
    learnerHearsAdvertMissing(5, 2, root);
    setChannelUtil(45);
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
    const sfppledger::Hole *hole = sfppHarness(*learner).ledger().find(root, kListingHole);
    TEST_ASSERT_NOT_NULL(hole);
    TEST_ASSERT_EQUAL_UINT(0, hole->attempts);
    TEST_ASSERT_EQUAL(sfppledger::HoleState::Open, hole->state);

    setChannelUtil(20);
    TEST_ASSERT_EQUAL_UINT(1, stepPuller(learner, LEARNER_NODE).size());
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).ledger().find(root, kListingHole)->attempts);
}

// A listing's first deadline follows the peer's declared store size, but never past the 255 pages a
// listing can have, however large a size the advert claims.
void test_listing_deadline_is_capped_at_the_wire_limit()
{
    ingestProvider(1);
    buildLearnerFromCopy();
    sfppsr::SetSummary summary(4);
    summary.add(0x1234, 0x5678);
    sfppsr::AdvertScope storeScope;
    storeScope.retentionHours = 48;
    storeScope.storeSize = 0xFFFF;
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(storeScope, summary, msg));
    meshtastic_MeshPacket advert = meshtastic_MeshPacket_init_zero;
    advert.from = PROVIDER_NODE;
    advert.to = NODENUM_BROADCAST;
    advert.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    advert.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    advert.decoded.payload.size = pb_encode_to_bytes(advert.decoded.payload.bytes, sizeof(advert.decoded.payload.bytes),
                                                     &meshtastic_StoreForwardPlusPlus_msg, &msg);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));

    TEST_ASSERT_EQUAL_UINT(1, stepPuller(learner, LEARNER_NODE).size());
    // 255 pages at the 2 s pace, plus one serve-window pause for each full reply budget.
    TEST_ASSERT_EQUAL_UINT32(Time::getMillis() + 2 * (255 + 1) * 2000 + 30000 + (255 / kServeReplyFrames) * kServeWindowMs,
                             sfppHarness(*learner).pullDeadline(0));
}

// A frame from the source is progress: the next is due two pacer slots (plus airtime slack) after it,
// so the deadline follows the reply and never moves back.
void test_a_frame_never_shortens_a_deadline()
{
    ingestProvider(6);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 4));
    driveToItemRequest(learner, LEARNER_NODE);

    std::vector<uint32_t> after;
    for (int i = 0; i < 8 && after.size() < 2; i++)
        for (const auto &out : drainProviderOne(2000))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME && after.size() < 2) {
                TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
                after.push_back(sfppHarness(*learner).pullDeadline(0));
                TEST_ASSERT_EQUAL_UINT32(Time::getMillis() + 2 * 2000 + 10000, after.back());
            }
    TEST_ASSERT_EQUAL_UINT(2, after.size());
    TEST_ASSERT_TRUE(after[1] >= after[0]);
}

// A frame that can never go out (its root no longer derives from any channel) leaves the serving
// queue without spending the serve budget.
void test_dropped_serve_frame_spends_no_budget()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 2));
    driveToItemRequest(learner, LEARNER_NODE);
    const size_t used = sfppHarness(*provider).serveWindowUsed();

    changePrimaryKey();
    uint32_t frames = 0;
    for (int i = 0; i < 6; i++)
        for (const auto &out : drainProviderOne(2000))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                frames++;
    TEST_ASSERT_EQUAL_UINT32(0, frames);
    TEST_ASSERT_EQUAL_UINT(used, sfppHarness(*provider).serveWindowUsed());
}

// A due hole whose root no longer derives from any channel is forgotten, not retried every slot.
void test_pull_for_a_root_no_longer_served_is_forgotten()
{
    uint8_t root[SFPP_HASH_SIZE];
    learnerHearsAdvertMissing(5, 2, root);
    const uint8_t budget = sfppHarness(*learner).ledger().peerBudgetLeft(PROVIDER_NODE, Time::getMillis());
    changePrimaryKey();
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());
    TEST_ASSERT_NULL(sfppHarness(*learner).ledger().find(root, kListingHole));
    TEST_ASSERT_EQUAL_UINT8(budget, sfppHarness(*learner).ledger().peerBudgetLeft(PROVIDER_NODE, Time::getMillis()));
}

// An advert for one unheld object from a hand-built scope, so a test can choose what it declares.
meshtastic_MeshPacket advertDeclaring(uint32_t storeSize, uint8_t pacingCode)
{
    sfppsr::SetSummary summary(4);
    summary.add(0x1234, 0x5678);
    sfppsr::AdvertScope storeScope;
    storeScope.retentionHours = 48;
    storeScope.storeSize = storeSize;
    storeScope.pacingCode = pacingCode;
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(storeScope, summary, msg));
    meshtastic_MeshPacket advert = meshtastic_MeshPacket_init_zero;
    advert.from = PROVIDER_NODE;
    advert.to = NODENUM_BROADCAST;
    advert.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    advert.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    advert.decoded.payload.size = pb_encode_to_bytes(advert.decoded.payload.bytes, sizeof(advert.decoded.payload.bytes),
                                                     &meshtastic_StoreForwardPlusPlus_msg, &msg);
    return advert;
}

// A server that declares a slower pace than ours gets a deadline sized to its pace, not ours.
void test_declared_pacing_lengthens_the_deadline()
{
    ingestProvider(1);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertDeclaring(1, 3))); // 8 s per frame
    TEST_ASSERT_EQUAL_UINT(1, stepPuller(learner, LEARNER_NODE).size());
    TEST_ASSERT_EQUAL_UINT32(Time::getMillis() + 2 * (1 + 1) * 8000 + 30000,
                             sfppHarness(*learner).pullDeadline(0)); // one listing page
}

// Frames a peer sends that answer no pull of ours neither earn a window pause nor lengthen a later
// request's deadline.
void test_unsolicited_frames_do_not_lengthen_a_pull_deadline()
{
    ingestProvider(5);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 2));

    meshtastic_StoreForwardPlusPlus msg = meshtastic_StoreForwardPlusPlus_init_default;
    msg.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME;
    msg.bucket = 1; // not the wire shape: it answers no pull and is dropped unread
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = PROVIDER_NODE;
    p.to = LEARNER_NODE;
    p.channel = 0;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_StoreForwardPlusPlus_msg, &msg);
    for (int i = 0; i < kServeReplyFrames; i++)
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, p));

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, runProviderOnce()));
    TEST_ASSERT_EQUAL_UINT(1, stepPuller(learner, LEARNER_NODE).size());
    // One listing page, with no pause for the frames that answered nothing.
    TEST_ASSERT_EQUAL_UINT32(Time::getMillis() + 2 * (1 + 1) * 2000 + 30000, sfppHarness(*learner).pullDeadline(0));
}

// Listings go out oldest first with each page's youngest age, and a hole starts at that lower bound
// instead of at zero, so it ages out with the object.
void test_hole_takes_its_listing_pages_age()
{
    uint8_t root[SFPP_HASH_SIZE];
    learnerHearsAdvertMissing(5, 2, root);
    std::vector<meshtastic_MeshPacket> listing = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listing.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listing[0]));
    std::vector<meshtastic_MeshPacket> provides = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, provides.size());
    TEST_ASSERT_TRUE(decodeSfpp(provides[0]).age != 0);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provides[0]));

    const sfppledger::Hole *hole = sfppHarness(*learner).ledger().find(root, shortIdFor(ingested[4].id, ingested[4].text));
    TEST_ASSERT_NOT_NULL(hole);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(TEST_AGE_S - kTestAgeSlackS, hole->ageAtSeenS);
}

// An advert request is answered with one broadcast advert, and not again inside the listing
// cooldown, whoever asks.
void test_advert_request_is_answered_once_per_cooldown()
{
    portduino_config.sfpp_listing_cooldown_s = 900;
    ingestProvider(3);
    meshtastic_StoreForwardPlusPlus req;
    TEST_ASSERT_TRUE(sfppsr::buildAdvertRequest(sfppsr::kTextClass, req));
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = LEARNER_NODE;
    p.to = NODENUM_BROADCAST;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_StoreForwardPlusPlus_msg, &req);

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, p));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size()); // queued for runOnce, not sent by the handler
    TEST_ASSERT_TRUE(sfppHarness(*provider).advertAnswerPending());
    meshtastic_MeshPacket answer = runProviderOnce();
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, typeOf(answer));
    TEST_ASSERT_FALSE(sfppHarness(*provider).advertAnswerPending());

    p.from = LEARNER2_NODE;
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, p));
    TEST_ASSERT_FALSE(sfppHarness(*provider).advertAnswerPending()); // inside the cooldown
    Time::setTestMillis(Time::getMillis() + 901 * 1000);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, p));
    TEST_ASSERT_TRUE(sfppHarness(*provider).advertAnswerPending());
    meshtastic_MeshPacket again = runProviderOnce();
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, typeOf(again));
}

meshtastic_MeshPacket advertRequestTo(NodeNum to)
{
    meshtastic_StoreForwardPlusPlus req;
    TEST_ASSERT_TRUE(sfppsr::buildAdvertRequest(sfppsr::kTextClass, req));
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = LEARNER_NODE;
    p.to = to;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_StoreForwardPlusPlus_msg, &req);
    return p;
}

meshtastic_MeshPacket itemRequestTo(NodeNum from, NodeNum to, pinsketch::Element id, uint8_t channel = 0)
{
    meshtastic_StoreForwardPlusPlus req;
    TEST_ASSERT_TRUE(sfppsr::buildItemRequest({id}, req));
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = from;
    p.to = to;
    p.channel = channel;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_StoreForwardPlusPlus_msg, &req);
    return p;
}

// A requested advert goes back on the port its request arrived on, as listings and item replies do.
void test_advert_request_is_answered_on_its_port()
{
    ingestProvider(3);
    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_AWARE;
    const meshtastic_PortNum port = meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP;

    meshtastic_MeshPacket request = advertRequestTo(NODENUM_BROADCAST);
    request.decoded.portnum = port;
    request.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    meshtastic_MeshPacket encrypted = request;
    encrypted.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    myNodeInfo.my_node_num = PROVIDER_NODE;
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, provider->ingest(request, &encrypted));
    TEST_ASSERT_TRUE(sfppHarness(*provider).advertAnswerPending());

    meshtastic_MeshPacket answer = runProviderOnce();
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, typeOf(answer));
    TEST_ASSERT_EQUAL(port, answer.decoded.portnum);
    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_NO;
}

// An advert request addressed to one archive is answered by that archive only, not by every archive
// that overhears it.
void test_addressed_advert_request_is_answered_only_by_its_archive()
{
    ingestProvider(3);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, advertRequestTo(LEARNER2_NODE)));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());
    TEST_ASSERT_FALSE(sfppHarness(*provider).advertAnswerPending());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, advertRequestTo(PROVIDER_NODE)));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());
    TEST_ASSERT_TRUE(sfppHarness(*provider).advertAnswerPending());
    meshtastic_MeshPacket answer = runProviderOnce();
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, typeOf(answer));
}

// A request that produced no advert (nothing in the window yet) does not spend the cooldown.
void test_unanswered_advert_request_leaves_the_cooldown_free()
{
    portduino_config.sfpp_listing_cooldown_s = 900;
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, advertRequestTo(NODENUM_BROADCAST)));
    TEST_ASSERT_TRUE(sfppHarness(*provider).advertAnswerPending());

    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    provider->runOnce(); // nothing in the window: the answer is dropped, not sent
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());
    TEST_ASSERT_FALSE(sfppHarness(*provider).advertAnswerPending());

    ingestProvider(2);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, advertRequestTo(NODENUM_BROADCAST)));
    TEST_ASSERT_TRUE(sfppHarness(*provider).advertAnswerPending());
    meshtastic_MeshPacket answer = runProviderOnce();
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, typeOf(answer));
}

// An advert requested from a receive handler goes on the next tick even with a pull in flight.
void test_requested_advert_is_not_held_by_a_pull()
{
    ingestProvider(3);
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    runProviderOnce(); // the scheduled advert is out of the way

    // A due hole makes runOnce send a request and keep it in flight.
    const uint32_t now = Time::getMillis();
    TEST_ASSERT_TRUE(sfppHarness(*provider).ledger().noteHole(root, 0x1234, LEARNER_NODE, 0, now));
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    provider->runOnce();
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*provider).pullsInFlight());
    takeSent(); // consume the request

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, advertRequestTo(NODENUM_BROADCAST)));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size()); // the handler itself never sends
    TEST_ASSERT_TRUE(sfppHarness(*provider).advertAnswerPending());

    testRouter->sent.clear();
    provider->runOnce();
    std::vector<meshtastic_MeshPacket> sent = takeSent();
    TEST_ASSERT_EQUAL_UINT(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, typeOf(sent[0]));
    TEST_ASSERT_FALSE(sfppHarness(*provider).advertAnswerPending());
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*provider).pullsInFlight());
}

// A requester that drains its queue and asks again keeps the share it already spent in this
// window: the deferred burst is held until the window rolls, not treated as a fresh share.
void test_churning_requester_cannot_reset_its_share()
{
    portduino_config.sfpp_enum_drain_ms = 100;
    ingestProvider(32);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    constexpr NodeNum churner = 0xE0000010;
    for (uint32_t i = 0; i < kServeReplyFrames; i++)
        requestOneItemFrom(churner, root, ids[i]);
    uint32_t first = 0;
    for (uint32_t tick = 0; tick < 40 && first < kServeReplyFrames; tick++)
        for (const auto &out : drainProviderOne(100))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME && out.to == churner)
                first++;
    TEST_ASSERT_EQUAL_UINT32(kServeReplyFrames, first); // the whole window share is spent

    requestOneItemFrom(churner, root, ids[kServeReplyFrames]); // a second burst inside the same window
    uint32_t again = 0;
    for (uint32_t tick = 0; tick < 40; tick++)
        for (const auto &out : drainProviderOne(100))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME && out.to == churner)
                again++;
    TEST_ASSERT_EQUAL_UINT32(0, again);                                 // the spent share is not renewed per burst
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*provider).requesterSlots()); // the deferred burst keeps its slot

    // The next window serves the deferred frame, then a fresh burst gets a fresh share.
    Time::setTestMillis(Time::getMillis() + kServeWindowMs);
    TEST_ASSERT_TRUE(drainReaches(churner, 40));
    const NodeNum newcomer = churner + 1;
    requestOneItemFrom(newcomer, root, ids[kServeReplyFrames + 1]);
    TEST_ASSERT_TRUE(drainReaches(newcomer, 40));
}

// A request over the requester's share is queued and served in the next window. The requester's
// deadline models the window, so the wait is not a failure and its hole is never quarantined.
void test_over_share_request_is_deferred_and_its_hole_is_not_quarantined()
{
    portduino_config.sfpp_enum_drain_ms = 100;
    portduino_config.sfpp_max_ids_per_frame = 20;
    ingestProvider(30);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteBucket(dirB, kBucket));
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    TEST_ASSERT_EQUAL_UINT(30, ids.size());
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    // The learner's first listing named only these twenty; it spends its whole share on them.
    for (uint32_t i = 0; i < kServeReplyFrames; i++)
        TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, ids[i], PROVIDER_NODE, 0, Time::getMillis()));
    uint32_t delivered = 0;
    for (uint32_t tick = 0; tick < 80 && delivered < kServeReplyFrames; tick++) {
        for (const auto &request : stepPuller(learner, LEARNER_NODE, 100))
            if (typeOf(request) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST)
                TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request));
        for (const auto &out : drainProviderOne(100))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME) {
                TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
                delivered++;
            }
    }
    TEST_ASSERT_EQUAL_UINT32(kServeReplyFrames, delivered);

    // A new listing names ten more while the learner's share is spent: the request is deferred.
    for (uint32_t i = kServeReplyFrames; i < ids.size(); i++)
        TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, ids[i], PROVIDER_NODE, 0, Time::getMillis()));
    std::vector<meshtastic_MeshPacket> over = stepPuller(learner, LEARNER_NODE, 100);
    uint32_t asked = 0;
    for (const auto &request : over)
        if (typeOf(request) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST) {
            asked++;
            TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request));
        }
    TEST_ASSERT_EQUAL_UINT32(1, asked);

    // Before the window rolls the learner waits rather than retrying into a strike.
    for (uint32_t tick = 0; tick < 10; tick++) {
        for (const auto &request : stepPuller(learner, LEARNER_NODE, 50 * 1000))
            if (typeOf(request) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST)
                TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request));
        for (const auto &out : drainProviderOne(100))
            TEST_ASSERT_NOT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME, typeOf(out));
    }
    TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().quarantined(root, ids[kServeReplyFrames]));

    // The next window drains the queued frames and fills the hole without a strike.
    Time::setTestMillis(Time::getMillis() + 200 * 1000);
    uint32_t deferred = 0;
    for (uint32_t tick = 0; tick < 20; tick++)
        for (const auto &out : drainProviderOne(100))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME) {
                TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
                deferred++;
            }
    TEST_ASSERT_EQUAL_UINT32(ids.size() - kServeReplyFrames, deferred);
    TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().quarantined(root, ids[kServeReplyFrames]));
}

// One ID is too small to earn a pause from its own frame count: the deadline must still cover the
// window the published share defers it to, so the wait is not a strike or a quarantine.
void test_one_id_over_share_request_waits_for_the_next_window()
{
    portduino_config.sfpp_enum_drain_ms = 100;
    portduino_config.sfpp_max_ids_per_frame = 20;
    ingestProvider(kServeReplyFrames + 1);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteBucket(dirB, kBucket));
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    TEST_ASSERT_EQUAL_UINT(kServeReplyFrames + 1, ids.size());
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    for (uint32_t i = 0; i < kServeReplyFrames; i++)
        TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, ids[i], PROVIDER_NODE, 0, Time::getMillis()));
    uint32_t delivered = 0;
    for (uint32_t tick = 0; tick < 80 && delivered < kServeReplyFrames; tick++) {
        for (const auto &request : stepPuller(learner, LEARNER_NODE, 100))
            if (typeOf(request) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST)
                TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request));
        for (const auto &out : drainProviderOne(100))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME) {
                TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
                delivered++;
            }
    }
    TEST_ASSERT_EQUAL_UINT32(kServeReplyFrames, delivered);

    const pinsketch::Element id = ids[kServeReplyFrames];
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, id, PROVIDER_NODE, 0, Time::getMillis()));
    std::vector<meshtastic_MeshPacket> over = stepPuller(learner, LEARNER_NODE, 100);
    uint32_t asked = 0;
    for (const auto &request : over)
        if (typeOf(request) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST) {
            asked++;
            TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request));
        }
    TEST_ASSERT_EQUAL_UINT32(1, asked);

    // A one-ID pull would have timed out in about 30 s without the received-frame pause.
    for (uint32_t tick = 0; tick < 10; tick++) {
        for (const auto &request : stepPuller(learner, LEARNER_NODE, 50 * 1000))
            if (typeOf(request) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST)
                TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request));
        for (const auto &out : drainProviderOne(100))
            TEST_ASSERT_NOT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME, typeOf(out));
    }
    // The fourth retry lands near 556 s and would fail near 596 s, just before the window rolls.
    for (uint32_t extra = 0; extra < 2; extra++) {
        for (const auto &request : stepPuller(learner, LEARNER_NODE, extra == 0 ? 50 * 1000 : 40 * 1000))
            if (typeOf(request) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST)
                TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request));
        for (const auto &out : drainProviderOne(100))
            TEST_ASSERT_NOT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME, typeOf(out));
    }
    const sfppledger::Hole *hole = sfppHarness(*learner).ledger().find(root, id);
    TEST_ASSERT_NOT_NULL(hole);
    TEST_ASSERT_FALSE(hole->sources[0].struck);
    TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().quarantined(root, id));

    // Just past the window roll, still inside the paused deadline.
    Time::setTestMillis(Time::getMillis() + 20 * 1000);
    uint32_t deferred = 0;
    for (uint32_t tick = 0; tick < 20; tick++)
        for (const auto &out : drainProviderOne(100))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME) {
                TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
                deferred++;
            }
    TEST_ASSERT_EQUAL_UINT32(1, deferred);
    TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().quarantined(root, id));
}

// A source busy serving another requester is still busy with us: its frames to that requester count
// while our pull is active, so a later one-ID request waits for the window instead of striking it.
void test_busy_source_serving_another_requester_still_pauses_the_retry()
{
    constexpr uint32_t kOtherFrames = kServeReplyFrames;
    ingestProvider(kOtherFrames + 2);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteBucket(dirB, kBucket));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    const pinsketch::Element ourId = shortIdFor(ingested[kOtherFrames].id, ingested[kOtherFrames].text);
    const pinsketch::Element nextId = shortIdFor(ingested[kOtherFrames + 1].id, ingested[kOtherFrames + 1].text);

    // Create our one-ID pull but keep its request off the provider: its first window belongs to
    // the other requester, whose frames we overhear while this pull is active.
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, ourId, PROVIDER_NODE, 0, Time::getMillis()));
    std::vector<meshtastic_MeshPacket> ours = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, ours.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, typeOf(ours[0]));
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight());

    // The other requester spends the whole reply budget on the first window.
    meshtastic_StoreForwardPlusPlus req;
    std::vector<pinsketch::Element> other;
    for (uint32_t i = 0; i < kOtherFrames; i++)
        other.push_back(shortIdFor(ingested[i].id, ingested[i].text));
    TEST_ASSERT_TRUE(sfppsr::buildItemRequest(other, req));
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = LEARNER2_NODE;
    mp.to = PROVIDER_NODE;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    mp.decoded.payload.size = pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes),
                                                 &meshtastic_StoreForwardPlusPlus_msg, &req);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, mp));

    uint32_t heard = 0;
    for (int tick = 0; tick < 2 * kOtherFrames && heard < kOtherFrames; tick++) {
        for (const auto &out : drainProviderOne(2000)) {
            if (typeOf(out) != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                continue;
            TEST_ASSERT_EQUAL_UINT32(LEARNER2_NODE, out.to);
            TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out)); // overheard, answers the other requester
            heard++;
        }
    }
    TEST_ASSERT_EQUAL_UINT32(kOtherFrames, heard);
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight());

    // The provider then serves our one object, ending the first pull.
    meshtastic_MeshPacket enc =
        makeEncryptedCopy(makeText(SENDER_NODE, ingested[kOtherFrames].id, ingested[kOtherFrames].text, 0));
    std::vector<meshtastic_StoreForwardPlusPlus> frames;
    TEST_ASSERT_TRUE(sfppframe::split(enc.encrypted.bytes, enc.encrypted.size, NODENUM_BROADCAST, SENDER_NODE,
                                      ingested[kOtherFrames].id, TEST_AGE_S, false, frames, sfppwire::WireLimits{}));
    for (const auto &frame : frames) {
        meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
        p.from = PROVIDER_NODE;
        p.to = LEARNER_NODE;
        p.channel = 0;
        p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        p.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
        p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes),
                                                    &meshtastic_StoreForwardPlusPlus_msg, &frame);
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, p));
    }
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());

    // A fresh one-ID request in the same window must wait for that window to roll over.
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, nextId, PROVIDER_NODE, 0, Time::getMillis()));
    std::vector<meshtastic_MeshPacket> next = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, next.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, typeOf(next[0]));
    TEST_ASSERT_GREATER_THAN_UINT32(Time::getMillis() + kServeWindowMs / 2, sfppHarness(*learner).pullDeadline(0));

    // Ten bare retries would strike the source before the window rolls; the pause outlasts them.
    for (int tick = 0; tick < 10; tick++) {
        for (const auto &request : stepPuller(learner, LEARNER_NODE, 50 * 1000))
            if (typeOf(request) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST)
                TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request)); // no frame: budget is spent
    }
    TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().quarantined(root, nextId));
}

// A listing page a busy source sends another requester while our item pull is active shows it is
// busy, so the pull's deadline is extended rather than left at the bare drain.
void test_busy_source_listing_another_requester_counts_as_progress()
{
    ingestProvider(8);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteIngested(dirB, 1)); // the learner lacks the object, so the hole is real
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    const pinsketch::Element ourId = shortIdFor(ingested[0].id, ingested[0].text);

    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, ourId, PROVIDER_NODE, 0, Time::getMillis()));
    std::vector<meshtastic_MeshPacket> ours = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, ours.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, typeOf(ours[0]));
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight());
    const uint32_t bareDeadline = sfppHarness(*learner).pullDeadline(0);

    meshtastic_StoreForwardPlusPlus page;
    std::vector<pinsketch::Element> ids;
    for (uint32_t i = 1; i <= 4; i++)
        ids.push_back(shortIdFor(ingested[i].id, ingested[i].text));
    TEST_ASSERT_TRUE(sfppsr::buildEnumProvide(ids, 0, 1, page));
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = PROVIDER_NODE;
    p.to = LEARNER2_NODE; // the page answers another requester
    p.channel = 0;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_StoreForwardPlusPlus_msg, &page);
    for (int i = 0; i < kServeReplyFrames; i++)
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, p));

    TEST_ASSERT_GREATER_THAN_UINT32(bareDeadline + kServeWindowMs / 2, sfppHarness(*learner).pullDeadline(0));
}

// The declared pacing is the drain shared round-robin with the queued requesters; the serve window's
// pauses are modelled by the requester, not folded into the declaration.
void test_declared_pacing_counts_queued_requesters()
{
    ingestProvider(3);
    TEST_ASSERT_EQUAL_UINT32(2000, sfppHarness(*provider).perRequesterIntervalMs()); // the bare 2 s drain

    portduino_config.sfpp_enum_drain_ms = 20000;
    TEST_ASSERT_EQUAL_UINT32(20000, sfppHarness(*provider).perRequesterIntervalMs());

    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildItemRequest(
        {shortIdFor(ingested[0].id, ingested[0].text), shortIdFor(ingested[1].id, ingested[1].text)}, msg));
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = LEARNER_NODE;
    mp.to = PROVIDER_NODE;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    mp.decoded.payload.size = pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes),
                                                 &meshtastic_StoreForwardPlusPlus_msg, &msg);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, mp));
    TEST_ASSERT_EQUAL_UINT32(2 * 20000, sfppHarness(*provider).perRequesterIntervalMs());

    // The advert an archive sends while serving declares the shared interval, not the bare drain.
    takeSent();
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, advertRequestTo(NODENUM_BROADCAST)));
    TEST_ASSERT_TRUE(sfppHarness(*provider).advertAnswerPending());
    const meshtastic_MeshPacket sentAdvert = runProviderOnce();
    sfppsr::Advert advert;
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(decodeSfpp(sentAdvert), advert));
    TEST_ASSERT_EQUAL_UINT8(sfppsr::drainToPacingCode(2 * 20000), advert.storeScope.pacingCode);
    TEST_ASSERT_NOT_EQUAL(sfppsr::drainToPacingCode(20000), advert.storeScope.pacingCode);

    // Above the top class the code saturates at 128 s, so the declaration is a lower bound.
    portduino_config.sfpp_enum_drain_ms = 200000;
    TEST_ASSERT_EQUAL_UINT32(2 * 200000, sfppHarness(*provider).perRequesterIntervalMs());
    TEST_ASSERT_EQUAL_UINT8(7, sfppsr::drainToPacingCode(sfppHarness(*provider).perRequesterIntervalMs()));
}

// A Strict archive declares signed-only in its advert, and a learner keeps what each peer declared.
void test_strict_archive_declares_signed_only()
{
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT;
    ingestProvider(2);
    buildLearnerFromCopy();
    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_EQUAL_UINT32(sfppsr::kXeddsaSignatureOverhead, decodeSfpp(advert).signature_overhead);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT32(sfppsr::kXeddsaSignatureOverhead, sfppHarness(*learner).peerSignatureOverhead(PROVIDER_NODE));

    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_BALANCED;
    TEST_ASSERT_EQUAL_UINT32(0, decodeSfpp(runProviderOnce()).signature_overhead);
}

// The peer cache keys a declared scope by peer and root, reports the signature overhead root-blind,
// evicts oldest-first, and feeds the ledger the measured link loss; the window and drain follow the scope.
void test_peer_state_cache_window_link_and_ledger_input()
{
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT;
    ingestProvider(2);
    buildLearnerFromCopy();
    const meshtastic_MeshPacket providerAdvert = runProviderOnce();

    uint8_t root[SFPP_HASH_SIZE] = {0};
    TEST_ASSERT_TRUE(readMappingRoot(dirB, root));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, providerAdvert));
    TEST_ASSERT_EQUAL_UINT32(sfppsr::kXeddsaSignatureOverhead, sfppHarness(*learner).peerSignatureOverhead(PROVIDER_NODE));
    TEST_ASSERT_EQUAL_UINT32(24 * 60 * 60, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, root));
    TEST_ASSERT_EQUAL_UINT32(2000, sfppHarness(*learner).peerDrainMs(PROVIDER_NODE, root));

    // A second root for the same peer: the window is per root, the overhead is root-blind.
    uint8_t otherRoot[SFPP_HASH_SIZE];
    for (size_t i = 0; i < sizeof(otherRoot); i++)
        otherRoot[i] = (uint8_t)(0xA0 + i);
    sfppsr::AdvertScope otherScope;
    otherScope.retentionHours = 12;
    otherScope.windowEighths = 0;
    otherScope.pacingCode = 4;
    sfppHarness(*learner).rememberPeerScope(PROVIDER_NODE, otherRoot, otherScope);
    TEST_ASSERT_EQUAL_UINT32(12 * 60 * 60, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, otherRoot));
    TEST_ASSERT_EQUAL_UINT32(16000, sfppHarness(*learner).peerDrainMs(PROVIDER_NODE, otherRoot));
    TEST_ASSERT_EQUAL_UINT32(sfppsr::kXeddsaSignatureOverhead, sfppHarness(*learner).peerSignatureOverhead(PROVIDER_NODE));

    uint32_t windowS = 0;
    uint32_t marginS = 0;
    sfppHarness(*learner).peerSharedWindow(PROVIDER_NODE, otherRoot, windowS, marginS);
    const AgeWindow expected = windowAges(SfppClock{}, 12 * 60 * 60, kTimeMarginS);
    TEST_ASSERT_EQUAL_UINT32(expected.windowS, windowS);
    TEST_ASSERT_EQUAL_UINT32(expected.marginS, marginS);

    sfppHarness(*learner).notePeerDifference(PROVIDER_NODE, otherRoot, 7);
    TEST_ASSERT_EQUAL_UINT32(7, sfppHarness(*learner).peerDifference(PROVIDER_NODE, otherRoot));
    TEST_ASSERT_EQUAL_UINT32(0, sfppHarness(*learner).peerDifference(PROVIDER_NODE, root));

    // Adverts drive the link cadence: a steady peer is rated lossless, one missed gap is not.
    portduino_config.sfpp_mode = sfppmode::Mode::Collect;
    struct AdvertAt {
        uint32_t s;
        NodeNum from;
    };
    const AdvertAt adverts[] = {{0, PROVIDER_NODE},    {0, UNKNOWN_NODE},     {600, PROVIDER_NODE},  {600, UNKNOWN_NODE},
                                {1200, PROVIDER_NODE}, {1200, UNKNOWN_NODE},  {1800, PROVIDER_NODE}, {2400, PROVIDER_NODE},
                                {2400, UNKNOWN_NODE},  {3000, PROVIDER_NODE}, {3000, UNKNOWN_NODE},  {3600, PROVIDER_NODE},
                                {3600, UNKNOWN_NODE}};
    for (const AdvertAt &at : adverts) {
        Time::setTestMillis(1000 + at.s * 1000);
        meshtastic_MeshPacket advert = providerAdvert;
        advert.from = at.from;
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    }
    const sfpplink::PeerLink *steady = sfppHarness(*learner).peerLinks().find(PROVIDER_NODE);
    const sfpplink::PeerLink *gapped = sfppHarness(*learner).peerLinks().find(UNKNOWN_NODE);
    TEST_ASSERT_NOT_NULL(steady);
    TEST_ASSERT_NOT_NULL(gapped);
    TEST_ASSERT_EQUAL_UINT32(600 * 1000, steady->baseIntervalMs);
    TEST_ASSERT_EQUAL_UINT32(600 * 1000, gapped->baseIntervalMs);
    TEST_ASSERT_EQUAL_UINT16(4, steady->inboundSamples);
    TEST_ASSERT_EQUAL_UINT16(4, gapped->inboundSamples);
    TEST_ASSERT_EQUAL_UINT8(0, sfppHarness(*learner).peerLinks().lossPercent(PROVIDER_NODE));
    TEST_ASSERT_EQUAL_UINT8(25, sfppHarness(*learner).peerLinks().lossPercent(UNKNOWN_NODE));

    // The same hole offered by both peers is asked of the lossless one, whichever was added first.
    const uint32_t now = Time::getMillis();
    const pinsketch::Element sharedId = 0x5A5A5A5A;
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, sharedId, UNKNOWN_NODE, 0, now));
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, sharedId, PROVIDER_NODE, 0, now));
    sfppledger::DueRequest due;
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().nextDue(now, due));
    TEST_ASSERT_EQUAL_UINT32(sharedId, due.id);
    TEST_ASSERT_EQUAL_UINT32(PROVIDER_NODE, due.peer);

    // The cache holds sixteen peer/root pairs and forgets the oldest first.
    for (uint32_t i = 0; i < 14; i++) {
        uint8_t syntheticRoot[SFPP_HASH_SIZE];
        for (size_t b = 0; b < sizeof(syntheticRoot); b++)
            syntheticRoot[b] = (uint8_t)(0xC0 + i);
        sfppHarness(*learner).rememberPeerScope(0x90000000u + i, syntheticRoot, otherScope);
    }
    TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, root));
    TEST_ASSERT_EQUAL_UINT32(12 * 60 * 60, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, otherRoot));
    TEST_ASSERT_EQUAL_UINT32(0, sfppHarness(*learner).peerSignatureOverhead(PROVIDER_NODE));

    uint8_t lastRoot[SFPP_HASH_SIZE];
    for (size_t b = 0; b < sizeof(lastRoot); b++)
        lastRoot[b] = (uint8_t)(0xE0 + b);
    sfppHarness(*learner).rememberPeerScope(0x91000000u, lastRoot, otherScope);
    TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, otherRoot));
    TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, sfppHarness(*learner).peerSignatureOverhead(PROVIDER_NODE));
}

// The module registers the port it sends SF++ on: its own, or the text-compressed port when stealing.
void test_steal_port_modes_register_the_send_port()
{
    struct Case {
        sfpp_steal_port_mode mode;
        meshtastic_PortNum port;
    };
    const Case cases[] = {
        {SFPP_STEAL_PORT_NO, meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP},
        {SFPP_STEAL_PORT_YES, meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP},
        {SFPP_STEAL_PORT_AWARE, meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP},
    };
    for (const Case &c : cases) {
        portduino_config.sfpp_steal_port = c.mode;
        TestSfppModule *module = new TestSfppModule();
        TEST_ASSERT_EQUAL(c.port, module->registeredPort());
        delete module;
    }
    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_NO;
}

// The helper recognises exactly the ports each mode receives on.
void test_steal_port_modes_recognise_their_ports()
{
    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_NO;
    TEST_ASSERT_TRUE(isSfppPort(meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP));
    TEST_ASSERT_FALSE(isSfppPort(meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP));

    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_YES;
    TEST_ASSERT_FALSE(isSfppPort(meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP));
    TEST_ASSERT_TRUE(isSfppPort(meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP));

    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_AWARE;
    TEST_ASSERT_TRUE(isSfppPort(meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP));
    TEST_ASSERT_TRUE(isSfppPort(meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP));

    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_NO;
}

// aware wants packets on both ports so the stolen-port frames still reach the module; yes wants
// only port 7 and no only port 35.
void test_steal_port_modes_want_only_their_ports()
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    const meshtastic_PortNum own = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    const meshtastic_PortNum stolen = meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP;

    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_NO;
    p.decoded.portnum = own;
    TEST_ASSERT_TRUE(provider->wantPacket(&p));
    p.decoded.portnum = stolen;
    TEST_ASSERT_FALSE(provider->wantPacket(&p));

    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_YES;
    p.decoded.portnum = own;
    TEST_ASSERT_FALSE(provider->wantPacket(&p));
    p.decoded.portnum = stolen;
    TEST_ASSERT_TRUE(provider->wantPacket(&p));

    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_AWARE;
    p.decoded.portnum = own;
    TEST_ASSERT_TRUE(provider->wantPacket(&p));
    p.decoded.portnum = stolen;
    TEST_ASSERT_TRUE(provider->wantPacket(&p));

    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_NO;
}

// A mode accepts an addressed SF++ frame only on the ports it recognises.
void test_steal_port_modes_accept_frames_only_on_their_ports()
{
    ingestProvider(1);
    const pinsketch::Element id = shortIdFor(ingested[0].id, ingested[0].text);
    struct Case {
        sfpp_steal_port_mode mode;
        meshtastic_PortNum port;
        bool accepted;
    };
    const Case cases[] = {
        {SFPP_STEAL_PORT_NO, meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP, true},
        {SFPP_STEAL_PORT_NO, meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP, false},
        {SFPP_STEAL_PORT_YES, meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP, true},
        {SFPP_STEAL_PORT_YES, meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP, false},
        {SFPP_STEAL_PORT_AWARE, meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP, true},
        {SFPP_STEAL_PORT_AWARE, meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP, true},
    };
    for (const Case &c : cases) {
        portduino_config.sfpp_steal_port = c.mode;
        takeSent();
        meshtastic_MeshPacket request = itemRequestTo(LEARNER_NODE, PROVIDER_NODE, id, 0);
        request.decoded.portnum = c.port;
        request.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
        meshtastic_MeshPacket encrypted = request;
        encrypted.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
        myNodeInfo.my_node_num = PROVIDER_NODE;
        TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, provider->ingest(request, &encrypted));
        Time::setTestMillis(Time::getMillis() + 2000);
        provider->runOnce();
        bool served = false;
        for (const auto &p : takeSent())
            served = served || typeOf(p) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME;
        TEST_ASSERT_EQUAL_MESSAGE(c.accepted, served, "a mode accepts SF++ only on its own ports");
    }
    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_NO;
}

// An aware node answers on the port the request arrived on: item frames and listings both go back
// the way they came, while adverts and unsolicited traffic stay on its own send port.
void test_aware_replies_on_the_request_port()
{
    ingestProvider(1);
    const pinsketch::Element id = shortIdFor(ingested[0].id, ingested[0].text);
    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_AWARE;
    const meshtastic_PortNum ports[] = {meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP,
                                        meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP};
    for (meshtastic_PortNum port : ports) {
        takeSent();
        meshtastic_MeshPacket item = itemRequestTo(LEARNER_NODE, PROVIDER_NODE, id, 0);
        item.decoded.portnum = port;
        item.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
        meshtastic_MeshPacket itemEnc = item;
        itemEnc.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
        myNodeInfo.my_node_num = PROVIDER_NODE;
        TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, provider->ingest(item, &itemEnc));
        Time::setTestMillis(Time::getMillis() + 2000);
        provider->runOnce();
        bool itemFrame = false;
        for (const auto &p : takeSent()) {
            if (typeOf(p) != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                continue;
            itemFrame = true;
            TEST_ASSERT_EQUAL(port, p.decoded.portnum);
        }
        TEST_ASSERT_TRUE_MESSAGE(itemFrame, "an aware node must answer an item request");

        takeSent();
        meshtastic_StoreForwardPlusPlus listing;
        TEST_ASSERT_TRUE(sfppsr::buildEnumRequest(listing));
        meshtastic_MeshPacket req = meshtastic_MeshPacket_init_zero;
        req.from = LEARNER_NODE;
        req.to = PROVIDER_NODE;
        req.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
        req.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        req.decoded.portnum = port;
        req.decoded.payload.size = pb_encode_to_bytes(req.decoded.payload.bytes, sizeof(req.decoded.payload.bytes),
                                                      &meshtastic_StoreForwardPlusPlus_msg, &listing);
        meshtastic_MeshPacket reqEnc = req;
        reqEnc.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
        TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, provider->ingest(req, &reqEnc));
        Time::setTestMillis(Time::getMillis() + 2000);
        provider->runOnce();
        bool provide = false;
        for (const auto &p : takeSent()) {
            if (typeOf(p) != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
                continue;
            provide = true;
            TEST_ASSERT_EQUAL(port, p.decoded.portnum);
        }
        TEST_ASSERT_TRUE_MESSAGE(provide, "an aware node must answer a listing request");
    }
    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_NO;
}

// In aware mode port 7 also carries ordinary compressed text; a payload that does not decode as
// SF++ is left alone, never filed or answered.
void test_aware_leaves_a_non_sfpp_port_7_payload_alone()
{
    ingestProvider(1);
    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_AWARE;
    meshtastic_MeshPacket junk = meshtastic_MeshPacket_init_zero;
    junk.from = LEARNER_NODE;
    junk.to = PROVIDER_NODE;
    junk.id = 0x7A7A;
    junk.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    junk.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    junk.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP;
    junk.decoded.payload.size = 8;
    memset(junk.decoded.payload.bytes, 0xFF, junk.decoded.payload.size);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    takeSent();
    meshtastic_MeshPacket encrypted = junk;
    encrypted.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, provider->ingest(junk, &encrypted));
    Time::setTestMillis(Time::getMillis() + 2000);
    provider->runOnce();
    for (const auto &p : takeSent())
        TEST_ASSERT_NOT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME, typeOf(p));
    std::vector<pinsketch::Element> held;
    TEST_ASSERT_TRUE(readAllShortIds(dirA, held));
    TEST_ASSERT_EQUAL_UINT(1, held.size()); // only the ingested text
    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_NO;
}

// A recovered original whose inner XEdDSA signature verifies against the origin's authoritative key
// is stored as verified, whatever the frame claimed about its origin.
void test_recoveredSignedOriginalIsVerified()
{
    uint8_t priv[32], pub[32];
    crypto->generateKeyPair(pub, priv);
    testNodeDB->installPublicKey(SENDER_NODE, pub);
    ingestSignedText(provider, SENDER_NODE, BASE_ID, "signed original");

    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));

    const Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemFrames);
    TEST_ASSERT_EQUAL_INT(kAuthVerified, storedAuthClass(dirB, BASE_ID));
}

// A recovered original with no inner signature is stored as unsigned; the archive's frame signature
// attests its own send, not the original's authorship.
void test_recoveredUnsignedOriginalIsUnsigned()
{
    ingestText(provider, SENDER_NODE, BASE_ID, "unsigned original");

    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));

    const Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemFrames);
    TEST_ASSERT_EQUAL_INT(kAuthUnsigned, storedAuthClass(dirB, BASE_ID));
}

// The sending archive's origin_verified claim is not trusted: the receiver verifies the inner Data
// itself, and an unsigned original stays unsigned even when the frame says it was verified.
void test_frameOriginClaimDoesNotVerifyAnUnsignedOriginal()
{
    ingestText(provider, SENDER_NODE, BASE_ID, "unattested claim");

    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));
    driveToItemRequest(learner, LEARNER_NODE);

    meshtastic_MeshPacket mp = makeText(SENDER_NODE, BASE_ID, "unattested claim", agedNow());
    meshtastic_MeshPacket enc = makeEncryptedCopy(mp);
    std::vector<meshtastic_StoreForwardPlusPlus> frames;
    TEST_ASSERT_TRUE(sfppframe::split(enc.encrypted.bytes, enc.encrypted.size, enc.to, enc.from, enc.id, TEST_AGE_S, true, frames,
                                      sfppwire::WireLimits{}));
    TEST_ASSERT_EQUAL_UINT(1, frames.size());
    meshtastic_MeshPacket frame = meshtastic_MeshPacket_init_zero;
    frame.from = PROVIDER_NODE;
    frame.to = NODENUM_BROADCAST;
    frame.channel = 0;
    frame.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    frame.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    frame.decoded.payload.size = pb_encode_to_bytes(frame.decoded.payload.bytes, sizeof(frame.decoded.payload.bytes),
                                                    &meshtastic_StoreForwardPlusPlus_msg, &frames[0]);
    drainPhoneQueue();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, frame));

    TEST_ASSERT_EQUAL_INT(kAuthUnsigned, storedAuthClass(dirB, BASE_ID));
    const std::vector<meshtastic_MeshPacket> phone = drainPhoneQueue();
    TEST_ASSERT_EQUAL_UINT(1, phone.size());
    TEST_ASSERT_TRUE(phone[0].has_recovered);
    TEST_ASSERT_TRUE(phone[0].recovered.origin_verified); // carried as a claim, not trusted for the class
}

// A recovered original whose signature cannot be checked because the origin's key is unknown is
// unverifiable, not verified and not silently unsigned.
void test_recoveredOriginalWithUnknownKeyIsUnverifiable()
{
    uint8_t priv[32], pub[32];
    crypto->generateKeyPair(pub, priv); // generated but never installed: no authoritative key
    ingestSignedText(provider, SENDER_NODE, BASE_ID, "keyless original");

    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));

    const Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemFrames);
    TEST_ASSERT_EQUAL_INT(kAuthUnverifiable, storedAuthClass(dirB, BASE_ID));
}

// An AES-CCM channel authenticates the original with its tag, so a recovered text is stored as aead
// without any inner signature.
void test_recoveredAeadOriginalIsAead()
{
    // A fresh store under the AEAD channel hash, so the root matches on both sides.
    channelFile.channels[0].settings.use_aead = true;
    channels.onConfigChanged();
    TEST_ASSERT_TRUE(channels.isAEADEnabled(0));
    delete provider;
    std::remove(dbFile(dirA).c_str());
    std::remove((dbFile(dirA) + "-journal").c_str());
    portduino_config.sfpp_db_path = dirA + "/";
    provider = new TestSfppModule();

    meshtastic_MeshPacket mp = makeText(SENDER_NODE, BASE_ID, "aead original", agedNow());
    meshtastic_MeshPacket enc = makeEncryptedCopyCCM(mp);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    TEST_ASSERT_EQUAL(ProcessMessage::CONTINUE, provider->ingest(mp, &enc));

    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));

    const Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemFrames);
    TEST_ASSERT_EQUAL_INT(kAuthAead, storedAuthClass(dirB, BASE_ID));
}

// A Strict receiver keeps an unsigned recovered original as held: content present, never delivered.
void test_strict_receiver_holds_unsigned_recovered()
{
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT;
    ingestText(provider, SENDER_NODE, BASE_ID, "held unsigned");
    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));
    drainPhoneQueue();

    const Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemFrames);
    TEST_ASSERT_EQUAL_INT(1, storedAuthState(dirB, BASE_ID)); // held_undispensable
    TEST_ASSERT_EQUAL_INT(kAuthUnsigned, storedAuthClass(dirB, BASE_ID));
    TEST_ASSERT_EQUAL_UINT32(1, sfppHarness(*learner).heldUndispensableCount());
    TEST_ASSERT_TRUE_MESSAGE(drainPhoneQueue().empty(), "a Strict receiver must not deliver an unsigned recovery");

    meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
}

// A held row is still advertised: the current policy lets peers learn it is present.
void test_held_row_is_advertised()
{
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT;
    ingestText(provider, SENDER_NODE, BASE_ID, "advertised held");
    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));
    drainPhoneQueue();
    TEST_ASSERT_EQUAL_UINT(1, runExchange().itemFrames);
    TEST_ASSERT_EQUAL_INT(1, storedAuthState(dirB, BASE_ID));

    sfppHarness(*learner).advertNow();
    myNodeInfo.my_node_num = LEARNER_NODE;
    testRouter->sent.clear();
    TEST_ASSERT_GREATER_THAN(0, learner->runOnce());

    bool advertised = false;
    for (const auto &p : takeSent()) {
        if (decodeSfpp(p).sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT)
            continue;
        sfppsr::Advert advert;
        TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(decodeSfpp(p), advert));
        TEST_ASSERT_EQUAL_UINT32(1, advert.count);
        advertised = true;
    }
    TEST_ASSERT_TRUE(advertised);
}

// A Compatible receiver has no held state: it delivers a recovered unsigned original as before.
void test_compatible_receiver_delivers_unsigned_recovered()
{
    ingestText(provider, SENDER_NODE, BASE_ID, "compatible unsigned");
    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));
    drainPhoneQueue();

    const Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemFrames);
    TEST_ASSERT_EQUAL_INT(0, storedAuthState(dirB, BASE_ID)); // active
    const std::vector<meshtastic_MeshPacket> phone = drainPhoneQueue();
    TEST_ASSERT_EQUAL_UINT(1, phone.size());
    TEST_ASSERT_EQUAL(meshtastic_PortNum_TEXT_MESSAGE_APP, phone[0].decoded.portnum);
    TEST_ASSERT_EQUAL_STRING_LEN("compatible unsigned", (const char *)phone[0].decoded.payload.bytes, 19);
}

// A recovered text is delivered at the receipt time, with the archive and age in its marker.
void test_recovered_delivery_keeps_rx_time_and_carries_the_marker()
{
    ingestText(provider, SENDER_NODE, BASE_ID, "delivered with a marker");
    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));
    drainPhoneQueue();

    const Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemFrames);
    const std::vector<meshtastic_MeshPacket> phone = drainPhoneQueue();
    TEST_ASSERT_EQUAL_UINT(1, phone.size());
    TEST_ASSERT_TRUE(phone[0].has_recovered);
    TEST_ASSERT_EQUAL_UINT32(PROVIDER_NODE, phone[0].recovered.archive);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(TEST_AGE_S - kTestAgeSlackS, phone[0].recovered.age_s);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(TEST_AGE_S + kTestAgeSlackS, phone[0].recovered.age_s);
    TEST_ASSERT_FALSE(phone[0].recovered.origin_verified);
    TEST_ASSERT_TRUE(phone[0].has_rx_time);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(TEST_EPOCH, phone[0].rx_time); // delivery time, not back-dated
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(TEST_EPOCH + 60, phone[0].rx_time);
}

// The archive serves the ciphertext it kept and the receiver recovers the delivered text from it;
// neither store holds the plaintext.
void test_recovered_text_is_served_from_ciphertext_with_no_plaintext_at_rest()
{
    const std::string text = "recovered from the cipher";
    ingestText(provider, SENDER_NODE, BASE_ID, text.c_str());
    TEST_ASSERT_FALSE(tableHasColumn(dirA, "channel_messages", "payload"));
    TEST_ASSERT_FALSE(rowHoldsText(dirA, BASE_ID, text));
    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));
    drainPhoneQueue();

    TEST_ASSERT_EQUAL_UINT(1, runExchange().itemFrames);
    const std::vector<meshtastic_MeshPacket> phone = drainPhoneQueue();
    TEST_ASSERT_EQUAL_UINT(1, phone.size());
    TEST_ASSERT_EQUAL(meshtastic_PortNum_TEXT_MESSAGE_APP, phone[0].decoded.portnum);
    TEST_ASSERT_EQUAL_STRING_LEN(text.c_str(), (const char *)phone[0].decoded.payload.bytes, text.size());
    TEST_ASSERT_FALSE(tableHasColumn(dirB, "channel_messages", "payload"));
    TEST_ASSERT_FALSE(rowHoldsText(dirB, BASE_ID, text));
}

// The opt-in Strict-only policy discards the content but keeps the hash, so the summary still matches
// and the ID is never requested again.
void test_verified_hole_counts_matched_and_is_not_requested()
{
    const std::string yaml = "StoreAndForward:\n  Enabled: true\n  DBPath: " + dirA +
                             "/\n  Repair: enum\n  EnumInterval: 1\n  EnumDrainMs: 2000\n  ServeCooldownS: 0\n"
                             "  ListingCooldownS: 0\n  HoldUnattested: false\n";
    TEST_ASSERT_TRUE(loadSfppYaml(yaml));
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT;
    ingestText(provider, SENDER_NODE, BASE_ID, "verified hole");
    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));
    drainPhoneQueue();

    const Exchange exchange = runExchange();
    TEST_ASSERT_EQUAL_UINT(1, exchange.itemFrames);
    TEST_ASSERT_EQUAL_INT(2, storedAuthState(dirB, BASE_ID)); // verified_hole
    TEST_ASSERT_EQUAL_UINT32(1, sfppHarness(*learner).verifiedHoleCount());
    TEST_ASSERT_TRUE(drainPhoneQueue().empty());
    assertConverged((uint32_t)bucket);

    meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
}

// A held row is upgraded once the same object can be verified, and the verified copy is delivered.
void test_verified_copy_replaces_held_and_is_delivered()
{
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT;
    uint8_t priv[32], pub[32];
    crypto->generateKeyPair(pub, priv); // not installed yet: the first recovery cannot be checked
    const meshtastic_MeshPacket signedMp = ingestSignedText(provider, SENDER_NODE, BASE_ID, "held then verified");
    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));

    TEST_ASSERT_EQUAL_UINT(1, runExchange().itemFrames);
    TEST_ASSERT_EQUAL_INT(1, storedAuthState(dirB, BASE_ID)); // held_undispensable
    TEST_ASSERT_EQUAL_INT(kAuthUnverifiable, storedAuthClass(dirB, BASE_ID));

    testNodeDB->installPublicKey(SENDER_NODE, pub);
    meshtastic_MeshPacket enc = makeEncryptedCopy(signedMp);
    std::vector<meshtastic_StoreForwardPlusPlus> frames;
    TEST_ASSERT_TRUE(sfppframe::split(enc.encrypted.bytes, enc.encrypted.size, enc.to, enc.from, enc.id, TEST_AGE_S, false,
                                      frames, sfppwire::WireLimits{}));
    TEST_ASSERT_EQUAL_UINT(1, frames.size());
    meshtastic_MeshPacket frame = meshtastic_MeshPacket_init_zero;
    frame.from = UNKNOWN_NODE; // another archive re-serves the object
    frame.to = NODENUM_BROADCAST;
    frame.channel = 0;
    frame.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    frame.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    frame.decoded.payload.size = pb_encode_to_bytes(frame.decoded.payload.bytes, sizeof(frame.decoded.payload.bytes),
                                                    &meshtastic_StoreForwardPlusPlus_msg, &frames[0]);
    drainPhoneQueue();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, frame));

    TEST_ASSERT_EQUAL_INT(0, storedAuthState(dirB, BASE_ID)); // active
    TEST_ASSERT_EQUAL_INT(kAuthVerified, storedAuthClass(dirB, BASE_ID));
    const std::vector<meshtastic_MeshPacket> phone = drainPhoneQueue();
    TEST_ASSERT_EQUAL_UINT(1, phone.size());
    TEST_ASSERT_EQUAL(meshtastic_PortNum_TEXT_MESSAGE_APP, phone[0].decoded.portnum);
}

// A Strict holder withholds a held row from a requester whose cached advert declared signed-only.
void test_held_object_is_withheld_from_a_signed_only_requester()
{
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT;
    ingestText(provider, SENDER_NODE, BASE_ID, "withheld held");
    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));
    TEST_ASSERT_EQUAL_UINT(1, runExchange().itemFrames);
    TEST_ASSERT_EQUAL_INT(1, storedAuthState(dirB, BASE_ID));
    TEST_ASSERT_EQUAL_UINT32(sfppsr::kXeddsaSignatureOverhead, sfppHarness(*learner).peerSignatureOverhead(PROVIDER_NODE));

    TEST_ASSERT_TRUE(
        deliver(learner, LEARNER_NODE, itemRequestTo(PROVIDER_NODE, LEARNER_NODE, shortIdFor(BASE_ID, "withheld held"))));
    takeSent();
    Time::setTestMillis(Time::getMillis() + 2000);
    myNodeInfo.my_node_num = LEARNER_NODE;
    learner->runOnce();
    const std::vector<meshtastic_MeshPacket> sent = takeSent();
    for (const auto &p : sent)
        TEST_ASSERT_NOT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME, typeOf(p));
    TEST_ASSERT_EQUAL_UINT32(1, sfppHarness(*learner).serveWithheldCount());
}

// A 0-declaring requester may fetch the held row.
void test_held_object_is_served_to_a_zero_declaring_requester()
{
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT;
    ingestText(provider, SENDER_NODE, BASE_ID, "served held");
    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));
    TEST_ASSERT_EQUAL_UINT(1, runExchange().itemFrames);
    TEST_ASSERT_EQUAL_INT(1, storedAuthState(dirB, BASE_ID));

    // Cache a 0 declaration for the requester while the advert is built under Compatible.
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE;
    meshtastic_MeshPacket zeroAdvert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, zeroAdvert));
    TEST_ASSERT_EQUAL_UINT32(0, sfppHarness(*learner).peerSignatureOverhead(PROVIDER_NODE));
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT;

    TEST_ASSERT_TRUE(
        deliver(learner, LEARNER_NODE, itemRequestTo(PROVIDER_NODE, LEARNER_NODE, shortIdFor(BASE_ID, "served held"))));
    takeSent();
    Time::setTestMillis(Time::getMillis() + 2000);
    myNodeInfo.my_node_num = LEARNER_NODE;
    learner->runOnce();
    bool itemFrame = false;
    for (const auto &p : takeSent())
        itemFrame = itemFrame || typeOf(p) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME;
    TEST_ASSERT_TRUE(itemFrame);
}

// A requester whose advert the holder never heard - a stranger, or one forgotten across a restart -
// has no cached declaration. It is treated as signed-only, so a held row stays withheld; only a
// cached 0 unlocks it.
void test_held_object_is_withheld_without_a_cached_declaration()
{
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT;
    ingestText(provider, SENDER_NODE, BASE_ID, "unheard held");
    const int64_t bucket = storedBucket(dirA, BASE_ID);
    TEST_ASSERT_GREATER_OR_EQUAL(0, bucket);
    buildLearnerFromCopy(); // a fresh store, as after a restart: no peer scopes cached
    TEST_ASSERT_TRUE(deleteNewest(dirB, (uint32_t)bucket, 1));
    TEST_ASSERT_EQUAL_UINT(1, runExchange().itemFrames);
    TEST_ASSERT_EQUAL_INT(1, storedAuthState(dirB, BASE_ID)); // held_undispensable
    TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, sfppHarness(*learner).peerSignatureOverhead(LEARNER2_NODE));

    TEST_ASSERT_TRUE(
        deliver(learner, LEARNER_NODE, itemRequestTo(LEARNER2_NODE, LEARNER_NODE, shortIdFor(BASE_ID, "unheard held"))));
    takeSent();
    Time::setTestMillis(Time::getMillis() + 2000);
    myNodeInfo.my_node_num = LEARNER_NODE;
    learner->runOnce();
    for (const auto &p : takeSent())
        TEST_ASSERT_NOT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME, typeOf(p));
    TEST_ASSERT_EQUAL_UINT32(1, sfppHarness(*learner).serveWithheldCount());
}

// Only text is archived so far: a listing or item request for another class is not answered.
void test_request_for_another_class_is_not_served()
{
    ingestProvider(3);
    for (bool listing : {true, false}) {
        meshtastic_StoreForwardPlusPlus req;
        if (listing)
            TEST_ASSERT_TRUE(sfppsr::buildEnumRequest(req, 67));
        else
            TEST_ASSERT_TRUE(sfppsr::buildItemRequest({shortIdFor(ingested[0].id, ingested[0].text)}, req, 67));
        req.encapsulated_to = PROVIDER_NODE;
        meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
        p.from = LEARNER_NODE;
        p.to = listing ? NODENUM_BROADCAST : PROVIDER_NODE;
        p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        p.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
        p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes),
                                                    &meshtastic_StoreForwardPlusPlus_msg, &req);
        TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, p));
        uint32_t served = 0;
        for (int i = 0; i < 4; i++)
            for (const auto &out : drainProviderOne(2000))
                if (typeOf(out) != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT)
                    served++;
        TEST_ASSERT_EQUAL_UINT32(0, served);
    }
}

// A source that answers our item request with an object that is not a text under the channel's
// key is struck for that request's IDs; with no other source the hole is quarantined.
void test_out_of_pull_refusal_does_not_strike_and_a_settled_hole_revives()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    driveToItemRequest(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight());
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).ledger().size());
    const pinsketch::Element wantedId = shortIdFor(ingested.back().id, ingested.back().text); // the newest was deleted

    // The provider's reply is a text under another key, addressed to us.
    meshtastic_MeshPacket foreign = makeText(SENDER_NODE, 0x7300, "poison", agedNow());
    uint8_t cipher[256];
    const size_t len = pb_encode_to_bytes(cipher, sizeof(cipher), &meshtastic_Data_msg, &foreign.decoded);
    CryptoKey otherKey = channels.getKey(0);
    otherKey.bytes[0] ^= 0xFF;
    crypto->setKey(otherKey);
    crypto->encryptPacket(SENDER_NODE, 0x7300, len, cipher);
    std::vector<meshtastic_StoreForwardPlusPlus> frames;
    TEST_ASSERT_TRUE(
        sfppframe::split(cipher, len, NODENUM_BROADCAST, SENDER_NODE, 0x7300, TEST_AGE_S, false, frames, sfppwire::WireLimits{}));
    for (const auto &msg : frames) {
        meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
        p.from = PROVIDER_NODE;
        p.to = LEARNER_NODE;
        p.channel = 0;
        p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        p.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
        p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes),
                                                    &meshtastic_StoreForwardPlusPlus_msg, &msg);
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, p));
    }
    // A refused object whose short ID was not requested no longer strikes the pull or ends it.
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight());
    TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().quarantined(root, wantedId));

    // Quarantine the sole source directly to pin the settle and revive below.
    sfppHarness(*learner).ledger().strike(root, wantedId, PROVIDER_NODE, Time::getMillis());
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, wantedId));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 60 * 60 * 1000).size()); // never asked again

    // The quarantined ID is settled into the comparison, so the same advert agrees.
    constexpr uint32_t WINDOW_S = 24 * 60 * 60 - 300;
    constexpr uint32_t MARGIN_S = 300;
    sfppsr::SetSummary settled(8);
    TEST_ASSERT_TRUE(sfppHarness(*learner).store().buildWindowSummary(root, SFPP_HASH_SIZE, 8, WINDOW_S, MARGIN_S, settled));
    TEST_ASSERT_EQUAL_UINT32(3, settled.count());

    const meshtastic_MeshPacket again = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, again));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 60 * 1000).size());
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).ledger().size()); // no new listing hole

    // A new source revives the hole once, and the settled entry leaves with it.
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, wantedId, LEARNER2_NODE, 0, Time::getMillis()));
    TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().quarantined(root, wantedId));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 0).size());
    sfppsr::SetSummary revived(8);
    TEST_ASSERT_TRUE(sfppHarness(*learner).store().buildWindowSummary(root, SFPP_HASH_SIZE, 8, WINDOW_S, MARGIN_S, revived));
    TEST_ASSERT_EQUAL_UINT32(2, revived.count());

    // Due after the backoff, the revived hole asks the new source exactly once.
    std::vector<meshtastic_MeshPacket> retry = stepPuller(learner, LEARNER_NODE, 60 * 1000);
    TEST_ASSERT_EQUAL_UINT(1, retry.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, decodeSfpp(retry[0]).sfpp_message_type);
}

// A hole decoded from a sketch carries no age of its own; folding it must still count it in the
// window, whatever the near edge is, or the same advert keeps finding the same difference.
void test_sketch_quarantined_hole_is_folded_into_the_window()
{
    portduino_config.sfpp_repair = SFPP_REPAIR_SKETCH;
    ingestProvider(3);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    const pinsketch::Element wantedId = shortIdFor(ingested.back().id, ingested.back().text);

    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> request = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, request.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, decodeSfpp(request[0]).sfpp_message_type);
    const sfppledger::Hole *hole = sfppHarness(*learner).ledger().find(root, wantedId);
    TEST_ASSERT_NOT_NULL(hole);
    TEST_ASSERT_EQUAL_UINT32(0, hole->ageAtSeenS); // a sketch names an ID, not an age

    // A refused object whose short ID was not requested no longer strikes the request; quarantine
    // the sole source directly, which is the state the fold below needs.
    sfppHarness(*learner).ledger().strike(root, wantedId, PROVIDER_NODE, Time::getMillis());
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, wantedId));

    // The next tick folds it at its zero age: it must count whatever the window's near edge is.
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 2000).size());
    constexpr uint32_t WINDOW_S = 24 * 60 * 60 - 300;
    sfppsr::SetSummary folded(8);
    TEST_ASSERT_TRUE(sfppHarness(*learner).store().buildWindowSummary(root, SFPP_HASH_SIZE, 8, WINDOW_S, 300, folded));
    TEST_ASSERT_EQUAL_UINT32(3, folded.count());

    // The same advert now agrees: no listing and no request.
    const meshtastic_MeshPacket again = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, again));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 60 * 1000).size());
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).ledger().size()); // only the object hole remains
}

// A settled hole must not absorb a second, count-neutral difference: the other peer-only object
// still has to be decoded and requested, not lost behind the one folded ID.
void test_settled_hole_does_not_hide_a_second_difference()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));            // the learner lacks the newest object
    ingestOn(learner, LEARNER_NODE, 0x61000001, "learner only"); // and holds one the provider lacks
    const pinsketch::Element holeId = shortIdFor(ingested.back().id, ingested.back().text);

    // The listing finds the missing object; leave its item request in flight.
    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> listing = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listing.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, decodeSfpp(listing[0]).sfpp_message_type);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listing[0]));
    std::vector<meshtastic_MeshPacket> provides = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, provides.size());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provides[0]));
    std::vector<meshtastic_MeshPacket> wanted = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, wanted.size());
    TEST_ASSERT_TRUE(containsId(listedIds(wanted), holeId));

    // The provider gains a second object the learner lacks while the hole is in flight, so this
    // advert starts no listing for it.
    ingestOn(provider, PROVIDER_NODE, 0x61000002, "provider only");
    const pinsketch::Element secondId = shortIdFor(0x61000002, "provider only");
    const meshtastic_MeshPacket withSecond = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, withSecond));

    // A refused object whose short ID was not requested no longer strikes the request; quarantine
    // the sole source directly, which is the state the fold below needs.
    sfppHarness(*learner).ledger().strike(root, holeId, PROVIDER_NODE, Time::getMillis());
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, holeId));

    // Folding here would make count and checksum agree and lose the second object, so it must not
    // happen: the local set still has three objects against the peer's four.
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 2000).size());
    constexpr uint32_t WINDOW_S = 24 * 60 * 60 - 300;
    sfppsr::SetSummary summary(48);
    TEST_ASSERT_TRUE(sfppHarness(*learner).store().buildWindowSummary(root, SFPP_HASH_SIZE, 48, WINDOW_S, 300, summary));
    TEST_ASSERT_EQUAL_UINT32(3, summary.count());

    // The next advert still differs; the listing names the second object and it is requested.
    const meshtastic_MeshPacket again = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, again));
    std::vector<meshtastic_MeshPacket> listAgain = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listAgain.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, decodeSfpp(listAgain[0]).sfpp_message_type);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listAgain[0]));
    std::vector<meshtastic_MeshPacket> provideAgain = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, provideAgain.size());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provideAgain[0]));
    std::vector<meshtastic_MeshPacket> wantedAgain = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, wantedAgain.size());
    TEST_ASSERT_TRUE(containsId(listedIds(wantedAgain), secondId));
}

// The settle's proof window is the advert's cut, not the tick's: an advert across a quantum edge
// settles at the shift that matched it.
void test_quarantined_hole_settles_at_the_shifted_cut()
{
    portduino_config.sfpp_repair = SFPP_REPAIR_SKETCH;
    setTestEpoch(TEST_EPOCH + 3590);
    ingestProvider(6);
    // Three old rows are in the sender's window; three fresh ones are only in the learner's later cut.
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[0].id, 900));
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[1].id, 1000)); // missing at the learner
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[2].id, 2000));
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[3].id, 320));
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[4].id, 350));
    TEST_ASSERT_TRUE(setStoredAge(dirA, ingested[5].id, 400));

    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_EQUAL_UINT32(3, decodeSfpp(advert).sr_count);

    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteIngested(dirB, 2));
    setTestEpoch(TEST_EPOCH + 3610); // the learner's own cut is the next quantum
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));

    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    const pinsketch::Element wantedId = shortIdFor(ingested[1].id, ingested[1].text);
    std::vector<meshtastic_MeshPacket> request = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, request.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, decodeSfpp(request[0]).sfpp_message_type);
    TEST_ASSERT_TRUE(containsId(listedIds(request), wantedId));

    // A refused object whose short ID was not requested no longer strikes the request; quarantine
    // the sole source directly, which is the state the settle below needs.
    sfppHarness(*learner).ledger().strike(root, wantedId, PROVIDER_NODE, Time::getMillis());
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, wantedId));

    // The settle must fold at the shift the advert matched, not at the tick's unshifted cut.
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 2000).size());
    TEST_ASSERT_TRUE(
        sfppHarness(*learner).store().hasSettledHole(root, SFPP_HASH_SIZE, wantedId, SfppStore::SettledReason::Quarantined));

    // The same advert now agrees: no listing and no request.
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 60 * 1000).size());
}

// A summary that was merely unknown is not a changed summary: a first advert does not revive a
// quarantined listing hole.
void test_an_unknown_summary_does_not_revive_a_quarantined_listing()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));

    const uint32_t now = Time::getMillis();
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, kListingHole, PROVIDER_NODE, 0, now));
    sfppHarness(*learner).ledger().strike(root, kListingHole, PROVIDER_NODE, now);
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, kListingHole));

    const meshtastic_MeshPacket advert = runProviderOnce(); // the first advert from this peer
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, kListingHole));
}

// A quarantine is not proof an object is gone: a peer that holds it has to reopen the hole and
// become a source, or the object stays hidden until the window expires.
void test_a_new_peer_advert_reopens_a_quarantined_hole()
{
    portduino_config.sfpp_repair = SFPP_REPAIR_SKETCH;
    ingestProvider(3);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    const pinsketch::Element wantedId = shortIdFor(ingested.back().id, ingested.back().text);

    // The provider's advert opens the hole; strike its only source and let the tick fold it in.
    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_NOT_NULL(sfppHarness(*learner).ledger().find(root, wantedId));
    sfppHarness(*learner).ledger().strike(root, wantedId, PROVIDER_NODE, Time::getMillis());
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, wantedId));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE, 2000).size());
    TEST_ASSERT_TRUE(
        sfppHarness(*learner).store().hasSettledHole(root, SFPP_HASH_SIZE, wantedId, SfppStore::SettledReason::Quarantined));

    // A different archive that holds the object advertises the same set; it must revive the hole.
    buildSecondLearnerFromCopy();
    myNodeInfo.my_node_num = LEARNER2_NODE;
    takeSent();
    learner2->runOnce();
    meshtastic_MeshPacket fromNewPeer = meshtastic_MeshPacket_init_zero;
    bool haveAdvert = false;
    for (const auto &p : takeSent())
        if (decodeSfpp(p).sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT) {
            fromNewPeer = p;
            haveAdvert = true;
        }
    TEST_ASSERT_TRUE(haveAdvert);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, fromNewPeer));

    TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().quarantined(root, wantedId));
    const sfppledger::Hole *hole = sfppHarness(*learner).ledger().find(root, wantedId);
    TEST_ASSERT_NOT_NULL(hole);
    bool newSource = false;
    for (const auto &source : hole->sources)
        newSource = newSource || source.peer == LEARNER2_NODE;
    TEST_ASSERT_TRUE(newSource);
}

// A source we quarantine after it goes quiet is asked again when its later listing names the object:
// one lossy stretch must not exclude it for good.
void test_a_listing_from_a_quiet_source_revives_its_object()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    const pinsketch::Element wantedId = shortIdFor(ingested.back().id, ingested.back().text);

    const uint32_t now = Time::getMillis();
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, wantedId, PROVIDER_NODE, 0, now));
    sfppHarness(*learner).ledger().strike(root, wantedId, PROVIDER_NODE, now);
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, wantedId));

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, runProviderOnce()));
    std::vector<meshtastic_MeshPacket> listing = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listing.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, typeOf(listing[0]));
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listing[0]));
    for (const auto &out : drainProviderOne(2000))
        if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
            TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));

    TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().quarantined(root, wantedId));
    std::vector<meshtastic_MeshPacket> retry = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, retry.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, typeOf(retry[0]));
    TEST_ASSERT_TRUE(containsId(listedIds(retry), wantedId));
}

// An evicted row stays known to its archive but is never advertised: the archive cannot serve it, so
// a peer that lacks it must not be told it exists.
void test_evicted_row_is_not_advertised_and_opens_no_hole()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteIngested(dirB, 1)); // the learner never had the oldest text
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    portduino_config.sfpp_max_rows = 2;
    TEST_ASSERT_TRUE(sfppHarness(*provider).store().enforceRowCap(root, SFPP_HASH_SIZE)); // evicts the oldest
    portduino_config.sfpp_max_rows = 0;
    const uint32_t evicted = shortIdFor(ingested[0].id, ingested[0].text);

    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_EQUAL_UINT32(2, decodeSfpp(advert).sr_count);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
    TEST_ASSERT_NULL(sfppHarness(*learner).ledger().find(root, evicted));
}

// A listing that names a known-but-unadvertised ID still probes the advertised IDs beside it: one
// known difference must not hide a collision in the rest of the page.
void test_known_unadvertised_id_does_not_skip_the_advertised_probe()
{
    ingestProvider(4);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    const pinsketch::Element evicted = shortIdFor(ingested[0].id, ingested[0].text);
    const pinsketch::Element advertised = shortIdFor(ingested[1].id, ingested[1].text);

    portduino_config.sfpp_max_rows = 3;
    TEST_ASSERT_TRUE(sfppHarness(*learner).store().enforceRowCap(root, SFPP_HASH_SIZE)); // one row becomes settled
    portduino_config.sfpp_max_rows = 0;
    // Make the known set differ from the peer's, inside the window, so the listing reaches the
    // collision check rather than being taken as a new missing object.
    SfppStore::RowTime settledTime;
    TEST_ASSERT_TRUE(sfppHarness(*learner).store().timeFromAge(TEST_AGE_S, settledTime));
    sfppHarness(*learner).store().settleHole(root, SFPP_HASH_SIZE, evicted, 0x5EED5EEDULL, SfppStore::SettledReason::Evicted,
                                             settledTime);

    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    std::vector<meshtastic_MeshPacket> listing = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listing.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listing[0]));
    for (const auto &out : drainProviderOne(2000))
        if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
            TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));

    TEST_ASSERT_NOT_NULL(sfppHarness(*learner).ledger().find(root, advertised));
    TEST_ASSERT_NULL(sfppHarness(*learner).ledger().find(root, evicted)); // still only known, not probed
}

// A requester told "not held" strikes that source for the ID at once and, with no other source,
// quarantines the hole instead of waiting out the pull deadline.
void test_not_held_reply_strikes_the_source_at_once()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    constexpr pinsketch::Element kGhost = 0x0BADBEEF;
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, kGhost, PROVIDER_NODE, 0, Time::getMillis()));

    std::vector<meshtastic_MeshPacket> request = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, request.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, decodeSfpp(request[0]).sfpp_message_type);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request[0]));
    std::vector<meshtastic_MeshPacket> reply = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, reply.size());
    TEST_ASSERT_EQUAL(sfppsr::kNotHeldType, decodeSfpp(reply[0]).sfpp_message_type);

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, reply[0]));
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, kGhost));
    TEST_ASSERT_FALSE(
        sfppHarness(*learner).ledger().isDemoted(PROVIDER_NODE, Time::getMillis())); // not a strike against the peer
}

// The scheduled advert goes at its interval even while this archive has a serve backlog queued and
// a pull of its own in flight.
void test_advert_keeps_its_interval_while_serving_and_pulling()
{
    portduino_config.sfpp_enum_interval = 20;
    ingestProvider(4);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 3));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    // The provider's own pull goes first and stays in flight.
    TEST_ASSERT_TRUE(sfppHarness(*provider).ledger().noteHole(root, 0x1234, LEARNER2_NODE, 0, Time::getMillis()));
    myNodeInfo.my_node_num = PROVIDER_NODE;
    provider->runOnce();
    takeSent();
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*provider).pullsInFlight());

    driveToItemRequest(learner, LEARNER_NODE); // three objects now queued at the provider
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*provider).pullsInFlight());

    Time::setTestMillis(Time::getMillis() + 20 * 60 * 1000 + 1000);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    provider->runOnce();
    bool advertised = false;
    for (const auto &p : takeSent())
        advertised = advertised || typeOf(p) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT;
    TEST_ASSERT_TRUE(advertised);
}

// A reply larger than the serve budget pauses for the window to roll over and then completes: the
// requester models the reply budget, so the pause is not a stall and nothing is asked twice.
void test_reply_larger_than_the_budget_completes_across_the_rollover()
{
    portduino_config.sfpp_max_ids_per_frame = 36;
    ingestProvider(36);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(execSql(dirB, "delete from channel_messages;"));
    // The scheduled advert spends one frame of the window; measure the reply in a clean one.
    takeSent();
    runProviderOnce();
    takeSent();
    Time::setTestMillis(Time::getMillis() + kServeWindowMs);
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    const size_t perFrame = sfppwire::maxShortIdsPerFrame(sfppWireLimits());
    for (size_t i = 0; i < perFrame; i++)
        TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, shortIdFor(ingested[i].id, ingested[i].text),
                                                                 PROVIDER_NODE, 0, Time::getMillis()));

    std::vector<meshtastic_MeshPacket> request = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, request.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request[0]));

    uint32_t frames = 0;
    uint32_t reasks = 0;
    for (uint32_t tick = 0; tick < 20 * 60 / 2 && frames < perFrame; tick++) {
        for (const auto &out : drainProviderOne(2000))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME) {
                TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
                frames++;
            }
        for (const auto &p : stepPuller(learner, LEARNER_NODE, 0))
            if (typeOf(p) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST)
                reasks++;
    }
    TEST_ASSERT_EQUAL_UINT32(perFrame, frames);
    TEST_ASSERT_EQUAL_UINT32(0, reasks);
    TEST_ASSERT_EQUAL_UINT32(perFrame, readStore(dirB).count);
}

// One lost frame in the middle of a reply is noticed within two pacer slots plus airtime slack.
void test_lost_frame_is_reasked_within_two_pacer_slots()
{
    ingestProvider(4);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 4));
    driveToItemRequest(learner, LEARNER_NODE);

    // The first frame arrives; the second is lost on air; the server has nothing more queued for us.
    bool delivered = false;
    for (int i = 0; i < 4; i++)
        for (const auto &out : drainProviderOne(2000))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME && !delivered) {
                TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
                delivered = true;
            }
    TEST_ASSERT_TRUE(delivered);
    TEST_ASSERT_TRUE(sfppHarness(*learner).pullDeadline(0) <= Time::getMillis() + 2 * 2000 + 10000);
}

// An older archive still answers with the REQUEST_DONE placeholder; the requester reads it as not-held.
void test_legacy_request_done_is_still_read_as_not_held()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    constexpr pinsketch::Element kGhost = 0x0BADF00D;
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, kGhost, PROVIDER_NODE, 0, Time::getMillis()));

    std::vector<meshtastic_MeshPacket> request = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, request.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request[0]));

    // Rewrite the reply as the old placeholder would have sent it.
    std::vector<meshtastic_MeshPacket> reply = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, reply.size());
    meshtastic_StoreForwardPlusPlus legacy = decodeSfpp(reply[0]);
    legacy.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_REQUEST_DONE;
    reply[0].decoded.payload.size = pb_encode_to_bytes(reply[0].decoded.payload.bytes, sizeof(reply[0].decoded.payload.bytes),
                                                       &meshtastic_StoreForwardPlusPlus_msg, &legacy);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, reply[0]));
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, kGhost));
}

// A request for an ID whose only row is a content-less verified hole reads its zero-length blob safely
// and serves no frame; the requester is told the ID is not held.
void test_request_for_a_verified_hole_reads_an_empty_blob_safely()
{
    ingestProvider(1);
    uint8_t hash[SFPP_HASH_SIZE];
    for (size_t i = 0; i < sizeof(hash); i++)
        hash[i] = (uint8_t)(0x40 + i);
    const uint32_t shortId = sfppsr::shortId(hash, sizeof(hash));
    TEST_ASSERT_TRUE(insertCanonRow(dirA, 0x4242, hash, 0, hash, shortId)); // empty ciphertext
    TEST_ASSERT_TRUE(execBound(dirA, "update channel_messages set auth_state=2 where packet_id=?;", 0x4242));

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, itemRequestTo(LEARNER_NODE, PROVIDER_NODE, shortId)));
    std::vector<meshtastic_MeshPacket> sent = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, sent.size());
    TEST_ASSERT_EQUAL(sfppsr::kNotHeldType, typeOf(sent[0]));
}

// A peer whose listing is a strict subset of our window is simply behind us: no collision probe, no
// re-fetch of objects we hold, and no strike against it.
void test_subset_peer_listing_is_not_a_collision()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    ingestOn(learner, LEARNER_NODE, 0x61000003, "learner extra"); // the learner holds one more
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, runProviderOnce()));
    std::vector<meshtastic_MeshPacket> listing = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listing.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, typeOf(listing[0]));
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listing[0]));
    std::vector<meshtastic_MeshPacket> provides = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, provides.size());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, provides[0]));

    TEST_ASSERT_EQUAL_UINT(0, stepPullerTicks(learner, LEARNER_NODE, 3).size());
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).ledger().size());
    TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().isDemoted(PROVIDER_NODE, Time::getMillis()));
}

// A peer that lists fewer unique IDs is not simply behind when it carries a second object behind a
// shared short ID: its object count matches, so the shared ID is still probed.
void test_subset_peer_with_a_hidden_object_is_probed()
{
    ingestProvider(1);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    const pinsketch::Element shared = shortIdFor(ingested[0].id, ingested[0].text);

    ingestOn(learner, LEARNER_NODE, 0x61000004, "learner extra"); // the learner advertises two IDs
    TEST_ASSERT_TRUE(insertExtraRow(dirA, shared));               // the peer hides a second object

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, runProviderOnce()));
    std::vector<meshtastic_MeshPacket> listing = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listing.size());
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listing[0]));
    for (const auto &out : drainProviderOne(2000))
        if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
            TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));

    TEST_ASSERT_NOT_NULL(sfppHarness(*learner).ledger().find(root, shared));
}

// Adds fabricated canonical rows under the store's root, so a listing can be made huge without
// ingesting thousands of real texts.
void insertBulkRows(const std::string &dir, uint32_t count, uint32_t firstId)
{
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dir, root));
    sqlite3 *db = nullptr;
    TEST_ASSERT_TRUE(openDb(dir, &db));
    sqlite3_stmt *stmt = nullptr;
    TEST_ASSERT_EQUAL(
        SQLITE_OK, sqlite3_prepare_v2(db,
                                      "insert into channel_messages (destination, sender, packet_id, root_hash, encrypted_bytes, "
                                      "message_hash, rx_time, short_id, checksum, time_basis, boot_id, age_margin) "
                                      "values (?,?,?,?,?,?,?,?,?,0,0,0);",
                                      -1, &stmt, nullptr));
    const uint8_t cipher[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    for (uint32_t i = 0; i < count; i++) {
        uint8_t hash[SFPP_HASH_SIZE] = {0};
        hash[0] = (uint8_t)kBucket;
        hash[1] = (uint8_t)(i >> 8);
        hash[2] = (uint8_t)i;
        hash[3] = (uint8_t)(firstId >> 16);
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)NODENUM_BROADCAST);
        sqlite3_bind_int64(stmt, 2, (sqlite3_int64)SENDER_NODE);
        sqlite3_bind_int64(stmt, 3, (sqlite3_int64)(firstId + i));
        sqlite3_bind_blob(stmt, 4, root, SFPP_HASH_SIZE, SQLITE_STATIC);
        sqlite3_bind_blob(stmt, 5, cipher, sizeof(cipher), SQLITE_STATIC);
        sqlite3_bind_blob(stmt, 6, hash, SFPP_HASH_SIZE, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 7, (sqlite3_int64)agedNow());
        sqlite3_bind_int64(stmt, 8, (sqlite3_int64)(0x20000000u + firstId + i));
        sqlite3_bind_int64(stmt, 9, (sqlite3_int64)sfppsr::checksumContribution(hash, SFPP_HASH_SIZE));
        TEST_ASSERT_EQUAL(SQLITE_DONE, sqlite3_step(stmt));
        sqlite3_reset(stmt);
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
}

meshtastic_MeshPacket listingRequestTo(NodeNum from, NodeNum to)
{
    meshtastic_StoreForwardPlusPlus req;
    TEST_ASSERT_TRUE(sfppsr::buildEnumRequest(req));
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = from;
    p.to = to;
    p.channel = 0;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_StoreForwardPlusPlus_msg, &req);
    return p;
}

void requestItemsFrom(NodeNum peer, const std::vector<pinsketch::Element> &ids)
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildItemRequest(ids, msg));
    meshtastic_MeshPacket req = meshtastic_MeshPacket_init_zero;
    req.from = peer;
    req.to = PROVIDER_NODE;
    req.channel = 0;
    req.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    req.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    req.decoded.payload.size = pb_encode_to_bytes(req.decoded.payload.bytes, sizeof(req.decoded.payload.bytes),
                                                  &meshtastic_StoreForwardPlusPlus_msg, &msg);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    TEST_ASSERT_TRUE(provider->handleReceivedProtobuf(req, &msg));
}

// A legal request whose drain outlasts the requester TTL still completes: each sent frame refreshes
// the requester, so the queue is not erased mid-flight.
void test_long_drain_outlives_the_requester_ttl()
{
    portduino_config.sfpp_enum_drain_ms = 20000;
    ingestProvider(100);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    TEST_ASSERT_EQUAL_UINT(100, ids.size());
    const size_t perFrame = sfppwire::maxShortIdsPerFrame(sfppWireLimits());
    for (size_t begin = 0; begin < ids.size(); begin += perFrame) {
        const size_t end = std::min(begin + perFrame, ids.size());
        requestItemsFrom(LEARNER_NODE, std::vector<pinsketch::Element>(ids.begin() + begin, ids.begin() + end));
    }

    const uint32_t start = Time::getMillis();
    uint32_t afterTtl = 0;
    for (uint32_t tick = 0; tick < 95; tick++)
        for (const auto &out : drainProviderOne(20000))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME &&
                Time::getMillis() - start > kEnumRequesterTtlMs)
                afterTtl++;
    TEST_ASSERT_GREATER_THAN_UINT32(0, afterTtl);
}

// A window too large for one listing request is answered with an explicit refusal, not silence.
void test_listing_over_255_pages_is_signalled()
{
    portduino_config.sfpp_max_ids_per_frame = 4;
    ingestProvider(1);
    insertBulkRows(dirA, 1024, 0x500000); // 1025 rows is 257 pages of four
    takeSent();
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listingRequestTo(LEARNER_NODE, PROVIDER_NODE)));
    std::vector<meshtastic_MeshPacket> sent = takeSent();
    TEST_ASSERT_EQUAL_UINT(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_LISTING_TOO_LARGE, typeOf(sent[0]));
    TEST_ASSERT_EQUAL_UINT32(LEARNER_NODE, sent[0].to);
    TEST_ASSERT_EQUAL_UINT32(0, decodeSfpp(sent[0]).sr_short_ids_count);
}

// A listing that would overflow the per-requester queue is signalled, not cut at the cap.
void test_listing_that_overflows_the_queue_is_signalled()
{
    portduino_config.sfpp_max_ids_per_frame = 4;
    ingestProvider(2);
    insertBulkRows(dirA, 1018, 0x600000); // 1020 rows is 255 pages of four
    requestItemsFrom(LEARNER_NODE, {shortIdFor(ingested[0].id, ingested[0].text), shortIdFor(ingested[1].id, ingested[1].text)});
    takeSent();
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listingRequestTo(LEARNER_NODE, PROVIDER_NODE)));
    std::vector<meshtastic_MeshPacket> sent = takeSent();
    TEST_ASSERT_EQUAL_UINT(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_LISTING_TOO_LARGE, typeOf(sent[0]));
    for (uint32_t tick = 0; tick < 8; tick++)
        for (const auto &out : drainProviderOne(2000))
            TEST_ASSERT_NOT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE, typeOf(out));
}

// The refusal releases the listing pull without charging the source a lost frame.
void test_listing_too_large_releases_the_listing_pull()
{
    ingestProvider(1);
    portduino_config.sfpp_db_path = dirB + "/";
    learner = new TestSfppModule(); // blank: a full-window advert sends it to the listing fallback

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, runProviderOnce()));
    std::vector<meshtastic_MeshPacket> request = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, request.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, decodeSfpp(request[0]).sfpp_message_type);
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight());

    meshtastic_StoreForwardPlusPlus refusal = meshtastic_StoreForwardPlusPlus_init_default;
    refusal.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_LISTING_TOO_LARGE;
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = PROVIDER_NODE;
    mp.to = LEARNER_NODE;
    mp.channel = 0;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    mp.decoded.payload.size = pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes),
                                                 &meshtastic_StoreForwardPlusPlus_msg, &refusal);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, mp));

    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());
    TEST_ASSERT_FALSE(sfppHarness(*learner).ledger().isDemoted(PROVIDER_NODE, Time::getMillis()));
}

// A client REQUEST_DONE carries request_id but no set-reconciliation scope, so it is not the
// legacy refusal and must not release a waiting listing.
void test_client_request_done_is_not_a_legacy_refusal()
{
    ingestProvider(1);
    portduino_config.sfpp_db_path = dirB + "/";
    learner = new TestSfppModule();

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, runProviderOnce()));
    std::vector<meshtastic_MeshPacket> request = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, request.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, decodeSfpp(request[0]).sfpp_message_type);
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight());

    meshtastic_StoreForwardPlusPlus done = meshtastic_StoreForwardPlusPlus_init_default;
    done.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_REQUEST_DONE;
    done.request_id = 1;
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = PROVIDER_NODE;
    mp.to = LEARNER_NODE;
    mp.channel = 0;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    mp.decoded.payload.size = pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes),
                                                 &meshtastic_StoreForwardPlusPlus_msg, &done);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, mp));
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight());
}

// Listen presents a recovered text to the phone, stores nothing and answers nothing.
void test_listen_mode_delivers_without_storing()
{
    ingestProvider(1);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    const pinsketch::Element id = shortIdFor(ingested[0].id, ingested[0].text);

    portduino_config.sfpp_mode = sfppmode::Mode::Archive;
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, itemRequestTo(LEARNER_NODE, PROVIDER_NODE, id)));
    std::vector<meshtastic_MeshPacket> frames = drainProviderOne(2000);
    TEST_ASSERT_FALSE(frames.empty());

    drainPhoneQueue();
    portduino_config.sfpp_mode = sfppmode::Mode::Listen;
    for (const auto &frame : frames)
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, frame));

    TEST_ASSERT_EQUAL_UINT(0, countRows(dirB, ingested[0].id));
    const std::vector<meshtastic_MeshPacket> phone = drainPhoneQueue();
    TEST_ASSERT_EQUAL_UINT(1, phone.size());
    TEST_ASSERT_EQUAL(meshtastic_PortNum_TEXT_MESSAGE_APP, phone[0].decoded.portnum);
    TEST_ASSERT_TRUE(phone[0].has_recovered);
}

// Collect stores what it hears but never advertises, pulls or serves.
void test_collect_mode_stores_and_stays_silent()
{
    ingestProvider(1);
    buildLearnerFromCopy();

    portduino_config.sfpp_mode = sfppmode::Mode::Archive;
    const meshtastic_MeshPacket advert = runProviderOnce();

    portduino_config.sfpp_mode = sfppmode::Mode::Collect;
    ingestOn(learner, LEARNER_NODE, BASE_ID + 100, "collect keeps");
    TEST_ASSERT_EQUAL_UINT(1, countRows(dirB, BASE_ID + 100));

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advert));
    TEST_ASSERT_EQUAL_UINT(0, stepPuller(learner, LEARNER_NODE).size());
}

// The same listing request twice queues one listing, not two: the pages already queued for this
// requester and window answer the repeat.
void test_repeat_listing_request_queues_one_listing()
{
    portduino_config.sfpp_max_ids_per_frame = 4;
    portduino_config.sfpp_enum_drain_ms = 100;
    ingestProvider(12);
    const meshtastic_MeshPacket request = listingRequestTo(LEARNER_NODE, PROVIDER_NODE);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request));
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, request));

    uint32_t pages = 0;
    std::vector<pinsketch::Element> listed;
    for (uint32_t tick = 0; tick < 10; tick++)
        for (const auto &out : drainProviderOne(100))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE) {
                const meshtastic_StoreForwardPlusPlus msg = decodeSfpp(out);
                pages++;
                listed.insert(listed.end(), msg.sr_short_ids, msg.sr_short_ids + msg.sr_short_ids_count);
            }
    TEST_ASSERT_EQUAL_UINT32(3, pages);
    TEST_ASSERT_EQUAL_UINT(12, listed.size());
}

// An advert flood is limited to its lane inside the one budget: at most one a minute on average.
void test_advert_flood_is_rate_limited()
{
    constexpr uint32_t kExpectedAdvertCap = 10;
    ingestProvider(2);
    uint32_t adverts = 0;
    for (uint32_t i = 0; i < kExpectedAdvertCap + 5; i++) {
        myNodeInfo.my_node_num = PROVIDER_NODE;
        sfppHarness(*provider).advertNow(); // every tick wants an advert; the budget is what limits it
        provider->runOnce();
        for (const auto &p : takeSent())
            if (typeOf(p) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT)
                adverts++;
    }
    TEST_ASSERT_EQUAL_UINT32(kExpectedAdvertCap, adverts);
}

// An advert is a non-frame send and spends the same window as served frames.
void test_advert_spends_the_serving_budget()
{
    ingestProvider(8);
    const size_t before = sfppHarness(*provider).serveWindowUsed();
    takeSent();
    runProviderOnce(); // one scheduled advert
    takeSent();
    TEST_ASSERT_EQUAL_UINT(before + 1, sfppHarness(*provider).serveWindowUsed());
}

// The advert lane is a reservation, not only a cap: replies can spend at most the window minus the
// adverts' reserve, so a full reply backlog cannot keep an advert off the air.
void test_advert_lane_is_reserved_under_a_full_reply_backlog()
{
    portduino_config.sfpp_enum_drain_ms = 100;
    ingestProvider(kServeWindowFrames + 5);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    TEST_ASSERT_EQUAL_UINT(kServeWindowFrames + 5, ids.size());
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    takeSent();
    runProviderOnce(); // the scheduled advert is out of the way
    takeSent();
    for (pinsketch::Element id : ids)
        requestOneItemFrom(LEARNER_NODE, root, id);
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());

    uint32_t replies = 0;
    for (uint32_t tick = 0; tick < 40; tick++)
        for (const auto &out : drainProviderOne(100))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME)
                replies++;
    TEST_ASSERT_EQUAL_UINT32(kServeReplyFrames, replies); // the rest waits for the next window
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(kServeWindowFrames, sfppHarness(*provider).serveWindowUsed());

    // The advert interval has passed and the reply backlog is still queued: the reserve still sends.
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    sfppHarness(*provider).advertNow();
    provider->runOnce();
    bool advertised = false;
    for (const auto &p : takeSent())
        advertised = advertised || typeOf(p) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT;
    TEST_ASSERT_TRUE(advertised);
}

// The per-requester share is spent for the whole window: a queue that empties and asks again does
// not get a second share while another requester is still active.
void test_fair_share_survives_a_second_burst()
{
    portduino_config.sfpp_enum_drain_ms = 100;
    ingestProvider(40);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    TEST_ASSERT_EQUAL_UINT(40, ids.size());
    takeSent();
    runProviderOnce(); // the first scheduled advert, outside the window this test measures
    takeSent();
    Time::setTestMillis(Time::getMillis() + kServeWindowMs);

    requestItemsFrom(LEARNER_NODE, std::vector<pinsketch::Element>(ids.begin(), ids.begin() + 15));
    uint32_t sentToA = 0;
    for (uint32_t tick = 0; tick < 20 && sentToA < 15; tick++)
        for (const auto &out : drainProviderOne(100))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME && out.to == LEARNER_NODE)
                sentToA++;
    TEST_ASSERT_EQUAL_UINT32(15, sentToA);

    requestItemsFrom(LEARNER2_NODE, std::vector<pinsketch::Element>(ids.begin() + 15, ids.end()));
    requestItemsFrom(LEARNER_NODE, {ids[15]}); // a second burst inside the same window

    uint32_t sameWindow = 0;
    for (uint32_t tick = 0; tick < 60; tick++)
        for (const auto &out : drainProviderOne(100))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME && out.to == LEARNER_NODE)
                sameWindow++;
    TEST_ASSERT_EQUAL_UINT32(0, sameWindow); // the share it spent is not renewed inside the window

    // The second burst is deferred to the next window, not silently refused.
    Time::setTestMillis(Time::getMillis() + kServeWindowMs);
    uint32_t nextWindow = 0;
    for (uint32_t tick = 0; tick < 60; tick++)
        for (const auto &out : drainProviderOne(100))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME && out.to == LEARNER_NODE)
                nextWindow++;
    TEST_ASSERT_GREATER_THAN_UINT32(0, nextWindow);
}

// The drain trace: two requesters, a listing, a serve-once refusal and retry, with the advert lane
// already spent. Pins each send's type, requester, ID, lane and port, the queue lengths after every
// tick and the declared per-requester interval at each point.
void test_drain_trace_pins_order_lanes_and_interval()
{
    portduino_config.sfpp_enum_interval = 24 * 60; // no scheduled advert inside the trace
    portduino_config.sfpp_serve_cooldown_s = 900;
    portduino_config.sfpp_enum_drain_ms = 2000;
    ingestProvider(8);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    TEST_ASSERT_EQUAL_UINT(8, ids.size());

    // Spend the advert lane: ten adverts, then only the reserved reply share can go on air.
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, typeOf(runProviderOnce()));
    takeSent();
    for (uint32_t i = 1; i < kAdvertLaneFrames; i++) {
        Time::setTestMillis(Time::getMillis() + 1000);
        sfppHarness(*provider).advertNow();
        testRouter->sent.clear();
        provider->runOnce();
        std::vector<meshtastic_MeshPacket> sent = takeSent();
        TEST_ASSERT_EQUAL_UINT(1, sent.size());
        TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, typeOf(sent[0]));
    }
    TEST_ASSERT_EQUAL_UINT(kAdvertLaneFrames, sfppHarness(*provider).serveWindowUsed());

    // A has four item frames and one listing; B has two item frames. The request serves its IDs in
    // sorted order, so derive the expected sequence from a sorted copy.
    std::vector<pinsketch::Element> sorted = ids;
    std::sort(sorted.begin(), sorted.end());
    const std::vector<pinsketch::Element> aIds(sorted.begin(), sorted.begin() + 4);
    const std::vector<pinsketch::Element> bIds(sorted.begin() + 4, sorted.begin() + 6);
    requestItemsFrom(LEARNER_NODE, aIds);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listingRequestTo(LEARNER_NODE, PROVIDER_NODE)));
    requestItemsFrom(LEARNER2_NODE, bIds);
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());

    struct Sent {
        const char *type;
        NodeNum requester;
        pinsketch::Element id;
        SfppSendLane lane;
        meshtastic_PortNum port;
    };
    std::vector<Sent> trace;
    std::vector<uint32_t> intervals;
    std::vector<std::pair<size_t, size_t>> lengths;

    auto sameFrame = [](const auto &x, const auto &y) {
        return x.requester == y.requester && x.to == y.to && x.type == y.type && x.id == y.id && x.port == y.port &&
               x.lane == y.lane && x.windowS == y.windowS;
    };
    auto tick = [&](const char *type, NodeNum requester, pinsketch::Element id, SfppSendLane lane, meshtastic_PortNum port,
                    size_t aLen, size_t bLen) {
        const auto before = sfppHarness(*provider).queuedFrames();
        size_t active = 0;
        for (NodeNum peer : {LEARNER_NODE, LEARNER2_NODE})
            if (sfppHarness(*provider).queueLength(peer) > 0)
                active++;
        intervals.push_back(sfppHarness(*provider).perRequesterIntervalMs());
        TEST_ASSERT_EQUAL_UINT32(2000 * (active + 1), intervals.back());

        Time::setTestMillis(Time::getMillis() + 2000);
        sfppHarness(*provider).advertNow(); // the spent advert lane must refuse this tick's advert
        testRouter->sent.clear();
        provider->runOnce();
        const std::vector<meshtastic_MeshPacket> sent = takeSent();
        const auto after = sfppHarness(*provider).queuedFrames();

        std::vector<meshtastic_MeshPacket> frames;
        for (const auto &p : sent)
            if (typeOf(p) != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT)
                frames.push_back(p);
        TEST_ASSERT_EQUAL_UINT(sent.size(), frames.size());
        TEST_ASSERT_EQUAL_UINT(1, frames.size());
        TEST_ASSERT_EQUAL_UINT(before.size(), after.size() + 1);

        const SfppTestProbe::QueuedFrame *removed = nullptr;
        for (const auto &candidate : before) {
            size_t was = 0;
            size_t now = 0;
            for (const auto &entry : before)
                if (sameFrame(entry, candidate))
                    was++;
            for (const auto &entry : after)
                if (sameFrame(entry, candidate))
                    now++;
            if (was > now) {
                removed = &candidate;
                break;
            }
        }
        TEST_ASSERT_NOT_NULL(removed);
        TEST_ASSERT_TRUE(removed->type == type);
        TEST_ASSERT_EQUAL_UINT32(requester, removed->requester);
        TEST_ASSERT_EQUAL_UINT32(id, removed->id);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(lane), static_cast<int>(removed->lane));
        TEST_ASSERT_EQUAL_INT(static_cast<int>(port), static_cast<int>(removed->port));

        const meshtastic_StoreForwardPlusPlus frame = decodeSfpp(frames[0]);
        const meshtastic_StoreForwardPlusPlus_SFPP_message_type expectedType =
            strcmp(type, "enum_prov") == 0 ? meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE
                                           : meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME;
        TEST_ASSERT_EQUAL(expectedType, frame.sfpp_message_type);
        TEST_ASSERT_EQUAL_UINT32(removed->to, frames[0].to);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(port), static_cast<int>(frames[0].decoded.portnum));

        trace.push_back({type, requester, id, lane, port});
        lengths.push_back({sfppHarness(*provider).queueLength(LEARNER_NODE), sfppHarness(*provider).queueLength(LEARNER2_NODE)});
        TEST_ASSERT_EQUAL_UINT(aLen, lengths.back().first);
        TEST_ASSERT_EQUAL_UINT(bLen, lengths.back().second);
    };

    tick("item_frame", LEARNER_NODE, aIds[0], SfppSendLane::Reply, meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP, 4, 2);
    tick("item_frame", LEARNER2_NODE, bIds[0], SfppSendLane::Reply, meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP, 4, 1);
    tick("item_frame", LEARNER_NODE, aIds[1], SfppSendLane::Reply, meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP, 3, 1);
    tick("item_frame", LEARNER2_NODE, bIds[1], SfppSendLane::Reply, meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP, 3, 0);
    tick("item_frame", LEARNER_NODE, aIds[2], SfppSendLane::Reply, meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP, 2, 0);
    tick("item_frame", LEARNER_NODE, aIds[3], SfppSendLane::Reply, meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP, 1, 0);
    tick("enum_prov", LEARNER_NODE, 0, SfppSendLane::Reply, meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP, 0, 0);

    // A second requester asking an object already served to another is refused once; its second ask
    // consumes that one refusal and is served.
    requestItemsFrom(LEARNER2_NODE, {aIds[0]});
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*provider).queueLength(LEARNER2_NODE));
    requestItemsFrom(LEARNER2_NODE, {aIds[0]});
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*provider).queueLength(LEARNER2_NODE));
    tick("item_frame", LEARNER2_NODE, aIds[0], SfppSendLane::Reply, meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP, 0, 0);

    const uint32_t expectedIntervals[] = {6000, 6000, 6000, 6000, 4000, 4000, 4000, 4000};
    TEST_ASSERT_EQUAL_UINT(sizeof(expectedIntervals) / sizeof(expectedIntervals[0]), intervals.size());
    for (size_t i = 0; i < intervals.size(); i++)
        TEST_ASSERT_EQUAL_UINT32(expectedIntervals[i], intervals[i]);
    TEST_ASSERT_EQUAL_UINT(8, trace.size());
}

// The pull trace for a three-object difference listed over two pages, one of which the source can
// no longer serve. Pins the request kinds, deadlines, pull end and ledger outcome.
void test_pull_trace_pages_not_held_and_deadlines()
{
    ingestProvider(3);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 3));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    const pinsketch::Element deletedShort = shortIdFor(ingested[1].id, ingested[1].text);

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, runProviderOnce()));

    std::vector<meshtastic_MeshPacket> listing = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listing.size());
    const meshtastic_StoreForwardPlusPlus listingMsg = decodeSfpp(listing[0]);
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, listingMsg.sfpp_message_type);
    TEST_ASSERT_EQUAL_UINT32(PROVIDER_NODE, listingMsg.encapsulated_to);
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight());
    TEST_ASSERT_EQUAL_UINT32(Time::getMillis() + 2 * (1 + 1) * 2000 + 30000, sfppHarness(*learner).pullDeadline(0));
    const sfppledger::Hole *listingHole = sfppHarness(*learner).ledger().find(root, kListingHole);
    TEST_ASSERT_NOT_NULL(listingHole);
    TEST_ASSERT_EQUAL_UINT(1, listingHole->attempts);

    // Two scripted pages of this peer's listing; the first page alone must not launch a request.
    std::vector<pinsketch::Element> ids = {shortIdFor(ingested[0].id, ingested[0].text),
                                           shortIdFor(ingested[1].id, ingested[1].text),
                                           shortIdFor(ingested[2].id, ingested[2].text)};
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, buildWholeWindowListingPage(root, ids, 0, 2, 0, 2)));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, buildWholeWindowListingPage(root, ids, 2, 1, 1, 2)));

    // The completed listing ends the listing pull and asks for all three objects in one frame.
    std::vector<meshtastic_MeshPacket> items = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, items.size());
    const meshtastic_StoreForwardPlusPlus itemMsg = decodeSfpp(items[0]);
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, itemMsg.sfpp_message_type);
    TEST_ASSERT_EQUAL_UINT32(3, itemMsg.sr_short_ids_count);
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight());
    TEST_ASSERT_EQUAL_UINT32(Time::getMillis() + 2 * (3 * 2 + 1) * 2000 + 30000, sfppHarness(*learner).pullDeadline(0));
    TEST_ASSERT_EQUAL_UINT(3, sfppHarness(*learner).ledger().size());
    TEST_ASSERT_NULL(sfppHarness(*learner).ledger().find(root, kListingHole));

    // The provider loses one object after listing: it answers that ID as not-held.
    TEST_ASSERT_TRUE(deleteIngested(dirA, 2));
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, items[0]));
    std::vector<meshtastic_MeshPacket> replies = drainProviderOne(2000);
    TEST_ASSERT_EQUAL_UINT(1, replies.size());
    TEST_ASSERT_EQUAL(sfppsr::kNotHeldType, typeOf(replies.front()));
    const meshtastic_StoreForwardPlusPlus notHeld = decodeSfpp(replies.front());
    TEST_ASSERT_EQUAL_UINT32(1, notHeld.sr_short_ids_count);
    TEST_ASSERT_EQUAL_UINT32(deletedShort, notHeld.sr_short_ids[0]);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, replies.front()));
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight()); // two objects still awaited
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, deletedShort));

    // The two surviving objects arrive; the pull ends on the last and leaves only the quarantine.
    uint32_t frames = 0;
    for (uint32_t i = 0; i < 40 && sfppHarness(*learner).pullsInFlight() > 0; i++)
        for (const auto &out : drainProviderOne(2000))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME) {
                TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
                frames++;
            }
    TEST_ASSERT_EQUAL_UINT(2, frames);
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).ledger().size());
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().quarantined(root, deletedShort));
    assertConverged();
}

// The probe trace for a genuine short-ID collision: the listings agree, the checksum does not, so
// the shared IDs are requested once and the far object resolves the probe.
void test_probe_trace_finishes_with_the_collided_object()
{
    ingestProvider(1);
    CollisionCandidate held;
    CollisionCandidate missingObject;
    makeCandidate(kCollisionACipher, kCollisionAId, held);
    makeCandidate(kCollisionBCipher, kCollisionBId, missingObject);
    TEST_ASSERT_TRUE(insertCandidateRow(dirA, held));
    TEST_ASSERT_TRUE(insertCandidateRow(dirA, missingObject));
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteObject(dirB, missingObject.hash));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, runProviderOnce()));
    std::vector<meshtastic_MeshPacket> listing = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, listing.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST, decodeSfpp(listing[0]).sfpp_message_type);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, listing[0]));

    std::vector<meshtastic_MeshPacket> pages;
    for (uint32_t i = 0; i < 8 && pages.empty(); i++)
        for (const auto &out : drainProviderOne(2000))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE)
                pages.push_back(out);
    TEST_ASSERT_EQUAL_UINT(1, pages.size());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, pages[0]));

    // Every listed short ID is held, but the checksum differs: the shared IDs are probed.
    std::vector<meshtastic_MeshPacket> probe = stepPuller(learner, LEARNER_NODE);
    TEST_ASSERT_EQUAL_UINT(1, probe.size());
    const meshtastic_StoreForwardPlusPlus probeMsg = decodeSfpp(probe[0]);
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST, probeMsg.sfpp_message_type);
    TEST_ASSERT_TRUE(probeMsg.sr_short_ids_count >= 1);
    bool probesShared = false;
    for (uint32_t i = 0; i < probeMsg.sr_short_ids_count; i++)
        probesShared = probesShared || probeMsg.sr_short_ids[i] == held.shortId;
    TEST_ASSERT_TRUE(probesShared);
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).pullsInFlight());
    const sfppledger::Hole *hole = sfppHarness(*learner).ledger().find(root, held.shortId);
    TEST_ASSERT_NOT_NULL(hole);
    TEST_ASSERT_EQUAL(sfppledger::HoleState::InFlight, hole->state);

    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, probe[0]));
    uint32_t frames = 0;
    for (uint32_t i = 0; i < 40 && sfppHarness(*learner).pullsInFlight() > 0; i++)
        for (const auto &out : drainProviderOne(2000))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME) {
                TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, out));
                frames++;
            }
    TEST_ASSERT_GREATER_THAN_UINT32(0, frames);
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());
    TEST_ASSERT_NULL(sfppHarness(*learner).ledger().find(root, held.shortId));
    TEST_ASSERT_EQUAL_UINT(1, countRows(dirB, missingObject.id));
    assertConverged();
}

// The runOnce trace: with a serve backlog, a due hole and a forced advert, serving drains one frame
// before the advert, the shared pacer makes the pull wait for the backlog, and each tick's wake
// follows the queue, the in-flight pull and the advert deadline.
void test_scheduler_trace_orders_ticks_and_sets_the_wake()
{
    portduino_config.sfpp_enum_interval = 1; // a 60 s advert interval
    portduino_config.sfpp_enum_drain_ms = 2000;
    ingestProvider(6);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 2));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    driveToItemRequest(learner, LEARNER_NODE); // two item frames queued at the provider

    // The provider owes a second peer an object, so a pull is due but shares the serve pacer.
    TEST_ASSERT_TRUE(sfppHarness(*provider).ledger().noteHole(root, 0x4321, LEARNER2_NODE, 0, Time::getMillis()));

    enum class Kind { Drain, Pull, Advert };
    struct Tick {
        int32_t wake;
        std::vector<Kind> kinds;
    };
    std::vector<Tick> trace;
    for (uint32_t i = 0; i < 100; i++) {
        if (i == 0)
            sfppHarness(*provider).advertNow(); // the advert is due on the first tick
        Time::setTestMillis(Time::getMillis() + 1000);
        myNodeInfo.my_node_num = PROVIDER_NODE;
        testRouter->sent.clear();
        Tick tick{provider->runOnce(), {}};
        for (const auto &p : takeSent()) {
            switch (typeOf(p)) {
            case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME:
            case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE:
            case meshtastic_StoreForwardPlusPlus_SFPP_message_type_REQUEST_DONE:
                tick.kinds.push_back(Kind::Drain);
                break;
            case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST:
            case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST:
                tick.kinds.push_back(Kind::Pull);
                break;
            case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT:
                tick.kinds.push_back(Kind::Advert);
                break;
            default:
                break;
            }
        }
        trace.push_back(tick);
    }

    TEST_ASSERT_EQUAL_UINT(100, trace.size());
    uint32_t drains = 0;
    uint32_t pulls = 0;
    uint32_t adverts = 0;
    size_t lastDrain = 0;
    size_t firstPull = trace.size();
    for (size_t i = 0; i < trace.size(); i++) {
        uint32_t drainsThisTick = 0;
        uint32_t pullsThisTick = 0;
        uint32_t advertsThisTick = 0;
        for (Kind kind : trace[i].kinds) {
            drainsThisTick += kind == Kind::Drain;
            pullsThisTick += kind == Kind::Pull;
            advertsThisTick += kind == Kind::Advert;
        }
        TEST_ASSERT_LESS_OR_EQUAL_UINT32(1, drainsThisTick); // one serve frame per tick
        TEST_ASSERT_LESS_OR_EQUAL_UINT32(1, pullsThisTick);  // one request per tick
        TEST_ASSERT_LESS_OR_EQUAL_UINT32(1, advertsThisTick);
        TEST_ASSERT_FALSE(drainsThisTick > 0 && pullsThisTick > 0); // serving and pulling share the pacer
        if (advertsThisTick > 0)
            TEST_ASSERT_EQUAL(Kind::Advert, trace[i].kinds.back()); // serving precedes the advert
        drains += drainsThisTick;
        pulls += pullsThisTick;
        adverts += advertsThisTick;
        if (drainsThisTick > 0)
            lastDrain = i;
        if (pullsThisTick > 0 && firstPull == trace.size())
            firstPull = i;
        TEST_ASSERT_GREATER_OR_EQUAL_INT32(100, trace[i].wake);
    }

    TEST_ASSERT_EQUAL_UINT(2, drains); // the two queued item frames
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(1, pulls);
    TEST_ASSERT_EQUAL_UINT(2, adverts);      // the forced one and the 60 s one
    TEST_ASSERT_TRUE(lastDrain < firstPull); // the pull waits for the backlog
    TEST_ASSERT_EQUAL_UINT(2, trace[0].kinds.size());
    TEST_ASSERT_EQUAL(Kind::Drain, trace[0].kinds[0]);
    TEST_ASSERT_EQUAL(Kind::Advert, trace[0].kinds[1]);
    TEST_ASSERT_EQUAL_INT32(2000, trace[0].wake);
    TEST_ASSERT_EQUAL_UINT(0, trace[1].kinds.size()); // the pacer is still cooling
    TEST_ASSERT_EQUAL_INT32(2000, trace[1].wake);
    TEST_ASSERT_EQUAL(Kind::Drain, trace[2].kinds[0]);
    TEST_ASSERT_EQUAL_INT32(2000, trace[2].wake);
    TEST_ASSERT_EQUAL_UINT(0, trace[3].kinds.size());
    TEST_ASSERT_EQUAL_INT32(2000, trace[3].wake); // the hole is due but the pacer is not free
    TEST_ASSERT_EQUAL(Kind::Pull, trace[4].kinds[0]);
    TEST_ASSERT_EQUAL_INT32(5000, trace[4].wake); // the pull is in flight now

    // A tick with no queue, pull or hole wakes for the advert interval alone; maintenance is not due.
    // The hole noted above is persisted now, so drop it before the restart: otherwise the fresh
    // archive restores it, sends a pull and wakes for that instead of the advert interval.
    TEST_ASSERT_TRUE(execSql(dirA, "delete from holes; delete from hole_sources;"));
    delete provider;
    portduino_config.sfpp_db_path = dirA + "/";
    provider = new TestSfppModule();
    runProviderOnce();
    Time::setTestMillis(Time::getMillis() + 10 * 1000);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    TEST_ASSERT_EQUAL_INT32(50 * 1000, provider->runOnce());
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());

    // An advert request is answered after serving; the answer sets the next scheduled advert a
    // full interval out, so the scheduled advert follows on its own tick.
    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_AWARE;
    const pinsketch::Element wanted = shortIdFor(ingested[0].id, ingested[0].text);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, itemRequestTo(LEARNER_NODE, PROVIDER_NODE, wanted, 0)));
    meshtastic_MeshPacket answerRequest = advertRequestTo(NODENUM_BROADCAST);
    answerRequest.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP;
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, answerRequest));
    TEST_ASSERT_TRUE(sfppHarness(*provider).advertAnswerPending());
    Time::setTestMillis(Time::getMillis() + 1000);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    provider->runOnce();
    std::vector<meshtastic_MeshPacket> answered = takeSent();
    TEST_ASSERT_EQUAL_UINT(2, answered.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME, typeOf(answered[0]));
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, typeOf(answered[1]));
    TEST_ASSERT_EQUAL(meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP, answered[1].decoded.portnum);

    Time::setTestMillis(Time::getMillis() + 60 * 1000);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    provider->runOnce();
    std::vector<meshtastic_MeshPacket> scheduled = takeSent();
    TEST_ASSERT_EQUAL_UINT(1, scheduled.size());
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, typeOf(scheduled[0]));
    TEST_ASSERT_EQUAL(provider->registeredPort(), scheduled[0].decoded.portnum);
    portduino_config.sfpp_steal_port = SFPP_STEAL_PORT_NO;
}

// Serves a fake `timedatectl` that records each invocation, so the probe cadence is observable
// without depending on the test host's NTP state.
static std::string installFakeTimedatectl(const std::string &dir)
{
    const std::string counter = dir + "/probe-count";
    const std::string fakeDir = dir + "/fakebin";
    mkdir(fakeDir.c_str(), 0755);
    const std::string script = "#!/bin/sh\necho x >> '" + counter + "'\nprintf '0\\n'\n";
    FILE *f = fopen((fakeDir + "/timedatectl").c_str(), "w");
    if (f != nullptr) {
        fwrite(script.data(), 1, script.size(), f);
        fclose(f);
    }
    chmod((fakeDir + "/timedatectl").c_str(), 0755);
    const char *old = getenv("PATH");
    setenv("PATH", (fakeDir + ":" + (old ? old : "")).c_str(), 1);
    return counter;
}

static uint32_t countLines(const std::string &path)
{
    FILE *f = fopen(path.c_str(), "r");
    if (f == nullptr)
        return 0;
    uint32_t lines = 0;
    int ch;
    while ((ch = fgetc(f)) != EOF)
        if (ch == '\n')
            lines++;
    fclose(f);
    return lines;
}

// The host clock probe runs at its own interval, not once per tick, while the RTC is below NTP.
void test_host_clock_probe_runs_once_per_interval()
{
    const std::string savedPath = getenv("PATH") ? getenv("PATH") : "";
    const std::string counter = installFakeTimedatectl(dirA);
    resetRTCStateForTests();
    struct timeval tv = {};
    tv.tv_sec = TEST_EPOCH;
    perhapsSetRTC(RTCQualityDevice, &tv);

    auto tick = [&]() {
        Time::setTestMillis(Time::getMillis() + 1000);
        myNodeInfo.my_node_num = PROVIDER_NODE;
        testRouter->sent.clear();
        provider->runOnce();
        takeSent();
    };

    tick();
    TEST_ASSERT_EQUAL_UINT32(1, countLines(counter));
    for (uint32_t i = 0; i < 5; i++)
        tick(); // six seconds all inside the same probe interval
    TEST_ASSERT_EQUAL_UINT32(1, countLines(counter));

    Time::setTestMillis(Time::getMillis() + 10 * 60 * 1000 + 1000);
    tick();
    TEST_ASSERT_EQUAL_UINT32(2, countLines(counter));

    setenv("PATH", savedPath.c_str(), 1);
}

// A maintenance sweep reads a bounded batch per tick and finishes over several ticks instead of
// trimming the whole store inside one tick.
void test_maintenance_sweep_is_bounded_and_finishes_over_ticks()
{
    ingestProvider(80);
    for (const auto &t : ingested)
        TEST_ASSERT_TRUE(setStoredAge(dirA, t.id, 50 * 60 * 60));

    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    provider->runOnce();
    takeSent();

    const uint32_t afterFirst = readStore(dirA).count;
    TEST_ASSERT_GREATER_THAN_UINT32(0, afterFirst);        // not the whole store in one tick
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(64, 80 - afterFirst); // and bounded per tick

    uint32_t ticks = 1;
    while (readStore(dirA).count > 0 && ticks < 10) {
        Time::setTestMillis(Time::getMillis() + 1000);
        myNodeInfo.my_node_num = PROVIDER_NODE;
        testRouter->sent.clear();
        provider->runOnce();
        takeSent();
        ticks++;
    }
    TEST_ASSERT_EQUAL_UINT32(0, readStore(dirA).count);
    TEST_ASSERT_GREATER_THAN_UINT32(1, ticks); // the sweep needed successive ticks
}

// A completed sweep waits for its interval; a clock that reaches NTP starts the next pass at once.
void test_clock_change_triggers_a_maintenance_pass()
{
    const std::string savedPath = getenv("PATH") ? getenv("PATH") : "";
    (void)installFakeTimedatectl(dirA);
    portduino_config.sfpp_max_rows = 3;

    provider->runOnce(); // the first sweep, and the next due time
    takeSent();
    ingestProvider(5);

    // Drop below NTP and step less than the maintenance interval: no pass is due yet.
    resetRTCStateForTests();
    struct timeval tv = {};
    tv.tv_sec = TEST_EPOCH;
    perhapsSetRTC(RTCQualityDevice, &tv);
    Time::setTestMillis(Time::getMillis() + 1000);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    provider->runOnce();
    takeSent();
    TEST_ASSERT_EQUAL_UINT32(5, readStore(dirA).count);

    // Reaching NTP triggers a pass even though the interval has not elapsed.
    setTestEpoch(TEST_EPOCH);
    Time::setTestMillis(Time::getMillis() + 1000);
    myNodeInfo.my_node_num = PROVIDER_NODE;
    testRouter->sent.clear();
    provider->runOnce();
    takeSent();
    TEST_ASSERT_EQUAL_UINT32(3, readStore(dirA).count);

    portduino_config.sfpp_max_rows = 0;
    setenv("PATH", savedPath.c_str(), 1);
}

// The frame kind is read before the queue slot is freed: an out.id read after pop_front was a
// heap-use-after-free under ASan (SfppServer.cpp:336 in the cap branch).
void test_item_frame_kind_is_read_before_the_queue_slot_is_freed()
{
    portduino_config.sfpp_enum_drain_ms = 100;
    ingestProvider(6);
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirA, kBucket, ids));
    TEST_ASSERT_EQUAL_UINT(6, ids.size());
    takeSent();
    runProviderOnce();
    takeSent();
    Time::setTestMillis(Time::getMillis() + kServeWindowMs);

    requestItemsFrom(LEARNER_NODE, std::vector<pinsketch::Element>(ids.begin(), ids.end()));
    uint32_t sent = 0;
    for (uint32_t tick = 0; tick < 20 && sent < 6; tick++)
        for (const auto &out : drainProviderOne(100))
            if (typeOf(out) == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME && out.to == LEARNER_NODE)
                sent++;
    TEST_ASSERT_EQUAL_UINT32(6, sent);
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*provider).queueLength(LEARNER_NODE));
}

// A channel/root change drops the pending pulls and holes keyed to the old root.
void test_root_change_drops_pending_pulls_and_holes()
{
    ingestProvider(4);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 2));
    driveToItemRequest(learner, LEARNER_NODE);

    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, 0x1234, PROVIDER_NODE, 0, Time::getMillis(), 60 * 1000));
    TEST_ASSERT_GREATER_THAN(0, sfppHarness(*learner).pullsInFlight());
    TEST_ASSERT_GREATER_THAN(0, sfppHarness(*learner).ledger().size());

    changePrimaryKey();
    Time::setTestMillis(Time::getMillis() + 1000);
    myNodeInfo.my_node_num = LEARNER_NODE;
    learner->runOnce();

    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).ledger().size());
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());
}

// A root change also drops the server's old-root work, not only pulls and holes.
void test_root_change_drops_server_frames_and_serve_once()
{
    ingestProvider(6);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 2));
    driveToItemRequest(learner, LEARNER_NODE);
    TEST_ASSERT_GREATER_THAN(0, sfppHarness(*learner).peerScopeCount());

    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirB, root));
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, 0x4321, PROVIDER_NODE, 0, Time::getMillis(), 60 * 1000));
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirB, kBucket, ids));
    TEST_ASSERT_TRUE(ids.size() >= 3);
    for (int i = 0; i < 3; i++)
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, itemRequestTo(LEARNER2_NODE, LEARNER_NODE, ids[i])));
    TEST_ASSERT_GREATER_THAN(0, sfppHarness(*learner).queueLength(LEARNER2_NODE));
    TEST_ASSERT_GREATER_THAN(0, sfppHarness(*learner).serveOnceCount());
    TEST_ASSERT_GREATER_THAN(0, sfppHarness(*learner).requesterShareCount());

    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertRequestTo(NODENUM_BROADCAST)));
    TEST_ASSERT_TRUE(sfppHarness(*learner).advertAnswerPending());

    changePrimaryKey();
    Time::setTestMillis(Time::getMillis() + 1000);
    myNodeInfo.my_node_num = LEARNER_NODE;
    learner->runOnce();

    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).ledger().size());
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).pullsInFlight());
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).queuedFrames().size());
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).serveOnceCount());
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).requesterShareCount());
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).peerScopeCount());
    TEST_ASSERT_FALSE(sfppHarness(*learner).advertAnswerPending());
}

// The memcmp guard is exact: a tick on the same root keeps every pending piece.
void test_a_same_root_reload_keeps_pending_work()
{
    ingestProvider(6);
    buildLearnerFromCopy();
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 2));
    driveToItemRequest(learner, LEARNER_NODE);

    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirB, root));
    TEST_ASSERT_TRUE(sfppHarness(*learner).ledger().noteHole(root, 0x4322, PROVIDER_NODE, 0, Time::getMillis(), 60 * 1000));
    std::vector<pinsketch::Element> ids;
    TEST_ASSERT_TRUE(readShortIds(dirB, kBucket, ids));
    TEST_ASSERT_TRUE(ids.size() >= 3);
    for (int i = 0; i < 3; i++)
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, itemRequestTo(LEARNER2_NODE, LEARNER_NODE, ids[i])));
    TEST_ASSERT_GREATER_THAN(1, sfppHarness(*learner).queueLength(LEARNER2_NODE));

    Time::setTestMillis(Time::getMillis() + 1000);
    myNodeInfo.my_node_num = LEARNER_NODE;
    learner->runOnce();

    TEST_ASSERT_GREATER_THAN(0, sfppHarness(*learner).ledger().size());
    TEST_ASSERT_GREATER_THAN(0, sfppHarness(*learner).queueLength(LEARNER2_NODE));
    TEST_ASSERT_GREATER_THAN(0, sfppHarness(*learner).serveOnceCount());
}

// --- advert sequence (A5) ---

meshtastic_MeshPacket advertWithSeqFrom(NodeNum from, uint32_t retentionHours, uint8_t windowEighths, uint32_t seq, bool verified)
{
    sfppsr::SetSummary summary(4);
    summary.add(0x1234, 0x5678);
    sfppsr::AdvertScope scope;
    scope.version = sfppsr::kAdvertSchemaVersion;
    scope.retentionHours = (uint8_t)retentionHours;
    scope.windowEighths = windowEighths;
    scope.storeSize = 1;
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(scope, summary, msg));
    msg.advert_seq = seq;
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = from;
    p.to = NODENUM_BROADCAST;
    p.channel = 0;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_StoreForwardPlusPlus_msg, &msg);
    p.xeddsa_signed = verified;
    return p;
}

meshtastic_MeshPacket advertWithSeq(uint32_t retentionHours, uint8_t windowEighths, uint32_t seq, bool verified)
{
    return advertWithSeqFrom(PROVIDER_NODE, retentionHours, windowEighths, seq, verified);
}

void test_advert_carries_a_monotonic_sequence()
{
    ingestProvider(3);
    const uint32_t first = decodeSfpp(runProviderOnce()).advert_seq;
    const uint32_t second = decodeSfpp(runProviderOnce()).advert_seq;
    TEST_ASSERT_GREATER_THAN(0, first);
    TEST_ASSERT_EQUAL_UINT32(first + 1, second);
}

void test_advert_seq_persists_across_a_restart()
{
    const std::string path = dirA + "/storeforwardpp.seq";
    {
        std::ofstream out(path);
        out << "1024\n";
    }
    delete provider;
    provider = new TestSfppModule();
    ingestProvider(3);
    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(1024, decodeSfpp(advert).advert_seq);
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    TEST_ASSERT_EQUAL_STRING("1280", line.c_str());
}

void test_a_verified_lower_advert_is_dropped()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(48, 0, 10, true)));
    TEST_ASSERT_EQUAL_UINT32(48u * 3600u, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, root));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(24, 0, 5, true)));
    TEST_ASSERT_EQUAL_UINT32(48u * 3600u, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, root));
    TEST_ASSERT_EQUAL_UINT32(1, sfppHarness(*learner).advertReplaysDropped());
}

void test_a_higher_verified_advert_updates_the_record()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(48, 0, 10, true)));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(24, 0, 11, true)));
    TEST_ASSERT_EQUAL_UINT32(24u * 3600u, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, root));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(48, 0, 11, true))); // equal is not newer
    TEST_ASSERT_EQUAL_UINT32(24u * 3600u, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, root));
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).advertSeqRecords());
}

void test_an_absent_advert_is_accepted_and_leaves_the_record()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(48, 0, 10, true)));
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).advertSeqRecords());
    // A zero sequence is absent on the wire (an old archive): accepted, and it neither creates nor
    // advances the record.
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(24, 0, 0, true)));
    TEST_ASSERT_EQUAL_UINT32(24u * 3600u, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, root));
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).advertSeqRecords());
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(48, 0, 5, true)));
    TEST_ASSERT_EQUAL_UINT32(24u * 3600u, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, root));
}

void test_an_unverified_lower_advert_is_accepted()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(48, 0, 10, true)));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(24, 0, 5, false)));
    TEST_ASSERT_EQUAL_UINT32(24u * 3600u, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, root));
}

void test_advert_sequence_handles_a_serial_wrap()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(48, 0, 0xFFFFFFFEu, true)));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(24, 0, 1, true)));
    TEST_ASSERT_EQUAL_UINT32(24u * 3600u, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, root));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(48, 0, 0xFFFFFFFDu, true)));
    TEST_ASSERT_EQUAL_UINT32(24u * 3600u, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, root));
}

void test_advert_seq_record_expires_after_a_day()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(48, 0, 10, true)));
    Time::setTestMillis(Time::getMillis() + 24u * 3600u * 1000u + 1000u);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(24, 0, 5, true)));
    TEST_ASSERT_EQUAL_UINT32(24u * 3600u, sfppHarness(*learner).peerWindowS(PROVIDER_NODE, root));
}

void test_a_root_change_clears_advert_sequence_records()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeq(48, 0, 10, true)));
    TEST_ASSERT_EQUAL_UINT(1, sfppHarness(*learner).advertSeqRecords());

    changePrimaryKey();
    Time::setTestMillis(Time::getMillis() + 1000);
    myNodeInfo.my_node_num = LEARNER_NODE;
    learner->runOnce();
    TEST_ASSERT_EQUAL_UINT(0, sfppHarness(*learner).advertSeqRecords());
}

void test_advert_sequence_table_evicts_the_oldest()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    portduino_config.sfpp_mode = sfppmode::Mode::Listen; // record adverts without opening exchanges
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    for (uint32_t i = 0; i < 33; i++)
        TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeqFrom(0x1000u + i, 48, 0, 10, true)));
    TEST_ASSERT_EQUAL_UINT(32, sfppHarness(*learner).advertSeqRecords());
    // The first peer was evicted, so its lower sequence starts a fresh record and is accepted.
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, advertWithSeqFrom(0x1000u, 24, 0, 5, true)));
    TEST_ASSERT_EQUAL_UINT32(24u * 3600u, sfppHarness(*learner).peerWindowS(0x1000u, root));
    TEST_ASSERT_EQUAL_UINT(32, sfppHarness(*learner).advertSeqRecords());
}

void test_max_advert_capacity_reserves_the_sequence_field()
{
    const size_t bodyMax = sfppframe::kMaxFrameBodyBytes;
    const size_t capacity = sfppsr::maxAdvertCapacity(bodyMax);
    TEST_ASSERT_GREATER_THAN(1, capacity);
    sfppsr::SetSummary summary(capacity);
    summary.add(1, 1);
    sfppsr::AdvertScope scope;
    scope.version = sfppsr::kAdvertSchemaVersion;
    scope.retentionHours = 72;
    scope.windowEighths = 7;
    scope.storeSize = UINT32_MAX;
    scope.pacingCode = 7;
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(scope, summary, msg, 0xFFFFu, 0x7Fu, 0xFFFFu, UINT32_MAX));
    // Every optional field at its widest, exactly as maxAdvertCapacity probes it.
    msg.sr_count = UINT32_MAX;
    msg.sr_checksum = UINT64_MAX;
    uint8_t buf[512];
    const size_t len = pb_encode_to_bytes(buf, sizeof(buf), &meshtastic_StoreForwardPlusPlus_msg, &msg);
    TEST_ASSERT_GREATER_THAN(0, len);
    // fitsSignedBody leaves one byte for the Data bitfield at its widest.
    TEST_ASSERT_LESS_OR_EQUAL_UINT32((uint32_t)bodyMax, (uint32_t)(len + 1));
}

void test_advert_seq_on_a_non_advert_is_refused()
{
    ingestProvider(1);
    meshtastic_StoreForwardPlusPlus req;
    TEST_ASSERT_TRUE(sfppsr::buildItemRequest({0x0BADF00D}, req));
    req.advert_seq = 7;
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = LEARNER_NODE;
    p.to = PROVIDER_NODE;
    p.channel = 0;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_StoreForwardPlusPlus_msg, &req);
    TEST_ASSERT_TRUE(deliver(provider, PROVIDER_NODE, p));
    TEST_ASSERT_EQUAL_UINT(0, takeSent().size());
    TEST_ASSERT_EQUAL_UINT(0, drainProviderOne(100).size());
}

void test_advert_seq_on_an_item_frame_is_refused()
{
    ingestProvider(2);
    buildLearnerFromCopy();
    const PacketId missing = ingested.back().id;
    const char *text = ingested.back().text;
    TEST_ASSERT_TRUE(deleteNewest(dirB, kBucket, 1));
    uint8_t root[SFPP_HASH_SIZE];
    TEST_ASSERT_TRUE(readRoot(dirA, root));
    TEST_ASSERT_TRUE(
        sfppHarness(*learner).ledger().noteHole(root, shortIdFor(missing, text), PROVIDER_NODE, 0, Time::getMillis()));

    meshtastic_MeshPacket enc = makeEncryptedCopy(makeText(SENDER_NODE, missing, text, 0));
    meshtastic_MeshPacket frame = itemFrameFrom(PROVIDER_NODE, missing, enc.encrypted.bytes, enc.encrypted.size);
    frame.to = LEARNER_NODE;
    meshtastic_StoreForwardPlusPlus body = decodeSfpp(frame);
    body.advert_seq = 3;
    frame.decoded.payload.size = pb_encode_to_bytes(frame.decoded.payload.bytes, sizeof(frame.decoded.payload.bytes),
                                                    &meshtastic_StoreForwardPlusPlus_msg, &body);
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, frame));
    TEST_ASSERT_EQUAL_UINT32(0, countRows(dirB, missing));

    meshtastic_MeshPacket again = itemFrameFrom(PROVIDER_NODE, missing, enc.encrypted.bytes, enc.encrypted.size);
    again.to = LEARNER_NODE;
    TEST_ASSERT_TRUE(deliver(learner, LEARNER_NODE, again));
    TEST_ASSERT_EQUAL_UINT32(1, countRows(dirB, missing));
}

void test_unwritable_advert_seq_still_advertises()
{
    const std::string path = dirA + "/storeforwardpp.seq";
    std::remove(path.c_str()); // the constructor's load already wrote a block file
    TEST_ASSERT_EQUAL(0, mkdir(path.c_str(), 0755));
    delete provider;
    provider = new TestSfppModule();
    ingestProvider(2);
    TEST_ASSERT_EQUAL_UINT32(1, sfppHarness(*provider).advertSeqWarns());
    const meshtastic_MeshPacket advert = runProviderOnce();
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT, typeOf(advert));
    TEST_ASSERT_EQUAL_UINT32(0, decodeSfpp(advert).advert_seq);
    const meshtastic_MeshPacket second = runProviderOnce();
    TEST_ASSERT_EQUAL_UINT32(0, decodeSfpp(second).advert_seq);
    TEST_ASSERT_EQUAL_UINT32(1, sfppHarness(*provider).advertSeqWarns());
}

void setup()
{
    initializeTestEnvironment();

    UNITY_BEGIN();
    RUN_TEST(test_matchingAdvertSendsNothing);
    RUN_TEST(test_root_change_drops_pending_pulls_and_holes);
    RUN_TEST(test_root_change_drops_server_frames_and_serve_once);
    RUN_TEST(test_a_same_root_reload_keeps_pending_work);
    RUN_TEST(test_advert_carries_a_monotonic_sequence);
    RUN_TEST(test_advert_seq_persists_across_a_restart);
    RUN_TEST(test_a_verified_lower_advert_is_dropped);
    RUN_TEST(test_a_higher_verified_advert_updates_the_record);
    RUN_TEST(test_an_absent_advert_is_accepted_and_leaves_the_record);
    RUN_TEST(test_an_unverified_lower_advert_is_accepted);
    RUN_TEST(test_advert_sequence_handles_a_serial_wrap);
    RUN_TEST(test_advert_seq_record_expires_after_a_day);
    RUN_TEST(test_a_root_change_clears_advert_sequence_records);
    RUN_TEST(test_advert_sequence_table_evicts_the_oldest);
    RUN_TEST(test_max_advert_capacity_reserves_the_sequence_field);
    RUN_TEST(test_advert_seq_on_a_non_advert_is_refused);
    RUN_TEST(test_advert_seq_on_an_item_frame_is_refused);
    RUN_TEST(test_unwritable_advert_seq_still_advertises);
    RUN_TEST(test_item_frame_kind_is_read_before_the_queue_slot_is_freed);
    RUN_TEST(test_missingTail1Converges);
    RUN_TEST(test_missingTail4Converges);
    RUN_TEST(test_missingTail16Converges);
    RUN_TEST(test_wholeBucketMissingConverges);
    RUN_TEST(test_middleGapConverges);
    RUN_TEST(test_one_bad_frame_does_not_strike_the_whole_pull);
    RUN_TEST(test_refused_object_in_the_pull_strikes_only_its_id);
    RUN_TEST(test_shortIdCollisionConverges);
    RUN_TEST(test_collision_probe_names_a_shared_short_id);
    RUN_TEST(test_unresolvableCollisionIsSuppressed);
    RUN_TEST(test_unknownScopeAdvertIsDropped);
    RUN_TEST(test_oversizedItemRequestIsRefused);
    RUN_TEST(test_unknownShortIdRequestIsNotHeld);
    RUN_TEST(test_not_held_reply_precedes_item_frames_in_a_mixed_request);
    RUN_TEST(test_advert_carries_no_root);
    RUN_TEST(test_firstItemFrameDrainsOnNextStep);
    RUN_TEST(test_rejectedItemFrameIsRequeued);
    RUN_TEST(test_lostItemFrameIsRetried);
    RUN_TEST(test_twoRequestersBothComplete);
    RUN_TEST(test_sendFreesPacketSafely);
    RUN_TEST(test_blankLearnerPullsFromFullRootAdvert);
    RUN_TEST(test_pacedDeliveryConverges);
    RUN_TEST(test_addressedFramesServeAnOverhearingListenOnlyLearner);
    RUN_TEST(test_whole_window_advert_covers_a_changed_bucket);
    RUN_TEST(test_windowBudgetCapsServedFrames);
    RUN_TEST(test_fourRequestersShareTheServingWindow);
    RUN_TEST(test_fullIdleRequesterTableServesNewcomer);
    RUN_TEST(test_fullActiveRequesterTableKeepsSlots);
    RUN_TEST(test_churning_requester_cannot_reset_its_share);
    RUN_TEST(test_quietRequesterWithQueuedFramesKeepsItsSlot);
    RUN_TEST(test_two_archives_derive_the_same_root);
    RUN_TEST(test_advert_from_another_channel_is_ignored);
    RUN_TEST(test_learner_advertises_its_derived_root);
    RUN_TEST(test_any_archive_pulls_from_an_advert);
    RUN_TEST(test_objectFromAnyPeerIsAccepted);
    RUN_TEST(test_itemFrameOnAnotherChannelIsRefused);
    RUN_TEST(test_writer_missed_object_is_found_by_advert);
    RUN_TEST(test_threeArchivesWithDifferentTextsConverge);
    RUN_TEST(test_absentArchiveCatchesUpOnReturn);
    RUN_TEST(test_neverHeardTextArrivesFromAnotherArchive);
    RUN_TEST(test_maxIdsPerFrameSplitsListingIntoThreeFrames);
    RUN_TEST(test_frameLimitConfigRoundTrips);
    RUN_TEST(test_whole_window_advert_replaces_the_bucket_advert);
    RUN_TEST(test_one_advert_per_tick_and_no_bucket_index);
    RUN_TEST(test_consecutive_adverts_cover_the_whole_window);
    RUN_TEST(test_advert_capacity_follows_writes_and_caps_at_48);
    RUN_TEST(test_new_advert_carries_scope_and_no_sr_version);
    RUN_TEST(test_whole_window_sketch_over_capacity_falls_back_to_listing);
    RUN_TEST(test_whole_window_sketch_resolves_one_four_sixteen_and_forty_eight);
    RUN_TEST(test_item_in_flight_is_not_requested_twice_across_the_window);
    RUN_TEST(test_split_or_fallback_skips_requested_and_held_items);
    RUN_TEST(test_overheard_item_cancels_the_in_flight_request);
    RUN_TEST(test_sfppFrameToOneNodeIsNotPkiEncrypted);
    RUN_TEST(test_moduleIsPromiscuous);
    RUN_TEST(test_pkiEncryptedFrameIsRefused);
    RUN_TEST(test_overheardRequestOrAdvertForAnotherNodeIsNotAnswered);
    RUN_TEST(test_itemRequestOnAnotherChannelIsNotAnswered);
    RUN_TEST(test_objectEncryptedUnderAnotherKeyIsRefused);
    RUN_TEST(test_recovered_text_to_one_node_is_not_filed);
    RUN_TEST(test_recovered_no_lora_broadcast_text_is_not_filed);
    RUN_TEST(test_sole_silent_source_is_quarantined);
    RUN_TEST(test_ledger_store_seam_is_inert);
    RUN_TEST(test_exchange_leaves_the_hole_table_empty);
    RUN_TEST(test_every_hole_mutation_reaches_the_store);
    RUN_TEST(test_holes_survive_a_reopen);
    RUN_TEST(test_clockless_archive_restores_its_holes);
    RUN_TEST(test_clockless_boot_without_a_reference_starts_empty);
    RUN_TEST(test_clockless_restore_clamps_a_future_stamp);
    RUN_TEST(test_backoff_doubles_to_the_cap);
    RUN_TEST(test_recent_replies_are_bounded_per_peer);
    RUN_TEST(test_advert_adds_a_source_without_resetting_backoff);
    RUN_TEST(test_one_request_in_flight_per_hole);
    RUN_TEST(test_ledger_bounds_evict_quarantined_first);
    RUN_TEST(test_peer_advertising_unserved_ids_gets_a_reduced_budget);
    RUN_TEST(test_a_request_spends_one_unit_of_budget);
    RUN_TEST(test_strike_decay_keeps_fractional_hours);
    RUN_TEST(test_eviction_keeps_a_peer_with_a_spent_budget);
    RUN_TEST(test_missed_adverts_estimate_inbound_loss);
    RUN_TEST(test_one_close_pair_does_not_set_the_cadence);
    RUN_TEST(test_a_slower_cadence_is_learned);
    RUN_TEST(test_objects_from_another_source_do_not_rate_the_asked_peer);
    RUN_TEST(test_request_reply_ratio_estimates_round_trip_loss);
    RUN_TEST(test_loss_average_decays_with_samples);
    RUN_TEST(test_two_samples_do_not_rate_a_peer);
    RUN_TEST(test_sources_are_ordered_by_loss);
    RUN_TEST(test_ranked_server_is_asked_first);
    RUN_TEST(test_rank_ties_break_on_samples);
    RUN_TEST(test_ranking_needs_enough_samples);
    RUN_TEST(test_server_that_stops_serving_is_demoted);
    RUN_TEST(test_one_strike_does_not_demote_a_peer);
    RUN_TEST(test_demotion_decays_with_the_strike_count);
    RUN_TEST(test_a_demoted_peer_is_still_asked_as_the_only_source);
    RUN_TEST(test_eviction_keeps_a_demoted_peer_record);
    RUN_TEST(test_a_served_pull_lifts_a_peer_demotion);
    RUN_TEST(test_backoff_scales_with_loss);
    RUN_TEST(test_item_frame_with_a_bucket_is_refused);
    RUN_TEST(test_item_frame_with_an_advert_field_is_refused);
    RUN_TEST(test_objectServedToOneRequesterIsNotServedToAnotherInTheCooldown);
    RUN_TEST(test_requester_refused_under_serve_once_is_served_when_it_asks_again);
    RUN_TEST(test_an_id_named_twice_in_one_request_is_one_ask);
    RUN_TEST(test_windowListedForOneRequesterIsNotListedAgainInTheCooldown);
    RUN_TEST(test_quietArchiveAdvertisesASketchSizedToItsWindow);
    RUN_TEST(test_decodeKnownToExceedTheSketchIsSkipped);
    RUN_TEST(test_oldRootIsNotServedAfterAPrimaryKeyChange);
    RUN_TEST(test_whole_window_listing_converges);
    RUN_TEST(test_whole_window_listing_splits_past_eight_frames);
    RUN_TEST(test_whole_window_pull_past_forty_ids_converges);
    RUN_TEST(test_old_bucket_advert_is_refused);
    RUN_TEST(test_listing_covers_only_the_shared_window);
    RUN_TEST(test_item_request_serves_only_the_shared_window);
    RUN_TEST(test_liminal_packet_is_outside_one_side_only);
    RUN_TEST(test_request_drops_holes_past_own_window);
    RUN_TEST(test_server_refuses_an_object_past_its_own_window);
    RUN_TEST(test_served_age_keeps_the_row_margin);
    RUN_TEST(test_receiver_rejects_age_past_its_own_window);
    RUN_TEST(test_windows_compare_over_the_intersection);
    RUN_TEST(test_advert_builds_over_the_quantized_scope_window);
    RUN_TEST(test_window_edges_follow_the_quantum_and_margin);
    RUN_TEST(test_fresh_row_not_advertised);
    RUN_TEST(test_fresh_row_advertised_at_margin);
    RUN_TEST(test_fresh_row_not_listed);
    RUN_TEST(test_fresh_row_withheld);
    RUN_TEST(test_fresh_row_served_at_margin);
    RUN_TEST(test_row_stamp_is_utc_not_local_time);
    RUN_TEST(test_advert_across_a_quantum_edge_still_matches);
    RUN_TEST(test_advert_does_not_launch_a_request);
    RUN_TEST(test_pull_trace_pages_not_held_and_deadlines);
    RUN_TEST(test_probe_trace_finishes_with_the_collided_object);
    RUN_TEST(test_scheduler_trace_orders_ticks_and_sets_the_wake);
    RUN_TEST(test_host_clock_probe_runs_once_per_interval);
    RUN_TEST(test_maintenance_sweep_is_bounded_and_finishes_over_ticks);
    RUN_TEST(test_clock_change_triggers_a_maintenance_pass);
    RUN_TEST(test_ledger_launches_only_a_due_hole);
    RUN_TEST(test_backoff_survives_repeated_adverts);
    RUN_TEST(test_stalled_exchange_suspends_and_resumes_with_frames);
    RUN_TEST(test_hole_is_dropped_only_past_the_window);
    RUN_TEST(test_pull_retry_option_and_park_are_gone);
    RUN_TEST(test_overheard_listing_opens_no_hole);
    RUN_TEST(test_forged_listing_page_opens_no_hole);
    RUN_TEST(test_gate_refusal_is_not_an_attempt);
    RUN_TEST(test_refused_pull_send_is_not_an_attempt);
    RUN_TEST(test_oversized_collision_probe_is_quarantined);
    RUN_TEST(test_refused_item_request_releases_every_hole);
    RUN_TEST(test_refused_item_request_keeps_the_other_source);
    RUN_TEST(test_gate_refuses_a_due_pull_and_it_goes_when_the_channel_clears);
    RUN_TEST(test_listing_deadline_is_capped_at_the_wire_limit);
    RUN_TEST(test_a_frame_never_shortens_a_deadline);
    RUN_TEST(test_dropped_serve_frame_spends_no_budget);
    RUN_TEST(test_pull_for_a_root_no_longer_served_is_forgotten);
    RUN_TEST(test_declared_pacing_lengthens_the_deadline);
    RUN_TEST(test_unsolicited_frames_do_not_lengthen_a_pull_deadline);
    RUN_TEST(test_addressed_advert_request_is_answered_only_by_its_archive);
    RUN_TEST(test_unanswered_advert_request_leaves_the_cooldown_free);
    RUN_TEST(test_requested_advert_is_not_held_by_a_pull);
    RUN_TEST(test_declared_pacing_counts_queued_requesters);
    RUN_TEST(test_strict_archive_declares_signed_only);
    RUN_TEST(test_peer_state_cache_window_link_and_ledger_input);
    RUN_TEST(test_steal_port_modes_register_the_send_port);
    RUN_TEST(test_steal_port_modes_recognise_their_ports);
    RUN_TEST(test_steal_port_modes_want_only_their_ports);
    RUN_TEST(test_steal_port_modes_accept_frames_only_on_their_ports);
    RUN_TEST(test_aware_replies_on_the_request_port);
    RUN_TEST(test_aware_leaves_a_non_sfpp_port_7_payload_alone);
    RUN_TEST(test_recoveredSignedOriginalIsVerified);
    RUN_TEST(test_recoveredUnsignedOriginalIsUnsigned);
    RUN_TEST(test_frameOriginClaimDoesNotVerifyAnUnsignedOriginal);
    RUN_TEST(test_recoveredOriginalWithUnknownKeyIsUnverifiable);
    RUN_TEST(test_recoveredAeadOriginalIsAead);
    RUN_TEST(test_strict_receiver_holds_unsigned_recovered);
    RUN_TEST(test_held_row_is_advertised);
    RUN_TEST(test_compatible_receiver_delivers_unsigned_recovered);
    RUN_TEST(test_recovered_delivery_keeps_rx_time_and_carries_the_marker);
    RUN_TEST(test_recovered_text_is_served_from_ciphertext_with_no_plaintext_at_rest);
    RUN_TEST(test_verified_hole_counts_matched_and_is_not_requested);
    RUN_TEST(test_verified_copy_replaces_held_and_is_delivered);
    RUN_TEST(test_held_object_is_withheld_from_a_signed_only_requester);
    RUN_TEST(test_held_object_is_served_to_a_zero_declaring_requester);
    RUN_TEST(test_held_object_is_withheld_without_a_cached_declaration);
    RUN_TEST(test_hole_takes_its_listing_pages_age);
    RUN_TEST(test_advert_request_is_answered_once_per_cooldown);
    RUN_TEST(test_advert_request_is_answered_on_its_port);
    RUN_TEST(test_request_for_another_class_is_not_served);
    RUN_TEST(test_out_of_pull_refusal_does_not_strike_and_a_settled_hole_revives);
    RUN_TEST(test_sketch_quarantined_hole_is_folded_into_the_window);
    RUN_TEST(test_settled_hole_does_not_hide_a_second_difference);
    RUN_TEST(test_quarantined_hole_settles_at_the_shifted_cut);
    RUN_TEST(test_an_unknown_summary_does_not_revive_a_quarantined_listing);
    RUN_TEST(test_a_new_peer_advert_reopens_a_quarantined_hole);
    RUN_TEST(test_a_listing_from_a_quiet_source_revives_its_object);
    RUN_TEST(test_store_size_declares_the_cap);
    RUN_TEST(test_tombstone_suppresses_a_request);
    RUN_TEST(test_resurrection_is_suppressed);
    RUN_TEST(test_row_cap_config_round_trips);
    RUN_TEST(test_null_airtime_leaves_sfpp_ungated);
    RUN_TEST(test_advert_sends_below_the_polite_threshold);
    RUN_TEST(test_advert_blocked_between_polite_and_send_thresholds);
    RUN_TEST(test_refused_advert_is_retried_soon);
    RUN_TEST(test_serve_send_allowed_between_polite_and_send_thresholds);
    RUN_TEST(test_advert_blocked_above_the_send_threshold);
    RUN_TEST(test_serve_queue_holds_above_the_send_threshold_and_sends_when_it_clears);
    RUN_TEST(test_refused_serve_send_does_not_consume_the_serve_window);
    RUN_TEST(test_evicted_row_is_not_advertised_and_opens_no_hole);
    RUN_TEST(test_known_unadvertised_id_does_not_skip_the_advertised_probe);
    RUN_TEST(test_not_held_reply_strikes_the_source_at_once);
    RUN_TEST(test_legacy_request_done_is_still_read_as_not_held);
    RUN_TEST(test_advert_keeps_its_interval_while_serving_and_pulling);
    RUN_TEST(test_reply_larger_than_the_budget_completes_across_the_rollover);
    RUN_TEST(test_lost_frame_is_reasked_within_two_pacer_slots);
    RUN_TEST(test_request_for_a_verified_hole_reads_an_empty_blob_safely);
    RUN_TEST(test_subset_peer_listing_is_not_a_collision);
    RUN_TEST(test_subset_peer_with_a_hidden_object_is_probed);
    RUN_TEST(test_long_drain_outlives_the_requester_ttl);
    RUN_TEST(test_listing_over_255_pages_is_signalled);
    RUN_TEST(test_listing_that_overflows_the_queue_is_signalled);
    RUN_TEST(test_listing_too_large_releases_the_listing_pull);
    RUN_TEST(test_client_request_done_is_not_a_legacy_refusal);
    RUN_TEST(test_listen_mode_delivers_without_storing);
    RUN_TEST(test_collect_mode_stores_and_stays_silent);
    RUN_TEST(test_repeat_listing_request_queues_one_listing);
    RUN_TEST(test_advert_flood_is_rate_limited);
    RUN_TEST(test_advert_spends_the_serving_budget);
    RUN_TEST(test_advert_lane_is_reserved_under_a_full_reply_backlog);
    RUN_TEST(test_fair_share_survives_a_second_burst);
    RUN_TEST(test_drain_trace_pins_order_lanes_and_interval);
    RUN_TEST(test_over_share_request_is_deferred_and_its_hole_is_not_quarantined);
    RUN_TEST(test_one_id_over_share_request_waits_for_the_next_window);
    RUN_TEST(test_busy_source_serving_another_requester_still_pauses_the_retry);
    RUN_TEST(test_busy_source_listing_another_requester_counts_as_progress);
    sqlite3_shutdown();
    exit(UNITY_END());
}

#else

void setUp(void) {}
void tearDown(void) {}
void loop() {}
void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    UNITY_END();
}

#endif
