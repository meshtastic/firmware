// Which direct messages on a channel named 'serial' or 'gpio' skip PKC: wouldEncryptWithPKC() in src/mesh/Router.cpp.
//
// Why: SerialModuleRadio (SERIAL_APP) and RemoteHardwareModule (REMOTE_HARDWARE_APP) accept a packet only when it
// arrived on their named channel, and a PKC packet arrives on no channel, so those two ports on those two channels
// must use the channel key. Every other port must not. A DM to a node goes out on the channel the node was last heard
// on, which a NodeInfo carrying that node's own public key can set; any member of a 'serial' channel could
// therefore move a contact's DMs onto it, and an exemption keyed on the channel name alone would then send that
// contact's texts under the group key, readable by every member, while the contact still shows as verified.
// Regression guarded: the exemption applying to text (or any other port) by channel name alone, through a learned
// channel or an explicit one, and the exemption lost for the serial and remote hardware modules, which would stop
// them working on direct messages.

#include "MeshTypes.h"
#include "TestUtil.h"
#include <unity.h>

#include "airtime.h"
#include "mesh/Channels.h"
#include "mesh/CryptoEngine.h"
#include "mesh/MeshRadio.h"
#include "mesh/NodeDB.h"
#include "mesh/Router.h"
#include <cstring>
#include <memory>
#include <vector>

namespace
{

constexpr NodeNum kLocalNode = 0x11111111;
constexpr NodeNum kPeer = 0x33333333;
constexpr ChannelIndex kPrimary = 0;
constexpr ChannelIndex kNamed = 1; // renamed by each test to 'serial', 'gpio' or something else

class TestNodeDB : public NodeDB
{
  public:
    void useTestNodes()
    {
        testNodes.clear();
        meshNodes = &testNodes;
        numMeshNodes = 0;
    }

    void addNode(NodeNum num, ChannelIndex channel, const uint8_t *publicKey)
    {
        meshtastic_NodeInfoLite node = meshtastic_NodeInfoLite_init_zero;
        node.num = num;
        node.channel = channel;
        node.public_key.size = 32;
        memcpy(node.public_key.bytes, publicKey, 32);
        testNodes.push_back(node);
        meshNodes = &testNodes;
        numMeshNodes = testNodes.size();
    }

  private:
    std::vector<meshtastic_NodeInfoLite> testNodes;
};

class CaptureRadio : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *packet) override
    {
        packets.push_back(*packet);
        packetPool.release(packet);
        return ERRNO_OK;
    }

    uint32_t getPacketTime(uint32_t, bool = false) override { return 0; }

    std::vector<meshtastic_MeshPacket> packets;
};

struct SavedGlobals {
    meshtastic_LocalConfig config;
    meshtastic_ChannelFile channelFile;
    meshtastic_User owner;
    meshtastic_MyNodeInfo myNodeInfo;
    NodeDB *nodeDB;
    Router *router;
    AirTime *airTime;
};

SavedGlobals saved;
TestNodeDB *testNodeDB = nullptr;
Router *testRouter = nullptr;
CaptureRadio *captureRadio = nullptr;
AirTime *testAirTime = nullptr;
meshtastic_User peer;

static void installChannel(ChannelIndex index, meshtastic_Channel_Role role, const char *name, uint8_t keyBase)
{
    meshtastic_Channel &ch = channelFile.channels[index];
    memset(&ch, 0, sizeof(ch));
    ch.index = index;
    ch.role = role;
    ch.has_settings = true;
    strncpy(ch.settings.name, name, sizeof(ch.settings.name) - 1);
    ch.settings.psk.size = 32;
    for (size_t i = 0; i < ch.settings.psk.size; ++i)
        ch.settings.psk.bytes[i] = static_cast<uint8_t>(keyBase + i);
}

static void nameChannel(const char *name)
{
    strncpy(channelFile.channels[kNamed].settings.name, name, sizeof(channelFile.channels[kNamed].settings.name) - 1);
    channels.onConfigChanged();
}

// A DM from the local client on channel 0, as an app sends it, unless the test names a channel.
static const meshtastic_MeshPacket &sendDm(meshtastic_PortNum port, ChannelIndex channel = kPrimary, bool askForPki = false)
{
    meshtastic_MeshPacket *p = testRouter->allocForSending();
    TEST_ASSERT_NOT_NULL(p);
    p->to = kPeer;
    p->channel = channel;
    p->pki_encrypted = askForPki;
    p->decoded.portnum = port;
    p->decoded.payload.size = 1;
    p->decoded.payload.bytes[0] = 0x5a;
    const size_t before = captureRadio->packets.size();
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, testRouter->sendLocal(p, RX_SRC_USER));
    TEST_ASSERT_EQUAL_UINT32(before + 1, captureRadio->packets.size());
    return captureRadio->packets.back();
}

// The reporter's sequence: a verified contact, then a NodeInfo heard on 'serial' carrying the contact's own key.
static void test_text_toContactLearnedOnSerial_staysPki()
{
    nameChannel("serial");
    meshtastic_NodeInfoLite *contact = nodeDB->getMeshNode(kPeer);
    contact->bitfield |= NODEINFO_BITFIELD_IS_KEY_MANUALLY_VERIFIED_MASK;
    TEST_ASSERT_TRUE(sendDm(meshtastic_PortNum_TEXT_MESSAGE_APP).pki_encrypted);

    TEST_ASSERT_TRUE(nodeDB->updateUser(kPeer, peer, kNamed, false));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(kNamed, nodeDB->getMeshNode(kPeer)->channel, "the NodeInfo did not move the contact");

    TEST_ASSERT_TRUE_MESSAGE(sendDm(meshtastic_PortNum_TEXT_MESSAGE_APP).pki_encrypted,
                             "a text to a contact learned on 'serial' went out under the channel key");
}

static void test_text_onGpioChannel_staysPki()
{
    nameChannel("GPIO"); // channel names match case-insensitively
    TEST_ASSERT_TRUE(sendDm(meshtastic_PortNum_TEXT_MESSAGE_APP, kNamed).pki_encrypted);
}

static void test_remoteHardware_onSerialChannel_staysPki()
{
    nameChannel("serial");
    TEST_ASSERT_TRUE_MESSAGE(sendDm(meshtastic_PortNum_REMOTE_HARDWARE_APP, kNamed).pki_encrypted,
                             "only SERIAL_APP may skip PKC on 'serial'");
}

static void test_serialApp_onSerialChannel_usesChannelKey()
{
    nameChannel("serial");
    TEST_ASSERT_FALSE(sendDm(meshtastic_PortNum_SERIAL_APP, kNamed).pki_encrypted);
}

static void test_remoteHardware_onGpioChannel_usesChannelKey()
{
    nameChannel("gpio");
    TEST_ASSERT_FALSE(sendDm(meshtastic_PortNum_REMOTE_HARDWARE_APP, kNamed).pki_encrypted);
}

static void test_serialApp_onOtherChannel_staysPki()
{
    nameChannel("team");
    TEST_ASSERT_TRUE(sendDm(meshtastic_PortNum_SERIAL_APP, kNamed).pki_encrypted);
}

static void test_serialApp_askingForPki_onSerialChannel_staysPki()
{
    nameChannel("serial");
    TEST_ASSERT_TRUE(sendDm(meshtastic_PortNum_SERIAL_APP, kNamed, true).pki_encrypted);
}

} // namespace

void setUp(void)
{
    saved.config = config;
    saved.channelFile = channelFile;
    saved.owner = owner;
    saved.myNodeInfo = myNodeInfo;
    saved.nodeDB = nodeDB;
    saved.router = router;
    saved.airTime = airTime;

    testNodeDB = new TestNodeDB();
    testNodeDB->useTestNodes();
    nodeDB = testNodeDB;

    memset(&config, 0, sizeof(config));
    config.lora.override_duty_cycle = true;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    config.has_security = true;
    // COMPATIBLE: an unsigned NodeInfo is accepted, as the reporter's setup had it
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE;
    crypto->generateKeyPair(config.security.public_key.bytes, config.security.private_key.bytes);
    config.security.public_key.size = config.security.private_key.size = 32;
    crypto->setDHPrivateKey(config.security.private_key.bytes);
    memset(&owner, 0, sizeof(owner));
    memset(&myNodeInfo, 0, sizeof(myNodeInfo));
    myNodeInfo.my_node_num = kLocalNode;

    memset(&channelFile, 0, sizeof(channelFile));
    channelFile.channels_count = 2;
    installChannel(kPrimary, meshtastic_Channel_Role_PRIMARY, "primary", 0x10);
    installChannel(kNamed, meshtastic_Channel_Role_SECONDARY, "team", 0x80);
    channels.onConfigChanged();

    peer = meshtastic_User_init_zero;
    uint8_t unused[32];
    crypto->generateKeyPair(peer.public_key.bytes, unused);
    peer.public_key.size = 32;
    testNodeDB->addNode(kPeer, kPrimary, peer.public_key.bytes);

    testAirTime = new AirTime();
    airTime = testAirTime;
    testRouter = new Router();
    router = testRouter;
    std::unique_ptr<CaptureRadio> radio(new CaptureRadio());
    captureRadio = radio.get();
    testRouter->addInterface(std::move(radio));
}

void tearDown(void)
{
    router = nullptr;
    delete testRouter;
    testRouter = nullptr;
    captureRadio = nullptr;
    delete testNodeDB;
    testNodeDB = nullptr;
    delete testAirTime;
    testAirTime = nullptr;

    config = saved.config;
    channelFile = saved.channelFile;
    owner = saved.owner;
    myNodeInfo = saved.myNodeInfo;
    channels.onConfigChanged();
    nodeDB = saved.nodeDB;
    router = saved.router;
    airTime = saved.airTime;
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
#if !(MESHTASTIC_EXCLUDE_PKI)
    RUN_TEST(test_text_toContactLearnedOnSerial_staysPki);
    RUN_TEST(test_text_onGpioChannel_staysPki);
    RUN_TEST(test_remoteHardware_onSerialChannel_staysPki);
    RUN_TEST(test_serialApp_onSerialChannel_usesChannelKey);
    RUN_TEST(test_remoteHardware_onGpioChannel_usesChannelKey);
    RUN_TEST(test_serialApp_onOtherChannel_staysPki);
    RUN_TEST(test_serialApp_askingForPki_onSerialChannel_staysPki);
#endif
    exit(UNITY_END());
}

void loop() {}
