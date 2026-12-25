// The remote hardware pin allowlist and watch in src/modules/RemoteHardwareModule.cpp, and the pin list AdminModule
// returns for get_node_remote_hardware_pins_request.
//
// Why: allow_undefined_pin_access is off by default, so available_pins is what keeps a gpio channel member off the
// other pins. A watched pin's level belongs to that channel, whose members alone may read the pin. A client can only
// offer a node's pins if the reply lists them.
// Regressions guarded: summing the rows' bits, where four empty rows carry into pin 2 and open it; broadcasting a
// watched pin's change on the primary channel or a disabled one, or losing it when the send is refused; and a pin list request
// that reaches no handler, or a reply with no count or no pin, which encodes as nothing.

#include "MeshTypes.h" // include BEFORE TestUtil.h
#include "TestUtil.h"
#include <unity.h>

#include "UptimeClock.h"
#include "mesh/Channels.h"
#include "mesh/NodeDB.h"
#include "mesh/Router.h"
#include "mesh/mesh-pb-constants.h"
#include "modules/RemoteHardwareModule.h"
#include "support/AdminModuleTestShim.h"
#include "support/MockMeshService.h"
#include <cstring>
#include <memory>
#include <vector>

namespace
{

constexpr NodeNum kLocalNode = 0x11111111;
constexpr ChannelIndex kPrimary = 0;
constexpr ChannelIndex kSecondary = 2; // not 1, so an index is not mistaken for a flag
constexpr uint32_t kPastWatchInterval = 60 * 1000;

class StubRadioInterface : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }
    uint32_t getPacketTime(uint32_t, bool = false) override { return 0; }
};

// Keeps each packet as it reaches Router::send, where its channel is still an index.
class RecordingRouter : public Router
{
  public:
    RecordingRouter() { addInterface(std::unique_ptr<RadioInterface>(new StubRadioInterface())); }

    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        sent.push_back(*p);
        packetPool.release(p);
        return result;
    }

    ErrorCode result = ERRNO_OK;
    std::vector<meshtastic_MeshPacket> sent;
};

class RemoteHardwareTestShim : public RemoteHardwareModule
{
  public:
    using RemoteHardwareModule::handleReceivedProtobuf;
    using RemoteHardwareModule::runOnce;
};

struct SavedGlobals {
    meshtastic_LocalConfig config;
    meshtastic_LocalModuleConfig moduleConfig;
    meshtastic_ChannelFile channelFile;
    meshtastic_MyNodeInfo myNodeInfo;
    meshtastic_DeviceState devicestate;
    Router *router;
    MeshService *service;
};

SavedGlobals saved;
RecordingRouter *testRouter = nullptr;
MockMeshService *mockService = nullptr;
// Freed in tearDown: a failed assertion skips destructors, and both register themselves globally.
RemoteHardwareTestShim *remoteHardware = nullptr;
AdminModuleTestShim *admin = nullptr;

void installChannel(ChannelIndex index, meshtastic_Channel_Role role, const char *name)
{
    meshtastic_Channel &ch = channelFile.channels[index];
    ch.index = index;
    ch.role = role;
    ch.has_settings = true;
    strncpy(ch.settings.name, name, sizeof(ch.settings.name) - 1);
}

meshtastic_ModuleConfig_RemoteHardwareConfig listing(const std::vector<uint8_t> &pins)
{
    meshtastic_ModuleConfig_RemoteHardwareConfig conf = meshtastic_ModuleConfig_RemoteHardwareConfig_init_zero;
    conf.enabled = true;
    conf.available_pins_count = pins.size();
    for (size_t i = 0; i < pins.size(); i++)
        conf.available_pins[i].gpio_pin = pins[i];
    return conf;
}

// Nobody listed the pin, so none is touched; the first poll still reports its level.
RemoteHardwareTestShim &watchPin5()
{
    remoteHardware = new RemoteHardwareTestShim();
    meshtastic_HardwareMessage watch = meshtastic_HardwareMessage_init_zero;
    watch.type = meshtastic_HardwareMessage_Type_WATCH_GPIOS;
    watch.gpio_mask = 1ULL << 5;
    const meshtastic_MeshPacket request = meshtastic_MeshPacket_init_zero;
    remoteHardware->handleReceivedProtobuf(request, &watch);
    return *remoteHardware;
}

meshtastic_AdminMessage pinsRequest()
{
    meshtastic_AdminMessage request = meshtastic_AdminMessage_init_zero;
    request.which_payload_variant = meshtastic_AdminMessage_get_node_remote_hardware_pins_request_tag;
    request.get_node_remote_hardware_pins_request = true;
    return request;
}

// The channel the first report of a watch goes out on.
ChannelIndex channelOfWatchReport()
{
    RemoteHardwareTestShim &module = watchPin5();
    module.runOnce();

    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_INT(meshtastic_PortNum_REMOTE_HARDWARE_APP, testRouter->sent[0].decoded.portnum);
    return testRouter->sent[0].channel;
}

void test_pinMask_listedPins()
{
    TEST_ASSERT_EQUAL_HEX64((1ULL << 4) | (1ULL << 33), remoteHardwarePinMask(listing({4, 33})));
}

void test_pinMask_unsetRows_openNoPin()
{
    TEST_ASSERT_EQUAL_HEX64(0, remoteHardwarePinMask(listing({})));
    TEST_ASSERT_EQUAL_HEX64(0, remoteHardwarePinMask(listing({0, 0, 0, 0})));
}

void test_pinMask_repeatedPin_doesNotOpenTheNext()
{
    TEST_ASSERT_EQUAL_HEX64(1ULL << 7, remoteHardwarePinMask(listing({7, 7})));
}

void test_pinMask_pinsPastTheMask_areIgnored()
{
    TEST_ASSERT_EQUAL_HEX64(1ULL << 63, remoteHardwarePinMask(listing({63, 64, 68})));
}

void test_watchReport_goesOutOnTheGpioChannel()
{
    installChannel(kSecondary, meshtastic_Channel_Role_SECONDARY, "gpio");
    TEST_ASSERT_EQUAL_UINT8(kSecondary, channelOfWatchReport());
}

void test_watchReport_withoutAGpioChannel_goesOutOnThePrimary()
{
    installChannel(kSecondary, meshtastic_Channel_Role_SECONDARY, "team");
    TEST_ASSERT_EQUAL_UINT8(kPrimary, channelOfWatchReport());
}

void test_watchReport_skipsADisabledGpioChannel()
{
    installChannel(kSecondary - 1, meshtastic_Channel_Role_DISABLED, "gpio");
    installChannel(kSecondary, meshtastic_Channel_Role_SECONDARY, "gpio");
    TEST_ASSERT_EQUAL_UINT8(kSecondary, channelOfWatchReport());
}

void test_watchReport_thatWasNotSent_isSentNextTime()
{
    RemoteHardwareTestShim &module = watchPin5();
    testRouter->result = ERRNO_NO_INTERFACES;
    module.runOnce();
    testRouter->result = ERRNO_OK;
    Time::setTestMillis(2 * kPastWatchInterval);
    module.runOnce();
    Time::setTestMillis(3 * kPastWatchInterval);
    module.runOnce();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, testRouter->sent.size(), "one refused, one sent, and no repeat of an unchanged pin");
}

// Decoded from the wire: a missing count or has_pin is only lost in the encoding.
meshtastic_NodeRemoteHardwarePinsResponse askForPins()
{
    meshtastic_AdminMessage request = pinsRequest();
    meshtastic_MeshPacket packet = meshtastic_MeshPacket_init_zero;
    packet.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    packet.decoded.want_response = true;
    admin->handleReceivedProtobuf(packet, &request);
    TEST_ASSERT_NOT_NULL(admin->reply());

    meshtastic_AdminMessage reply = meshtastic_AdminMessage_init_zero;
    const auto &payload = admin->reply()->decoded.payload;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(payload.bytes, payload.size, &meshtastic_AdminMessage_msg, &reply));
    TEST_ASSERT_EQUAL_INT(meshtastic_AdminMessage_get_node_remote_hardware_pins_response_tag, reply.which_payload_variant);
    return reply.get_node_remote_hardware_pins_response;
}

void test_pinsReply_listsTheNodesUsablePins()
{
    moduleConfig.remote_hardware = listing({4, 0, 64, 33});
    strcpy(moduleConfig.remote_hardware.available_pins[3].name, "Gate");
    const auto pins = askForPins();
    TEST_ASSERT_EQUAL_UINT32(2, pins.node_remote_hardware_pins_count);
    TEST_ASSERT_EQUAL_HEX32(kLocalNode, pins.node_remote_hardware_pins[0].node_num);
    TEST_ASSERT_EQUAL_UINT8(4, pins.node_remote_hardware_pins[0].pin.gpio_pin);
    TEST_ASSERT_EQUAL_UINT8(33, pins.node_remote_hardware_pins[1].pin.gpio_pin);
    TEST_ASSERT_EQUAL_STRING("Gate", pins.node_remote_hardware_pins[1].pin.name);
}

void test_pinsReply_whenDisabled_listsNoPins()
{
    moduleConfig.remote_hardware = listing({4});
    moduleConfig.remote_hardware.enabled = false;
    TEST_ASSERT_EQUAL_UINT32(0, askForPins().node_remote_hardware_pins_count);
}

// Building a reply can rotate the session key, and nobody would learn the new one.
void test_pinsRequest_withoutWantResponse_buildsNoReply()
{
    meshtastic_AdminMessage request = pinsRequest();
    meshtastic_MeshPacket packet = meshtastic_MeshPacket_init_zero;
    packet.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    admin->handleReceivedProtobuf(packet, &request);
    TEST_ASSERT_NULL(admin->reply());
}

} // namespace

void setUp(void)
{
    if (!nodeDB)
        nodeDB = new NodeDB(); // loads its own config, so before this test's
    saved = {config, moduleConfig, channelFile, myNodeInfo, devicestate, router, service};

    config = meshtastic_LocalConfig_init_zero;
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    moduleConfig.remote_hardware.enabled = true;
    myNodeInfo.my_node_num = kLocalNode;
    devicestate.node_remote_hardware_pins_count = 0;

    memset(&channelFile, 0, sizeof(channelFile));
    channelFile.channels_count = kSecondary + 1;
    installChannel(kPrimary, meshtastic_Channel_Role_PRIMARY, "primary");
    channels.onConfigChanged();

    mockService = new MockMeshService();
    service = mockService;
    testRouter = new RecordingRouter();
    router = testRouter;
    admin = new AdminModuleTestShim();

    // A watch reports at most every 30 seconds, counted from 0.
    Time::setTestMillis(kPastWatchInterval);
}

void tearDown(void)
{
    Time::useRealClock();
    delete remoteHardware;
    remoteHardware = nullptr;
    admin->drainReply();
    delete admin;
    while (meshtastic_MeshPacket *queued = mockService->getForPhone())
        packetPool.release(queued);
    service = saved.service;
    delete mockService;
    router = saved.router;
    delete testRouter;
    config = saved.config;
    moduleConfig = saved.moduleConfig;
    channelFile = saved.channelFile;
    myNodeInfo = saved.myNodeInfo;
    devicestate = saved.devicestate;
    channels.onConfigChanged();
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_pinMask_listedPins);
    RUN_TEST(test_pinMask_unsetRows_openNoPin);
    RUN_TEST(test_pinMask_repeatedPin_doesNotOpenTheNext);
    RUN_TEST(test_pinMask_pinsPastTheMask_areIgnored);
    RUN_TEST(test_watchReport_goesOutOnTheGpioChannel);
    RUN_TEST(test_watchReport_withoutAGpioChannel_goesOutOnThePrimary);
    RUN_TEST(test_watchReport_skipsADisabledGpioChannel);
    RUN_TEST(test_watchReport_thatWasNotSent_isSentNextTime);
    RUN_TEST(test_pinsReply_listsTheNodesUsablePins);
    RUN_TEST(test_pinsReply_whenDisabled_listsNoPins);
    RUN_TEST(test_pinsRequest_withoutWantResponse_buildsNoReply);
    exit(UNITY_END());
}

void loop() {}
