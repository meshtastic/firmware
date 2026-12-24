// RadioInterface/RadioLibInterface configuration, receive-state, early-relay and launch-duty helpers.
//
// Why: modem parameters, slot selection, stale-IRQ handling and RadioLibInterface::startSend()'s
// duty gate in src/mesh/RadioLibInterface.cpp decide whether the radio hears and transmits on the
// right channel; RadioInterface::shouldRebroadcastEarlyLikeRouter() in src/mesh/RadioInterface.cpp
// decides whether CLIENT_BASE jumps into the early ROUTER contention window for a directly heard
// favorited sender while excluding infrastructure roles (ROUTER, ROUTER_LATE, CLIENT_BASE) favorited
// for Zero-Cost Hops. The launch gate applies to several paths only.
// Regressions guarded: a preset clamp, a slot formula, a stale RX flag re-arming a frame too early,
// roof CLIENT_BASE nodes dogpiling the early ROUTER window on packets from a favorited hilltop
// infrastructure node, a queued packet stranded after a launch duty drop, a one-path node refused by
// the target-aware launch gate, and the transmit timer not re-planned when a lead-path packet takes
// the queue front.

#include "Channels.h"
#include "DisplayFormatters.h"
#include "LR20x0Band.h"
#include "MeshRadio.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "PortduinoGlue.h"
#include "PowerMon.h"
#include "RadioInterface.h"
#include "RadioLibInterface.h"
#include "RadioPathService.h"
#include "Router.h"
#include "TestUtil.h"
#include "UptimeClock.h"
#include "airtime.h"
#include "memory/MemAudit.h"
#include <string.h>
#include <unity.h>

#include "meshtastic/config.pb.h"
#include "support/MockMeshService.h"
#ifdef ARCH_PORTDUINO
#include "platform/portduino/PortduinoGlue.h"
#endif

static MockMeshService *mockMeshService;

static void test_lr20x0BandClassification()
{
    TEST_ASSERT_FALSE(isLr20x0HighBand(906.875f));
    TEST_ASSERT_FALSE(isLr20x0HighBand(1500.0f));
    TEST_ASSERT_TRUE(isLr20x0HighBand(2400.0f));
    TEST_ASSERT_TRUE(isLr20x0HighBand(2420.71875f));
}

static void test_lr20x0CustomLfPaBandCoversOnly500To1000MHz()
{
    // The board LF PA table is the datasheet's 915 MHz design; 433 MHz and anything above 1 GHz keep RadioLib's.
    TEST_ASSERT_FALSE(isLr20x0CustomLfPaBand(433.175f));
    TEST_ASSERT_FALSE(isLr20x0CustomLfPaBand(499.9f));
    TEST_ASSERT_TRUE(isLr20x0CustomLfPaBand(500.0f));
    TEST_ASSERT_TRUE(isLr20x0CustomLfPaBand(869.525f));
    TEST_ASSERT_TRUE(isLr20x0CustomLfPaBand(906.875f));
    TEST_ASSERT_TRUE(isLr20x0CustomLfPaBand(1000.0f));
    TEST_ASSERT_FALSE(isLr20x0CustomLfPaBand(1000.1f));
    TEST_ASSERT_FALSE(isLr20x0CustomLfPaBand(2420.71875f));
}

static void test_lr20x0BandHopDetection()
{
    TEST_ASSERT_FALSE(isLr20x0BandHop(0.0f, 2420.71875f));
    TEST_ASSERT_FALSE(isLr20x0BandHop(906.875f, 915.0f));
    TEST_ASSERT_FALSE(isLr20x0BandHop(2400.0f, 2420.71875f));
    TEST_ASSERT_TRUE(isLr20x0BandHop(906.875f, 2420.71875f));
    TEST_ASSERT_TRUE(isLr20x0BandHop(2420.71875f, 906.875f));
    // Invalid requested frequency must not look like a band hop.
    TEST_ASSERT_FALSE(isLr20x0BandHop(2420.71875f, 0.0f));
    TEST_ASSERT_FALSE(isLr20x0BandHop(906.875f, 0.0f));
    TEST_ASSERT_FALSE(isLr20x0BandHop(2420.71875f, -1.0f));
    TEST_ASSERT_FALSE(isLr20x0BandHop(906.875f, -915.0f));
}

static void test_lr20x0ReconfigurePathSelection()
{
    // LF -> HF and HF -> LF take full begin(); same-band stays incremental.
    TEST_ASSERT_EQUAL(static_cast<int>(Lr20x0ReconfigurePath::FullBegin),
                      static_cast<int>(lr20x0ReconfigurePath(906.875f, 2420.71875f)));
    TEST_ASSERT_EQUAL(static_cast<int>(Lr20x0ReconfigurePath::FullBegin),
                      static_cast<int>(lr20x0ReconfigurePath(2420.71875f, 906.875f)));
    TEST_ASSERT_EQUAL(static_cast<int>(Lr20x0ReconfigurePath::Incremental),
                      static_cast<int>(lr20x0ReconfigurePath(906.875f, 915.0f)));
    TEST_ASSERT_EQUAL(static_cast<int>(Lr20x0ReconfigurePath::Incremental),
                      static_cast<int>(lr20x0ReconfigurePath(2400.0f, 2420.71875f)));
    TEST_ASSERT_EQUAL(static_cast<int>(Lr20x0ReconfigurePath::Incremental),
                      static_cast<int>(lr20x0ReconfigurePath(0.0f, 2420.71875f)));
    TEST_ASSERT_EQUAL(static_cast<int>(Lr20x0ReconfigurePath::Incremental),
                      static_cast<int>(lr20x0ReconfigurePath(2420.71875f, 0.0f)));
    TEST_ASSERT_EQUAL(static_cast<int>(Lr20x0ReconfigurePath::Incremental),
                      static_cast<int>(lr20x0ReconfigurePath(906.875f, -1.0f)));
}

// Test shim to expose protected radio parameters set by applyModemConfig()
class TestableRadioInterface : public RadioInterface
{
  public:
    TestableRadioInterface() : RadioInterface() {}
    uint8_t getCr() const { return cr; }
    uint8_t getSf() const { return sf; }
    float getBw() const { return bw; }
    int8_t getPower() const { return power; }
    void limitPowerPublic(int8_t maxPower, int8_t minPower = INT8_MIN) { limitPower(maxPower, minPower); }
    void setRequestedPowerPublic(int8_t dbm) { resolvedPath.power = dbm; } // limitPower() starts from the resolved path
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    bool reconfigureWithPathPublic(const RadioPath &path) { return reconfigureWithPath(path); }
#endif

    size_t beginSendingPublic(meshtastic_MeshPacket *p) { return beginSending(p); }
    meshtastic_MeshPacket *getSendingPacket() const { return sendingPacket; }
    void clearSendingPacketForTest() { sendingPacket = nullptr; }

    // Override reconfigure to call the base which invokes applyModemConfig()
    bool reconfigure() override { return RadioInterface::reconfigure(); }

    // Stubs for pure virtual methods required by RadioInterface
    uint32_t getPacketTime(uint32_t, bool) override { return 0; }
    ErrorCode send(meshtastic_MeshPacket *p) override { return ERRNO_OK; }
};

static void test_bwCodeToKHz_specialMappings()
{
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 7.8f, bwCodeToKHz(8));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 10.4f, bwCodeToKHz(10));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 15.6f, bwCodeToKHz(16));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 20.8f, bwCodeToKHz(21));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 31.25f, bwCodeToKHz(31));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 41.7f, bwCodeToKHz(42));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 62.5f, bwCodeToKHz(62));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 203.125f, bwCodeToKHz(200));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 406.25f, bwCodeToKHz(400));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 812.5f, bwCodeToKHz(800));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 1625.0f, bwCodeToKHz(1600));
}

static void test_bwCodeToKHz_passthrough()
{
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 125.0f, bwCodeToKHz(125));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 250.0f, bwCodeToKHz(250));
}

static void test_bwCodeToKHz_roundTrip()
{
    // Round-trip: bwKHzToCode(bwCodeToKHz(code)) should return the original code
    uint16_t codes[] = {8, 10, 16, 21, 31, 42, 62, 200, 400, 800, 1600};
    for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        uint16_t code = codes[i];
        float khz = bwCodeToKHz(code);
        uint16_t result = bwKHzToCode(khz);
        TEST_ASSERT_EQUAL_UINT16(code, result);
    }
}

static void test_validateConfigLora_validPreset_nonWideRegion()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.use_preset = true;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;

    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(cfg));
}

static void test_validateConfigLora_validPreset_wideRegion()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.use_preset = true;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_LORA_24;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;

    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(cfg));
}

static void test_validateConfigLora_rejectsInvalidPresetForRegion()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.use_preset = true;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO;

    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(cfg));
}

static void test_clampConfigLora_invalidPresetClampedToDefault()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.use_preset = true;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO;

    RadioInterface::clampConfigLora(cfg);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, cfg.modem_preset);
}

static void test_clampConfigLora_validPresetUnchanged()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.use_preset = true;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;

    RadioInterface::clampConfigLora(cfg);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, cfg.modem_preset);
}

// -----------------------------------------------------------------------
// applyModemConfig() coding rate tests (via reconfigure)
// -----------------------------------------------------------------------

static TestableRadioInterface *testRadio;

// ---------------------------------------------------------------------------
// Frequency slot selection. Under test: the slot applyModemConfig() tunes and the repair
// checkOrClampConfigLora() makes to an out-of-range channel_num (src/mesh/RadioInterface.cpp).
// Why: resolveFrequencySlot() is the one slot rule - an in-range channel_num wins, else the region's
// overrideSlot if it fits, else the name hash (the preset name where overrideSlot is -1). The beacon
// advertises with it and clients copy it, so the radio must tune the slot it names.
// Regression guarded: the tuner and the clamp each carried their own copy of the rule. The tuner took
// an override slot past the slot count (ITU2_70CM at 500 kHz tuned 493 MHz), and the clamp repaired a
// bad pin to the custom name's hash ahead of the region's override slot.
// ---------------------------------------------------------------------------

// The rule re-derived here, so no assertion asks resolveFrequencySlot() to check itself.
static uint32_t documentedSlot(const RegionInfo *r, const meshtastic_Config_LoRaConfig &lora, const char *channelName)
{
    const uint32_t count = RadioInterface::frequencySlotCount(lora);
    if (r->overrideSlot > 0 && (uint32_t)r->overrideSlot <= count)
        return (uint32_t)r->overrideSlot;
    const char *hashed = (r->overrideSlot == OVERRIDE_SLOT_PRESET_HASH)
                             ? DisplayFormatters::getModemPresetDisplayName(lora.modem_preset, false, lora.use_preset)
                             : channelName;
    uint32_t h = 5381;
    for (const unsigned char *c = (const unsigned char *)hashed; *c; c++)
        h = ((h << 5) + h) + *c;
    return h % count + 1;
}

// Names the primary channel for one test, putting the table back afterwards.
struct PrimaryNamed {
    meshtastic_ChannelFile saved;
    explicit PrimaryNamed(const char *name) : saved(channelFile)
    {
        channelFile.channels_count = 1;
        meshtastic_Channel &ch = channelFile.channels[0];
        ch = meshtastic_Channel_init_zero;
        ch.has_settings = true;
        ch.role = meshtastic_Channel_Role_PRIMARY;
        strncpy(ch.settings.name, name, sizeof(ch.settings.name) - 1);
        channels.onConfigChanged();
    }
    ~PrimaryNamed()
    {
        channelFile = saved;
        channels.onConfigChanged();
    }
};

static void presetConfig(meshtastic_Config_LoRaConfig_RegionCode region, meshtastic_Config_LoRaConfig_ModemPreset preset,
                         uint32_t channelNum)
{
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = region;
    config.lora.use_preset = true;
    config.lora.modem_preset = preset;
    config.lora.channel_num = channelNum;
}

/** Every real region and preset, unpinned and pinned to the derived slot, tunes the documented slot at its centre. */
static void test_applyModemConfig_tunesTheDocumentedSlotForEveryRegionAndPreset()
{
    PrimaryNamed named(""); // the default channel: a blank name hashes as the preset name
    devicestate.owner.is_licensed = true;
    unsigned checked = 0;
    for (const RegionInfo *r = regions; r->code != meshtastic_Config_LoRaConfig_RegionCode_UNSET; r++) {
        for (const meshtastic_Config_LoRaConfig_ModemPreset *p = r->getAvailablePresets(); *p != MODEM_PRESET_END; p++) {
            char where[64];
            snprintf(where, sizeof(where), "%s preset %d", r->name, (int)*p);

            presetConfig(r->code, *p, 0);
            testRadio->reconfigure();
            const uint32_t expected = documentedSlot(r, config.lora, channels.getName(channels.getPrimaryIndex()));
            TEST_ASSERT_EQUAL_UINT32_MESSAGE(expected, testRadio->getChannelNum() + 1, where);
            TEST_ASSERT_TRUE_MESSAGE(RadioInterface::uses_default_frequency_slot, where);
            const float width = r->profile->spacing + 2 * r->profile->padding + testRadio->getBw() / 1000;
            const float centre = r->freqStart + testRadio->getBw() / 2000 + r->profile->padding + (expected - 1) * width;
            TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.0005f, centre, testRadio->getFreq(), where);

            config.lora.channel_num = expected; // a pin on the derived slot is still the default slot
            testRadio->reconfigure();
            TEST_ASSERT_EQUAL_UINT32_MESSAGE(expected, testRadio->getChannelNum() + 1, where);
            TEST_ASSERT_TRUE_MESSAGE(RadioInterface::uses_default_frequency_slot, where);
            checked++;
        }
    }
    devicestate.owner.is_licensed = false;
    TEST_ASSERT_GREATER_THAN_UINT32_MESSAGE(0, checked, "the region table was walked");
}

/** ITU2_70CM holds 56 slots at a custom 500 kHz, so its override slot 137 cannot apply and the name hash picks one. */
static void test_applyModemConfig_overrideSlotPastCountStaysInBand()
{
    PrimaryNamed named("Home");
    devicestate.owner.is_licensed = true; // ITU2_70CM is a licensed amateur region
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_ITU2_70CM;
    config.lora.use_preset = false;
    config.lora.bandwidth = 500;
    config.lora.spread_factor = 8;
    config.lora.coding_rate = 6;
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(56, RadioInterface::frequencySlotCount(config.lora), "precondition: 137 is past the top");

    testRadio->reconfigure();

    TEST_ASSERT_EQUAL_UINT32(documentedSlot(getRegion(config.lora.region), config.lora, "Home"), testRadio->getChannelNum() + 1);
    TEST_ASSERT_TRUE_MESSAGE(testRadio->getFreq() + testRadio->getBw() / 2000 <= 450.0f, "the slot must end inside the band");
}

/** An unclamped out-of-range pin (already persisted) makes the radio derive its slot. Programming leaves the operator config
 *  untouched, or, with radio paths off, drops the pin from it. A valid non-default preset (MediumFast on US) is kept. */
static void test_applyModemConfig_outOfRangePinDerives()
{
    PrimaryNamed named("");
    presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, 0);
    testRadio->reconfigure();
    const uint32_t derived = testRadio->getChannelNum();

    config.lora.channel_num = 999;
    testRadio->reconfigure();

    TEST_ASSERT_EQUAL_UINT32(derived, testRadio->getChannelNum());
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, config.lora.modem_preset,
                              "a failed pin must not cost the preset");
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, config.lora.channel_num, "the failed pin is dropped");
#else
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(999, config.lora.channel_num, "programming must not edit the committed config");
#endif
    TEST_ASSERT_TRUE_MESSAGE(RadioInterface::uses_default_frequency_slot, "the radio tunes the derived slot");
}

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
/** Programming resolves an effective path but never edits config.lora, so readback and save stay committed. */
static void test_applyModemConfig_programmingLeavesCommittedConfigAlone()
{
    PrimaryNamed named("Home");
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = false;
    config.lora.bandwidth = 500; // invalid for EU_868
    config.lora.spread_factor = 11;
    config.lora.coding_rate = 5;
    config.lora.tx_power = 30; // above EU_868's 27 dBm limit
    config.lora.channel_num = 5000;
    const meshtastic_Config_LoRaConfig committed = config.lora;

    testRadio->reconfigure();

    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(&committed, &config.lora, sizeof(committed), "programming must not edit config.lora");
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 250.0f, testRadio->getBw());
    TEST_ASSERT_EQUAL_INT8(27, testRadio->getPower());
    TEST_ASSERT_EQUAL_UINT32(0, testRadio->getChannelNum());

    // Resolving another candidate must not disturb the committed path either.
    meshtastic_Config_LoRaConfig other = committed;
    other.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    other.bandwidth = 125;
    other.channel_num = 0;
    other.tx_power = 10;
    RadioPathResolution res;
    TEST_ASSERT_TRUE(resolveRadioPath(other, "Other", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(&committed, &config.lora, sizeof(committed), "another candidate must not edit config.lora");
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 869.525f, testRadio->getResolvedPath().frequencyMHz);
    TEST_ASSERT_EQUAL_INT8(27, testRadio->getResolvedPath().power);
}
#endif

/** The path the drivers read holds every committed setting, whichever way this build fills it in: compare it with the
 *  resolver's. A field left at its default (RX boosted gain, say) would switch a user's setting off without a word. */
static void test_applyModemConfig_resolvedPathHoldsEverySetting()
{
    PrimaryNamed named("Home");
    for (const bool usePreset : {true, false}) {
        config.lora = meshtastic_Config_LoRaConfig_init_zero;
        config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
        config.lora.use_preset = usePreset;
        config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
        config.lora.bandwidth = 125;
        config.lora.spread_factor = 12; // long symbols, so the low data rate flag is set too
        config.lora.coding_rate = 8;
        config.lora.tx_power = 14;
        config.lora.frequency_offset = 0.01f;
        config.lora.sx126x_rx_boosted_gain = true;
        config.lora.fem_lna_mode = meshtastic_Config_LoRaConfig_FEM_LNA_Mode_ENABLED;
        RadioPathResolveOptions options;
        options.ownSettings = true;
        RadioPathResolution want;
        TEST_ASSERT_TRUE(resolveRadioPath(config.lora, "Home", options, true, want));

        testRadio->reconfigure();
        const RadioPath &got = testRadio->getResolvedPath();
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, got.rxGain, "RX boosted gain");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(want.path.rxGain, got.rxGain, "RX boosted gain");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(want.path.fem, got.fem, "front end LNA mode");
        TEST_ASSERT_EQUAL_INT8(want.path.power, got.power);
        TEST_ASSERT_EQUAL_INT(want.path.region, got.region);
        TEST_ASSERT_EQUAL_INT(want.path.usePreset, got.usePreset);
        TEST_ASSERT_EQUAL_INT(want.path.preset, got.preset);
        TEST_ASSERT_FLOAT_WITHIN(0.0005f, want.path.frequencyMHz, got.frequencyMHz);
        TEST_ASSERT_FLOAT_WITHIN(0.0005f, want.path.frequencyOffsetMHz, got.frequencyOffsetMHz);
        TEST_ASSERT_FLOAT_WITHIN(0.0005f, want.path.bandwidthKHz, got.bandwidthKHz);
        TEST_ASSERT_EQUAL_UINT8(want.path.spreadFactor, got.spreadFactor);
        TEST_ASSERT_EQUAL_UINT8(want.path.codingRate, got.codingRate);
        TEST_ASSERT_EQUAL_UINT16(want.path.preambleLength, got.preambleLength);
        TEST_ASSERT_EQUAL_HEX16(want.path.syncWord, got.syncWord);
        TEST_ASSERT_EQUAL_HEX16(want.path.flags, got.flags);
        TEST_ASSERT_EQUAL_UINT32(want.path.slot, got.slot);
    }
}

/** Driver PA compensation starts from the resolved path power every call, so repeated calls do not subtract twice. */
static void test_limitPower_appliesCompensationOnce()
{
#ifdef ARCH_PORTDUINO
    PrimaryNamed named("");
    presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, 0);
    config.lora.tx_power = 20;
    const size_t savedPoints = portduino_config.num_pa_points;
    const uint16_t savedGain = portduino_config.tx_gain_lora[0];
    portduino_config.num_pa_points = 1;
    portduino_config.tx_gain_lora[0] = 7;

    testRadio->reconfigure();
    TEST_ASSERT_EQUAL_INT8(20, testRadio->getResolvedPath().power);
    testRadio->limitPowerPublic(22);
    TEST_ASSERT_EQUAL_INT8(13, testRadio->getPower());
    testRadio->limitPowerPublic(22);
    TEST_ASSERT_EQUAL_INT8_MESSAGE(13, testRadio->getPower(), "a second driver call must not subtract the PA gain twice");

    devicestate.owner.is_licensed = true;
    testRadio->reconfigure();
    testRadio->limitPowerPublic(22);
    TEST_ASSERT_EQUAL_INT8_MESSAGE(20, testRadio->getPower(), "licensed operation bypasses PA compensation");
    config.lora.tx_power = 30;
    testRadio->reconfigure();
    TEST_ASSERT_EQUAL_INT8(30, testRadio->getResolvedPath().power);
    testRadio->limitPowerPublic(22);
    TEST_ASSERT_EQUAL_INT8_MESSAGE(22, testRadio->getPower(), "chip maximum still applies when licensed");
    devicestate.owner.is_licensed = false;

    portduino_config.num_pa_points = savedPoints;
    portduino_config.tx_gain_lora[0] = savedGain;
#endif
}

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
/** An explicit target path programs the interface without consulting or editing config.lora. */
static void test_reconfigureWithPath_programsTargetWithoutConfig()
{
    PrimaryNamed named("Home");
    presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, 0);
    config.lora.tx_power = 17;
    const meshtastic_Config_LoRaConfig committed = config.lora;
    testRadio->reconfigure();
    const RadioPath homePath = testRadio->getResolvedPath();

    meshtastic_Config_LoRaConfig target = meshtastic_Config_LoRaConfig_init_zero;
    target.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    target.use_preset = true;
    target.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    target.tx_power = 10;
    RadioPathResolution res;
    TEST_ASSERT_TRUE(resolveRadioPath(target, "Target", RadioPathResolveOptions{}, true, res));
    TEST_ASSERT_TRUE(testRadio->reconfigureWithPathPublic(res.path));

    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(&committed, &config.lora, sizeof(committed), "target programming must not edit config.lora");
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, res.path.frequencyMHz, testRadio->getFreq());
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, res.path.bandwidthKHz, testRadio->getBw());
    TEST_ASSERT_EQUAL_UINT8(res.path.spreadFactor, testRadio->getSf());
    TEST_ASSERT_EQUAL_UINT8(res.path.codingRate, testRadio->getCr());
    TEST_ASSERT_EQUAL_INT8(10, testRadio->getPower());
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, res.path.frequencyMHz, testRadio->getResolvedPath().frequencyMHz);

    TEST_ASSERT_TRUE(testRadio->reconfigureWithPathPublic(homePath));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, homePath.frequencyMHz, testRadio->getFreq());
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_RegionCode_US, testRadio->getResolvedPath().region);
}

/** An admin edit landing while a target path is programmed survives the restore to home. */
static void test_reconfigureWithPath_editMidSwitchSurvivesHomeRestore()
{
    PrimaryNamed named("Home");
    presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, 0);
    testRadio->reconfigure();

    meshtastic_Config_LoRaConfig target = meshtastic_Config_LoRaConfig_init_zero;
    target.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    target.use_preset = true;
    target.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    target.tx_power = 17;
    RadioPathResolution res;
    TEST_ASSERT_TRUE(resolveRadioPath(target, "Home", RadioPathResolveOptions{}, true, res));
    TEST_ASSERT_TRUE(testRadio->reconfigureWithPathPublic(res.path));
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, config.lora.modem_preset);

    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW;
    TEST_ASSERT_TRUE(testRadio->reconfigure());
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW, config.lora.modem_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW, testRadio->getResolvedPath().preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, testRadio->getResolvedPath().region);
}
#endif

/** limitPower enforces the chip minimum output; SX126x/STM32WL call it with -9 dBm. */
static void test_limitPower_enforcesMinimumOutput()
{
    PrimaryNamed named("");
    presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, 0);
    config.lora.tx_power = -20;
    testRadio->reconfigure();
    TEST_ASSERT_EQUAL_INT8(-20, testRadio->getResolvedPath().power);

    testRadio->limitPowerPublic(22, -9);
    TEST_ASSERT_EQUAL_INT8(-9, testRadio->getPower());
    testRadio->limitPowerPublic(22);
    TEST_ASSERT_EQUAL_INT8(-20, testRadio->getPower());
}

/** A region that names its own slot keeps it, whatever the channel is called: the custom name is not a rule. */
static void test_clampConfigLora_outOfRangePin_regionSlotOutranksACustomName()
{
    PrimaryNamed named("NYMesh");
    devicestate.owner.is_licensed = true; // ITU2_70CM is a licensed amateur region
    presetConfig(meshtastic_Config_LoRaConfig_RegionCode_ITU2_70CM, meshtastic_Config_LoRaConfig_ModemPreset_NARROW_SLOW, 999);

    RadioInterface::clampConfigLora(config.lora);

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, config.lora.channel_num, "the failed pin is dropped, not replaced by a new one");
    TEST_ASSERT_TRUE(RadioInterface::uses_default_frequency_slot);
    TEST_ASSERT_TRUE(RadioInterface::uses_custom_channel_name);
    testRadio->reconfigure();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(137, testRadio->getChannelNum() + 1, "the region's slot, not the hash of the name");
}

/** A channel-hash region repairs to the slot the name hashes to, and keeps following the name after a rename. */
static void test_clampConfigLora_outOfRangePin_channelHashRegionHashesTheName()
{
    PrimaryNamed named("NYMesh");
    presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, 999);

    RadioInterface::clampConfigLora(config.lora);

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, config.lora.channel_num, "the failed pin is dropped, not replaced by a new one");
    TEST_ASSERT_TRUE(RadioInterface::uses_default_frequency_slot);
    testRadio->reconfigure();
    TEST_ASSERT_EQUAL_UINT32(documentedSlot(getRegion(config.lora.region), config.lora, "NYMesh"),
                             testRadio->getChannelNum() + 1);

    // Why the clamp stores 0 and not the derived slot: a stored slot would stop following the name
    PrimaryNamed renamed("Brooklyn");
    testRadio->reconfigure();
    TEST_ASSERT_EQUAL_UINT32(documentedSlot(getRegion(config.lora.region), config.lora, "Brooklyn"),
                             testRadio->getChannelNum() + 1);
}

/** A pin the region holds is the operator's choice: the clamp leaves it, and it is not the default slot. */
static void test_clampConfigLora_inRangePinIsKept()
{
    PrimaryNamed named("NYMesh");
    presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, 0);
    const uint32_t derived = documentedSlot(getRegion(config.lora.region), config.lora, "NYMesh");
    config.lora.channel_num = (derived == 1) ? 2 : 1; // anything but the slot the name picks

    RadioInterface::clampConfigLora(config.lora);

    TEST_ASSERT_EQUAL_UINT32(derived == 1 ? 2 : 1, config.lora.channel_num);
    TEST_ASSERT_FALSE(RadioInterface::uses_default_frequency_slot);
    testRadio->reconfigure();
    TEST_ASSERT_EQUAL_UINT32(config.lora.channel_num, testRadio->getChannelNum() + 1);
}

// After fresh flash: coding_rate=0, use_preset=true, modem_preset=LONG_FAST
// CR should come from the preset (5 for LONG_FAST), not from the zero default.
static void test_applyModemConfig_freshFlashCodingRateNotZero()
{
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    // coding_rate is 0 (default after init_zero, same as fresh flash)

    testRadio->reconfigure();

    // LONG_FAST preset has cr=5; must never be 0
    TEST_ASSERT_EQUAL_UINT8(5, testRadio->getCr());
    TEST_ASSERT_EQUAL_UINT8(11, testRadio->getSf());
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 250.0f, testRadio->getBw());
}

// When coding_rate matches the preset exactly, should still use the preset value
static void test_applyModemConfig_codingRateMatchesPreset()
{
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    config.lora.coding_rate = 8; // LONG_SLOW default is cr=8

    testRadio->reconfigure();

    TEST_ASSERT_EQUAL_UINT8(8, testRadio->getCr());
}

// Custom CR higher than preset should be used
static void test_applyModemConfig_customCodingRateHigherThanPreset()
{
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.coding_rate = 7; // LONG_FAST preset has cr=5, 7 > 5

    testRadio->reconfigure();

    TEST_ASSERT_EQUAL_UINT8(7, testRadio->getCr());
}

// Custom CR lower than preset: preset wins (higher is more robust)
static void test_applyModemConfig_customCodingRateLowerThanPreset()
{
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    config.lora.coding_rate = 5; // LONG_SLOW preset has cr=8, 5 < 8

    testRadio->reconfigure();

    TEST_ASSERT_EQUAL_UINT8(8, testRadio->getCr());
}

// MEDIUM_TURBO performs like MEDIUM_FAST (sf=9, cr=5) but at 500 kHz. Verify the params resolve.
static void test_applyModemConfig_mediumTurbo()
{
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_TURBO;

    testRadio->reconfigure();

    TEST_ASSERT_EQUAL_UINT8(5, testRadio->getCr());
    TEST_ASSERT_EQUAL_UINT8(9, testRadio->getSf());
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 500.0f, testRadio->getBw());
}

// MEDIUM_TURBO is a 500 kHz preset, so it is invalid for EU_868 and must clamp to the region default.
static void test_clampConfigLora_mediumTurboInvalidForEU868()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.use_preset = true;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_TURBO;

    RadioInterface::clampConfigLora(cfg);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, cfg.modem_preset);
}

// MEDIUM_TURBO is valid for US (PROFILE_STD) and must be left unchanged.
static void test_clampConfigLora_mediumTurboValidForUS()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.use_preset = true;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_TURBO;

    RadioInterface::clampConfigLora(cfg);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_TURBO, cfg.modem_preset);
}

// -----------------------------------------------------------------------
// getRegionPresetMap() - region->valid-preset map sent to clients during want_config
// -----------------------------------------------------------------------

static size_t countKnownRegions()
{
    size_t n = 0;
    for (const RegionInfo *r = regions; r->code != meshtastic_Config_LoRaConfig_RegionCode_UNSET; r++)
        n++;
    return n;
}

// Every region in the firmware table (except the UNSET sentinel) must appear
// exactly once in the map, and all counts must stay within the mesh.options bounds
// (exceeding them would mean nanopb silently truncates the wire message).
static void test_regionPresetMap_coversAllRegionsWithinBounds()
{
    meshtastic_LoRaRegionPresetMap map;
    getRegionPresetMap(map);

#ifdef USERPREFS_LORACONFIG_MODEM_PRESET
    const size_t known = countKnownRegions() + 1; // + the UNSET intent entry
#else
    const size_t known = countKnownRegions();
#endif
    TEST_ASSERT_EQUAL_UINT((unsigned)known, (unsigned)map.region_groups_count);

    // Bounds derived from the generated nanopb arrays (mesh.options max_count), so
    // this stays correct if those bounds change.
    const size_t maxGroups = sizeof(map.groups) / sizeof(map.groups[0]);
    const size_t maxRegions = sizeof(map.region_groups) / sizeof(map.region_groups[0]);
    TEST_ASSERT_GREATER_THAN_UINT(0, map.groups_count);
    TEST_ASSERT_LESS_OR_EQUAL_UINT((unsigned)maxGroups, map.groups_count);
    TEST_ASSERT_LESS_OR_EQUAL_UINT((unsigned)maxRegions, map.region_groups_count);

    // Each known region appears exactly once.
    for (const RegionInfo *r = regions; r->code != meshtastic_Config_LoRaConfig_RegionCode_UNSET; r++) {
        int hits = 0;
        for (pb_size_t i = 0; i < map.region_groups_count; i++)
            if (map.region_groups[i].region == r->code)
                hits++;
        TEST_ASSERT_EQUAL_INT(1, hits);
    }
}

// The advertised presets must agree with the live region table: every preset is
// legal in its region, the default is among them, and the licensed flag matches.
static void test_regionPresetMap_matchesRegionTable()
{
    meshtastic_LoRaRegionPresetMap map;
    getRegionPresetMap(map);

    for (pb_size_t i = 0; i < map.region_groups_count; i++) {
        meshtastic_Config_LoRaConfig_RegionCode code = map.region_groups[i].region;
        uint8_t gi = map.region_groups[i].group_index;
        TEST_ASSERT_LESS_THAN_UINT(map.groups_count, gi);

        const meshtastic_LoRaPresetGroup &grp = map.groups[gi];
        const RegionInfo *r = getRegion(code);

#ifdef USERPREFS_LORACONFIG_MODEM_PRESET
        // UNSET states the pinned preset, not PROFILE_UNDEF's list, so the table checks below don't apply.
        if (code == meshtastic_Config_LoRaConfig_RegionCode_UNSET)
            continue;
#endif

        // Group's list is non-empty and within the generated array bound.
        const size_t maxPresets = sizeof(grp.presets) / sizeof(grp.presets[0]);
        TEST_ASSERT_GREATER_THAN_UINT(0, grp.presets_count);
        TEST_ASSERT_LESS_OR_EQUAL_UINT((unsigned)maxPresets, grp.presets_count);

        // Every advertised preset must be selectable from this region: either legal here,
        // or legal in a sibling the firmware will auto-swap us to (the EU 86x trio, which
        // advertises the union of the trio's presets rather than just its own).
        for (pb_size_t p = 0; p < grp.presets_count; p++) {
            bool selectable =
                r->supportsPreset(grp.presets[p]) || RadioInterface::regionSwapForPreset(code, grp.presets[p]) != nullptr;
            TEST_ASSERT_TRUE(selectable);
        }

        // The region's own enforced presets must all be advertised (advertised is a
        // superset of the enforced list, never a subset).
        const meshtastic_Config_LoRaConfig_ModemPreset *enforced = r->getAvailablePresets();
        for (size_t e = 0; e < r->getNumPresets(); e++) {
            bool advertised = false;
            for (pb_size_t p = 0; p < grp.presets_count; p++)
                if (grp.presets[p] == enforced[e])
                    advertised = true;
            TEST_ASSERT_TRUE(advertised);
        }

        // Default preset matches the table, is legal, and is present in the list.
        TEST_ASSERT_EQUAL(r->getDefaultPreset(), grp.default_preset);
        TEST_ASSERT_TRUE(r->supportsPreset(grp.default_preset));
        bool defaultInList = false;
        for (pb_size_t p = 0; p < grp.presets_count; p++)
            if (grp.presets[p] == grp.default_preset)
                defaultInList = true;
        TEST_ASSERT_TRUE(defaultInList);

        // Licensed flag matches the region's profile.
        TEST_ASSERT_EQUAL(r->profile->licensedOnly, grp.licensed_only);
    }
}

// UNSET appears only when the build pins a preset, and then states exactly that preset.
// A stock build leaves it out entirely, which clients read as "unconstrained".
static void test_regionPresetMap_unsetCarriesUserprefsIntent()
{
    meshtastic_LoRaRegionPresetMap map;
    getRegionPresetMap(map);

    const meshtastic_LoRaPresetGroup *grp = nullptr;
    for (pb_size_t i = 0; i < map.region_groups_count; i++)
        if (map.region_groups[i].region == meshtastic_Config_LoRaConfig_RegionCode_UNSET)
            grp = &map.groups[map.region_groups[i].group_index];

#ifdef USERPREFS_LORACONFIG_MODEM_PRESET
    const meshtastic_Config_LoRaConfig_ModemPreset pinned = USERPREFS_LORACONFIG_MODEM_PRESET;
    TEST_ASSERT_NOT_NULL_MESSAGE(grp, "a build that pins a preset must state it for UNSET");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1, (unsigned)grp->presets_count, "the pinned preset is the sole entry");
    TEST_ASSERT_EQUAL(pinned, grp->presets[0]);
    TEST_ASSERT_EQUAL(pinned, grp->default_preset);
    TEST_ASSERT_FALSE_MESSAGE(grp->licensed_only, "UNSET is not a licensed-only region");

    // Stating intent must not narrow what the device accepts: the firmware still takes any
    // real preset while the region is unset (#11496), so the map cannot become enforcement.
    const RegionInfo *unset = getRegion(meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    TEST_ASSERT_TRUE(unset->supportsPreset(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST));
    TEST_ASSERT_TRUE(unset->supportsPreset(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO));
#else
    TEST_ASSERT_NULL_MESSAGE(grp, "a stock build must leave UNSET out of the map entirely");
#endif
}

// In-flight packet bytes as packetPool reports them, 0 before the first alloc registers the tag.
static int32_t packetPoolLiveBytes()
{
    memaudit::Tag rows[memaudit::kMaxTags];
    size_t n = memaudit::snapshot(rows, memaudit::kMaxTags);
    for (size_t i = 0; i < n; i++)
        if (rows[i].tag && strcmp(rows[i].tag, "pktpool(live)") == 0)
            return rows[i].bytes;
    return 0;
}

// Oversize is refused at the radio queue in Router::send(). If one ever gets this far the memcpy is
// clamped instead of failing, and the packet stays the caller's to release.
static void test_beginSending_oversizedPayloadIsClamped()
{
    const int32_t liveBefore = packetPoolLiveBytes();

    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    // Without this the check below would also pass against a dead probe.
    TEST_ASSERT_GREATER_THAN_INT32(liveBefore, packetPoolLiveBytes());

    p->from = 0x12345678;
    p->to = 0x87654321;
    p->id = 0x10203040;
    p->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p->encrypted.size = MAX_RADIO_PAYLOAD_LEN + 10;

    TEST_ASSERT_EQUAL_UINT_MESSAGE(MAX_LORA_PAYLOAD_LEN, testRadio->beginSendingPublic(p),
                                   "an oversized payload must be clamped to the PHY limit, not rejected");
    TEST_ASSERT_EQUAL_PTR_MESSAGE(p, testRadio->getSendingPacket(), "beginSending must still take the packet");

    // beginSending has no failure path that releases, so the packet is ours to free.
    testRadio->clearSendingPacketForTest();
    packetPool.release(p);
    TEST_ASSERT_EQUAL_INT32(liveBefore, packetPoolLiveBytes());
}

// The clamp must not shorten ordinary traffic, and a maximum-size frame must still fit the PHY.
static void test_beginSending_fittingPayloadIsSentWhole()
{
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    p->from = 0x12345678;
    p->to = 0x87654321;
    p->id = 0x10203041;
    p->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p->encrypted.size = MAX_RADIO_PAYLOAD_LEN;

    TEST_ASSERT_EQUAL_UINT_MESSAGE(MAX_LORA_PAYLOAD_LEN, testRadio->beginSendingPublic(p),
                                   "the largest allowed payload must produce a frame at the PHY limit");
    testRadio->clearSendingPacketForTest();
    packetPool.release(p);
}

// -----------------------------------------------------------------------
// computePacketTime(): RadioLib error codes must never be read as durations (#11935)
// -----------------------------------------------------------------------

// computePacketTime() is a template over the driver, so only the calls it makes have to exist.
class FakeLoraRadio
{
  public:
    RadioLibTime_t reportedTimeOnAir = 0;   // what getTimeOnAir() answers
    RadioLibTime_t calculatedTimeOnAir = 0; // what calculateTimeOnAir() answers
    int16_t headerInfoResult = RADIOLIB_ERR_UNSUPPORTED;
    uint8_t headerCodingRate = 0;
    bool headerCrcEnabled = true;

    uint32_t calculateCalls = 0;
    uint32_t timeOnAirCalls = 0;
    uint32_t headerInfoCalls = 0;
    uint8_t lastCodingRate = 0;
    bool lastCrcEnabled = false;

    RadioLibTime_t getTimeOnAir(size_t)
    {
        timeOnAirCalls++;
        return reportedTimeOnAir;
    }

    RadioLibTime_t calculateTimeOnAir(ModemType_t, DataRate_t dr, PacketConfig_t pc, size_t)
    {
        calculateCalls++;
        lastCodingRate = dr.lora.codingRate;
        lastCrcEnabled = pc.lora.crcEnabled;
        return calculatedTimeOnAir;
    }

    int16_t getLoRaRxHeaderInfo(uint8_t *cr, bool *crc)
    {
        headerInfoCalls++;
        if (headerInfoResult == RADIOLIB_ERR_NONE) {
            *cr = headerCodingRate;
            *crc = headerCrcEnabled;
        }
        return headerInfoResult;
    }
};

// A PhysicalLayer that answers its IRQ flags, each generic RadioLib IRQ mapped to its own bit, and the
// airtime it is asked for. A clear takes the bit down, as a chip's does.
class FakeIrqRadio : public PhysicalLayer
{
  public:
    uint32_t irqFlags = 0;
    RadioLibTime_t timeOnAirUsec = 0; // what calculateTimeOnAir() answers; 0 reads as an error
    RadioLibTime_t timeOnAirUsecBySf[13] = {};
    bool useTimeOnAirBySf = false;
    uint8_t lastCodingRate = 0; // the CR it was asked to time, so a caller's worst case is visible
    bool lastCrcEnabled = false;

    FakeIrqRadio()
    {
        for (uint8_t i = 0; i < sizeof(irqMap) / sizeof(irqMap[0]); i++)
            irqMap[i] = 1UL << i;
    }

    // What clearIrq() retired, and the register it retired it from: PhysicalLayer::clearIrq() maps the
    // generic flags and hands them to clearIrqFlags(), which is the chip-specific half the fake stands in for.
    uint32_t clearedIrqFlags = 0;

    uint32_t getIrqFlags() override { return irqFlags; }
    int16_t clearIrqFlags(uint32_t irq) override
    {
        clearedIrqFlags |= irq;
        irqFlags &= ~irq;
        return RADIOLIB_ERR_NONE;
    }
    RadioLibTime_t calculateTimeOnAir(ModemType_t, DataRate_t dr, PacketConfig_t pc, size_t) override
    {
        lastCodingRate = dr.lora.codingRate;
        lastCrcEnabled = pc.lora.crcEnabled;
        if (useTimeOnAirBySf && dr.lora.spreadingFactor < 13)
            return timeOnAirUsecBySf[dr.lora.spreadingFactor];
        return timeOnAirUsec;
    }
    Module *getMod() override { return nullptr; }

    // The frame in the chip's buffer, which readData() hands out with a good CRC verdict and its flags cleared
    uint8_t rxFrame[64] = {};
    size_t rxFrameLen = 0;
    size_t getPacketLength(bool) override { return rxFrameLen; }
    int16_t readData(uint8_t *data, size_t len) override
    {
        memcpy(data, rxFrame, len);
        irqFlags = 0;
        return RADIOLIB_ERR_NONE;
    }
};

// Test shim: no chip, just the modem parameters computePacketTime() reads.
class TestableRadioLibInterface : public RadioLibInterface
{
  public:
    explicit TestableRadioLibInterface(PhysicalLayer *phy = nullptr)
        : RadioLibInterface(nullptr, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, phy)
    {
    }

    // What getPacketTime() answers, so checkStaleRxFlags() has a max-packet window to time against
    uint32_t packetTimeMs = 0;
    uint32_t launchCount = 0;
    meshtastic_MeshPacket *lastLaunchedPacket = nullptr;

    void setModem(uint8_t spreadFactor, float bandwidth, uint8_t codingRate)
    {
        sf = spreadFactor;
        bw = bandwidth;
        cr = codingRate;
    }

    uint32_t computePacketTimePublic(FakeLoraRadio &radio, uint32_t pl, bool received, bool useRxHeaderInfo = true)
    {
        return computePacketTime(radio, pl, received, useRxHeaderInfo);
    }

    static bool isRadioLibTimeErrorPublic(RadioLibTime_t usec) { return isRadioLibTimeError(usec); }

    uint32_t maxRxFrameMsecPublic() { return maxRxFrameMsec(); }
    bool preambleHoldActivePublic() { return preambleHoldActive(); }
    bool preambleHoldPeekablePublic() { return preambleHoldPeekable(); }
    void setPreambleLength(uint16_t len) { preambleLength = len; }
    bool receiveDetectedPublic(uint16_t irq) { return receiveDetected(irq, kFakeHeaderValid, kFakePreambleDetected); }
    void checkCadHandoffTimeoutPublic() { checkCadHandoffTimeout(); }
    void setCadHandoffStart(uint32_t ms) { cadHandoffRxStart = ms; }
    uint32_t cadHandoffStart() const { return cadHandoffRxStart; }

    RadioPath armedPaths[2];
    uint8_t armedCount = 0;
    void setArmedPaths(const RadioPath *paths, uint8_t count)
    {
        armedCount = count > 2 ? 2 : count;
        for (uint8_t i = 0; i < armedCount; i++)
            armedPaths[i] = paths[i];
    }
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    uint8_t armedReceivePaths(RadioPath *out, uint8_t maxCount) const override
    {
        if (!out || maxCount == 0)
            return 0;
        const uint8_t count = armedCount ? armedCount : 1;
        const uint8_t n = count < maxCount ? count : maxCount;
        if (!armedCount) {
            out[0] = resolvedPath;
        } else {
            for (uint8_t i = 0; i < n; i++)
                out[i] = armedPaths[i];
        }
        return n;
    }
#endif

    // Chip IRQ masks, as each driver passes its own to receiveDetected()
    static constexpr uint16_t kFakeHeaderValid = 1 << 1;
    static constexpr uint16_t kFakePreambleDetected = 1 << 2;

    // What a chip with a receive FIFO is asked to drop when a frame is given up on unread
    uint32_t discardedRxFrames = 0;
    void discardUnreadRxFrame() override { discardedRxFrames++; }
    void clearReadIrqsPublic() { clearReadIrqs(); }

    // The received LoRa header's CRC flag as the chip reports it; headerInfoValid false is a chip that reports none
    bool headerInfoValid = false;
    bool headerHasCrc = true;
    bool readRxHeaderInfo(uint8_t &cr, bool &hasCRC) override
    {
        cr = 1;
        hasCRC = headerHasCrc;
        return headerInfoValid;
    }

    // What the chip's RX FIFO answers for the length readData() is about to read; true is a chip that cannot tell
    bool fifoHoldsFrame = true;
    uint32_t fifoChecks = 0;
    bool rxFifoHoldsFrame(size_t) override
    {
        fifoChecks++;
        return fifoHoldsFrame;
    }

    // The radio thread reading the frame behind RX_DONE off the chip
    void receiveOnThread()
    {
        isReceiving = true;
        handleReceiveInterrupt();
    }

    // A frame the readout task already took, with the header info it read alongside
    void receiveCaptured(const uint8_t *frame, size_t len, bool headerValid, bool hasCRC)
    {
        memcpy(&radioBuffer, frame, len);
        CapturedRxInfo info = {};
        info.state = RADIOLIB_ERR_NONE;
        info.len = (uint16_t)len;
        info.rxCR = 1;
        info.hasCRC = hasCRC;
        info.headerInfoValid = headerValid;
        handleReceiveInterrupt(&info);
    }

    // What a driver whose RX buffer pointer can slip is asked to do at the re-arm; resyncResets is its answer
    uint32_t rxResyncs = 0;
    bool resyncResets = true;
    bool resyncLeavesOffline = false; // a reset whose setup failed, as LR11x0Interface reports it
    bool resyncRxBuffer() override
    {
        rxResyncs++;
        if (resyncLeavesOffline)
            rxOffline = true;
        return resyncResets;
    }
    void rearmReceivePublic() { rearmReceive(); }

    // A driver that sees a header error behind RX_DONE, and whether its running RX can be resumed
    bool headerErrorAtRxDone = false;
    bool rxResumes = false;
    uint32_t rxStarts = 0;
    bool rxDoneWithHeaderError() override { return headerErrorAtRxDone; }
    bool bufferCanSlip = true;
    bool rxBufferCanSlip() override { return bufferCanSlip; }
    void setStandbyPublic() { RadioLibInterface::setStandby(); }
    bool resumeRunningReceive() override
    {
        if (rxResumes)
            isReceiving = true;
        return rxResumes;
    }
    void startReceive() override
    {
        rxStarts++;
        RadioLibInterface::startReceive();
    }
    bool rxOfflinePublic() const { return rxOffline; }
    bool isReceivingPublic() const { return isReceiving; }

    // Chip-specific hooks this test never reaches
    uint32_t getPacketTime(uint32_t, bool) override { return packetTimeMs; }
    int16_t getCurrentRSSI() override { return 0; }
    bool isChannelActive() override { return false; }
    bool isActivelyReceiving() override { return false; }
    void addReceiveMetadata(meshtastic_MeshPacket *) override {}
    void setRadioIsr(void (*)()) override {}
    void clearRadioIsr() override {}

    // Launch test seams: a successful startSend() records its packet without a chip behind it.
    void configHardwareForSend() override {}
    int16_t launchTransmit(size_t) override
    {
        lastLaunchedPacket = sendingPacket;
        launchCount++;
        return RADIOLIB_ERR_NONE;
    }
    void runThreadForTest() { run(); }
    void clearSendingPacketForTest() { sendingPacket = nullptr; }
    long pendingTxDelayForTest() { return tillRun(millis()); }
};

static TestableRadioLibInterface *makeTestableRadioLibInterface()
{
    auto *radioIf = new TestableRadioLibInterface();
    radioIf->setModem(11, 250.0f, 5); // LONG_FAST
    return radioIf;
}

// A healthy chip answers getTimeOnAir(), and that answer is what we report.
static void test_computePacketTime_txUsesTheRadiosOwnAnswer()
{
    auto *radioIf = makeTestableRadioLibInterface();
    FakeLoraRadio radio;
    radio.reportedTimeOnAir = 123456; // usec
    radio.calculatedTimeOnAir = 999000;

    TEST_ASSERT_EQUAL_UINT32(123, radioIf->computePacketTimePublic(radio, 32, false));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radio.calculateCalls, "a working radio must not need the fallback");

    delete radioIf;
}

// WRONG_MODEM read as a duration is 4294967ms of airtime for one packet, which stops the node
// transmitting until it is rebooted.
static void test_computePacketTime_txFallsBackWhenTheRadioReportsAnError()
{
    auto *radioIf = makeTestableRadioLibInterface();
    FakeLoraRadio radio;
    radio.reportedTimeOnAir = (RadioLibTime_t)RADIOLIB_ERR_WRONG_MODEM;
    radio.calculatedTimeOnAir = 500000; // usec, from the modem config we asked for

    uint32_t msec = radioIf->computePacketTimePublic(radio, 32, false);

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(500, msec, "an error must fall back to the configured modem, not be divided by 1000");
    TEST_ASSERT_EQUAL_UINT32(1, radio.calculateCalls);

    delete radioIf;
}

// If the fallback fails too, report no airtime rather than let a code reach the airtime windows.
static void test_computePacketTime_reportsNoAirtimeWhenNothingCanBeComputed()
{
    auto *radioIf = makeTestableRadioLibInterface();
    FakeLoraRadio radio;
    radio.reportedTimeOnAir = (RadioLibTime_t)RADIOLIB_ERR_WRONG_MODEM;
    radio.calculatedTimeOnAir = (RadioLibTime_t)RADIOLIB_ERR_INVALID_CODING_RATE;

    TEST_ASSERT_EQUAL_UINT32(0, radioIf->computePacketTimePublic(radio, 32, false));

    delete radioIf;
}

// The RX path still takes coding rate and CRC from the header, and is guarded the same way.
static void test_computePacketTime_rxUsesHeaderInfoAndIsGuarded()
{
    auto *radioIf = makeTestableRadioLibInterface();
    FakeLoraRadio radio;
    radio.headerInfoResult = RADIOLIB_ERR_NONE;
    radio.headerCodingRate = 2; // raw header value for 4/6
    radio.headerCrcEnabled = false;
    radio.calculatedTimeOnAir = 78000;

    TEST_ASSERT_EQUAL_UINT32(78, radioIf->computePacketTimePublic(radio, 32, true));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(6, radio.lastCodingRate, "raw header coding rate must become a denominator");
    TEST_ASSERT_FALSE(radio.lastCrcEnabled);

    radio.calculatedTimeOnAir = (RadioLibTime_t)RADIOLIB_ERR_WRONG_MODEM;
    TEST_ASSERT_EQUAL_UINT32(0, radioIf->computePacketTimePublic(radio, 32, true));

    delete radioIf;
}

// The LR2021 times received frames without the header info: the chip ORs every received header's coding rate into
// one field, so a receiver configured 4/5 (raw 1) reports raw 7 once frames at 4/6 and 4/8 have been on air, and
// keeps it for the session. That reads as 4/8 below, timing a 200-byte frame about 55% long. So the configured rate
// and CRC are used, and neither the header nor the chip's own airtime answer is asked for.
static void test_computePacketTime_rxWithoutHeaderInfoUsesConfiguredModem()
{
    auto *radioIf = makeTestableRadioLibInterface(); // configured 4/5
    FakeLoraRadio radio;
    radio.headerInfoResult = RADIOLIB_ERR_NONE;
    radio.headerCodingRate = 7; // 1|2|4: the configured 4/5 ORed with frames at 4/6 and 4/8, read below as 4/8
    radio.headerCrcEnabled = false;
    radio.calculatedTimeOnAir = 79000;
    radio.reportedTimeOnAir = 999000;

    TEST_ASSERT_EQUAL_UINT32(79, radioIf->computePacketTimePublic(radio, 32, true, false));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(5, radio.lastCodingRate, "the configured coding rate must be timed, not the header's");
    TEST_ASSERT_TRUE_MESSAGE(radio.lastCrcEnabled, "the configured CRC setting must be timed, not the header's");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radio.headerInfoCalls, "the header info must not be read at all");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radio.timeOnAirCalls, "a received frame must not be timed as our own TX");

    // TX is unchanged: the chip's own answer still wins
    radio.reportedTimeOnAir = 123456;
    TEST_ASSERT_EQUAL_UINT32(123, radioIf->computePacketTimePublic(radio, 32, false, false));

    delete radioIf;
}

// Every RADIOLIB_ERR_* is rejected, every duration a LoRa packet can actually take is kept.
static void test_isRadioLibTimeError_separatesCodesFromDurations()
{
    TEST_ASSERT_TRUE(TestableRadioLibInterface::isRadioLibTimeErrorPublic((RadioLibTime_t)RADIOLIB_ERR_WRONG_MODEM));
    TEST_ASSERT_TRUE(TestableRadioLibInterface::isRadioLibTimeErrorPublic((RadioLibTime_t)RADIOLIB_ERR_UNKNOWN));
    TEST_ASSERT_TRUE(TestableRadioLibInterface::isRadioLibTimeErrorPublic((RadioLibTime_t)RADIOLIB_ERR_SPI_CMD_FAILED));
    TEST_ASSERT_TRUE_MESSAGE(TestableRadioLibInterface::isRadioLibTimeErrorPublic(0), "the PhysicalLayer stub answers 0");

    TEST_ASSERT_FALSE(TestableRadioLibInterface::isRadioLibTimeErrorPublic(1));
    TEST_ASSERT_FALSE(TestableRadioLibInterface::isRadioLibTimeErrorPublic(123456));
    // ~229s: SF12 at 7.8kHz with a full 255-byte frame, the slowest packet that can be configured.
    TEST_ASSERT_FALSE(TestableRadioLibInterface::isRadioLibTimeErrorPublic(229ul * 1000ul * 1000ul));
}

// clearReadIrqs() is how every early out gives up on a received frame unread: the readout task's bad length and full
// ring, and the radio thread's bad length, unset region and failed readData(). The LR2021 receives into a FIFO that only
// RadioLib's readData() empties, so r113 found each such drop left the frame's bytes at the front of the FIFO, and the
// next frame was read out on top of them and failed to decode - 37 of 37 drops on an X1.
//
// Pinned: dropping a frame's flags also asks the chip to drop the frame. Regression guarded: a drop path that clears
// only the IRQs, which corrupts the following frame on an LR2021 and is invisible on every other chip.

static void test_clearReadIrqs_alsoDiscardsTheUnreadFrame()
{
    FakeIrqRadio phy;
    TestableRadioLibInterface radioIf(&phy);
    phy.irqFlags = (1UL << RADIOLIB_IRQ_RX_DONE);

    radioIf.clearReadIrqsPublic();

    TEST_ASSERT_EQUAL_UINT32(1, radioIf.discardedRxFrames);
}

// A dropped frame's HEADER_VALID is the same hazard one step earlier: left latched, it starts the stale-flag window,
// and the next frame's own HEADER_VALID lands on a bit already set, so that window is never restarted and its expiry
// re-arms RX over a live frame. Regression guarded: clearing only RX_DONE and CRC_ERR, which leaves the dead frame's
// header and preamble to time the next frame's window.
static void test_clearReadIrqs_retiresTheDeadFramesHeaderAndPreamble()
{
    FakeIrqRadio phy;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->packetTimeMs = 100;
    const uint32_t rxDone = phy.getIrqMapped(1UL << RADIOLIB_IRQ_RX_DONE);
    const uint32_t valid = phy.getIrqMapped(1UL << RADIOLIB_IRQ_HEADER_VALID);
    const uint32_t preamble = phy.getIrqMapped(1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED);

    // A frame arrived and nobody will read it out, so its flags are all still up
    Time::setTestMillis(1000);
    phy.irqFlags = rxDone | valid | preamble;
    radioIf->clearReadIrqsPublic();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, phy.irqFlags & (valid | preamble), "the dead frame's header must go with its RX_DONE");

    // Nothing is latched, so the poll has no window to start
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32(0, radioIf->rxFlagsSeenMs);

    // The next frame's header starts its own window, timed from here and not from the dead frame
    Time::setTestMillis(1100);
    phy.irqFlags = valid | preamble;
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1100, radioIf->rxFlagsSeenMs, "the live frame's header must time its own window");
    TEST_ASSERT_TRUE(radioIf->rxFlagsSeenValidHeader);

    // Still inside that window one max packet after the drop: the live frame is not re-armed over
    Time::setTestMillis(1150);
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32(1100, radioIf->rxFlagsSeenMs);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(valid, phy.irqFlags & valid, "the live frame's header must still be latched");

    Time::useRealClock();
    delete radioIf;
}

// Counts the frames handleReceiveInterrupt() hands on, and gives each back to the pool
class CountingRxRouter : public Router
{
  public:
    uint32_t received = 0;
    void enqueueReceivedMessage(meshtastic_MeshPacket *p) override
    {
        received++;
        packetPool.release(p);
    }
};

// What the readout needs around it: a router to deliver to and the airtime log every exit writes
struct RxDeliveryRig {
    CountingRxRouter counter;
    Router *savedRouter = router;
    AirTime *savedAirTime = airTime;
    bool installedPowerMon = false; // a re-arm reports through powerMon, which boot normally creates
    uint8_t frame[sizeof(PacketHeader) + 4] = {};

    RxDeliveryRig()
    {
        router = &counter;
        airTime = new AirTime();
        if (!powerMon) {
            powerMonInit();
            installedPowerMon = true;
        }
        PacketHeader h = {};
        h.to = NODENUM_BROADCAST;
        h.from = 0x0e807cf0;
        h.id = 0x1234;
        h.flags = 0x63; // hop_start 3, hop_limit 3
        h.channel = 8;
        memcpy(frame, &h, sizeof(h));
        memset(frame + sizeof(h), 0x5A, sizeof(frame) - sizeof(h));
    }
    ~RxDeliveryRig()
    {
        if (installedPowerMon) {
            delete powerMon;
            powerMon = nullptr;
        }
        delete airTime;
        airTime = savedAirTime;
        router = savedRouter;
    }
};

// The SX126x, LR11x0 and SX128x check a payload CRC only when the received LoRa header says the sender added one. Noise
// that happens to decode as a valid header with that flag clear comes out of readData() as RADIOLIB_ERR_NONE, with
// whatever the chip demodulated as its payload, and reaches the router as a packet from a node that does not exist.
// Every Meshtastic sender sets the flag, so a frame without it is dropped as a damaged header, as RadioLib does on SX127x.
//
// Pinned, on the readout task's captured path: a header that omits the CRC is dropped and counted bad; one that carries
// it, or a chip that cannot report the header (the LR2021), is delivered. Regression guarded: a receive path that takes
// readData()'s verdict alone and passes CRC-less noise to the router.
static void test_handleReceiveInterrupt_capturedFrameWithoutHeaderCrcIsDropped()
{
    RxDeliveryRig rig;
    TestableRadioLibInterface radioIf;

    radioIf.receiveCaptured(rig.frame, sizeof(rig.frame), true, false);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, rig.counter.received, "a frame whose header omits the CRC must not be delivered");
    TEST_ASSERT_EQUAL_UINT32(1, radioIf.rxBad);
    TEST_ASSERT_EQUAL_UINT32(0, radioIf.rxGood);

    radioIf.receiveCaptured(rig.frame, sizeof(rig.frame), true, true);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, rig.counter.received, "a frame whose header carries the CRC is delivered");

    radioIf.receiveCaptured(rig.frame, sizeof(rig.frame), false, false);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, rig.counter.received, "a chip that reports no header info must still deliver");
    TEST_ASSERT_EQUAL_UINT32(2, radioIf.rxGood);
    TEST_ASSERT_EQUAL_UINT32(1, radioIf.rxBad);
}

// The same verdict where the radio thread reads the frame off the chip itself (every target without the readout task):
// the header's CRC flag is read while the chip still holds this frame's status. Regression guarded: the thread path
// skipping the check, or reading the flag but delivering anyway.
static void test_handleReceiveInterrupt_threadFrameWithoutHeaderCrcIsDropped()
{
    RxDeliveryRig rig;
    FakeIrqRadio phy;
    TestableRadioLibInterface radioIf(&phy);
    memcpy(phy.rxFrame, rig.frame, sizeof(rig.frame));
    phy.rxFrameLen = sizeof(rig.frame);
    radioIf.headerInfoValid = true;

    radioIf.headerHasCrc = false;
    phy.irqFlags = 1UL << RADIOLIB_IRQ_RX_DONE;
    radioIf.receiveOnThread();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, rig.counter.received, "a frame whose header omits the CRC must not be delivered");
    TEST_ASSERT_EQUAL_UINT32(1, radioIf.rxBad);

    radioIf.headerHasCrc = true;
    phy.irqFlags = 1UL << RADIOLIB_IRQ_RX_DONE;
    radioIf.receiveOnThread();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, rig.counter.received, "a frame whose header carries the CRC is delivered");
    TEST_ASSERT_EQUAL_UINT32(1, radioIf.rxGood);
}

// The LR2021 has been caught latching RX_DONE, with a valid header, no CRC error and a 104-byte length in its packet
// status, over an RX FIFO holding 0 bytes. readData() reads the length it is given whatever the FIFO holds, so the
// filler came back as RADIOLIB_ERR_NONE: 104 bytes of 0xFF, which decodes as a packet from 0xFFFFFFFF. A filler byte
// other than 0xFF gives a plausible sender instead, and a NodeDB entry for a node that does not exist.
//
// Pinned, on the radio thread's read: the FIFO is asked before readData() empties it; a short FIFO turns readData()'s
// clean verdict into a bad frame that is not delivered, and is not cleared a second time - readData() already dropped
// the flags, and clearing again could take the RX_DONE of a frame that arrived since. A FIFO that holds the frame is
// delivered as before. Regression guarded: trusting the packet status length over what the chip actually received.
static void test_handleReceiveInterrupt_threadFrameWithShortRxFifoIsDropped()
{
    RxDeliveryRig rig;
    FakeIrqRadio phy;
    TestableRadioLibInterface radioIf(&phy);
    memcpy(phy.rxFrame, rig.frame, sizeof(rig.frame));
    phy.rxFrameLen = sizeof(rig.frame);

    radioIf.fifoHoldsFrame = false;
    phy.irqFlags = 1UL << RADIOLIB_IRQ_RX_DONE;
    radioIf.receiveOnThread();
    TEST_ASSERT_EQUAL_UINT32(1, radioIf.fifoChecks);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, rig.counter.received, "a frame the FIFO does not hold must not be delivered");
    TEST_ASSERT_EQUAL_UINT32(1, radioIf.rxBad);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radioIf.discardedRxFrames, "readData() already cleared this frame");

    radioIf.fifoHoldsFrame = true;
    phy.irqFlags = 1UL << RADIOLIB_IRQ_RX_DONE;
    radioIf.receiveOnThread();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, rig.counter.received, "a frame the FIFO holds is delivered");
    TEST_ASSERT_EQUAL_UINT32(1, radioIf.rxGood);
    TEST_ASSERT_EQUAL_UINT32(1, radioIf.rxBad);
}

// An LR11x0 (LR1110 on the T1000-E) can slip its RX buffer pointer on a damaged frame: the chip moves its buffer base 8
// bytes while the offset GetRxBufferStatus reports moves 4 (Lora-net/SWDR001#9). Every later frame is then read from 4
// bytes before where the chip wrote it, which puts 4 zero bytes in `to` and shifts every other field one slot along. In
// the field the node decoded nothing until it next transmitted or rebooted, and it relayed one of those frames as is.
//
// Pinned: a frame addressed to node 0 is not delivered and counts as bad. No sender addresses node 0, so this costs a
// healthy radio nothing. Regression guarded: delivering a misread frame, which the router would take at face value and,
// for a shifted broadcast, relay onto the mesh with a garbage header.
static void test_handleReceiveInterrupt_frameToNodeZeroIsDropped()
{
    RxDeliveryRig rig;
    TestableRadioLibInterface radioIf;
    uint8_t toZero[sizeof(rig.frame)];
    memcpy(toZero, rig.frame, sizeof(toZero));
    PacketHeader h;
    memcpy(&h, toZero, sizeof(h));
    h.to = 0;
    memcpy(toZero, &h, sizeof(h));

    radioIf.receiveCaptured(toZero, sizeof(toZero), true, true);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, rig.counter.received, "a frame addressed to node 0 must not be delivered");
    TEST_ASSERT_EQUAL_UINT32(1, radioIf.rxBad);
    TEST_ASSERT_EQUAL_UINT32(0, radioIf.rxGood);

    radioIf.receiveCaptured(rig.frame, sizeof(rig.frame), true, true);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, rig.counter.received, "a broadcast is delivered as before");
    TEST_ASSERT_EQUAL_UINT32(1, radioIf.rxGood);
}

// A frame addressed to node 0 is what a slipped LR11x0 delivers, and also what is left of a single frame whose start was wiped
// in the buffer. Restarting RX answers both; a second such frame in a row means it did not help, and then the re-arm asks
// the driver to put its RX buffer back in step, which resets the chip.
//
// Pinned: one frame to node 0 restarts RX without a reset; a second in a row leads to one resync; a good frame between
// two starts the count again; a too-short frame resets nothing. Regression guarded: a chip reset, and the frames it loses,
// for every wiped frame, or a slipped LR11x0 left deaf until it happens to transmit.
static void test_rearmReceive_resyncsAfterTwoNodeZeroFrames()
{
    RxDeliveryRig rig;
    TestableRadioLibInterface radioIf;
    radioIf.rxResumes = true;
    uint8_t toZero[sizeof(rig.frame)];
    memcpy(toZero, rig.frame, sizeof(toZero));
    memset(toZero + offsetof(PacketHeader, to), 0, sizeof(PacketHeader::to));
    auto receive = [&radioIf](const uint8_t *frame, size_t len) {
        radioIf.receiveCaptured(frame, len, true, true);
        radioIf.rearmReceivePublic();
    };

    receive(rig.frame, sizeof(PacketHeader) - 1);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radioIf.rxResyncs, "a too-short frame must not reset the chip");

    receive(toZero, sizeof(toZero));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radioIf.rxStarts, "one frame to node 0 restarts RX");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radioIf.rxResyncs, "and does not reset the chip");
    receive(rig.frame, sizeof(rig.frame));
    receive(toZero, sizeof(toZero));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, radioIf.rxStarts, "a good frame leaves RX running");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radioIf.rxResyncs, "a good frame between two starts the count again");

    receive(toZero, sizeof(toZero));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radioIf.rxResyncs, "a second in a row must ask for a resync");
    TEST_ASSERT_TRUE_MESSAGE(radioIf.isReceivingPublic(), "a reset that succeeded is followed by RX");
    receive(toZero, sizeof(toZero));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radioIf.rxResyncs, "after a reset, one frame is again not enough");
    receive(toZero, sizeof(toZero));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, radioIf.rxResyncs, "and two are");
}

// handleReceiveInterrupt() in src/mesh/RadioLibInterface.cpp: the readout task can hand over several frames before
// rearmReceive() restarts RX, so two frames to node 0 in one batch say nothing about whether the restart helped.
//
// Pinned: such a batch restarts RX once without a reset, and the next frame to node 0 after that restart asks for the
// resync. Regression guarded: a chip reset before the restart was tried.
static void test_rearmReceive_nodeZeroFramesInOneBatchRestartRxFirst()
{
    RxDeliveryRig rig;
    TestableRadioLibInterface radioIf;
    radioIf.rxResumes = true;
    memset(rig.frame + offsetof(PacketHeader, to), 0, sizeof(PacketHeader::to));

    radioIf.receiveCaptured(rig.frame, sizeof(rig.frame), true, true);
    radioIf.receiveCaptured(rig.frame, sizeof(rig.frame), true, true);
    radioIf.rearmReceivePublic();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radioIf.rxResyncs, "no reset before the restart was tried");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radioIf.rxStarts, "the batch restarts RX once");

    radioIf.receiveCaptured(rig.frame, sizeof(rig.frame), true, true);
    radioIf.rearmReceivePublic();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radioIf.rxResyncs, "a frame to node 0 after the restart must ask for a resync");
}

// handleReceiveInterrupt() in src/mesh/RadioLibInterface.cpp, where the radio thread reads the frame itself: a header error
// on that same frame asks for a restart too, before the frame is seen to be addressed to node 0.
//
// Pinned: a frame to node 0 after the restart asks for the resync, header error or not. Regression guarded: taking the
// frame's own request for a restart that is still waiting, and never resetting a chip the restart does not help.
static void test_rearmReceive_nodeZeroFrameWithHeaderErrorStillResyncs()
{
    RxDeliveryRig rig;
    FakeIrqRadio phy;
    TestableRadioLibInterface radioIf(&phy);
    memset(rig.frame + offsetof(PacketHeader, to), 0, sizeof(PacketHeader::to));
    memcpy(phy.rxFrame, rig.frame, sizeof(rig.frame));
    phy.rxFrameLen = sizeof(rig.frame);
    radioIf.rxResumes = true;
    radioIf.headerErrorAtRxDone = true;

    phy.irqFlags = 1UL << RADIOLIB_IRQ_RX_DONE;
    radioIf.receiveOnThread();
    radioIf.rearmReceivePublic();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radioIf.rxResyncs, "the first frame restarts RX only");
    TEST_ASSERT_EQUAL_UINT32(1, radioIf.rxStarts);

    phy.irqFlags = 1UL << RADIOLIB_IRQ_RX_DONE;
    radioIf.receiveOnThread();
    radioIf.rearmReceivePublic();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radioIf.rxResyncs, "the restart did not help, so the second must ask for a resync");
}

// Pinned: standby spends a waiting RX restart, and a chip whose RX buffer cannot slip never asks for one. Regression guarded:
// restarting over the RX a CAD handoff has just started, or over a healthy RX on every other radio.
static void test_rearmReceive_doesNotRestartRxAfterStandbyOrOnOtherChips()
{
    RxDeliveryRig rig;
    TestableRadioLibInterface radioIf;
    radioIf.rxResumes = true;
    PacketHeader h;
    memcpy(&h, rig.frame, sizeof(h));
    h.to = 0;
    memcpy(rig.frame, &h, sizeof(h));

    radioIf.receiveCaptured(rig.frame, sizeof(rig.frame), true, true);
    radioIf.rearmReceivePublic();
    radioIf.rxStarts = 0;
    radioIf.receiveCaptured(rig.frame, sizeof(rig.frame), true, true);
    radioIf.setStandbyPublic();
    radioIf.rearmReceivePublic();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radioIf.rxStarts, "standby already did what the restart was for");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radioIf.rxResyncs, "and what the reset was for");

    radioIf.bufferCanSlip = false;
    radioIf.receiveCaptured(rig.frame, sizeof(rig.frame), true, true);
    radioIf.receiveCaptured(rig.frame, sizeof(rig.frame), true, true);
    radioIf.rearmReceivePublic();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radioIf.rxStarts, "a chip without the fault keeps its running RX");
    TEST_ASSERT_EQUAL_UINT32(0, radioIf.rxResyncs);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, rig.counter.received, "and the frame is still dropped");
}

// After RX_DONE with a header error an LR11x0's RX buffer pointer cannot be trusted. Going through standby puts it right.
//
// Pinned, on the radio thread's read: RX_DONE with a header error makes the next re-arm start RX afresh, once, without a
// chip reset; without one the running RX is resumed. Regression guarded: resuming a slipped RX, after which every
// frame is misread.
static void test_rearmReceive_restartsRxAfterHeaderErrorAtRxDone()
{
    RxDeliveryRig rig;
    FakeIrqRadio phy;
    TestableRadioLibInterface radioIf(&phy);
    memcpy(phy.rxFrame, rig.frame, sizeof(rig.frame));
    phy.rxFrameLen = sizeof(rig.frame);
    radioIf.rxResumes = true;

    phy.irqFlags = 1UL << RADIOLIB_IRQ_RX_DONE;
    radioIf.receiveOnThread();
    radioIf.rearmReceivePublic();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radioIf.rxStarts, "a good frame leaves RX running");

    radioIf.headerErrorAtRxDone = true;
    phy.irqFlags = 1UL << RADIOLIB_IRQ_RX_DONE;
    radioIf.receiveOnThread();
    radioIf.rearmReceivePublic();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radioIf.rxStarts, "a header error at RX_DONE must restart RX");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radioIf.rxResyncs, "restarting RX is enough, the chip is not reset");
    TEST_ASSERT_TRUE(radioIf.isReceivingPublic());

    radioIf.headerErrorAtRxDone = false;
    phy.irqFlags = 1UL << RADIOLIB_IRQ_RX_DONE;
    radioIf.receiveOnThread();
    radioIf.rearmReceivePublic();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radioIf.rxStarts, "the re-arm that acted on it spends the request");
}

// The LR11x0 reset behind that resync re-runs begin() and then restores the setup begin() does not: CRC, regulator and,
// on boards like the T1000-E, the RF switch table. When that setup fails, the driver leaves RX offline.
//
// Pinned: the re-arm then does not start RX, so the chip stays offline for periodicRadioMaintenance() to retry through
// the recovery ladder. Regression guarded: arming RX on a chip missing its RF switch table, which can be accepted and
// look healthy while hearing nothing, and clearing the offline state that would have retried the setup.
static void test_rearmReceive_failedResyncLeavesRxOffline()
{
    RxDeliveryRig rig;
    TestableRadioLibInterface radioIf;
    radioIf.resyncLeavesOffline = true;

    PacketHeader h;
    memcpy(&h, rig.frame, sizeof(h));
    h.to = 0;
    memcpy(rig.frame, &h, sizeof(h));
    radioIf.receiveCaptured(rig.frame, sizeof(rig.frame), true, true);
    radioIf.rearmReceivePublic();
    radioIf.receiveCaptured(rig.frame, sizeof(rig.frame), true, true);
    radioIf.rearmReceivePublic();
    TEST_ASSERT_EQUAL_UINT32(1, radioIf.rxResyncs);
    TEST_ASSERT_TRUE_MESSAGE(radioIf.rxOfflinePublic(), "a reset that left setup undone must stay offline");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radioIf.rxStarts, "RX must not be armed on a chip whose setup failed");
}

// RadioInterface::shouldRebroadcastEarlyLikeRouter() in src/mesh/RadioInterface.cpp:
// CLIENT_BASE relays a directly heard non-infrastructure favorite early so a favorite that only
// hears the base gets its implicit ACK in time. Infrastructure roles (ROUTER, ROUTER_LATE,
// CLIENT_BASE) are excluded because operators favorite them for Zero-Cost Hops, and pulling them
// into the early window causes roof CLIENT_BASE nodes to dogpile their originated packets.
// EarlyRelayNodeDB deliberately leaves NODEINFO_BITFIELD_HAS_USER_MASK unset so these cases also
// pin reading sender->role directly rather than getNodeRole() (which falls back to CLIENT).
static constexpr NodeNum EARLY_FAVORITE = 0xb1ac0074;
static constexpr NodeNum EARLY_STRANGER = 0x12345678;

class EarlyRelayNodeDB : public NodeDB
{
  public:
    meshtastic_NodeInfoLite *getMeshNode(NodeNum n) override
    {
        if (n == EARLY_FAVORITE)
            return &favorite;
        if (n == EARLY_STRANGER)
            return &stranger;
        return nullptr;
    }
    meshtastic_NodeInfoLite favorite = makeNode(EARLY_FAVORITE, true);
    meshtastic_NodeInfoLite stranger = makeNode(EARLY_STRANGER, false);

  private:
    static meshtastic_NodeInfoLite makeNode(NodeNum num, bool favorite)
    {
        meshtastic_NodeInfoLite n = meshtastic_NodeInfoLite_init_zero;
        n.num = num;
        if (favorite)
            n.bitfield |= NODEINFO_BITFIELD_IS_FAVORITE_MASK;
        return n;
    }
};

// Records the copies we heard in the packet history, the way FloodingRouter::shouldFilterReceived does
class EarlyRelayRouter : public Router
{
  public:
    void hear(NodeNum from, PacketId id, uint8_t hopStart, uint8_t hopLimit)
    {
        meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
        p.from = from;
        p.to = NODENUM_BROADCAST;
        p.id = id;
        p.hop_start = hopStart;
        p.hop_limit = hopLimit;
        p.relay_node = hopLimit == hopStart ? (from & 0xFF) : 0x55; // the sender itself, or some relayer
        wasSeenRecently(&p);
    }
};

static constexpr PacketId EARLY_PACKET_ID = 0x1234;

// heard: the hop_limit of each copy that reached us, in order. queuedHopLimit/queuedHopStart: our relay copy's
// hops, the same hop_start unless given.
static bool earlyRelayFor(meshtastic_Config_DeviceConfig_Role role, NodeNum from, uint8_t hopStart,
                          std::initializer_list<uint8_t> heard, uint8_t queuedHopLimit, int queuedHopStart = -1,
                          meshtastic_Config_DeviceConfig_Role favoriteRole = meshtastic_Config_DeviceConfig_Role_CLIENT)
{
    EarlyRelayNodeDB db;
    db.favorite.role = favoriteRole;
    NodeDB *savedNodeDB = nodeDB;
    Router *savedRouter = router;
    const meshtastic_Config_DeviceConfig_Role savedRole = config.device.role;
    nodeDB = &db;
    config.device.role = role;

    EarlyRelayRouter history;
    for (uint8_t hopLimit : heard)
        history.hear(from, EARLY_PACKET_ID, hopStart, hopLimit);
    router = &history;

    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = from;
    p.to = NODENUM_BROADCAST;
    p.id = EARLY_PACKET_ID;
    p.hop_start = queuedHopStart < 0 ? hopStart : queuedHopStart;
    p.hop_limit = queuedHopLimit;
    const bool early = testRadio->shouldRebroadcastEarlyLikeRouter(&p);

    router = savedRouter;
    config.device.role = savedRole;
    nodeDB = savedNodeDB;
    return early;
}

static void test_earlyRelay_clientBaseDirectFavorite()
{
    TEST_ASSERT_TRUE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, EARLY_FAVORITE, 7, {7}, 6));
    // A later relayed copy must not erase that the sender was heard
    TEST_ASSERT_TRUE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, EARLY_FAVORITE, 7, {7, 6}, 6));
}

static void test_earlyRelay_clientBaseFavoriteViaRelayIsLate()
{
    TEST_ASSERT_FALSE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, EARLY_FAVORITE, 7, {6}, 5));
}

// A favorite router's relay keeps its hop_limit, so our copy has one hop used up, as if heard directly
static void test_earlyRelay_clientBaseFavoriteViaFavoriteRouterIsLate()
{
    TEST_ASSERT_FALSE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, EARLY_FAVORITE, 7, {6}, 6));
}

// Event mode caps the relay copy's hops: a relayed 7/6 copy is queued as 4/2, a direct 7/7 one as 5/2
static void test_earlyRelay_clientBaseEventModeCappedCopy()
{
    TEST_ASSERT_FALSE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, EARLY_FAVORITE, 7, {6}, 2, 4));
    TEST_ASSERT_TRUE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, EARLY_FAVORITE, 7, {7}, 2, 5));
}

static void test_earlyRelay_clientBaseFavoriteHeardDirectlyAfterRelayIsEarly()
{
    TEST_ASSERT_TRUE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, EARLY_FAVORITE, 7, {6, 7}, 5));
}

static void test_earlyRelay_clientBaseNotInHistoryIsLate()
{
    TEST_ASSERT_FALSE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, EARLY_FAVORITE, 7, {}, 6));
}

static void test_earlyRelay_clientBaseDirectStrangerIsLate()
{
    TEST_ASSERT_FALSE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, EARLY_STRANGER, 7, {7}, 6));
}

static void test_earlyRelay_clientBaseLegacyNoHopStartIsLate()
{
    TEST_ASSERT_FALSE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, EARLY_FAVORITE, 0, {3}, 2));
}

static void test_earlyRelay_otherRolesUnchanged()
{
    TEST_ASSERT_FALSE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_CLIENT, EARLY_FAVORITE, 7, {7}, 6));
    TEST_ASSERT_FALSE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_ROUTER_LATE, EARLY_FAVORITE, 7, {7}, 6));
    TEST_ASSERT_TRUE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_ROUTER, EARLY_STRANGER, 7, {5}, 4));
}

static void test_earlyRelay_clientBaseDirectFavoriteRouterIsLate()
{
    TEST_ASSERT_FALSE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, EARLY_FAVORITE, 7, {7}, 6, -1,
                                    meshtastic_Config_DeviceConfig_Role_ROUTER));
}

static void test_earlyRelay_clientBaseDirectFavoriteRouterLateIsLate()
{
    TEST_ASSERT_FALSE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, EARLY_FAVORITE, 7, {7}, 6, -1,
                                    meshtastic_Config_DeviceConfig_Role_ROUTER_LATE));
}

static void test_earlyRelay_clientBaseDirectFavoriteClientBaseIsLate()
{
    TEST_ASSERT_FALSE(earlyRelayFor(meshtastic_Config_DeviceConfig_Role_CLIENT_BASE, EARLY_FAVORITE, 7, {7}, 6, -1,
                                    meshtastic_Config_DeviceConfig_Role_CLIENT_BASE));
}

// RadioInterface::limitPower() in src/mesh/RadioInterface.cpp: turns config.lora.tx_power into the chip
// drive by subtracting the board's PA gain, then clamps to the driver's ceiling.
// Why: tx_power is a client-supplied int8_t with no lower bound. Subtracting the gain in int8_t made a
// very low request wrap to a large positive value, which the ceiling then turned into full drive: asking
// for the least power transmitted the most. On a 1 W PA board that also exceeds the vendor's drive limit.
// Regression guarded: doing the subtraction in int8_t again (or dropping the INT8_MIN clamp).
struct PaGainScope {
    int savedPoints = portduino_config.num_pa_points;
    uint16_t savedGain[22];
    bool savedLicensed = devicestate.owner.is_licensed;
    int8_t savedTxPower = config.lora.tx_power;
    PaGainScope(int points, const uint16_t *gain)
    {
        memcpy(savedGain, portduino_config.tx_gain_lora, sizeof(savedGain));
        portduino_config.num_pa_points = points;
        memcpy(portduino_config.tx_gain_lora, gain, points * sizeof(uint16_t));
        devicestate.owner.is_licensed = false;
    }
    ~PaGainScope()
    {
        portduino_config.num_pa_points = savedPoints;
        memcpy(portduino_config.tx_gain_lora, savedGain, sizeof(savedGain));
        devicestate.owner.is_licensed = savedLicensed;
        config.lora.tx_power = savedTxPower;
    }
};

// Wio Tracker L1 Pro 1W curve and ceiling.
static const uint16_t kL1Pro1wGain[22] = {18, 18, 18, 18, 18, 18, 17, 17, 17, 17, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16};

static void test_limitPower_curveVeryLowRequestStaysLow()
{
    PaGainScope scope(22, kL1Pro1wGain);
    testRadio->setRequestedPowerPublic(-115); // -115 - 18 = -133 wrapped to +123 in int8_t
    testRadio->limitPowerPublic(12);
    TEST_ASSERT_LESS_OR_EQUAL_INT(-9, testRadio->getPower()); // at or below the SX126x floor
}

static void test_limitPower_singleGainVeryLowRequestStaysLow()
{
    const uint16_t gain[1] = {25}; // EBYTE E22-900M33S
    PaGainScope scope(1, gain);
    testRadio->setRequestedPowerPublic(-110); // -110 - 25 = -135 wrapped to +121 in int8_t
    testRadio->limitPowerPublic(8);
    TEST_ASSERT_LESS_OR_EQUAL_INT(-9, testRadio->getPower());
}

static void test_limitPower_curveNormalRequestsUnchanged()
{
    PaGainScope scope(22, kL1Pro1wGain);
    testRadio->setRequestedPowerPublic(20);
    testRadio->limitPowerPublic(12);
    TEST_ASSERT_EQUAL_INT(2, testRadio->getPower());
    testRadio->setRequestedPowerPublic(30); // US limit; the curve asks for 14, the ceiling holds it at 12
    testRadio->limitPowerPublic(12);
    TEST_ASSERT_EQUAL_INT(12, testRadio->getPower());
}

void setUp(void)
{
    mockMeshService = new MockMeshService();
    service = mockMeshService;

    // RadioInterface computes slotTimeMsec during construction and expects myRegion to be valid.
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    devicestate.owner.is_licensed = false;
    initRegion();

    testRadio = new TestableRadioInterface();
}
void tearDown(void)
{
    delete testRadio;
    testRadio = nullptr;
    service = nullptr;
    delete mockMeshService;
    mockMeshService = nullptr;
}

// staleRxFlagAction() in src/mesh/RadioInterface.h: the decision behind RadioLibInterface::checkStaleRxFlags(),
// the plain-RX twin of checkCadHandoffTimeout(). Plain RX runs with no chip timeout, and the DIO mask carries
// RX_DONE only, so a PREAMBLE_DETECTED, HEADER_VALID or HEADER_ERR that never completes stays latched until
// something re-arms RX - on an idle node, never. RX_DONE clears every flag in readData(), so a flag still
// latched one max packet after it was first seen has no frame behind it.
//
// Pinned: nothing happens inside that window (a frame may still be arriving); after it, a bare preamble is
// only cleared, because a clear never aborts a reception; a valid header re-arms, because nothing short of a
// restart retires HEADER_VALID. A header error re-arms only where it wedges RX - SX1280 DS rev 3.3 16.2 leaves
// RX stuck after one with no RX_DONE or timeout to follow, and a clear does not unwedge it - and is otherwise
// cleared, because on every other chip the demodulator is already back hunting for a preamble.
//
// One header raises HEADER_VALID or HEADER_ERR and never both (SX1262 DS rev 2.1 table 13-29), so the two
// together are two frames: the error is the older one and must not decide anything about the valid header.
// Regressions guarded: re-arming on a preamble (startReceive() goes through standby, which aborts a frame
// that is in fact arriving), re-arming on a stale error while a good frame is on air, acting before the
// window closes, or never acting at all.

// errWedgesRx false unless a case is about the SX1280 wedge: every other chip is the common path.
static StaleRxFlagAction policy(bool validSeen, bool errSeen, uint32_t sinceMsec, uint32_t maxPacketMsec)
{
    return staleRxFlagAction(validSeen, errSeen, false, sinceMsec, maxPacketMsec);
}

static void test_staleRxFlagAction_keepsFlagsInsideTheWindow()
{
    TEST_ASSERT_EQUAL(static_cast<int>(StaleRxFlagAction::Keep), static_cast<int>(policy(false, false, 0, 99)));
    TEST_ASSERT_EQUAL(static_cast<int>(StaleRxFlagAction::Keep), static_cast<int>(policy(true, false, 98, 99)));
    TEST_ASSERT_EQUAL(static_cast<int>(StaleRxFlagAction::Keep), static_cast<int>(policy(false, true, 98, 99)));
}

static void test_staleRxFlagAction_windowEndsAtExactlyOneMaxPacket()
{
    // Inclusive at the boundary, matching Throttle::hasElapsed().
    TEST_ASSERT_EQUAL(static_cast<int>(StaleRxFlagAction::ClearPreamble), static_cast<int>(policy(false, false, 99, 99)));
    TEST_ASSERT_EQUAL(static_cast<int>(StaleRxFlagAction::Rearm), static_cast<int>(policy(true, false, 99, 99)));
}

static void test_staleRxFlagAction_barePreambleIsOnlyCleared()
{
    TEST_ASSERT_EQUAL(static_cast<int>(StaleRxFlagAction::ClearPreamble), static_cast<int>(policy(false, false, 2200, 2115)));
}

static void test_staleRxFlagAction_staleValidHeaderIsRearmed()
{
    TEST_ASSERT_EQUAL(static_cast<int>(StaleRxFlagAction::Rearm), static_cast<int>(policy(true, false, 60000, 2115)));
}

// The regression. A header error latches, no RX_DONE follows, and a good frame's HEADER_VALID lands beside it.
// Deciding on "a header is up" re-arms one max packet after the ERROR was first seen - a standby in the middle
// of the good frame. The error is the stale one, so it is retired and the valid header's own window decides.
static void test_staleRxFlagAction_staleHeaderErrBesideValidHeaderIsRetired()
{
    // Inside the valid header's window and past it: either way the error goes first and nothing re-arms on it.
    TEST_ASSERT_EQUAL(static_cast<int>(StaleRxFlagAction::ClearHeaderErr), static_cast<int>(policy(true, true, 10, 2115)));
    TEST_ASSERT_EQUAL(static_cast<int>(StaleRxFlagAction::ClearHeaderErr), static_cast<int>(policy(true, true, 60000, 2115)));
    // On a chip a header error wedges, the same pair means the opposite: RX could not have reached a later
    // header while wedged, so the error came second, the valid header's frame is dead, and only a re-arm
    // listens again. Guarded here: clearing the error there leaves the chip deaf until that window expires.
    TEST_ASSERT_EQUAL_MESSAGE(static_cast<int>(StaleRxFlagAction::Rearm),
                              static_cast<int>(staleRxFlagAction(true, true, true, 10, 2115)),
                              "a wedging chip must re-arm, not wait out the valid header's window");
    TEST_ASSERT_EQUAL(static_cast<int>(StaleRxFlagAction::Rearm),
                      static_cast<int>(staleRxFlagAction(true, true, true, 60000, 2115)));
}

// A lone stale header error: only the chips it wedges pay a re-arm's standby for it.
static void test_staleRxFlagAction_loneStaleHeaderErrRearmsOnlyWhereItWedgesRx()
{
    TEST_ASSERT_EQUAL(static_cast<int>(StaleRxFlagAction::ClearHeaderErr), static_cast<int>(policy(false, true, 60000, 2115)));
    TEST_ASSERT_EQUAL(static_cast<int>(StaleRxFlagAction::Rearm),
                      static_cast<int>(staleRxFlagAction(false, true, true, 60000, 2115)));
}

// checkStaleRxFlags() itself, which the cases above cannot see: a header that shows after a bare preamble gets its own
// max-packet window, timed from when the header showed. Regression guarded: timing the header from the earlier
// preamble's stamp, which re-arms RX - a standby that aborts the frame whose header has only just arrived.
// maxRxFrameMsec() and the preamble hold in src/mesh/RadioLibInterface.cpp: how long a sighted preamble keeps TX off
// the air. Neither PREAMBLE_DETECTED nor HEADER_VALID says when its frame ends - a foreign sync word never produces a
// header at all - so the hold runs for the longest frame that could be arriving.
//
// Pinned: that length is the 255-byte PHY frame at CR 4/8 with CRC, not our own configured CR, because the sender's
// header carries its CR and is unreadable when the hold starts. Regressions guarded: sizing the hold from
// getPacketTime(DATA_PAYLOAD_LEN + header), which is 249 bytes at our own CR and expires with a legal maximum frame
// still on air; and reading a RadioLib error code as a duration (#11935), which getPacketTime() then has to cover.

static void test_preambleHold_isSizedForTheWorstCaseFrame()
{
    FakeIrqRadio phy;
    phy.timeOnAirUsec = 158001; // 255 B at CR 4/8 with CRC, about SHORT_TURBO
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->packetTimeMs = 100; // what 249 B at our own CR would have given

    Time::setTestMillis(1000);
    TEST_ASSERT_TRUE(radioIf->receiveDetectedPublic(TestableRadioLibInterface::kFakePreambleDetected));
    // The first sighting short-circuits on the unset stamp, so the bound has to be asked for before the chip has been
    // asked anything at all.
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(159, radioIf->maxRxFrameMsecPublic(), "part milliseconds round up");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(8, phy.lastCodingRate, "the hold must be timed at the worst case CR, not ours");
    TEST_ASSERT_TRUE_MESSAGE(phy.lastCrcEnabled, "a received frame may carry a CRC, which lengthens it");

    Time::setTestMillis(1100); // the old sizing released here, with the frame still arriving
    TEST_ASSERT_TRUE(radioIf->preambleHoldActivePublic());
    Time::setTestMillis(1158);
    TEST_ASSERT_TRUE(radioIf->preambleHoldActivePublic());
    Time::setTestMillis(1159);
    TEST_ASSERT_FALSE(radioIf->preambleHoldActivePublic());

    Time::useRealClock();
    delete radioIf;
}

static void test_preambleHold_fallsBackWhenTheRadioCannotTimeTheFrame()
{
    FakeIrqRadio phy; // answers 0 usec, which isRadioLibTimeError() reads as an error, not as no airtime
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->packetTimeMs = 120;
    radioIf->setModem(11, 250.0f, 8); // already the worst case, so nothing to scale

    TEST_ASSERT_EQUAL_UINT32(120, radioIf->maxRxFrameMsecPublic());

    delete radioIf;
}

static void test_preambleHold_fallbackIsScaledToTheWorstCaseCodingRate()
{
    // getPacketTime() times the frame at our own CR, so a configured rate below 4/8 would otherwise hold for less than
    // the worst case a sender may be transmitting. Regression guarded: returning the configured-CR figure unscaled.
    FakeIrqRadio phy; // 0 usec again, so the bound comes from the fallback
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->packetTimeMs = 120;
    radioIf->setModem(11, 250.0f, 5); // CR 4/5, the shortest we configure

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(192, radioIf->maxRxFrameMsecPublic(), "120 ms at CR 4/5 is 192 ms at CR 4/8");

    delete radioIf;
}

static void test_preambleHold_clearsTheFlagAndSurvivesIt()
{
    // The hold is a timestamp, not a flag: the look that starts it clears PREAMBLE_DETECTED so the next look can see a
    // fresh one, and the hold it started has to outlive that clear.
    FakeIrqRadio phy;
    phy.timeOnAirUsec = 50000;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->packetTimeMs = 50;

    Time::setTestMillis(1000);
    phy.irqFlags = phy.getIrqMapped(1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED);
    TEST_ASSERT_TRUE(radioIf->receiveDetectedPublic(TestableRadioLibInterface::kFakePreambleDetected));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, phy.irqFlags, "the look must clear the preamble it found");

    Time::setTestMillis(1020);
    TEST_ASSERT_TRUE_MESSAGE(radioIf->receiveDetectedPublic(0), "a look with no flags set must still see the hold");

    Time::useRealClock();
    delete radioIf;
}

// preambleHeaderGraceMsec() in src/mesh/RadioInterface.h and preambleHoldPeekable(): when the TX path may stop waiting
// out a bare-preamble hold and let its pre-TX CAD judge the channel instead. The grace is the rest of the preamble plus
// the ~12.25 symbols of sync word, SFD and explicit header, so once it has passed with no HEADER_VALID the sighting was
// noise or LoRa we cannot decode - and a hold is 159 ms at SHORT_TURBO but 14 s at LONG_SLOW, long enough to overflow
// the Tx queue.
//
// Pinned: nothing peeks inside the grace (our own header may still be coming), a header ends the peek for the whole
// hold, and the grace is never zero. Regressions guarded: deriving the grace from RadioInterface::preambleTimeMsec,
// whole milliseconds that truncate to 0 above 2 GHz where a 12-symbol preamble is 0.95 ms - every sighting then
// peekable the moment it was seen, which is the one case the hold exists for.

static void test_preambleHeaderGrace_wideLoraIsNeverZero()
{
    // SHORT_TURBO at 2.4 GHz: SF7, 1625 kHz, 12-symbol preamble. A symbol is 79 us and the whole preamble 0.95 ms.
    TEST_ASSERT_EQUAL_UINT32(3, preambleHeaderGraceMsec(7, 1625.0f, 12));
    // The shortest preamble we can be configured for stays above zero too.
    TEST_ASSERT_EQUAL_UINT32(1, preambleHeaderGraceMsec(5, 1625.0f, 12));
}

static void test_preambleHeaderGrace_roundsUp()
{
    // SHORT_FAST at 2.4 GHz: 4.14 ms of symbols. Truncating the preamble to 1 ms first gave 3.
    TEST_ASSERT_EQUAL_UINT32(5, preambleHeaderGraceMsec(7, 812.5f, 12));
}

static void test_preambleHeaderGrace_subGhzPresets()
{
    TEST_ASSERT_EQUAL_UINT32(8, preambleHeaderGraceMsec(7, 500.0f, 16));    // SHORT_TURBO
    TEST_ASSERT_EQUAL_UINT32(248, preambleHeaderGraceMsec(11, 250.0f, 16)); // LONG_FAST
    TEST_ASSERT_EQUAL_UINT32(992, preambleHeaderGraceMsec(12, 125.0f, 16)); // LONG_SLOW
}

// SHORT_TURBO sub-GHz: a 16-symbol preamble, so a grace of 8 ms inside a hold of 159 ms.
static TestableRadioLibInterface *makeHoldingRadio(FakeIrqRadio &phy)
{
    phy.timeOnAirUsec = 159000;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->setModem(7, 500.0f, 5);
    radioIf->setPreambleLength(16);
    radioIf->packetTimeMs = 159;
    return radioIf;
}

static void test_preambleHoldPeekable_onlyOnceTheHeaderWasDue()
{
    FakeIrqRadio phy;
    auto *radioIf = makeHoldingRadio(phy);

    Time::setTestMillis(1000);
    TEST_ASSERT_FALSE_MESSAGE(radioIf->preambleHoldPeekablePublic(), "nothing has been sighted yet");
    TEST_ASSERT_TRUE(radioIf->receiveDetectedPublic(TestableRadioLibInterface::kFakePreambleDetected));

    Time::setTestMillis(1007);
    TEST_ASSERT_FALSE_MESSAGE(radioIf->preambleHoldPeekablePublic(), "a frame we can decode may still show its header");
    Time::setTestMillis(1008);
    TEST_ASSERT_TRUE_MESSAGE(radioIf->preambleHoldPeekablePublic(), "past the header time, the CAD should settle it");

    Time::setTestMillis(1159);
    TEST_ASSERT_FALSE_MESSAGE(radioIf->preambleHoldPeekablePublic(),
                              "the hold itself has ended, so there is nothing to peek past");

    Time::useRealClock();
    delete radioIf;
}

static void test_preambleHoldPeekable_aHeaderEndsThePeekForTheWholeHold()
{
    // HEADER_VALID means a real frame on a modem we share: wait it out rather than keying up over it.
    FakeIrqRadio phy;
    auto *radioIf = makeHoldingRadio(phy);

    Time::setTestMillis(1000);
    TEST_ASSERT_TRUE(radioIf->receiveDetectedPublic(TestableRadioLibInterface::kFakePreambleDetected));
    Time::setTestMillis(1020);
    TEST_ASSERT_TRUE(radioIf->receiveDetectedPublic(TestableRadioLibInterface::kFakeHeaderValid));
    TEST_ASSERT_FALSE(radioIf->preambleHoldPeekablePublic());

    Time::setTestMillis(1100);
    TEST_ASSERT_TRUE_MESSAGE(radioIf->preambleHoldActivePublic(), "the hold still runs");
    TEST_ASSERT_FALSE_MESSAGE(radioIf->preambleHoldPeekablePublic(), "and stays unpeekable for the rest of it");

    Time::useRealClock();
    delete radioIf;
}

static void test_preambleHoldPeekable_aNewHoldForgetsTheOldHeader()
{
    // The next sighting is its own frame: a header from the hold before it must not keep the CAD out.
    FakeIrqRadio phy;
    auto *radioIf = makeHoldingRadio(phy);

    Time::setTestMillis(1000);
    TEST_ASSERT_TRUE(radioIf->receiveDetectedPublic(TestableRadioLibInterface::kFakePreambleDetected));
    Time::setTestMillis(1020);
    TEST_ASSERT_TRUE(radioIf->receiveDetectedPublic(TestableRadioLibInterface::kFakeHeaderValid));
    TEST_ASSERT_FALSE(radioIf->preambleHoldPeekablePublic());

    Time::setTestMillis(1159); // that hold, and the frame it stood for, are over
    TEST_ASSERT_FALSE(radioIf->preambleHoldActivePublic());
    Time::setTestMillis(1160);
    TEST_ASSERT_TRUE(radioIf->receiveDetectedPublic(TestableRadioLibInterface::kFakePreambleDetected));

    Time::setTestMillis(1168);
    TEST_ASSERT_TRUE_MESSAGE(radioIf->preambleHoldPeekablePublic(), "the new sighting is judged on its own");

    Time::useRealClock();
    delete radioIf;
}

static void test_checkStaleRxFlags_headerAfterPreambleRestartsTheWindow()
{
    FakeIrqRadio phy;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->packetTimeMs = 100;

    Time::setTestMillis(1000);
    phy.irqFlags = phy.getIrqMapped(1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED);
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32(1000, radioIf->rxFlagsSeenMs);
    TEST_ASSERT_FALSE(radioIf->rxFlagsSeenHeader);

    // The header shows inside the preamble's window: its own window starts here
    Time::setTestMillis(1090);
    phy.irqFlags |= phy.getIrqMapped(1UL << RADIOLIB_IRQ_HEADER_VALID);
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32(1090, radioIf->rxFlagsSeenMs);
    TEST_ASSERT_TRUE(radioIf->rxFlagsSeenHeader);

    // Past one max packet from the preamble, not from the header: nothing happens
    Time::setTestMillis(1150);
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1090, radioIf->rxFlagsSeenMs, "the header must be timed from when it showed");
    TEST_ASSERT_TRUE(radioIf->rxFlagsSeenHeader);

    Time::useRealClock();
    delete radioIf;
}

// The regression, end to end through the poll. A header fails on noise or a collision, HEADER_ERR latches and
// nothing clears it. A good frame then arrives and raises HEADER_VALID beside it. Timing a header from the
// error's stamp re-arms RX one max packet later, and startReceive()'s standby aborts the frame being received.
// Guarded here: the valid header gets its own window, and the error is retired instead of deciding anything.
static void test_checkStaleRxFlags_validHeaderAfterHeaderErrRestartsTheWindow()
{
    FakeIrqRadio phy;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->packetTimeMs = 100;

    // A failed header, seen by the poll: this is where develop starts the clock that goes on to abort the frame
    Time::setTestMillis(1000);
    phy.irqFlags = phy.getIrqMapped(1UL << RADIOLIB_IRQ_HEADER_ERR);
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32(1000, radioIf->rxFlagsSeenMs);
    TEST_ASSERT_TRUE(radioIf->rxFlagsSeenHeader);
    TEST_ASSERT_FALSE(radioIf->rxFlagsSeenValidHeader);

    // A good frame's header lands beside the stale error: its own window starts here
    Time::setTestMillis(1090);
    phy.irqFlags |= phy.getIrqMapped(1UL << RADIOLIB_IRQ_HEADER_VALID);
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1090, radioIf->rxFlagsSeenMs, "a valid header must restart a failed header's window");
    TEST_ASSERT_TRUE(radioIf->rxFlagsSeenValidHeader);

    // Past one max packet from the error, inside the valid header's window: the error goes, the window stays
    Time::setTestMillis(1150);
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32(phy.getIrqMapped(1UL << RADIOLIB_IRQ_HEADER_ERR), phy.clearedIrqFlags);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1090, radioIf->rxFlagsSeenMs, "retiring the error must not restart the window");
    TEST_ASSERT_TRUE(radioIf->rxFlagsSeenValidHeader);

    Time::useRealClock();
    delete radioIf;
}

// A failed header latches beside its own preamble, and both are the dead frame's. Retiring only the error
// leaves the preamble for the next send's receiveDetected(), which holds TX a max packet over nothing - a wait
// the re-arm this replaces never cost, since its standby cleared the whole flag register.
static void test_checkStaleRxFlags_loneStaleHeaderErrRetiresItsPreambleToo()
{
    FakeIrqRadio phy;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->packetTimeMs = 100;

    const uint32_t preamble = phy.getIrqMapped(1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED);
    const uint32_t headerErr = phy.getIrqMapped(1UL << RADIOLIB_IRQ_HEADER_ERR);

    Time::setTestMillis(1000);
    phy.irqFlags = preamble | headerErr;
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32(1000, radioIf->rxFlagsSeenMs);
    TEST_ASSERT_TRUE(radioIf->rxFlagsSeenHeader);
    TEST_ASSERT_FALSE(radioIf->rxFlagsSeenValidHeader);

    // Past one max packet with no valid header: the whole failed frame is retired, without a standby
    Time::setTestMillis(1150);
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(preamble | headerErr, phy.clearedIrqFlags, "the dead frame's preamble must go too");
    TEST_ASSERT_EQUAL_UINT32(0, phy.irqFlags);
    TEST_ASSERT_EQUAL_UINT32(0, radioIf->rxFlagsSeenMs);
    TEST_ASSERT_FALSE(radioIf->rxFlagsSeenHeader);

    Time::useRealClock();
    delete radioIf;
}

static RadioPath rxTimeoutPath(uint8_t sf, float bw, uint16_t preamble = 16)
{
    RadioPath path;
    path.spreadFactor = sf;
    path.bandwidthKHz = bw;
    path.preambleLength = preamble;
    path.codingRate = 5;
    path.flags = RADIO_PATH_FLAG_EXPLICIT_HEADER | RADIO_PATH_FLAG_CRC;
    return path;
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
static void prepareArmedSf7Sf11(TestableRadioLibInterface &radioIf, FakeIrqRadio &phy)
{
    const RadioPath paths[2] = {rxTimeoutPath(7, 125.0f), rxTimeoutPath(11, 125.0f)};
    radioIf.setArmedPaths(paths, 2);
    radioIf.setModem(7, 125.0f, 5);
    phy.useTimeOnAirBySf = true;
    phy.timeOnAirUsecBySf[7] = 200000;   // 200 ms
    phy.timeOnAirUsecBySf[11] = 2000000; // 2000 ms
}

static void test_receiveMaxFrameMsec_usesSlowestArmedSf()
{
    FakeIrqRadio phy;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->packetTimeMs = 200; // the SF7 window only
    prepareArmedSf7Sf11(*radioIf, phy);

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2000, radioIf->maxRxFrameMsecPublic(), "the slowest armed SF sets the hold");
    TEST_ASSERT_EQUAL_UINT8(8, phy.lastCodingRate);
    TEST_ASSERT_TRUE(phy.lastCrcEnabled);

    delete radioIf;
}

static void test_checkStaleRxFlags_usesSlowestArmedSf()
{
    FakeIrqRadio phy;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->packetTimeMs = 123; // single-SF stale window, much shorter than side SF11
    prepareArmedSf7Sf11(*radioIf, phy);
    const uint32_t header = phy.getIrqMapped(1UL << RADIOLIB_IRQ_HEADER_VALID);

    Time::setTestMillis(1000);
    phy.irqFlags = header;
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32(1000, radioIf->rxFlagsSeenMs);

    // Past the SF7 window, still inside the SF11 one: keep the header latched.
    Time::setTestMillis(1201);
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1000, radioIf->rxFlagsSeenMs, "a side SF11 header is not stale at the SF7 window");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(header, phy.irqFlags & header, "the SF11 header must stay latched");

    // Past the SF11 window: now the header has no frame behind it, so re-arm.
    Time::setTestMillis(3001);
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radioIf->rxFlagsSeenMs, "the SF11 header is stale after its own window");

    Time::useRealClock();
    delete radioIf;
}

static void test_receiveDetectedHeaderHold_usesSlowestArmedSf()
{
    FakeIrqRadio phy;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->packetTimeMs = 200;
    prepareArmedSf7Sf11(*radioIf, phy);

    Time::setTestMillis(1000);
    TEST_ASSERT_TRUE(radioIf->receiveDetectedPublic(TestableRadioLibInterface::kFakeHeaderValid));
    Time::setTestMillis(1201);
    TEST_ASSERT_TRUE_MESSAGE(radioIf->receiveDetectedPublic(TestableRadioLibInterface::kFakeHeaderValid),
                             "a header is kept inside the slowest armed SF window");
    Time::setTestMillis(3001);
    TEST_ASSERT_FALSE_MESSAGE(radioIf->receiveDetectedPublic(TestableRadioLibInterface::kFakeHeaderValid),
                              "a header with no RX_DONE is ignored after the slowest armed SF window");

    Time::useRealClock();
    delete radioIf;
}

static void test_preambleHold_usesSlowestArmedSf()
{
    FakeIrqRadio phy;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->packetTimeMs = 200;
    prepareArmedSf7Sf11(*radioIf, phy);

    Time::setTestMillis(1000);
    TEST_ASSERT_TRUE(radioIf->receiveDetectedPublic(TestableRadioLibInterface::kFakePreambleDetected));
    Time::setTestMillis(1201);
    TEST_ASSERT_TRUE_MESSAGE(radioIf->preambleHoldActivePublic(), "the hold lasts for the slowest armed SF frame");
    Time::setTestMillis(3001);
    TEST_ASSERT_FALSE_MESSAGE(radioIf->preambleHoldActivePublic(), "the hold ends after the slowest armed SF frame");

    Time::useRealClock();
    delete radioIf;
}

static void test_preambleHoldPeekable_usesSlowestArmedSf()
{
    FakeIrqRadio phy;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->packetTimeMs = 200;
    prepareArmedSf7Sf11(*radioIf, phy);

    Time::setTestMillis(1000);
    TEST_ASSERT_TRUE(radioIf->receiveDetectedPublic(TestableRadioLibInterface::kFakePreambleDetected));
    Time::setTestMillis(1050); // past SF7 header grace (~31 ms), before SF11's (~496 ms)
    TEST_ASSERT_FALSE_MESSAGE(radioIf->preambleHoldPeekablePublic(), "a side SF11 frame may still show its header");
    Time::setTestMillis(1500);
    TEST_ASSERT_TRUE_MESSAGE(radioIf->preambleHoldPeekablePublic(), "past the slowest armed SF grace, the CAD may settle it");

    Time::useRealClock();
    delete radioIf;
}

static void test_checkCadHandoffTimeout_usesSlowestArmedSf()
{
    FakeIrqRadio phy;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->packetTimeMs = 200;
    prepareArmedSf7Sf11(*radioIf, phy);
    radioIf->setCadHandoffStart(1000);

    Time::setTestMillis(1500); // past 2 x SF7, inside 2 x SF11 (4000 ms)
    radioIf->checkCadHandoffTimeoutPublic();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1000, radioIf->cadHandoffStart(), "the handoff timeout is not the SF7 window");
    Time::setTestMillis(5001);
    radioIf->checkCadHandoffTimeoutPublic();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radioIf->cadHandoffStart(), "the handoff times out after the slowest armed SF window");

    Time::useRealClock();
    delete radioIf;
}
#endif

static void test_receiveTimeouts_onePathUnchanged()
{
    FakeIrqRadio phy;
    phy.useTimeOnAirBySf = true;
    phy.timeOnAirUsecBySf[7] = 200000;
    phy.timeOnAirUsecBySf[11] = 2000000;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->setModem(7, 125.0f, 5);
    radioIf->setPreambleLength(16);
    radioIf->packetTimeMs = 123;
    const RadioPath side = rxTimeoutPath(11, 125.0f);
    radioIf->setArmedPaths(&side, 1);

    // One armed path keeps the resolved-modem calculations, ignoring the reported side path.
    TEST_ASSERT_EQUAL_UINT32(200, radioIf->maxRxFrameMsecPublic());
    Time::setTestMillis(1000);
    TEST_ASSERT_TRUE(radioIf->receiveDetectedPublic(TestableRadioLibInterface::kFakePreambleDetected));
    Time::setTestMillis(1031);
    TEST_ASSERT_TRUE_MESSAGE(radioIf->preambleHoldPeekablePublic(), "one path uses the resolved SF7 grace");
    Time::setTestMillis(3001);
    TEST_ASSERT_FALSE(radioIf->preambleHoldActivePublic());

    phy.irqFlags = phy.getIrqMapped(1UL << RADIOLIB_IRQ_HEADER_VALID);
    Time::setTestMillis(1000);
    radioIf->checkStaleRxFlags();
    Time::setTestMillis(1124); // 124 ms since header, past the 123 ms single-path window
    radioIf->checkStaleRxFlags();
    TEST_ASSERT_EQUAL_UINT32(0, radioIf->rxFlagsSeenMs);

    radioIf->setCadHandoffStart(1000);
    Time::setTestMillis(1247); // past 2 x 123 ms, before 2 x 2000 ms
    radioIf->checkCadHandoffTimeoutPublic();
    TEST_ASSERT_EQUAL_UINT32(0, radioIf->cadHandoffStart());

    Time::useRealClock();
    delete radioIf;
}

// cadHandoffRxEnded() in src/mesh/RadioLibInterface.cpp: whether a CAD->RX handoff's RX has ended without a frame, so
// the radio thread must end the handoff and re-arm. The readout task used to clear a damaged header's CRC_ERR or
// HEADER_ERR and return, which left the handoff open and the chip possibly in standby until checkCadHandoffTimeout()
// re-armed it up to a second later ("CAD>RX timeout" on an LR2021). Guards that every frameless end counts, and that
// nothing counts outside a handoff, where plain RX leaves HEADER_ERR to checkStaleRxFlags().
static void test_cadHandoffRxEnded_everyFramelessEndCounts()
{
    FakeIrqRadio phy;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->cadHandoffRxStart = 1000;

    const uint32_t ends[] = {RADIOLIB_IRQ_TIMEOUT, RADIOLIB_IRQ_CRC_ERR, RADIOLIB_IRQ_HEADER_ERR};
    for (uint32_t irq : ends) {
        phy.irqFlags = phy.getIrqMapped(1UL << irq);
        TEST_ASSERT_TRUE_MESSAGE(radioIf->cadHandoffRxEnded(), "a frameless end must close the handoff");
    }

    delete radioIf;
}

static void test_cadHandoffRxEnded_anRxStillRunningDoesNotCount()
{
    FakeIrqRadio phy;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->cadHandoffRxStart = 1000;

    phy.irqFlags = 0;
    TEST_ASSERT_FALSE(radioIf->cadHandoffRxEnded());
    phy.irqFlags = phy.getIrqMapped((1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED) | (1UL << RADIOLIB_IRQ_HEADER_VALID));
    TEST_ASSERT_FALSE_MESSAGE(radioIf->cadHandoffRxEnded(), "a frame still arriving must be left to finish");

    delete radioIf;
}

static void test_cadHandoffRxEnded_falseWithoutAHandoff()
{
    FakeIrqRadio phy;
    auto *radioIf = new TestableRadioLibInterface(&phy);
    radioIf->cadHandoffRxStart = 0;

    phy.irqFlags = phy.getIrqMapped((1UL << RADIOLIB_IRQ_HEADER_ERR) | (1UL << RADIOLIB_IRQ_TIMEOUT));
    TEST_ASSERT_FALSE_MESSAGE(radioIf->cadHandoffRxEnded(), "plain RX's flags are not a handoff's end");

    delete radioIf;
}

static meshtastic_MeshPacket *makeDutyTestPacket(PacketId id, meshtastic_MeshPacket_Priority pri, NodeNum from)
{
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    p->from = from;
    p->to = 0x22222222;
    p->id = id;
    p->priority = pri;
    p->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p->encrypted.size = 8;
    return p;
}

static void releaseLaunchedForTest(TestableRadioLibInterface *radioIf)
{
    if (radioIf->lastLaunchedPacket) {
        radioIf->clearSendingPacketForTest();
        packetPool.release(radioIf->lastLaunchedPacket);
        radioIf->lastLaunchedPacket = nullptr;
    }
}

// The launch duty gate: on multi-path it must drop an over-limit front
// and arm the next queued packet instead of stranding it until an unrelated radio event. A one-path
// node must skip this second gate entirely.
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
static void test_startSend_dutyDrop_armsNextQueuedPacket()
{
    static AirTime dutyAir;
    AirTime *savedAirTime = airTime;
    const meshtastic_Config_LoRaConfig savedLora = config.lora;
    airTime = &dutyAir;
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.tx_enabled = true;
    config.lora.override_duty_cycle = false;
    initRegion();

    radioPathService.reset();
    RadioPath home, side;
    home.region = side.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    RadioPath paths[2] = {home, side};
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 2));
    const PathRef placed[2] = {radioPathService.refFor(0), radioPathService.refFor(1)};
    radioPathService.noteReceivePlacedPaths(placed, 2);
    TEST_ASSERT_FALSE(radioPathService.singlePath());

    auto *radioIf = new TestableRadioLibInterface();
    radioIf->packetTimeMs = 400000; // 11.1% prospective airtime, over EU_868's 10%
    meshtastic_MeshPacket *first = makeDutyTestPacket(0x71001001, meshtastic_MeshPacket_Priority_HIGH, 0x11111111);
    meshtastic_MeshPacket *second = makeDutyTestPacket(0x71001002, meshtastic_MeshPacket_Priority_DEFAULT, 0x22222222);
    bool sent = radioIf->send(first) == ERRNO_OK && radioIf->send(second) == ERRNO_OK;
    if (sent)
        radioIf->runThreadForTest();
    const uint32_t launchesAfterDrop = radioIf->launchCount;
    const bool secondStillQueued = radioIf->launchCount == 0 && packetPool.owns(second);

    radioIf->packetTimeMs = 40; // second is admitted
    if (sent)
        radioIf->runThreadForTest();
    const uint32_t launchesAfterNext = radioIf->launchCount;
    const PacketId launchedId = radioIf->lastLaunchedPacket ? radioIf->lastLaunchedPacket->id : 0;
    releaseLaunchedForTest(radioIf);
    delete radioIf;
    radioPathService.reset();
    airTime = savedAirTime;
    config.lora = savedLora;
    initRegion();

    TEST_ASSERT_TRUE_MESSAGE(sent, "both packets queue");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, launchesAfterDrop, "the over-limit front must not launch");
    TEST_ASSERT_TRUE_MESSAGE(secondStillQueued, "the allowed packet must remain queued for its own timer");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, launchesAfterNext, "the drop must arm the next packet");
    TEST_ASSERT_EQUAL_HEX32_MESSAGE(0x71001002, launchedId, "the next packet launches, not the dropped one");
}

// A lead-path packet taking the front must shorten the timer to the new front's SF7 slot/delay.
static void test_setTransmitDelay_replansTimerForLeadFront()
{
    static AirTime timerAir;
    AirTime *savedAirTime = airTime;
    const meshtastic_Config_LoRaConfig savedLora = config.lora;
    airTime = &timerAir;
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.tx_enabled = true;
    config.lora.override_duty_cycle = true;
    initRegion();

    radioPathService.reset();
    RadioPath lead, side;
    lead.region = side.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    lead.preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST;
    lead.spreadFactor = 7;
    side.preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    side.spreadFactor = 11;
    RadioPath paths[2] = {lead, side};
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 2));
    const PathRef leadRef = radioPathService.refFor(0);
    const PathRef sideRef = radioPathService.refFor(1);
    const PathRef placed[2] = {leadRef, sideRef};
    radioPathService.noteReceivePlacedPaths(placed, 2);
    TEST_ASSERT_FALSE(radioPathService.singlePath());

    auto *radioIf = new TestableRadioLibInterface();
    meshtastic_MeshPacket *sideRelay = makeDutyTestPacket(0x71001201, meshtastic_MeshPacket_Priority_HIGH, 0);
    sideRelay->rx_snr = 5.0f;
    sideRelay->rx_rssi = -80;
    TEST_ASSERT_TRUE(radioPathService.bindPacket(sideRelay, sideRef, 0));
    meshtastic_MeshPacket *leadLocal = makeDutyTestPacket(0x71001202, meshtastic_MeshPacket_Priority_HIGH, 0);
    TEST_ASSERT_TRUE(radioPathService.bindPacket(leadLocal, leadRef, 0));

    bool queued = radioIf->send(sideRelay) == ERRNO_OK;
    const long beforeLeadMs = queued ? radioIf->pendingTxDelayForTest() : 0;
    queued = queued && radioIf->send(leadLocal) == ERRNO_OK;
    const long afterLeadMs = queued ? radioIf->pendingTxDelayForTest() : 0;
    radioIf->clearTxQueueForTest();
    delete radioIf;
    radioPathService.reset();
    airTime = savedAirTime;
    config.lora = savedLora;
    initRegion();

    TEST_ASSERT_TRUE_MESSAGE(queued, "both packets queue");
    TEST_ASSERT_GREATER_THAN_MESSAGE(500L, beforeLeadMs, "side SF11 relay draws its long delay first");
    TEST_ASSERT_LESS_THAN_MESSAGE(beforeLeadMs, afterLeadMs, "lead front re-plans the timer earlier");
    TEST_ASSERT_TRUE_MESSAGE(afterLeadMs <= 63L, "lead SF7 local delay is bounded by its slot");
}
#endif

static void test_startSend_onePathSkipsLaunchDutyGate()
{
    static AirTime nearLimit;
    AirTime *savedAirTime = airTime;
    const meshtastic_Config_LoRaConfig savedLora = config.lora;
    airTime = &nearLimit;
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.tx_enabled = true;
    config.lora.override_duty_cycle = false;
    initRegion();
    radioPathService.reset(); // one receive path
    // 359999 ms/hour is 9.999972%, under EU_868's 10%. A 400 s packet would exceed it only if the
    // extra launch gate or prospective admission airtime ran on one path.
    nearLimit.logAirtime(TX_LOG, 359999);

    auto *radioIf = new TestableRadioLibInterface();
    radioIf->packetTimeMs = 400000;
    meshtastic_MeshPacket *p = makeDutyTestPacket(0x71001101, meshtastic_MeshPacket_Priority_DEFAULT, 0x11111111);
    const bool queued = radioIf->send(p) == ERRNO_OK;
    if (queued)
        radioIf->runThreadForTest();
    const uint32_t launches = radioIf->launchCount;
    const PacketId launchedId = radioIf->lastLaunchedPacket ? radioIf->lastLaunchedPacket->id : 0;
    releaseLaunchedForTest(radioIf);
    delete radioIf;
    radioPathService.reset();
    airTime = savedAirTime;
    config.lora = savedLora;
    initRegion();

    TEST_ASSERT_TRUE_MESSAGE(queued, "packet queues");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, launches, "one-path node sends the packet");
    TEST_ASSERT_EQUAL_HEX32(0x71001101, launchedId);
}

void setup()
{
    delay(10);
    delay(2000);

    initializeTestEnvironment();

    UNITY_BEGIN();
    RUN_TEST(test_limitPower_curveVeryLowRequestStaysLow);
    RUN_TEST(test_limitPower_singleGainVeryLowRequestStaysLow);
    RUN_TEST(test_limitPower_curveNormalRequestsUnchanged);
    RUN_TEST(test_lr20x0BandClassification);
    RUN_TEST(test_earlyRelay_clientBaseDirectFavorite);
    RUN_TEST(test_earlyRelay_clientBaseFavoriteViaRelayIsLate);
    RUN_TEST(test_earlyRelay_clientBaseFavoriteViaFavoriteRouterIsLate);
    RUN_TEST(test_earlyRelay_clientBaseEventModeCappedCopy);
    RUN_TEST(test_earlyRelay_clientBaseFavoriteHeardDirectlyAfterRelayIsEarly);
    RUN_TEST(test_earlyRelay_clientBaseNotInHistoryIsLate);
    RUN_TEST(test_earlyRelay_clientBaseDirectStrangerIsLate);
    RUN_TEST(test_earlyRelay_clientBaseLegacyNoHopStartIsLate);
    RUN_TEST(test_earlyRelay_otherRolesUnchanged);
    RUN_TEST(test_earlyRelay_clientBaseDirectFavoriteRouterIsLate);
    RUN_TEST(test_earlyRelay_clientBaseDirectFavoriteRouterLateIsLate);
    RUN_TEST(test_earlyRelay_clientBaseDirectFavoriteClientBaseIsLate);
    RUN_TEST(test_lr20x0CustomLfPaBandCoversOnly500To1000MHz);
    RUN_TEST(test_lr20x0BandHopDetection);
    RUN_TEST(test_lr20x0ReconfigurePathSelection);
    RUN_TEST(test_bwCodeToKHz_specialMappings);
    RUN_TEST(test_bwCodeToKHz_passthrough);
    RUN_TEST(test_bwCodeToKHz_roundTrip);
    RUN_TEST(test_validateConfigLora_validPreset_nonWideRegion);
    RUN_TEST(test_validateConfigLora_validPreset_wideRegion);
    RUN_TEST(test_validateConfigLora_rejectsInvalidPresetForRegion);
    RUN_TEST(test_clampConfigLora_invalidPresetClampedToDefault);
    RUN_TEST(test_clampConfigLora_validPresetUnchanged);
    RUN_TEST(test_applyModemConfig_freshFlashCodingRateNotZero);
    RUN_TEST(test_applyModemConfig_codingRateMatchesPreset);
    RUN_TEST(test_applyModemConfig_customCodingRateHigherThanPreset);
    RUN_TEST(test_applyModemConfig_customCodingRateLowerThanPreset);
    RUN_TEST(test_applyModemConfig_mediumTurbo);
    RUN_TEST(test_applyModemConfig_tunesTheDocumentedSlotForEveryRegionAndPreset);
    RUN_TEST(test_applyModemConfig_overrideSlotPastCountStaysInBand);
    RUN_TEST(test_applyModemConfig_outOfRangePinDerives);
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    RUN_TEST(test_applyModemConfig_programmingLeavesCommittedConfigAlone);
#endif
    RUN_TEST(test_applyModemConfig_resolvedPathHoldsEverySetting);
    RUN_TEST(test_limitPower_appliesCompensationOnce);
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    RUN_TEST(test_reconfigureWithPath_programsTargetWithoutConfig);
    RUN_TEST(test_reconfigureWithPath_editMidSwitchSurvivesHomeRestore);
#endif
    RUN_TEST(test_limitPower_enforcesMinimumOutput);
    RUN_TEST(test_clampConfigLora_outOfRangePin_regionSlotOutranksACustomName);
    RUN_TEST(test_clampConfigLora_outOfRangePin_channelHashRegionHashesTheName);
    RUN_TEST(test_clampConfigLora_inRangePinIsKept);
    RUN_TEST(test_clampConfigLora_mediumTurboInvalidForEU868);
    RUN_TEST(test_clampConfigLora_mediumTurboValidForUS);
    RUN_TEST(test_regionPresetMap_coversAllRegionsWithinBounds);
    RUN_TEST(test_regionPresetMap_matchesRegionTable);
    RUN_TEST(test_regionPresetMap_unsetCarriesUserprefsIntent);
    RUN_TEST(test_beginSending_oversizedPayloadIsClamped);
    RUN_TEST(test_beginSending_fittingPayloadIsSentWhole);
    RUN_TEST(test_computePacketTime_txUsesTheRadiosOwnAnswer);
    RUN_TEST(test_computePacketTime_txFallsBackWhenTheRadioReportsAnError);
    RUN_TEST(test_computePacketTime_reportsNoAirtimeWhenNothingCanBeComputed);
    RUN_TEST(test_computePacketTime_rxUsesHeaderInfoAndIsGuarded);
    RUN_TEST(test_computePacketTime_rxWithoutHeaderInfoUsesConfiguredModem);
    RUN_TEST(test_isRadioLibTimeError_separatesCodesFromDurations);
    RUN_TEST(test_clearReadIrqs_alsoDiscardsTheUnreadFrame);
    RUN_TEST(test_clearReadIrqs_retiresTheDeadFramesHeaderAndPreamble);
    RUN_TEST(test_handleReceiveInterrupt_capturedFrameWithoutHeaderCrcIsDropped);
    RUN_TEST(test_handleReceiveInterrupt_threadFrameWithoutHeaderCrcIsDropped);
    RUN_TEST(test_handleReceiveInterrupt_threadFrameWithShortRxFifoIsDropped);
    RUN_TEST(test_handleReceiveInterrupt_frameToNodeZeroIsDropped);
    RUN_TEST(test_rearmReceive_resyncsAfterTwoNodeZeroFrames);
    RUN_TEST(test_rearmReceive_nodeZeroFramesInOneBatchRestartRxFirst);
    RUN_TEST(test_rearmReceive_nodeZeroFrameWithHeaderErrorStillResyncs);
    RUN_TEST(test_rearmReceive_doesNotRestartRxAfterStandbyOrOnOtherChips);
    RUN_TEST(test_rearmReceive_restartsRxAfterHeaderErrorAtRxDone);
    RUN_TEST(test_rearmReceive_failedResyncLeavesRxOffline);
    RUN_TEST(test_staleRxFlagAction_keepsFlagsInsideTheWindow);
    RUN_TEST(test_staleRxFlagAction_windowEndsAtExactlyOneMaxPacket);
    RUN_TEST(test_staleRxFlagAction_barePreambleIsOnlyCleared);
    RUN_TEST(test_staleRxFlagAction_staleValidHeaderIsRearmed);
    RUN_TEST(test_staleRxFlagAction_staleHeaderErrBesideValidHeaderIsRetired);
    RUN_TEST(test_staleRxFlagAction_loneStaleHeaderErrRearmsOnlyWhereItWedgesRx);
    RUN_TEST(test_checkStaleRxFlags_headerAfterPreambleRestartsTheWindow);
    RUN_TEST(test_checkStaleRxFlags_validHeaderAfterHeaderErrRestartsTheWindow);
    RUN_TEST(test_checkStaleRxFlags_loneStaleHeaderErrRetiresItsPreambleToo);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_receiveMaxFrameMsec_usesSlowestArmedSf);
    RUN_TEST(test_checkStaleRxFlags_usesSlowestArmedSf);
    RUN_TEST(test_receiveDetectedHeaderHold_usesSlowestArmedSf);
    RUN_TEST(test_preambleHold_usesSlowestArmedSf);
    RUN_TEST(test_preambleHoldPeekable_usesSlowestArmedSf);
    RUN_TEST(test_checkCadHandoffTimeout_usesSlowestArmedSf);
#endif
    RUN_TEST(test_receiveTimeouts_onePathUnchanged);
    RUN_TEST(test_cadHandoffRxEnded_everyFramelessEndCounts);
    RUN_TEST(test_cadHandoffRxEnded_anRxStillRunningDoesNotCount);
    RUN_TEST(test_cadHandoffRxEnded_falseWithoutAHandoff);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_startSend_dutyDrop_armsNextQueuedPacket);
    RUN_TEST(test_setTransmitDelay_replansTimerForLeadFront);
#endif
    RUN_TEST(test_startSend_onePathSkipsLaunchDutyGate);
    RUN_TEST(test_preambleHold_isSizedForTheWorstCaseFrame);
    RUN_TEST(test_preambleHold_fallsBackWhenTheRadioCannotTimeTheFrame);
    RUN_TEST(test_preambleHold_fallbackIsScaledToTheWorstCaseCodingRate);
    RUN_TEST(test_preambleHold_clearsTheFlagAndSurvivesIt);
    RUN_TEST(test_preambleHeaderGrace_wideLoraIsNeverZero);
    RUN_TEST(test_preambleHeaderGrace_roundsUp);
    RUN_TEST(test_preambleHeaderGrace_subGhzPresets);
    RUN_TEST(test_preambleHoldPeekable_onlyOnceTheHeaderWasDue);
    RUN_TEST(test_preambleHoldPeekable_aHeaderEndsThePeekForTheWholeHold);
    RUN_TEST(test_preambleHoldPeekable_aNewHoldForgetsTheOldHeader);
    exit(UNITY_END());
}

void loop() {}
