// NodeDB::getNumOnlineMeshNodes() in src/mesh/NodeDB.cpp - the "N online" count drawn by the UI and
// published through NodeStatus.
//
// While the wall clock is untrusted (no GPS fix, no time from a phone or the mesh), updateFrom() no
// longer writes last_heard: it keeps the arrival as an uptime stamp in the RAM heardAt table, so a
// boot-relative value is never persisted as an epoch. The online count must read that table too.
// If it only reads last_heard, every node heard since boot stays "offline" until the clock is set,
// and a device without a GPS fix shows "0 online" while it is receiving traffic - the regression
// these cases guard. The window must also still close: a node heard more than NUM_ONLINE_SECS ago
// is not online, whichever of the two records dates it.
#include "MeshTypes.h" // BEFORE TestUtil.h - provides WARM_NODE_COUNT / MAX_NUM_NODES via mesh-pb-constants.h
#include "TestUtil.h"
#include <unity.h>

#if defined(ARCH_PORTDUINO)
#define NDB_TEST_ENTRY extern "C"
#else
#define NDB_TEST_ENTRY
#endif

#include "UptimeClock.h"
#include "gps/RTC.h"
#include "mesh/NodeDB.h"

// Name and global scope both fixed by the `friend class NodeDBTestShim` declaration in NodeDB.h.
class NodeDBTestShim : public NodeDB
{
  public:
    void clearHot()
    {
        meshNodes->clear();
        numMeshNodes = 0;
        for (auto &h : heardAt)
            h = {};
    }
};

namespace
{
NodeDBTestShim *db = nullptr;

// Far past NUM_ONLINE_SECS, so a last_heard of 0 reads as long ago rather than "this boot".
constexpr uint32_t kBootUptimeSecs = 100000;

// A packet off the RX pipeline before the clock is trusted: rx_time is the uptime-seconds placeholder.
meshtastic_MeshPacket untrustedRxPacket(NodeNum from)
{
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = from;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.has_rx_time = false;
    mp.rx_time = Time::getUptimeSecs();
    mp.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    return mp;
}
} // namespace

void setUp(void)
{
    Time::resetMonotonicForTests();
    Time::setTestMillis(kBootUptimeSecs * 1000);
    setBootRelativeTimeForUnitTest(kBootUptimeSecs); // RTCQualityNone: the clock is untrusted
    db->clearHot();
}

void tearDown(void)
{
    Time::useRealClock();
}

// The device's own failure: heard over the radio with no trusted clock, counted as online.
static void test_online_heardWithUntrustedClockCounts(void)
{
    db->updateFrom(untrustedRxPacket(0x1111));
    TEST_ASSERT_NOT_NULL(db->getMeshNode(0x1111));
    TEST_ASSERT_EQUAL_UINT32(0, db->getMeshNode(0x1111)->last_heard); // dated only by heardAt
    TEST_ASSERT_EQUAL(1, db->getNumOnlineMeshNodes());
}

// Boundary of the window on the uptime stamp: one second short of NUM_ONLINE_SECS is still online.
static void test_online_untrustedStampJustInsideWindowCounts(void)
{
    db->updateFrom(untrustedRxPacket(0x2222));
    Time::advanceTestMillis((NUM_ONLINE_SECS - 1) * 1000UL);
    TEST_ASSERT_EQUAL(1, db->getNumOnlineMeshNodes());
}

// ...and at exactly NUM_ONLINE_SECS it is not, matching the strict "<" applied to last_heard.
static void test_online_untrustedStampAtWindowEndDoesNotCount(void)
{
    db->updateFrom(untrustedRxPacket(0x3333));
    Time::advanceTestMillis(NUM_ONLINE_SECS * 1000UL);
    TEST_ASSERT_EQUAL(0, db->getNumOnlineMeshNodes());
}

// A node never heard this boot, with only an old persisted last_heard, stays offline.
static void test_online_staleRecordWithoutStampDoesNotCount(void)
{
    db->updateFrom(untrustedRxPacket(0x4444));
    db->clearHot(); // drops the node and its stamp
    meshtastic_NodeInfoLite *n = db->getOrCreateMeshNode(0x5555);
    TEST_ASSERT_NOT_NULL(n);
    n->last_heard = 0;
    TEST_ASSERT_EQUAL(0, db->getNumOnlineMeshNodes());
}

NDB_TEST_ENTRY void setup()
{
    initializeTestEnvironment();
    db = new NodeDBTestShim();
    nodeDB = db;

    UNITY_BEGIN();
    RUN_TEST(test_online_heardWithUntrustedClockCounts);
    RUN_TEST(test_online_untrustedStampJustInsideWindowCounts);
    RUN_TEST(test_online_untrustedStampAtWindowEndDoesNotCount);
    RUN_TEST(test_online_staleRecordWithoutStampDoesNotCount);
    exit(UNITY_END());
}

NDB_TEST_ENTRY void loop() {}
