// ExternalNotificationModule::handleReceived() in src/modules/ExternalNotificationModule.cpp retains
// buzzerShouldAlert for an active alert, but per-packet buzzer effects must not use that latched state.
//
// PR #12356 requires one ringtone start per alert, with repeats only while nag_timeout is active.
// Pins the observable alert and nag state in ExternalNotificationModule::handleReceived()
// (src/modules/ExternalNotificationModule.cpp), guarding against muted mid-alert messages restarting
// the ringtone, DIRECT_MSG_ONLY broadcasts latching or arming nag, and regressions that suppress
// direct messages or bell alerts.

#include "Arduino.h"
#include "MeshTypes.h"
#include "TestUtil.h"
#include <cstring>
#include <unity.h>

#include "configuration.h"
#include "mesh/Channels.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "modules/ExternalNotificationModule.h"
#include "support/MockMeshService.h"

namespace
{
constexpr NodeNum LOCAL_NODE = 0x11111111;
constexpr NodeNum SENDER = 0x22222222;
constexpr uint32_t kOriginalNagCycleCutoff = 50000;
constexpr uint32_t kNagTimeoutSeconds = 30;
constexpr uint8_t kAsciiBell = 7;

class ExternalNotificationProbe : public ExternalNotificationModule
{
  public:
    using ExternalNotificationModule::buzzerShouldAlert;
    using ExternalNotificationModule::handleReceived;
    using ExternalNotificationModule::isNagging;
};

NodeDB *testNodeDB;
MockMeshService *mockService;
ExternalNotificationProbe *probe;

meshtastic_MeshPacket makeMessage(bool withBell)
{
    meshtastic_MeshPacket packet = meshtastic_MeshPacket_init_zero;
    packet.from = SENDER;
    packet.to = NODENUM_BROADCAST;
    packet.channel = 0;
    packet.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    packet.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    const uint8_t text[] = {'t', 'e', 's', 't'};
    memcpy(packet.decoded.payload.bytes, text, sizeof(text));
    packet.decoded.payload.size = sizeof(text);
    if (withBell)
        packet.decoded.payload.bytes[packet.decoded.payload.size++] = kAsciiBell;
    return packet;
}

void setPrimaryMuted(bool muted)
{
    meshtastic_Channel &channel = channels.getByIndex(0);
    channel.index = 0;
    channel.has_settings = true;
    channel.role = meshtastic_Channel_Role_PRIMARY;
    channel.settings.has_module_settings = true;
    channel.settings.module_settings.is_muted = muted;
    channels.onConfigChanged();
}

void prepareDirectOnlyUnmutedMessage()
{
    config.device.buzzer_mode = meshtastic_Config_DeviceConfig_BuzzerMode_DIRECT_MSG_ONLY;
    setPrimaryMuted(false);
}

void prepareActiveAlert(bool buzzerOutputOn)
{
    probe->buzzerShouldAlert = true;
    probe->isNagging = true;
    probe->nagCycleCutoff = kOriginalNagCycleCutoff;
    probe->setExternalState(2, buzzerOutputOn);
}

void receiveAndAssertNagCycleArmed(const meshtastic_MeshPacket &packet)
{
    const uint32_t startMs = millis();
    probe->handleReceived(packet);
    const uint32_t endMs = millis();
    const uint32_t nagDurationMs = moduleConfig.external_notification.nag_timeout * 1000UL;
    const uint32_t armedAtMs = probe->nagCycleCutoff - nagDurationMs;
    TEST_ASSERT_TRUE(static_cast<uint32_t>(armedAtMs - startMs) <= static_cast<uint32_t>(endMs - startMs));
}
} // namespace

void setUp(void)
{
    memset(&config, 0, sizeof(config));
    memset(&moduleConfig, 0, sizeof(moduleConfig));
    memset(&channelFile, 0, sizeof(channelFile));
    channels.initDefaults();
    channels.onConfigChanged();
    myNodeInfo.my_node_num = LOCAL_NODE;

    testNodeDB = new NodeDB();
    nodeDB = testNodeDB;
    myNodeInfo.my_node_num = LOCAL_NODE;

    mockService = new MockMeshService();
    service = mockService;

    memset(&config, 0, sizeof(config));
    memset(&moduleConfig, 0, sizeof(moduleConfig));
    memset(&channelFile, 0, sizeof(channelFile));
    channels.initDefaults();
    channels.onConfigChanged();

    config.device.buzzer_mode = meshtastic_Config_DeviceConfig_BuzzerMode_ALL_ENABLED;
    moduleConfig.external_notification.enabled = true;
    moduleConfig.external_notification.alert_message_buzzer = true;
    moduleConfig.external_notification.alert_bell_buzzer = true;
    moduleConfig.external_notification.nag_timeout = kNagTimeoutSeconds;

    probe = new ExternalNotificationProbe();
    externalNotificationModule = probe;
}

void tearDown(void)
{
    externalNotificationModule = nullptr;
    delete probe;
    probe = nullptr;
    service = nullptr;
    delete mockService;
    mockService = nullptr;
    nodeDB = nullptr;
    delete testNodeDB;
    testNodeDB = nullptr;
}

void test_muted_non_bell_message_keeps_active_alert_without_rearming()
{
    setPrimaryMuted(true);
    prepareActiveAlert(true);

    const meshtastic_MeshPacket packet = makeMessage(false);
    TEST_ASSERT_TRUE(isMutedForPacket(packet));
    probe->handleReceived(packet);

    TEST_ASSERT_TRUE(probe->buzzerShouldAlert);
    TEST_ASSERT_TRUE(probe->isNagging);
    TEST_ASSERT_EQUAL_UINT32(kOriginalNagCycleCutoff, probe->nagCycleCutoff);
}

void test_unmuted_message_triggers_buzzer_and_arms_nag_cycle()
{
    setPrimaryMuted(false);
    prepareActiveAlert(false);

    const meshtastic_MeshPacket packet = makeMessage(false);
    TEST_ASSERT_FALSE(isMutedForPacket(packet));
    receiveAndAssertNagCycleArmed(packet);

    TEST_ASSERT_TRUE(probe->buzzerShouldAlert);
    TEST_ASSERT_TRUE(probe->isNagging);
    TEST_ASSERT_TRUE(probe->getExternal(2));
}

void test_muted_bell_message_still_triggers_buzzer()
{
    setPrimaryMuted(true);
    prepareActiveAlert(false);

    const meshtastic_MeshPacket packet = makeMessage(true);
    TEST_ASSERT_TRUE(isMutedForPacket(packet));
    receiveAndAssertNagCycleArmed(packet);

    TEST_ASSERT_TRUE(probe->buzzerShouldAlert);
    TEST_ASSERT_TRUE(probe->isNagging);
    TEST_ASSERT_TRUE(probe->getExternal(2));
}

void test_direct_msg_only_broadcast_does_not_latch_or_arm_nag()
{
    prepareDirectOnlyUnmutedMessage();
    const meshtastic_MeshPacket packet = makeMessage(false);

    TEST_ASSERT_EQUAL_UINT32(NODENUM_BROADCAST, packet.to);
    TEST_ASSERT_FALSE(probe->buzzerShouldAlert);
    TEST_ASSERT_FALSE(probe->isNagging);
    probe->handleReceived(packet);

    TEST_ASSERT_FALSE(probe->buzzerShouldAlert);
    TEST_ASSERT_FALSE(probe->isNagging);
}

void test_direct_msg_only_local_dm_latches_and_arms_nag()
{
    prepareDirectOnlyUnmutedMessage();
    meshtastic_MeshPacket packet = makeMessage(false);
    packet.to = LOCAL_NODE;

    TEST_ASSERT_FALSE(probe->buzzerShouldAlert);
    TEST_ASSERT_FALSE(probe->isNagging);
    probe->handleReceived(packet);

    TEST_ASSERT_TRUE(probe->buzzerShouldAlert);
    TEST_ASSERT_TRUE(probe->isNagging);
}

void test_direct_msg_only_broadcast_bell_latches_and_arms_nag()
{
    prepareDirectOnlyUnmutedMessage();
    const meshtastic_MeshPacket packet = makeMessage(true);

    TEST_ASSERT_EQUAL_UINT32(NODENUM_BROADCAST, packet.to);
    TEST_ASSERT_FALSE(probe->buzzerShouldAlert);
    TEST_ASSERT_FALSE(probe->isNagging);
    probe->handleReceived(packet);

    TEST_ASSERT_TRUE(probe->buzzerShouldAlert);
    TEST_ASSERT_TRUE(probe->isNagging);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_muted_non_bell_message_keeps_active_alert_without_rearming);
    RUN_TEST(test_unmuted_message_triggers_buzzer_and_arms_nag_cycle);
    RUN_TEST(test_muted_bell_message_still_triggers_buzzer);
    RUN_TEST(test_direct_msg_only_broadcast_does_not_latch_or_arm_nag);
    RUN_TEST(test_direct_msg_only_local_dm_latches_and_arms_nag);
    RUN_TEST(test_direct_msg_only_broadcast_bell_latches_and_arms_nag);
    exit(UNITY_END());
}

void loop() {}
