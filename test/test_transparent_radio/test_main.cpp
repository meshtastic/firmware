// TransparentRadio (src/platform/portduino/TransparentRadio.cpp): meshtasticd's Lora.Module "transparent",
// which uses another node's LoRa chip through that node's client API while the node runs
// LoRaConfig.transparent_mode.
//
// Under test, against an in-memory TransparentLink standing in for the serial/TCP connection:
//   - the handshake: want_config with the config-only nonce, then a set_config pushing this node's LoRa
//     settings with transparent_mode on, then a read-back that must confirm transparent_mode;
//   - TX: a frame waits out its local delay in this node's queue, then goes to the device as an encrypted
//     MeshPacket carrying only the radio header fields and ciphertext;
//   - RX: encrypted frames from the device reach this node's router, everything else does not;
//   - flow control, cancellation, link loss and live reconfiguration;
//   - several radio paths: setting them on the device, naming one for each frame, and using what it reports;
//   - the device's own airtime figures: polled once a minute and, while fresh, used in place of this node's.
//
// Why: the device puts frames on the air exactly as given and leaves routing, retries and airtime to this
// node. So the frequency slot must be this node's (the device would otherwise hash its own channel name),
// relays must stay cancellable here until their delay ends (managed flooding depends on it), and nothing
// but genuine LoRa frames may enter the router.
//
// Regressions guarded:
//   - Pushing config.lora unchanged, or without channel_num, leaves the device on a different frequency.
//   - Overwriting the device's frequency_offset or front-end settings miscalibrates its hardware.
//   - Treating a missing transparent_mode in the read-back as success hands frames to old firmware,
//     which would decrypt, relay and re-originate them as a normal node.
//   - Forwarding a frame as soon as it is queued makes cancelSending() useless and every relay go first.
//   - Leaving cancelSendingTo() to the RadioInterface default, so an overheard reply never cancels our relay.
//   - Forwarding rx metadata or tx_after lets the device apply relay delays a second time.
//   - Delivering decoded packets (the device's admin replies) or frames heard before Ready into the router.
//   - Ignoring a full device queue, or not re-handshaking after the link drops or the device reboots.
//   - Not re-pushing when this node's LoRa config changes, which leaves the device on the old settings.
//   - Gating on this node's own airtime log alone: it never sees the device's failed receptions, so it reads a
//     busy channel as quieter than a local radio would, and it charges frames the device refused.

#include "MeshTypes.h" // BEFORE TestUtil.h
#include "TestUtil.h"
#include <unity.h>

#include "platform/portduino/TransparentRadio.h"

#if HAS_TRANSPARENT_RADIO

#include "UptimeClock.h"
#include "airtime.h"
#include "mesh/Channels.h"
#include "mesh/MeshRadio.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "mesh/RadioPathService.h"
#include "mesh/Router.h"
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
#include "modules/MeshBeaconModule.h"
#endif
#include "support/MockMeshService.h"
#include <algorithm>
#include <cstring>
#include <deque>
#include <pb_decode.h>
#include <pb_encode.h>
#include <string>
#include <vector>

static constexpr NodeNum DEVICE_NODE = 0x0D0D0D0D;
static constexpr NodeNum LOCAL_NODE = 0x0A0A0A0A;
static constexpr NodeNum REMOTE_NODE = 0x0B0B0B0B;
static constexpr uint32_t CLOCK_BASE_MS = 100000;
static constexpr char PRIMARY_CHANNEL_NAME[] = "xparent";
// Stored whole, or the radio hashes the truncated name and the slot assertion compares against the wrong one.
static_assert(sizeof(PRIMARY_CHANNEL_NAME) <= sizeof(meshtastic_ChannelSettings::name), "channel name must fit");

/// The serial/TCP connection, in memory: what the radio wrote, and what the "device" will send back.
class FakeLink : public TransparentLink
{
  public:
    bool open() override
    {
        opens++;
        isOpenFlag = openOk;
        return openOk;
    }
    void close() override { isOpenFlag = false; }
    bool isOpen() const override { return isOpenFlag; }
    int read(uint8_t *buf, size_t len) override
    {
        if (!isOpenFlag || readFails)
            return -1;
        size_t n = 0;
        while (n < len && !incoming.empty()) {
            buf[n++] = incoming.front();
            incoming.pop_front();
        }
        return (int)n;
    }
    bool write(const uint8_t *buf, size_t len) override
    {
        if (!isOpenFlag)
            return false;
        written.insert(written.end(), buf, buf + len);
        return true;
    }
    const std::string &describe() const override { return name; }
    bool isSerial() const override { return serial; }

    bool openOk = true;
    bool serial = true;
    bool isOpenFlag = false;
    bool readFails = false;
    int opens = 0;
    std::deque<uint8_t> incoming;
    std::vector<uint8_t> written;
    std::string name = "fake-link";
};

/// Captures what the radio hands to the router instead of routing it.
class CaptureRouter : public Router
{
  public:
    void enqueueReceivedMessage(meshtastic_MeshPacket *p) override
    {
        received.push_back(*p);
        receivedPaths.push_back(radioPathService.rxContextFor(p).path);
        packetPool.release(p);
    }
    std::vector<meshtastic_MeshPacket> received;
    std::vector<PathRef> receivedPaths; // the path each arrived on, invalid if unknown
};

class TestRadio : public TransparentRadio
{
  public:
    using TransparentRadio::runOnce;
    using TransparentRadio::TransparentRadio;
};

static FakeLink *fakeLink = nullptr;
static TestRadio *radio = nullptr;
static CaptureRouter *captureRouter = nullptr;
/// Keeps the last client notification's type and text; the shared mock only counts them.
class NotifyingService : public MockMeshService
{
  public:
    void sendClientNotification(meshtastic_ClientNotification *n) override
    {
        lastType = n->type;
        lastMessage = n->message;
        MockMeshService::sendClientNotification(n);
    }
    meshtastic_ClientNotification_NotificationType lastType = meshtastic_ClientNotification_NotificationType_UNSET;
    std::string lastMessage;
};

static NotifyingService *mockService = nullptr;
static AirTime *testAirTime = nullptr;

// ---------------------------------------------------------------------------
// Wire helpers
// ---------------------------------------------------------------------------

/// The device-stats polls takeToRadio() set aside, in order, so the tests that count frames see only the rest.
static std::vector<meshtastic_ToRadio> statsPolls;

static bool isStatsPoll(const meshtastic_ToRadio &tr)
{
    return tr.which_payload_variant == meshtastic_ToRadio_packet_tag &&
           tr.packet.which_payload_variant == meshtastic_MeshPacket_decoded_tag &&
           tr.packet.decoded.portnum == meshtastic_PortNum_TELEMETRY_APP && tr.packet.to == DEVICE_NODE &&
           tr.packet.decoded.want_response;
}

/// Every ToRadio the radio wrote since the last call, in order, except stats polls (see statsPolls). Wake bytes and
/// other non-frame bytes are skipped.
static std::vector<meshtastic_ToRadio> takeToRadio()
{
    std::vector<meshtastic_ToRadio> out;
    const std::vector<uint8_t> &w = fakeLink->written;
    size_t i = 0;
    while (i + 4 <= w.size()) {
        if (w[i] != 0x94 || w[i + 1] != 0xc3) {
            i++;
            continue;
        }
        const size_t len = (w[i + 2] << 8) | w[i + 3];
        TEST_ASSERT_TRUE_MESSAGE(i + 4 + len <= w.size(), "truncated frame on the link");
        meshtastic_ToRadio tr = meshtastic_ToRadio_init_zero;
        TEST_ASSERT_TRUE(pb_decode_from_bytes(w.data() + i + 4, len, &meshtastic_ToRadio_msg, &tr));
        (isStatsPoll(tr) ? statsPolls : out).push_back(tr);
        i += 4 + len;
    }
    fakeLink->written.clear();
    return out;
}

/// One FromRadio as the device frames it on the link.
static std::vector<uint8_t> frameBytes(const meshtastic_FromRadio &fr)
{
    uint8_t buf[MAX_TO_FROM_RADIO_SIZE];
    const size_t len = pb_encode_to_bytes(buf, sizeof(buf), &meshtastic_FromRadio_msg, &fr);
    TEST_ASSERT_GREATER_THAN(0, len);
    std::vector<uint8_t> out = {0x94, 0xc3, (uint8_t)((len >> 8) & 0xff), (uint8_t)(len & 0xff)};
    out.insert(out.end(), buf, buf + len);
    return out;
}

/// Queue one framed FromRadio for the radio to read on its next runOnce().
static void deviceSends(const meshtastic_FromRadio &fr)
{
    const std::vector<uint8_t> f = frameBytes(fr);
    fakeLink->incoming.insert(fakeLink->incoming.end(), f.begin(), f.end());
}

static void deviceSendsLora(const meshtastic_Config_LoRaConfig &lora)
{
    meshtastic_FromRadio fr = meshtastic_FromRadio_init_zero;
    fr.which_payload_variant = meshtastic_FromRadio_config_tag;
    fr.config.which_payload_variant = meshtastic_Config_lora_tag;
    fr.config.payload_variant.lora = lora;
    deviceSends(fr);
}

/// The device's answer to want_config: its node number and reboot count, its LoRa config, then config_complete_id.
static void deviceSendsConfigDump(const meshtastic_Config_LoRaConfig &lora, const char *firmwareVersion = "2.8.3.abcdef0",
                                  uint32_t rebootCount = 0, NodeNum nodeNum = DEVICE_NODE)
{
    meshtastic_FromRadio fr = meshtastic_FromRadio_init_zero;
    fr.which_payload_variant = meshtastic_FromRadio_my_info_tag;
    fr.my_info.my_node_num = nodeNum;
    fr.my_info.reboot_count = rebootCount;
    deviceSends(fr);
    fr = meshtastic_FromRadio_init_zero;
    fr.which_payload_variant = meshtastic_FromRadio_metadata_tag;
    strncpy(fr.metadata.firmware_version, firmwareVersion, sizeof(fr.metadata.firmware_version) - 1);
    deviceSends(fr);
    deviceSendsLora(lora);
    fr = meshtastic_FromRadio_init_zero;
    fr.which_payload_variant = meshtastic_FromRadio_config_complete_id_tag;
    fr.config_complete_id = SPECIAL_NONCE_ONLY_CONFIG;
    deviceSends(fr);
}

static void deviceSendsQueueFree(uint32_t freeSlots)
{
    meshtastic_FromRadio fr = meshtastic_FromRadio_init_zero;
    fr.which_payload_variant = meshtastic_FromRadio_queueStatus_tag;
    fr.queueStatus.free = freeSlots;
    fr.queueStatus.maxlen = 16;
    deviceSends(fr);
}

static meshtastic_AdminMessage adminIn(const meshtastic_ToRadio &tr)
{
    TEST_ASSERT_EQUAL(meshtastic_ToRadio_packet_tag, tr.which_payload_variant);
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_decoded_tag, tr.packet.which_payload_variant);
    TEST_ASSERT_EQUAL(meshtastic_PortNum_ADMIN_APP, tr.packet.decoded.portnum);
    TEST_ASSERT_EQUAL_HEX32_MESSAGE(DEVICE_NODE, tr.packet.to, "admin must go to the device's own node number");
    meshtastic_AdminMessage admin = meshtastic_AdminMessage_init_zero;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(tr.packet.decoded.payload.bytes, tr.packet.decoded.payload.size,
                                          &meshtastic_AdminMessage_msg, &admin));
    return admin;
}

/// The LoRa config the radio should leave the device on: ours, transparent, pinned to our slot.
static meshtastic_Config_LoRaConfig expectedDeviceLora()
{
    meshtastic_Config_LoRaConfig lora = config.lora;
    lora.transparent_mode = true;
    lora.channel_num = radio->getChannelNum() + 1;
    lora.coding_rate = clampCodingRate(lora.coding_rate); // as the device's AdminModule stores it
    lora.spread_factor = clampSpreadFactor(lora.spread_factor);
    return lora;
}

/// The device's answer to the read-back (get_config_request) the radio sent as `request`.
static void deviceAnswersReadBack(const meshtastic_ToRadio &request, const meshtastic_Config_LoRaConfig &lora)
{
    meshtastic_FromRadio reply = meshtastic_FromRadio_init_zero;
    reply.which_payload_variant = meshtastic_FromRadio_packet_tag;
    reply.packet.from = DEVICE_NODE;
    reply.packet.to = DEVICE_NODE;
    reply.packet.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    reply.packet.decoded.portnum = meshtastic_PortNum_ADMIN_APP;
    reply.packet.decoded.request_id = request.packet.id;
    meshtastic_AdminMessage readBack = meshtastic_AdminMessage_init_zero;
    readBack.which_payload_variant = meshtastic_AdminMessage_get_config_response_tag;
    readBack.get_config_response.which_payload_variant = meshtastic_Config_lora_tag;
    readBack.get_config_response.payload_variant.lora = lora;
    reply.packet.decoded.payload.size = pb_encode_to_bytes(
        reply.packet.decoded.payload.bytes, sizeof(reply.packet.decoded.payload.bytes), &meshtastic_AdminMessage_msg, &readBack);
    deviceSends(reply);
}

/// Run the handshake against a device already in the state we want, so no config is pushed.
static void bringReady()
{
    radio->runOnce();
    takeToRadio();
    deviceSendsConfigDump(expectedDeviceLora());
    radio->runOnce();
    TEST_ASSERT_EQUAL_MESSAGE((int)TransparentRadio::State::Ready, (int)radio->getState(), "handshake did not reach Ready");
    TEST_ASSERT_EQUAL_MESSAGE(0, takeToRadio().size(), "a device already set up needs no admin traffic");
}

/// An encrypted frame as Router::send() hands it to the interface, due tx_after ms from now.
static meshtastic_MeshPacket *makeOutgoing(PacketId id, uint32_t dueInMs)
{
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    p->from = LOCAL_NODE;
    p->to = REMOTE_NODE;
    p->id = id;
    p->channel = 0x42;
    p->hop_limit = 3;
    p->hop_start = 5;
    p->want_ack = true;
    p->via_mqtt = true;
    p->next_hop = 0x0b;
    p->relay_node = 0x0a;
    p->priority = meshtastic_MeshPacket_Priority_RELIABLE;
    p->rx_snr = 7.5f; // a relayed frame carries the SNR it was heard at
    p->rx_rssi = -90;
    p->has_rx_rssi = true;
    p->rx_time = 1234;
    p->has_rx_time = true;
    p->tx_after = Time::getMillis() + dueInMs;
    p->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p->encrypted.size = 24;
    for (pb_size_t i = 0; i < p->encrypted.size; i++)
        p->encrypted.bytes[i] = (uint8_t)(0xA0 + i);
    return p;
}

// ---------------------------------------------------------------------------
// Fixture
// ---------------------------------------------------------------------------

void setUp(void)
{
    Time::setTestMillis(CLOCK_BASE_MS);
    radioPathService.reset();
    statsPolls.clear();
    config = meshtastic_LocalConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.tx_enabled = true;
    config.lora.hop_limit = 3;
    initRegion();
    channels.initDefaults();
    strncpy(channelFile.channels[0].settings.name, PRIMARY_CHANNEL_NAME, sizeof(channelFile.channels[0].settings.name) - 1);
    channels.onConfigChanged();

    service = mockService = new NotifyingService();
    router = captureRouter = new CaptureRouter();
    airTime = testAirTime = new AirTime();

    auto owned = std::unique_ptr<FakeLink>(new FakeLink());
    fakeLink = owned.get();
    radio = new TestRadio(std::move(owned));
    TEST_ASSERT_TRUE(radio->init());
}

void tearDown(void)
{
    delete radio;
    radio = nullptr;
    fakeLink = nullptr;
    router = nullptr;
    delete captureRouter;
    captureRouter = nullptr;
    service = nullptr;
    delete mockService;
    mockService = nullptr;
    airTime = nullptr;
    delete testAirTime;
    testAirTime = nullptr;
    Time::useRealClock();
}

// ---------------------------------------------------------------------------
// Handshake
// ---------------------------------------------------------------------------

// A device that is still a normal node is switched over: want_config (config only), then set_config with
// our LoRa settings plus transparent_mode, then a read-back. Only the read-back confirming transparent_mode
// makes the radio Ready.
void test_handshake_pushes_our_lora_config_with_transparent_mode(void)
{
    radio->runOnce();
    TEST_ASSERT_EQUAL(1, fakeLink->opens);
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_ToRadio_want_config_id_tag, sent[0].which_payload_variant);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(SPECIAL_NONCE_ONLY_CONFIG, sent[0].want_config_id, "only the config, not the node DB");

    meshtastic_Config_LoRaConfig deviceNow = meshtastic_Config_LoRaConfig_init_zero;
    deviceNow.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    deviceNow.use_preset = true;
    deviceNow.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST;
    deviceNow.frequency_offset = 0.015f;
    deviceNow.sx126x_rx_boosted_gain = true;
    deviceSendsConfigDump(deviceNow);
    radio->runOnce();

    sent = takeToRadio();
    TEST_ASSERT_EQUAL(2, sent.size());
    const meshtastic_AdminMessage set = adminIn(sent[0]);
    TEST_ASSERT_EQUAL(meshtastic_AdminMessage_set_config_tag, set.which_payload_variant);
    TEST_ASSERT_EQUAL(meshtastic_Config_lora_tag, set.set_config.which_payload_variant);
    const meshtastic_Config_LoRaConfig &pushed = set.set_config.payload_variant.lora;
    TEST_ASSERT_TRUE(pushed.transparent_mode);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, pushed.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, pushed.modem_preset);
    meshtastic_Config_LoRaConfig unpinned = config.lora;
    unpinned.channel_num = 0;
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(RadioInterface::resolveFrequencySlot(unpinned, PRIMARY_CHANNEL_NAME), pushed.channel_num,
                                     "the device must use the slot our primary channel name hashes to");
    TEST_ASSERT_EQUAL_FLOAT_MESSAGE(0.015f, pushed.frequency_offset, "the device keeps its own crystal calibration");
    TEST_ASSERT_TRUE_MESSAGE(pushed.sx126x_rx_boosted_gain, "the device keeps its own front-end setting");

    const meshtastic_AdminMessage get = adminIn(sent[1]);
    TEST_ASSERT_EQUAL(meshtastic_AdminMessage_get_config_request_tag, get.which_payload_variant);
    TEST_ASSERT_EQUAL(meshtastic_AdminMessage_ConfigType_LORA_CONFIG, get.get_config_request);
    TEST_ASSERT_TRUE(sent[1].packet.decoded.want_response);
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Pushing, (int)radio->getState());

    deviceAnswersReadBack(sent[1], pushed);
    radio->runOnce();

    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Ready, (int)radio->getState());
    TEST_ASSERT_EQUAL_MESSAGE(0, captureRouter->received.size(), "the admin reply is not a LoRa frame");
}

// A device already transparent with our settings needs no set_config: reconnects must not rewrite its flash.
void test_device_already_set_up_goes_ready_without_pushing(void)
{
    bringReady();
}

// Firmware that predates transparent_mode drops the unknown field: it takes our radio settings, but the
// read-back comes back without transparent_mode. The radio must refuse that device rather than hand frames
// to a node that will route them itself.
void test_firmware_without_transparent_mode_is_refused(void)
{
    radio->runOnce();
    takeToRadio();
    deviceSendsConfigDump(meshtastic_Config_LoRaConfig_init_zero);
    radio->runOnce();
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(2, sent.size());

    meshtastic_Config_LoRaConfig tookItAll = adminIn(sent[0]).set_config.payload_variant.lora;
    tookItAll.transparent_mode = false;
    deviceAnswersReadBack(sent[1], tookItAll);
    radio->runOnce();

    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Unsupported, (int)radio->getState());
    TEST_ASSERT_FALSE(fakeLink->isOpen());
    Time::advanceTestMillis(60000);
    radio->runOnce();
    TEST_ASSERT_EQUAL_MESSAGE(1, fakeLink->opens, "an unsupported device is not retried");
}

// A release the device reports as older than transparent mode is refused before anything is written to it:
// old firmware would apply and save our region and preset, and only then fail the read-back.
void test_old_firmware_version_is_refused_before_any_write(void)
{
    radio->runOnce();
    takeToRadio();
    deviceSendsConfigDump(meshtastic_Config_LoRaConfig_init_zero, "2.7.15.1234abc");
    radio->runOnce();

    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Unsupported, (int)radio->getState());
    TEST_ASSERT_EQUAL_MESSAGE(0, takeToRadio().size(), "no set_config may reach old firmware");
}

// A device that rejects a LoRa config restores its old one whole, so transparent_mode reads back false
// there too. That is not old firmware: the radio waits and retries, and retries at once when this node's
// config changes, instead of writing the device off until restart.
void test_device_refusing_our_settings_is_retried_not_written_off(void)
{
    radio->runOnce();
    takeToRadio();
    meshtastic_Config_LoRaConfig deviceNow = meshtastic_Config_LoRaConfig_init_zero;
    deviceNow.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    deviceNow.use_preset = true;
    deviceSendsConfigDump(deviceNow);
    radio->runOnce();
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(2, sent.size());

    deviceAnswersReadBack(sent[1], deviceNow); // kept its own settings
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Refused, (int)radio->getState());
    TEST_ASSERT_TRUE_MESSAGE(fakeLink->isOpen(), "a refusal is not a reason to drop the link");

    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    TEST_ASSERT_TRUE(radio->reconfigure());
    sent = takeToRadio();
    TEST_ASSERT_EQUAL_MESSAGE(2, sent.size(), "a config change retries straight away");
    TEST_ASSERT_EQUAL(meshtastic_AdminMessage_set_config_tag, adminIn(sent[0]).which_payload_variant);
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Pushing, (int)radio->getState());
}

// The timed retry from Refused, without a config change to prompt it: after REFUSED_RETRY_MS (5 min) the
// radio asks for the config again, and not before. If the device has since been set up the way we want it
// (its owner changed it by hand), that retry reaches Ready; a retry that re-entered Configuring but could never
// leave it would strand the radio until a restart.
void test_refused_device_is_retried_after_the_backoff(void)
{
    radio->runOnce();
    takeToRadio();
    meshtastic_Config_LoRaConfig deviceNow = meshtastic_Config_LoRaConfig_init_zero;
    deviceNow.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    deviceNow.use_preset = true;
    deviceSendsConfigDump(deviceNow);
    radio->runOnce();
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(2, sent.size());
    deviceAnswersReadBack(sent[1], deviceNow);
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Refused, (int)radio->getState());

    Time::advanceTestMillis(4 * 60 * 1000);
    radio->runOnce();
    TEST_ASSERT_EQUAL_MESSAGE((int)TransparentRadio::State::Refused, (int)radio->getState(), "no retry inside the backoff");

    Time::advanceTestMillis(60 * 1000);
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Configuring, (int)radio->getState());
    bool askedAgain = false;
    for (const meshtastic_ToRadio &tr : takeToRadio()) // a heartbeat can share this pass
        askedAgain |= tr.which_payload_variant == meshtastic_ToRadio_want_config_id_tag;
    TEST_ASSERT_TRUE(askedAgain);

    deviceSendsConfigDump(expectedDeviceLora());
    radio->runOnce();
    TEST_ASSERT_EQUAL_MESSAGE((int)TransparentRadio::State::Ready, (int)radio->getState(), "the retry reaches Ready");
}

// ---------------------------------------------------------------------------
// LORA_24 (2.4 GHz)
// ---------------------------------------------------------------------------

/// The get_config read-back among `sent`; a heartbeat can share the pass, so don't assume its position.
static meshtastic_ToRadio readBackIn(const std::vector<meshtastic_ToRadio> &sent)
{
    for (const meshtastic_ToRadio &tr : sent)
        if (tr.which_payload_variant == meshtastic_ToRadio_packet_tag &&
            adminIn(tr).which_payload_variant == meshtastic_AdminMessage_get_config_request_tag)
            return tr;
    TEST_FAIL_MESSAGE("no read-back request was sent");
    return meshtastic_ToRadio_init_zero;
}

/// Put this node on LORA_24 and run the handshake against a device on `deviceNow` up to the read-back.
/// Returns the LoRa config pushed; `readBack` is the request the device answers next.
static meshtastic_Config_LoRaConfig pushLora24(const meshtastic_Config_LoRaConfig &deviceNow, meshtastic_ToRadio &readBack)
{
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_LORA_24;
    initRegion();
    TEST_ASSERT_TRUE(radio->reconfigure()); // still Disconnected: this only re-derives the modem settings
    radio->runOnce();
    takeToRadio();
    deviceSendsConfigDump(deviceNow);
    radio->runOnce();
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(2, sent.size());
    readBack = readBackIn(sent);
    return adminIn(sent[0]).set_config.payload_variant.lora;
}

// meshtasticd can't see the device's chip, so it lets the device decide. wideLora() reports 2.4 GHz, which is
// what AdminModule's LORA_24 gate asks the router's interface (refusing LORA_24 on meshtasticd outright when it
// said no). LORA_24 then goes to the device unchanged, and a device with a 2.4 GHz chip goes Ready, unreported.
void test_lora_24_is_pushed_and_a_device_that_takes_it_goes_ready(void)
{
    TEST_ASSERT_TRUE_MESSAGE(radio->wideLora(), "AdminModule refuses LORA_24 unless the interface reports 2.4 GHz");
    meshtastic_Config_LoRaConfig deviceNow = meshtastic_Config_LoRaConfig_init_zero;
    deviceNow.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    deviceNow.use_preset = true;
    meshtastic_ToRadio readBack = meshtastic_ToRadio_init_zero;
    const meshtastic_Config_LoRaConfig pushed = pushLora24(deviceNow, readBack);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_LORA_24, pushed.region);
    const uint32_t notifiedBefore = mockService->notificationCount;

    deviceAnswersReadBack(readBack, pushed);
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Ready, (int)radio->getState());
    TEST_ASSERT_EQUAL_MESSAGE(notifiedBefore, mockService->notificationCount, "nothing to tell the client");
}

// A device without a 2.4 GHz chip keeps its own region, so nothing is on air: that has to reach the client, not
// only the log. It is told once, as LORA_REGION_UNSUPPORTED_BY_RADIO naming the region. The timed retries that
// follow stay quiet (one notification every 5 minutes would bury the app), and a config change re-arms it.
void test_a_device_that_refuses_lora_24_is_reported_to_the_client_once(void)
{
    meshtastic_Config_LoRaConfig deviceNow = meshtastic_Config_LoRaConfig_init_zero;
    deviceNow.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    deviceNow.use_preset = true;
    meshtastic_ToRadio readBack = meshtastic_ToRadio_init_zero;
    pushLora24(deviceNow, readBack);
    const uint32_t notifiedBefore = mockService->notificationCount;

    deviceAnswersReadBack(readBack, deviceNow); // kept US
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Refused, (int)radio->getState());
    TEST_ASSERT_EQUAL(notifiedBefore + 1, mockService->notificationCount);
    TEST_ASSERT_EQUAL(meshtastic_ClientNotification_NotificationType_LORA_REGION_UNSUPPORTED_BY_RADIO, mockService->lastType);
    TEST_ASSERT_TRUE_MESSAGE(mockService->lastMessage.find("LORA_24") != std::string::npos, "the message names the region");

    Time::advanceTestMillis(5 * 60 * 1000); // the timed retry, refused the same way
    radio->runOnce();
    takeToRadio();
    deviceSendsConfigDump(deviceNow);
    radio->runOnce();
    deviceAnswersReadBack(readBackIn(takeToRadio()), deviceNow);
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Refused, (int)radio->getState());
    TEST_ASSERT_EQUAL_MESSAGE(notifiedBefore + 1, mockService->notificationCount, "a timed retry is not news");

    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST; // a new config, refused again
    TEST_ASSERT_TRUE(radio->reconfigure());
    deviceAnswersReadBack(readBackIn(takeToRadio()), deviceNow);
    radio->runOnce();
    TEST_ASSERT_EQUAL_MESSAGE(notifiedBefore + 2, mockService->notificationCount, "a config change is reported afresh");
}

// A device with lockdown on drops an unauthenticated client's admin traffic and mesh packets alike. The radio
// says so and backs off, instead of pushing into silence and timing out every 15 s.
void test_locked_device_is_reported_not_pushed_to(void)
{
    radio->runOnce();
    takeToRadio();
    meshtastic_FromRadio locked = meshtastic_FromRadio_init_zero;
    locked.which_payload_variant = meshtastic_FromRadio_lockdown_status_tag;
    locked.lockdown_status.state = meshtastic_LockdownStatus_State_LOCKED;
    deviceSends(locked);
    deviceSendsConfigDump(meshtastic_Config_LoRaConfig_init_zero);
    radio->runOnce();

    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Refused, (int)radio->getState());
    TEST_ASSERT_EQUAL_MESSAGE(0, takeToRadio().size(), "nothing is pushed to a locked device");
}

// Without the device's own LoRa config the radio can't keep the device's calibration fields, so it pushes
// nothing and lets the handshake timeout ask again.
void test_no_lora_config_from_the_device_means_no_push(void)
{
    radio->runOnce();
    takeToRadio();
    meshtastic_FromRadio fr = meshtastic_FromRadio_init_zero;
    fr.which_payload_variant = meshtastic_FromRadio_my_info_tag;
    fr.my_info.my_node_num = DEVICE_NODE;
    deviceSends(fr);
    fr = meshtastic_FromRadio_init_zero;
    fr.which_payload_variant = meshtastic_FromRadio_config_complete_id_tag;
    fr.config_complete_id = SPECIAL_NONCE_ONLY_CONFIG;
    deviceSends(fr);
    radio->runOnce();

    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Configuring, (int)radio->getState());
    TEST_ASSERT_EQUAL(0, takeToRadio().size());

    Time::advanceTestMillis(15000);
    radio->runOnce();
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_ToRadio_want_config_id_tag, sent[0].which_payload_variant,
                              "the handshake timeout asks again");
}

// With no region set here, pushing would set the device's region to UNSET (and turn its TX off) and persist
// that. Nothing is pushed until this node has a region; setting one pushes at once.
void test_no_region_here_leaves_the_device_alone_until_one_is_set(void)
{
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    initRegion();
    TEST_ASSERT_TRUE(radio->reconfigure());
    radio->runOnce();
    takeToRadio();
    meshtastic_Config_LoRaConfig deviceNow = meshtastic_Config_LoRaConfig_init_zero;
    deviceNow.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    deviceSendsConfigDump(deviceNow);
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::WaitingForRegion, (int)radio->getState());
    TEST_ASSERT_EQUAL_MESSAGE(0, takeToRadio().size(), "no admin traffic without a region");

    Time::advanceTestMillis(60000);
    radio->runOnce();
    TEST_ASSERT_EQUAL_MESSAGE((int)TransparentRadio::State::WaitingForRegion, (int)radio->getState(),
                              "waiting for a region is not a stuck handshake");

    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();
    TEST_ASSERT_TRUE(radio->reconfigure());
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(2, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, adminIn(sent[0]).set_config.payload_variant.lora.region);
}

// ---------------------------------------------------------------------------
// TX
// ---------------------------------------------------------------------------

// The frame waits out its delay here, then goes to the device with the header fields and ciphertext only.
void test_frame_goes_out_at_its_due_time_with_header_and_ciphertext_only(void)
{
    bringReady();
    meshtastic_MeshPacket *p = makeOutgoing(0x5000, 3000);
    const meshtastic_MeshPacket original = *p;
    TEST_ASSERT_EQUAL(ERRNO_OK, radio->send(p));

    Time::advanceTestMillis(2999);
    radio->runOnce();
    TEST_ASSERT_EQUAL_MESSAGE(0, takeToRadio().size(), "nothing goes to the device before the frame is due");

    Time::advanceTestMillis(1);
    radio->runOnce();
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_ToRadio_packet_tag, sent[0].which_payload_variant);
    const meshtastic_MeshPacket &out = sent[0].packet;
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_encrypted_tag, out.which_payload_variant);
    TEST_ASSERT_EQUAL_HEX32(original.from, out.from);
    TEST_ASSERT_EQUAL_HEX32(original.to, out.to);
    TEST_ASSERT_EQUAL_HEX32(original.id, out.id);
    TEST_ASSERT_EQUAL_HEX8(original.channel, out.channel);
    TEST_ASSERT_EQUAL_UINT8(original.hop_limit, out.hop_limit);
    TEST_ASSERT_EQUAL_UINT8(original.hop_start, out.hop_start);
    TEST_ASSERT_TRUE(out.want_ack);
    TEST_ASSERT_TRUE(out.via_mqtt);
    TEST_ASSERT_EQUAL_HEX8(original.next_hop, out.next_hop);
    TEST_ASSERT_EQUAL_HEX8(original.relay_node, out.relay_node);
    TEST_ASSERT_EQUAL_UINT32(original.encrypted.size, out.encrypted.size);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(original.encrypted.bytes, out.encrypted.bytes, original.encrypted.size);
    TEST_ASSERT_EQUAL_MESSAGE(0, out.tx_after, "the device must not delay it again");
    TEST_ASSERT_EQUAL_FLOAT_MESSAGE(0.0f, out.rx_snr, "rx metadata would make the device weight a relay delay");
    TEST_ASSERT_FALSE(out.has_rx_rssi);
    TEST_ASSERT_FALSE(out.has_rx_time);
    TEST_ASSERT_EQUAL_UINT32(1, radio->txGood);
    TEST_ASSERT_GREATER_THAN_FLOAT(0.0f, testAirTime->utilizationTXPercent());
}

// Managed flooding cancels a relay when someone else relays first. That only works while the frame is
// still here, so a cancelled frame must never reach the device.
void test_cancelled_frame_never_reaches_the_device(void)
{
    bringReady();
    TEST_ASSERT_EQUAL(ERRNO_OK, radio->send(makeOutgoing(0x5001, 3000)));
    TEST_ASSERT_TRUE(radio->findInTxQueue(LOCAL_NODE, 0x5001));
    TEST_ASSERT_TRUE(radio->cancelSending(LOCAL_NODE, 0x5001));

    Time::advanceTestMillis(10000);
    radio->runOnce();
    TEST_ASSERT_EQUAL(0, takeToRadio().size());
}

// An overheard reply from the original's recipient cancels our queued relay through cancelSendingTo().
// Without its own override the RadioInterface default returns false and the relay still goes out; a reply
// naming a different recipient must leave the frame queued.
void test_cancel_sending_to_cancels_only_a_frame_addressed_to_that_node(void)
{
    bringReady();
    TEST_ASSERT_EQUAL(ERRNO_OK, radio->send(makeOutgoing(0x5002, 3000)));
    TEST_ASSERT_FALSE_MESSAGE(radio->cancelSendingTo(LOCAL_NODE, 0x5002, DEVICE_NODE),
                              "a frame addressed to another node stays queued");
    TEST_ASSERT_TRUE(radio->findInTxQueue(LOCAL_NODE, 0x5002));
    TEST_ASSERT_TRUE(radio->cancelSendingTo(LOCAL_NODE, 0x5002, REMOTE_NODE));
    TEST_ASSERT_FALSE(radio->findInTxQueue(LOCAL_NODE, 0x5002));

    Time::advanceTestMillis(10000);
    radio->runOnce();
    TEST_ASSERT_EQUAL(0, takeToRadio().size());
}

// The device answers each frame with its queue's free slots. At zero the radio holds its frames until a
// QueueStatus says there is room, instead of having the device drop them.
void test_full_device_queue_holds_frames_until_space_is_reported(void)
{
    bringReady();
    deviceSendsQueueFree(0);
    TEST_ASSERT_EQUAL(ERRNO_OK, radio->send(makeOutgoing(0x5002, 1000)));
    Time::advanceTestMillis(5000);
    radio->runOnce();
    TEST_ASSERT_EQUAL_MESSAGE(0, takeToRadio().size(), "held while the device queue is full");

    deviceSendsQueueFree(3);
    Time::advanceTestMillis(100);
    radio->runOnce(); // reads the QueueStatus, then forwards the held frame in the same pass
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL_HEX32(0x5002, sent[0].packet.id);
}

// ---------------------------------------------------------------------------
// RX
// ---------------------------------------------------------------------------

// Encrypted frames are LoRa traffic and go to the router as heard. Decoded packets are the device's own
// local traffic, and frames heard before Ready came from a device that may still be routing for itself.
void test_only_encrypted_frames_after_ready_reach_the_router(void)
{
    meshtastic_FromRadio heard = meshtastic_FromRadio_init_zero;
    heard.which_payload_variant = meshtastic_FromRadio_packet_tag;
    heard.packet.from = REMOTE_NODE;
    heard.packet.to = NODENUM_BROADCAST;
    heard.packet.id = 0x6000;
    heard.packet.channel = 0x42;
    heard.packet.hop_limit = 2;
    heard.packet.hop_start = 3;
    heard.packet.relay_node = 0x0b;
    heard.packet.rx_snr = 4.25f;
    heard.packet.rx_rssi = -101;
    heard.packet.has_rx_rssi = true;
    heard.packet.rx_time = 999;
    heard.packet.has_rx_time = true;
    heard.packet.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    heard.packet.encrypted.size = 20;
    memset(heard.packet.encrypted.bytes, 0x5A, heard.packet.encrypted.size);

    radio->runOnce();
    takeToRadio();
    deviceSends(heard); // before the handshake completes
    radio->runOnce();
    TEST_ASSERT_EQUAL_MESSAGE(0, captureRouter->received.size(), "nothing is delivered before Ready");

    deviceSendsConfigDump(expectedDeviceLora());
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Ready, (int)radio->getState());

    deviceSends(heard);
    meshtastic_FromRadio local = meshtastic_FromRadio_init_zero;
    local.which_payload_variant = meshtastic_FromRadio_packet_tag;
    local.packet.from = DEVICE_NODE;
    local.packet.to = DEVICE_NODE;
    local.packet.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    local.packet.decoded.portnum = meshtastic_PortNum_TELEMETRY_APP;
    deviceSends(local);
    radio->runOnce();

    TEST_ASSERT_EQUAL(1, captureRouter->received.size());
    const meshtastic_MeshPacket &in = captureRouter->received[0];
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_encrypted_tag, in.which_payload_variant);
    TEST_ASSERT_EQUAL_HEX32(0x6000, in.id);
    TEST_ASSERT_EQUAL_HEX32(REMOTE_NODE, in.from);
    TEST_ASSERT_EQUAL_HEX8(0x42, in.channel);
    TEST_ASSERT_EQUAL_HEX8(0x0b, in.relay_node);
    TEST_ASSERT_EQUAL_FLOAT_MESSAGE(4.25f, in.rx_snr, "the device's SNR drives this node's relay delay");
    TEST_ASSERT_EQUAL_INT32(-101, in.rx_rssi);
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA, in.transport_mechanism);
    TEST_ASSERT_FALSE_MESSAGE(in.has_rx_time, "the router stamps this node's own arrival time");
    TEST_ASSERT_EQUAL_MESSAGE(0, memcmp(heard.packet.encrypted.bytes, in.encrypted.bytes, heard.packet.encrypted.size),
                              "ciphertext unchanged");
    TEST_ASSERT_EQUAL_UINT32(1, radio->rxGood);
}

// ---------------------------------------------------------------------------
// Device airtime figures
// ---------------------------------------------------------------------------

/// The device's telemetry as it reaches this node: a decoded TELEMETRY_APP packet from `from`.
static void deviceSendsTelemetry(const meshtastic_Telemetry &t, NodeNum from = DEVICE_NODE)
{
    meshtastic_FromRadio fr = meshtastic_FromRadio_init_zero;
    fr.which_payload_variant = meshtastic_FromRadio_packet_tag;
    fr.packet.from = from;
    fr.packet.to = DEVICE_NODE;
    fr.packet.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    fr.packet.decoded.portnum = meshtastic_PortNum_TELEMETRY_APP;
    fr.packet.decoded.payload.size = pb_encode_to_bytes(fr.packet.decoded.payload.bytes, sizeof(fr.packet.decoded.payload.bytes),
                                                        &meshtastic_Telemetry_msg, &t);
    deviceSends(fr);
}

static meshtastic_Telemetry localStats(float channelUtil, float txUtil)
{
    meshtastic_Telemetry t = meshtastic_Telemetry_init_zero;
    t.which_variant = meshtastic_Telemetry_local_stats_tag;
    t.variant.local_stats.channel_utilization = channelUtil;
    t.variant.local_stats.air_util_tx = txUtil;
    t.variant.local_stats.num_packets_rx = 120;
    t.variant.local_stats.num_packets_rx_bad = 17;
    return t;
}

// Once Ready, the radio asks the device for its local stats every minute: a decoded TELEMETRY_APP request to the
// device's own node number, wanting a reply. DeviceTelemetryModule answers a local_stats request with its LocalStats.
// Why: the device's unsolicited figures stop whenever its queue to us is busy, which is when they matter most.
void test_device_stats_are_polled_once_a_minute_once_ready(void)
{
    bringReady();
    Time::advanceTestMillis(60 * 1000 - 1);
    radio->runOnce();
    takeToRadio();
    TEST_ASSERT_EQUAL_MESSAGE(0, statsPolls.size(), "the first poll waits a full interval after Ready");

    Time::advanceTestMillis(1);
    radio->runOnce();
    takeToRadio();
    TEST_ASSERT_EQUAL(1, statsPolls.size());
    const meshtastic_ToRadio &poll = statsPolls[0];
    TEST_ASSERT_EQUAL_HEX32_MESSAGE(DEVICE_NODE, poll.packet.to, "the request goes to the device itself");
    TEST_ASSERT_TRUE(poll.packet.decoded.want_response);
    meshtastic_Telemetry request = meshtastic_Telemetry_init_zero;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(poll.packet.decoded.payload.bytes, poll.packet.decoded.payload.size,
                                          &meshtastic_Telemetry_msg, &request));
    TEST_ASSERT_EQUAL(meshtastic_Telemetry_local_stats_tag, request.which_variant);

    // The config check that went out at the same minute is answered, or the radio leaves Ready and stops polling.
    deviceSendsConfigDump(expectedDeviceLora());
    radio->runOnce();
    takeToRadio();
    Time::advanceTestMillis(60 * 1000);
    radio->runOnce();
    takeToRadio();
    TEST_ASSERT_EQUAL(2, statsPolls.size());
}

// The device's LocalStats replace this node's channel and TX utilisation, so the gates see failed receptions and
// only frames that went on air. The telemetry never reaches the router, and stops counting once it is stale.
void test_device_local_stats_replace_our_airtime_readings(void)
{
    bringReady();
    deviceSendsTelemetry(localStats(37.5f, 4.25f));
    radio->runOnce();

    TEST_ASSERT_EQUAL_FLOAT(37.5f, testAirTime->channelUtilizationPercent());
    TEST_ASSERT_EQUAL_FLOAT(4.25f, testAirTime->utilizationTXPercent());
    TEST_ASSERT_FALSE_MESSAGE(testAirTime->isTxAllowedChannelUtil(true), "37.5% is over the polite limit");
    TEST_ASSERT_EQUAL_MESSAGE(0, captureRouter->received.size(), "the device's telemetry is not mesh traffic");

    Time::advanceTestMillis(AirTime::RADIO_REPORT_MAX_AGE_SECS * 1000);
    TEST_ASSERT_EQUAL_FLOAT_MESSAGE(37.5f, testAirTime->channelUtilizationPercent(), "still fresh at the limit");
    Time::advanceTestMillis(1000);
    TEST_ASSERT_EQUAL_FLOAT_MESSAGE(0.0f, testAirTime->channelUtilizationPercent(), "stale: back to our own log");
    TEST_ASSERT_EQUAL_FLOAT(0.0f, testAirTime->utilizationTXPercent());
}

// The unsolicited DeviceMetrics count too, but only with both percentages present.
void test_device_metrics_count_only_with_both_percentages(void)
{
    bringReady();
    meshtastic_Telemetry t = meshtastic_Telemetry_init_zero;
    t.which_variant = meshtastic_Telemetry_device_metrics_tag;
    t.variant.device_metrics.has_channel_utilization = true;
    t.variant.device_metrics.channel_utilization = 12.0f;
    deviceSendsTelemetry(t);
    radio->runOnce();
    TEST_ASSERT_EQUAL_FLOAT(0.0f, testAirTime->channelUtilizationPercent());

    t.variant.device_metrics.has_air_util_tx = true;
    t.variant.device_metrics.air_util_tx = 1.5f;
    deviceSendsTelemetry(t);
    radio->runOnce();
    TEST_ASSERT_EQUAL_FLOAT(12.0f, testAirTime->channelUtilizationPercent());
    TEST_ASSERT_EQUAL_FLOAT(1.5f, testAirTime->utilizationTXPercent());
}

// The device's figures go when it does: a link loss (also a reboot or a swap, which restart the handshake)
// puts this node back on its own log at once rather than for the rest of the report's lifetime.
void test_leaving_ready_drops_the_device_figures(void)
{
    bringReady();
    deviceSendsTelemetry(localStats(37.5f, 4.25f));
    radio->runOnce();
    TEST_ASSERT_EQUAL_FLOAT(37.5f, testAirTime->channelUtilizationPercent());

    fakeLink->readFails = true;
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Disconnected, (int)radio->getState());
    TEST_ASSERT_EQUAL_FLOAT(0.0f, testAirTime->channelUtilizationPercent());
    TEST_ASSERT_EQUAL_FLOAT(0.0f, testAirTime->utilizationTXPercent());
}

// Before Ready the device may still be a normal node, and transparent mode is unconfirmed: its telemetry
// is not yet a measurement of the air this node uses.
void test_telemetry_before_ready_is_ignored(void)
{
    radio->runOnce();
    takeToRadio();
    meshtastic_FromRadio fr = meshtastic_FromRadio_init_zero;
    fr.which_payload_variant = meshtastic_FromRadio_my_info_tag;
    fr.my_info.my_node_num = DEVICE_NODE; // the device's number is known, the handshake is not done
    deviceSends(fr);
    deviceSendsTelemetry(localStats(50.0f, 9.0f));
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Configuring, (int)radio->getState());
    TEST_ASSERT_EQUAL_FLOAT(0.0f, testAirTime->channelUtilizationPercent());
}

// Telemetry from any node but the device is not the device's measurement and changes nothing.
void test_telemetry_from_another_node_is_ignored(void)
{
    bringReady();
    deviceSendsTelemetry(localStats(50.0f, 9.0f), REMOTE_NODE);
    radio->runOnce();
    TEST_ASSERT_EQUAL_FLOAT(0.0f, testAirTime->channelUtilizationPercent());
    TEST_ASSERT_EQUAL_FLOAT(0.0f, testAirTime->utilizationTXPercent());
}

// ---------------------------------------------------------------------------
// Link and lifecycle
// ---------------------------------------------------------------------------

// A dropped link makes the radio "off": due frames are dropped, not held. It reconnects on its own and
// redoes the handshake, since the device may have rebooted or been swapped.
void test_link_loss_drops_due_frames_then_reconnects_and_handshakes_again(void)
{
    bringReady();
    TEST_ASSERT_EQUAL(ERRNO_OK, radio->send(makeOutgoing(0x5003, 2000)));
    fakeLink->readFails = true;
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Disconnected, (int)radio->getState());

    fakeLink->readFails = false;
    Time::advanceTestMillis(2000);
    radio->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, radio->txDrop);
    TEST_ASSERT_EQUAL_MESSAGE(1, fakeLink->opens, "reconnect waits out its interval");

    Time::advanceTestMillis(5000);
    radio->runOnce();
    TEST_ASSERT_EQUAL(2, fakeLink->opens);
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_ToRadio_want_config_id_tag, sent[0].which_payload_variant);
}

// A device that reboots says so; its settings persisted, but the radio re-checks them before trusting it.
void test_device_reboot_restarts_the_handshake(void)
{
    bringReady();
    meshtastic_FromRadio rebooted = meshtastic_FromRadio_init_zero;
    rebooted.which_payload_variant = meshtastic_FromRadio_rebooted_tag;
    rebooted.rebooted = true;
    deviceSends(rebooted);
    radio->runOnce();

    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Configuring, (int)radio->getState());
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_ToRadio_want_config_id_tag, sent[0].which_payload_variant);
}

// A device whose USB-UART bridge stays enumerated through a reset may never get its `rebooted` frame to us, but it
// prints its boot log, which an API client never otherwise sees. After a quiet spell the radio handshakes again.
static void deviceSendsRebooted()
{
    meshtastic_FromRadio rebooted = meshtastic_FromRadio_init_zero;
    rebooted.which_payload_variant = meshtastic_FromRadio_rebooted_tag;
    rebooted.rebooted = true;
    deviceSends(rebooted);
}

static void deviceSendsText(const char *text)
{
    fakeLink->incoming.insert(fakeLink->incoming.end(), text, text + strlen(text));
}

static constexpr char BOOT_LOG[] = "ESP-ROM:esp32s3-20210327\r\nrst:0x1 (POWERON),boot:0x8 (SPI_FAST_FLASH_BOOT)\r\n"
                                   "entry 0x403c98d4\r\n";

void test_boot_log_on_a_ready_link_restarts_the_handshake(void)
{
    bringReady();
    deviceSendsText(BOOT_LOG);
    radio->runOnce();
    TEST_ASSERT_EQUAL_MESSAGE(0, takeToRadio().size(), "wait for the line to go quiet first");
    Time::setTestMillis(Time::getMillis() + 2000);
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Configuring, (int)radio->getState());
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_ToRadio_want_config_id_tag, sent[0].which_payload_variant);
}

// What an ESP32-S3 prints on its UART at a reset, before the firmware runs.
static constexpr char BOOT_ROM_TEXT[] = "ESP-ROM:esp32s3-20210327\r\nBuild:Mar 27 2021\r\n"
                                        "rst:0x1 (POWERON),boot:0x8 (SPI_FAST_FLASH_BOOT)\r\n";

// A reset prints boot text on the same UART before the `rebooted` frame; the frame must still be found.
void test_boot_text_before_rebooted_still_restarts_the_handshake(void)
{
    bringReady();
    deviceSendsText(BOOT_ROM_TEXT);
    deviceSendsRebooted();
    radio->runOnce();

    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Configuring, (int)radio->getState());
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_ToRadio_want_config_id_tag, sent[0].which_payload_variant);
}

// A `rebooted` frame after the boot log handshakes once, through the existing path, not twice.
void test_boot_log_then_rebooted_handshakes_once(void)
{
    bringReady();
    deviceSendsText(BOOT_LOG);
    meshtastic_FromRadio rebooted = meshtastic_FromRadio_init_zero;
    rebooted.which_payload_variant = meshtastic_FromRadio_rebooted_tag;
    rebooted.rebooted = true;
    deviceSends(rebooted);
    radio->runOnce();
    Time::setTestMillis(Time::getMillis() + 2000);
    radio->runOnce();
    TEST_ASSERT_EQUAL(1, takeToRadio().size());
}

// A few stray bytes of line noise are not a boot log.
void test_a_few_stray_bytes_leave_the_link_ready(void)
{
    bringReady();
    deviceSendsText("\r\nok\r\n");
    radio->runOnce();
    Time::setTestMillis(Time::getMillis() + 2000);
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Ready, (int)radio->getState());
    TEST_ASSERT_EQUAL(0, takeToRadio().size());
}

// A reset can cut a frame the device was sending. The bytes after it (boot text, then `rebooted`) belong to the
// rebooted device, not to the cut frame's remaining length.
void test_reset_in_the_middle_of_a_frame_still_restarts_the_handshake(void)
{
    bringReady();
    const uint8_t cut[] = {0x94, 0xc3, 0x00, 0xc8, 0x12, 0x34, 0x56}; // a 200-byte frame, 3 bytes of it sent
    fakeLink->incoming.insert(fakeLink->incoming.end(), cut, cut + sizeof(cut));
    radio->runOnce();
    Time::advanceTestMillis(300); // the reset: the line stays quiet
    radio->runOnce();
    deviceSendsText(BOOT_ROM_TEXT);
    deviceSendsRebooted();
    radio->runOnce();

    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Configuring, (int)radio->getState());
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_ToRadio_want_config_id_tag, sent[0].which_payload_variant);
}

static constexpr uint32_t CONFIG_CHECK_MS = 60 * 1000;
static constexpr NodeNum SWAPPED_NODE = 0x0E0E0E0E;

/// Ready, then the interval passes: the radio asks for the device's config again and stays Ready meanwhile.
static void configCheckGoesOut()
{
    bringReady();
    Time::advanceTestMillis(CONFIG_CHECK_MS - 1);
    radio->runOnce();
    TEST_ASSERT_EQUAL_MESSAGE(0, takeToRadio().size(), "no config check before the interval");
    Time::advanceTestMillis(1);
    radio->runOnce();
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_ToRadio_want_config_id_tag, sent[0].which_payload_variant);
    TEST_ASSERT_EQUAL_UINT32(SPECIAL_NONCE_ONLY_CONFIG, sent[0].want_config_id);
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Ready, (int)radio->getState());
}

/// The device came back without our settings: the radio must push them again.
static meshtastic_Config_LoRaConfig loraAfterAReset()
{
    meshtastic_Config_LoRaConfig lora = expectedDeviceLora();
    lora.transparent_mode = false;
    return lora;
}

// A reset with the link open can come without any `rebooted` frame or text. The periodic config check finds it by
// the reboot count and handshakes again.
void test_a_silent_reboot_is_found_by_the_config_check_and_handshaked_again(void)
{
    configCheckGoesOut();
    deviceSendsConfigDump(loraAfterAReset(), "2.8.3.abcdef0", 1);
    radio->runOnce();

    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(2, sent.size());
    const meshtastic_AdminMessage set = adminIn(sent[0]);
    TEST_ASSERT_EQUAL(meshtastic_AdminMessage_set_config_tag, set.which_payload_variant);
    TEST_ASSERT_TRUE(set.set_config.payload_variant.lora.transparent_mode);
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Pushing, (int)radio->getState());
}

// Another device on the same port is found the same way, and our settings go to its node number.
void test_a_swapped_device_is_found_by_the_config_check_and_handshaked_again(void)
{
    configCheckGoesOut();
    deviceSendsConfigDump(loraAfterAReset(), "2.8.3.abcdef0", 0, SWAPPED_NODE);
    radio->runOnce();

    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(2, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_ToRadio_packet_tag, sent[0].which_payload_variant);
    TEST_ASSERT_EQUAL_HEX32(SWAPPED_NODE, sent[0].packet.to);
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Pushing, (int)radio->getState());
}

// The same device, not rebooted: nothing is pushed, the radio stays Ready and checks again after the interval.
void test_a_config_check_of_the_same_device_stays_ready_and_repeats(void)
{
    configCheckGoesOut();
    deviceSendsConfigDump(expectedDeviceLora());
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Ready, (int)radio->getState());
    TEST_ASSERT_EQUAL_MESSAGE(0, takeToRadio().size(), "the same device is not written to");

    Time::advanceTestMillis(CONFIG_CHECK_MS - 1);
    radio->runOnce();
    TEST_ASSERT_EQUAL(0, takeToRadio().size());
    Time::advanceTestMillis(1);
    radio->runOnce();
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_ToRadio_want_config_id_tag, sent[0].which_payload_variant);
}

// A config check that gets no answer within the handshake timeout starts the handshake again.
void test_an_unanswered_config_check_restarts_the_handshake(void)
{
    configCheckGoesOut();
    Time::advanceTestMillis(15000 - 1);
    radio->runOnce();
    TEST_ASSERT_EQUAL(0, takeToRadio().size());
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Ready, (int)radio->getState());
    Time::advanceTestMillis(1);
    radio->runOnce();

    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Configuring, (int)radio->getState());
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_ToRadio_want_config_id_tag, sent[0].which_payload_variant);
}

/// A frame the device heard on air, as large as a LoRa frame gets.
static std::vector<uint8_t> largeHeardFrame()
{
    meshtastic_FromRadio heard = meshtastic_FromRadio_init_zero;
    heard.which_payload_variant = meshtastic_FromRadio_packet_tag;
    heard.packet.from = REMOTE_NODE;
    heard.packet.to = NODENUM_BROADCAST;
    heard.packet.id = 0x7000;
    heard.packet.channel = 0x42;
    heard.packet.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    heard.packet.encrypted.size = sizeof(heard.packet.encrypted.bytes);
    memset(heard.packet.encrypted.bytes, 0x5A, heard.packet.encrypted.size);
    return frameBytes(heard);
}

static void linkReceives(const std::vector<uint8_t> &f, size_t from, size_t to)
{
    fakeLink->incoming.insert(fakeLink->incoming.end(), f.begin() + from, f.begin() + to);
}

static void assertHeardFrameDelivered()
{
    TEST_ASSERT_EQUAL_MESSAGE(1, captureRouter->received.size(), "the frame reaches the router once");
    TEST_ASSERT_EQUAL_HEX32(0x7000, captureRouter->received[0].id);
    TEST_ASSERT_EQUAL(sizeof(captureRouter->received[0].encrypted.bytes), captureRouter->received[0].encrypted.size);
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Ready, (int)radio->getState());
}

// A healthy frame that arrives in pieces with short quiet gaps (under the timeout) is not cut.
void test_a_frame_with_short_quiet_gaps_is_not_cut(void)
{
    bringReady();
    const std::vector<uint8_t> f = largeHeardFrame();
    const size_t step = f.size() / 5 + 1;
    for (size_t at = 0; at < f.size(); at += step) {
        linkReceives(f, at, std::min(at + step, f.size()));
        radio->runOnce();
        Time::advanceTestMillis(150);
        radio->runOnce(); // the link is empty here
    }
    assertHeardFrameDelivered();
}

// A stalled main loop reads the rest of a frame late, but the bytes were waiting: the frame is not cut.
void test_a_host_stall_never_cuts_a_frame(void)
{
    bringReady();
    const std::vector<uint8_t> f = largeHeardFrame();
    linkReceives(f, 0, f.size() / 2);
    radio->runOnce();
    Time::advanceTestMillis(300); // no poll meanwhile
    linkReceives(f, f.size() / 2, f.size());
    radio->runOnce();
    assertHeardFrameDelivered();
}

// Quiet is judged when the link is found empty: an empty poll early in a frame, then a stall, does not cut it.
void test_an_empty_poll_then_a_host_stall_never_cuts_a_frame(void)
{
    bringReady();
    const std::vector<uint8_t> f = largeHeardFrame();
    linkReceives(f, 0, f.size() / 2);
    radio->runOnce();
    Time::advanceTestMillis(10);
    radio->runOnce();             // empty, well inside the timeout
    Time::advanceTestMillis(300); // no poll meanwhile, the rest arrives
    linkReceives(f, f.size() / 2, f.size());
    radio->runOnce();
    assertHeardFrameDelivered();
}

// On TCP a device that resets closes the connection; Wi-Fi may pause inside a frame. The parser waits there.
void test_a_tcp_link_never_cuts_a_frame_on_a_pause(void)
{
    fakeLink->serial = false;
    bringReady();
    const std::vector<uint8_t> f = largeHeardFrame();
    linkReceives(f, 0, f.size() / 2);
    radio->runOnce();
    Time::advanceTestMillis(300);
    radio->runOnce(); // empty: a Wi-Fi pause
    linkReceives(f, f.size() / 2, f.size());
    radio->runOnce();
    assertHeardFrameDelivered();
}

// The quiet time is a difference of millis(): a frame across the 32-bit wrap is not cut.
void test_a_frame_across_the_clock_wrap_is_not_cut(void)
{
    bringReady();
    Time::setTestMillis(UINT32_MAX - 20);
    radio->runOnce();
    takeToRadio(); // the clock jump made a heartbeat due
    const std::vector<uint8_t> f = largeHeardFrame();
    linkReceives(f, 0, f.size() / 2);
    radio->runOnce();
    Time::advanceTestMillis(30); // past the wrap
    radio->runOnce();
    linkReceives(f, f.size() / 2, f.size());
    radio->runOnce();
    assertHeardFrameDelivered();
}

// This node's LoRa config can change at runtime (admin, the app). The device must follow.
void test_lora_config_change_is_pushed_to_the_device(void)
{
    bringReady();
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    TEST_ASSERT_TRUE(radio->reconfigure());

    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(2, sent.size());
    const meshtastic_AdminMessage set = adminIn(sent[0]);
    TEST_ASSERT_EQUAL(meshtastic_AdminMessage_set_config_tag, set.which_payload_variant);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, set.set_config.payload_variant.lora.modem_preset);
    TEST_ASSERT_TRUE(set.set_config.payload_variant.lora.transparent_mode);
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Pushing, (int)radio->getState());
}

// A change and its revert, both before the first push is read back. deviceLora is still the config before
// the first push, which matches the revert, so a shortcut to Ready would skip writing it and ignore the
// first push's read-back: the device would stay on MEDIUM_FAST while meshtasticd sent as LONG_FAST.
void test_reverting_a_config_while_it_is_being_pushed_writes_it_again(void)
{
    bringReady();
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    TEST_ASSERT_TRUE(radio->reconfigure());
    TEST_ASSERT_EQUAL(2, takeToRadio().size());

    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    TEST_ASSERT_TRUE(radio->reconfigure());
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL_MESSAGE(2, sent.size(), "the device may already be on MEDIUM_FAST, so LONG_FAST is written again");
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST,
                      adminIn(sent[0]).set_config.payload_variant.lora.modem_preset);
    TEST_ASSERT_EQUAL((int)TransparentRadio::State::Pushing, (int)radio->getState());
}

// Time on air per Semtech AN1200.13: payload symbols are ceil(bits / (4 * (SF - 2*DE))) * CR, rounding the
// 4-bit blocks before multiplying by the coding rate. Rounding after it (as SimRadio's copy did) undercounts:
// a 40-byte frame on LONG_FAST (SF11, 250 kHz, 4/5, 16-symbol preamble) is 48 symbols, 559 ms, not 45 and
// 534 ms. This radio's airtime feeds the duty-cycle log and spaces its transmissions, so short is wrong.
void test_airtime_rounds_payload_blocks_before_the_coding_rate(void)
{
    TEST_ASSERT_EQUAL_UINT32(559, radio->getPacketTime((uint32_t)40));
}

// The endpoint string picks the transport, and nonsense is refused rather than guessed at.
void test_endpoint_parsing(void)
{
    TEST_ASSERT_NOT_NULL(makeTransparentLink("/dev/ttyACM0").get());
    TEST_ASSERT_NOT_NULL(makeTransparentLink("meshnode.local").get());
    TEST_ASSERT_NOT_NULL(makeTransparentLink("192.168.1.20:4403").get());
    TEST_ASSERT_NOT_NULL(makeTransparentLink("[fe80::1]:4403").get());
    TEST_ASSERT_NOT_NULL(makeTransparentLink("fe80::1").get());
    TEST_ASSERT_EQUAL_STRING("192.168.1.20:4403", makeTransparentLink("192.168.1.20:4403")->describe().c_str());

    TEST_ASSERT_NULL(makeTransparentLink("").get());
    TEST_ASSERT_NULL(makeTransparentLink("host:0").get());
    TEST_ASSERT_NULL(makeTransparentLink("host:70000").get());
    TEST_ASSERT_NULL(makeTransparentLink("host:abc").get());
    TEST_ASSERT_NULL_MESSAGE(makeTransparentLink("host:").get(), "a separator with no port is not the default port");
    TEST_ASSERT_NULL(makeTransparentLink("[fe80::1]:").get());
    TEST_ASSERT_NULL(makeTransparentLink("[fe80::1").get());
    TEST_ASSERT_NULL(makeTransparentLink(":4403").get());
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
// With the path adapter compiled in, a legacy device cannot place a nonzero path, so admission refuses it.
void test_legacy_device_still_rejects_target_path_request(void)
{
    RadioPathResolution res;
    TEST_ASSERT_TRUE(resolveRadioPath(config.lora, PRIMARY_CHANNEL_NAME, RadioPathResolveOptions{}, true, res));
    RadioPath paths[2] = {res.path, res.path};
    paths[1].frequencyMHz = paths[0].frequencyMHz + 0.4f;
    bringReady();
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 2)); // not asked for yet

    meshtastic_MeshPacket *p = makeOutgoing(0x90010002, 0);
    TEST_ASSERT_TRUE(radioPathService.bindPacket(p, radioPathService.refFor(1)));
    TEST_ASSERT_EQUAL(ERRNO_DISABLED, radio->send(p));
}

/// Two paths in our table: the LoRa config's, and one on another SF. Published after the handshake, as a settings change is.
static void publishSidePath()
{
    RadioPathResolution res;
    TEST_ASSERT_TRUE(resolveRadioPath(config.lora, PRIMARY_CHANNEL_NAME, RadioPathResolveOptions{}, true, res));
    RadioPath rows[3] = {res.path, res.path, res.path};
    rows[1].spreadFactor = 9;
    rows[2].spreadFactor = 7;
    TEST_ASSERT_TRUE(radioPathService.publish(rows, 3));
}

static meshtastic_TransparentRequest_SetPaths takeSetPaths()
{
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_ToRadio_transparent_request_tag, sent[0].which_payload_variant);
    TEST_ASSERT_EQUAL(meshtastic_TransparentRequest_set_paths_tag, sent[0].transparent_request.which_payload_variant);
    return sent[0].transparent_request.set_paths;
}

static meshtastic_FromRadio responseOf(pb_size_t variant)
{
    meshtastic_FromRadio fr = meshtastic_FromRadio_init_zero;
    fr.which_payload_variant = meshtastic_FromRadio_transparent_response_tag;
    fr.transparent_response.which_payload_variant = variant;
    return fr;
}

/// The device takes every path asked for, listening on `listening` of them.
static void deviceAccepts(const meshtastic_TransparentRequest_SetPaths &req, uint8_t listening)
{
    meshtastic_FromRadio fr = responseOf(meshtastic_TransparentResponse_placement_tag);
    meshtastic_TransparentPlacement &p = fr.transparent_response.placement;
    p.generation = req.generation;
    p.accepted = true;
    p.max_paths = 8;
    p.max_listening = 4;
    p.paths_count = req.paths_count;
    for (pb_size_t i = 0; i < req.paths_count; i++) {
        p.paths[i].id = req.paths[i].id;
        p.paths[i].status = i < listening ? meshtastic_TransparentPlacement_Status_LISTENING
                                          : meshtastic_TransparentPlacement_Status_NO_FREE_DETECTOR;
    }
    deviceSends(fr);
    radio->runOnce();
}

static void deviceReports(uint32_t token, meshtastic_TransparentTransmitResult_Status status, uint32_t airtimeMs)
{
    meshtastic_FromRadio fr = responseOf(meshtastic_TransparentResponse_transmit_result_tag);
    fr.transparent_response.transmit_result.token = token;
    fr.transparent_response.transmit_result.status = status;
    fr.transparent_response.transmit_result.airtime_ms = airtimeMs;
    deviceSends(fr);
    radio->runOnce();
}

static meshtastic_TransparentRequest_SetPaths bringReadyOnSeveralPaths()
{
    bringReady();
    publishSidePath();
    radio->runOnce();
    const meshtastic_TransparentRequest_SetPaths req = takeSetPaths();
    deviceAccepts(req, 2);
    TEST_ASSERT_EQUAL((int)TransparentRadio::Paths::Placed, (int)radio->getPathsState());
    return req;
}

static void sendOnPath(PacketId id, uint8_t path)
{
    meshtastic_MeshPacket *p = makeOutgoing(id, 1);
    TEST_ASSERT_TRUE(radioPathService.bindPacket(p, radioPathService.refFor(path)));
    TEST_ASSERT_EQUAL(ERRNO_OK, radio->send(p));
    Time::advanceTestMillis(2);
    radio->runOnce();
}

static meshtastic_TransparentRequest_Transmit takeTransmit()
{
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_ToRadio_transparent_request_tag, sent[0].which_payload_variant);
    TEST_ASSERT_EQUAL(meshtastic_TransparentRequest_transmit_tag, sent[0].transparent_request.which_payload_variant);
    return sent[0].transparent_request.transmit;
}

// The device is given our whole table in its own terms, and what it says it listens on is what routing then believes.
void test_paths_are_set_on_the_device_and_its_placement_is_used(void)
{
    config.lora.frequency_offset = 0.01f; // our crystal's, not the device's
    bringReady();
    publishSidePath();
    radio->runOnce();
    const meshtastic_TransparentRequest_SetPaths req = takeSetPaths();
    TEST_ASSERT_NOT_EQUAL(0, req.generation);
    TEST_ASSERT_EQUAL_UINT32(3, req.paths_count);
    RadioPath home;
    TEST_ASSERT_TRUE(radioPathService.resolve(radioPathService.refFor(0), home));
    TEST_ASSERT_UINT32_WITHIN_MESSAGE(200, (uint32_t)((home.frequencyMHz - 0.01f) * 1e6), req.paths[0].frequency,
                                      "without our own frequency offset");
    TEST_ASSERT_EQUAL_UINT32(250000, req.paths[0].bandwidth);
    TEST_ASSERT_EQUAL_UINT8(11, req.paths[0].spread_factor);
    TEST_ASSERT_EQUAL_UINT8(1, req.paths[1].id);
    TEST_ASSERT_EQUAL_UINT8(9, req.paths[1].spread_factor);

    TEST_ASSERT_FALSE_MESSAGE(radioPathService.pathReceives(radioPathService.refFor(1)),
                              "nothing is placed until the device says so");
    deviceAccepts(req, 2);
    TEST_ASSERT_FALSE(radioPathService.singlePath());
    TEST_ASSERT_TRUE(radioPathService.pathReceives(radioPathService.refFor(1)));
    TEST_ASSERT_FALSE(radioPathService.pathReceives(radioPathService.refFor(2)));
    radio->runOnce();
    TEST_ASSERT_EQUAL_MESSAGE(0, takeToRadio().size(), "asked once for one table");
}

// Frames wait for the answer, then go out one at a time naming their path. Airtime is counted when the device says the
// frame was on the air, and a frame it never sent is not counted.
void test_frames_name_their_path_and_wait_for_the_result(void)
{
    bringReady();
    publishSidePath();
    meshtastic_MeshPacket *early = makeOutgoing(0x90020001, 1);
    TEST_ASSERT_EQUAL(ERRNO_OK, radio->send(early));
    Time::advanceTestMillis(2);
    radio->runOnce();
    const meshtastic_TransparentRequest_SetPaths req = takeSetPaths(); // and no frame with it
    deviceAccepts(req, 2);
    meshtastic_TransparentRequest_Transmit tx = takeTransmit();
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, tx.path_id, "a frame bound to no path is the LoRa config's");
    TEST_ASSERT_EQUAL_HEX32(0x90020001, tx.packet.id);

    sendOnPath(0x90020002, 2);
    TEST_ASSERT_EQUAL_MESSAGE(0, takeToRadio().size(), "one frame at a time");
    TEST_ASSERT_EQUAL_UINT32(0, radio->txGood);
    deviceReports(tx.token, meshtastic_TransparentTransmitResult_Status_SENT, 321);
    TEST_ASSERT_EQUAL_UINT32(1, radio->txGood);

    tx = takeTransmit();
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(2, tx.path_id, "the device can send where it does not listen");
    TEST_ASSERT_EQUAL_HEX32(req.generation, tx.generation);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, tx.packet.rx_snr);
    TEST_ASSERT_EQUAL_UINT32(0, tx.packet.tx_after);
    deviceReports(tx.token + 1, meshtastic_TransparentTransmitResult_Status_SENT, 1);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radio->txGood, "another frame's result is not this one's");
    deviceReports(tx.token, meshtastic_TransparentTransmitResult_Status_NOT_SENT, 0);
    TEST_ASSERT_EQUAL_UINT32(1, radio->txGood);
    TEST_ASSERT_EQUAL_UINT32(1, radio->txDrop);
}

// The router must find a frame the device still holds, or its retry timer would send a second copy. Cancelling asks the
// device, and claims nothing: only the result says whether it came in time.
void test_a_frame_the_device_holds_is_found_and_cancelled_there(void)
{
    bringReadyOnSeveralPaths();
    sendOnPath(0x90020003, 1);
    const meshtastic_TransparentRequest_Transmit tx = takeTransmit();
    TEST_ASSERT_TRUE(radio->findInTxQueue(LOCAL_NODE, 0x90020003));
    TEST_ASSERT_TRUE(radio->findInTxQueueOnPath(LOCAL_NODE, 0x90020003, radioPathService.refFor(1)));
    TEST_ASSERT_FALSE(radio->findInTxQueueOnPath(LOCAL_NODE, 0x90020003, radioPathService.refFor(0)));
    TEST_ASSERT_FALSE(radio->cancelSendingOnPath(LOCAL_NODE, 0x90020003, radioPathService.refFor(0)));
    TEST_ASSERT_EQUAL_MESSAGE(0, takeToRadio().size(), "a copy on another path is another frame");
    TEST_ASSERT_FALSE(radio->cancelSendingOnPath(LOCAL_NODE, 0x90020003, radioPathService.refFor(1)));
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL(meshtastic_TransparentRequest_cancel_tag, sent[0].transparent_request.which_payload_variant);
    TEST_ASSERT_EQUAL_HEX32(tx.token, sent[0].transparent_request.cancel);
    deviceReports(tx.token, meshtastic_TransparentTransmitResult_Status_CANCELLED, 0);
    TEST_ASSERT_FALSE(radio->findInTxQueue(LOCAL_NODE, 0x90020003));
    TEST_ASSERT_EQUAL_UINT32(0, radio->txGood);
}

// A lost result must not stop the queue for ever, and the frame may have been sent, so its airtime counts.
void test_a_missing_result_counts_as_sent_and_frees_the_queue(void)
{
    bringReadyOnSeveralPaths();
    sendOnPath(0x90020004, 1);
    takeTransmit();
    Time::advanceTestMillis(66 * 1000);
    radio->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, radio->txGood);
    TEST_ASSERT_FALSE(radio->findInTxQueue(LOCAL_NODE, 0x90020004));
}

// A frame heard on a path is tagged with it. One the device could not place, or from paths since replaced, is not
// credited to any path.
void test_received_frames_are_credited_to_their_path(void)
{
    const meshtastic_TransparentRequest_SetPaths req = bringReadyOnSeveralPaths();
    struct {
        uint32_t generation;
        bool hasPath;
        bool credited;
    } const cases[] = {{req.generation, true, true}, {req.generation, false, false}, {req.generation + 1, true, false}};
    for (const auto &c : cases) {
        captureRouter->receivedPaths.clear();
        meshtastic_FromRadio fr = responseOf(meshtastic_TransparentResponse_receive_tag);
        meshtastic_TransparentReceive &rx = fr.transparent_response.receive;
        rx.generation = c.generation;
        rx.has_path_id = c.hasPath;
        rx.path_id = 1;
        rx.airtime_ms = 77;
        rx.has_packet = true;
        rx.packet.from = REMOTE_NODE;
        rx.packet.to = NODENUM_BROADCAST;
        rx.packet.id = 0x90030001;
        rx.packet.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
        rx.packet.encrypted.size = 16;
        deviceSends(fr);
        radio->runOnce();
        TEST_ASSERT_EQUAL(1, captureRouter->receivedPaths.size());
        TEST_ASSERT_TRUE(captureRouter->receivedPaths[0] == (c.credited ? radioPathService.refFor(1) : PathRef{}));
    }
}

// Firmware without TransparentRequest ignores it. After two tries we go on with one path, as before it existed.
void test_a_device_that_never_answers_is_used_on_one_path(void)
{
    bringReady();
    publishSidePath();
    radio->runOnce();
    takeSetPaths();
    Time::advanceTestMillis(5001);
    radio->runOnce();
    takeSetPaths();
    Time::advanceTestMillis(5001);
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::Paths::Unsupported, (int)radio->getPathsState());
    TEST_ASSERT_FALSE(radioPathService.pathReceives(radioPathService.refFor(1)));

    meshtastic_MeshPacket *side = makeOutgoing(0x90020005, 1);
    TEST_ASSERT_TRUE(radioPathService.bindPacket(side, radioPathService.refFor(1)));
    TEST_ASSERT_EQUAL_MESSAGE(ERRNO_DISABLED, radio->send(side), "never sent on the wrong path instead");
    sendOnPath(0x90020006, 0);
    std::vector<meshtastic_ToRadio> sent = takeToRadio();
    TEST_ASSERT_EQUAL(1, sent.size());
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_ToRadio_packet_tag, sent[0].which_payload_variant, "the exchange it knows");
}

// A device with a shorter table, or one that can't use a path, still gets the paths it can.
void test_refused_paths_are_left_out_and_the_rest_asked_for_again(void)
{
    bringReady();
    publishSidePath();
    radio->runOnce();
    meshtastic_TransparentRequest_SetPaths req = takeSetPaths();
    meshtastic_FromRadio fr = responseOf(meshtastic_TransparentResponse_placement_tag);
    meshtastic_TransparentPlacement &p = fr.transparent_response.placement;
    p.generation = req.generation;
    p.max_paths = 8;
    p.paths_count = 3;
    for (uint8_t i = 0; i < 3; i++) {
        p.paths[i].id = i;
        p.paths[i].status =
            i == 1 ? meshtastic_TransparentPlacement_Status_INVALID : meshtastic_TransparentPlacement_Status_TRANSMIT_ONLY;
    }
    deviceSends(fr);
    radio->runOnce();
    req = takeSetPaths();
    TEST_ASSERT_EQUAL_UINT32(2, req.paths_count);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(2, req.paths[1].id, "path numbers stay ours");

    p.generation = req.generation;
    p.max_paths = 1;
    p.paths_count = 2;
    p.paths[1].id = 2;
    p.paths[1].status = meshtastic_TransparentPlacement_Status_TRANSMIT_ONLY;
    deviceSends(fr);
    radio->runOnce();
    TEST_ASSERT_EQUAL_UINT32(1, takeSetPaths().paths_count);
}

// The device drops its paths when its LoRa config changes or it restarts, so each handshake sets them again.
void test_paths_are_set_again_after_a_new_handshake(void)
{
    bringReadyOnSeveralPaths();
    meshtastic_FromRadio fr = meshtastic_FromRadio_init_zero;
    fr.which_payload_variant = meshtastic_FromRadio_rebooted_tag;
    fr.rebooted = true;
    deviceSends(fr);
    radio->runOnce();
    TEST_ASSERT_EQUAL((int)TransparentRadio::Paths::Off, (int)radio->getPathsState());
    takeToRadio();
    deviceSendsConfigDump(expectedDeviceLora());
    radio->runOnce();
    TEST_ASSERT_EQUAL_UINT32(3, takeSetPaths().paths_count);
}
#endif

#if MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT
// Adapter excluded or whole feature off: legacy forwarding must still drop a frame that needs its own
// radio settings before it reaches the device (as RadioPathHooks holds the radio elsewhere).
void test_legacy_device_rejects_target_radio_request_before_forwarding(void)
{
    bringReady();
    meshtastic_MeshPacket *p = makeOutgoing(0x90010003, 3000);
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    TEST_ASSERT_TRUE(MeshBeaconModule::setTargetRadioSettings(p, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, 1, false,
                                                              meshtastic_Config_LoRaConfig_RegionCode_US, -1, true));
#else
    RadioPathResolution res;
    TEST_ASSERT_TRUE(resolveRadioPath(config.lora, PRIMARY_CHANNEL_NAME, RadioPathResolveOptions{}, true, res));
    RadioPath paths[2] = {res.path, res.path};
    paths[1].frequencyMHz = paths[0].frequencyMHz + 0.4f;
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 2));
    TEST_ASSERT_TRUE(radioPathService.bindPacket(p, radioPathService.refFor(1)));
#endif
    TEST_ASSERT_EQUAL(ERRNO_OK, radio->send(p));
    Time::advanceTestMillis(3000);
    radio->runOnce();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radio->txDrop, "legacy device must drop a target-path frame before forwarding");
    TEST_ASSERT_EQUAL_UINT32(0, radio->txGood);
    TEST_ASSERT_EQUAL_MESSAGE(0, takeToRadio().size(), "no frame reaches a device that cannot switch per packet");
}
#endif

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_handshake_pushes_our_lora_config_with_transparent_mode);
    RUN_TEST(test_device_already_set_up_goes_ready_without_pushing);
    RUN_TEST(test_firmware_without_transparent_mode_is_refused);
    RUN_TEST(test_old_firmware_version_is_refused_before_any_write);
    RUN_TEST(test_device_refusing_our_settings_is_retried_not_written_off);
    RUN_TEST(test_no_region_here_leaves_the_device_alone_until_one_is_set);
    RUN_TEST(test_refused_device_is_retried_after_the_backoff);
    RUN_TEST(test_lora_24_is_pushed_and_a_device_that_takes_it_goes_ready);
    RUN_TEST(test_a_device_that_refuses_lora_24_is_reported_to_the_client_once);
    RUN_TEST(test_locked_device_is_reported_not_pushed_to);
    RUN_TEST(test_no_lora_config_from_the_device_means_no_push);
    RUN_TEST(test_frame_goes_out_at_its_due_time_with_header_and_ciphertext_only);
    RUN_TEST(test_cancelled_frame_never_reaches_the_device);
    RUN_TEST(test_cancel_sending_to_cancels_only_a_frame_addressed_to_that_node);
    RUN_TEST(test_full_device_queue_holds_frames_until_space_is_reported);
    RUN_TEST(test_only_encrypted_frames_after_ready_reach_the_router);
    RUN_TEST(test_link_loss_drops_due_frames_then_reconnects_and_handshakes_again);
    RUN_TEST(test_device_reboot_restarts_the_handshake);
    RUN_TEST(test_boot_log_on_a_ready_link_restarts_the_handshake);
    RUN_TEST(test_boot_log_then_rebooted_handshakes_once);
    RUN_TEST(test_a_few_stray_bytes_leave_the_link_ready);
    RUN_TEST(test_boot_text_before_rebooted_still_restarts_the_handshake);
    RUN_TEST(test_reset_in_the_middle_of_a_frame_still_restarts_the_handshake);
    RUN_TEST(test_a_silent_reboot_is_found_by_the_config_check_and_handshaked_again);
    RUN_TEST(test_a_swapped_device_is_found_by_the_config_check_and_handshaked_again);
    RUN_TEST(test_a_config_check_of_the_same_device_stays_ready_and_repeats);
    RUN_TEST(test_an_unanswered_config_check_restarts_the_handshake);
    RUN_TEST(test_a_frame_with_short_quiet_gaps_is_not_cut);
    RUN_TEST(test_a_host_stall_never_cuts_a_frame);
    RUN_TEST(test_an_empty_poll_then_a_host_stall_never_cuts_a_frame);
    RUN_TEST(test_a_tcp_link_never_cuts_a_frame_on_a_pause);
    RUN_TEST(test_a_frame_across_the_clock_wrap_is_not_cut);
    RUN_TEST(test_lora_config_change_is_pushed_to_the_device);
    RUN_TEST(test_reverting_a_config_while_it_is_being_pushed_writes_it_again);
    RUN_TEST(test_airtime_rounds_payload_blocks_before_the_coding_rate);
    RUN_TEST(test_endpoint_parsing);
    RUN_TEST(test_device_stats_are_polled_once_a_minute_once_ready);
    RUN_TEST(test_device_local_stats_replace_our_airtime_readings);
    RUN_TEST(test_device_metrics_count_only_with_both_percentages);
    RUN_TEST(test_telemetry_from_another_node_is_ignored);
    RUN_TEST(test_leaving_ready_drops_the_device_figures);
    RUN_TEST(test_telemetry_before_ready_is_ignored);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    RUN_TEST(test_legacy_device_still_rejects_target_path_request);
    RUN_TEST(test_paths_are_set_on_the_device_and_its_placement_is_used);
    RUN_TEST(test_frames_name_their_path_and_wait_for_the_result);
    RUN_TEST(test_a_frame_the_device_holds_is_found_and_cancelled_there);
    RUN_TEST(test_a_missing_result_counts_as_sent_and_frees_the_queue);
    RUN_TEST(test_received_frames_are_credited_to_their_path);
    RUN_TEST(test_a_device_that_never_answers_is_used_on_one_path);
    RUN_TEST(test_refused_paths_are_left_out_and_the_rest_asked_for_again);
    RUN_TEST(test_paths_are_set_again_after_a_new_handshake);
#endif
#if MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT
    RUN_TEST(test_legacy_device_rejects_target_radio_request_before_forwarding);
#endif
    exit(UNITY_END());
}

void loop() {}

#else // no POSIX serial/sockets on this build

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
