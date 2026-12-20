// StoreForwardModule's history buffer, the part the module owns before the phone or a
// STORE_FORWARD request reads it. NodeDB, routing and the mesh path are covered elsewhere;
// this suite pins historyAdd()'s admission, getNumAvailablePackets()'s filters, and what the
// local replay to our own phone carries over from the packet as it was received.
//
// Regression guarded: a message addressed to the requester or broadcast is counted, our own
// outgoing copy is not, a full ring overwrites from the start instead of growing, and a DM that
// arrived PKI-encrypted reaches our phone still marked pki_encrypted.
//
// Also replayChannelFor() and the channel filter: a requester gets broadcasts only from the channel its
// request proved it holds the key for. Without it, a request on one channel (or a PKI request, which proves
// no channel key at all) got back every private channel's history, including this node's own broadcasts
// PKI-encrypted to the requester. DMs addressed to the requester still go back whatever their channel.
// A node row's channel counts only with NODEINFO_BITFIELD_CHANNEL_PROVEN set: rows made from a PKI NodeInfo,
// a shared contact or key verification carry a default 0 that would otherwise hand over the primary channel.
// forgetChannel() ends a replay limited to a slot whose key or name changed: the requester proved the old one, and
// without it broadcasts stored on the slot after the change kept going out until the replay ran dry.
#include "MeshTypes.h" // before TestUtil.h
#include "TestUtil.h"
#include <cstring>
#include <unity.h>

#include "mesh/NodeDB.h"
#include "mesh/Router.h"
#include "modules/StoreForwardModule.h"

#if defined(ARCH_PORTDUINO)

// Stands in for historySend() and getForPhone(), which also send over the mesh. Outside the anonymous namespace:
// StoreForwardModule names it a friend.
class StoreForwardModuleTestShim : public StoreForwardModule
{
  public:
    void replaying(NodeNum to, uint8_t channel)
    {
        busy = true;
        busyTo = to;
        busyChannel = channel;
    }
    bool isReplaying() const { return busy; }
};

namespace
{
constexpr NodeNum LOCAL = 0x11111111;
constexpr NodeNum PEER = 0x22222222;
constexpr NodeNum OTHER = 0x33333333;

meshtastic_MeshPacket makeText(NodeNum from, NodeNum to, PacketId id)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = from;
    p.to = to;
    p.id = id;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    p.decoded.payload.size = 4;
    memcpy(p.decoded.payload.bytes, "msg", 4);
    return p;
}

void configureServer()
{
    config = meshtastic_LocalConfig_init_zero;
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    moduleConfig.store_forward.enabled = true;
    moduleConfig.store_forward.records = 4;
}
} // namespace

void setUp(void)
{
    configureServer();
}

void tearDown(void) {}

void test_historyAdd_counts_requester_and_broadcast_only(void)
{
    StoreForwardModule module;
    TEST_ASSERT_TRUE_MESSAGE(module.isServer(), "native PSRAM should let the test module initialise as a server");

    auto toPeer = makeText(OTHER, PEER, 0x1001);
    auto broadcast = makeText(LOCAL, NODENUM_BROADCAST, 0x1002);
    auto toOther = makeText(OTHER, OTHER, 0x1003);
    auto fromPeer = makeText(PEER, PEER, 0x1004);
    module.historyAdd(toPeer);
    module.historyAdd(broadcast);
    module.historyAdd(toOther);
    module.historyAdd(fromPeer);

    TEST_ASSERT_EQUAL_UINT32(2, module.getNumAvailablePackets(PEER, 0));  // toPeer + broadcast
    TEST_ASSERT_EQUAL_UINT32(1, module.getNumAvailablePackets(OTHER, 0)); // broadcast only
}

void test_historyAdd_full_ring_overwrites_from_the_start(void)
{
    StoreForwardModule module;
    TEST_ASSERT_TRUE(module.isServer());

    for (PacketId id = 1; id <= 4; id++) {
        auto p = makeText(OTHER, PEER, id);
        module.historyAdd(p);
    }
    // A different destination, so a count that resets without the write still shows slot 0's stale PEER packet.
    auto fifth = makeText(PEER, OTHER, 5);
    module.historyAdd(fifth);

    // records=4: the fifth insert resets the write index, overwrites slot 0, and leaves one entry.
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, module.getNumAvailablePackets(PEER, 0), "slot 0 kept the overwritten packet");
    TEST_ASSERT_EQUAL_UINT32(1, module.getNumAvailablePackets(OTHER, 0));
}

void test_replay_sends_broadcasts_only_from_the_proven_channel(void)
{
    StoreForwardModule module;
    meshtastic_MeshPacket ch0 = makeText(OTHER, NODENUM_BROADCAST, 1);
    ch0.channel = 0;
    meshtastic_MeshPacket ch1 = makeText(OTHER, NODENUM_BROADCAST, 2);
    ch1.channel = 1;
    meshtastic_MeshPacket dm = makeText(OTHER, PEER, 3);
    dm.channel = 0;
    module.historyAdd(ch0);
    module.historyAdd(ch1);
    module.historyAdd(dm);

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, module.getNumAvailablePackets(PEER, 0, 1), "channel 1's broadcast and the DM");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, module.getNumAvailablePackets(PEER, 0, StoreForwardModule::NO_CHANNEL),
                                     "no proven channel: the DM only");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(3, module.getNumAvailablePackets(PEER, 0, StoreForwardModule::ANY_CHANNEL),
                                     "our own phone gets every channel");
}

void test_replay_channel_is_the_one_the_request_proved(void)
{
    meshtastic_MeshPacket request = makeText(PEER, LOCAL, 9);
    request.channel = 2;
    TEST_ASSERT_EQUAL_UINT8(2, StoreForwardModule::replayChannelFor(request));

    NodeDB *saved = nodeDB;
    nodeDB = new NodeDB();
    request.pki_encrypted = true; // decodes as channel 0, but proves no channel key
    request.channel = 0;
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(StoreForwardModule::NO_CHANNEL, StoreForwardModule::replayChannelFor(request),
                                    "a PKI request from a node never heard on a channel gets no broadcasts");
    meshtastic_NodeInfoLite *peer = nodeDB->getOrCreateMeshNode(PEER);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(StoreForwardModule::NO_CHANNEL, StoreForwardModule::replayChannelFor(request),
                                    "a row with the default channel 0 and no proof gets no broadcasts");
    peer->channel = 1;
    nodeInfoLiteSetBit(peer, NODEINFO_BITFIELD_CHANNEL_PROVEN_MASK, true);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, StoreForwardModule::replayChannelFor(request),
                                    "a PKI request gets the channel the requester was last heard on");
    nodeDB->forgetChannelProof(2);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, StoreForwardModule::replayChannelFor(request), "another slot's change keeps it");
    nodeDB->forgetChannelProof(1);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(StoreForwardModule::NO_CHANNEL, StoreForwardModule::replayChannelFor(request),
                                    "once its slot changes, the old proof counts for nothing");
    delete nodeDB;
    nodeDB = saved;
}

void test_slot_change_stops_a_replay_limited_to_it(void)
{
    StoreForwardModuleTestShim module;
    module.replaying(PEER, 1);
    module.forgetChannel(2);
    TEST_ASSERT_TRUE_MESSAGE(module.isReplaying(), "another slot's change leaves it running");
    module.forgetChannel(1);
    TEST_ASSERT_FALSE_MESSAGE(module.isReplaying(), "a replay on a changed slot must stop");

    module.replaying(LOCAL, StoreForwardModule::ANY_CHANNEL);
    module.forgetChannel(1);
    TEST_ASSERT_TRUE_MESSAGE(module.isReplaying(), "our own phone's replay is not limited to a slot");
}

// On an ESP32 S&F server, MeshService::sendToPhone() drops incoming text and the attached phone
// gets it from this history instead: getForPhone() -> preparePayload(us, 0, local=true) builds a
// fresh packet from the stored record. The phone files a DM by pki_encrypted (Android puts it in
// the PKI conversation only when it is set), so a record that drops the flag turns every PKI DM
// into an unauthenticated channel DM in a second chat - issue #12594. The channel DM is the
// control: the flag must come from the record, not be set on every replay.
//
// Regression guarded: deleting the store in historyAdd() or the restore in preparePayload()
// fails the first assertion; restoring `true` unconditionally fails the second.
void test_localReplay_keeps_pki_encrypted_from_receipt(void)
{
    NodeDB *savedNodeDB = nodeDB;
    Router *savedRouter = router;
    nodeDB = new NodeDB(); // allocDataPacket() -> Router::allocForSending() reads nodeDB->getNodeNum()
    router = new Router();
    const NodeNum us = nodeDB->getNodeNum();
    configureServer(); // the NodeDB constructor loaded the default config: CLIENT, S&F off

    StoreForwardModule module;
    TEST_ASSERT_TRUE(module.isServer());

    auto pkiDm = makeText(PEER, us, 0x2001);
    pkiDm.pki_encrypted = true;
    auto channelDm = makeText(OTHER, us, 0x2002);
    module.historyAdd(pkiDm);
    module.historyAdd(channelDm);

    meshtastic_MeshPacket *first = module.preparePayload(us, 0, true);
    TEST_ASSERT_NOT_NULL(first);
    TEST_ASSERT_EQUAL_HEX32(0x2001, first->id);
    TEST_ASSERT_TRUE_MESSAGE(first->pki_encrypted, "a PKI DM replayed to our phone lost pki_encrypted");
    packetPool.release(first);

    meshtastic_MeshPacket *second = module.preparePayload(us, 0, true);
    TEST_ASSERT_NOT_NULL(second);
    TEST_ASSERT_EQUAL_HEX32(0x2002, second->id);
    TEST_ASSERT_FALSE_MESSAGE(second->pki_encrypted, "a channel DM replayed to our phone was marked pki_encrypted");
    packetPool.release(second);

    delete router;
    router = savedRouter;
    delete nodeDB;
    nodeDB = savedNodeDB;
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_historyAdd_counts_requester_and_broadcast_only);
    RUN_TEST(test_historyAdd_full_ring_overwrites_from_the_start);
    RUN_TEST(test_replay_sends_broadcasts_only_from_the_proven_channel);
    RUN_TEST(test_replay_channel_is_the_one_the_request_proved);
    RUN_TEST(test_slot_change_stops_a_replay_limited_to_it);
    RUN_TEST(test_localReplay_keeps_pki_encrypted_from_receipt);
    exit(UNITY_END());
}

void loop() {}

#else

void setUp(void) {}
void tearDown(void) {}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    exit(UNITY_END());
}

void loop() {}

#endif
