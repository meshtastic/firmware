// Unit tests for NextHop direct-message reliability mitigations (landed in meshtastic/firmware#10745):
//   M1 - NodeDB::resolveLastByte / resolveUniqueLastByte (ambiguity-aware last-byte resolution)
//   M2 - NextHopRouter::getNextHop strict-neighbor gate + Router::shouldDecrementHopLimit favorite check
//   M3 - NextHopRouter route-health freshness / failure decay
//   M4 - FloodingRouter::perhapsCancelDupe CLIENT_BASE fill-in for favorited direct neighbors
// Also: perhapsRebroadcast() caches a relay's portnum in RepeatScalingModule only once the radio queue
// takes the copy, so a declined relay cannot evict the cache entry of a packet still queued.
// Also: a route getNextHop() decays is dropped from TrafficManagementModule's next-hop cache as well, so
// the fallback to that cache cannot hand the same hop straight back.
//
// Also NextHopRouter::cancelRelayAnsweredBy() (src/mesh/NextHopRouter.cpp): an overheard ACK/reply to
// someone else's request drops our queued relay of that request and our pending retries of it. A relay
// cannot authenticate the reply (no pairwise key, so no Routing.ack_proof check - see AckProof.h), so the
// contract is that a forged reply can do no more than the original's real recipient could:
//   - it must claim to come from the node the original was addressed to. Without this, any node holding
//     the channel key silences relays of any DM it has overheard just by naming its (from, id);
//   - it never touches a broadcast. A broadcast with want_response draws unicast replies whose request_id
//     names the broadcast; cancelling on one of them kills the flood one ring out;
//   - this holds on every role. A genuine reply cancels a ROUTER's relay too - that is the long-standing
//     airtime saving and is kept - but a third party's must not, or routers are the easiest relay to mute;
//   - only request_id counts: reply_id is chat threading and names nothing in the TX queue.
//
// Time handling: the route-health helpers take `now` as a parameter so the 30-minute TTL logic is
// pure and testable without a clock mock. getNextHop()/sinceLastSeen() use the real native clock;
// we back-date timestamps relative to it, and the unsigned-subtraction age math is rollover-safe.

#include "MeshTypes.h" // before TestUtil.h: provides NodeNum etc.
#include "TestUtil.h"
#include "UptimeClock.h"
#include <unity.h>

#include "airtime.h"
#include "configuration.h"
#include "gps/RTC.h"
#include "memory/MemAudit.h"
#include "mesh/Default.h"
#include "mesh/MeshPacketQueue.h"
#include "mesh/NextHopRouter.h"
#include "mesh/NodeDB.h"
#include "mesh/RadioInterface.h"
#include "mesh/RadioPathService.h"
#include "mesh/ReliableRouter.h"
#include "modules/RepeatScalingModule.h"
#include "modules/RoutingModule.h"
#include "modules/TrafficManagementModule.h"
#include <cstdio>
#include <cstring>
#include <list>
#include <memory>
#include <tuple>
#include <vector>

#define MSG_BUF_LEN 200
#define TEST_MSG_FMT(fmt, ...)                                                                                                   \
    do {                                                                                                                         \
        char _buf[MSG_BUF_LEN];                                                                                                  \
        snprintf(_buf, sizeof(_buf), fmt, __VA_ARGS__);                                                                          \
        TEST_MESSAGE(_buf);                                                                                                      \
    } while (0)

static constexpr NodeNum kLocalNode = 0x11111111; // last byte 0x11
static constexpr NodeNum kRemoteNode = 0x22222222;

#if USERPREFS_BLOCK_POSITION_ON_EVENT_CHANNEL && defined(USERPREFS_CHANNEL_0_PSK)
static constexpr bool kEventPolicyEnabled = true;
#else
static constexpr bool kEventPolicyEnabled = false;
#endif

// ---------------------------------------------------------------------------
// MockNodeDB - inject nodes with controlled last byte, hop distance, age, role, favorite flag.
// ---------------------------------------------------------------------------
class MockNodeDB : public NodeDB
{
  public:
    void clearTestNodes()
    {
        testNodes.clear();
        meshNodes = &testNodes;
        numMeshNodes = 0;
    }

    // ageSecs is how long ago we last heard the node; getTime() returns a large Unix timestamp on
    // native, so getTime()-ageSecs does not underflow for the ranges used here.
    void addNode(NodeNum num, uint8_t hopsAway, bool hasHops, uint32_t ageSecs,
                 meshtastic_Config_DeviceConfig_Role role = meshtastic_Config_DeviceConfig_Role_CLIENT, bool favorite = false,
                 bool ignored = false, uint8_t nextHop = NO_NEXT_HOP_PREFERENCE, bool viaMqtt = false)
    {
        meshtastic_NodeInfoLite node = meshtastic_NodeInfoLite_init_zero;
        node.num = num;
        node.has_hops_away = hasHops;
        node.hops_away = hopsAway;
        node.role = role;
        node.next_hop = nextHop;
        node.last_heard = getTime() - ageSecs;
        nodeInfoLiteSetBit(&node, NODEINFO_BITFIELD_IS_FAVORITE_MASK, favorite);
        nodeInfoLiteSetBit(&node, NODEINFO_BITFIELD_IS_IGNORED_MASK, ignored);
        nodeInfoLiteSetBit(&node, NODEINFO_BITFIELD_HAS_USER_MASK, true);
        nodeInfoLiteSetBit(&node, NODEINFO_BITFIELD_VIA_MQTT_MASK, viaMqtt);
        testNodes.push_back(node);
        meshNodes = &testNodes;
        numMeshNodes = testNodes.size();
    }

    std::vector<meshtastic_NodeInfoLite> testNodes;
};

// ---------------------------------------------------------------------------
// Test shim - expose getNextHop and the route-health helpers; reset health between tests.
// ---------------------------------------------------------------------------
class NextHopRouterTestShim : public NextHopRouter
{
  public:
    using FloodingRouter::perhapsCancelDupe;
    using NextHopRouter::clearRouteHealth;
    using NextHopRouter::findRouteHealth;
    using NextHopRouter::getNextHop;
    using NextHopRouter::getOrAllocRouteHealth;
    using NextHopRouter::isRouteStale;
    using NextHopRouter::noteRouteFailure;
    using NextHopRouter::noteRouteLearned;
    using NextHopRouter::noteRouteSuccess;
    using NextHopRouter::perhapsRebroadcast;
    using NextHopRouter::relayOpaquePacket;
    using Router::shouldDecrementHopLimit; // protected in Router

    PendingPacket *trackForTest(const meshtastic_MeshPacket &packet, uint8_t totalAttempts)
    {
        auto *copy = packetPool.allocCopy(packet);
        TEST_ASSERT_NOT_NULL(copy);
        return startRetransmission(copy, totalAttempts);
    }

    PendingPacket *trackWithDefaultBudgetForTest(const meshtastic_MeshPacket &packet)
    {
        auto *copy = packetPool.allocCopy(packet);
        TEST_ASSERT_NOT_NULL(copy);
        return startRetransmission(copy);
    }

    bool stopForTest(NodeNum from, PacketId id) { return stopRetransmission(from, id); }

    meshtastic_MeshPacket *pendingPacketForTest(NodeNum from, PacketId id)
    {
        PendingPacket *entry = findPendingPacket(from, id);
        return entry ? entry->packet : nullptr;
    }

    void fireNextRetryForTest(NodeNum from, PacketId id)
    {
        PendingPacket *entry = findPendingPacket(from, id);
        TEST_ASSERT_NOT_NULL(entry);
        entry->nextTxMsec = 0;
        doRetransmissions();
    }

    void markOneRetryFiredForTest(NodeNum from, PacketId id)
    {
        PendingPacket *entry = findPendingPacket(from, id);
        TEST_ASSERT_NOT_NULL(entry);
        TEST_ASSERT_GREATER_THAN_UINT8(0, entry->numRetransmissions);
        --entry->numRetransmissions;
    }

    bool filterViaFlooding(const meshtastic_MeshPacket *p) { return FloodingRouter::shouldFilterReceived(p); }
    void sniffViaNextHop(const meshtastic_MeshPacket *p) { NextHopRouter::sniffReceived(p, nullptr); }
    bool filterViaNextHop(const meshtastic_MeshPacket *p) { return NextHopRouter::shouldFilterReceived(p); }

    void clearPendingForTest()
    {
        while (!pending.empty())
            stopRetransmission(pending.begin()->first);
    }

    void resetRouteHealthForTest()
    {
        for (auto &h : routeHealth)
            h = RouteHealth{};
    }
};

// Mirrors RadioLibInterface::send()'s NODENUM_BROADCAST_NO_LORA branch, which
// returns ERRNO_SHOULD_RELEASE without releasing the packet.
class MockRadioInterface : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        sendCount++;
        lastHopLimit = p->hop_limit;
        lastHopStart = p->hop_start;
        sentNextHops.push_back(p->next_hop);
        if (declineAll || p->to == NODENUM_BROADCAST_NO_LORA)
            return ERRNO_SHOULD_RELEASE;

        packetPool.release(p);
        return ERRNO_OK;
    }

    uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) override
    {
        (void)totalPacketLen;
        (void)received;
        return 0;
    }

    bool cancelSending(NodeNum, PacketId) override
    {
        cancelCount++;
        return true;
    }

    void clampToLateRebroadcastWindow(NodeNum, PacketId) override { clampCount++; }

    bool findInTxQueue(NodeNum, PacketId) override { return inTxQueue; }

    int sendCount = 0;
    uint32_t cancelCount = 0;
    uint32_t clampCount = 0;
    bool inTxQueue = false;
    bool declineAll = false;
    uint8_t lastHopLimit = 0;
    uint8_t lastHopStart = 0;
    std::vector<uint8_t> sentNextHops;
};

class CaptureRadioInterface : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        sentPackets.push_back(*p);
        packetPool.release(p);
        return ERRNO_OK;
    }

    bool cancelSending(NodeNum from, PacketId id) override
    {
        (void)from;
        (void)id;
        cancelCount++;
        return false;
    }

    bool findInTxQueue(NodeNum from, PacketId id) override
    {
        (void)from;
        (void)id;
        return false;
    }

    void clampToLateRebroadcastWindow(NodeNum from, PacketId id) override
    {
        (void)from;
        (void)id;
        clampCount++;
    }

    uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) override
    {
        (void)totalPacketLen;
        (void)received;
        return 0;
    }

    void reset()
    {
        sentPackets.clear();
        cancelCount = 0;
        clampCount = 0;
    }

    std::vector<meshtastic_MeshPacket> sentPackets;
    uint32_t cancelCount = 0;
    uint32_t clampCount = 0;
};

// Records what perhapsCancelDupe() asks of the radio queue: drop the queued relay, or move it late.
class DupeQueueRadioInterface : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }

    bool cancelSending(NodeNum, PacketId) override
    {
        cancelCount++;
        return true;
    }

    // The duplicate's packet is always queued here; perhapsCancelDupe() acts only on a queued one
    bool findInTxQueue(NodeNum, PacketId) override { return true; }

    void clampToLateRebroadcastWindow(NodeNum, PacketId) override { clampCount++; }

    uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) override
    {
        (void)totalPacketLen;
        (void)received;
        return 0;
    }

    uint32_t cancelCount = 0;
    uint32_t clampCount = 0;
};

// Cancels against a real MeshPacketQueue, the way RadioLibInterface does, so the addressed-to filter
// under test is the production one.
class QueueRadioInterface : public RadioInterface
{
  public:
    ~QueueRadioInterface() override
    {
        while (meshtastic_MeshPacket *p = txQueue.dequeue())
            packetPool.release(p);
    }

    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }

    bool cancelSending(NodeNum from, PacketId id) override
    {
        cancelCalls++;
        return release(txQueue.remove(from, id));
    }

    bool cancelSendingTo(NodeNum from, PacketId id, NodeNum to) override
    {
        cancelCalls++;
        return release(txQueue.remove(from, id, true, true, 0, to));
    }

    bool findInTxQueue(NodeNum from, PacketId id) override { return txQueue.find(from, id); }

    uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) override
    {
        (void)totalPacketLen;
        (void)received;
        return 0;
    }

    void queueForTest(const meshtastic_MeshPacket &p)
    {
        auto *copy = packetPool.allocCopy(p);
        TEST_ASSERT_NOT_NULL(copy);
        TEST_ASSERT_TRUE(txQueue.enqueue(copy));
    }

    MeshPacketQueue txQueue{4};
    uint32_t cancelCalls = 0;

  private:
    static bool release(meshtastic_MeshPacket *p)
    {
        if (p)
            packetPool.release(p);
        return p != nullptr;
    }
};

class ReliableRouterTestShim : public ReliableRouter
{
  public:
    ReliableRouterTestShim() : ReliableRouter() {}

    size_t pendingCount() const { return pending.size(); }

    void seedRetry(const meshtastic_MeshPacket &p, uint8_t attempts)
    {
        auto *copy = packetPool.allocCopy(p);
        TEST_ASSERT_NOT_NULL(copy);
        startRetransmission(copy, attempts);
    }

    void makeRetryDue(NodeNum from, PacketId id)
    {
        PendingPacket *record = findPendingPacket(from, id);
        TEST_ASSERT_NOT_NULL(record);
        record->nextTxMsec = 0;
    }

    int32_t runDueRetries() { return doRetransmissions(); }
    void sniffForTest(const meshtastic_MeshPacket *p, const meshtastic_Routing *routing)
    {
        ReliableRouter::sniffReceived(p, routing);
    }

    size_t pendingWireSizeForTest(NodeNum from, PacketId id)
    {
        PendingPacket *entry = findPendingPacket(from, id);
        TEST_ASSERT_NOT_NULL(entry);
        return entry->wireSize;
    }

    void implicitAckForTest(const meshtastic_MeshPacket *p) { perhapsAckOurRelayedPacket(p); }

    void clearPendingForTest()
    {
        while (!pending.empty())
            stopRetransmission(pending.begin()->first);
    }
};

class MockRoutingModule : public RoutingModule
{
  public:
    void sendAckNak(meshtastic_Routing_Error err, NodeNum to, PacketId idFrom, ChannelIndex chIndex, uint8_t hopLimit = 0,
                    bool ackWantsAck = false, const meshtastic_MeshPacket *relaySource = nullptr,
                    const RxContext *arrival = nullptr) override
    {
        (void)relaySource;
        (void)arrival;
        ackNaks.emplace_back(err, to, idFrom, chIndex, hopLimit, ackWantsAck);
    }

    std::list<std::tuple<meshtastic_Routing_Error, NodeNum, PacketId, ChannelIndex, uint8_t, bool>> ackNaks;
};

// MockRoutingModule records sendAckNak() and stops, but the real one loops a self-addressed NAK back
// into sniffReceived() inline. Reproduce that so the lifetime bug is reachable from a native test.
class LoopbackRoutingModule : public RoutingModule
{
  public:
    ReliableRouterTestShim *target = nullptr;
    bool enabled = false;
    size_t loopbacks = 0;
    meshtastic_Routing_Error lastError = meshtastic_Routing_Error_NONE;

    void sendAckNak(meshtastic_Routing_Error err, NodeNum to, PacketId idFrom, ChannelIndex chIndex, uint8_t hopLimit = 0,
                    bool ackWantsAck = false, const meshtastic_MeshPacket *relaySource = nullptr,
                    const RxContext *arrival = nullptr) override
    {
        (void)relaySource;
        (void)arrival;
        if (!enabled || target == nullptr)
            return;

        loopbacks++;
        lastError = err;
        meshtastic_MeshPacket nak = meshtastic_MeshPacket_init_zero;
        nak.from = to; // a self-addressed NAK, exactly what abortSendAndNak()/MAX_RETRANSMIT produce
        nak.to = to;
        nak.id = idFrom ^ 0x5A5A5A5A; // any id distinct from the packet being NAKed
        nak.channel = chIndex;
        nak.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        nak.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
        nak.decoded.request_id = idFrom;

        meshtastic_Routing routing = meshtastic_Routing_init_zero;
        routing.error_reason = err;

        target->sniffForTest(&nak, &routing);
    }
};

class ScopedAirTimeFixture
{
  public:
    ScopedAirTimeFixture() : previous(airTime) { airTime = &instance; }
    ~ScopedAirTimeFixture() { airTime = previous; }

  private:
    AirTime instance;
    AirTime *previous;
};

static meshtastic_MeshPacket makeRebroadcastCandidate(NodeNum to)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = kRemoteNode;
    p.to = to;
    p.id = 0x0BADF00D;
    p.hop_start = 3;
    p.hop_limit = 3;
    p.next_hop = NO_NEXT_HOP_PREFERENCE;
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p.encrypted.size = 8;
    return p;
}

static meshtastic_MeshPacket *allocRebroadcastCandidate(NodeNum to)
{
    meshtastic_MeshPacket packet = makeRebroadcastCandidate(to);
    auto *allocated = packetPool.allocCopy(packet);
    TEST_ASSERT_NOT_NULL(allocated);
    return allocated;
}

static MockNodeDB *mockNodeDB = nullptr;
static NextHopRouterTestShim *shim = nullptr;
static ReliableRouterTestShim *reliableShim = nullptr;
static CaptureRadioInterface *nextHopRadio = nullptr;
static CaptureRadioInterface *reliableRadio = nullptr;

/// Send `p` through the router for real - send() encodes it and records the frame as the wire form a
/// relay of ours must carry - and return the frame as it left the radio.
static meshtastic_MeshPacket seedViaSend(const meshtastic_MeshPacket &p)
{
    auto *copy = packetPool.allocCopy(p);
    TEST_ASSERT_NOT_NULL(copy);
    const size_t before = reliableRadio->sentPackets.size();
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, reliableShim->send(copy));
    TEST_ASSERT_EQUAL_MESSAGE(before + 1, reliableRadio->sentPackets.size(), "send() must hand exactly one frame to the radio");
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_encrypted_tag, reliableRadio->sentPackets.back().which_payload_variant);
    return reliableRadio->sentPackets.back();
}
static MockRoutingModule *mockRoutingModule = nullptr;
static std::unique_ptr<ScopedAirTimeFixture> airTimeFixture;
static PacketId nextBehaviorPacketId = 0x70000000;

static MockRadioInterface *installMockIface()
{
    MockRadioInterface *mock = new MockRadioInterface();
    // addInterface replaces and destroys the suite's original capture interface.
    // Clear its borrowed pointer before the next Unity setUp() runs.
    nextHopRadio = nullptr;
    shim->addInterface(std::unique_ptr<RadioInterface>(mock));
    return mock;
}

static DupeQueueRadioInterface *installDupeQueueIface()
{
    DupeQueueRadioInterface *mock = new DupeQueueRadioInterface();
    nextHopRadio = nullptr;
    shim->addInterface(std::unique_ptr<RadioInterface>(mock));
    return mock;
}

static QueueRadioInterface *installQueueIface()
{
    QueueRadioInterface *radio = new QueueRadioInterface();
    nextHopRadio = nullptr; // addInterface destroys the suite's capture interface, as in installMockIface()
    shim->addInterface(std::unique_ptr<RadioInterface>(radio));
    return radio;
}

static constexpr uint32_t TTL = NextHopRouter::ROUTE_TTL_MSEC;
static constexpr uint8_t THRESH = NextHopRouter::ROUTE_FAILURE_THRESHOLD;
static constexpr uint8_t HEALTH_MAX = NextHopRouter::ROUTE_HEALTH_MAX;

// Helper: a decoded packet whose hops-away is `hopsAway`, relayed by last byte `relay`.
static meshtastic_MeshPacket makeRelayedPacket(uint8_t relay, uint8_t hopsAway)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.relay_node = relay;
    p.hop_start = 4;
    p.hop_limit = 4 - hopsAway; // getHopsAway() == hop_start - hop_limit
    return p;
}

static meshtastic_Channel makeBehaviorChannel(meshtastic_Channel_Role role, const char *name)
{
    meshtastic_Channel channel = meshtastic_Channel_init_default;
    channel.has_settings = true;
    channel.role = role;
    channel.settings.has_module_settings = true;
    channel.settings.module_settings.position_precision = 16;
    strncpy(channel.settings.name, name, sizeof(channel.settings.name) - 1);
    return channel;
}

static void configureBehaviorChannels()
{
    memset(&channelFile, 0, sizeof(channelFile));
    channelFile.channels_count = 2;

    meshtastic_Channel eventChannel = makeBehaviorChannel(meshtastic_Channel_Role_PRIMARY, "everyone");
    eventChannel.index = 0;
#ifdef USERPREFS_CHANNEL_0_PSK
    static const uint8_t eventPsk[] = USERPREFS_CHANNEL_0_PSK;
    eventChannel.settings.psk.size = sizeof(eventPsk);
    memcpy(eventChannel.settings.psk.bytes, eventPsk, sizeof(eventPsk));
#endif

    meshtastic_Channel privateChannel = makeBehaviorChannel(meshtastic_Channel_Role_SECONDARY, "private");
    privateChannel.index = 1;
    privateChannel.settings.psk.size = 32;
    memset(privateChannel.settings.psk.bytes, 0xAB, privateChannel.settings.psk.size);

    channelFile.channels[0] = eventChannel;
    channelFile.channels[1] = privateChannel;
    channels.onConfigChanged();
}

static meshtastic_MeshPacket makeBehaviorPacket(meshtastic_PortNum portnum, NodeNum from, NodeNum to, uint8_t channel,
                                                bool wantAck = false)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = from;
    p.to = to;
    p.id = nextBehaviorPacketId++;
    p.channel = channel;
    p.hop_start = 3;
    p.hop_limit = 3;
    p.relay_node = 0x22;
    p.next_hop = NO_NEXT_HOP_PREFERENCE;
    p.want_ack = wantAck;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = portnum;
    return p;
}

static meshtastic_MeshPacket *allocBehaviorPacket(meshtastic_PortNum portnum, NodeNum to, uint8_t channel, bool wantAck)
{
    auto packet = makeBehaviorPacket(portnum, kLocalNode, to, channel, wantAck);
    auto *allocated = packetPool.allocCopy(packet);
    TEST_ASSERT_NOT_NULL(allocated);
    return allocated;
}

static meshtastic_MeshPacket *allocBehaviorPacketFrom(meshtastic_PortNum portnum, NodeNum from, NodeNum to, uint8_t channel,
                                                      bool wantAck = false)
{
    auto packet = makeBehaviorPacket(portnum, from, to, channel, wantAck);
    auto *allocated = packetPool.allocCopy(packet);
    TEST_ASSERT_NOT_NULL(allocated);
    return allocated;
}

void setUp(void)
{
    myNodeInfo.my_node_num = kLocalNode;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;
    config.lora.override_duty_cycle = true;
    config.security.private_key.size = 0;
    owner.is_licensed = false;
    mockNodeDB->clearTestNodes();
    shim->resetRouteHealthForTest();
    shim->clearPendingForTest();
    reliableShim->clearPendingForTest();
    if (nextHopRadio)
        nextHopRadio->reset();
    reliableRadio->reset();
    mockRoutingModule->ackNaks.clear();
    configureBehaviorChannels();
}

// A test that swaps in a stack-local routing module may abort on an assertion before restoring it.
void tearDown(void)
{
    routingModule = mockRoutingModule;
}

// ===========================================================================
// Group 1 - resolveLastByte (M1)
// ===========================================================================

void test_resolve_none_when_empty(void)
{
    ResolvedNode r = mockNodeDB->resolveLastByte(0xAB, true);
    TEST_ASSERT_EQUAL(LastByteResolution::None, r.status);
}

void test_resolve_zero_byte_is_none(void)
{
    // 0 is the NO_RELAY_NODE / NO_NEXT_HOP_PREFERENCE sentinel - never resolves.
    mockNodeDB->addNode(0x22222200, 0, true, 60); // last byte maps to 0xFF, not 0
    TEST_ASSERT_EQUAL(LastByteResolution::None, mockNodeDB->resolveLastByte(0x00, true).status);
    TEST_ASSERT_EQUAL(LastByteResolution::None, mockNodeDB->resolveLastByte(0x00, false).status);
}

void test_resolve_unique_neighbor(void)
{
    mockNodeDB->addNode(0x000005AB, 0, true, 60); // direct, fresh, last byte 0xAB
    ResolvedNode r = mockNodeDB->resolveLastByte(0xAB, true);
    TEST_ASSERT_EQUAL(LastByteResolution::Unique, r.status);
    TEST_ASSERT_EQUAL_HEX32(0x000005AB, r.num);
}

void test_resolve_collision_is_ambiguous(void)
{
    // Birthday collision: two fresh direct neighbors share last byte 0xAB.
    mockNodeDB->addNode(0x000005AB, 0, true, 60);
    mockNodeDB->addNode(0x000006AB, 0, true, 60);
    ResolvedNode r = mockNodeDB->resolveLastByte(0xAB, true);
    TEST_ASSERT_EQUAL(LastByteResolution::Ambiguous, r.status);
    TEST_ASSERT_EQUAL_HEX32(0, r.num); // never silently picks one
}

void test_resolve_strict_excludes_stale(void)
{
    mockNodeDB->addNode(0x000005AB, 0, true, 60);                                // fresh
    mockNodeDB->addNode(0x000006AB, 0, true, NEXTHOP_NEIGHBOR_FRESH_SECS + 100); // stale
    ResolvedNode r = mockNodeDB->resolveLastByte(0xAB, true);
    TEST_ASSERT_EQUAL(LastByteResolution::Unique, r.status);
    TEST_ASSERT_EQUAL_HEX32(0x000005AB, r.num);
}

void test_resolve_strict_excludes_far(void)
{
    mockNodeDB->addNode(0x000005AB, 0, true, 60); // direct neighbor
    mockNodeDB->addNode(0x000006AB, 2, true, 60); // 2 hops away -> not a direct neighbor
    ResolvedNode r = mockNodeDB->resolveLastByte(0xAB, true);
    TEST_ASSERT_EQUAL(LastByteResolution::Unique, r.status);
    TEST_ASSERT_EQUAL_HEX32(0x000005AB, r.num);
}

void test_resolve_lenient_includes_favorite_router(void)
{
    // Unknown hop distance, but a favorite ROUTER: lenient gate accepts, strict gate does not.
    mockNodeDB->addNode(0x000007AB, 0, false, 60, meshtastic_Config_DeviceConfig_Role_ROUTER, /*favorite=*/true);
    TEST_ASSERT_EQUAL(LastByteResolution::Unique, mockNodeDB->resolveLastByte(0xAB, false).status);
    TEST_ASSERT_EQUAL(LastByteResolution::None, mockNodeDB->resolveLastByte(0xAB, true).status);
}

void test_resolve_lenient_collision_favorite_plus_neighbor(void)
{
    mockNodeDB->addNode(0x000007AB, 0, false, 60, meshtastic_Config_DeviceConfig_Role_ROUTER, /*favorite=*/true);
    mockNodeDB->addNode(0x000005AB, 0, true, 60); // direct neighbor, same byte
    TEST_ASSERT_EQUAL(LastByteResolution::Ambiguous, mockNodeDB->resolveLastByte(0xAB, false).status);
}

void test_resolve_skips_self(void)
{
    // A node equal to us (last byte 0x11) must never resolve to ourselves.
    mockNodeDB->addNode(kLocalNode, 0, true, 60);
    TEST_ASSERT_EQUAL(LastByteResolution::None, mockNodeDB->resolveLastByte(0x11, true).status);
}

void test_resolve_skips_ignored(void)
{
    mockNodeDB->addNode(0x000005AB, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, false, /*ignored=*/true);
    TEST_ASSERT_EQUAL(LastByteResolution::None, mockNodeDB->resolveLastByte(0xAB, true).status);
}

void test_resolve_0x00_maps_to_0xFF_and_collides(void)
{
    // getLastByteOfNodeNum() maps ...00 -> 0xFF, so a ...00 node and a ...FF node collide on 0xFF.
    TEST_ASSERT_EQUAL_HEX8(0xFF, mockNodeDB->getLastByteOfNodeNum(0x11111100));
    mockNodeDB->addNode(0x11111100, 0, true, 60); // last byte 0xFF (remapped)
    TEST_ASSERT_EQUAL(LastByteResolution::Unique, mockNodeDB->resolveLastByte(0xFF, true).status);
    mockNodeDB->addNode(0x222222FF, 0, true, 60); // genuine ...FF
    TEST_ASSERT_EQUAL(LastByteResolution::Ambiguous, mockNodeDB->resolveLastByte(0xFF, true).status);
}

void test_resolve_unique_helper(void)
{
    mockNodeDB->addNode(0x000005AB, 0, true, 60);
    NodeNum out = 0;
    TEST_ASSERT_TRUE(mockNodeDB->resolveUniqueLastByte(0xAB, true, &out));
    TEST_ASSERT_EQUAL_HEX32(0x000005AB, out);
    mockNodeDB->addNode(0x000006AB, 0, true, 60); // create collision
    TEST_ASSERT_FALSE(mockNodeDB->resolveUniqueLastByte(0xAB, true));
}

// ===========================================================================
// Group 2 - getNextHop (M2 send-path gate + M3 decay)
// ===========================================================================

static constexpr NodeNum DEST = 0x000000B0; // DM destination (last byte 0xB0, distinct from 0xAB)

void test_getnexthop_unique_returns_byte(void)
{
    mockNodeDB->addNode(DEST, 2, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, false, false, /*nextHop=*/0xAB);
    mockNodeDB->addNode(0x000005AB, 0, true, 60); // unique fresh neighbor with byte 0xAB
    auto nh = shim->getNextHop(DEST, /*relay=*/0x11);
    TEST_ASSERT_TRUE(nh.has_value());
    TEST_ASSERT_EQUAL_HEX8(0xAB, nh.value());
}

void test_getnexthop_ambiguous_floods(void)
{
    mockNodeDB->addNode(DEST, 2, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, false, false, /*nextHop=*/0xAB);
    mockNodeDB->addNode(0x000005AB, 0, true, 60);
    mockNodeDB->addNode(0x000006AB, 0, true, 60); // collision -> ambiguous
    TEST_ASSERT_FALSE(shim->getNextHop(DEST, 0x11).has_value());
}

void test_getnexthop_vanished_neighbor_floods(void)
{
    mockNodeDB->addNode(DEST, 2, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, false, false, /*nextHop=*/0xAB);
    // The only 0xAB node is stale -> strict gate yields None -> flood.
    mockNodeDB->addNode(0x000005AB, 0, true, NEXTHOP_NEIGHBOR_FRESH_SECS + 100);
    TEST_ASSERT_FALSE(shim->getNextHop(DEST, 0x11).has_value());
}

void test_getnexthop_split_horizon_floods(void)
{
    mockNodeDB->addNode(DEST, 2, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, false, false, /*nextHop=*/0xAB);
    mockNodeDB->addNode(0x000005AB, 0, true, 60);
    // relay_node == stored next_hop -> don't send it back the way it came.
    TEST_ASSERT_FALSE(shim->getNextHop(DEST, /*relay=*/0xAB).has_value());
}

void test_getnexthop_broadcast_is_nullopt(void)
{
    TEST_ASSERT_FALSE(shim->getNextHop(NODENUM_BROADCAST, 0x11).has_value());
}

void test_getnexthop_decays_stale_route(void)
{
    mockNodeDB->addNode(DEST, 2, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, false, false, /*nextHop=*/0xAB);
    mockNodeDB->addNode(0x000005AB, 0, true, 60); // a valid unique neighbor exists...
    // ...but the health record is older than the TTL, so the route should decay to flooding.
    shim->noteRouteLearned(DEST, 0xAB, millis() - (TTL + 5000));
    TEST_ASSERT_FALSE(shim->getNextHop(DEST, 0x11).has_value());
    // Decay also clears the persisted next_hop and the RAM health record.
    TEST_ASSERT_EQUAL_HEX8(NO_NEXT_HOP_PREFERENCE, mockNodeDB->getMeshNode(DEST)->next_hop);
    TEST_ASSERT_NULL(shim->findRouteHealth(DEST));
}

#if HAS_TRAFFIC_MANAGEMENT
// Under test: the stale-route branch of NextHopRouter::getNextHop() in src/mesh/NextHopRouter.cpp, with a
// TrafficManagementModule installed as it is on every default build. A learned hop then lives in two
// places: NodeInfoLite.next_hop and that module's cache, which sniffReceived() writes on every learn and
// getNextHop() falls back to when the NodeDB entry yields no hop. A route that goes stale must leave both.
// The health record that aged it is cleared with it, so a hop left in the cache is returned by the very
// next lookup and nothing can age it again: the 30 minute TTL and the failure threshold would cost one
// flooded packet and then stop working, until a last-retry reset happened to clear the hop. These cases
// install a module, which no other case here does, because without one the stale hop has nowhere to come
// back from and the regression cannot show.
struct StaleRouteDecay {
    uint8_t hintWhenLearned;               // cache byte before any lookup
    std::optional<uint8_t> decaying;       // the lookup that finds the route stale
    uint8_t hintAfterDecay;                // cache byte once that lookup has returned
    std::optional<uint8_t> next;           // the lookup after it, for the same destination
    std::optional<uint8_t> fromCacheAlone; // one more, after the hop is put back in the cache and nowhere else
};

// Returns what was seen instead of asserting it: the module has to be uninstalled and destroyed first,
// because a failed assertion longjmps out and would leave the global and the module list pointing at it.
static StaleRouteDecay decayStaleRouteWithHintCache()
{
    mockNodeDB->addNode(DEST, 2, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, false, false, /*nextHop=*/0xAB);
    mockNodeDB->addNode(0x000005AB, 0, true, 60); // the one fresh neighbor with byte 0xAB, so a cached 0xAB is usable
    shim->noteRouteLearned(DEST, 0xAB, millis() - (TTL + 5000));

    auto *cache = new TrafficManagementModule();
    trafficManagementModule = cache;
    cache->setNextHop(DEST, 0xAB); // as sniffReceived() does when it learns the hop

    StaleRouteDecay seen;
    seen.hintWhenLearned = cache->getNextHopHint(DEST);
    seen.decaying = shim->getNextHop(DEST, 0x11);
    seen.hintAfterDecay = cache->getNextHopHint(DEST);
    seen.next = shim->getNextHop(DEST, 0x11);
    cache->setNextHop(DEST, 0xAB); // back in the cache alone, for the control case
    seen.fromCacheAlone = shim->getNextHop(DEST, 0x11);

    trafficManagementModule = nullptr;
    delete cache;
    return seen;
}

void test_getnexthop_decay_clears_tmm_hint(void)
{
    const StaleRouteDecay seen = decayStaleRouteWithHintCache();
    TEST_ASSERT_EQUAL_HEX8_MESSAGE(0xAB, seen.hintWhenLearned, "fixture: the cache must hold the hop before the decay");
    TEST_ASSERT_FALSE_MESSAGE(seen.decaying.has_value(), "fixture: the stale route must decay on the first lookup");
    TEST_ASSERT_EQUAL_HEX8_MESSAGE(NO_NEXT_HOP_PREFERENCE, seen.hintAfterDecay,
                                   "the decayed hop is still in the traffic-management cache");
}

void test_getnexthop_decayed_route_stays_dropped_with_tmm_cache(void)
{
    const StaleRouteDecay seen = decayStaleRouteWithHintCache();
    TEST_ASSERT_EQUAL_HEX8_MESSAGE(0xAB, seen.hintWhenLearned, "fixture: the cache must hold the hop before the decay");
    TEST_ASSERT_FALSE_MESSAGE(seen.decaying.has_value(), "fixture: the stale route must decay on the first lookup");
    TEST_ASSERT_EQUAL_HEX8_MESSAGE(NO_NEXT_HOP_PREFERENCE, seen.next.value_or(NO_NEXT_HOP_PREFERENCE),
                                   "the decayed hop came back on the next lookup");
}

// Control: a hop that the cache alone holds is served by the same lookup. So the empty lookup above means
// the decayed hop was gone, not that this fixture could never serve one, and a change that kept the route
// dropped by no longer consulting the cache would fail here.
void test_getnexthop_serves_hop_held_only_in_tmm_cache(void)
{
    const StaleRouteDecay seen = decayStaleRouteWithHintCache();
    TEST_ASSERT_EQUAL_HEX8(0xAB, seen.fromCacheAlone.value_or(NO_NEXT_HOP_PREFERENCE));
}
#endif // HAS_TRAFFIC_MANAGEMENT

// ===========================================================================
// Group 3 - route-health helpers (M3)
// ===========================================================================

void test_health_fresh_not_stale(void)
{
    shim->noteRouteLearned(DEST, 0xAB, 1000);
    RouteHealth *h = shim->findRouteHealth(DEST);
    TEST_ASSERT_NOT_NULL(h);
    TEST_ASSERT_FALSE(shim->isRouteStale(*h, 1000 + TTL - 1));
}

void test_health_ttl_expiry(void)
{
    shim->noteRouteLearned(DEST, 0xAB, 1000);
    RouteHealth *h = shim->findRouteHealth(DEST);
    TEST_ASSERT_TRUE(shim->isRouteStale(*h, 1000 + TTL)); // boundary is inclusive (>=)
}

void test_health_ttl_rollover_safe(void)
{
    const uint32_t learnAt = 0xFFFFFFFFu - 1000; // learned just before the millis() rollover
    shim->noteRouteLearned(DEST, 0xAB, learnAt);
    RouteHealth *h = shim->findRouteHealth(DEST);
    // 1500 ms later (wrapped to now=500): unsigned subtraction yields ~1500 ms, not "stale".
    TEST_ASSERT_FALSE(shim->isRouteStale(*h, 500));
}

void test_health_failure_threshold(void)
{
    shim->noteRouteLearned(DEST, 0xAB, 1000);
    for (uint8_t i = 1; i < THRESH; i++)
        shim->noteRouteFailure(DEST);
    TEST_ASSERT_FALSE(shim->isRouteStale(*shim->findRouteHealth(DEST), 1000)); // THRESH-1 failures: ok
    shim->noteRouteFailure(DEST);
    TEST_ASSERT_TRUE(shim->isRouteStale(*shim->findRouteHealth(DEST), 1000)); // THRESH failures: stale
}

void test_health_success_resets_failures(void)
{
    shim->noteRouteLearned(DEST, 0xAB, 1000);
    shim->noteRouteFailure(DEST);
    shim->noteRouteFailure(DEST);
    shim->noteRouteSuccess(DEST, 2000);
    RouteHealth *h = shim->findRouteHealth(DEST);
    TEST_ASSERT_EQUAL_UINT8(0, h->consecutiveFailures);
    TEST_ASSERT_FALSE(shim->isRouteStale(*h, 2000));
}

void test_health_relearn_same_hop_keeps_failures(void)
{
    // Anti-flap: an asymmetric reverse path re-teaching the same dead hop must not reset failures.
    shim->noteRouteLearned(DEST, 0xAB, 1000);
    shim->noteRouteFailure(DEST);
    shim->noteRouteFailure(DEST);
    shim->noteRouteLearned(DEST, 0xAB, 2000); // same hop
    TEST_ASSERT_EQUAL_UINT8(2, shim->findRouteHealth(DEST)->consecutiveFailures);
}

void test_health_relearn_new_hop_resets_failures(void)
{
    shim->noteRouteLearned(DEST, 0xAB, 1000);
    shim->noteRouteFailure(DEST);
    shim->noteRouteFailure(DEST);
    shim->noteRouteLearned(DEST, 0xCD, 2000); // genuinely new hop -> clean slate
    RouteHealth *h = shim->findRouteHealth(DEST);
    TEST_ASSERT_EQUAL_UINT8(0, h->consecutiveFailures);
    TEST_ASSERT_EQUAL_HEX8(0xCD, h->lastNextHop);
}

void test_health_failure_without_record_is_noop(void)
{
    shim->noteRouteFailure(DEST); // no record yet
    TEST_ASSERT_NULL(shim->findRouteHealth(DEST));
}

void test_health_clear(void)
{
    shim->noteRouteLearned(DEST, 0xAB, 1000);
    TEST_ASSERT_NOT_NULL(shim->findRouteHealth(DEST));
    shim->clearRouteHealth(DEST);
    TEST_ASSERT_NULL(shim->findRouteHealth(DEST));
}

void test_health_lru_eviction_bounds_table(void)
{
    // Fill every slot with increasing learn times, then add one more: the oldest must be evicted.
    for (uint8_t i = 0; i < HEALTH_MAX; i++)
        shim->noteRouteLearned(0x1000 + i, 0xAB, 1000 + (uint32_t)i * 1000);
    NodeNum oldest = 0x1000;
    TEST_ASSERT_NOT_NULL(shim->findRouteHealth(oldest));
    shim->noteRouteLearned(0x2000, 0xAB, 1000 + (uint32_t)HEALTH_MAX * 1000); // overflow
    TEST_ASSERT_NULL(shim->findRouteHealth(oldest));                          // evicted
    TEST_ASSERT_NOT_NULL(shim->findRouteHealth(0x2000));                      // newest present
}

// A stamp of 0 is the empty-slot marker, so an arm landing on the wrap tick must be normalized:
// getOrAllocRouteHealth() would otherwise read the slot as ever-older and evict it first.
void test_health_learn_never_stores_zero_sentinel(void)
{
    shim->noteRouteLearned(DEST, 0xAB, 0); // learned exactly on the wrap tick
    RouteHealth *h = shim->findRouteHealth(DEST);
    TEST_ASSERT_NOT_NULL(h);
    TEST_ASSERT_NOT_EQUAL_UINT32(0u, h->learnedAtMsec);
}

void test_health_success_never_stores_zero_sentinel(void)
{
    shim->noteRouteLearned(DEST, 0xAB, 1000);
    shim->noteRouteSuccess(DEST, 0); // refreshed exactly on the wrap tick
    RouteHealth *h = shim->findRouteHealth(DEST);
    TEST_ASSERT_NOT_NULL(h);
    TEST_ASSERT_NOT_EQUAL_UINT32(0u, h->learnedAtMsec);
}

// ===========================================================================
// Group 4 - shouldDecrementHopLimit favorite-router resolution (M2, site 4)
// ===========================================================================

void test_hoplimit_preserve_unique_favorite_router(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    mockNodeDB->addNode(0x000007AB, 0, true, 60, meshtastic_Config_DeviceConfig_Role_ROUTER, /*favorite=*/true);
    meshtastic_MeshPacket p = makeRelayedPacket(/*relay=*/0xAB, /*hopsAway=*/1);
    TEST_ASSERT_FALSE(shim->shouldDecrementHopLimit(&p)); // preserve
}

void test_hoplimit_decrement_on_colliding_favorites(void)
{
    // Headline regression: two favorite routers share the relay byte -> ambiguous -> decrement
    // (the old "first NodeDB match wins" scan would non-deterministically preserve).
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    mockNodeDB->addNode(0x000007AB, 0, true, 60, meshtastic_Config_DeviceConfig_Role_ROUTER, /*favorite=*/true);
    mockNodeDB->addNode(0x000008AB, 0, true, 60, meshtastic_Config_DeviceConfig_Role_ROUTER, /*favorite=*/true);
    meshtastic_MeshPacket p = makeRelayedPacket(0xAB, 1);
    TEST_ASSERT_TRUE(shim->shouldDecrementHopLimit(&p)); // decrement
}

void test_hoplimit_decrement_when_resolved_not_favorite(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    mockNodeDB->addNode(0x000007AB, 0, true, 60, meshtastic_Config_DeviceConfig_Role_ROUTER, /*favorite=*/false);
    meshtastic_MeshPacket p = makeRelayedPacket(0xAB, 1);
    TEST_ASSERT_TRUE(shim->shouldDecrementHopLimit(&p)); // unique but not a favorite -> decrement
}

// shouldDecrementHopLimit() in src/mesh/Router.cpp resolves relay_node among fresh direct neighbors before it widens to
// favorites and routers further out. The relay was heard over the air, so a node two hops away cannot have sent this
// copy, and must not cost a favorite router's free hop just by sharing its last byte. Before the direct-neighbor pass,
// any such collision made the wide resolution ambiguous and every packet the favorite relayed was charged a hop.
void test_hoplimit_preserve_favorite_neighbor_over_far_router_with_same_byte(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    mockNodeDB->addNode(0x000007AB, 0, true, 60, meshtastic_Config_DeviceConfig_Role_ROUTER, /*favorite=*/true);
    mockNodeDB->addNode(0x000009AB, 2, true, 60, meshtastic_Config_DeviceConfig_Role_ROUTER); // two hops out, same byte
    meshtastic_MeshPacket p = makeRelayedPacket(0xAB, 1);
    TEST_ASSERT_FALSE(shim->shouldDecrementHopLimit(&p));
}

// The other side of the direct-neighbor pass: when the one neighbor with the byte is not a favorite router, that
// neighbor is taken as the relay and the hop is charged, even though a favorite router further out shares the byte.
// Preferring the favorite here would hand a free hop to any neighbor that collides with one.
void test_hoplimit_decrement_when_neighbor_with_byte_is_not_favorite(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    mockNodeDB->addNode(0x000007AB, 0, false, 60, meshtastic_Config_DeviceConfig_Role_ROUTER, /*favorite=*/true);
    mockNodeDB->addNode(0x000005AB, 0, true, 60); // direct neighbor, plain CLIENT
    meshtastic_MeshPacket p = makeRelayedPacket(0xAB, 1);
    TEST_ASSERT_TRUE(shim->shouldDecrementHopLimit(&p));
}

// A favorite router whose hop distance is unknown is no direct neighbor as far as NodeDB knows, so the direct pass
// finds nothing. The wide pass must still run and keep its free hop, as it did before the direct pass was added.
void test_hoplimit_preserve_favorite_router_of_unknown_distance(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    mockNodeDB->addNode(0x000007AB, 0, false, 60, meshtastic_Config_DeviceConfig_Role_ROUTER, /*favorite=*/true);
    meshtastic_MeshPacket p = makeRelayedPacket(0xAB, 1);
    TEST_ASSERT_FALSE(shim->shouldDecrementHopLimit(&p));
}

// ===========================================================================
// Group 4b - CLIENT_BASE duplicate handling for favorited direct neighbors (M4)
//
// FloodingRouter::perhapsCancelDupe() and FloodingRouter::favoriteMayHaveMissedBroadcast() in
// src/mesh/FloodingRouter.cpp: a CLIENT_BASE serves weaker non-infrastructure favorites that may
// only hear the base. When the base hears another node relay a broadcast first, it moves its
// queued relay to the late window until every direct RF client favorite has unambiguously relayed
// on either the current duplicate or an earlier duplicate recorded in PacketHistory.
//
// Excluded from fill-in: ROUTER, ROUTER_LATE, and CLIENT_BASE favorites (commonly favorited at
// hops_away == 0 for Zero-Cost Hops), via_mqtt favorites (MQTT preserves hop_limit == hop_start
// and would otherwise masquerade as direct RF neighbors), and hops_away != 0 favorites. Our own
// relay byte recorded by PacketHistory must never satisfy a favorite that shares the same last
// byte, because resolveLastByte() skips self.
//
// Regressions guarded: favorites starved of channel traffic (fill-in lost), Zero-Cost-Hops
// infrastructure favorites turning CLIENT_BASE into a full-time ROUTER_LATE on every broadcast,
// MQTT-only nodes triggering RF fill-in, multi-favorite broadcasts never canceling after all
// favorites relay across consecutive duplicates, a self/favorite last-byte collision falsely
// canceling via our own PacketHistory entry, or fill-in leaking into other roles or DMs.
// ===========================================================================

static constexpr NodeNum kFavoriteNeighbor = 0x000033CC; // last byte 0xCC
static constexpr uint8_t kOutdoorRelay = 0x44;

static meshtastic_MeshPacket makeDupeHeardFrom(uint8_t relay, NodeNum to = NODENUM_BROADCAST)
{
    meshtastic_MeshPacket p = makeRebroadcastCandidate(to);
    p.relay_node = relay;
    p.hop_limit = 2;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    return p;
}

void test_clientBase_outdoor_dupe_fills_in_for_favorite_neighbor(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(kFavoriteNeighbor, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/true);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    meshtastic_MeshPacket dupe = makeDupeHeardFrom(kOutdoorRelay);
    shim->perhapsCancelDupe(&dupe);

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radio->cancelCount, "relay must not be dropped while the favorite may lack it");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radio->clampCount, "relay must move to the late window");
}

void test_clientBase_dupe_relayed_by_favorite_cancels(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(kFavoriteNeighbor, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/true);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    meshtastic_MeshPacket dupe = makeDupeHeardFrom(0xCC);
    shim->perhapsCancelDupe(&dupe);

    TEST_ASSERT_EQUAL_UINT32(1, radio->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(0, radio->clampCount);
}

// One favorite relaying the packet says nothing about the other, so the base must still fill in.
// Both NodeDB orders, so the outcome cannot depend on which favorite the scan meets first.
static constexpr NodeNum kSecondFavoriteNeighbor = 0x000066DD; // last byte 0xDD

static void expectFillInWhenOneOfTwoFavoritesRelayed(NodeNum firstAdded, NodeNum secondAdded)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(firstAdded, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/true);
    mockNodeDB->addNode(secondAdded, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/true);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    meshtastic_MeshPacket dupe = makeDupeHeardFrom(0xCC); // relayed by kFavoriteNeighbor only
    shim->perhapsCancelDupe(&dupe);

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radio->cancelCount, "the other favorite may still lack the packet");
    TEST_ASSERT_EQUAL_UINT32(1, radio->clampCount);
}

void test_clientBase_one_of_two_favorites_relayed_fills_in(void)
{
    expectFillInWhenOneOfTwoFavoritesRelayed(kFavoriteNeighbor, kSecondFavoriteNeighbor);
}

void test_clientBase_one_of_two_favorites_relayed_fills_in_reversed(void)
{
    expectFillInWhenOneOfTwoFavoritesRelayed(kSecondFavoriteNeighbor, kFavoriteNeighbor);
}

void test_clientBase_ambiguous_favorite_byte_fills_in(void)
{
    // A non-favorite neighbor shares 0xCC, so the duplicate does not prove the favorite has the packet.
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(kFavoriteNeighbor, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/true);
    mockNodeDB->addNode(0x000055CC, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/false);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    meshtastic_MeshPacket dupe = makeDupeHeardFrom(0xCC);
    shim->perhapsCancelDupe(&dupe);

    TEST_ASSERT_EQUAL_UINT32(0, radio->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(1, radio->clampCount);
}

void test_clientBase_distant_favorite_keeps_cancel(void)
{
    // A client favorite two hops away is not a direct neighbor served by our fill-in.
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(kFavoriteNeighbor, 2, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/true);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    meshtastic_MeshPacket dupe = makeDupeHeardFrom(kOutdoorRelay);
    shim->perhapsCancelDupe(&dupe);

    TEST_ASSERT_EQUAL_UINT32(1, radio->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(0, radio->clampCount);
}

void test_clientBase_direct_favorite_router_keeps_cancel(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(kFavoriteNeighbor, 0, true, 60, meshtastic_Config_DeviceConfig_Role_ROUTER, /*favorite=*/true);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    meshtastic_MeshPacket dupe = makeDupeHeardFrom(kOutdoorRelay);
    shim->perhapsCancelDupe(&dupe);

    TEST_ASSERT_EQUAL_UINT32(1, radio->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(0, radio->clampCount);
}

void test_clientBase_direct_favorite_router_late_keeps_cancel(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(kFavoriteNeighbor, 0, true, 60, meshtastic_Config_DeviceConfig_Role_ROUTER_LATE, /*favorite=*/true);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    meshtastic_MeshPacket dupe = makeDupeHeardFrom(kOutdoorRelay);
    shim->perhapsCancelDupe(&dupe);

    TEST_ASSERT_EQUAL_UINT32(1, radio->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(0, radio->clampCount);
}

void test_clientBase_direct_favorite_client_base_keeps_cancel(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(kFavoriteNeighbor, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, /*favorite=*/true);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    meshtastic_MeshPacket dupe = makeDupeHeardFrom(kOutdoorRelay);
    shim->perhapsCancelDupe(&dupe);

    TEST_ASSERT_EQUAL_UINT32(1, radio->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(0, radio->clampCount);
}

void test_clientBase_two_direct_favorite_routers_keep_cancel(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(kFavoriteNeighbor, 0, true, 60, meshtastic_Config_DeviceConfig_Role_ROUTER, /*favorite=*/true);
    mockNodeDB->addNode(kSecondFavoriteNeighbor, 0, true, 60, meshtastic_Config_DeviceConfig_Role_ROUTER, /*favorite=*/true);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    meshtastic_MeshPacket dupe = makeDupeHeardFrom(kOutdoorRelay);
    shim->perhapsCancelDupe(&dupe);

    TEST_ASSERT_EQUAL_UINT32(1, radio->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(0, radio->clampCount);
}

void test_clientBase_mqtt_direct_favorite_keeps_cancel(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(kFavoriteNeighbor, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/true,
                        /*ignored=*/false, NO_NEXT_HOP_PREFERENCE, /*viaMqtt=*/true);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    meshtastic_MeshPacket dupe = makeDupeHeardFrom(kOutdoorRelay);
    shim->perhapsCancelDupe(&dupe);

    TEST_ASSERT_EQUAL_UINT32(1, radio->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(0, radio->clampCount);
}

static void expectCancelOnSecondFavoriteSequentialDupe(NodeNum firstAdded, NodeNum secondAdded)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(firstAdded, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/true);
    mockNodeDB->addNode(secondAdded, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/true);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    // Fresh PacketId because shim's PacketHistory persists across tests in this suite.
    meshtastic_MeshPacket orig = makeRebroadcastCandidate(NODENUM_BROADCAST);
    orig.id = nextBehaviorPacketId++;
    orig.relay_node = 0x22;
    orig.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;

    TEST_ASSERT_FALSE(shim->filterViaFlooding(&orig));
    meshtastic_MeshPacket *relayed = packetPool.allocCopy(orig); // the relay copy is only made from a pool packet
    TEST_ASSERT_NOT_NULL(relayed);
    TEST_ASSERT_TRUE(shim->perhapsRebroadcast(relayed));
    packetPool.release(relayed);

    meshtastic_MeshPacket dupe1 = orig;
    dupe1.relay_node = 0xCC;
    dupe1.hop_limit = orig.hop_limit - 1;
    TEST_ASSERT_TRUE(shim->filterViaFlooding(&dupe1));
    TEST_ASSERT_EQUAL_UINT32(0, radio->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(1, radio->clampCount);

    meshtastic_MeshPacket dupe2 = orig;
    dupe2.relay_node = 0xDD;
    dupe2.hop_limit = orig.hop_limit - 1;
    TEST_ASSERT_TRUE(shim->filterViaFlooding(&dupe2));
    TEST_ASSERT_EQUAL_UINT32(1, radio->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(1, radio->clampCount);
}

void test_clientBase_two_favorites_sequential_dupes_cancel_on_second(void)
{
    expectCancelOnSecondFavoriteSequentialDupe(kFavoriteNeighbor, kSecondFavoriteNeighbor);
}

void test_clientBase_two_favorites_sequential_dupes_cancel_on_second_reversed(void)
{
    expectCancelOnSecondFavoriteSequentialDupe(kSecondFavoriteNeighbor, kFavoriteNeighbor);
}

void test_clientBase_self_byte_collision_does_not_cancel_from_own_history(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    // Shares last byte 0x11 with kLocalNode (0x11111111).
    mockNodeDB->addNode(0x00003311, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/true);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    meshtastic_MeshPacket orig = makeRebroadcastCandidate(NODENUM_BROADCAST);
    orig.id = nextBehaviorPacketId++;
    orig.relay_node = 0x22;
    orig.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;

    TEST_ASSERT_FALSE(shim->filterViaFlooding(&orig));
    meshtastic_MeshPacket *relayed = packetPool.allocCopy(orig); // the relay copy is only made from a pool packet
    TEST_ASSERT_NOT_NULL(relayed);
    TEST_ASSERT_TRUE(shim->perhapsRebroadcast(relayed));
    packetPool.release(relayed);

    meshtastic_MeshPacket dupe = orig;
    dupe.relay_node = kOutdoorRelay;
    dupe.hop_limit = orig.hop_limit - 1;
    TEST_ASSERT_TRUE(shim->filterViaFlooding(&dupe));
    TEST_ASSERT_EQUAL_UINT32(0, radio->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(1, radio->clampCount);
}

void test_clientBase_self_favorite_keeps_cancel(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(kLocalNode, 0, true, 0, meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, /*favorite=*/true);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    meshtastic_MeshPacket dupe = makeDupeHeardFrom(kOutdoorRelay);
    shim->perhapsCancelDupe(&dupe);

    TEST_ASSERT_EQUAL_UINT32(1, radio->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(0, radio->clampCount);
}

void test_clientBase_direct_message_keeps_cancel(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(kFavoriteNeighbor, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/true);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    meshtastic_MeshPacket dupe = makeDupeHeardFrom(kOutdoorRelay, /*to=*/0x00007777);
    shim->perhapsCancelDupe(&dupe);

    TEST_ASSERT_EQUAL_UINT32(1, radio->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(0, radio->clampCount);
}

void test_client_role_ignores_favorite_neighbor(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    mockNodeDB->addNode(kFavoriteNeighbor, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/true);
    DupeQueueRadioInterface *radio = installDupeQueueIface();

    meshtastic_MeshPacket dupe = makeDupeHeardFrom(kOutdoorRelay);
    shim->perhapsCancelDupe(&dupe);

    TEST_ASSERT_EQUAL_UINT32(1, radio->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(0, radio->clampCount);
}

// ===========================================================================
// Group 5 - event-coordinate routing behavior
// ===========================================================================

void test_eventPolicy_reliableOriginSendSuppressesTxAndPending(void)
{
    ErrorCode result = reliableShim->send(
        allocBehaviorPacket(meshtastic_PortNum_WAYPOINT_APP, NODENUM_BROADCAST, /*event channel=*/0, /*wantAck=*/true));

    if (kEventPolicyEnabled) {
        TEST_ASSERT_EQUAL_INT(meshtastic_Routing_Error_NOT_AUTHORIZED, result);
        TEST_ASSERT_EQUAL_UINT32(0, reliableRadio->sentPackets.size());
        TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
    } else {
        TEST_ASSERT_EQUAL_INT(ERRNO_OK, result);
        TEST_ASSERT_EQUAL_UINT32(1, reliableRadio->sentPackets.size());
        TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
    }
}

void test_eventPolicy_reliablePrivateCoordinateStillSends(void)
{
    ErrorCode result = reliableShim->send(
        allocBehaviorPacket(meshtastic_PortNum_WAYPOINT_APP, NODENUM_BROADCAST, /*private channel=*/1, /*wantAck=*/true));

    TEST_ASSERT_EQUAL_INT(ERRNO_OK, result);
    TEST_ASSERT_EQUAL_UINT32(1, reliableRadio->sentPackets.size());
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
}

void test_eventPolicy_floodingDuplicateSuppressesCoordinateButRelaysText(void)
{
    mockNodeDB->addNode(kRemoteNode, 0, true, 0);
    meshtastic_MeshPacket *coordinate =
        allocBehaviorPacketFrom(meshtastic_PortNum_WAYPOINT_APP, kRemoteNode, NODENUM_BROADCAST, 0);
    TEST_ASSERT_FALSE(shim->filterViaFlooding(coordinate));
    TEST_ASSERT_TRUE(shim->filterViaFlooding(coordinate));
    packetPool.release(coordinate);
    TEST_ASSERT_EQUAL_UINT32(kEventPolicyEnabled ? 0 : 1, nextHopRadio->sentPackets.size());

    nextHopRadio->reset();
    meshtastic_MeshPacket *text = allocBehaviorPacketFrom(meshtastic_PortNum_TEXT_MESSAGE_APP, kRemoteNode, NODENUM_BROADCAST, 0);
    TEST_ASSERT_FALSE(shim->filterViaFlooding(text));
    TEST_ASSERT_TRUE(shim->filterViaFlooding(text));
    packetPool.release(text);
    TEST_ASSERT_EQUAL_UINT32(1, nextHopRadio->sentPackets.size());
}

// A node's second radio delivers as TRANSPORT_LORA_ALT1. Its duplicates end a pending relay like the first radio's do.
void test_nextHop_duplicateOnTheSecondRadioStopsTheRetry(void)
{
    mockNodeDB->addNode(kRemoteNode, 0, true, 0);
    meshtastic_MeshPacket *p = allocBehaviorPacketFrom(meshtastic_PortNum_TEXT_MESSAGE_APP, kRemoteNode, kRemoteNode + 1, 0);
    p->transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA_ALT1;
    TEST_ASSERT_FALSE(shim->filterViaNextHop(p));
    shim->trackForTest(*p, 3);
    const uint32_t before = shim->rxDupe;
    TEST_ASSERT_TRUE(shim->filterViaNextHop(p));
    TEST_ASSERT_EQUAL_UINT32(before + 1, shim->rxDupe);
    TEST_ASSERT_NULL(shim->pendingPacketForTest(p->from, p->id));
    packetPool.release(p);
}

void test_eventPolicy_nextHopDuplicateSuppressesEventButRelaysPrivateCoordinate(void)
{
    mockNodeDB->addNode(kRemoteNode, 0, true, 0);
    meshtastic_MeshPacket *eventCoordinate =
        allocBehaviorPacketFrom(meshtastic_PortNum_WAYPOINT_APP, kRemoteNode, NODENUM_BROADCAST, 0);
    TEST_ASSERT_FALSE(shim->filterViaNextHop(eventCoordinate));
    TEST_ASSERT_TRUE(shim->filterViaNextHop(eventCoordinate));
    packetPool.release(eventCoordinate);
    TEST_ASSERT_EQUAL_UINT32(kEventPolicyEnabled ? 0 : 1, nextHopRadio->sentPackets.size());

    nextHopRadio->reset();
    meshtastic_MeshPacket *privateCoordinate =
        allocBehaviorPacketFrom(meshtastic_PortNum_WAYPOINT_APP, kRemoteNode, NODENUM_BROADCAST, 1);
    TEST_ASSERT_FALSE(shim->filterViaNextHop(privateCoordinate));
    TEST_ASSERT_TRUE(shim->filterViaNextHop(privateCoordinate));
    packetPool.release(privateCoordinate);
    TEST_ASSERT_EQUAL_UINT32(1, nextHopRadio->sentPackets.size());
}

void test_eventPolicy_repeatedLocalPacketSuppressesCoordinateAckButKeepsTextAck(void)
{
    mockNodeDB->addNode(kRemoteNode, 0, true, 0);
    meshtastic_MeshPacket *coordinate =
        allocBehaviorPacketFrom(meshtastic_PortNum_WAYPOINT_APP, kRemoteNode, kLocalNode, 0, /*wantAck=*/true);
    TEST_ASSERT_FALSE(shim->filterViaNextHop(coordinate));
    TEST_ASSERT_TRUE(shim->filterViaNextHop(coordinate));
    packetPool.release(coordinate);
    TEST_ASSERT_EQUAL_UINT32(kEventPolicyEnabled ? 0 : 1, mockRoutingModule->ackNaks.size());

    mockRoutingModule->ackNaks.clear();
    meshtastic_MeshPacket *text =
        allocBehaviorPacketFrom(meshtastic_PortNum_TEXT_MESSAGE_APP, kRemoteNode, kLocalNode, 0, /*wantAck=*/true);
    const PacketId textId = text->id;
    TEST_ASSERT_FALSE(shim->filterViaNextHop(text));
    TEST_ASSERT_TRUE(shim->filterViaNextHop(text));
    packetPool.release(text);
    TEST_ASSERT_EQUAL_UINT32(1, mockRoutingModule->ackNaks.size());
    const auto &ack = mockRoutingModule->ackNaks.front();
    TEST_ASSERT_EQUAL_INT(meshtastic_Routing_Error_NONE, std::get<0>(ack));
    TEST_ASSERT_EQUAL_HEX32(kRemoteNode, std::get<1>(ack));
    TEST_ASSERT_EQUAL_HEX32(textId, std::get<2>(ack));
}

void test_eventPolicy_seededRetrySuppressesTxUntilGateOff(void)
{
    auto coordinate = makeBehaviorPacket(meshtastic_PortNum_WAYPOINT_APP, kLocalNode, NODENUM_BROADCAST, 0, /*wantAck=*/true);
    reliableShim->seedRetry(coordinate, /*attempts=*/2);
    reliableShim->makeRetryDue(kLocalNode, coordinate.id);

    reliableShim->runDueRetries();

    TEST_ASSERT_EQUAL_UINT32(kEventPolicyEnabled ? 0 : 1, reliableRadio->sentPackets.size());
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
}

// A PKI DM we originated is encrypted to the recipient, so when we overhear it being rebroadcast we
// cannot decode it. The routing auth gate classifies it opaque and returns before
// shouldFilterReceived() runs, so the implicit ACK has to be reachable from the header alone -
// otherwise the client never sees "Delivered to mesh" for a DM.
void test_implicit_ack_for_opaque_own_packet(void)
{
    auto original = makeBehaviorPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 0, /*wantAck=*/true);
    auto overheard = seedViaSend(original); // the copy as a neighbour repeats it: our bytes, still encrypted
    overheard.hop_limit--;
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
    mockRoutingModule->ackNaks.clear();

    reliableShim->implicitAckForTest(&overheard);

    TEST_ASSERT_EQUAL_UINT32(1, mockRoutingModule->ackNaks.size());
    const auto &ack = mockRoutingModule->ackNaks.front();
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, std::get<0>(ack));
    TEST_ASSERT_EQUAL_UINT32(kLocalNode, std::get<1>(ack)); // addressed to us -> reaches the phone
    TEST_ASSERT_EQUAL_UINT32(original.id, std::get<2>(ack));

    reliableShim->clearPendingForTest();
}

// A retry resends the recorded first frame instead of re-encoding it: the same channel hash in the header
// byte, not the index the pending copy was queued with. A retry carrying the index is undecodable.
void test_retry_frame_carries_the_same_channel_hash_as_the_first(void)
{
    auto original = makeBehaviorPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    const auto first = seedViaSend(original);
    TEST_ASSERT_NOT_EQUAL(1, first.channel); // fixture: the hash must differ from the index for this to prove anything
    TEST_ASSERT_EQUAL_UINT32(first.encrypted.size, reliableShim->pendingWireSizeForTest(kLocalNode, original.id));

    reliableShim->makeRetryDue(kLocalNode, original.id);
    reliableShim->runDueRetries();

    TEST_ASSERT_EQUAL_UINT32(2, reliableRadio->sentPackets.size());
    const auto &retry = reliableRadio->sentPackets.back();
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_encrypted_tag, retry.which_payload_variant);
    TEST_ASSERT_EQUAL_UINT8(first.channel, retry.channel);
    TEST_ASSERT_EQUAL_UINT32(first.encrypted.size, retry.encrypted.size);
    TEST_ASSERT_EQUAL_MEMORY(first.encrypted.bytes, retry.encrypted.bytes, first.encrypted.size);
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());

    reliableShim->clearPendingForTest();
}

// Someone else's traffic must never mint an ACK, even with a colliding id.
void test_implicit_ack_ignores_foreign_pkt(void)
{
    auto original = makeBehaviorPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 0, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);
    mockRoutingModule->ackNaks.clear();

    meshtastic_MeshPacket foreign = meshtastic_MeshPacket_init_zero;
    foreign.from = kRemoteNode;
    foreign.to = kLocalNode;
    foreign.id = original.id;
    foreign.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    foreign.encrypted.size = 32;

    reliableShim->implicitAckForTest(&foreign);

    TEST_ASSERT_EQUAL_UINT32(0, mockRoutingModule->ackNaks.size());
    reliableShim->clearPendingForTest();
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
// An unknown physical capture cannot prove our own packet was heard, so it must not mint an implicit ACK.
void test_implicit_ack_ignores_unknown_physical_path(void)
{
    auto original = makeBehaviorPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 0, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);
    mockRoutingModule->ackNaks.clear();

    meshtastic_MeshPacket *overheard = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(overheard);
    overheard->from = kLocalNode;
    overheard->to = kRemoteNode;
    overheard->id = original.id;
    overheard->channel = 0;
    overheard->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    overheard->encrypted.size = 32;
    RxContext rx;
    rx.flags = RX_CONTEXT_PHYSICAL;
    TEST_ASSERT_TRUE(radioPathService.bindUnknownRxCapture(overheard, rx));

    reliableShim->implicitAckForTest(overheard);

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, mockRoutingModule->ackNaks.size(),
                                     "unknown physical capture must not generate an implicit ACK");
    packetPool.release(overheard);
    reliableShim->clearPendingForTest();
}
#endif

void test_pending_does_not_cancel_radio_queue_before_first_retry(void)
{
    MockRadioInterface *mockIface = installMockIface();
    meshtastic_MeshPacket p = makeRebroadcastCandidate(0x33333333);
    p.from = kLocalNode;
    p.id = 0x51000001;
    shim->trackForTest(p, 5);

    TEST_ASSERT_TRUE(shim->stopForTest(kLocalNode, p.id));
    TEST_ASSERT_EQUAL_UINT32(0, mockIface->cancelCount);
}

void test_pending_cancels_radio_queue_after_first_retry_for_any_budget(void)
{
    MockRadioInterface *mockIface = installMockIface();
    meshtastic_MeshPacket p = makeRebroadcastCandidate(0x33333333);
    p.from = kLocalNode;
    p.id = 0x51000002;
    shim->trackForTest(p, 5);
    shim->markOneRetryFiredForTest(kLocalNode, p.id);

    TEST_ASSERT_TRUE(shim->stopForTest(kLocalNode, p.id));
    TEST_ASSERT_EQUAL_UINT32(1, mockIface->cancelCount);
}

void test_directed_hop_tracks_three_total_attempts(void)
{
    installMockIface();
    meshtastic_MeshPacket p = makeRebroadcastCandidate(0x33333333);
    p.id = 0x51530003;

    PendingPacket *entry = shim->trackWithDefaultBudgetForTest(p);
    TEST_ASSERT_NOT_NULL(entry);
    TEST_ASSERT_EQUAL_UINT8(3, entry->initialNumRetransmissions + 1);
    TEST_ASSERT_TRUE(shim->stopForTest(p.from, p.id));
}

void test_intermediate_three_attempts_preserve_record_and_flood_last(void)
{
    MockRadioInterface *mockIface = installMockIface();
    constexpr NodeNum dest = 0x33333333;
    mockNodeDB->addNode(dest, 2, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, false, false, 0xAB);
    mockNodeDB->addNode(0x000007AB, 0, true, 60);

    meshtastic_MeshPacket p = makeRebroadcastCandidate(dest);
    p.id = 0x51530004;
    p.next_hop = 0xAB;
    PendingPacket *entry = shim->trackWithDefaultBudgetForTest(p);
    TEST_ASSERT_NOT_NULL(entry);
    meshtastic_MeshPacket *trackedPacket = entry->packet;

    shim->fireNextRetryForTest(p.from, p.id);
    TEST_ASSERT_EQUAL_UINT32(1, mockIface->sentNextHops.size());
#if NEXTHOP_EARLY_FLOOD_ON_UNVERIFIED
    TEST_ASSERT_EQUAL_HEX8(NO_NEXT_HOP_PREFERENCE, mockIface->sentNextHops[0]);
#else
    TEST_ASSERT_EQUAL_HEX8(0xAB, mockIface->sentNextHops[0]);
#endif
    TEST_ASSERT_EQUAL_PTR(trackedPacket, shim->pendingPacketForTest(p.from, p.id));

    shim->fireNextRetryForTest(p.from, p.id);
    TEST_ASSERT_EQUAL_UINT32(2, mockIface->sentNextHops.size());
    TEST_ASSERT_EQUAL_HEX8(NO_NEXT_HOP_PREFERENCE, mockIface->sentNextHops[1]);
    TEST_ASSERT_TRUE(shim->stopForTest(p.from, p.id));
}

void test_early_flood_preserves_fresh_verified_route(void)
{
    MockRadioInterface *mockIface = installMockIface();
    constexpr NodeNum dest = 0x33333333;
    mockNodeDB->addNode(dest, 2, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, false, false, 0xAB);
    mockNodeDB->addNode(0x000007AB, 0, true, 60);
    shim->noteRouteLearned(dest, 0xAB, millis());

    meshtastic_MeshPacket p = makeRebroadcastCandidate(dest);
    p.id = 0x51530005;
    p.next_hop = 0xAB;
    TEST_ASSERT_NOT_NULL(shim->trackWithDefaultBudgetForTest(p));

    shim->fireNextRetryForTest(p.from, p.id);
    TEST_ASSERT_EQUAL_UINT32(1, mockIface->sentNextHops.size());
    TEST_ASSERT_EQUAL_HEX8(0xAB, mockIface->sentNextHops[0]);
    TEST_ASSERT_TRUE(shim->stopForTest(p.from, p.id));
}

// Seeded with one attempt, the first due pass NAKs and the loopback deletes the entry before control
// returns, so anything doRetransmissions() reads afterwards is a use-after-free. ASAN catches it.
void test_retransmission_survives_loopback_erasing_its_own_record(void)
{
    LoopbackRoutingModule loopback;
    loopback.target = reliableShim;
    loopback.enabled = true;

    routingModule = &loopback;

    auto original = makeBehaviorPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, /*attempts=*/1);
    reliableShim->makeRetryDue(kLocalNode, original.id);
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());

    reliableShim->runDueRetries();

    TEST_ASSERT_EQUAL_MESSAGE(1, loopback.loopbacks, "the NAK must have re-entered the router");
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Routing_Error_MAX_RETRANSMIT, loopback.lastError,
                              "the NAK must be the MAX_RETRANSMIT one");
    TEST_ASSERT_EQUAL_MESSAGE(0, reliableShim->pendingCount(), "the record must be gone exactly once");
}

// Retry branch: with no PKI key the resend fails to encode, and the abort NAK loops back and erases the
// record mid-pass. Requeueing through the stale reference is a use-after-free that ASAN catches.
void test_retry_send_survives_abort_nak_erasing_its_own_record(void)
{
    LoopbackRoutingModule loopback;
    loopback.target = reliableShim;
    loopback.enabled = true;

    routingModule = &loopback;

    auto original = makeBehaviorPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 0, /*wantAck=*/true);
    original.pki_encrypted = true;
    reliableShim->seedRetry(original, /*attempts=*/3);
    reliableShim->makeRetryDue(kLocalNode, original.id);
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());

    reliableShim->runDueRetries();

    TEST_ASSERT_EQUAL_MESSAGE(1, loopback.loopbacks, "the abort NAK must have re-entered the router");
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Routing_Error_PKI_FAILED, loopback.lastError,
                              "the NAK must come from the failed encode, not an early MAX_RETRANSMIT");
    TEST_ASSERT_EQUAL_MESSAGE(0, reliableShim->pendingCount(), "the record must be gone");
}

// When the radio TX queue is backed up (e.g. behind a ROUTER_LATE window) and a tracked packet's
// retry timer expires before the previous copy has actually been transmitted over LoRa,
// doRetransmissions() must defer the retry rather than enqueuing a duplicate copy or burning a retry.
void test_retransmission_deferred_while_previous_copy_still_in_tx_queue(void)
{
    MockRadioInterface *mockIface = installMockIface();
    mockIface->inTxQueue = true;

    meshtastic_MeshPacket p = makeRebroadcastCandidate(0x33333333);
    p.id = 0x51530006;
    auto *pendingEntry = shim->trackForTest(p, 2);
    TEST_ASSERT_NOT_NULL(pendingEntry);
    const uint8_t initialRetries = pendingEntry->numRetransmissions;

    const uint32_t beforeMs = Time::getMillis();
    shim->fireNextRetryForTest(p.from, p.id);
    TEST_ASSERT_EQUAL_INT(0, mockIface->sendCount);
    TEST_ASSERT_EQUAL_UINT8(initialRetries, pendingEntry->numRetransmissions);
    TEST_ASSERT_GREATER_THAN_UINT32(beforeMs, pendingEntry->nextTxMsec);

    // Once the previous copy leaves txQueue, the next retry fires normally.
    mockIface->inTxQueue = false;
    shim->fireNextRetryForTest(p.from, p.id);
    TEST_ASSERT_EQUAL_INT(1, mockIface->sendCount);
    TEST_ASSERT_EQUAL_UINT8(initialRetries - 1, pendingEntry->numRetransmissions);
    TEST_ASSERT_TRUE(shim->stopForTest(p.from, p.id));
}

// Control: proves the NO_LORA case below turns on the `to` field alone.
void test_rebroadcast_normal_broadcast_is_relayed(void)
{
    MockRadioInterface *mockIface = installMockIface();
    meshtastic_MeshPacket *p = allocRebroadcastCandidate(NODENUM_BROADCAST);

    TEST_ASSERT_TRUE_MESSAGE(shim->perhapsRebroadcast(p), "ordinary broadcast must be rebroadcast");
    TEST_ASSERT_EQUAL_MESSAGE(1, mockIface->sendCount, "exactly one packet should reach the radio");
    packetPool.release(p);
}

void test_rebroadcast_no_lora_broadcast_is_not_relayed(void)
{
    MockRadioInterface *mockIface = installMockIface();
    meshtastic_MeshPacket *p = allocRebroadcastCandidate(NODENUM_BROADCAST_NO_LORA);

    TEST_ASSERT_FALSE_MESSAGE(shim->perhapsRebroadcast(p), "no-LoRa broadcast must not be rebroadcast");
    TEST_ASSERT_EQUAL_MESSAGE(0, mockIface->sendCount, "no packet should be handed to the radio at all");
    packetPool.release(p);
}

// Live bytes the packet pool reports to memaudit, so a leaked pool packet shows up as a delta.
static int32_t packetPoolLiveBytes()
{
    memaudit::Tag rows[memaudit::kMaxTags];
    size_t n = memaudit::snapshot(rows, memaudit::kMaxTags);
    for (size_t i = 0; i < n; i++)
        if (rows[i].tag && strcmp(rows[i].tag, "pktpool(live)") == 0)
            return rows[i].bytes;
    return 0;
}

// A send the interface declines (ERRNO_SHOULD_RELEASE) hands the copy back: perhapsRebroadcast() must
// release it, or every declined relay leaks one pool packet.
void test_rebroadcast_declined_send_releases_packet(void)
{
    MockRadioInterface *mockIface = installMockIface();
    mockIface->declineAll = true;
    meshtastic_MeshPacket *p = allocRebroadcastCandidate(NODENUM_BROADCAST);

    const int32_t liveBefore = packetPoolLiveBytes();
    meshtastic_MeshPacket *probe = packetPool.allocZeroed(); // the count must move, or the check below is vacuous
    TEST_ASSERT_NOT_NULL(probe);
    TEST_ASSERT_GREATER_THAN_INT32(liveBefore, packetPoolLiveBytes());
    packetPool.release(probe);

    TEST_ASSERT_TRUE_MESSAGE(shim->perhapsRebroadcast(p), "the rebroadcast must still be attempted");
    TEST_ASSERT_EQUAL_MESSAGE(1, mockIface->sendCount, "the copy must have reached the mock radio");
    TEST_ASSERT_EQUAL_INT32_MESSAGE(liveBefore, packetPoolLiveBytes(), "the declined copy must be returned to the pool");
    packetPool.release(p);
}

class NotedPortnumProbe : public RepeatScalingModule
{
  public:
    using RepeatScalingModule::lookupNotedPortnum;
};

static meshtastic_MeshPacket makeDecodedTextRebroadcast()
{
    return makeBehaviorPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kRemoteNode, NODENUM_BROADCAST, 0);
}

// A full queue declines the copy; caching it then would evict the portnum of a text packet still queued.
void test_rebroadcast_declined_send_does_not_cache_portnum(void)
{
    MockRadioInterface *mockIface = installMockIface();
    mockIface->declineAll = true;
    NotedPortnumProbe probe;
    RepeatScalingModule *previous = repeatScalingModule;
    repeatScalingModule = &probe;
    meshtastic_MeshPacket *p = packetPool.allocCopy(makeDecodedTextRebroadcast());
    TEST_ASSERT_NOT_NULL(p);
    const NodeNum from = p->from;
    const PacketId id = p->id;

    const bool attempted = shim->perhapsRebroadcast(p);
    repeatScalingModule = previous; // before any assert: Unity's longjmp would skip a later restore

    TEST_ASSERT_TRUE(attempted);
    packetPool.release(p);

    TEST_ASSERT_EQUAL_INT(1, mockIface->sendCount);
    TEST_ASSERT_EQUAL_INT32(-1, probe.lookupNotedPortnum(from, id));
}

// Control: the same text relay, accepted by the queue, is cached for its encrypted duplicates.
void test_rebroadcast_accepted_send_caches_portnum(void)
{
    MockRadioInterface *mockIface = installMockIface();
    NotedPortnumProbe probe;
    RepeatScalingModule *previous = repeatScalingModule;
    repeatScalingModule = &probe;
    meshtastic_MeshPacket *p = packetPool.allocCopy(makeDecodedTextRebroadcast());
    TEST_ASSERT_NOT_NULL(p);
    const NodeNum from = p->from;
    const PacketId id = p->id;

    const bool attempted = shim->perhapsRebroadcast(p);
    repeatScalingModule = previous; // before any assert: Unity's longjmp would skip a later restore

    TEST_ASSERT_TRUE(attempted);
    packetPool.release(p);

    TEST_ASSERT_EQUAL_INT(1, mockIface->sendCount);
    TEST_ASSERT_EQUAL_INT32(meshtastic_PortNum_TEXT_MESSAGE_APP, probe.lookupNotedPortnum(from, id));
}

// A direct NodeInfo reply from TrafficManagementModule is a unicast the mesh must carry back to the
// requestor. hop_limit 0 is refused outright, so such a reply never leaves the answering node.
void test_rebroadcast_zeroHopUnicast_isNotRelayed(void)
{
    MockRadioInterface *mockIface = installMockIface();
    meshtastic_MeshPacket *p = allocRebroadcastCandidate(0x33333333);
    p->hop_start = 0;
    p->hop_limit = 0;
    p->next_hop = mockNodeDB->getLastByteOfNodeNum(kLocalNode); // addressed at us to relay

    TEST_ASSERT_FALSE_MESSAGE(shim->perhapsRebroadcast(p), "a zero-hop unicast must not be relayed");
    TEST_ASSERT_EQUAL_MESSAGE(0, mockIface->sendCount, "no packet should be handed to the radio at all");
    packetPool.release(p);
}

void test_rebroadcast_oneHopUnicast_addressedAtUs_isRelayed(void)
{
    MockRadioInterface *mockIface = installMockIface();
    meshtastic_MeshPacket *p = allocRebroadcastCandidate(0x33333333);
    p->hop_start = 1;
    p->hop_limit = 1;
    p->next_hop = mockNodeDB->getLastByteOfNodeNum(kLocalNode);

    TEST_ASSERT_TRUE_MESSAGE(shim->perhapsRebroadcast(p), "a one-hop unicast addressed at us must be relayed");
    TEST_ASSERT_EQUAL_MESSAGE(1, mockIface->sendCount, "exactly one packet should reach the radio");
    packetPool.release(p);
}

// An already-encrypted packet never reaches perhapsEncode's TOO_LARGE check, so Router::send() is the
// last gate before the radio queue: MeshPacket.encrypted holds 256 bytes, the radio buffer 240.
void test_send_rejects_payload_larger_than_radio_buffer(void)
{
    MockRadioInterface *mockIface = installMockIface();
    meshtastic_MeshPacket p = makeRebroadcastCandidate(NODENUM_BROADCAST);
    p.id = 0x51000010;
    p.encrypted.size = MAX_RADIO_PAYLOAD_LEN + 1;

    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Routing_Error_TOO_LARGE, shim->send(packetPool.allocCopy(p)),
                              "a payload larger than the radio buffer must be refused");
    TEST_ASSERT_EQUAL_MESSAGE(0, mockIface->sendCount, "the oversized packet must never reach the radio");

    p.id = 0x51000011;
    p.encrypted.size = MAX_RADIO_PAYLOAD_LEN;
    TEST_ASSERT_EQUAL_MESSAGE(ERRNO_OK, shim->send(packetPool.allocCopy(p)), "a payload at the radio ceiling must still be sent");
    TEST_ASSERT_EQUAL_MESSAGE(1, mockIface->sendCount, "the fitting packet must reach the radio");
}

// ===========================================================================
// Overheard ACK/reply cancels our relay - only as far as a genuine reply could
// ===========================================================================

static constexpr NodeNum kResponder = 0x33333333;
static constexpr NodeNum kBystander = 0x44444444;

// A request from kRemoteNode that we are relaying.
static meshtastic_MeshPacket makeRelayedRequest(NodeNum to)
{
    auto request = makeBehaviorPacket(meshtastic_PortNum_NODEINFO_APP, kRemoteNode, to, 0);
    request.decoded.want_response = true;
    return request;
}

// An answer to kRemoteNode's request, as we overhear it. hop_limit 0 keeps it out of our own relay path.
static meshtastic_MeshPacket makeOverheardReply(const meshtastic_MeshPacket &request, NodeNum from)
{
    auto reply = makeBehaviorPacket(meshtastic_PortNum_NODEINFO_APP, from, kRemoteNode, 0);
    reply.hop_limit = 0;
    reply.decoded.request_id = request.id;
    return reply;
}

void test_overheardReply_fromRecipient_cancelsQueuedRelay(void)
{
    QueueRadioInterface *radio = installQueueIface();
    auto request = makeRelayedRequest(kResponder);
    radio->queueForTest(request);
    auto reply = makeOverheardReply(request, kResponder);

    shim->sniffViaNextHop(&reply);

    TEST_ASSERT_FALSE_MESSAGE(radio->findInTxQueue(kRemoteNode, request.id), "an answered DM must not still be relayed");
}

// The reported case: a reply naming the DM's (from, id) but sent by a node the DM was not addressed to.
void test_overheardReply_fromThirdParty_keepsQueuedRelay(void)
{
    QueueRadioInterface *radio = installQueueIface();
    auto request = makeRelayedRequest(kResponder);
    radio->queueForTest(request);
    auto forged = makeOverheardReply(request, kBystander);

    shim->sniffViaNextHop(&forged);

    TEST_ASSERT_TRUE_MESSAGE(radio->findInTxQueue(kRemoteNode, request.id),
                             "a reply from a node the DM was not addressed to must not cancel its relay");
}

void test_overheardReply_keepsQueuedBroadcastRelay(void)
{
    QueueRadioInterface *radio = installQueueIface();
    auto request = makeRelayedRequest(NODENUM_BROADCAST);
    radio->queueForTest(request);
    auto reply = makeOverheardReply(request, kResponder);

    shim->sniffViaNextHop(&reply);

    TEST_ASSERT_TRUE_MESSAGE(radio->findInTxQueue(kRemoteNode, request.id),
                             "one node's reply must not stop a broadcast request flooding on");
}

void test_overheardReply_onRouter_fromRecipient_cancelsQueuedRelay(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    QueueRadioInterface *radio = installQueueIface();
    auto request = makeRelayedRequest(kResponder);
    radio->queueForTest(request);
    auto reply = makeOverheardReply(request, kResponder);

    shim->sniffViaNextHop(&reply);

    TEST_ASSERT_FALSE_MESSAGE(radio->findInTxQueue(kRemoteNode, request.id),
                              "a ROUTER must still drop the relay of a DM its recipient has answered");
}

void test_overheardReply_onRouter_fromThirdParty_keepsQueuedRelay(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    QueueRadioInterface *radio = installQueueIface();
    auto request = makeRelayedRequest(kResponder);
    radio->queueForTest(request);
    auto forged = makeOverheardReply(request, kBystander);

    shim->sniffViaNextHop(&forged);

    TEST_ASSERT_TRUE_MESSAGE(radio->findInTxQueue(kRemoteNode, request.id),
                             "a reply from a node the DM was not addressed to must not cancel a ROUTER's relay");
}

void test_overheardReply_fromRecipient_stopsPendingRetries(void)
{
    installQueueIface();
    auto request = makeRelayedRequest(kResponder);
    shim->trackForTest(request, NextHopRouter::NUM_INTERMEDIATE_RETX);
    auto reply = makeOverheardReply(request, kResponder);

    shim->sniffViaNextHop(&reply);

    TEST_ASSERT_NULL(shim->pendingPacketForTest(kRemoteNode, request.id));
}

void test_overheardReply_fromThirdParty_keepsPendingRetries(void)
{
    installQueueIface();
    auto request = makeRelayedRequest(kResponder);
    shim->trackForTest(request, NextHopRouter::NUM_INTERMEDIATE_RETX);
    auto forged = makeOverheardReply(request, kBystander);

    shim->sniffViaNextHop(&forged);

    TEST_ASSERT_NOT_NULL_MESSAGE(shim->pendingPacketForTest(kRemoteNode, request.id),
                                 "a reply from a node the DM was not addressed to must not stop its retries");
    shim->clearPendingForTest();
}

// A chat reply/tapback carries reply_id with request_id 0. The old code turned that into a cancel of
// (to, 0), which names nothing; the radio must not be asked at all.
void test_overheardChatReply_cancelsNothing(void)
{
    QueueRadioInterface *radio = installQueueIface();
    auto request = makeRelayedRequest(kResponder);
    radio->queueForTest(request);
    auto chatReply = makeOverheardReply(request, kResponder);
    chatReply.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    chatReply.decoded.request_id = 0;
    chatReply.decoded.reply_id = request.id;

    shim->sniffViaNextHop(&chatReply);

    TEST_ASSERT_EQUAL_UINT32(0, radio->cancelCalls);
    TEST_ASSERT_TRUE(radio->findInTxQueue(kRemoteNode, request.id));
}

#if USERPREFS_EVENT_MODE
void test_event_mode_hop_behavior(void)
{
    MockRadioInterface *mockIface = installMockIface();
    meshtastic_MeshPacket p = makeRebroadcastCandidate(NODENUM_BROADCAST);
    p.from = kLocalNode;
    p.hop_start = 0;
    p.hop_limit = HOP_MAX;

    TEST_ASSERT_EQUAL(ERRNO_OK, shim->send(packetPool.allocCopy(p)));
    TEST_ASSERT_EQUAL_UINT8(HOP_MAX, mockIface->lastHopLimit);
    TEST_ASSERT_EQUAL_UINT8(HOP_MAX, mockIface->lastHopStart);

    p = makeRebroadcastCandidate(NODENUM_BROADCAST);
    p.hop_start = HOP_MAX;
    p.hop_limit = HOP_MAX;
    meshtastic_MeshPacket *poolP = packetPool.allocCopy(p);
    TEST_ASSERT_NOT_NULL(poolP);

    TEST_ASSERT_TRUE(shim->perhapsRebroadcast(poolP));
    TEST_ASSERT_EQUAL_UINT8(Default::eventModeRelayHopLimit, mockIface->lastHopLimit);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(Default::eventModeRelayHopLimit + 1), mockIface->lastHopStart);
    packetPool.release(poolP);

    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;
    p = makeRebroadcastCandidate(NODENUM_BROADCAST);
    p.hop_start = HOP_MAX;
    p.hop_limit = HOP_MAX;
    poolP = packetPool.allocCopy(p);
    TEST_ASSERT_NOT_NULL(poolP);

    TEST_ASSERT_TRUE(shim->relayOpaquePacket(poolP));
    TEST_ASSERT_EQUAL_UINT8(Default::eventModeRelayHopLimit, mockIface->lastHopLimit);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(Default::eventModeRelayHopLimit + 1), mockIface->lastHopStart);
    packetPool.release(poolP);

    p = makeRebroadcastCandidate(NODENUM_BROADCAST);
    p.hop_start = 0;
    p.hop_limit = HOP_MAX;
    poolP = packetPool.allocCopy(p);
    TEST_ASSERT_NOT_NULL(poolP);

    TEST_ASSERT_TRUE(shim->relayOpaquePacket(poolP));
    TEST_ASSERT_EQUAL_UINT8(Default::eventModeRelayHopLimit, mockIface->lastHopLimit);
    TEST_ASSERT_EQUAL_UINT8(0, mockIface->lastHopStart);
    packetPool.release(poolP);
}
#endif

// ===========================================================================
// Group 6 - perhapsCancelDupe transport gating for ROUTER_LATE and CLIENT_BASE
//
// Pins that non-LoRa duplicate copies (UDP multicast, MQTT, etc.) never clamp
// a queued LoRa relay into the late rebroadcast window. Regression guard for
// UDP broadcast LAN echoes clamping freshly enqueued LoRa packets ~25ms after
// enqueueing even though no peer has rebroadcast them over RF yet.
// ===========================================================================
void test_router_late_clamps_on_lora_dupe(void)
{
    MockRadioInterface *mockIface = installMockIface();
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER_LATE;

    meshtastic_MeshPacket p = makeRebroadcastCandidate(NODENUM_BROADCAST);
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    shim->perhapsCancelDupe(&p);

    TEST_ASSERT_EQUAL_UINT32(0, mockIface->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(1, mockIface->clampCount);
}

void test_router_late_ignores_non_lora_dupes(void)
{
    MockRadioInterface *mockIface = installMockIface();
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER_LATE;

    meshtastic_MeshPacket p = makeRebroadcastCandidate(NODENUM_BROADCAST);
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP;
    shim->perhapsCancelDupe(&p);

    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT;
    shim->perhapsCancelDupe(&p);

    TEST_ASSERT_EQUAL_UINT32(0, mockIface->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(0, mockIface->clampCount);
}

void test_client_base_favorite_clamps_on_lora_dupe(void)
{
    MockRadioInterface *mockIface = installMockIface();
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(kRemoteNode, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/true);

    meshtastic_MeshPacket p = makeRebroadcastCandidate(NODENUM_BROADCAST);
    p.from = kRemoteNode;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    shim->perhapsCancelDupe(&p);

    TEST_ASSERT_EQUAL_UINT32(0, mockIface->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(1, mockIface->clampCount);
}

void test_client_base_favorite_ignores_non_lora_dupes(void)
{
    MockRadioInterface *mockIface = installMockIface();
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_BASE;
    mockNodeDB->addNode(kRemoteNode, 0, true, 60, meshtastic_Config_DeviceConfig_Role_CLIENT, /*favorite=*/true);

    meshtastic_MeshPacket p = makeRebroadcastCandidate(NODENUM_BROADCAST);
    p.from = kRemoteNode;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP;
    shim->perhapsCancelDupe(&p);

    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT;
    shim->perhapsCancelDupe(&p);

    TEST_ASSERT_EQUAL_UINT32(0, mockIface->cancelCount);
    TEST_ASSERT_EQUAL_UINT32(0, mockIface->clampCount);
}

// ===========================================================================

void setup()
{
    initializeTestEnvironment();
    AirTime testAirTime;
    airTime = &testAirTime;
    UNITY_BEGIN();

    airTimeFixture = std::make_unique<ScopedAirTimeFixture>();
    mockNodeDB = new MockNodeDB();
    shim = new NextHopRouterTestShim();
    reliableShim = new ReliableRouterTestShim();
    nodeDB = mockNodeDB;

    auto nextRadio = std::make_unique<CaptureRadioInterface>();
    nextHopRadio = nextRadio.get();
    shim->addInterface(std::move(nextRadio));

    auto reliableCapture = std::make_unique<CaptureRadioInterface>();
    reliableRadio = reliableCapture.get();
    reliableShim->addInterface(std::move(reliableCapture));

    mockRoutingModule = new MockRoutingModule();
    routingModule = mockRoutingModule;

    printf("\n=== resolveLastByte (M1) ===\n");
    RUN_TEST(test_resolve_none_when_empty);
    RUN_TEST(test_resolve_zero_byte_is_none);
    RUN_TEST(test_resolve_unique_neighbor);
    RUN_TEST(test_resolve_collision_is_ambiguous);
    RUN_TEST(test_resolve_strict_excludes_stale);
    RUN_TEST(test_resolve_strict_excludes_far);
    RUN_TEST(test_resolve_lenient_includes_favorite_router);
    RUN_TEST(test_resolve_lenient_collision_favorite_plus_neighbor);
    RUN_TEST(test_resolve_skips_self);
    RUN_TEST(test_resolve_skips_ignored);
    RUN_TEST(test_resolve_0x00_maps_to_0xFF_and_collides);
    RUN_TEST(test_resolve_unique_helper);

    printf("\n=== getNextHop (M2 + M3 decay) ===\n");
    RUN_TEST(test_getnexthop_unique_returns_byte);
    RUN_TEST(test_getnexthop_ambiguous_floods);
    RUN_TEST(test_getnexthop_vanished_neighbor_floods);
    RUN_TEST(test_getnexthop_split_horizon_floods);
    RUN_TEST(test_getnexthop_broadcast_is_nullopt);
    RUN_TEST(test_getnexthop_decays_stale_route);
#if HAS_TRAFFIC_MANAGEMENT
    RUN_TEST(test_getnexthop_decay_clears_tmm_hint);
    RUN_TEST(test_getnexthop_decayed_route_stays_dropped_with_tmm_cache);
    RUN_TEST(test_getnexthop_serves_hop_held_only_in_tmm_cache);
#endif

    printf("\n=== route-health helpers (M3) ===\n");
    RUN_TEST(test_health_fresh_not_stale);
    RUN_TEST(test_health_ttl_expiry);
    RUN_TEST(test_health_ttl_rollover_safe);
    RUN_TEST(test_health_failure_threshold);
    RUN_TEST(test_health_success_resets_failures);
    RUN_TEST(test_health_relearn_same_hop_keeps_failures);
    RUN_TEST(test_health_relearn_new_hop_resets_failures);
    RUN_TEST(test_health_failure_without_record_is_noop);
    RUN_TEST(test_health_clear);
    RUN_TEST(test_health_lru_eviction_bounds_table);
    RUN_TEST(test_health_learn_never_stores_zero_sentinel);
    RUN_TEST(test_health_success_never_stores_zero_sentinel);

    printf("\n=== shouldDecrementHopLimit (M2 site 4) ===\n");
    RUN_TEST(test_hoplimit_preserve_unique_favorite_router);
    RUN_TEST(test_hoplimit_decrement_on_colliding_favorites);
    RUN_TEST(test_hoplimit_decrement_when_resolved_not_favorite);
    RUN_TEST(test_hoplimit_preserve_favorite_neighbor_over_far_router_with_same_byte);
    RUN_TEST(test_hoplimit_decrement_when_neighbor_with_byte_is_not_favorite);
    RUN_TEST(test_hoplimit_preserve_favorite_router_of_unknown_distance);

    printf("\n=== event-coordinate routing behavior ===\n");
    RUN_TEST(test_eventPolicy_reliableOriginSendSuppressesTxAndPending);
    RUN_TEST(test_eventPolicy_reliablePrivateCoordinateStillSends);
    RUN_TEST(test_eventPolicy_floodingDuplicateSuppressesCoordinateButRelaysText);
    RUN_TEST(test_eventPolicy_nextHopDuplicateSuppressesEventButRelaysPrivateCoordinate);
    RUN_TEST(test_eventPolicy_repeatedLocalPacketSuppressesCoordinateAckButKeepsTextAck);
    RUN_TEST(test_eventPolicy_seededRetrySuppressesTxUntilGateOff);
    RUN_TEST(test_retransmission_survives_loopback_erasing_its_own_record);
    RUN_TEST(test_retry_send_survives_abort_nak_erasing_its_own_record);

    printf("\n=== pending retransmission bookkeeping ===\n");
    RUN_TEST(test_implicit_ack_for_opaque_own_packet);
    RUN_TEST(test_retry_frame_carries_the_same_channel_hash_as_the_first);
    RUN_TEST(test_implicit_ack_ignores_foreign_pkt);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_implicit_ack_ignores_unknown_physical_path);
#endif
    RUN_TEST(test_pending_does_not_cancel_radio_queue_before_first_retry);
    RUN_TEST(test_pending_cancels_radio_queue_after_first_retry_for_any_budget);
    RUN_TEST(test_directed_hop_tracks_three_total_attempts);
    RUN_TEST(test_intermediate_three_attempts_preserve_record_and_flood_last);
    RUN_TEST(test_early_flood_preserves_fresh_verified_route);
    RUN_TEST(test_retransmission_deferred_while_previous_copy_still_in_tx_queue);

    printf("\n=== rebroadcast of NODENUM_BROADCAST_NO_LORA ===\n");
    RUN_TEST(test_rebroadcast_normal_broadcast_is_relayed);
    RUN_TEST(test_rebroadcast_no_lora_broadcast_is_not_relayed);
    RUN_TEST(test_rebroadcast_declined_send_releases_packet);
    RUN_TEST(test_rebroadcast_zeroHopUnicast_isNotRelayed);
    RUN_TEST(test_rebroadcast_oneHopUnicast_addressedAtUs_isRelayed);
    RUN_TEST(test_rebroadcast_declined_send_does_not_cache_portnum);
    RUN_TEST(test_rebroadcast_accepted_send_caches_portnum);
    RUN_TEST(test_send_rejects_payload_larger_than_radio_buffer);

    printf("\n=== overheard ACK/reply cancels relay ===\n");
    RUN_TEST(test_overheardReply_fromRecipient_cancelsQueuedRelay);
    RUN_TEST(test_overheardReply_fromThirdParty_keepsQueuedRelay);
    RUN_TEST(test_overheardReply_keepsQueuedBroadcastRelay);
    RUN_TEST(test_overheardReply_onRouter_fromRecipient_cancelsQueuedRelay);
    RUN_TEST(test_overheardReply_onRouter_fromThirdParty_keepsQueuedRelay);
    RUN_TEST(test_overheardReply_fromRecipient_stopsPendingRetries);
    RUN_TEST(test_overheardReply_fromThirdParty_keepsPendingRetries);
    RUN_TEST(test_overheardChatReply_cancelsNothing);
#if USERPREFS_EVENT_MODE
    RUN_TEST(test_event_mode_hop_behavior);
#endif

    printf("\n=== perhapsCancelDupe transport gating ===\n");
    RUN_TEST(test_router_late_clamps_on_lora_dupe);
    RUN_TEST(test_router_late_ignores_non_lora_dupes);
    RUN_TEST(test_client_base_favorite_clamps_on_lora_dupe);
    RUN_TEST(test_client_base_favorite_ignores_non_lora_dupes);

    // These replace the suite's capture radio, so they run after every test that reads nextHopRadio.
    printf("\n=== CLIENT_BASE favorite fill-in (M4) ===\n");
    RUN_TEST(test_clientBase_outdoor_dupe_fills_in_for_favorite_neighbor);
    RUN_TEST(test_clientBase_dupe_relayed_by_favorite_cancels);
    RUN_TEST(test_clientBase_one_of_two_favorites_relayed_fills_in);
    RUN_TEST(test_clientBase_one_of_two_favorites_relayed_fills_in_reversed);
    RUN_TEST(test_clientBase_ambiguous_favorite_byte_fills_in);
    RUN_TEST(test_clientBase_distant_favorite_keeps_cancel);
    RUN_TEST(test_clientBase_direct_favorite_router_keeps_cancel);
    RUN_TEST(test_clientBase_direct_favorite_router_late_keeps_cancel);
    RUN_TEST(test_clientBase_direct_favorite_client_base_keeps_cancel);
    RUN_TEST(test_clientBase_two_direct_favorite_routers_keep_cancel);
    RUN_TEST(test_clientBase_mqtt_direct_favorite_keeps_cancel);
    RUN_TEST(test_clientBase_two_favorites_sequential_dupes_cancel_on_second);
    RUN_TEST(test_clientBase_two_favorites_sequential_dupes_cancel_on_second_reversed);
    RUN_TEST(test_clientBase_self_byte_collision_does_not_cancel_from_own_history);
    RUN_TEST(test_clientBase_self_favorite_keeps_cancel);
    RUN_TEST(test_clientBase_direct_message_keeps_cancel);
    RUN_TEST(test_client_role_ignores_favorite_neighbor);
    RUN_TEST(test_nextHop_duplicateOnTheSecondRadioStopsTheRetry);

    int result = UNITY_END();
    airTimeFixture.reset();
    exit(result);
}

void loop() {}
