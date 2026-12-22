// Regression and behavior tests for BaseUI 1-click "Resend Failed" in
// menuHandler::messageResponseMenu() and deferred cooperative dispatch in CannedMessageModule.
#include "MeshTypes.h"
#include "TestUtil.h"
#include <unity.h>

#if HAS_SCREEN

#include "Channels.h"
#include "CryptoEngine.h"
#include "MeshService.h"
#include "MessageStore.h"
#include "NodeDB.h"
#include "airtime.h"
#if ARCH_PORTDUINO
#include "PortduinoGlue.h"
#endif
#include "configuration.h"
#include "graphics/Screen.h"
#include "graphics/ScreenFonts.h"
#include "graphics/SharedUIDisplay.h"
#include "graphics/draw/MenuHandler.h"
#include "graphics/draw/MessageRenderer.h"
#include "graphics/draw/NotificationRenderer.h"
#include "input/InputBroker.h"
#include "main.h"
#include "mesh/RadioInterface.h"
#include "mesh/Router.h"
#include "modules/CannedMessageModule.h"
#include "support/MockMeshService.h"
#include <cstring>
#include <memory>
#include <pb_encode.h>
#include <string>
#include <vector>

extern MessageStore messageStore;
extern CannedMessageModule *cannedMessageModule;

namespace
{

constexpr NodeNum LOCAL_NODE = 0x11223344;
constexpr NodeNum PEER_A = 0x55667788;
constexpr NodeNum PEER_B = 0x99AABBCC;

struct SentRecord {
    PacketId id;
    NodeNum to;
    ChannelIndex channel;
    meshtastic_PortNum portnum;
    size_t payloadSize;
    bool pkiEncrypted;
    meshtastic_Routing_Error encodeResult = meshtastic_Routing_Error_NONE;
    bool encodedPki = false;
    std::string text;
};

class StubRadio : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }
    uint32_t getPacketTime(uint32_t, bool) override { return 100; }
};

class ResendProbe : public CannedMessageModule
{
  public:
    using CannedMessageModule::getUIFrameObservable;
    using CannedMessageModule::handleInputEvent;
    using CannedMessageModule::handleReceived;
    using CannedMessageModule::interceptingKeyboardInput;
    using CannedMessageModule::runOnce;
    using CannedMessageModule::splitConfiguredMessages;
    using CannedMessageModule::wantPacket;
};

class CapturingRouter : public Router
{
  public:
    std::vector<SentRecord> sent;
    bool verifyPerhapsEncode = false;
    ErrorCode forcedSendError = ERRNO_OK;
    bool invokeSyncNakOnError = false;
    meshtastic_Routing_Error syncNakReason = meshtastic_Routing_Error_DUTY_CYCLE_LIMIT;

    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        if (forcedSendError != ERRNO_OK) {
            const ErrorCode err = forcedSendError;
            const PacketId rejectedId = p->id;
            const NodeNum rejectedTo = p->to;
            const ChannelIndex rejectedCh = p->channel;
            if (err != ERRNO_SHOULD_RELEASE) {
                packetPool.release(p);
            }
            if (invokeSyncNakOnError && cannedMessageModule) {
                meshtastic_Routing routing = meshtastic_Routing_init_default;
                routing.which_variant = meshtastic_Routing_error_reason_tag;
                routing.error_reason = syncNakReason;
                meshtastic_MeshPacket nak = meshtastic_MeshPacket_init_zero;
                nak.from = LOCAL_NODE;
                nak.to = LOCAL_NODE;
                nak.channel = rejectedCh;
                nak.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
                nak.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
                nak.decoded.request_id = rejectedId;
                nak.decoded.dest = rejectedTo;
                nak.decoded.payload.size = pb_encode_to_bytes(nak.decoded.payload.bytes, sizeof(nak.decoded.payload.bytes),
                                                              &meshtastic_Routing_msg, &routing);
                static_cast<ResendProbe *>(cannedMessageModule)->handleReceived(nak);
            }
            return err;
        }
        SentRecord rec;
        rec.id = p->id;
        rec.to = p->to;
        rec.channel = p->channel;
        rec.portnum = p->decoded.portnum;
        rec.payloadSize = p->decoded.payload.size;
        rec.pkiEncrypted = p->pki_encrypted;
        if (p->which_payload_variant == meshtastic_MeshPacket_decoded_tag && p->decoded.payload.size > 0) {
            rec.text.assign(reinterpret_cast<const char *>(p->decoded.payload.bytes), p->decoded.payload.size);
        }
        if (verifyPerhapsEncode) {
            rec.encodeResult = perhapsEncode(p);
            rec.encodedPki = p->pki_encrypted;
        }
        sent.push_back(rec);
        return ERRNO_SHOULD_RELEASE;
    }
};

class FrameEventSpy
{
  public:
    int switchToTextMessage = 0;
    int regenerateFrameset = 0;

    CallbackObserver<FrameEventSpy, const UIFrameEvent *> observer =
        CallbackObserver<FrameEventSpy, const UIFrameEvent *>(this, &FrameEventSpy::onFrameEvent);

    int onFrameEvent(const UIFrameEvent *e)
    {
        if (!e) {
            return 0;
        }
        if (e->action == UIFrameEvent::Action::SWITCH_TO_TEXTMESSAGE) {
            switchToTextMessage++;
        } else if (e->action == UIFrameEvent::Action::REGENERATE_FRAMESET) {
            regenerateFrameset++;
        }
        return 0;
    }
};

AirTime *testAirTime = nullptr;
NodeDB *testNodeDB = nullptr;
MockMeshService *testService = nullptr;
CapturingRouter *testRouter = nullptr;
InputBroker *testInputBroker = nullptr;
ResendProbe *testCanned = nullptr;
ResendProbe *disabledCanned = nullptr;
FrameEventSpy *testSpy = nullptr;

// Saved globals so tearDown() leaves the environment intact.
AirTime *savedAirTime = nullptr;
NodeDB *savedNodeDB = nullptr;
MeshService *savedService = nullptr;
Router *savedRouter = nullptr;
InputBroker *savedInputBroker = nullptr;
std::unique_ptr<graphics::Screen> savedScreen;
CannedMessageModule *savedCanned = nullptr;
meshtastic_Config_DeviceConfig_Role savedRole = meshtastic_Config_DeviceConfig_Role_CLIENT;
bool savedSendBell = false;
bool savedKbFound = false;
bool savedOskFound = false;
bool savedTransparentMode = false;
bool savedIsLicensed = false;
meshtastic_Config_SecurityConfig_private_key_t savedPrivateKey = {0, {0}};
meshtastic_Config_SecurityConfig_public_key_t savedPublicKey = {0, {0}};
#if ARCH_PORTDUINO
bool savedForceSimradio = false;
#endif

void drainPhoneQueue()
{
    if (!testService) {
        return;
    }
    while (meshtastic_MeshPacket *pkt = testService->getForPhone()) {
        packetPool.release(pkt);
    }
    while (meshtastic_QueueStatus *qs = testService->getQueueStatusForPhone()) {
        testService->releaseQueueStatusToPool(qs);
    }
}

void resetMessages()
{
    messageStore.clearAllMessages();
    graphics::MessageRenderer::clearThreadRegistries();
    graphics::NotificationRenderer::resetBanner();
}

void pushMessage(NodeNum sender, NodeNum dest, MessageType type, ChannelIndex ch, AckStatus ack, const char *text)
{
    StoredMessage sm;
    sm.sender = sender;
    sm.dest = dest;
    sm.type = type;
    sm.channelIndex = ch;
    sm.ackStatus = ack;
    sm.textLength = static_cast<uint16_t>(strlen(text));
    sm.textOffset = MessageStore::storeText(text, sm.textLength);
    messageStore.addLiveMessage(std::move(sm));
}

const StoredMessage *findMessageBySeq(uint32_t seq)
{
    for (const auto &m : messageStore.getMessages()) {
        if (m.seq == seq) {
            return &m;
        }
    }
    return nullptr;
}

int findBannerOption(const char *label)
{
    for (uint8_t i = 0; i < graphics::NotificationRenderer::alertBannerOptions; ++i) {
        if (graphics::NotificationRenderer::optionsArrayPtr && graphics::NotificationRenderer::optionsArrayPtr[i] &&
            strcmp(graphics::NotificationRenderer::optionsArrayPtr[i], label) == 0) {
            return graphics::NotificationRenderer::optionsEnumPtr ? graphics::NotificationRenderer::optionsEnumPtr[i] : i;
        }
    }
    return -1;
}

void selectBannerOption(int optEnum)
{
    auto cb = graphics::NotificationRenderer::alertBannerCallback;
    TEST_ASSERT_TRUE(static_cast<bool>(cb));
    cb(optEnum);
    // Mirror NotificationRenderer::drawBannercallback(), which resets the banner right after callback return.
    graphics::NotificationRenderer::resetBanner();
}

void ensurePeerNode(NodeNum nodeNum, bool ignored = false)
{
    meshtastic_NodeInfoLite *n = nodeDB->getOrCreateMeshNode(nodeNum);
    TEST_ASSERT_NOT_NULL(n);
    n->public_key.size = 0;
    n->bitfield &= ~(NODEINFO_BITFIELD_HAS_USER_MASK | NODEINFO_BITFIELD_IS_FAVORITE_MASK);
    if (ignored) {
        n->bitfield |= NODEINFO_BITFIELD_IS_IGNORED_MASK;
    } else {
        n->bitfield &= ~NODEINFO_BITFIELD_IS_IGNORED_MASK;
    }
}

void fillValidPeerKey(uint8_t outPub[32], uint8_t seed)
{
    for (size_t i = 0; i < 32; ++i) {
        outPub[i] = static_cast<uint8_t>(seed + i);
    }
    // Keep the top bit clear and ensure non-zero Curve25519 u-coordinate.
    outPub[0] |= 0x09;
    outPub[31] &= 0x7F;
}

void configurePeerPublicKey(NodeNum nodeNum, uint8_t seed = 0xA0)
{
    meshtastic_NodeInfoLite *n = nodeDB->getOrCreateMeshNode(nodeNum);
    TEST_ASSERT_NOT_NULL(n);
    n->bitfield |= NODEINFO_BITFIELD_HAS_USER_MASK;
    n->public_key.size = 32;
    fillValidPeerKey(n->public_key.bytes, seed);
}

void enableSecondaryChannel(ChannelIndex chIndex, const char *name)
{
    auto &ch = channels.getByIndex(chIndex);
    ch.index = chIndex;
    ch.role = meshtastic_Channel_Role_SECONDARY;
    ch.has_settings = true;
    memset(ch.settings.name, 0, sizeof(ch.settings.name));
    strncpy(ch.settings.name, name, sizeof(ch.settings.name) - 1);
    ch.settings.psk.size = 1;
    ch.settings.psk.bytes[0] = 1;
    channels.onConfigChanged();
}

} // namespace

void setUp(void)
{
    savedAirTime = airTime;
    savedNodeDB = nodeDB;
    savedService = service;
    savedRouter = router;
    savedInputBroker = inputBroker;
    savedScreen = std::move(screen);
    savedCanned = cannedMessageModule;
    savedRole = config.device.role;
    savedSendBell = moduleConfig.canned_message.send_bell;
    savedKbFound = kb_found;
    savedOskFound = osk_found;
    savedTransparentMode = config.lora.transparent_mode;
    savedIsLicensed = owner.is_licensed;
    savedPrivateKey = config.security.private_key;
    savedPublicKey = config.security.public_key;
#if ARCH_PORTDUINO
    savedForceSimradio = portduino_config.force_simradio;
#endif

    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    config.lora.transparent_mode = false;
    owner.is_licensed = false;
    moduleConfig.canned_message.send_bell = false;
#if ARCH_PORTDUINO
    portduino_config.force_simradio = false;
#endif

    testAirTime = new AirTime();
    airTime = testAirTime;

    testNodeDB = new NodeDB();
    nodeDB = testNodeDB;
    myNodeInfo.my_node_num = LOCAL_NODE;
    nodeDB->resetNodes(false);
#if WARM_NODE_COUNT > 0
    nodeDB->warmStore.clear();
#endif
    ensurePeerNode(LOCAL_NODE, false);
    ensurePeerNode(PEER_A, false);
    ensurePeerNode(PEER_B, false);

    testRouter = new CapturingRouter();
    testRouter->addInterface(std::unique_ptr<RadioInterface>(new StubRadio()));
    router = testRouter;

    testService = new MockMeshService();
    service = testService;

    testInputBroker = new InputBroker();
    inputBroker = testInputBroker;

    screen.reset(
        new graphics::Screen(ScanI2C::DeviceAddress{}, meshtastic_Config_DisplayConfig_OledType_OLED_AUTO, GEOMETRY_128_64));
    screen->getDisplayDevice()->init();
    screen->setFrames(graphics::Screen::FOCUS_DEFAULT);

    testCanned = new ResendProbe();
    cannedMessageModule = testCanned;

    testSpy = new FrameEventSpy();
    testSpy->observer.observe(testCanned->getUIFrameObservable());

    resetMessages();
}

void tearDown(void)
{
    resetMessages();
    drainPhoneQueue();

    delete disabledCanned;
    disabledCanned = nullptr;
    delete testSpy;
    testSpy = nullptr;
    delete testCanned;
    testCanned = nullptr;
    delete testInputBroker;
    testInputBroker = nullptr;
    delete testService;
    testService = nullptr;
    delete testRouter;
    testRouter = nullptr;
    delete testNodeDB;
    testNodeDB = nullptr;
    delete testAirTime;
    testAirTime = nullptr;

    cannedMessageModule = savedCanned;
    screen = std::move(savedScreen);
    inputBroker = savedInputBroker;
    service = savedService;
    router = savedRouter;
    nodeDB = savedNodeDB;
    airTime = savedAirTime;
    config.device.role = savedRole;
    config.lora.transparent_mode = savedTransparentMode;
    owner.is_licensed = savedIsLicensed;
    config.security.private_key = savedPrivateKey;
    config.security.public_key = savedPublicKey;
    if (crypto && config.security.private_key.size == 32) {
        crypto->setDHPrivateKey(config.security.private_key.bytes);
    }
#if ARCH_PORTDUINO
    portduino_config.force_simradio = savedForceSimradio;
#endif
    moduleConfig.canned_message.send_bell = savedSendBell;
    kb_found = savedKbFound;
    osk_found = savedOskFound;
}

void test_channel_failed_broadcast_shows_and_resends_cooperatively_without_focus_jump()
{
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::TIMEOUT, "Finished lunch");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);

    graphics::menuHandler::messageResponseMenu();
    const int opt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt);

    // Selecting Resend Failed schedules next-tick dispatch rather than transmitting inside the banner callback.
    selectBannerOption(opt);
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());
    TEST_ASSERT_TRUE(testCanned->isSendingOrDisabled());

    // Next cooperative runOnce() tick transmits once and stays on TextMessage without REGENERATE_FRAMESET.
    const int32_t nextMs = testCanned->runOnce();
    TEST_ASSERT_EQUAL_INT32(2000, nextMs);
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT32(NODENUM_BROADCAST, testRouter->sent[0].to);
    TEST_ASSERT_EQUAL_UINT8(0, testRouter->sent[0].channel);
    TEST_ASSERT_EQUAL_STRING("Finished lunch", testRouter->sent[0].text.c_str());
    TEST_ASSERT_EQUAL_INT(1, testSpy->switchToTextMessage);
    TEST_ASSERT_EQUAL_INT(0, testSpy->regenerateFrameset);

    // 2s completion tick returns cleanly to INACTIVE without REGENERATE_FRAMESET.
    const int32_t doneMs = testCanned->runOnce();
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, doneMs);
    TEST_ASSERT_FALSE(testCanned->isSendingOrDisabled());
    TEST_ASSERT_EQUAL_INT(0, testSpy->regenerateFrameset);
}

void test_secondary_channel_failed_broadcast_preserves_channel_index()
{
    enableSecondaryChannel(2, "Ops");
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 2, AckStatus::NACKED, "Ops channel test");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 2);

    graphics::menuHandler::messageResponseMenu();
    const int opt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt);

    selectBannerOption(opt);
    testCanned->runOnce();

    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT32(NODENUM_BROADCAST, testRouter->sent[0].to);
    TEST_ASSERT_EQUAL_UINT8(2, testRouter->sent[0].channel);
    TEST_ASSERT_EQUAL_STRING("Ops channel test", testRouter->sent[0].text.c_str());
}

void test_hidden_for_acked_inflight_relayed_and_when_newer_outgoing_succeeds()
{
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);

    for (AckStatus st : {AckStatus::NONE, AckStatus::ACKED, AckStatus::RELAYED}) {
        resetMessages();
        pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, st, "Not failed");
        graphics::menuHandler::messageResponseMenu();
        TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));
    }

    // Older failure shadowed by a newer non-failed outgoing message must not resurrect.
    resetMessages();
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::NACKED, "Old failed");
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::ACKED, "Newer ok");
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));
}

void test_incoming_reply_does_not_hide_latest_failed_outgoing()
{
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::NACKED, "Wait for me");
    pushMessage(PEER_A, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::NONE, "Where are you?");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);

    graphics::menuHandler::messageResponseMenu();
    const int opt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt);

    selectBannerOption(opt);
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_STRING("Wait for me", testRouter->sent[0].text.c_str());
}

void test_direct_message_resend_targets_peer_and_isolates_threads()
{
    configurePeerPublicKey(PEER_A);
    configurePeerPublicKey(PEER_B, 0xB0);
    pushMessage(LOCAL_NODE, PEER_A, MessageType::DM_TO_US, 0, AckStatus::NACKED, "DM to A");
    pushMessage(LOCAL_NODE, PEER_B, MessageType::DM_TO_US, 0, AckStatus::ACKED, "DM to B");
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::ACKED, "Ch0 broadcast");

    // Viewing PEER_B: latest outgoing to PEER_B succeeded -> no Resend Failed.
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_B);
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));

    // Viewing PEER_A: offers Resend Failed and sends back to PEER_A.
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_A);
    graphics::menuHandler::messageResponseMenu();
    const int opt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt);

    selectBannerOption(opt);
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT32(PEER_A, testRouter->sent[0].to);
    TEST_ASSERT_EQUAL_STRING("DM to A", testRouter->sent[0].text.c_str());
}

void test_tak_tracker_role_refuses_dm_resend()
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_TAK_TRACKER;
    pushMessage(LOCAL_NODE, PEER_A, MessageType::DM_TO_US, 0, AckStatus::NACKED, "Blocked DM");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_A);

    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));

    // Direct call also refuses DM and transmits nothing.
    testCanned->resendText(PEER_A, 0, "Blocked DM");
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());

    // Channel broadcasts remain allowed in TAK_TRACKER mode.
    TEST_ASSERT_TRUE(testCanned->canResendTo(NODENUM_BROADCAST, 0));
}

void test_all_view_skips_ignored_peer_and_targets_visible_failure()
{
    enableSecondaryChannel(1, "Aux");
    ensurePeerNode(PEER_B, true /* ignored */);
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 1, AckStatus::TIMEOUT, "Visible ch1 failure");
    pushMessage(LOCAL_NODE, PEER_B, MessageType::DM_TO_US, 0, AckStatus::NACKED, "Hidden ignored DM");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::ALL);

    graphics::menuHandler::messageResponseMenu();
    const int opt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt);

    selectBannerOption(opt);
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT32(NODENUM_BROADCAST, testRouter->sent[0].to);
    TEST_ASSERT_EQUAL_UINT8(1, testRouter->sent[0].channel);
    TEST_ASSERT_EQUAL_STRING("Visible ch1 failure", testRouter->sent[0].text.c_str());
}

void test_boundary_guards_empty_double_click_and_invalid_targets()
{
    // Null and empty messages are ignored cleanly.
    testCanned->resendText(NODENUM_BROADCAST, 0, nullptr);
    testCanned->resendText(NODENUM_BROADCAST, 0, "");
    TEST_ASSERT_FALSE(testCanned->isSendingOrDisabled());

    // Out-of-range broadcast channel is ignored cleanly.
    testCanned->resendText(NODENUM_BROADCAST, MAX_NUM_CHANNELS, "Bad ch");
    TEST_ASSERT_FALSE(testCanned->isSendingOrDisabled());

    // Invalid DM destination (0 or broadcast in DM_TO_US) is not offered.
    pushMessage(LOCAL_NODE, 0, MessageType::DM_TO_US, 0, AckStatus::NACKED, "Corrupt DM");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::ALL);
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));

    // Double-click while a resend is already queued keeps the first message only.
    testCanned->resendText(NODENUM_BROADCAST, 0, "First copy");
    testCanned->resendText(NODENUM_BROADCAST, 0, "Second copy");
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_STRING("First copy", testRouter->sent[0].text.c_str());
}

void test_disabled_canned_module_hides_and_ignores_resend()
{
    inputBroker = nullptr;
    disabledCanned = new ResendProbe();
    cannedMessageModule = disabledCanned;

    TEST_ASSERT_TRUE(disabledCanned->isSendingOrDisabled());
    TEST_ASSERT_FALSE(disabledCanned->canResendTo(NODENUM_BROADCAST, 0));

    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::TIMEOUT, "Disabled test");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));

    disabledCanned->resendText(NODENUM_BROADCAST, 0, "Disabled test");
    disabledCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());
}

void test_secondary_channel_ack_banner_names_resent_channel_and_isolates_channels()
{
    // Configure Channel 0 ("Family") and Channel 2 ("Ops") so ACK banner names are distinguishable.
    auto &ch0 = channels.getByIndex(0);
    ch0.role = meshtastic_Channel_Role_PRIMARY;
    ch0.has_settings = true;
    memset(ch0.settings.name, 0, sizeof(ch0.settings.name));
    strncpy(ch0.settings.name, "Family", sizeof(ch0.settings.name) - 1);

    enableSecondaryChannel(2, "Ops");

    // Seed a failed message on Channel 2; Channel 0 must NOT offer Resend Failed (cross-channel isolation).
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 2, AckStatus::NACKED, "Ops retry");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));

    // Switch to Channel 2 and resend.
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 2);
    graphics::menuHandler::messageResponseMenu();
    const int opt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt);

    selectBannerOption(opt);
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT8(2, testRouter->sent[0].channel);

    // Deliver a routing ACK for the resent packet and confirm the banner names #Ops (not #Family).
    meshtastic_Routing routing = meshtastic_Routing_init_default;
    routing.which_variant = meshtastic_Routing_error_reason_tag;
    routing.error_reason = meshtastic_Routing_Error_NONE;

    meshtastic_MeshPacket ackPkt = meshtastic_MeshPacket_init_zero;
    ackPkt.from = PEER_A;
    ackPkt.to = LOCAL_NODE;
    ackPkt.channel = 2;
    ackPkt.rx_rssi = -70;
    ackPkt.rx_snr = 8.0f;
    ackPkt.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    ackPkt.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
    ackPkt.decoded.request_id = testRouter->sent[0].id;
    ackPkt.decoded.payload.size =
        pb_encode_to_bytes(ackPkt.decoded.payload.bytes, sizeof(ackPkt.decoded.payload.bytes), &meshtastic_Routing_msg, &routing);

    testCanned->handleReceived(ackPkt);
    TEST_ASSERT_NOT_NULL(strstr(graphics::NotificationRenderer::alertBannerMessage, "#Ops"));
    TEST_ASSERT_NULL(strstr(graphics::NotificationRenderer::alertBannerMessage, "#Family"));
}

void test_pki_direct_message_resend_sets_pki_encrypted_and_channel_zero()
{
    configurePeerPublicKey(PEER_A);
    // Even if the stored DM carries a disabled secondary channel index, PKI DM forces channel 0 and PKC encryption.
    pushMessage(LOCAL_NODE, PEER_A, MessageType::DM_TO_US, 3, AckStatus::TIMEOUT, "PKI secret");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_A);

    graphics::menuHandler::messageResponseMenu();
    const int opt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt);

    selectBannerOption(opt);
    testCanned->runOnce();

    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT32(PEER_A, testRouter->sent[0].to);
    TEST_ASSERT_TRUE(testRouter->sent[0].pkiEncrypted);
    TEST_ASSERT_EQUAL_UINT8(0, testRouter->sent[0].channel);
    TEST_ASSERT_EQUAL_STRING("PKI secret", testRouter->sent[0].text.c_str());
}

void test_disabled_channel_hides_and_blocks_broadcast_resend()
{
    // Channel 3 is disabled in a fresh NodeDB; broadcasts targeting a disabled channel must not be offered or sent.
    auto &ch3 = channels.getByIndex(3);
    ch3.role = meshtastic_Channel_Role_DISABLED;

    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 3, AckStatus::NACKED, "Dead channel");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 3);

    TEST_ASSERT_FALSE(testCanned->canResendTo(NODENUM_BROADCAST, 3));
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));

    testCanned->resendText(NODENUM_BROADCAST, 3, "Dead channel");
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());
}

void test_stale_menu_click_after_ack_or_newer_send_transmits_nothing()
{
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::NACKED, "Race message");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);

    // Open menu while failed so Resend Failed is offered.
    graphics::menuHandler::messageResponseMenu();
    const int opt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt);

    // Before the user clicks, a late ACK arrives and marks the message ACKED.
    const_cast<StoredMessage &>(messageStore.getMessages().back()).ackStatus = AckStatus::ACKED;

    selectBannerOption(opt);
    TEST_ASSERT_FALSE(testCanned->isSendingOrDisabled());
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());
}

void test_null_canned_module_hides_resend_cleanly()
{
    // Simulates MESHTASTIC_EXCLUDE_CANNEDMESSAGES=1 or DisplayMode_COLOR where cannedMessageModule is null.
    cannedMessageModule = nullptr;
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::TIMEOUT, "No canned mod");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);

    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));
}

void test_input_events_and_keyboard_nav_blocked_while_resend_pending()
{
    testCanned->resendText(NODENUM_BROADCAST, 0, "Queued resend");
    TEST_ASSERT_TRUE(testCanned->isSendingOrDisabled());
    TEST_ASSERT_TRUE(testCanned->interceptingKeyboardInput());

    // Stray printable key and matrix key in the 1-tick gap must be absorbed without entering freetext/action select.
    InputEvent keyEv = {};
    keyEv.source = "test";
    keyEv.inputEvent = INPUT_BROKER_ANYKEY;
    keyEv.kbchar = 'x';
    TEST_ASSERT_EQUAL_INT(1, testCanned->handleInputEvent(&keyEv));
    TEST_ASSERT_FALSE(testCanned->isFreeTextActive());

    InputEvent matrixEv = {};
    matrixEv.source = "test";
    matrixEv.inputEvent = INPUT_BROKER_MATRIXKEY;
    matrixEv.kbchar = 1;
    TEST_ASSERT_EQUAL_INT(1, testCanned->handleInputEvent(&matrixEv));

    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_STRING("Queued resend", testRouter->sent[0].text.c_str());
}

void test_oversized_utf8_message_truncates_on_codepoint_boundary()
{
    // 217 ASCII bytes + 4-byte UTF-8 emoji spanning bytes 217..220 + "tail": byte 219 falls mid-codepoint.
    const std::string emoji = "\xF0\x9F\x98\x80";
    const std::string splitCase = std::string(217, 'a') + emoji + "tail";
    testCanned->resendText(NODENUM_BROADCAST, 0, splitCase.c_str());
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT32(217, testRouter->sent[0].text.size());
    TEST_ASSERT_EQUAL_STRING(std::string(217, 'a').c_str(), testRouter->sent[0].text.c_str());

    // Complete 2s cycle before second assertion.
    testCanned->runOnce();
    TEST_ASSERT_FALSE(testCanned->isSendingOrDisabled());

    // 215 ASCII bytes + 4-byte UTF-8 emoji ending cleanly at byte 218 + "tail": emoji must be preserved intact.
    const std::string intactCase = std::string(215, 'b') + emoji + "tail";
    testCanned->resendText(NODENUM_BROADCAST, 0, intactCase.c_str());
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(2, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT32(219, testRouter->sent[1].text.size());
    TEST_ASSERT_EQUAL_STRING((std::string(215, 'b') + emoji).c_str(), testRouter->sent[1].text.c_str());
}

void test_optionless_sending_banner_renders_cleanly_under_asan()
{
    testCanned->resendText(NODENUM_BROADCAST, 0, "Banner render check");
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT8(0, graphics::NotificationRenderer::alertBannerOptions);
    TEST_ASSERT_EQUAL_STRING("Sending...", graphics::NotificationRenderer::alertBannerMessage);

    // Deterministically invoke drawAlertBannerOverlay() with alertBannerOptions == 0 so ASan always exercises
    // the option-width loop regardless of OLEDDisplayUi's 60 FPS frame throttle.
    OLEDDisplayUiState uiState = {};
    graphics::NotificationRenderer::drawAlertBannerOverlay(screen->getDisplayDevice(), &uiState);
}

void test_early_send_abort_preserves_previous_channel_ack_context()
{
    auto &ch0 = channels.getByIndex(0);
    ch0.role = meshtastic_Channel_Role_PRIMARY;
    ch0.has_settings = true;
    memset(ch0.settings.name, 0, sizeof(ch0.settings.name));
    strncpy(ch0.settings.name, "Family", sizeof(ch0.settings.name) - 1);
    enableSecondaryChannel(2, "Ops");

    // Send an initial broadcast on Channel 2 (#Ops) and finish the 2s SENDING_ACTIVE window while awaiting ACK.
    testCanned->resendText(NODENUM_BROADCAST, 2, "Ops initial");
    testCanned->runOnce();
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_FALSE(testCanned->isSendingOrDisabled());

    // Queue a DM resend on Channel 0, then flip to TAK_TRACKER before runOnce() so sendText() aborts early.
    configurePeerPublicKey(PEER_A);
    testCanned->resendText(PEER_A, 0, "Aborted DM");
    config.device.role = meshtastic_Config_DeviceConfig_Role_TAK_TRACKER;
    const int32_t abortedNextMs = testCanned->runOnce();
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, abortedNextMs);
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());

    // Deliver the routing ACK for the earlier Channel 2 packet and confirm this->channel was restored (#Ops).
    meshtastic_Routing routing = meshtastic_Routing_init_default;
    routing.which_variant = meshtastic_Routing_error_reason_tag;
    routing.error_reason = meshtastic_Routing_Error_NONE;

    meshtastic_MeshPacket ackPkt = meshtastic_MeshPacket_init_zero;
    ackPkt.from = PEER_A;
    ackPkt.to = LOCAL_NODE;
    ackPkt.channel = 2;
    ackPkt.rx_rssi = -68;
    ackPkt.rx_snr = 9.0f;
    ackPkt.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    ackPkt.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
    ackPkt.decoded.request_id = testRouter->sent[0].id;
    ackPkt.decoded.payload.size =
        pb_encode_to_bytes(ackPkt.decoded.payload.bytes, sizeof(ackPkt.decoded.payload.bytes), &meshtastic_Routing_msg, &routing);

    testCanned->handleReceived(ackPkt);
    TEST_ASSERT_NOT_NULL(strstr(graphics::NotificationRenderer::alertBannerMessage, "#Ops"));
    TEST_ASSERT_NULL(strstr(graphics::NotificationRenderer::alertBannerMessage, "#Family"));
}

void test_legacy_non_pki_dm_on_disabled_channel_is_blocked()
{
    // Legacy non-PKI node (no local 32-byte private key): Router uses channel encryption for DMs.
    config.security.private_key.size = 0;
    auto &ch3 = channels.getByIndex(3);
    ch3.role = meshtastic_Channel_Role_DISABLED;

    pushMessage(LOCAL_NODE, PEER_A, MessageType::DM_TO_US, 3, AckStatus::NACKED, "Legacy DM dead ch");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_A);

    TEST_ASSERT_FALSE(testCanned->canResendTo(PEER_A, 3));
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));

    testCanned->resendText(PEER_A, 3, "Legacy DM dead ch");
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());

    // Corrupt out-of-range channel index must not silently clamp to channel 0 on legacy non-PKI DMs.
    resetMessages();
    pushMessage(LOCAL_NODE, PEER_A, MessageType::DM_TO_US, MAX_NUM_CHANNELS, AckStatus::NACKED, "Legacy DM bad ch");
    TEST_ASSERT_FALSE(testCanned->canResendTo(PEER_A, MAX_NUM_CHANNELS));
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));

    // Enabled channel 0 allows the legacy DM to resend without PKI.
    resetMessages();
    pushMessage(LOCAL_NODE, PEER_A, MessageType::DM_TO_US, 0, AckStatus::NACKED, "Legacy DM ch0");
    TEST_ASSERT_TRUE(testCanned->canResendTo(PEER_A, 0));
    graphics::menuHandler::messageResponseMenu();
    const int opt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt);
    selectBannerOption(opt);
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_FALSE(testRouter->sent[0].pkiEncrypted);
    TEST_ASSERT_EQUAL_UINT8(0, testRouter->sent[0].channel);
}

void test_send_bell_and_tak_geochat_broadcast_resend_use_stock_send_hooks()
{
    // send_bell appends ASCII BEL (0x07) to the wire payload while keeping MessageStore text clean.
    moduleConfig.canned_message.send_bell = true;
    testCanned->resendText(NODENUM_BROADCAST, 0, "Bell check");
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_INT(meshtastic_PortNum_TEXT_MESSAGE_APP, testRouter->sent[0].portnum);
    TEST_ASSERT_EQUAL_STRING("Bell check\x07", testRouter->sent[0].text.c_str());
    TEST_ASSERT_EQUAL_STRING("Bell check", MessageStore::getText(messageStore.getMessages().back()));

    // Finish 2s cycle before checking TAK_TRACKER GeoChat broadcast resend.
    testCanned->runOnce();
    TEST_ASSERT_FALSE(testCanned->isSendingOrDisabled());

    config.device.role = meshtastic_Config_DeviceConfig_Role_TAK_TRACKER;
    testCanned->resendText(NODENUM_BROADCAST, 0, "TAK ping");
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(2, testRouter->sent.size());
    TEST_ASSERT_EQUAL_INT(meshtastic_PortNum_ATAK_PLUGIN_V2, testRouter->sent[1].portnum);
    TEST_ASSERT_GREATER_THAN_UINT32(0, testRouter->sent[1].payloadSize);
}

void test_text_pool_wrap_around_does_not_corrupt_resent_message()
{
    // Build a distinctive max-length (219-byte) failed outgoing payload at pool offset 0.
    std::string expected;
    expected.reserve(MAX_MESSAGE_SIZE - 1);
    for (size_t i = 0; i < MAX_MESSAGE_SIZE - 1; ++i) {
        expected.push_back(static_cast<char>('A' + (i % 26)));
    }
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::TIMEOUT, expected.c_str());

    // Fill the remaining (MAX_MESSAGES_SAVED - 1) slots with incoming messages sized so the next storeText()
    // wraps g_poolWritePos back to offset 0, overwriting the original failed message's bytes in g_messagePool.
    const std::string filler(MAX_MESSAGE_SIZE - 2, 'z');
    for (size_t i = 0; i + 1 < MAX_MESSAGES_SAVED; ++i) {
        pushMessage(PEER_A, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::NONE, filler.c_str());
    }
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);

    graphics::menuHandler::messageResponseMenu();
    const int opt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt);

    selectBannerOption(opt);
    testCanned->runOnce();

    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT32(expected.size(), testRouter->sent[0].text.size());
    TEST_ASSERT_EQUAL_STRING(expected.c_str(), testRouter->sent[0].text.c_str());
    TEST_ASSERT_EQUAL_STRING(expected.c_str(), MessageStore::getText(messageStore.getMessages().back()));
}

void test_small_oled_128x64_and_64x32_menu_scroll_renders_all_options_cleanly()
{
    const graphics::ScreenResolution savedRes = graphics::currentResolution;
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::NACKED, "Small screen check");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);

    for (OLEDDISPLAY_GEOMETRY geom : {GEOMETRY_128_64, GEOMETRY_64_32}) {
        graphics::currentResolution = graphics::ScreenResolution::UltraLow;
        // Destroy prior Screen before constructing the replacement (Screen owns file-static normalFrames).
        screen.reset();
        screen.reset(new graphics::Screen(ScanI2C::DeviceAddress{}, meshtastic_Config_DisplayConfig_OledType_OLED_AUTO, geom));
        OLEDDisplay *disp = screen->getDisplayDevice();
        disp->init();
        screen->setFrames(graphics::Screen::FOCUS_DEFAULT);

        graphics::menuHandler::messageResponseMenu();
        const char *expectedLabel = (geom == GEOMETRY_64_32) ? "Resend" : "Resend Failed";
        TEST_ASSERT_GREATER_OR_EQUAL(0, findBannerOption(expectedLabel));
        std::string selectedLabel = std::string(">") + expectedLabel + "<";
        TEST_ASSERT_LESS_OR_EQUAL(disp->getWidth(), disp->getStringWidth(selectedLabel.c_str()));
        TEST_ASSERT_GREATER_OR_EQUAL_UINT8(6, graphics::NotificationRenderer::alertBannerOptions);

        if (geom == GEOMETRY_128_64) {
            disp->setFont(FONT_SMALL);
            const uint16_t labelWidth = disp->getStringWidth(">Resend Failed<", strlen(">Resend Failed<"), true);
            TEST_ASSERT_LESS_OR_EQUAL_UINT16(128, labelWidth);
        }

        // Step curSelected through every option (Back -> Delete) so scrolling and box layout run under ASan.
        OLEDDisplayUiState uiState = {};
        for (uint8_t sel = 0; sel < graphics::NotificationRenderer::alertBannerOptions; ++sel) {
            graphics::NotificationRenderer::curSelected = sel;
            disp->clear();
            graphics::NotificationRenderer::drawAlertBannerOverlay(disp, &uiState);
        }
        graphics::NotificationRenderer::resetBanner();
    }

    graphics::currentResolution = savedRes;
}

void test_normal_pki_dm_without_peer_public_key_is_hidden_and_blocked()
{
    // Default non-Ham node with 32-byte private key: Router::perhapsEncode() requires PKC for DMs and
    // refuses keyless peers with PKI_SEND_FAIL_PUBLIC_KEY even when channel 0 is enabled.
    TEST_ASSERT_EQUAL_UINT32(32, config.security.private_key.size);
    TEST_ASSERT_FALSE(owner.is_licensed);
    TEST_ASSERT_FALSE(testCanned->canResendTo(PEER_A, 0));
    TEST_ASSERT_FALSE(testCanned->canResendTo(LOCAL_NODE, 0));

    pushMessage(LOCAL_NODE, PEER_A, MessageType::DM_TO_US, 0, AckStatus::NACKED, "No key DM");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_A);
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));

    testCanned->resendText(PEER_A, 0, "No key DM");
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());
}

void test_warm_store_only_peer_key_allows_pki_dm_resend_on_disabled_channel()
{
#if WARM_NODE_COUNT > 0
    constexpr NodeNum PEER_WARM = 0x44556677;
    TEST_ASSERT_NULL(nodeDB->getMeshNode(PEER_WARM));

    uint8_t warmKey[32];
    fillValidPeerKey(warmKey, 0xC0);
    TEST_ASSERT_TRUE(nodeDB->warmStore.absorb(PEER_WARM, 100, warmKey));

    auto &ch3 = channels.getByIndex(3);
    ch3.role = meshtastic_Channel_Role_DISABLED;

    // Peer evicted to warmStore still resolves via nodeDB->copyPublicKey(), so Router PKC-encrypts it
    // regardless of the stored channel index.
    TEST_ASSERT_TRUE(testCanned->canResendTo(PEER_WARM, 3));
    TEST_ASSERT_TRUE(testCanned->canResendTo(PEER_WARM, MAX_NUM_CHANNELS));

    pushMessage(LOCAL_NODE, PEER_WARM, MessageType::DM_TO_US, 3, AckStatus::TIMEOUT, "Warm tier DM");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_WARM);
    graphics::menuHandler::messageResponseMenu();
    const int opt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt);

    testRouter->verifyPerhapsEncode = true;
    selectBannerOption(opt);
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT32(PEER_WARM, testRouter->sent[0].to);
    TEST_ASSERT_EQUAL_INT(meshtastic_Routing_Error_NONE, testRouter->sent[0].encodeResult);
    TEST_ASSERT_TRUE(testRouter->sent[0].encodedPki);
    TEST_ASSERT_EQUAL_STRING("Warm tier DM", testRouter->sent[0].text.c_str());
#endif
}

void test_transparent_mode_hides_and_blocks_broadcast_and_dm_resend()
{
    configurePeerPublicKey(PEER_A);
    config.lora.transparent_mode = true;

    TEST_ASSERT_FALSE(testCanned->canResendTo(NODENUM_BROADCAST, 0));
    TEST_ASSERT_FALSE(testCanned->canResendTo(PEER_A, 0));

    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::TIMEOUT, "Blocked bcast");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));

    pushMessage(LOCAL_NODE, PEER_A, MessageType::DM_TO_US, 0, AckStatus::NACKED, "Blocked DM");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_A);
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));

    testCanned->resendText(NODENUM_BROADCAST, 0, "Blocked bcast");
    testCanned->resendText(PEER_A, 0, "Blocked DM");
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());

    // Disabling transparent mode restores eligibility immediately.
    config.lora.transparent_mode = false;
    TEST_ASSERT_TRUE(testCanned->canResendTo(NODENUM_BROADCAST, 0));
    TEST_ASSERT_TRUE(testCanned->canResendTo(PEER_A, 0));
}

void test_ham_mode_and_serial_gpio_channels_match_router_pki_rules()
{
    // 1) Ham mode disables PKC: hot-key DM would have p->pki_encrypted forced by sendText() and fail with
    // PKI_FAILED in Router::perhapsEncode(), while a keyless DM uses channel encryption.
    configurePeerPublicKey(PEER_A);
    owner.is_licensed = true;
    auto &ch3 = channels.getByIndex(3);
    ch3.role = meshtastic_Channel_Role_DISABLED;

    TEST_ASSERT_FALSE(testCanned->canResendTo(PEER_A, 0));
    TEST_ASSERT_TRUE(testCanned->canResendTo(PEER_B, 0));
    TEST_ASSERT_FALSE(testCanned->canResendTo(PEER_B, 3));

    // When channel is 0 and PKI is not forced, Router::sendLocal() resolves through peer's stored node->channel.
    meshtastic_NodeInfoLite *peerB = nodeDB->getOrCreateMeshNode(PEER_B);
    TEST_ASSERT_NOT_NULL(peerB);
    peerB->channel = 3;
    TEST_ASSERT_FALSE(testCanned->canResendTo(PEER_B, 0));
    enableSecondaryChannel(3, "HamAux");
    TEST_ASSERT_TRUE(testCanned->canResendTo(PEER_B, 0));
    peerB->channel = 0;

    // 2) Normal non-Ham node: 'serial' and 'gpio' channels do not exempt TEXT_MESSAGE_APP DMs from PKC.
    owner.is_licensed = false;
    enableSecondaryChannel(2, "serial");
    enableSecondaryChannel(4, "GPIO");
    TEST_ASSERT_FALSE(testCanned->canResendTo(PEER_B, 2));
    TEST_ASSERT_FALSE(testCanned->canResendTo(PEER_B, 4));
    peerB->channel = 2;
    TEST_ASSERT_FALSE(testCanned->canResendTo(PEER_B, 0));
    peerB->channel = 0;

    // Hot-key and warm-only DMs take the PKC path regardless of channel state, while keyless DMs remain blocked.
    channels.getByIndex(2).role = meshtastic_Channel_Role_DISABLED;
    TEST_ASSERT_FALSE(testCanned->canResendTo(PEER_B, 2));
    TEST_ASSERT_TRUE(testCanned->canResendTo(PEER_A, 2));
#if WARM_NODE_COUNT > 0
    constexpr NodeNum PEER_WARM = 0x44556677;
    uint8_t warmKey[32];
    fillValidPeerKey(warmKey, 0xD0);
    TEST_ASSERT_TRUE(nodeDB->warmStore.absorb(PEER_WARM, 100, warmKey));
    TEST_ASSERT_TRUE(testCanned->canResendTo(PEER_WARM, 2));
#endif
}

void test_can_resend_to_matches_real_router_send_local_and_perhaps_encode()
{
    constexpr NodeNum PEER_WARM = 0x44556677;
    configurePeerPublicKey(PEER_A, 0xA0);
#if WARM_NODE_COUNT > 0
    uint8_t warmKey[32];
    fillValidPeerKey(warmKey, 0xC0);
    TEST_ASSERT_TRUE(nodeDB->warmStore.absorb(PEER_WARM, 100, warmKey));
#endif

    enableSecondaryChannel(1, "Ops");
    enableSecondaryChannel(2, "serial");
    enableSecondaryChannel(4, "gpio");
    auto &ch3 = channels.getByIndex(3);
    ch3.role = meshtastic_Channel_Role_DISABLED;
    auto &ch5 = channels.getByIndex(5);
    ch5.role = meshtastic_Channel_Role_DISABLED;
    ch5.has_settings = true;
    memset(ch5.settings.name, 0, sizeof(ch5.settings.name));
    strncpy(ch5.settings.name, "serial", sizeof(ch5.settings.name) - 1);
    channels.onConfigChanged();

    PacketId nextProbeId = 0x1001;

    // Helper: mirror CannedMessageModule::sendText() packet construction and pass through real
    // Router::sendLocal() + real perhapsEncode() to verify 1-to-1 parity with canResendTo().
    auto probeRouterAccepts = [&](NodeNum dest, ChannelIndex ch) -> bool {
        testRouter->sent.clear();
        testRouter->verifyPerhapsEncode = true;

        meshtastic_MeshPacket *p = packetPool.allocZeroed();
        TEST_ASSERT_NOT_NULL(p);
        p->from = LOCAL_NODE;
        p->to = dest;
        p->channel = (ch < MAX_NUM_CHANNELS) ? ch : 0;
        p->want_ack = true;
        p->id = nextProbeId++;
        p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        p->decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
        p->decoded.dest = dest;
        const char *body = "parity";
        p->decoded.payload.size = static_cast<pb_size_t>(strlen(body));
        memcpy(p->decoded.payload.bytes, body, p->decoded.payload.size);

        const meshtastic_NodeInfoLite *hot = nodeDB->getMeshNode(dest);
        if (hot && hot->num != nodeDB->getNodeNum() && nodeInfoLiteHasUser(hot) && hot->public_key.size == 32) {
            p->pki_encrypted = true;
            p->channel = 0;
        }

        const ErrorCode rc = testRouter->sendLocal(p);
        if (rc == ERRNO_SHOULD_RELEASE) {
            packetPool.release(p);
        }
        return rc == ERRNO_SHOULD_RELEASE && testRouter->sent.size() == 1 &&
               testRouter->sent[0].encodeResult == meshtastic_Routing_Error_NONE;
    };

    auto assertParity = [&](NodeNum dest, ChannelIndex ch, const char *label) {
        const bool expected = probeRouterAccepts(dest, ch);
        const bool actual = testCanned->canResendTo(dest, ch);
        TEST_ASSERT_EQUAL_MESSAGE(expected, actual, label);
    };

    // Broadcast matrix
    assertParity(NODENUM_BROADCAST, 0, "bcast enabled ch0");
    assertParity(NODENUM_BROADCAST, 1, "bcast enabled ch1");
    assertParity(NODENUM_BROADCAST, 3, "bcast disabled ch3");

    // Normal PKI node (non-Ham, 32-byte private key)
    assertParity(PEER_A, 0, "pki hot DM ch0");
    assertParity(PEER_A, 3, "pki hot DM disabled ch3");
    assertParity(PEER_A, 5, "pki hot DM disabled serial ch5");
    assertParity(PEER_B, 0, "pki keyless DM ch0 (PKI_SEND_FAIL_PUBLIC_KEY)");
    assertParity(PEER_B, 2, "pki keyless DM enabled serial ch2");
    assertParity(PEER_B, 4, "pki keyless DM enabled gpio ch4");
    assertParity(PEER_B, 5, "pki keyless DM disabled serial ch5");
#if WARM_NODE_COUNT > 0
    assertParity(PEER_WARM, 0, "pki warm-only DM ch0");
    assertParity(PEER_WARM, 3, "pki warm-only DM disabled ch3");
    assertParity(PEER_WARM, 2, "pki warm-only DM enabled serial ch2");
    assertParity(PEER_WARM, 5, "pki warm-only DM disabled serial ch5");
#endif

    // Peer node->channel override on channel 0
    meshtastic_NodeInfoLite *peerB = nodeDB->getOrCreateMeshNode(PEER_B);
    TEST_ASSERT_NOT_NULL(peerB);
    peerB->channel = 2;
    assertParity(PEER_B, 0, "pki keyless DM ch0 resolved to enabled serial ch2");
    peerB->channel = 5;
    assertParity(PEER_B, 0, "pki keyless DM ch0 resolved to disabled serial ch5");
    peerB->channel = 0;

    // Ham mode (owner.is_licensed = true)
    owner.is_licensed = true;
    assertParity(PEER_A, 0, "ham hot-key forcedPki DM (PKI_FAILED)");
    assertParity(PEER_B, 0, "ham keyless DM enabled ch0");
    assertParity(PEER_B, 3, "ham keyless DM disabled ch3");
    peerB->channel = 3;
    assertParity(PEER_B, 0, "ham keyless DM ch0 resolved to disabled ch3");
    peerB->channel = 0;
    owner.is_licensed = false;

    // Missing local private key
    const auto savedPriv = config.security.private_key;
    config.security.private_key.size = 0;
    assertParity(PEER_A, 0, "no-privkey hot-key forcedPki DM (PKI_FAILED)");
    assertParity(PEER_B, 0, "no-privkey keyless DM enabled ch0");
    assertParity(PEER_B, 3, "no-privkey keyless DM disabled ch3");
    config.security.private_key = savedPriv;

    // Transparent mode
    config.lora.transparent_mode = true;
    assertParity(NODENUM_BROADCAST, 0, "transparent mode bcast ch0");
    assertParity(PEER_A, 0, "transparent mode hot-key DM ch0");
    config.lora.transparent_mode = false;

#if ARCH_PORTDUINO
    // Portduino simradio disables PKC in Router::wouldEncryptWithPKC()
    portduino_config.force_simradio = true;
    assertParity(PEER_A, 0, "force_simradio hot-key forcedPki DM (PKI_FAILED)");
    assertParity(PEER_B, 0, "force_simradio keyless DM enabled ch0");
    assertParity(PEER_B, 3, "force_simradio keyless DM disabled ch3");
    portduino_config.force_simradio = false;
#endif
}

void test_thread_switch_or_candidate_change_while_menu_open_cancels_resend()
{
    configurePeerPublicKey(PEER_A, 0xA0);
    configurePeerPublicKey(PEER_B, 0xB0);

    // 1) Open menu on Channel 0, then an incoming DM switches live thread to DIRECT PEER_B before selection.
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::TIMEOUT, "Ch0 failed");
    pushMessage(LOCAL_NODE, PEER_B, MessageType::DM_TO_US, 0, AckStatus::NACKED, "PeerB failed");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);
    graphics::menuHandler::messageResponseMenu();
    const int opt1 = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt1);

    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_B);
    selectBannerOption(opt1);
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());

    // 2) Open menu on DIRECT PEER_A, then incoming DM switches active peer to PEER_B before selection.
    pushMessage(LOCAL_NODE, PEER_A, MessageType::DM_TO_US, 0, AckStatus::NACKED, "PeerA failed");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_A);
    graphics::menuHandler::messageResponseMenu();
    const int opt2 = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt2);

    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_B);
    selectBannerOption(opt2);
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());

    // 3) Same thread stays active, but the original failed message is deleted and replaced by a different failed seq.
    resetMessages();
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::TIMEOUT, "Original ch0");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);
    graphics::menuHandler::messageResponseMenu();
    const int opt3 = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt3);

    messageStore.deleteOldestMessageInChannel(0);
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::TIMEOUT, "Different ch0");
    selectBannerOption(opt3);
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());

    // 4) Incoming reply on the SAME thread leaves both thread context and failed candidate seq unchanged -> resends.
    graphics::menuHandler::messageResponseMenu();
    const int opt4 = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt4);
    pushMessage(PEER_A, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::NONE, "Same-thread incoming");
    selectBannerOption(opt4);
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_STRING("Different ch0", testRouter->sent[0].text.c_str());
}

void test_radio_rejection_preserves_original_failed_message_for_retry()
{
    configurePeerPublicKey(PEER_A);
    pushMessage(LOCAL_NODE, PEER_A, MessageType::DM_TO_US, 0, AckStatus::NACKED, "Retry after TX off");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_A);

    // Simulate LoRa TX disabled: RadioLibInterface::send() returns ERRNO_DISABLED with no routing NAK.
    testRouter->forcedSendError = ERRNO_DISABLED;
    graphics::menuHandler::messageResponseMenu();
    const int opt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt);
    selectBannerOption(opt);
    const int32_t abortedNextMs = testCanned->runOnce();

    TEST_ASSERT_EQUAL_INT32(INT32_MAX, abortedNextMs);
    TEST_ASSERT_FALSE(testCanned->isSendingOrDisabled());
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT32(1, messageStore.getMessages().size());
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::NACKED), static_cast<int>(messageStore.getMessages().back().ackStatus));
    TEST_ASSERT_NOT_NULL(strstr(graphics::NotificationRenderer::alertBannerMessage, "Send failed"));
    graphics::NotificationRenderer::resetBanner();

    // Once TX is re-enabled, the original failed DM is still retryable and succeeds cleanly.
    testRouter->forcedSendError = ERRNO_OK;
    graphics::menuHandler::messageResponseMenu();
    const int retryOpt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, retryOpt);
    selectBannerOption(retryOpt);
    const int32_t okNextMs = testCanned->runOnce();

    TEST_ASSERT_EQUAL_INT32(2000, okNextMs);
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_STRING("Retry after TX off", testRouter->sent[0].text.c_str());

    // Finish 2s window, mark Message A as RELAYED (still awaiting final destination ACK), then trigger a
    // synchronous abortSendAndNak(DUTY_CYCLE_LIMIT) on a new resend: Message A must stay RELAYED (not NACKED),
    // DUTY_CYCLE_LIMIT must NOT append a stranded NONE row, and Message A's subsequent final ACK must succeed.
    testCanned->runOnce();
    const PacketId msgAId = testRouter->sent[0].id;
    const uint32_t msgASeq = messageStore.getMessages().back().seq;
    {
        meshtastic_Routing relay = meshtastic_Routing_init_default;
        relay.which_variant = meshtastic_Routing_error_reason_tag;
        relay.error_reason = meshtastic_Routing_Error_NONE;
        meshtastic_MeshPacket relayPkt = meshtastic_MeshPacket_init_zero;
        relayPkt.from = PEER_B;
        relayPkt.to = LOCAL_NODE;
        relayPkt.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        relayPkt.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
        relayPkt.decoded.request_id = msgAId;
        relayPkt.decoded.payload.size = pb_encode_to_bytes(relayPkt.decoded.payload.bytes, sizeof(relayPkt.decoded.payload.bytes),
                                                           &meshtastic_Routing_msg, &relay);
        testCanned->handleReceived(relayPkt);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::RELAYED),
                              static_cast<int>(messageStore.getMessages().back().ackStatus));
    }

    testRouter->forcedSendError = meshtastic_Routing_Error_DUTY_CYCLE_LIMIT;
    testRouter->invokeSyncNakOnError = true;
    testRouter->syncNakReason = meshtastic_Routing_Error_DUTY_CYCLE_LIMIT;
    const size_t countBefore = messageStore.getMessages().size();
    testCanned->resendText(NODENUM_BROADCAST, 0, "Duty cycle rejected");
    const int32_t dcNextMs = testCanned->runOnce();
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, dcNextMs);
    TEST_ASSERT_EQUAL_UINT32(countBefore, messageStore.getMessages().size());
    const StoredMessage *msgAAfterReject = findMessageBySeq(msgASeq);
    TEST_ASSERT_NOT_NULL(msgAAfterReject);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::RELAYED), static_cast<int>(msgAAfterReject->ackStatus));
    TEST_ASSERT_NOT_NULL(strstr(graphics::NotificationRenderer::alertBannerMessage, "Send failed"));
    testRouter->forcedSendError = ERRNO_OK;
    testRouter->invokeSyncNakOnError = false;

    // Prior ACK context must still be intact so Message A's final ACK from PEER_A transitions RELAYED -> ACKED.
    {
        meshtastic_Routing finalAck = meshtastic_Routing_init_default;
        finalAck.which_variant = meshtastic_Routing_error_reason_tag;
        finalAck.error_reason = meshtastic_Routing_Error_NONE;
        meshtastic_MeshPacket ackPkt = meshtastic_MeshPacket_init_zero;
        ackPkt.from = PEER_A;
        ackPkt.to = LOCAL_NODE;
        ackPkt.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        ackPkt.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
        ackPkt.decoded.request_id = msgAId;
        ackPkt.decoded.payload.size = pb_encode_to_bytes(ackPkt.decoded.payload.bytes, sizeof(ackPkt.decoded.payload.bytes),
                                                         &meshtastic_Routing_msg, &finalAck);
        testCanned->handleReceived(ackPkt);
        const StoredMessage *msgARow = findMessageBySeq(msgASeq);
        TEST_ASSERT_NOT_NULL(msgARow);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::ACKED), static_cast<int>(msgARow->ackStatus));
    }
}

void test_intervening_incoming_message_still_attributes_nak_relay_and_ack_by_seq()
{
    configurePeerPublicKey(PEER_A, 0xA0);
    pushMessage(LOCAL_NODE, PEER_A, MessageType::DM_TO_US, 0, AckStatus::NACKED, "Needs reliable NAK");
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_A);

    auto makeRoutingPacket = [](NodeNum from, PacketId reqId, meshtastic_Routing_Error errReason) {
        meshtastic_Routing routing = meshtastic_Routing_init_default;
        routing.which_variant = meshtastic_Routing_error_reason_tag;
        routing.error_reason = errReason;

        meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
        pkt.from = from;
        pkt.to = LOCAL_NODE;
        pkt.channel = 0;
        pkt.rx_rssi = -70;
        pkt.rx_snr = 8.0f;
        pkt.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        pkt.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
        pkt.decoded.request_id = reqId;
        pkt.decoded.payload.size =
            pb_encode_to_bytes(pkt.decoded.payload.bytes, sizeof(pkt.decoded.payload.bytes), &meshtastic_Routing_msg, &routing);
        return pkt;
    };

    // 1) Resend DM, then an incoming text becomes messageStore.back() before the matching NAK arrives.
    graphics::menuHandler::messageResponseMenu();
    selectBannerOption(findBannerOption("Resend Failed"));
    testCanned->runOnce();
    testCanned->runOnce(); // finish 2s SENDING_ACTIVE window
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    const uint32_t resentSeq = messageStore.getMessages().back().seq;
    TEST_ASSERT_NOT_EQUAL_UINT32(0, resentSeq);

    pushMessage(PEER_B, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::NONE, "Intervening chat");
    const uint32_t incomingSeq = messageStore.getMessages().back().seq;
    TEST_ASSERT_FALSE(messageStore.updateAckStatusBySeq(0, AckStatus::NACKED));
    TEST_ASSERT_FALSE(messageStore.updateAckStatusBySeq(incomingSeq, AckStatus::NACKED));

    const meshtastic_MeshPacket nakPkt =
        makeRoutingPacket(PEER_A, testRouter->sent[0].id, meshtastic_Routing_Error_MAX_RETRANSMIT);
    testCanned->handleReceived(nakPkt);

    // Outgoing row must be marked NACKED despite intervening incoming text, making it retryable again.
    const StoredMessage *resentRow = findMessageBySeq(resentSeq);
    TEST_ASSERT_NOT_NULL(resentRow);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::NACKED), static_cast<int>(resentRow->ackStatus));
    const StoredMessage *incomingRow = findMessageBySeq(incomingSeq);
    TEST_ASSERT_NOT_NULL(incomingRow);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::NONE), static_cast<int>(incomingRow->ackStatus));

    // 2) Retry again: relay ACK + intervening text + final destination ACK transitions NONE -> RELAYED -> ACKED.
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_A);
    graphics::menuHandler::messageResponseMenu();
    const int opt2 = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt2);
    selectBannerOption(opt2);
    testCanned->runOnce();
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(2, testRouter->sent.size());
    const uint32_t secondSeq = messageStore.getMessages().back().seq;

    pushMessage(PEER_B, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::NONE, "Intervening chat 2");
    testCanned->handleReceived(makeRoutingPacket(PEER_B, testRouter->sent[1].id, meshtastic_Routing_Error_NONE));
    const StoredMessage *secondAfterRelay = findMessageBySeq(secondSeq);
    TEST_ASSERT_NOT_NULL(secondAfterRelay);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::RELAYED), static_cast<int>(secondAfterRelay->ackStatus));

    pushMessage(PEER_B, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::NONE, "Intervening chat 3");
    testCanned->handleReceived(makeRoutingPacket(PEER_A, testRouter->sent[1].id, meshtastic_Routing_Error_NONE));
    const StoredMessage *secondAfterAck = findMessageBySeq(secondSeq);
    TEST_ASSERT_NOT_NULL(secondAfterAck);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::ACKED), static_cast<int>(secondAfterAck->ackStatus));

    // 3) Evicted outgoing row: if MAX_MESSAGES_SAVED incoming messages evict the in-flight row, a late NAK
    // must not mutate any remaining row.
    testCanned->resendText(NODENUM_BROADCAST, 0, "Will be evicted");
    testCanned->runOnce();
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(3, testRouter->sent.size());
    for (size_t i = 0; i < MAX_MESSAGES_SAVED; ++i) {
        pushMessage(PEER_B, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::ACKED, "Filler");
    }
    testCanned->handleReceived(makeRoutingPacket(PEER_B, testRouter->sent[2].id, meshtastic_Routing_Error_MAX_RETRANSMIT));
    for (const auto &m : messageStore.getMessages()) {
        TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::ACKED), static_cast<int>(m.ackStatus));
    }
}

void test_message_store_exact_fit_and_variable_length_wrap_never_clobbers_live_text()
{
    enableSecondaryChannel(2, "Restricted");

    // 1) Exact-fit max-length writes: 1 failed ch0 message + (MAX_MESSAGES_SAVED - 1) max-length ch2 messages
    // previously wrapped at >= MESSAGE_TEXT_POOL_SIZE and overwrote ch0's offset-0 text with ch2's text.
    const std::string ch0Max(MAX_MESSAGE_SIZE - 1, 'A');
    const std::string ch2Max(MAX_MESSAGE_SIZE - 1, 'B');
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::TIMEOUT, ch0Max.c_str());
    for (size_t i = 0; i + 1 < MAX_MESSAGES_SAVED; ++i) {
        pushMessage(PEER_A, NODENUM_BROADCAST, MessageType::BROADCAST, 2, AckStatus::ACKED, ch2Max.c_str());
    }
    TEST_ASSERT_EQUAL_UINT32(MAX_MESSAGES_SAVED, messageStore.getMessages().size());
    TEST_ASSERT_EQUAL_STRING(ch0Max.c_str(), MessageStore::getText(messageStore.getMessages().front()));

    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);
    graphics::menuHandler::messageResponseMenu();
    const int opt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt);
    selectBannerOption(opt);
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_STRING(ch0Max.c_str(), testRouter->sent[0].text.c_str());

    // 2) Short message at offset 0 followed by max-length failed ch0 message at offset 6 and wrap-around:
    // the wrapped write overlaps index 1's bytes and MUST invalidate it (never exposing ch2's replacement text).
    resetMessages();
    pushMessage(PEER_A, NODENUM_BROADCAST, MessageType::BROADCAST, 2, AckStatus::ACKED, "short");
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::NACKED, ch0Max.c_str());
    for (size_t i = 0; i + 1 < MAX_MESSAGES_SAVED; ++i) {
        pushMessage(PEER_A, NODENUM_BROADCAST, MessageType::BROADCAST, 2, AckStatus::ACKED, ch2Max.c_str());
    }
    TEST_ASSERT_EQUAL_STRING("", MessageStore::getText(messageStore.getMessages().front()));
    TEST_ASSERT_EQUAL_UINT16(0, messageStore.getMessages().front().textLength);
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));

    // 3) External unpushed storeText() when pool is completely full invalidates the overwritten live row rather than
    // exposing the replacement bytes through the older channel's failed record.
    resetMessages();
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::TIMEOUT, ch0Max.c_str());
    for (size_t i = 0; i + 1 < MAX_MESSAGES_SAVED; ++i) {
        pushMessage(PEER_A, NODENUM_BROADCAST, MessageType::BROADCAST, 2, AckStatus::ACKED, ch2Max.c_str());
    }
    const char *secret = "RESTRICTED_UNPUSHED_SECRET";
    MessageStore::storeText(secret, strlen(secret));

    TEST_ASSERT_EQUAL_STRING("", MessageStore::getText(messageStore.getMessages().front()));
    TEST_ASSERT_EQUAL_UINT16(0, messageStore.getMessages().front().textLength);
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));

    // 4) InkHUD two-pass batch migration & unmonitored broadcast cache: storing multiple short messages
    // before pushing (or an extra unpushed short broadcast when deque is full) preserves all live messages.
    resetMessages();
    std::vector<StoredMessage> batch;
    for (size_t i = 0; i < MAX_MESSAGES_SAVED; ++i) {
        StoredMessage sm;
        sm.sender = PEER_A;
        sm.dest = NODENUM_BROADCAST;
        sm.type = MessageType::BROADCAST;
        sm.channelIndex = 0;
        sm.ackStatus = AckStatus::ACKED;
        std::string txt = "Migrated #" + std::to_string(i);
        sm.textLength = static_cast<uint16_t>(txt.size());
        sm.textOffset = MessageStore::storeText(txt.c_str(), txt.size());
        batch.push_back(sm);
    }
    for (const auto &sm : batch) {
        messageStore.addLiveMessage(sm);
    }
    const uint16_t extraOff = MessageStore::storeText("Unmonitored ch1", 15);
    StoredMessage extraSm;
    extraSm.textOffset = extraOff;
    extraSm.textLength = 15;
    TEST_ASSERT_EQUAL_STRING("Unmonitored ch1", MessageStore::getText(extraSm));
    for (size_t i = 0; i < MAX_MESSAGES_SAVED; ++i) {
        std::string expected = "Migrated #" + std::to_string(i);
        TEST_ASSERT_EQUAL_STRING(expected.c_str(), MessageStore::getText(messageStore.getMessages()[i]));
    }

    // 5) Defensive nullptr guard: storeText(nullptr, len) must write NUL at offset and leak no stale bytes.
    const uint16_t nullOff = MessageStore::storeText(nullptr, 10);
    StoredMessage nullSm;
    nullSm.textOffset = nullOff;
    nullSm.textLength = 0;
    TEST_ASSERT_EQUAL_STRING("", MessageStore::getText(nullSm));
}

void test_persisted_failed_message_reloaded_from_flash_gets_valid_seq_and_resends()
{
    pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::TIMEOUT, "Survives reboot");
    const uint32_t beforeSeq = messageStore.getMessages().front().seq;
    TEST_ASSERT_NOT_EQUAL_UINT32(0, beforeSeq);
    messageStore.saveToFlash();
    messageStore.loadFromFlash();

    TEST_ASSERT_EQUAL_UINT32(1, messageStore.getMessages().size());
    const uint32_t reloadedSeq = messageStore.getMessages().front().seq;
    TEST_ASSERT_NOT_EQUAL_UINT32(0, reloadedSeq);
    TEST_ASSERT_NOT_EQUAL_UINT32(beforeSeq, reloadedSeq);
    TEST_ASSERT_EQUAL_STRING("Survives reboot", MessageStore::getText(messageStore.getMessages().front()));

    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);
    graphics::menuHandler::messageResponseMenu();
    const int opt = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, opt);
    selectBannerOption(opt);
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_STRING("Survives reboot", testRouter->sent[0].text.c_str());
}

void test_message_store_stateful_pool_ownership_fuzz()
{
    // Deterministic 200-step stateful fuzz: mix tryAddFromPacket, addLiveMessage (varying lengths 1..219),
    // middle deletions, and unpushed storeText() calls; assert every live row owns its exact text (or "" if
    // explicitly invalidated by an unpushed write at full capacity) and never shares pool bytes with another row.
    uint32_t rng = 0x5EED1234u;
    auto nextRand = [&rng]() {
        rng = rng * 1664525u + 1013904223u;
        return rng;
    };

    struct ShadowEntry {
        uint32_t seq;
        std::string text;
    };
    std::vector<ShadowEntry> shadow;

    for (uint32_t step = 0; step < 200; ++step) {
        const uint32_t op = nextRand() % 10;
        if (op < 5) {
            // Add live message with random length 1..(MAX_MESSAGE_SIZE - 1)
            const size_t len = 1 + (nextRand() % (MAX_MESSAGE_SIZE - 1));
            std::string body(len, static_cast<char>('a' + (step % 26)));
            if (len >= 4) {
                body[0] = static_cast<char>('0' + (step % 10));
                body[len - 1] = static_cast<char>('A' + (step % 26));
            }
            const ChannelIndex ch = static_cast<ChannelIndex>(nextRand() % 3);
            pushMessage(LOCAL_NODE, NODENUM_BROADCAST, MessageType::BROADCAST, ch, AckStatus::TIMEOUT, body.c_str());
            shadow.push_back({messageStore.getMessages().back().seq, body});
        } else if (op < 8) {
            // Ingest via tryAddFromPacket (exercises const-ref addLiveMessage overload too)
            const size_t len = 1 + (nextRand() % (MAX_MESSAGE_SIZE - 1));
            meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
            pkt.from = PEER_A;
            pkt.to = NODENUM_BROADCAST;
            pkt.channel = static_cast<ChannelIndex>(nextRand() % 3);
            pkt.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
            pkt.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
            pkt.decoded.payload.size = static_cast<pb_size_t>(len);
            std::string body(len, static_cast<char>('A' + (step % 26)));
            memcpy(pkt.decoded.payload.bytes, body.data(), len);
            const StoredMessage *added = messageStore.tryAddFromPacket(pkt);
            TEST_ASSERT_NOT_NULL(added);
            shadow.push_back({added->seq, body});
        } else if (op == 8) {
            // Delete from middle of deque to create non-contiguous free pool slots
            messageStore.deleteOldestMessageInChannel(static_cast<ChannelIndex>(nextRand() % 3));
        } else {
            // External unpushed storeText() call (like InkHUD latestMessage cache)
            const std::string ext(1 + (nextRand() % (MAX_MESSAGE_SIZE - 1)), '#');
            MessageStore::storeText(ext.c_str(), ext.size());
        }

        // Verify invariants across ALL live messages after every step:
        // 1) Every valid live message returns its exact original text (NEVER another message's text).
        // 2) Any invalidated live message has textOffset >= MESSAGE_TEXT_POOL_SIZE, textLength == 0, and getText == "".
        // 3) No two valid live messages ever have overlapping byte ranges in the pool.
        const auto &live = messageStore.getMessages();
        TEST_ASSERT_LESS_OR_EQUAL_UINT32(MAX_MESSAGES_SAVED, live.size());
        for (size_t i = 0; i < live.size(); ++i) {
            const auto &m = live[i];
            TEST_ASSERT_NOT_EQUAL_UINT32(0, m.seq);
            const char *actual = MessageStore::getText(m);
            const ShadowEntry *match = nullptr;
            for (const auto &s : shadow) {
                if (s.seq == m.seq) {
                    match = &s;
                    break;
                }
            }
            TEST_ASSERT_NOT_NULL(match);
            if (m.textOffset >= MESSAGE_TEXT_POOL_SIZE) {
                TEST_ASSERT_EQUAL_UINT16(0, m.textLength);
                TEST_ASSERT_EQUAL_STRING("", actual);
            } else {
                TEST_ASSERT_EQUAL_STRING(match->text.c_str(), actual);
                const size_t iStart = m.textOffset;
                const size_t iEnd = iStart + m.textLength + 1;
                for (size_t j = i + 1; j < live.size(); ++j) {
                    if (live[j].textOffset < MESSAGE_TEXT_POOL_SIZE) {
                        const size_t jStart = live[j].textOffset;
                        const size_t jEnd = jStart + live[j].textLength + 1;
                        TEST_ASSERT_FALSE(iStart < jEnd && jStart < iEnd);
                    }
                }
            }
        }
    }
}

void test_freetext_draft_and_failure_banner_preserved_when_send_rejected()
{
    // 1) Delayed virtual-keyboard send rejected by radio (ERRNO_DISABLED): "Send failed" remains visible
    //    (not wiped by virtualKeyboard cleanup), no bogus MessageStore row is added, and reopening OSK on
    //    the same destination retains the draft while switching destination clears it.
    kb_found = false;
    osk_found = true;
    testCanned->LaunchFreetextWithDestination(NODENUM_BROADCAST, 0);
    testCanned->runOnce(); // launches real OnScreenKeyboardModule + sets textInputCallback
    TEST_ASSERT_TRUE(static_cast<bool>(graphics::NotificationRenderer::textInputCallback));
    TEST_ASSERT_NOT_NULL(graphics::NotificationRenderer::virtualKeyboard);

    testRouter->forcedSendError = ERRNO_DISABLED;
    auto submitCb = graphics::NotificationRenderer::textInputCallback;
    submitCb("Keep my vkbd draft");
    const int32_t vkbdFailMs = testCanned->runOnce();
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, vkbdFailMs);
    TEST_ASSERT_NULL(graphics::NotificationRenderer::virtualKeyboard);
    TEST_ASSERT_EQUAL_UINT32(0, messageStore.getMessages().size());
    TEST_ASSERT_NOT_NULL(strstr(graphics::NotificationRenderer::alertBannerMessage, "Send failed"));
    graphics::NotificationRenderer::resetBanner();

    auto pressVirtualKeyboardEnter = []() {
        TEST_ASSERT_NOT_NULL(graphics::NotificationRenderer::virtualKeyboard);
        // VirtualKeyboard starts at (row=2, col=5); VK_ENTER ('\n') is at (row=1, col=10).
        graphics::NotificationRenderer::virtualKeyboard->moveCursorUp();
        for (int i = 0; i < 5; ++i) {
            graphics::NotificationRenderer::virtualKeyboard->moveCursorRight();
        }
        graphics::NotificationRenderer::virtualKeyboard->handlePress();
    };

    // Hybrid device check: OSK submit failure must also sync cursor to end of freetext so Backspace edits the end.
    kb_found = true;
    osk_found = false;
    testCanned->LaunchFreetextWithDestination(NODENUM_BROADCAST, 0);
    InputEvent bsEv = {};
    bsEv.inputEvent = INPUT_BROKER_BACK;
    testCanned->handleInputEvent(&bsEv);

    // Hardware-keyboard ACTION_SELECT rejected by radio: keeps draft & "Send failed" banner, and clears payload
    // so a subsequent runOnce() does NOT hit INPUT_BROKER_MSG_TAB (0x09 == CANNED_MESSAGE_RUN_STATE_FREETEXT) and spin at 0ms.
    InputEvent enterEv = {};
    enterEv.inputEvent = INPUT_BROKER_SELECT;
    testCanned->handleInputEvent(&enterEv);
    TEST_ASSERT_TRUE(testCanned->interceptingKeyboardInput());
    TEST_ASSERT_EQUAL_UINT32(0, messageStore.getMessages().size());
    TEST_ASSERT_NOT_NULL(strstr(graphics::NotificationRenderer::alertBannerMessage, "Send failed"));
    const int32_t hwNextMs = testCanned->runOnce();
    TEST_ASSERT_NOT_EQUAL(0, hwNextMs);
    graphics::NotificationRenderer::resetBanner();

    // Reopen real OSK on the same destination and submit via VK_ENTER (non-vacuous proof that showOnScreenKeyboard
    // prefilled VirtualKeyboard::inputText with the preserved, Backspace-edited draft "Keep my vkbd draf").
    kb_found = false;
    osk_found = true;
    testRouter->forcedSendError = ERRNO_OK;
    testCanned->LaunchFreetextWithDestination(NODENUM_BROADCAST, 0);
    testCanned->runOnce();
    pressVirtualKeyboardEnter();
    const int32_t vkbdOkMs = testCanned->runOnce();
    TEST_ASSERT_EQUAL_INT32(2000, vkbdOkMs);
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_STRING("Keep my vkbd draf", testRouter->sent[0].text.c_str());
    testCanned->runOnce(); // finish 2s SENDING_ACTIVE
    graphics::NotificationRenderer::resetBanner();

    // Verify switching destination via LaunchFreetextWithDestination clears OSK prefill (no cross-chat bleed).
    enableSecondaryChannel(1, "Aux");
    testCanned->LaunchFreetextWithDestination(NODENUM_BROADCAST, 0);
    testCanned->runOnce();
    testRouter->forcedSendError = ERRNO_DISABLED;
    graphics::NotificationRenderer::textInputCallback("Channel 0 draft");
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    graphics::NotificationRenderer::resetBanner();
    testRouter->forcedSendError = ERRNO_OK;
    testCanned->LaunchFreetextWithDestination(NODENUM_BROADCAST, 1);
    testCanned->runOnce();
    pressVirtualKeyboardEnter(); // prefill was cleared to "", so VK_ENTER ignores empty submit and keeps OSK open
    TEST_ASSERT_NOT_NULL(graphics::NotificationRenderer::virtualKeyboard);
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    // Press VK_ESC at (row=3, col=10) (two rows below VK_ENTER) to close OSK cleanly before hardware-keyboard checks.
    graphics::NotificationRenderer::virtualKeyboard->moveCursorDown();
    graphics::NotificationRenderer::virtualKeyboard->moveCursorDown();
    graphics::NotificationRenderer::virtualKeyboard->handlePress();
    testCanned->runOnce();
    TEST_ASSERT_NULL(graphics::NotificationRenderer::virtualKeyboard);

    // 2) Hardware-keyboard retry after rejection on same destination sends the exact draft without retyping,
    //    and switching destination clears an unsent hardware-keyboard draft.
    kb_found = true;
    osk_found = false;
    testCanned->LaunchFreetextWithDestination(NODENUM_BROADCAST, 0);
    for (char ch : std::string("Hi!")) {
        InputEvent ev = {};
        ev.inputEvent = INPUT_BROKER_ANYKEY;
        ev.kbchar = ch;
        testCanned->handleInputEvent(&ev);
    }
    testRouter->forcedSendError = ERRNO_DISABLED;
    testCanned->handleInputEvent(&enterEv);
    TEST_ASSERT_NOT_EQUAL(0, testCanned->runOnce());
    TEST_ASSERT_NOT_NULL(strstr(graphics::NotificationRenderer::alertBannerMessage, "Send failed"));
    graphics::NotificationRenderer::resetBanner();

    testRouter->forcedSendError = ERRNO_OK;
    testCanned->handleInputEvent(&enterEv);
    TEST_ASSERT_EQUAL_UINT32(2, testRouter->sent.size());
    TEST_ASSERT_EQUAL_STRING("Hi!", testRouter->sent[1].text.c_str());
    graphics::NotificationRenderer::resetBanner();

    testCanned->LaunchFreetextWithDestination(NODENUM_BROADCAST, 0);
    InputEvent aEv = {};
    aEv.inputEvent = INPUT_BROKER_ANYKEY;
    aEv.kbchar = 'X';
    testCanned->handleInputEvent(&aEv);
    testCanned->LaunchFreetextWithDestination(NODENUM_BROADCAST, 1);
    testCanned->handleInputEvent(&enterEv);
    TEST_ASSERT_EQUAL_UINT32(2, testRouter->sent.size());
}

void test_multiple_concurrent_sends_and_late_ack_after_nak_update_exact_rows()
{
    configurePeerPublicKey(PEER_A, 0xA0);
    configurePeerPublicKey(PEER_B, 0xB0);

    auto makeRoutingPacket = [](NodeNum from, PacketId reqId, meshtastic_Routing_Error errReason) {
        meshtastic_Routing routing = meshtastic_Routing_init_default;
        routing.which_variant = meshtastic_Routing_error_reason_tag;
        routing.error_reason = errReason;

        meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
        pkt.from = from;
        pkt.to = LOCAL_NODE;
        pkt.channel = 0;
        pkt.rx_rssi = -72;
        pkt.rx_snr = 7.0f;
        pkt.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        pkt.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
        pkt.decoded.request_id = reqId;
        pkt.decoded.payload.size =
            pb_encode_to_bytes(pkt.decoded.payload.bytes, sizeof(pkt.decoded.payload.bytes), &meshtastic_Routing_msg, &routing);
        return pkt;
    };

    // 1) Send DM to PEER_A (attempt 1), finish 2s UI banner, then send DM to PEER_B before A's NAK arrives.
    testCanned->resendText(PEER_A, 0, "DM to A");
    testCanned->runOnce();
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    const PacketId idA1 = testRouter->sent[0].id;
    const uint32_t seqA1 = messageStore.getMessages().back().seq;

    testCanned->resendText(PEER_B, 0, "DM to B");
    testCanned->runOnce();
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(2, testRouter->sent.size());
    const PacketId idB = testRouter->sent[1].id;
    const uint32_t seqB = messageStore.getMessages().back().seq;

    // 2) NAK for A arrives while B is still in flight: A becomes NACKED (and retryable!), B stays NONE.
    const meshtastic_MeshPacket nakA1 = makeRoutingPacket(PEER_A, idA1, meshtastic_Routing_Error_MAX_RETRANSMIT);
    TEST_ASSERT_TRUE(testCanned->wantPacket(&nakA1));
    testCanned->handleReceived(nakA1);

    const StoredMessage *rowA1 = findMessageBySeq(seqA1);
    const StoredMessage *rowB = findMessageBySeq(seqB);
    TEST_ASSERT_NOT_NULL(rowA1);
    TEST_ASSERT_NOT_NULL(rowB);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::NACKED), static_cast<int>(rowA1->ackStatus));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::NONE), static_cast<int>(rowB->ackStatus));

    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_A);
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_GREATER_OR_EQUAL(0, findBannerOption("Resend Failed"));
    graphics::NotificationRenderer::resetBanner();

    // 3) ACK for B arrives and marks B ACKED; wantPacket() STILL stays true because A1 is eligible for a late delivery ACK.
    const meshtastic_MeshPacket ackB = makeRoutingPacket(PEER_B, idB, meshtastic_Routing_Error_NONE);
    TEST_ASSERT_TRUE(testCanned->wantPacket(&ackB));
    testCanned->handleReceived(ackB);
    rowB = findMessageBySeq(seqB);
    TEST_ASSERT_NOT_NULL(rowB);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::ACKED), static_cast<int>(rowB->ackStatus));

    // A late non-destination relay ACK for A1 after NAK must NOT clear NACKED.
    const meshtastic_MeshPacket lateRelayA1 = makeRoutingPacket(PEER_B, idA1, meshtastic_Routing_Error_NONE);
    TEST_ASSERT_TRUE(testCanned->wantPacket(&lateRelayA1));
    testCanned->handleReceived(lateRelayA1);
    rowA1 = findMessageBySeq(seqA1);
    TEST_ASSERT_NOT_NULL(rowA1);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::NACKED), static_cast<int>(rowA1->ackStatus));

    // 4) A late valid destination delivery ACK from PEER_A for A1 upgrades A1 NACKED -> ACKED and retires Resend Failed!
    const meshtastic_MeshPacket lateAckA1 = makeRoutingPacket(PEER_A, idA1, meshtastic_Routing_Error_NONE);
    TEST_ASSERT_TRUE(testCanned->wantPacket(&lateAckA1));
    testCanned->handleReceived(lateAckA1);
    rowA1 = findMessageBySeq(seqA1);
    TEST_ASSERT_NOT_NULL(rowA1);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::ACKED), static_cast<int>(rowA1->ackStatus));
    TEST_ASSERT_FALSE(testCanned->wantPacket(&lateAckA1));

    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));

    // 5) Late delivery ACK for an earlier failed attempt must NEVER mutate a newer retry attempt's row.
    testCanned->resendText(PEER_A, 0, "Attempt 1");
    testCanned->runOnce();
    testCanned->runOnce();
    const PacketId idTry1 = testRouter->sent[2].id;
    const uint32_t seqTry1 = messageStore.getMessages().back().seq;
    testCanned->handleReceived(makeRoutingPacket(PEER_A, idTry1, meshtastic_Routing_Error_MAX_RETRANSMIT));

    testCanned->resendText(PEER_A, 0, "Attempt 1");
    testCanned->runOnce();
    testCanned->runOnce();
    const uint32_t seqTry2 = messageStore.getMessages().back().seq;

    testCanned->handleReceived(makeRoutingPacket(PEER_A, idTry1, meshtastic_Routing_Error_NONE));
    const StoredMessage *rowTry1 = findMessageBySeq(seqTry1);
    const StoredMessage *rowTry2 = findMessageBySeq(seqTry2);
    TEST_ASSERT_NOT_NULL(rowTry1);
    TEST_ASSERT_NOT_NULL(rowTry2);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::ACKED), static_cast<int>(rowTry1->ackStatus));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::NONE), static_cast<int>(rowTry2->ackStatus));
}

void test_utf8_clipped_suffix_and_edge_cases_in_resend_text()
{
    auto sendAndFinish = [&](const std::string &input) {
        const size_t before = testRouter->sent.size();
        testCanned->resendText(NODENUM_BROADCAST, 0, input.c_str());
        testCanned->runOnce();
        testCanned->runOnce();
        graphics::NotificationRenderer::resetBanner();
        return testRouter->sent.size() > before;
    };

    // 1) Already NUL-terminated 219-byte history text clipped mid-4-byte emoji (217 ASCII + 0xF0 0x9F + NUL):
    // must strip the incomplete 2-byte prefix down to 217 ASCII bytes.
    std::string clipped4(217, 'A');
    clipped4.push_back(static_cast<char>(0xF0));
    clipped4.push_back(static_cast<char>(0x9F));
    TEST_ASSERT_EQUAL_UINT32(219, clipped4.size());
    TEST_ASSERT_TRUE(sendAndFinish(clipped4));
    TEST_ASSERT_EQUAL_UINT32(217, testRouter->sent.back().text.size());

    // 2) Complete 4-byte emoji ending exactly at byte 219 (215 ASCII + 4-byte emoji): must keep all 219 bytes!
    std::string complete4(215, 'B');
    complete4.append("\xF0\x9F\x98\x80", 4);
    TEST_ASSERT_EQUAL_UINT32(219, complete4.size());
    TEST_ASSERT_TRUE(sendAndFinish(complete4));
    TEST_ASSERT_EQUAL_UINT32(219, testRouter->sent.back().text.size());
    TEST_ASSERT_EQUAL_STRING(complete4.c_str(), testRouter->sent.back().text.c_str());

    // 3) Clipped 2-byte (0xC3) and 3-byte (0xE2 0x82) prefixes + stray trailing continuation + invalid 0xFF lead:
    std::string clipped2 = std::string("Hi") + static_cast<char>(0xC3);
    TEST_ASSERT_TRUE(sendAndFinish(clipped2));
    TEST_ASSERT_EQUAL_STRING("Hi", testRouter->sent.back().text.c_str());

    std::string clipped3("Ok");
    clipped3.append("\xE2\x82", 2);
    TEST_ASSERT_TRUE(sendAndFinish(clipped3));
    TEST_ASSERT_EQUAL_STRING("Ok", testRouter->sent.back().text.c_str());

    std::string strayCont = std::string("Yo") + static_cast<char>(0x80);
    TEST_ASSERT_TRUE(sendAndFinish(strayCont));
    TEST_ASSERT_EQUAL_STRING("Yo", testRouter->sent.back().text.c_str());

    std::string invalidLead = std::string("Go") + static_cast<char>(0xFF);
    TEST_ASSERT_TRUE(sendAndFinish(invalidLead));
    TEST_ASSERT_EQUAL_STRING("Go", testRouter->sent.back().text.c_str());

    // 4) Valid 2-byte and 3-byte trailing UTF-8 codepoints stay intact; RFC 3629 illegal leads (0xC0, 0xF5) are stripped.
    std::string valid2 = std::string("Caf") + "\xC3\xA9";
    TEST_ASSERT_TRUE(sendAndFinish(valid2));
    TEST_ASSERT_EQUAL_STRING(valid2.c_str(), testRouter->sent.back().text.c_str());

    std::string valid3 = std::string("Cost ") + "\xE2\x82\xAC";
    TEST_ASSERT_TRUE(sendAndFinish(valid3));
    TEST_ASSERT_EQUAL_STRING(valid3.c_str(), testRouter->sent.back().text.c_str());

    std::string overlong("Ov");
    overlong.append("\xC0\x80", 2);
    TEST_ASSERT_TRUE(sendAndFinish(overlong));
    TEST_ASSERT_EQUAL_STRING("Ov", testRouter->sent.back().text.c_str());

    std::string outOfRange("Hi");
    outOfRange.append("\xF5\x80\x80\x80", 4);
    TEST_ASSERT_TRUE(sendAndFinish(outOfRange));
    TEST_ASSERT_EQUAL_STRING("Hi", testRouter->sent.back().text.c_str());

    // Strict RFC 3629 second-byte bounds (surrogate ED A0 80, overlong E0 80 80 / F0 80 80 80, >U+10FFFF F4 90 80 80)
    std::string surrogate("Su");
    surrogate.append("\xED\xA0\x80", 3);
    TEST_ASSERT_TRUE(sendAndFinish(surrogate));
    TEST_ASSERT_EQUAL_STRING("Su", testRouter->sent.back().text.c_str());

    std::string overlong3("O3");
    overlong3.append("\xE0\x80\x80", 3);
    TEST_ASSERT_TRUE(sendAndFinish(overlong3));
    TEST_ASSERT_EQUAL_STRING("O3", testRouter->sent.back().text.c_str());

    std::string overlong4("O4");
    overlong4.append("\xF0\x80\x80\x80", 4);
    TEST_ASSERT_TRUE(sendAndFinish(overlong4));
    TEST_ASSERT_EQUAL_STRING("O4", testRouter->sent.back().text.c_str());

    std::string aboveMax("Hi");
    aboveMax.append("\xF4\x90\x80\x80", 4);
    TEST_ASSERT_TRUE(sendAndFinish(aboveMax));
    TEST_ASSERT_EQUAL_STRING("Hi", testRouter->sent.back().text.c_str());

    std::string maxValid("Mx");
    maxValid.append("\xF4\x8F\xBF\xBF", 4);
    TEST_ASSERT_TRUE(sendAndFinish(maxValid));
    TEST_ASSERT_EQUAL_STRING(maxValid.c_str(), testRouter->sent.back().text.c_str());

    // 5) All continuation bytes must trim to 0 and transmit nothing.
    std::string onlyCont("\x80\x80\x80", 3);
    TEST_ASSERT_FALSE(sendAndFinish(onlyCont));
}

void test_many_concurrent_unacked_dms_and_broadcast_no_lora_guard()
{
    // 1) Send 6 concurrent unACKed DMs to 6 distinct peers (exceeding the old 4-slot cap):
    //    because tracking lives on StoredMessage::requestId in MessageStore, NONE are evicted while live.
    constexpr size_t kPeers = 6;
    const NodeNum peers[kPeers] = {0x31000001u, 0x31000002u, 0x31000003u, 0x31000004u, 0x31000005u, 0x31000006u};
    for (size_t i = 0; i < kPeers; ++i) {
        configurePeerPublicKey(peers[i], static_cast<uint8_t>(0x30 + i));
    }

    auto makeRoutingPacket = [](NodeNum from, PacketId reqId, meshtastic_Routing_Error errReason) {
        meshtastic_Routing routing = meshtastic_Routing_init_default;
        routing.which_variant = meshtastic_Routing_error_reason_tag;
        routing.error_reason = errReason;
        meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_default;
        mp.from = from;
        mp.to = nodeDB->getNodeNum();
        mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        mp.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
        mp.decoded.request_id = reqId;
        mp.decoded.payload.size =
            pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes), &meshtastic_Routing_msg, &routing);
        return mp;
    };

    std::pair<PacketId, uint32_t> sends[kPeers];
    for (size_t i = 0; i < kPeers; ++i) {
        char body[32];
        snprintf(body, sizeof(body), "Peer DM #%u", static_cast<unsigned>(i + 1));
        testCanned->resendText(peers[i], 0, body);
        testCanned->runOnce();
        testCanned->runOnce();
        graphics::NotificationRenderer::resetBanner();
        sends[i] = {testRouter->sent.back().id, messageStore.getMessages().back().seq};
    }

    // Oldest DM (#0) gets MAX_RETRANSMIT after 5 newer DMs were sent: must become NACKED and offer Resend Failed!
    testCanned->handleReceived(makeRoutingPacket(peers[0], sends[0].first, meshtastic_Routing_Error_MAX_RETRANSMIT));
    const StoredMessage *row0 = findMessageBySeq(sends[0].second);
    TEST_ASSERT_NOT_NULL(row0);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::NACKED), static_cast<int>(row0->ackStatus));

    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, peers[0]);
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_GREATER_OR_EQUAL(0, findBannerOption("Resend Failed"));
    graphics::NotificationRenderer::resetBanner();

    // Remaining 5 DMs all receive valid delivery ACKs and become ACKED.
    for (size_t i = 1; i < kPeers; ++i) {
        testCanned->handleReceived(makeRoutingPacket(peers[i], sends[i].first, meshtastic_Routing_Error_NONE));
        const StoredMessage *row = findMessageBySeq(sends[i].second);
        TEST_ASSERT_NOT_NULL(row);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::ACKED), static_cast<int>(row->ackStatus));
    }

    // 2) NODENUM_BROADCAST_NO_LORA must be rejected by canResendTo() and resendText() so sendText() cannot
    //    misclassify it as a DM or favorite 0xFFFFFFFE.
    const size_t beforeSent = testRouter->sent.size();
    TEST_ASSERT_FALSE(testCanned->canResendTo(NODENUM_BROADCAST_NO_LORA, 0));
    testCanned->resendText(NODENUM_BROADCAST_NO_LORA, 0, "Do not send to no-lora broadcast");
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_UINT32(beforeSent, testRouter->sent.size());
}

void test_malformed_routing_packet_open_keyboard_and_late_ack_persistence()
{
    configurePeerPublicKey(PEER_A, 0xA0);
    configurePeerPublicKey(PEER_B, 0xB0);

    // Direct lookup boundary guards for seq==0 / requestId==0
    TEST_ASSERT_NULL(messageStore.findBySeq(0));
    TEST_ASSERT_NULL(messageStore.findBySeq(999999u));
    TEST_ASSERT_NULL(messageStore.findTrackedByRequestId(0));

    auto makeRoutingPacket = [](NodeNum from, PacketId reqId, meshtastic_Routing_Error errReason) {
        meshtastic_Routing routing = meshtastic_Routing_init_default;
        routing.which_variant = meshtastic_Routing_error_reason_tag;
        routing.error_reason = errReason;
        meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_default;
        mp.from = from;
        mp.to = nodeDB->getNodeNum();
        mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        mp.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
        mp.decoded.request_id = reqId;
        mp.decoded.payload.size =
            pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes), &meshtastic_Routing_msg, &routing);
        return mp;
    };

    // Send DM #1 (PEER_A) and fail it; send DM #2 (PEER_B) and keep it live (NONE).
    testCanned->resendText(PEER_A, 0, "DM 1 fail");
    testCanned->runOnce();
    testCanned->runOnce();
    graphics::NotificationRenderer::resetBanner();
    const PacketId id1 = testRouter->sent[0].id;
    const uint32_t seq1 = messageStore.getMessages().back().seq;
    testCanned->handleReceived(makeRoutingPacket(PEER_A, id1, meshtastic_Routing_Error_MAX_RETRANSMIT));
    graphics::NotificationRenderer::resetBanner();

    testCanned->resendText(PEER_B, 0, "DM 2 live");
    testCanned->runOnce();
    testCanned->runOnce();
    graphics::NotificationRenderer::resetBanner();
    const PacketId id2 = testRouter->sent[1].id;
    const uint32_t seq2 = messageStore.getMessages().back().seq;

    // 1) Empty, corrupted, or non-error_reason ROUTING_APP payloads must NEVER mark failed or live rows ACKED.
    meshtastic_MeshPacket emptyRouting = meshtastic_MeshPacket_init_default;
    emptyRouting.from = PEER_A;
    emptyRouting.to = nodeDB->getNodeNum();
    emptyRouting.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    emptyRouting.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
    emptyRouting.decoded.request_id = id1;
    emptyRouting.decoded.payload.size = 0;
    testCanned->handleReceived(emptyRouting);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::NACKED), static_cast<int>(findMessageBySeq(seq1)->ackStatus));

    meshtastic_MeshPacket badProto = emptyRouting;
    badProto.decoded.payload.bytes[0] = 0xFF;
    badProto.decoded.payload.bytes[1] = 0xFF;
    badProto.decoded.payload.bytes[2] = 0xFF;
    badProto.decoded.payload.size = 3;
    testCanned->handleReceived(badProto);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::NACKED), static_cast<int>(findMessageBySeq(seq1)->ackStatus));

    meshtastic_Routing routeReq = meshtastic_Routing_init_default;
    routeReq.which_variant = meshtastic_Routing_route_request_tag;
    routeReq.route_request.route_count = 1;
    routeReq.route_request.route[0] = PEER_B;
    meshtastic_MeshPacket wrongVariant = emptyRouting;
    wrongVariant.from = PEER_B;
    wrongVariant.decoded.request_id = id2;
    wrongVariant.decoded.payload.size = pb_encode_to_bytes(
        wrongVariant.decoded.payload.bytes, sizeof(wrongVariant.decoded.payload.bytes), &meshtastic_Routing_msg, &routeReq);
    testCanned->handleReceived(wrongVariant);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::NONE), static_cast<int>(findMessageBySeq(seq2)->ackStatus));

    // 2) An earlier send's ACK arriving while OSK text_input is open updates the row WITHOUT replacing the keyboard.
    kb_found = false;
    osk_found = true;
    testCanned->LaunchFreetextWithDestination(NODENUM_BROADCAST, 0);
    testCanned->runOnce();
    TEST_ASSERT_EQUAL_INT(static_cast<int>(graphics::notificationTypeEnum::text_input),
                          static_cast<int>(graphics::NotificationRenderer::current_notification_type));
    TEST_ASSERT_NOT_NULL(graphics::NotificationRenderer::virtualKeyboard);

    testCanned->handleReceived(makeRoutingPacket(PEER_B, id2, meshtastic_Routing_Error_NONE));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::ACKED), static_cast<int>(findMessageBySeq(seq2)->ackStatus));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(graphics::notificationTypeEnum::text_input),
                          static_cast<int>(graphics::NotificationRenderer::current_notification_type));
    TEST_ASSERT_NOT_NULL(graphics::NotificationRenderer::virtualKeyboard);
    graphics::OnScreenKeyboardModule::instance().stop(false);
    graphics::NotificationRenderer::resetBanner();

    // 3) Late ACK retiring a persisted NACKED row marks MessageStore dirty (while missing/no-op updates do NOT).
    messageStore.saveToFlash();
    TEST_ASSERT_FALSE(messageStore.hasUnsavedChanges());
    TEST_ASSERT_FALSE(messageStore.updateAckStatusBySeq(999999u, AckStatus::ACKED));
    TEST_ASSERT_FALSE(messageStore.hasUnsavedChanges());
    TEST_ASSERT_TRUE(messageStore.updateAckStatusBySeq(seq1, AckStatus::NACKED));
    TEST_ASSERT_FALSE(messageStore.hasUnsavedChanges());

    testCanned->handleReceived(makeRoutingPacket(PEER_A, id1, meshtastic_Routing_Error_NONE));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::ACKED), static_cast<int>(findMessageBySeq(seq1)->ackStatus));
    TEST_ASSERT_TRUE(messageStore.hasUnsavedChanges());

    messageStore.saveToFlash();
    TEST_ASSERT_FALSE(messageStore.hasUnsavedChanges());
    messageStore.loadFromFlash();
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_A);
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_EQUAL_INT(-1, findBannerOption("Resend Failed"));
    graphics::NotificationRenderer::resetBanner();
}

void test_resend_preserves_retained_draft_and_cancels_on_late_ack_before_tick()
{
    configurePeerPublicKey(PEER_A, 0xA0);

    auto pressVirtualKeyboardEnter = []() {
        TEST_ASSERT_NOT_NULL(graphics::NotificationRenderer::virtualKeyboard);
        graphics::NotificationRenderer::virtualKeyboard->moveCursorUp();
        for (int i = 0; i < 5; ++i) {
            graphics::NotificationRenderer::virtualKeyboard->moveCursorRight();
        }
        graphics::NotificationRenderer::virtualKeyboard->handlePress();
    };

    auto makeRoutingPacket = [](NodeNum from, PacketId reqId, meshtastic_Routing_Error errReason) {
        meshtastic_Routing routing = meshtastic_Routing_init_default;
        routing.which_variant = meshtastic_Routing_error_reason_tag;
        routing.error_reason = errReason;
        meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_default;
        mp.from = from;
        mp.to = nodeDB->getNodeNum();
        mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        mp.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
        mp.decoded.request_id = reqId;
        mp.decoded.payload.size =
            pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes), &meshtastic_Routing_msg, &routing);
        return mp;
    };

    // 1) A historical Channel 0 resend must NOT overwrite composer dest/channel or clear an unrelated retained
    //    private DM draft (no CWE-200 leak to Channel 0 and no silent loss when returning to PEER_A).
    pushMessage(nodeDB->getNodeNum(), NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::NACKED, "Old failed ch0");
    kb_found = false;
    osk_found = true;
    testCanned->LaunchFreetextWithDestination(PEER_A, 0);
    testCanned->runOnce();
    testRouter->forcedSendError = ERRNO_DISABLED;
    graphics::NotificationRenderer::textInputCallback("Private DM draft");
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    graphics::NotificationRenderer::resetBanner();

    testRouter->forcedSendError = ERRNO_OK;
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);
    graphics::menuHandler::messageResponseMenu();
    const int resendIdx = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, resendIdx);
    graphics::NotificationRenderer::alertBannerCallback(resendIdx);
    graphics::NotificationRenderer::resetBanner();
    TEST_ASSERT_EQUAL_INT32(2000, testCanned->runOnce()); // sends "Old failed ch0" to Channel 0
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_STRING("Old failed ch0", testRouter->sent[0].text.c_str());
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce()); // 2s completion tick -> INACTIVE
    graphics::NotificationRenderer::resetBanner();

    // First verify returning to PEER_A still prefills and transmits the retained private DM draft!
    testCanned->LaunchFreetextWithDestination(PEER_A, 0);
    testCanned->runOnce();
    pressVirtualKeyboardEnter();
    TEST_ASSERT_EQUAL_INT32(2000, testCanned->runOnce());
    TEST_ASSERT_EQUAL_UINT32(2, testRouter->sent.size());
    TEST_ASSERT_EQUAL_HEX32(PEER_A, testRouter->sent[1].to);
    TEST_ASSERT_EQUAL_STRING("Private DM draft", testRouter->sent[1].text.c_str());
    testCanned->runOnce(); // finish 2s SENDING_ACTIVE (normal VKBD completion clears draft)
    graphics::NotificationRenderer::resetBanner();

    // Repeat with opening Channel 0 OSK first after a Channel 0 resend: PEER_A's draft MUST NOT leak to Channel 0!
    pushMessage(nodeDB->getNodeNum(), NODENUM_BROADCAST, MessageType::BROADCAST, 0, AckStatus::NACKED, "Old failed ch0 #2");
    testCanned->LaunchFreetextWithDestination(PEER_A, 0);
    testCanned->runOnce();
    testRouter->forcedSendError = ERRNO_DISABLED;
    graphics::NotificationRenderer::textInputCallback("Do not leak to ch0");
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    graphics::NotificationRenderer::resetBanner();

    testRouter->forcedSendError = ERRNO_OK;
    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, 0);
    graphics::menuHandler::messageResponseMenu();
    const int resendIdx2 = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, resendIdx2);
    graphics::NotificationRenderer::alertBannerCallback(resendIdx2);
    graphics::NotificationRenderer::resetBanner();
    TEST_ASSERT_EQUAL_INT32(2000, testCanned->runOnce());
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    graphics::NotificationRenderer::resetBanner();

    testCanned->LaunchFreetextWithDestination(NODENUM_BROADCAST, 0);
    testCanned->runOnce();
    pressVirtualKeyboardEnter(); // ch0 != PEER_A cleared draft, so VK_ENTER sees empty input and sends nothing
    TEST_ASSERT_NOT_NULL(graphics::NotificationRenderer::virtualKeyboard);
    TEST_ASSERT_EQUAL_UINT32(3, testRouter->sent.size());
    graphics::NotificationRenderer::virtualKeyboard->moveCursorDown();
    graphics::NotificationRenderer::virtualKeyboard->moveCursorDown();
    graphics::NotificationRenderer::virtualKeyboard->handlePress();
    testCanned->runOnce();
    TEST_ASSERT_NULL(graphics::NotificationRenderer::virtualKeyboard);

    // 2) Deferred resend cancels cleanly if a valid late delivery ACK retires the exact source row
    //    after the menu click and before runOnce() dispatches pendingResend.
    testCanned->resendText(PEER_A, 0, "DM racing late ACK");
    testCanned->runOnce();
    testCanned->runOnce();
    graphics::NotificationRenderer::resetBanner();
    const PacketId dmId = testRouter->sent.back().id;
    const uint32_t dmSeq = messageStore.getMessages().back().seq;
    testCanned->handleReceived(makeRoutingPacket(PEER_A, dmId, meshtastic_Routing_Error_MAX_RETRANSMIT));
    graphics::NotificationRenderer::resetBanner();

    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_A);
    graphics::menuHandler::messageResponseMenu();
    const int dmResendIdx = findBannerOption("Resend Failed");
    TEST_ASSERT_GREATER_OR_EQUAL(0, dmResendIdx);
    graphics::NotificationRenderer::alertBannerCallback(dmResendIdx);
    graphics::NotificationRenderer::resetBanner();

    // Late valid delivery ACK arrives AFTER click and BEFORE runOnce()!
    testCanned->handleReceived(makeRoutingPacket(PEER_A, dmId, meshtastic_Routing_Error_NONE));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::ACKED), static_cast<int>(findMessageBySeq(dmSeq)->ackStatus));
    const size_t beforeTick = testRouter->sent.size();
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    TEST_ASSERT_EQUAL_UINT32(beforeTick, testRouter->sent.size());
}

void test_cross_chat_preset_launch_clears_draft_and_ack_preserves_open_menu_and_pin()
{
    configurePeerPublicKey(PEER_A, 0xA0);

    auto pressVirtualKeyboardEnter = []() {
        TEST_ASSERT_NOT_NULL(graphics::NotificationRenderer::virtualKeyboard);
        graphics::NotificationRenderer::virtualKeyboard->moveCursorUp();
        for (int i = 0; i < 5; ++i) {
            graphics::NotificationRenderer::virtualKeyboard->moveCursorRight();
        }
        graphics::NotificationRenderer::virtualKeyboard->handlePress();
    };

    auto closeVirtualKeyboardEsc = []() {
        graphics::NotificationRenderer::virtualKeyboard->moveCursorDown();
        graphics::NotificationRenderer::virtualKeyboard->moveCursorDown();
        graphics::NotificationRenderer::virtualKeyboard->handlePress();
        testCanned->runOnce();
        TEST_ASSERT_NULL(graphics::NotificationRenderer::virtualKeyboard);
    };

    auto makeRoutingPacket = [](NodeNum from, PacketId reqId, meshtastic_Routing_Error errReason) {
        meshtastic_Routing routing = meshtastic_Routing_init_default;
        routing.which_variant = meshtastic_Routing_error_reason_tag;
        routing.error_reason = errReason;
        meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_default;
        mp.from = from;
        mp.to = nodeDB->getNodeNum();
        mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        mp.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
        mp.decoded.request_id = reqId;
        mp.decoded.payload.size =
            pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes), &meshtastic_Routing_msg, &routing);
        return mp;
    };

    // 1) LaunchWithDestination() to another chat clears a retained private DM draft (no CWE-200 bleed).
    kb_found = false;
    osk_found = true;
    testCanned->LaunchFreetextWithDestination(PEER_A, 0);
    testCanned->runOnce();
    testRouter->forcedSendError = ERRNO_DISABLED;
    graphics::NotificationRenderer::textInputCallback("Secret DM draft");
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    graphics::NotificationRenderer::resetBanner();

    testRouter->forcedSendError = ERRNO_OK;
    testCanned->LaunchWithDestination(NODENUM_BROADCAST, 0);
    testCanned->LaunchFreetextWithDestination(NODENUM_BROADCAST, 0);
    testCanned->runOnce();
    pressVirtualKeyboardEnter();
    TEST_ASSERT_NOT_NULL(graphics::NotificationRenderer::virtualKeyboard);
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());
    closeVirtualKeyboardEsc();

    // 2) Switching destination via preset [Select Destination] (returnToCannedList==true) switches destination
    //    to Channel 0 AND clears the retained DM draft without calling LaunchFreetextWithDestination().
    testCanned->splitConfiguredMessages(); // rebuilds list with "[-- Free Text --]" at index 1 (osk_found==true)
    testCanned->LaunchFreetextWithDestination(PEER_A, 0);
    testCanned->runOnce();
    testRouter->forcedSendError = ERRNO_DISABLED;
    graphics::NotificationRenderer::textInputCallback("Another DM secret");
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    graphics::NotificationRenderer::resetBanner();

    testRouter->forcedSendError = ERRNO_OK;
    testCanned->LaunchWithDestination(PEER_A, 0); // highlights "[Select Destination]" (index 0) on same dest
    InputEvent selEv = {};
    selEv.inputEvent = INPUT_BROKER_SELECT;
    InputEvent downEv = {};
    downEv.inputEvent = INPUT_BROKER_DOWN;
    testCanned->handleInputEvent(&selEv);  // enters DESTINATION_SELECTION with returnToCannedList=true
    testCanned->handleInputEvent(&selEv);  // picks index 0 (Channel 0 broadcast != PEER_A) -> updates dest & clears draft
    testCanned->handleInputEvent(&downEv); // moves preset selection to "[-- Free Text --]" (index 1)
    testCanned->handleInputEvent(&selEv);  // opens OSK directly from preset list using picker's dest & freetext
    TEST_ASSERT_NOT_NULL(graphics::NotificationRenderer::virtualKeyboard);
    // Submit new text from that OSK to prove the picker actually switched destination from PEER_A to Channel 0.
    graphics::NotificationRenderer::textInputCallback("Ch0 after picker");
    TEST_ASSERT_EQUAL_INT32(2000, testCanned->runOnce());
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_HEX32(NODENUM_BROADCAST, testRouter->sent[0].to);
    TEST_ASSERT_EQUAL_UINT8(0, testRouter->sent[0].channel);
    TEST_ASSERT_EQUAL_STRING("Ch0 after picker", testRouter->sent[0].text.c_str());
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    graphics::NotificationRenderer::resetBanner();

    // 2b) Prove the picker itself clears the retained draft when returnToCannedList==true WITHOUT any ACTION_DOWN
    //     (which also clears freetext). Since 2a proved the picker sets dest=NODENUM_BROADCAST ch=0, calling
    //     LaunchFreetextWithDestination(NODENUM_BROADCAST, 0) immediately sees matching dest/channel and keeps
    //     freetext intact unless the picker cleared it.
    testCanned->LaunchFreetextWithDestination(PEER_A, 0);
    testCanned->runOnce();
    testRouter->forcedSendError = ERRNO_DISABLED;
    graphics::NotificationRenderer::textInputCallback("Direct picker clear check");
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    graphics::NotificationRenderer::resetBanner();

    testRouter->forcedSendError = ERRNO_OK;
    testCanned->LaunchWithDestination(PEER_A, 0);
    testCanned->handleInputEvent(&selEv); // enters DESTINATION_SELECTION with returnToCannedList=true
    testCanned->handleInputEvent(&selEv); // picks Channel 0 -> must clear freetext itself
    testCanned->LaunchFreetextWithDestination(NODENUM_BROADCAST, 0);
    testCanned->runOnce();
    pressVirtualKeyboardEnter();
    TEST_ASSERT_NOT_NULL(graphics::NotificationRenderer::virtualKeyboard);
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    closeVirtualKeyboardEsc();

    // 3) Multi-flight ACK/NACK updates MessageStore WITHOUT clobbering an open menu or BLE pairing_pin,
    //    while still replacing a plain optionless "Sending..." banner.
    testCanned->resendText(PEER_A, 0, "DM with open menu");
    testCanned->runOnce();
    testCanned->runOnce();
    graphics::NotificationRenderer::resetBanner();
    const PacketId idMenu = testRouter->sent.back().id;
    const uint32_t seqMenu = messageStore.getMessages().back().seq;

    graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, PEER_A);
    graphics::menuHandler::messageResponseMenu();
    TEST_ASSERT_TRUE(graphics::NotificationRenderer::isMenuShowing());
    const uint8_t savedOptions = graphics::NotificationRenderer::alertBannerOptions;
    TEST_ASSERT_GREATER_THAN(0, savedOptions);

    testCanned->handleReceived(makeRoutingPacket(PEER_A, idMenu, meshtastic_Routing_Error_NONE));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::ACKED), static_cast<int>(findMessageBySeq(seqMenu)->ackStatus));
    TEST_ASSERT_TRUE(graphics::NotificationRenderer::isMenuShowing());
    TEST_ASSERT_EQUAL_UINT8(savedOptions, graphics::NotificationRenderer::alertBannerOptions);
    graphics::NotificationRenderer::resetBanner();

    // BLE pairing_pin overlay must not be replaced by an earlier send's NAK.
    testCanned->resendText(PEER_A, 0, "DM with pairing pin");
    testCanned->runOnce();
    testCanned->runOnce();
    graphics::NotificationRenderer::resetBanner();
    const PacketId idPin = testRouter->sent.back().id;
    const uint32_t seqPin = messageStore.getMessages().back().seq;

    graphics::NotificationRenderer::current_notification_type = graphics::notificationTypeEnum::pairing_pin;
    strncpy(graphics::NotificationRenderer::alertBannerMessage, "Passkey: 123456",
            sizeof(graphics::NotificationRenderer::alertBannerMessage) - 1);
    graphics::NotificationRenderer::alertBannerUntil = 0;
    TEST_ASSERT_TRUE(graphics::NotificationRenderer::isMenuShowing());

    testCanned->handleReceived(makeRoutingPacket(PEER_A, idPin, meshtastic_Routing_Error_MAX_RETRANSMIT));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::NACKED), static_cast<int>(findMessageBySeq(seqPin)->ackStatus));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(graphics::notificationTypeEnum::pairing_pin),
                          static_cast<int>(graphics::NotificationRenderer::current_notification_type));
    TEST_ASSERT_EQUAL_STRING("Passkey: 123456", graphics::NotificationRenderer::alertBannerMessage);
    graphics::NotificationRenderer::resetBanner();

    // Plain optionless "Sending..." banner IS still replaced by an ACK banner.
    testCanned->resendText(PEER_A, 0, "DM replacing sending banner");
    testCanned->runOnce();
    TEST_ASSERT_FALSE(graphics::NotificationRenderer::isMenuShowing());
    TEST_ASSERT_NOT_NULL(strstr(graphics::NotificationRenderer::alertBannerMessage, "Sending..."));
    const PacketId idBanner = testRouter->sent.back().id;
    const uint32_t seqBanner = messageStore.getMessages().back().seq;
    testCanned->handleReceived(makeRoutingPacket(PEER_A, idBanner, meshtastic_Routing_Error_NONE));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::ACKED), static_cast<int>(findMessageBySeq(seqBanner)->ackStatus));
    TEST_ASSERT_NULL(strstr(graphics::NotificationRenderer::alertBannerMessage, "Sending..."));
    testCanned->runOnce();
    graphics::NotificationRenderer::resetBanner();
}

void test_tab_blocks_sending_active_and_clears_hidden_draft_on_chat_switch()
{
    configurePeerPublicKey(PEER_A, 0xA0);
    configurePeerPublicKey(PEER_B, 0xB0);

    InputEvent tabEv = {};
    tabEv.inputEvent = INPUT_BROKER_ANYKEY;
    tabEv.kbchar = INPUT_BROKER_MSG_TAB;

    InputEvent selEv = {};
    selEv.inputEvent = INPUT_BROKER_SELECT;

    InputEvent cancelEv = {};
    cancelEv.inputEvent = INPUT_BROKER_CANCEL;

    auto retainPrivateDmDraft = [&](const char *text) {
        kb_found = false;
        osk_found = true;
        testCanned->LaunchFreetextWithDestination(PEER_A, 0);
        testCanned->runOnce();
        testRouter->forcedSendError = ERRNO_DISABLED;
        graphics::NotificationRenderer::textInputCallback(text);
        TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
        graphics::NotificationRenderer::resetBanner();
        testRouter->forcedSendError = ERRNO_OK;
    };

    // 1) TAB from INACTIVE with a hidden retained PEER_A draft -> pick Channel 0 (index 0):
    //    must clear hidden draft so Channel 0 FREETEXT opens empty and Enter sends nothing!
    retainPrivateDmDraft("Hidden DM secret via TAB");
    TEST_ASSERT_EQUAL_INT(1, testCanned->handleInputEvent(&tabEv));
    TEST_ASSERT_EQUAL_INT(1, testCanned->handleInputEvent(&selEv));
    testCanned->handleInputEvent(&selEv);
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());

    // 2) TAB from ACTIVE (preset list on PEER_A) with hidden retained PEER_A draft -> pick Channel 0:
    //    must also clear hidden draft (no CWE-200 bleed).
    retainPrivateDmDraft("Hidden DM secret from ACTIVE");
    testCanned->LaunchWithDestination(PEER_A, 0);
    TEST_ASSERT_EQUAL_INT(1, testCanned->handleInputEvent(&tabEv));
    TEST_ASSERT_EQUAL_INT(1, testCanned->handleInputEvent(&selEv));
    testCanned->handleInputEvent(&selEv);
    TEST_ASSERT_EQUAL_UINT32(0, testRouter->sent.size());

    // 3) TAB from active FREETEXT keeps the live visible draft when retargeting to Channel 0.
    kb_found = true;
    osk_found = false;
    testCanned->LaunchFreetextWithDestination(PEER_A, 0);
    for (char ch : std::string("Retarget")) {
        InputEvent ev = {};
        ev.inputEvent = INPUT_BROKER_ANYKEY;
        ev.kbchar = ch;
        testCanned->handleInputEvent(&ev);
    }
    TEST_ASSERT_EQUAL_INT(1, testCanned->handleInputEvent(&tabEv));
    TEST_ASSERT_EQUAL_INT(1, testCanned->handleInputEvent(&selEv));
    testCanned->handleInputEvent(&selEv);
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_HEX32(NODENUM_BROADCAST, testRouter->sent[0].to);
    TEST_ASSERT_EQUAL_STRING("Retarget", testRouter->sent[0].text.c_str());
    graphics::NotificationRenderer::resetBanner();

    // 4) [Select Destination] -> TAB toggle clears returnToCannedList, and CANCEL returns to FREETEXT (not ACTIVE).
    testCanned->LaunchWithDestination(PEER_A, 0);
    testCanned->handleInputEvent(&selEv);                           // enters DESTINATION_SELECTION with returnToCannedList=true
    TEST_ASSERT_EQUAL_INT(1, testCanned->handleInputEvent(&tabEv)); // toggles to FREETEXT, clears returnToCannedList
    TEST_ASSERT_TRUE(testCanned->isFreeTextActive());
    TEST_ASSERT_EQUAL_INT(1, testCanned->handleInputEvent(&tabEv)); // back to DESTINATION_SELECTION
    TEST_ASSERT_FALSE(testCanned->isFreeTextActive());
    TEST_ASSERT_EQUAL_INT(1,
                          testCanned->handleInputEvent(&cancelEv)); // cancels back to FREETEXT (proves returnToCannedList==false)
    TEST_ASSERT_TRUE(testCanned->isFreeTextActive());
    testCanned->handleInputEvent(&cancelEv); // closes FREETEXT back to INACTIVE
    TEST_ASSERT_FALSE(testCanned->isFreeTextActive());

    // 5) TAB is blocked during SENDING_ACTIVE (both 500ms delayed OSK send and 2s resend window)
    //    and ignored when module is DISABLED.
    kb_found = false;
    osk_found = true;
    testCanned->LaunchFreetextWithDestination(PEER_A, 0);
    testCanned->runOnce();
    graphics::NotificationRenderer::textInputCallback("Send during TAB");
    graphics::NotificationRenderer::resetBanner(); // simulate early banner clear during 500ms delay
    TEST_ASSERT_EQUAL_INT(1, testCanned->handleInputEvent(&tabEv));
    TEST_ASSERT_EQUAL_INT32(2000, testCanned->runOnce());
    TEST_ASSERT_EQUAL_UINT32(2, testRouter->sent.size());
    TEST_ASSERT_EQUAL_HEX32(PEER_A, testRouter->sent[1].to);
    TEST_ASSERT_EQUAL_STRING("Send during TAB", testRouter->sent[1].text.c_str());
    graphics::NotificationRenderer::resetBanner();
    TEST_ASSERT_EQUAL_INT(1, testCanned->handleInputEvent(&tabEv)); // still blocked during 2s SENDING_ACTIVE
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());

    inputBroker = nullptr;
    disabledCanned = new ResendProbe();
    TEST_ASSERT_EQUAL_INT(0, disabledCanned->handleInputEvent(&tabEv));
}

void test_queued_resend_preserves_pairing_pin_on_accept_and_reject()
{
    configurePeerPublicKey(PEER_A, 0xA0);

    auto showPairingPin = []() {
        graphics::NotificationRenderer::resetBanner();
        graphics::NotificationRenderer::current_notification_type = graphics::notificationTypeEnum::pairing_pin;
        strncpy(graphics::NotificationRenderer::alertBannerMessage, "Bluetooth\nPIN\n123 456",
                sizeof(graphics::NotificationRenderer::alertBannerMessage) - 1);
        graphics::NotificationRenderer::alertBannerMessage[sizeof(graphics::NotificationRenderer::alertBannerMessage) - 1] = '\0';
        graphics::NotificationRenderer::alertBannerUntil = 0;
        TEST_ASSERT_TRUE(graphics::NotificationRenderer::isMenuShowing());
    };

    auto assertPairingPinIntact = []() {
        TEST_ASSERT_TRUE(graphics::NotificationRenderer::isMenuShowing());
        TEST_ASSERT_EQUAL_INT(static_cast<int>(graphics::notificationTypeEnum::pairing_pin),
                              static_cast<int>(graphics::NotificationRenderer::current_notification_type));
        TEST_ASSERT_EQUAL_STRING("Bluetooth\nPIN\n123 456", graphics::NotificationRenderer::alertBannerMessage);
    };

    // 1) Accepted queued resend sends & records normally while leaving an active BLE pairing_pin untouched.
    testCanned->resendText(PEER_A, 0, "Resend under PIN");
    showPairingPin();
    TEST_ASSERT_EQUAL_INT32(2000, testCanned->runOnce());
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_HEX32(PEER_A, testRouter->sent[0].to);
    TEST_ASSERT_EQUAL_STRING("Resend under PIN", testRouter->sent[0].text.c_str());
    TEST_ASSERT_EQUAL_UINT32(1, messageStore.getMessages().size());
    assertPairingPinIntact();
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    assertPairingPinIntact();

    // 2) Router-rejected queued resend suppresses "Send failed" banner so BLE pairing_pin stays visible.
    testRouter->forcedSendError = ERRNO_DISABLED;
    testCanned->resendText(PEER_A, 0, "Rejected under PIN");
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT32(1, messageStore.getMessages().size());
    assertPairingPinIntact();
    testRouter->forcedSendError = ERRNO_OK;

    // 3) Role-refused DM resend (TAK_TRACKER changed after queueing) also keeps BLE pairing_pin visible.
    testCanned->resendText(PEER_A, 0, "Refused under PIN");
    config.device.role = meshtastic_Config_DeviceConfig_Role_TAK_TRACKER;
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT32(1, messageStore.getMessages().size());
    assertPairingPinIntact();

    // 4) TAK_TRACKER already active when resendText() runs (pendingDmRefusal path) also keeps BLE pairing_pin visible.
    testCanned->resendText(PEER_A, 0, "Pending refusal under PIN");
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    TEST_ASSERT_EQUAL_UINT32(1, testRouter->sent.size());
    TEST_ASSERT_EQUAL_UINT32(1, messageStore.getMessages().size());
    assertPairingPinIntact();
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    graphics::NotificationRenderer::resetBanner();

    // 5) ESP32/Linux startAlert() BLE pairing screen (NotificationRenderer::pauseBanner==true, empty alertBannerMessage)
    //    must stay untouched across accepted resend, rejected resend, pendingDmRefusal, and arriving ACK.
    auto showAlertFramePin = []() {
        graphics::NotificationRenderer::resetBanner();
        graphics::NotificationRenderer::pauseBanner = true;
        TEST_ASSERT_FALSE(graphics::NotificationRenderer::isMenuShowing());
        TEST_ASSERT_TRUE(graphics::NotificationRenderer::pauseBanner);
        TEST_ASSERT_EQUAL_STRING("", graphics::NotificationRenderer::alertBannerMessage);
    };

    auto assertAlertFramePinIntact = []() {
        TEST_ASSERT_TRUE(graphics::NotificationRenderer::pauseBanner);
        TEST_ASSERT_EQUAL_STRING("", graphics::NotificationRenderer::alertBannerMessage);
    };

    showAlertFramePin();
    testCanned->resendText(PEER_A, 0, "Resend under alert frame");
    TEST_ASSERT_EQUAL_INT32(2000, testCanned->runOnce());
    TEST_ASSERT_EQUAL_UINT32(2, testRouter->sent.size());
    const PacketId alertSendId = testRouter->sent.back().id;
    const uint32_t alertSendSeq = messageStore.getMessages().back().seq;
    assertAlertFramePinIntact();
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    assertAlertFramePinIntact();

    // Arriving ACK updates MessageStore without clearing pauseBanner or painting over the alert frame.
    meshtastic_Routing routing = meshtastic_Routing_init_default;
    routing.which_variant = meshtastic_Routing_error_reason_tag;
    routing.error_reason = meshtastic_Routing_Error_NONE;
    meshtastic_MeshPacket ackMp = meshtastic_MeshPacket_init_default;
    ackMp.from = PEER_A;
    ackMp.to = nodeDB->getNodeNum();
    ackMp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    ackMp.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
    ackMp.decoded.request_id = alertSendId;
    ackMp.decoded.payload.size =
        pb_encode_to_bytes(ackMp.decoded.payload.bytes, sizeof(ackMp.decoded.payload.bytes), &meshtastic_Routing_msg, &routing);
    testCanned->handleReceived(ackMp);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AckStatus::ACKED), static_cast<int>(findMessageBySeq(alertSendSeq)->ackStatus));
    assertAlertFramePinIntact();

    // Router rejection under alert frame keeps pauseBanner intact.
    testRouter->forcedSendError = ERRNO_DISABLED;
    testCanned->resendText(PEER_A, 0, "Rejected under alert frame");
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    TEST_ASSERT_EQUAL_UINT32(2, testRouter->sent.size());
    assertAlertFramePinIntact();
    testRouter->forcedSendError = ERRNO_OK;

    // pendingDmRefusal under alert frame keeps pauseBanner intact.
    config.device.role = meshtastic_Config_DeviceConfig_Role_TAK_TRACKER;
    testCanned->resendText(PEER_A, 0, "Refusal under alert frame");
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testCanned->runOnce());
    TEST_ASSERT_EQUAL_UINT32(2, testRouter->sent.size());
    assertAlertFramePinIntact();
    graphics::NotificationRenderer::resetBanner();
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();

    RUN_TEST(test_channel_failed_broadcast_shows_and_resends_cooperatively_without_focus_jump);
    RUN_TEST(test_secondary_channel_failed_broadcast_preserves_channel_index);
    RUN_TEST(test_hidden_for_acked_inflight_relayed_and_when_newer_outgoing_succeeds);
    RUN_TEST(test_incoming_reply_does_not_hide_latest_failed_outgoing);
    RUN_TEST(test_direct_message_resend_targets_peer_and_isolates_threads);
    RUN_TEST(test_tak_tracker_role_refuses_dm_resend);
    RUN_TEST(test_all_view_skips_ignored_peer_and_targets_visible_failure);
    RUN_TEST(test_boundary_guards_empty_double_click_and_invalid_targets);
    RUN_TEST(test_disabled_canned_module_hides_and_ignores_resend);
    RUN_TEST(test_secondary_channel_ack_banner_names_resent_channel_and_isolates_channels);
    RUN_TEST(test_pki_direct_message_resend_sets_pki_encrypted_and_channel_zero);
    RUN_TEST(test_disabled_channel_hides_and_blocks_broadcast_resend);
    RUN_TEST(test_stale_menu_click_after_ack_or_newer_send_transmits_nothing);
    RUN_TEST(test_null_canned_module_hides_resend_cleanly);
    RUN_TEST(test_input_events_and_keyboard_nav_blocked_while_resend_pending);
    RUN_TEST(test_oversized_utf8_message_truncates_on_codepoint_boundary);
    RUN_TEST(test_optionless_sending_banner_renders_cleanly_under_asan);
    RUN_TEST(test_early_send_abort_preserves_previous_channel_ack_context);
    RUN_TEST(test_legacy_non_pki_dm_on_disabled_channel_is_blocked);
    RUN_TEST(test_send_bell_and_tak_geochat_broadcast_resend_use_stock_send_hooks);
    RUN_TEST(test_text_pool_wrap_around_does_not_corrupt_resent_message);
    RUN_TEST(test_small_oled_128x64_and_64x32_menu_scroll_renders_all_options_cleanly);
    RUN_TEST(test_normal_pki_dm_without_peer_public_key_is_hidden_and_blocked);
    RUN_TEST(test_warm_store_only_peer_key_allows_pki_dm_resend_on_disabled_channel);
    RUN_TEST(test_transparent_mode_hides_and_blocks_broadcast_and_dm_resend);
    RUN_TEST(test_ham_mode_and_serial_gpio_channels_match_router_pki_rules);
    RUN_TEST(test_can_resend_to_matches_real_router_send_local_and_perhaps_encode);
    RUN_TEST(test_thread_switch_or_candidate_change_while_menu_open_cancels_resend);
    RUN_TEST(test_radio_rejection_preserves_original_failed_message_for_retry);
    RUN_TEST(test_intervening_incoming_message_still_attributes_nak_relay_and_ack_by_seq);
    RUN_TEST(test_message_store_exact_fit_and_variable_length_wrap_never_clobbers_live_text);
    RUN_TEST(test_persisted_failed_message_reloaded_from_flash_gets_valid_seq_and_resends);
    RUN_TEST(test_message_store_stateful_pool_ownership_fuzz);
    RUN_TEST(test_freetext_draft_and_failure_banner_preserved_when_send_rejected);
    RUN_TEST(test_multiple_concurrent_sends_and_late_ack_after_nak_update_exact_rows);
    RUN_TEST(test_utf8_clipped_suffix_and_edge_cases_in_resend_text);
    RUN_TEST(test_many_concurrent_unacked_dms_and_broadcast_no_lora_guard);
    RUN_TEST(test_malformed_routing_packet_open_keyboard_and_late_ack_persistence);
    RUN_TEST(test_resend_preserves_retained_draft_and_cancels_on_late_ack_before_tick);
    RUN_TEST(test_cross_chat_preset_launch_clears_draft_and_ack_preserves_open_menu_and_pin);
    RUN_TEST(test_tab_blocks_sending_active_and_clears_hidden_draft_on_chat_switch);
    RUN_TEST(test_queued_resend_preserves_pairing_pin_on_accept_and_reject);

    exit(UNITY_END());
}

void loop() {}

#else // !HAS_SCREEN

void setUp(void) {}
void tearDown(void) {}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    exit(UNITY_END());
}

void loop() {}

#endif // HAS_SCREEN
