// Pure radio-path resolution: resolveRadioPath() and validateRadioPathConfig() in src/mesh/RadioPath.cpp,
// plus the purity of RadioInterface::validateConfigLora().
//
// Why: a path is an immutable RF snapshot resolved from candidate settings and a raw lead channel name.
// Why: validation must be pure so an invalid candidate cannot change global slot flags, log, or notify.
// Regression guarded: resolveRadioPath must match the documented slot/frequency/power rules across
// presets, custom modem settings, override frequency/offset and UNSET/regulatory-pinned regions;
// validateConfigLora() must not mutate uses_default_frequency_slot/uses_custom_channel_name or emit
// diagnostics, or a rejected candidate would move a healthy radio's slot flags. MeshPacketQueue
// ordering in src/mesh/MeshPacketQueue.cpp keeps priority first, then path rank (intended path 0,
// every other path 1), then mesh-before-local and arrival order; single path has no rank.
// Feature-specific path-table/sidecar/listen-set cases are compiled only when those features exist;
// feature-off builds keep the pure resolver/validation, single-path timing and queue-order tests.

#include "MeshTypes.h"
#include "TestUtil.h"
#include <unity.h>

#include "BeaconTargetResolver.h"
#include "Channels.h"
#include "CryptoEngine.h"
#include "DisplayFormatters.h"
#include "MeshPacketQueue.h"
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
#include "PacketPool.h"
#endif
#include "NodeDB.h"
#include "RadioInterface.h"
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
#include "RadioListenSet.h"
#endif
#include "RadioPath.h"
#include "RadioPathHook.h"
#include "RadioPathService.h"
#include "Router.h"
#include "UptimeClock.h"
#include "airtime.h"
#include "support/MockMeshService.h"
#include "support/PoolPacketTest.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <pb_encode.h>
#include <string>
#if ARCH_PORTDUINO
#include "platform/portduino/PortduinoGlue.h"
#endif

static MockMeshService *mockService;
static uint8_t savedLicense;
static NodeDB *savedNodeDB;
static AirTime *savedAirTime;
static AirTime *fixtureAirTime;

void setUp(void)
{
    mockService = new MockMeshService();
    service = mockService;
    savedLicense = devicestate.owner.is_licensed ? 1 : 0;
    savedNodeDB = nodeDB;
    savedAirTime = airTime;
    nodeDB = new NodeDB(); // loads persisted globals; reset them below for a deterministic fixture
    config = meshtastic_LocalConfig_init_zero;
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    owner = meshtastic_User_init_zero;
    devicestate.owner.is_licensed = savedLicense != 0;
    fixtureAirTime = new AirTime();
    airTime = fixtureAirTime;
    radioPathService.reset();
    devicestate.owner.is_licensed = false;
    RadioInterface::uses_default_frequency_slot = true;
    RadioInterface::uses_custom_channel_name = false;
}

void tearDown(void)
{
    radioPathService.reset();
    devicestate.owner.is_licensed = savedLicense != 0;
    airTime = savedAirTime;
    delete fixtureAirTime;
    fixtureAirTime = nullptr;
    delete nodeDB;
    nodeDB = savedNodeDB;
    service = nullptr;
    delete mockService;
    mockService = nullptr;
}

static uint32_t refHash(const char *s)
{
    uint32_t h = 5381;
    for (const unsigned char *c = (const unsigned char *)s; *c; c++)
        h = ((h << 5) + h) + *c;
    return h;
}

static uint32_t refSlot(const meshtastic_Config_LoRaConfig &lora, const RegionInfo *r, const char *hashedName)
{
    float bwKHz = lora.use_preset ? modemPresetToBwKHz(lora.modem_preset, r->wideLora) : bwCodeToKHz(lora.bandwidth);
    const float width = r->profile->spacing + 2 * r->profile->padding + bwKHz / 1000.0f;
    const uint32_t count = (uint32_t)round((r->freqEnd - r->freqStart + r->profile->spacing) / width);
    if (r->overrideSlot > 0 && (uint32_t)r->overrideSlot <= count)
        return (uint32_t)r->overrideSlot;
    return (refHash(hashedName) % count) + 1;
}

static meshtastic_Config_LoRaConfig presetLora(meshtastic_Config_LoRaConfig_RegionCode region,
                                               meshtastic_Config_LoRaConfig_ModemPreset preset)
{
    meshtastic_Config_LoRaConfig lora = meshtastic_Config_LoRaConfig_init_zero;
    lora.region = region;
    lora.use_preset = true;
    lora.modem_preset = preset;
    return lora;
}

class OwnerTestRadio : public RadioInterface
{
  public:
    int reconfigureCalls = 0;
    int targetReconfigures = 0;
    bool failRestore = false;

    bool reconfigure() override
    {
        reconfigureCalls++;
        if (hasPendingPathOverride()) {
            targetReconfigures++;
            return RadioInterface::reconfigure();
        }
        if (failRestore)
            return false;
        return RadioInterface::reconfigure();
    }
    uint32_t packetTimeMs = 0;
    uint32_t getPacketTime(uint32_t, bool) override { return packetTimeMs; }
    ErrorCode send(meshtastic_MeshPacket *) override { return ERRNO_OK; }
    bool isDisabled() const { return disabled; }
    uint8_t getCr() const { return cr; }
    uint32_t slotTimeMsecPublic() const { return slotTimeMsec; }
    uint32_t slotTimeForPathPublic(const RadioPath &path) const { return slotTimeForPath(path); }
    uint32_t slotTimeForPathRefPublic(const PathRef &ref) const { return slotTimeForPathRef(ref); }
    uint32_t slotTimeForPacketPublic(const meshtastic_MeshPacket *p) const { return slotTimeForPacket(p); }

    uint8_t encodeHeaderChannel(meshtastic_MeshPacket *p)
    {
        beginSending(p);
        const uint8_t channel = radioBuffer.header.channel;
        sendingPacket = nullptr;
        return channel;
    }
};

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
class SendLocalCaptureRouter : public Router
{
  public:
    SendLocalCaptureRouter() { addInterface(std::unique_ptr<RadioInterface>(new OwnerTestRadio())); }

    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        PacketContext ctx;
        PathRef path;
        uint8_t channel = RADIO_PATH_CHANNEL_INVALID;
        if (packetPool.lookupPacketContext(p, ctx) == PacketContextLookup::Present && (ctx.flags & PACKET_CONTEXT_BOUND)) {
            path = ctx.path;
            channel = ctx.channelIndex;
        }
        sentPackets.push_back(*p);
        sentPaths.push_back(path);
        sentChannels.push_back(channel);
        packetPool.release(p);
        return ERRNO_OK;
    }

    void enqueueReceivedMessage(meshtastic_MeshPacket *p) override { packetPool.release(p); }

    std::vector<meshtastic_MeshPacket> sentPackets;
    std::vector<PathRef> sentPaths;
    std::vector<uint8_t> sentChannels;
};
#endif

static RadioPath ownerPathFor(const meshtastic_Config_LoRaConfig &lora, const char *name)
{
    RadioPathResolution res;
    TEST_ASSERT_TRUE(resolveRadioPath(lora, name, RadioPathResolveOptions{}, true, res));
    return res.path;
}

static void configureOwnerChannelFixture()
{
    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    channelFile.channels_count = 1;
    meshtastic_Channel &ch = channelFile.channels[0];
    ch = meshtastic_Channel_init_zero;
    ch.index = 0;
    ch.has_settings = true;
    ch.role = meshtastic_Channel_Role_PRIMARY;
    strncpy(ch.settings.name, "Home", sizeof(ch.settings.name) - 1);
    ch.settings.psk.size = 1;
    ch.settings.psk.bytes[0] = 1;
    channels.onConfigChanged();
}

void test_resolveRadioPath_everyRegionPresetTunesDocumentedSlot()
{
    RadioPathResolveOptions opts;
    opts.licensed = true;
    unsigned checked = 0;
    for (const RegionInfo *r = regions; r->code != meshtastic_Config_LoRaConfig_RegionCode_UNSET; r++) {
        for (const meshtastic_Config_LoRaConfig_ModemPreset *p = r->getAvailablePresets(); *p != MODEM_PRESET_END; p++) {
            const auto lora = presetLora(r->code, *p);
            RadioPathResolution res;
            TEST_ASSERT_TRUE(resolveRadioPath(lora, "", opts, false, res));
            const char *presetName = DisplayFormatters::getModemPresetDisplayName(*p, false, true);
            const uint32_t slotOneBased = refSlot(lora, r, presetName);
            const uint32_t slot = res.path.slot;
            TEST_ASSERT_EQUAL_UINT32_MESSAGE(slotOneBased - 1, slot, r->name);

            float bw = 0;
            uint8_t sf = 0, cr = 0;
            modemPresetToParams(*p, r->wideLora, bw, sf, cr);
            TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.0001f, bw, res.path.bandwidthKHz, r->name);
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(sf, res.path.spreadFactor, r->name);
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(cr, res.path.codingRate, r->name);
            TEST_ASSERT_EQUAL_UINT16_MESSAGE(r->wideLora ? 12 : 16, res.path.preambleLength, r->name);

            const float width = r->profile->spacing + 2 * r->profile->padding + bw / 1000.0f;
            const float freq = r->freqStart + bw / 2000.0f + r->profile->padding + slot * width;
            TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.0005f, freq, res.path.frequencyMHz, r->name);
            TEST_ASSERT_TRUE_MESSAGE(res.usesDefaultFrequencySlot, r->name);
            TEST_ASSERT_FALSE_MESSAGE(res.customChannelName, r->name);
            TEST_ASSERT_EQUAL_INT_MESSAGE(r->code, res.path.region, r->name);
            TEST_ASSERT_EQUAL_INT_MESSAGE(*p, res.path.preset, r->name);
            const int8_t expectedPower = r->powerLimit ? (int8_t)r->powerLimit : 17;
            TEST_ASSERT_EQUAL_INT_MESSAGE(expectedPower, res.path.power, r->name);
            TEST_ASSERT_TRUE_MESSAGE(res.path.flags & RADIO_PATH_FLAG_EXPLICIT_HEADER, r->name);
            TEST_ASSERT_TRUE_MESSAGE(res.path.flags & RADIO_PATH_FLAG_CRC, r->name);
            checked++;
        }
    }
    TEST_ASSERT_GREATER_THAN_UINT32(0, checked);
}

void test_resolveRadioPath_customModemAndPresetCodingRate()
{
    meshtastic_Config_LoRaConfig lora = meshtastic_Config_LoRaConfig_init_zero;
    lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    lora.use_preset = false;
    lora.bandwidth = 125;
    lora.spread_factor = 8;
    lora.coding_rate = 6;

    RadioPathResolution res;
    TEST_ASSERT_TRUE(resolveRadioPath(lora, "Home", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 125.0f, res.path.bandwidthKHz);
    TEST_ASSERT_EQUAL_UINT8(8, res.path.spreadFactor);
    TEST_ASSERT_EQUAL_UINT8(6, res.path.codingRate);
    TEST_ASSERT_TRUE(res.customChannelName);
    TEST_ASSERT_EQUAL_MESSAGE((int)radioPathLdroEnabled(8, 125.0f), (int)((res.path.flags & RADIO_PATH_FLAG_LDRO) != 0),
                              "path flag follows the LDRO rule for SF8 at 125 kHz");

    meshtastic_Config_LoRaConfig narrow = lora;
    narrow.spread_factor = 11;
    TEST_ASSERT_TRUE(resolveRadioPath(narrow, "Home", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_MESSAGE((int)radioPathLdroEnabled(11, 125.0f), (int)((res.path.flags & RADIO_PATH_FLAG_LDRO) != 0),
                              "path flag follows the LDRO rule for SF11 at 125 kHz");

    meshtastic_Config_LoRaConfig special = lora;
    special.bandwidth = 200;
    TEST_ASSERT_TRUE(resolveRadioPath(special, "Home", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 203.125f, res.path.bandwidthKHz);

    auto slow = presetLora(meshtastic_Config_LoRaConfig_RegionCode_EU_868, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW);
    slow.coding_rate = 5;
    TEST_ASSERT_TRUE(resolveRadioPath(slow, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(8, res.path.codingRate, "a lower custom CR leaves the preset's CR");

    auto fast = presetLora(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    fast.coding_rate = 7;
    TEST_ASSERT_TRUE(resolveRadioPath(fast, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(7, res.path.codingRate, "a higher custom CR raises the preset's CR");

    fast.coding_rate = 9;
    TEST_ASSERT_TRUE(resolveRadioPath(fast, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(5, res.path.codingRate, "an out-of-range custom CR is ignored");
}

void test_resolveRadioPath_overrideFrequencyAndOffset()
{
    auto lora = presetLora(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    lora.channel_num = 40;
    lora.frequency_offset = -0.125f;
    RadioPathResolution res;
    TEST_ASSERT_TRUE(resolveRadioPath(lora, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_UINT32(39, res.path.slot);
    TEST_ASSERT_FALSE(res.usesDefaultFrequencySlot);
    const float base = 902.0f + 0.125f + 39 * 0.25f;
    TEST_ASSERT_FLOAT_WITHIN(0.0005f, base - 0.125f, res.path.frequencyMHz);

    lora.override_frequency = 915.5f;
    TEST_ASSERT_TRUE(resolveRadioPath(lora, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_UINT32(RADIO_PATH_SLOT_OVERRIDE, res.path.slot);
    TEST_ASSERT_FLOAT_WITHIN(0.0005f, 915.375f, res.path.frequencyMHz);
    TEST_ASSERT_FALSE(res.usesDefaultFrequencySlot);

    lora.override_frequency = 0;
    lora.channel_num = 1;
    lora.frequency_offset = -0.2f;
    TEST_ASSERT_TRUE_MESSAGE(resolveRadioPath(lora, "", RadioPathResolveOptions{}, false, res),
                             "an offset at the band edge is still a crystal correction");
    TEST_ASSERT_FLOAT_WITHIN(0.0005f, 902.125f - 0.2f, res.path.frequencyMHz);

    // LongFast fills EU_868 from edge to edge, so there every offset crosses one.
    auto eu = presetLora(meshtastic_Config_LoRaConfig_RegionCode_EU_868, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    eu.frequency_offset = 0.004f;
    TEST_ASSERT_TRUE(resolveRadioPath(eu, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_FLOAT_WITHIN(0.0005f, 869.529f, res.path.frequencyMHz);
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::None, (int)validateRadioPathForHardware(res.path, false, false, true));
}

// A radio with no path does not start, so saved settings always resolve, even in a region the node may not use.
void test_resolveRadioPath_ownSettingsAlwaysResolve()
{
    RadioPathResolveOptions own;
    own.ownSettings = true;
    RadioPathResolution res;
    auto unknown = presetLora((meshtastic_Config_LoRaConfig_RegionCode)250, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    TEST_ASSERT_TRUE(resolveRadioPath(unknown, "", own, true, res));
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::RegionUnrecognized, (int)res.issues[0].code);
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_RegionCode_UNSET, res.path.region);
    TEST_ASSERT_TRUE(res.path.frequencyMHz > 0);

    auto ham = presetLora(meshtastic_Config_LoRaConfig_RegionCode_ITU1_2M, meshtastic_Config_LoRaConfig_ModemPreset_TINY_FAST);
    TEST_ASSERT_TRUE(resolveRadioPath(ham, "", own, true, res));
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::RegionRequiresLicense, (int)res.issues[0].code);
}

void test_resolveRadioPath_powerClampAndLicensedOverride()
{
    auto lora = presetLora(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    RadioPathResolution res;
    TEST_ASSERT_TRUE(resolveRadioPath(lora, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_INT8(0, res.path.nominalPower);
    TEST_ASSERT_EQUAL_INT8(30, res.path.power);
    TEST_ASSERT_EQUAL_INT8(30, res.canonical.tx_power);

    lora.tx_power = 35;
    TEST_ASSERT_TRUE(resolveRadioPath(lora, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_INT8(35, res.path.nominalPower);
    TEST_ASSERT_EQUAL_INT8(30, res.path.power);
    RadioPathResolveOptions licensed;
    licensed.licensed = true;
    TEST_ASSERT_TRUE(resolveRadioPath(lora, "", licensed, false, res));
    TEST_ASSERT_EQUAL_INT8(35, res.path.power);

    lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_433;
    lora.tx_power = 20;
    TEST_ASSERT_TRUE(resolveRadioPath(lora, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_INT8(10, res.path.power);

    lora.sx126x_rx_boosted_gain = true;
    lora.fem_lna_mode = meshtastic_Config_LoRaConfig_FEM_LNA_Mode_ENABLED;
    TEST_ASSERT_TRUE(resolveRadioPath(lora, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_UINT8(1, res.path.rxGain);
    TEST_ASSERT_EQUAL_UINT8((uint8_t)meshtastic_Config_LoRaConfig_FEM_LNA_Mode_ENABLED, res.path.fem);
}

void test_resolveRadioPath_unsetRegionAndRegulatoryPin()
{
    auto lora = presetLora(meshtastic_Config_LoRaConfig_RegionCode_UNSET, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    RadioPathResolution res;
    TEST_ASSERT_TRUE(resolveRadioPath(lora, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_RegionCode_UNSET, res.path.region);
    TEST_ASSERT_EQUAL_UINT32(0, res.path.slot);
    TEST_ASSERT_FLOAT_WITHIN(0.0005f, 902.125f, res.path.frequencyMHz);
    TEST_ASSERT_TRUE(res.usesDefaultFrequencySlot);

    auto us = presetLora(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    us.tx_power = 30;
    RadioPathResolveOptions pinned;
    pinned.regulatoryPin = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    TEST_ASSERT_TRUE(resolveRadioPath(us, "", pinned, true, res));
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_RegionCode_EU_868, res.path.region);
    TEST_ASSERT_EQUAL_UINT32(0, res.path.slot);
    TEST_ASSERT_FLOAT_WITHIN(0.0005f, 869.525f, res.path.frequencyMHz);
    TEST_ASSERT_EQUAL_INT8(27, res.path.power);
    TEST_ASSERT_EQUAL_INT(0, res.issueCount);
}

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
// With the feature off, validation notifies the client itself, as it always has.
void test_validateConfigLora_isPure()
{
    RadioInterface::uses_default_frequency_slot = false;
    RadioInterface::uses_custom_channel_name = true;

    auto badPin = presetLora(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    badPin.channel_num = 5000;
    const auto badPinCopy = badPin;
    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(badPin));
    TEST_ASSERT_EQUAL_MEMORY(&badPinCopy, &badPin, sizeof(badPin));
    TEST_ASSERT_FALSE_MESSAGE(RadioInterface::uses_default_frequency_slot, "validation must not publish slot flags");
    TEST_ASSERT_TRUE_MESSAGE(RadioInterface::uses_custom_channel_name, "validation must not publish name flags");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, mockService->notificationCount, "validation must not notify");

    auto badPreset =
        presetLora(meshtastic_Config_LoRaConfig_RegionCode_EU_868, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO);
    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(badPreset));
    TEST_ASSERT_FALSE(RadioInterface::uses_default_frequency_slot);
    TEST_ASSERT_TRUE(RadioInterface::uses_custom_channel_name);
    TEST_ASSERT_EQUAL_UINT32(0, mockService->notificationCount);

    auto good = presetLora(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST);
    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(good));
    TEST_ASSERT_FALSE(RadioInterface::uses_default_frequency_slot);
    TEST_ASSERT_TRUE(RadioInterface::uses_custom_channel_name);
    TEST_ASSERT_EQUAL_UINT32(0, mockService->notificationCount);
}
#endif

static uint32_t expectedLdroAirtime(uint8_t sf, float bwKHz, uint8_t cr, uint16_t preamble, bool ldro, uint32_t len)
{
    const float tSym = (float)(1u << sf) / (bwKHz * 1000.0f);
    const float numer = 8.0f * len - 4.0f * sf + 28.0f + 16.0f;
    const float payload = std::max(std::ceil(numer / (4.0f * (sf - 2.0f * (ldro ? 1.0f : 0.0f)))), 0.0f);
    const float total = (preamble + 4.25f + 8.0f + payload * cr) * tSym;
    return (uint32_t)(total * 1000.0f);
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
void test_ldroRuleMasksAndAirtime(void)
{
    TEST_ASSERT_TRUE(radioPathLdroEnabled(11, 125.0f));
    TEST_ASSERT_TRUE(radioPathLdroEnabled(12, 250.0f));
    TEST_ASSERT_FALSE(radioPathLdroEnabled(10, 125.0f));
    TEST_ASSERT_TRUE(lr2021AutoLdro(11, 125.0f));
    TEST_ASSERT_FALSE(lr2021AutoLdro(8, 125.0f));
    RadioPath path;
    path.bandwidthKHz = 125.0f;
    path.spreadFactor = 7;
    path.codingRate = 5;
    path.preambleLength = 16;
    TEST_ASSERT_EQUAL_UINT32(expectedLdroAirtime(7, 125.0f, 5, 16, false, 220), radioPathTimeOnAirMsec(path, 220));
    path.spreadFactor = 11;
    TEST_ASSERT_EQUAL_UINT32(expectedLdroAirtime(11, 125.0f, 5, 16, true, 220), radioPathTimeOnAirMsec(path, 220));
}
#endif

void test_resolveRadioPath_clampRecordsRepairs()
{
    RadioPathResolution res;
    auto swapped =
        presetLora(meshtastic_Config_LoRaConfig_RegionCode_EU_866, meshtastic_Config_LoRaConfig_ModemPreset_NARROW_FAST);
    TEST_ASSERT_FALSE(resolveRadioPath(swapped, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::PresetRegionSwap, (int)res.issues[0].code);
    TEST_ASSERT_TRUE(resolveRadioPath(swapped, "", RadioPathResolveOptions{}, true, res));
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_RegionCode_EU_N_868, res.canonical.region);
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_RegionCode_EU_N_868, res.path.region);

    auto badPin = presetLora(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    badPin.channel_num = 5000;
    TEST_ASSERT_TRUE(resolveRadioPath(badPin, "", RadioPathResolveOptions{}, true, res));
    TEST_ASSERT_EQUAL_UINT32(0, res.canonical.channel_num);
    TEST_ASSERT_TRUE(res.usesDefaultFrequencySlot);
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::ChannelNumberInvalid, (int)res.issues[0].code);

    meshtastic_Config_LoRaConfig wide = meshtastic_Config_LoRaConfig_init_zero;
    wide.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    wide.use_preset = false;
    wide.bandwidth = 500;
    wide.spread_factor = 11;
    wide.coding_rate = 5;
    TEST_ASSERT_TRUE(resolveRadioPath(wide, "", RadioPathResolveOptions{}, true, res));
    TEST_ASSERT_EQUAL_UINT16(250, res.canonical.bandwidth);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 250.0f, res.path.bandwidthKHz);
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::BandwidthExceedsRegion, (int)res.issues[0].code);

    auto badPreset =
        presetLora(meshtastic_Config_LoRaConfig_RegionCode_EU_868, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO);
    TEST_ASSERT_TRUE(resolveRadioPath(badPreset, "", RadioPathResolveOptions{}, true, res));
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, res.canonical.modem_preset);
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::PresetInvalidForRegion, (int)res.issues[0].code);
}

void test_radioDiscoveryRegionCorrection_onlyForIdentifiedRadioAndSetRegion()
{
    auto failedProbe = radioDiscoveryRegionCorrection(meshtastic_Config_LoRaConfig_RegionCode_LORA_24, false, false, true);
    TEST_ASSERT_FALSE_MESSAGE(failedProbe.applies, "a failed probe must not change the live region");
    auto failedProbeWide = radioDiscoveryRegionCorrection(meshtastic_Config_LoRaConfig_RegionCode_US, false, true, false);
    TEST_ASSERT_FALSE_MESSAGE(failedProbeWide.applies, "a failed wide-only probe must not change the live region");

    auto lora24OnSubGhz = radioDiscoveryRegionCorrection(meshtastic_Config_LoRaConfig_RegionCode_LORA_24, true, false, true);
    TEST_ASSERT_TRUE(lora24OnSubGhz.applies);
    TEST_ASSERT_EQUAL_INT((int)meshtastic_Config_LoRaConfig_RegionCode_UNSET, (int)lora24OnSubGhz.region);

    auto subGhzOnWideOnly = radioDiscoveryRegionCorrection(meshtastic_Config_LoRaConfig_RegionCode_EU_868, true, true, false);
    TEST_ASSERT_TRUE(subGhzOnWideOnly.applies);
    TEST_ASSERT_EQUAL_INT((int)meshtastic_Config_LoRaConfig_RegionCode_LORA_24, (int)subGhzOnWideOnly.region);

    auto unsetConfigured = radioDiscoveryRegionCorrection(meshtastic_Config_LoRaConfig_RegionCode_UNSET, true, true, false);
    TEST_ASSERT_FALSE_MESSAGE(unsetConfigured.applies, "an unset region must stay unset without a correction loop");
    auto matching = radioDiscoveryRegionCorrection(meshtastic_Config_LoRaConfig_RegionCode_US, true, false, true);
    TEST_ASSERT_FALSE(matching.applies);
}

static RadioPath makePath(float freq)
{
    RadioPath path;
    path.frequencyMHz = freq;
    path.bandwidthKHz = 250.0f;
    path.spreadFactor = 9;
    path.codingRate = 5;
    path.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    path.preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    return path;
}

void test_radioPathValidation_rejectsUnknownAndHamPaths()
{
    auto badRegion = presetLora((meshtastic_Config_LoRaConfig_RegionCode)250, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    RadioPathResolution res;
    TEST_ASSERT_FALSE(resolveRadioPath(badRegion, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::RegionUnrecognized, (int)res.issues[0].code);

    auto ham = presetLora(meshtastic_Config_LoRaConfig_RegionCode_ITU1_2M, meshtastic_Config_LoRaConfig_ModemPreset_TINY_FAST);
    TEST_ASSERT_FALSE(resolveRadioPath(ham, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::RegionRequiresLicense, (int)res.issues[0].code);
    RadioPathResolveOptions licensed;
    licensed.licensed = true;
    TEST_ASSERT_TRUE(resolveRadioPath(ham, "", licensed, false, res));

    auto overrideLora =
        presetLora(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    overrideLora.override_frequency = 950.0f;
    TEST_ASSERT_TRUE_MESSAGE(resolveRadioPath(overrideLora, "", RadioPathResolveOptions{}, false, res),
                             "an override frequency has no band limit");

    RadioPath subGhz = makePath(915.0f);
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::None, (int)validateRadioPathForHardware(subGhz, false, false, true));
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::RadioUnsupported, (int)validateRadioPathForHardware(subGhz, false, true, false));
    RadioPath wide = makePath(2440.0f);
    wide.region = meshtastic_Config_LoRaConfig_RegionCode_LORA_24;
    wide.power = 10;
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::None, (int)validateRadioPathForHardware(wide, false, true, false));
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::RadioUnsupported, (int)validateRadioPathForHardware(wide, false, false, true));
    RadioPath hamPath = makePath(145.0f);
    hamPath.region = meshtastic_Config_LoRaConfig_RegionCode_ITU1_2M;
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::RegionRequiresLicense,
                          (int)validateRadioPathForHardware(hamPath, false, false, true));
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
void test_radioPathService_boundedTableBusyCommitAndStaleRefs()
{
    radioPathService.reset();
    RadioPath paths[MAX_RADIO_PATHS + 1];
    for (uint8_t i = 0; i <= MAX_RADIO_PATHS; i++)
        paths[i] = makePath(915.0f + i);
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.publish(paths, MAX_RADIO_PATHS + 1), "overflow must be rejected");
    TEST_ASSERT_TRUE(radioPathService.publish(paths, MAX_RADIO_PATHS));
    const PathRef ref = radioPathService.refFor(0);
    TEST_ASSERT_TRUE(ref.valid());
    RadioPath snap;
    TEST_ASSERT_TRUE(radioPathService.resolve(ref, snap));
    TEST_ASSERT_TRUE(radioPathService.retain(ref));
    TEST_ASSERT_TRUE(radioPathService.isPinned());
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.publish(paths, 1), "a pinned generation must block replacement");
    TEST_ASSERT_TRUE(radioPathService.release(ref));
    TEST_ASSERT_FALSE(radioPathService.isPinned());

    TEST_ASSERT_TRUE(radioPathService.publish(paths, 2));
    const PathRef secondRef = radioPathService.refFor(0);
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.resolve(ref, snap), "stale generation must fail even with id reuse");
    TEST_ASSERT_TRUE(radioPathService.resolve(secondRef, snap));
    TEST_ASSERT_EQUAL_FLOAT(915.0f, snap.frequencyMHz);

    const uint32_t savedSerial = radioPathService.generation();
    radioPathService.setCommitSerialForTest(0xffffffffu);
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.publish(paths, 2), "generation wrap must not alias old references");
    TEST_ASSERT_TRUE(radioPathService.resolve(secondRef, snap));
    radioPathService.setCommitSerialForTest(savedSerial);
}

void test_packetAllocator_sidecarLifecycleAndClone()
{
    radioPathService.reset();
    RadioPath path = makePath(915.0f);
    TEST_ASSERT_TRUE(radioPathService.publish(&path, 1));
    const PathRef ref = radioPathService.refFor(0);

    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    PacketContext ctx;
    TEST_ASSERT_EQUAL((int)PacketContextLookup::NoContext, (int)packetPool.lookupPacketContext(p, ctx));
    TEST_ASSERT_FALSE(ctx.path.valid());
    TEST_ASSERT_TRUE(radioPathService.bindPacket(p, ref, 3, 0x42, 1, 0));
    TEST_ASSERT_EQUAL((int)PacketContextLookup::Present, (int)packetPool.lookupPacketContext(p, ctx));
    TEST_ASSERT_TRUE(radioPathService.validatePacketContext(p));
    TEST_ASSERT_TRUE(radioPathService.isPinned());

    meshtastic_MeshPacket *plainCopy = packetPool.allocCopy(*p);
    TEST_ASSERT_NOT_NULL(plainCopy);
    PacketContext plainCtx;
    TEST_ASSERT_TRUE(packetPool.readPacketContext(plainCopy, plainCtx));
    TEST_ASSERT_FALSE_MESSAGE(plainCtx.path.valid(), "ordinary allocCopy must not copy path intent");
    packetPool.release(plainCopy);

    meshtastic_MeshPacket *radioCopy = packetPool.allocRadioCopy(*p);
    TEST_ASSERT_NOT_NULL(radioCopy);
    PacketContext radioCtx;
    TEST_ASSERT_TRUE(packetPool.readPacketContext(radioCopy, radioCtx));
    TEST_ASSERT_TRUE(radioCtx.path == ref);
    TEST_ASSERT_EQUAL_INT16(0x42, radioCtx.wireHashOverride);
    TEST_ASSERT_EQUAL_UINT8(1, radioCtx.hopOverride);
    TEST_ASSERT_TRUE(radioPathService.validatePacketContext(radioCopy));

    packetPool.release(p);
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.isPinned(), "the explicit radio clone still pins its generation");
    packetPool.release(radioCopy);
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.isPinned(), "both releases must drop their refs exactly once");

    meshtastic_MeshPacket stack = meshtastic_MeshPacket_init_zero;
    TEST_ASSERT_FALSE_MESSAGE(packetPool.owns(&stack),
                              "a stack packet is not a pool packet; sidecar lookup is never called on it");
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
void test_packetAllocator_checkedOwnershipAndCloneFailure()
{
    radioPathService.reset();
    RadioPath path = makePath(915.0f);
    TEST_ASSERT_TRUE(radioPathService.publish(&path, 1));
    const PathRef ref = radioPathService.refFor(0);

    // A non-pool pointer is invalid ownership, not unbound traffic.
    meshtastic_MeshPacket stack = meshtastic_MeshPacket_init_zero;
    PacketContext ctx;
    TEST_ASSERT_EQUAL_MESSAGE((int)PacketContextLookup::NotPool, (int)packetPool.lookupPacketContext(&stack, ctx),
                              "stack pointer must fail checked lookup");
    TEST_ASSERT_FALSE(radioPathService.validatePacketContext(&stack));
    TEST_ASSERT_FALSE(radioPathService.hasUnknownRxCapture(&stack));
    TEST_ASSERT_FALSE(rxContextIsValid(radioPathService.rxContextFor(&stack)));
    TEST_ASSERT_FALSE(radioPathService.pathOfPacket(stack).valid());
    OwnerTestRadio radio;
    TxIntent intent;
    intent.localOrigin = true;
    intent.explicitChannel = true;
    intent.channel = 0;
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.selectTx(stack, intent), "invalid ownership must fail selection");
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.prepareTx(radio, stack), "invalid ownership must fail prepareTx");
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, radioPathService.txDutyCycleLimit(radio, stack));
    TEST_ASSERT_NULL_MESSAGE(packetPool.allocRadioCopy(stack), "non-pool clone source must fail before allocation");

    // A live empty pool envelope is valid unbound traffic.
    meshtastic_MeshPacket *empty = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(empty);
    TEST_ASSERT_EQUAL((int)PacketContextLookup::NoContext, (int)packetPool.lookupPacketContext(empty, ctx));
    TEST_ASSERT_FALSE(rxContextIsValid(radioPathService.rxContextFor(empty)));
    TEST_ASSERT_FALSE(radioPathService.pathOfPacket(*empty).valid());
    TEST_ASSERT_TRUE(radioPathService.prepareTx(radio, *empty));
    meshtastic_MeshPacket *emptyClone = packetPool.allocRadioCopy(*empty);
    TEST_ASSERT_NOT_NULL(emptyClone);
    PacketContext cloneCtx;
    TEST_ASSERT_EQUAL((int)PacketContextLookup::NoContext, (int)packetPool.lookupPacketContext(emptyClone, cloneCtx));
    packetPool.release(emptyClone);

    // Clone retain is fallible: a stale path fails the clone and rolls back only the acquired ref.
    meshtastic_MeshPacket *bound = packetPool.allocZeroed();
    TEST_ASSERT_TRUE(radioPathService.bindPacket(bound, ref));
    TEST_ASSERT_TRUE(radioPathService.isPinned());
    // An ordinary pool copy is a live empty envelope and clones as unbound without retaining the path.
    meshtastic_MeshPacket *plain = packetPool.allocCopy(*bound);
    TEST_ASSERT_NOT_NULL(plain);
    TEST_ASSERT_EQUAL((int)PacketContextLookup::NoContext, (int)packetPool.lookupPacketContext(plain, ctx));
    meshtastic_MeshPacket *plainClone = packetPool.allocRadioCopy(*plain);
    TEST_ASSERT_NOT_NULL(plainClone);
    TEST_ASSERT_EQUAL((int)PacketContextLookup::NoContext, (int)packetPool.lookupPacketContext(plainClone, cloneCtx));
    packetPool.release(plainClone);
    packetPool.release(plain);
    radioPathService.reset();
    TEST_ASSERT_NULL_MESSAGE(packetPool.allocRadioCopy(*bound), "stale source path must fail the clone");
    packetPool.release(bound);
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.isPinned(), "failed clone must not leak or decrement an unacquired ref");

    // A released source pointer fails before allocating or reading the source.
    meshtastic_MeshPacket *released = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(released);
    const meshtastic_MeshPacket &staleRef = *released;
    packetPool.release(released);
    TEST_ASSERT_NULL_MESSAGE(packetPool.allocRadioCopy(staleRef), "released clone source must fail");

    // An exhausted pool must not skip source validation or leak a destination slot.
    MemoryPool<PacketEnvelope, 1> tinyStorage;
    PacketAllocator tinyAllocator(tinyStorage);
    meshtastic_MeshPacket *tinySrc = tinyAllocator.allocZeroed();
    TEST_ASSERT_NOT_NULL(tinySrc);
    TEST_ASSERT_NULL_MESSAGE(tinyAllocator.allocRadioCopy(stack), "invalid source rejected before allocation attempt");
    TEST_ASSERT_NULL_MESSAGE(tinyAllocator.allocRadioCopy(*tinySrc), "exhausted pool returns null");
    tinyAllocator.release(tinySrc);
    packetPool.release(empty);
}
#endif

void test_radioPathService_generationInvalidatesBoundContext()
{
    radioPathService.reset();
    RadioPath path = makePath(915.0f);
    TEST_ASSERT_TRUE(radioPathService.publish(&path, 1));
    const PathRef first = radioPathService.refFor(0);
    RxContext oldRx;
    oldRx.path = first;
    oldRx.flags = RX_CONTEXT_VALID;
    TEST_ASSERT_TRUE(radioPathService.validateRxContext(oldRx));
    TEST_ASSERT_TRUE(radioPathService.publish(&path, 1));
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.validateRxContext(oldRx), "a new generation must invalidate old arrivals");
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.bindPacket(p, first), "stale generation must not bind new packets");
    packetPool.release(p);
    TEST_ASSERT_FALSE(radioPathService.isPinned());
}

void test_packetContext_expiryRejectsStaleBoundBeacon()
{
    radioPathService.reset();
    RadioPath path = makePath(915.0f);
    TEST_ASSERT_TRUE(radioPathService.publish(&path, 1));
    const PathRef ref = radioPathService.refFor(0);
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    Time::setTestMillis(1000);
    TEST_ASSERT_TRUE(radioPathService.bindPacket(p, ref, 0, -1, 0xff, 2000));
    TEST_ASSERT_TRUE(radioPathService.validatePacketContext(p));
    Time::setTestMillis(2000);
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.validatePacketContext(p), "expired beacon context must be rejected");
    packetPool.release(p);
    Time::useRealClock();
    TEST_ASSERT_FALSE(radioPathService.isPinned());
}

void test_queueEviction_releasesSidecarRef()
{
    radioPathService.reset();
    RadioPath path = makePath(915.0f);
    TEST_ASSERT_TRUE(radioPathService.publish(&path, 1));
    const PathRef ref = radioPathService.refFor(0);
    MeshPacketQueue q(1);

    meshtastic_MeshPacket *victim = packetPool.allocZeroed();
    victim->id = 0x100;
    victim->tx_after = 1000;
    victim->priority = meshtastic_MeshPacket_Priority_DEFAULT;
    TEST_ASSERT_TRUE(radioPathService.bindPacket(victim, ref));
    TEST_ASSERT_TRUE(q.enqueue(victim));
    TEST_ASSERT_TRUE(radioPathService.isPinned());

    meshtastic_MeshPacket *winner = packetPool.allocZeroed();
    winner->id = 0x101;
    winner->priority = meshtastic_MeshPacket_Priority_HIGH;
    TEST_ASSERT_TRUE(q.enqueue(winner));
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.isPinned(), "evicting the queued packet must release its ref");
    TEST_ASSERT_EQUAL_PTR(winner, q.getFront());
    packetPool.release(q.dequeue());
}
#endif

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
static RadioPath listenPath(uint8_t sf, float bw = 250.0f, float freq = 915.0f,
                            meshtastic_Config_LoRaConfig_RegionCode region = meshtastic_Config_LoRaConfig_RegionCode_US,
                            uint16_t preamble = 16)
{
    RadioPath path;
    path.frequencyMHz = freq;
    path.bandwidthKHz = bw;
    path.spreadFactor = sf;
    path.codingRate = 5;
    path.region = region;
    path.preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    path.preambleLength = preamble;
    path.flags = RADIO_PATH_FLAG_EXPLICIT_HEADER | RADIO_PATH_FLAG_CRC;
    return path;
}

static int findListenEntry(const ListenSetPlan &plan, uint8_t pathId)
{
    for (uint8_t i = 0; i < plan.count; i++)
        if (plan.entries[i].pathId == pathId)
            return i;
    return -1;
}

static int countOmissionReason(const ListenSetPlan &plan, ListenOmissionReason reason)
{
    int n = 0;
    for (uint8_t i = 0; i < plan.omissionCount; i++)
        if (plan.omissions[i].reason == reason)
            n++;
    return n;
}

void test_lr2021ListenSet_validatorRuleBoundaries()
{
    for (uint8_t sf = 5; sf <= 12; sf++) {
        const uint8_t expected[] = {10, 10, 12, 12, 14, 14, 16, 16};
        TEST_ASSERT_EQUAL_UINT8(expected[sf - 5], lr2021DetectionFactor(sf));
    }
    TEST_ASSERT_EQUAL_UINT8(0, lr2021DetectionFactor(4));
    TEST_ASSERT_TRUE(lr2021LdroRecommended(11, 125.0f));
    TEST_ASSERT_TRUE(lr2021LdroRecommended(12, 250.0f));
    TEST_ASSERT_FALSE(lr2021LdroRecommended(11, 250.0f));
    TEST_ASSERT_FALSE(lr2021LdroRecommended(12, 500.0f));
    TEST_ASSERT_TRUE(lr2021AutoLdro(11, 125.0f));
    TEST_ASSERT_TRUE(lr2021AutoLdro(12, 250.0f));
    TEST_ASSERT_FALSE(lr2021AutoLdro(10, 125.0f));

    RadioPath p[5];
    p[0] = listenPath(8);
    p[1] = listenPath(9);
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::None, (int)validateListenSet(p, 2, ListenSetOrder::Rx));
    std::swap(p[0], p[1]);
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::WrongMainOrder, (int)validateListenSet(p, 2, ListenSetOrder::Rx));
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::None, (int)validateListenSet(p, 2, ListenSetOrder::Cad));

    p[0] = listenPath(7);
    p[1] = listenPath(12);
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::SpreadTooWide, (int)validateListenSet(p, 2));
    p[0] = listenPath(4);
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::SpreadingFactorOutOfRange, (int)validateListenSet(p, 2));
    p[0] = listenPath(7);
    p[1] = listenPath(7);
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::DuplicateSpreadingFactor, (int)validateListenSet(p, 2));

    for (uint8_t i = 0; i < 5; i++)
        p[i] = listenPath(7 + (i < 4 ? i : 0));
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::TooManyDetectors, (int)validateListenSet(p, 5));

    for (uint8_t i = 0; i < 4; i++)
        p[i] = listenPath(7 + i, 812.5f);
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::BandwidthSidesLimit, (int)validateListenSet(p, 4));
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::None, (int)validateListenSet(p, 3));
    for (uint8_t i = 0; i < 3; i++)
        p[i] = listenPath(10 + i, 125.0f);
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::MainSpreadingFactorSidesLimit, (int)validateListenSet(p, 3));
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::None, (int)validateListenSet(p, 2));
}

void test_lr2021ListenSet_validatorBudgetAndPinPermissiveCases()
{
    RadioPath p[3];
    p[0] = listenPath(11, 1000.0f);
    p[1] = listenPath(12, 1000.0f);
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)ListenSetIssue::DetectionBudgetExceeded, (int)validateListenSet(p, 2),
                                  "SF11+12 at 1 MHz equals 32e6 and must fail even though the pin omits the main factor");
    // float 999.999f is 999.999023 kHz; exact ceil Hz is 1 MHz, so equality fails while truncation would accept.
    p[0].bandwidthKHz = p[1].bandwidthKHz = 999.999f;
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)ListenSetIssue::DetectionBudgetExceeded, (int)validateListenSet(p, 2),
                                  "float rounding just above 999.999 kHz puts ceil Hz at 1 MHz");
    p[0].bandwidthKHz = p[1].bandwidthKHz = 999.5f;
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::None, (int)validateListenSet(p, 2));

    // float 695.6525f is 695.652527 kHz; ceil Hz 695,653 * 46 = 32,000,038 >= 32e6; truncation gives 695,652.
    p[0] = listenPath(9, 695.6525f);
    p[1] = listenPath(11, 695.6525f);
    p[2] = listenPath(12, 695.6525f);
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)ListenSetIssue::DetectionBudgetExceeded, (int)validateListenSet(p, 3),
                                  "ceil fractional bandwidth pushes SF9+11+12 over the strict budget");
    p[0].bandwidthKHz = p[1].bandwidthKHz = p[2].bandwidthKHz = 695.65f;
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::None, (int)validateListenSet(p, 3));

    p[0] = listenPath(6);
    p[1] = listenPath(6);
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::DuplicateSpreadingFactor, (int)validateListenSet(p, 2));
    p[0] = listenPath(5, 250.0f, 915.0f, meshtastic_Config_LoRaConfig_RegionCode_US, 11);
    p[1] = listenPath(6, 250.0f, 915.0f, meshtastic_Config_LoRaConfig_RegionCode_US, 12);
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)ListenSetIssue::PreambleInvalid, (int)validateListenSet(p, 2),
                                  "SF5 needs at least 12 preamble symbols");
    p[0].preambleLength = 12;
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::None, (int)validateListenSet(p, 2));

    p[0] = listenPath(8);
    p[1] = listenPath(9);
    p[0].flags &= ~RADIO_PATH_FLAG_EXPLICIT_HEADER;
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::HeaderMismatch, (int)validateListenSet(p, 2));
    p[1].flags &= ~RADIO_PATH_FLAG_EXPLICIT_HEADER;
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::None, (int)validateListenSet(p, 2));
    p[0].flags &= ~RADIO_PATH_FLAG_CRC;
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::CrcMismatch, (int)validateListenSet(p, 2));

    p[0] = listenPath(8);
    p[1] = listenPath(9);
    p[0].syncWord = 0x12b;
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::SyncWordInvalid, (int)validateListenSet(p, 2));
    p[0].syncWord = 0x2b;
    p[0].frequencyMHz = 916.0f;
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::RfMismatch, (int)validateListenSet(p, 2));
    p[0].frequencyMHz = 915.0f;
    p[0].bandwidthKHz = 0.0f;
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::BandwidthInvalid, (int)validateListenSet(p, 2));
}

void test_lr2021ListenSet_builderSidebandPreference()
{
    ListenSetBuildOptions options;
    options.autoSidebands = true;
    options.revision = 7;

    ListenCandidate c;
    c.kind = ListenCandidateKind::Intended;
    c.pathId = 0;
    c.order = 0;
    c.path = listenPath(9, 250.0f, 915.0f, meshtastic_Config_LoRaConfig_RegionCode_US, 16);
    ListenSetPlan plan = buildListenSet(&c, 1, options);
    TEST_ASSERT_EQUAL_UINT32(7, plan.revision);
    TEST_ASSERT_EQUAL_UINT8(4, plan.count);
    const uint8_t mediumSf[] = {7, 8, 9, 10};
    const uint8_t mediumIds[] = {2, 1, 0, 3};
    for (uint8_t i = 0; i < 4; i++) {
        TEST_ASSERT_EQUAL_UINT8(mediumSf[i], plan.entries[i].path.spreadFactor);
        TEST_ASSERT_EQUAL_UINT8(mediumIds[i], plan.entries[i].pathId);
        TEST_ASSERT_EQUAL_UINT8(i, plan.entries[i].detector);
        TEST_ASSERT_FLOAT_WITHIN(0.0001f, 915.0f, plan.entries[i].path.frequencyMHz);
        TEST_ASSERT_FLOAT_WITHIN(0.0001f, 250.0f, plan.entries[i].path.bandwidthKHz);
    }
    RadioPath set[4];
    for (uint8_t i = 0; i < 4; i++)
        set[i] = plan.entries[i].path;
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::None, (int)validateListenSet(set, 4, ListenSetOrder::Rx));
    TEST_ASSERT_EQUAL_INT(2, findListenEntry(plan, 0));
    TEST_ASSERT_GREATER_THAN_INT(1, countOmissionReason(plan, ListenOmissionReason::Capacity));

    c.path = listenPath(7, 250.0f);
    plan = buildListenSet(&c, 1, options);
    TEST_ASSERT_EQUAL_UINT8(4, plan.count);
    for (uint8_t i = 0; i < 4; i++) {
        TEST_ASSERT_EQUAL_UINT8(7 + i, plan.entries[i].path.spreadFactor);
        TEST_ASSERT_EQUAL_UINT8(i, plan.entries[i].pathId);
    }

    c.path = listenPath(11, 250.0f);
    plan = buildListenSet(&c, 1, options);
    TEST_ASSERT_EQUAL_UINT8(4, plan.count);
    const uint8_t longFasterSf[] = {8, 9, 10, 11};
    const uint8_t longFasterIds[] = {3, 2, 1, 0};
    for (uint8_t i = 0; i < 4; i++) {
        TEST_ASSERT_EQUAL_UINT8(longFasterSf[i], plan.entries[i].path.spreadFactor);
        TEST_ASSERT_EQUAL_UINT8(longFasterIds[i], plan.entries[i].pathId);
    }

    c.path = listenPath(11, 500.0f);
    c.path.codingRate = 8;
    plan = buildListenSet(&c, 1, options);
    TEST_ASSERT_EQUAL_UINT8(4, plan.count);
    RadioPath longSet[4];
    for (uint8_t i = 0; i < 4; i++) {
        TEST_ASSERT_EQUAL_UINT8(longFasterSf[i], plan.entries[i].path.spreadFactor);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(8, plan.entries[i].path.codingRate, "LongTurbo keeps CR 4/8 on every side");
        longSet[i] = plan.entries[i].path;
    }
    TEST_ASSERT_EQUAL_INT((int)ListenSetIssue::None, (int)validateListenSet(longSet, 4, ListenSetOrder::Rx));

    c.path = listenPath(5, 250.0f);
    plan = buildListenSet(&c, 1, options);
    TEST_ASSERT_EQUAL_UINT8(4, plan.count);
    const uint8_t explicitLowSf[] = {5, 7, 8, 9};
    for (uint8_t i = 0; i < 4; i++)
        TEST_ASSERT_EQUAL_UINT8(explicitLowSf[i], plan.entries[i].path.spreadFactor);
}

// The side SFs generated for every lead from SF12 to SF6, at each ordinary bandwidth: nearest faster ones first, down to SF7,
// then slower ones. SF12 needs SF10 tried again: it is refused beside SF11 and SF12 alone, and allowed once SF9 is in the set.
void test_lr2021ListenSet_sideSfsForEveryLead()
{
    static const struct {
        uint8_t lead;
        uint8_t sides[3]; // in path id order, 1 to 3
    } cases[] = {{12, {11, 10, 9}}, {11, {10, 9, 8}}, {10, {9, 8, 7}}, {9, {8, 7, 10}},
                 {8, {7, 9, 10}},   {7, {8, 9, 10}},  {6, {7, 8, 9}}};
    ListenSetBuildOptions options;
    options.autoSidebands = true;
    for (float bw : {125.0f, 250.0f, 500.0f}) {
        for (const auto &expected : cases) {
            ListenCandidate c;
            c.kind = ListenCandidateKind::Intended;
            c.pathId = 0;
            c.path = listenPath(expected.lead, bw);
            const ListenSetPlan plan = buildListenSet(&c, 1, options);
            char msg[48];
            snprintf(msg, sizeof(msg), "lead SF%u at %u kHz", (unsigned)expected.lead, (unsigned)bw);
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(4, plan.count, msg);
            uint8_t sfOfPath[4] = {};
            for (uint8_t i = 0; i < 4; i++) {
                const ListenSetEntry &entry = plan.entries[i];
                TEST_ASSERT_LESS_THAN_UINT8_MESSAGE(4, entry.pathId, msg);
                sfOfPath[entry.pathId] = entry.path.spreadFactor;
                TEST_ASSERT_EQUAL_UINT8_MESSAGE(i, entry.detector, msg);
                if (i)
                    TEST_ASSERT_GREATER_THAN_UINT8_MESSAGE(plan.entries[i - 1].path.spreadFactor, entry.path.spreadFactor, msg);
            }
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(expected.lead, sfOfPath[0], msg);
            TEST_ASSERT_EQUAL_UINT8_ARRAY_MESSAGE(expected.sides, &sfOfPath[1], 3, msg);
        }
    }
}

void test_lr2021ListenSet_builderWidePolicyPriorityAndStableIds()
{
    ListenSetBuildOptions options;
    options.autoSidebands = true;

    ListenCandidate c;
    c.kind = ListenCandidateKind::Intended;
    c.pathId = 0;
    c.order = 0;
    c.path = listenPath(7, 812.5f, 2440.0f, meshtastic_Config_LoRaConfig_RegionCode_LORA_24);
    ListenSetPlan plan = buildListenSet(&c, 1, options);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, plan.count, "wide 2.4 GHz policy omits automatic sidebands");
    TEST_ASSERT_EQUAL_UINT8(7, plan.entries[0].path.spreadFactor);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(5, countOmissionReason(plan, ListenOmissionReason::WideBandPolicy));

    ListenCandidate wideExplicit[4];
    wideExplicit[0] = c;
    for (uint8_t i = 1; i < 4; i++) {
        wideExplicit[i] = c;
        wideExplicit[i].kind = ListenCandidateKind::Explicit;
        wideExplicit[i].pathId = i;
        wideExplicit[i].order = i;
        wideExplicit[i].path.spreadFactor = 7 + i;
    }
    plan = buildListenSet(wideExplicit, 4, options);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(3, plan.count,
                                    "812.5 kHz SF7/8/9 is legal; SF10 would be a third side, forbidden above 500 kHz");
    for (uint8_t i = 0; i < 3; i++) {
        TEST_ASSERT_EQUAL_UINT8(7 + i, plan.entries[i].path.spreadFactor);
        TEST_ASSERT_EQUAL_UINT8(i, plan.entries[i].pathId);
    }
    TEST_ASSERT_EQUAL_INT(1, countOmissionReason(plan, ListenOmissionReason::BandwidthSidesLimit));

    // At 1 MHz two sides are allowed, so SF7/8/9 is rejected only by the strict detection budget.
    ListenCandidate wideBudget[3];
    wideBudget[0] = c;
    wideBudget[0].path = listenPath(7, 1000.0f, 2440.0f, meshtastic_Config_LoRaConfig_RegionCode_LORA_24);
    for (uint8_t i = 1; i < 3; i++) {
        wideBudget[i] = wideBudget[0];
        wideBudget[i].kind = ListenCandidateKind::Explicit;
        wideBudget[i].pathId = i;
        wideBudget[i].order = i;
        wideBudget[i].path.spreadFactor = 7 + i;
    }
    plan = buildListenSet(wideBudget, 3, options);
    TEST_ASSERT_EQUAL_UINT8(2, plan.count);
    TEST_ASSERT_EQUAL_INT(1, countOmissionReason(plan, ListenOmissionReason::DetectionBudgetExceeded));

    // Explicit requests fill four slots before automatic sidebands; intended keeps its id.
    ListenCandidate priorities[4];
    priorities[0] = c;
    priorities[0].path = listenPath(9, 250.0f);
    priorities[0].kind = ListenCandidateKind::Intended;
    priorities[0].pathId = 0;
    priorities[0].order = 5;
    const uint8_t explicitSf[] = {7, 8, 10};
    const uint8_t explicitIds[] = {1, 2, 3};
    for (uint8_t i = 0; i < 3; i++) {
        priorities[i + 1] = priorities[0];
        priorities[i + 1].kind = ListenCandidateKind::Explicit;
        priorities[i + 1].pathId = explicitIds[i];
        priorities[i + 1].order = 0;
        priorities[i + 1].path.spreadFactor = explicitSf[i];
    }
    plan = buildListenSet(priorities, 4, options);
    TEST_ASSERT_EQUAL_UINT8(4, plan.count);
    for (uint8_t i = 0; i < 4; i++) {
        TEST_ASSERT_EQUAL_UINT8(7 + i, plan.entries[i].path.spreadFactor);
    }
    TEST_ASSERT_EQUAL_INT(2, findListenEntry(plan, 0));
    TEST_ASSERT_EQUAL_INT(0, countOmissionReason(plan, ListenOmissionReason::AutoSidebandsDisabled));
    TEST_ASSERT_GREATER_THAN_INT(0, countOmissionReason(plan, ListenOmissionReason::Capacity));

    // Stable logical ids when an explicit path moves the intended SF to another detector.
    ListenCandidate withSf7[2];
    withSf7[0] = priorities[0];
    withSf7[1] = priorities[0];
    withSf7[1].kind = ListenCandidateKind::Explicit;
    withSf7[1].pathId = 7;
    withSf7[1].order = 0;
    withSf7[1].path.spreadFactor = 7;
    plan = buildListenSet(withSf7, 2, options);
    TEST_ASSERT_EQUAL_INT_MESSAGE(2, findListenEntry(plan, 0), "intended SF9 is detector 2 when SF7 and SF8 are present");
    TEST_ASSERT_EQUAL_INT(0, findListenEntry(plan, 7));
    TEST_ASSERT_EQUAL_INT(1, findListenEntry(plan, 1)); // derived SF8 keeps its parent+SF id

    ListenCandidate withSf5[2];
    withSf5[0] = priorities[0];
    withSf5[1] = withSf7[1];
    withSf5[1].path.spreadFactor = 5;
    plan = buildListenSet(withSf5, 2, options);
    TEST_ASSERT_EQUAL_INT_MESSAGE(3, findListenEntry(plan, 0), "intended SF9 moves to detector 3 under SF5");
    TEST_ASSERT_EQUAL_INT(0, findListenEntry(plan, 7));
    TEST_ASSERT_EQUAL_INT(2, findListenEntry(plan, 1));

    ListenSetBuildOptions manual = options;
    manual.autoSidebands = false;
    plan = buildListenSet(&c, 1, manual);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, plan.count, "automatic sidebands off leaves only the intended path");
    TEST_ASSERT_GREATER_OR_EQUAL_INT(5, countOmissionReason(plan, ListenOmissionReason::AutoSidebandsDisabled));
}
#endif

static void configureChannelPathFixture()
{
    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    channelFile.channels_count = 3;
    for (uint8_t i = 0; i < 3; i++) {
        meshtastic_Channel &ch = channelFile.channels[i];
        ch = meshtastic_Channel_init_zero;
        ch.index = i;
        ch.has_settings = true;
        ch.role = i == 0 ? meshtastic_Channel_Role_PRIMARY : meshtastic_Channel_Role_SECONDARY;
        if (i == 0) {
            ch.settings.psk.size = 1;
            ch.settings.psk.bytes[0] = 1; // default LongFast key
        } else if (i == 1) {
            ch.settings.psk.size = 1;
            ch.settings.psk.bytes[0] = 2; // blank-named secondary with its own known key
        } else if (i == 2) {
            strncpy(ch.settings.name, "Other", sizeof(ch.settings.name) - 1);
        }
    }
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    moduleConfig.mesh_beacon.broadcast_targets[0].has_channel_index = true;
    moduleConfig.mesh_beacon.broadcast_targets[0].channel_index = 1;
    moduleConfig.mesh_beacon.broadcast_targets[0].has_preset = true;
    moduleConfig.mesh_beacon.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    channels.onConfigChanged();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
class SlotLogCapture : public Print
{
  public:
    std::string text;

    size_t write(uint8_t c) override
    {
        text.push_back((char)c);
        return 1;
    }

    size_t write(const uint8_t *buf, size_t size) override
    {
        text.append((const char *)buf, size);
        return size;
    }
};

struct SidebandFixture {
    RadioPath paths[MAX_RADIO_PATHS] = {};
    PathRef refs[MAX_RADIO_PATHS] = {};
    bool offDefault[MAX_RADIO_PATHS] = {};
    uint8_t count = 0;
};

// Builds the same table an EU/US LR2021 node with automatic sidebands would publish for a primary
// blank channel and optional explicit-name channels, using the shared sideband helpers so the test
// exercises the real membership/slot rules independently of the compile-time auto-sidebands switch.
static void configureSidebandFixture(SidebandFixture &f, meshtastic_Config_LoRaConfig_RegionCode region,
                                     meshtastic_Config_LoRaConfig_ModemPreset parentPreset, const char *secondaryName = nullptr,
                                     const char *primaryName = nullptr, uint32_t channelNum = 0, float overrideFrequency = 0)
{
    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    config = meshtastic_LocalConfig_init_zero;
    config.lora.region = region;
    config.lora.use_preset = true;
    config.lora.modem_preset = parentPreset;
    config.lora.coding_rate = 8; // verify derived sidebands keep the parent's intended coding rate
    config.lora.channel_num = channelNum;
    config.lora.override_frequency = overrideFrequency;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    channelFile.channels_count = secondaryName ? 2 : 1;
    meshtastic_Channel &primary = channelFile.channels[0];
    primary = meshtastic_Channel_init_zero;
    primary.index = 0;
    primary.has_settings = true;
    primary.role = meshtastic_Channel_Role_PRIMARY;
    primary.settings.psk.size = 1;
    primary.settings.psk.bytes[0] = 1;
    if (primaryName)
        strncpy(primary.settings.name, primaryName, sizeof(primary.settings.name) - 1);
    if (secondaryName) {
        meshtastic_Channel &secondary = channelFile.channels[1];
        secondary = meshtastic_Channel_init_zero;
        secondary.index = 1;
        secondary.has_settings = true;
        secondary.role = meshtastic_Channel_Role_SECONDARY;
        strncpy(secondary.settings.name, secondaryName, sizeof(secondary.settings.name) - 1);
        secondary.settings.psk.size = 1;
        secondary.settings.psk.bytes[0] = 2;
    }
    channels.onConfigChanged();

    RadioPathResolution homeRes;
    TEST_ASSERT_TRUE(resolveRadioPath(config.lora, "", RadioPathResolveOptions{}, true, homeRes));
    ListenCandidate c;
    c.kind = ListenCandidateKind::Intended;
    c.pathId = 0;
    c.order = 0;
    c.path = homeRes.path;
    ListenSetBuildOptions options;
    options.autoSidebands = true;
    const ListenSetPlan plan = buildListenSet(&c, 1, options);

    f.count = 0;
    f.paths[f.count++] = homeRes.path;
    for (uint8_t e = 0; e < plan.count && f.count < MAX_RADIO_PATHS; e++) {
        const ListenSetEntry &entry = plan.entries[e];
        if (entry.pathId < 1)
            continue; // path 0 is the intended path
        f.paths[f.count++] = entry.path;
    }
    TEST_ASSERT_TRUE_MESSAGE(f.count > 1, "fixture needs automatic sidebands");

    uint8_t masks[MAX_NUM_CHANNELS] = {};
    for (uint8_t ch = 0; ch < channels.getNumChannels() && ch < MAX_NUM_CHANNELS; ch++) {
        const meshtastic_Channel &chan = channels.getByIndex(ch);
        if (chan.has_settings && chan.role != meshtastic_Channel_Role_DISABLED)
            masks[ch] = 1u;
    }
    int8_t parentIds[MAX_RADIO_PATHS];
    parentIds[0] = -1;
    for (uint8_t i = 1; i < f.count; i++)
        parentIds[i] = 0;
    radioPathAssignSidebandChannels(f.paths, parentIds, f.count, masks, nullptr, channels, f.offDefault);
    TEST_ASSERT_TRUE(radioPathService.publish(f.paths, f.count));
    channels.applyPathTable(f.paths, f.count, masks, radioPathService.channelRevision());
    for (uint8_t i = 0; i < f.count; i++)
        f.refs[i] = radioPathService.refFor(i);
    radioPathService.noteReceivePlacedPaths(f.refs, f.count);
}

static uint8_t sidebandIdForSf(const SidebandFixture &f, uint8_t sf)
{
    for (uint8_t i = 1; i < f.count; i++)
        if (f.paths[i].spreadFactor == sf)
            return i;
    TEST_FAIL_MESSAGE("fixture has no sideband at that SF");
    return RADIO_PATH_INVALID_ID;
}

static meshtastic_MeshPacket makeSidebandChannelFrame(ChannelIndex encryptChannel, uint8_t wireHash, PacketId id)
{
    meshtastic_Data d = meshtastic_Data_init_zero;
    d.portnum = meshtastic_PortNum_POSITION_APP;
    static const char probe[] = "sideband-channel";
    memcpy(d.payload.bytes, probe, sizeof(probe));
    d.payload.size = sizeof(probe);
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = 0x11223344;
    p.to = NODENUM_BROADCAST;
    p.id = id;
    p.channel = wireHash;
    p.hop_limit = 1;
    p.hop_start = 2;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p.encrypted.size = (pb_size_t)pb_encode_to_bytes(p.encrypted.bytes, sizeof(p.encrypted.bytes), &meshtastic_Data_msg, &d);
    TEST_ASSERT_TRUE(p.encrypted.size > 0);
    TEST_ASSERT_GREATER_OR_EQUAL_INT16(0, channels.setActiveByIndex(encryptChannel));
    crypto->encryptPacket(p.from, p.id, p.encrypted.size, p.encrypted.bytes);
    return p;
}

void test_sidebandDerivation_namesMatchPresetAndKeepParentRf(void)
{
    SidebandFixture f;
    configureSidebandFixture(f, meshtastic_Config_LoRaConfig_RegionCode_EU_868,
                             meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    const uint8_t sf8 = sidebandIdForSf(f, 8), sf9 = sidebandIdForSf(f, 9), sf10 = sidebandIdForSf(f, 10);
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_SLOW, (int)f.paths[sf8].preset);
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, (int)f.paths[sf9].preset);
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW, (int)f.paths[sf10].preset);
    for (uint8_t i = 1; i < f.count; i++) {
        TEST_ASSERT_FLOAT_WITHIN(0.0001f, f.paths[0].frequencyMHz, f.paths[i].frequencyMHz);
        TEST_ASSERT_FLOAT_WITHIN(0.0001f, f.paths[0].bandwidthKHz, f.paths[i].bandwidthKHz);
        TEST_ASSERT_EQUAL_UINT16(f.paths[0].syncWord, f.paths[i].syncWord);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(8, f.paths[i].codingRate, "derived path keeps the parent coding rate");
        TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_RegionCode_EU_868, (int)f.paths[i].region);
    }
}

void test_sidebandNoMatchingPreset_keepsParentIdentity(void)
{
    SidebandFixture f;
    configureSidebandFixture(f, meshtastic_Config_LoRaConfig_RegionCode_EU_868,
                             meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, "MediumSlow");
    // LONG_SLOW listens on SF9/SF10/SF11/SF12; SF9 at 125 kHz has no offered EU preset.
    uint8_t sfNoPreset = sidebandIdForSf(f, 9);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 125.0f, f.paths[sfNoPreset].bandwidthKHz);
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, (int)f.paths[sfNoPreset].preset,
                                  "no offered preset at 125 kHz/SF9 leaves the parent preset in place");
    TEST_ASSERT_FALSE_MESSAGE(channels.channelOnPath(1, f.refs[sfNoPreset]),
                              "a channel named MediumSlow is not moved onto a 125 kHz/SF9 sideband");
    TEST_ASSERT_TRUE(channels.channelOnPath(1, f.refs[0]));
}

void test_sidebandEU868_movesMediumFastChannelToSf9Only(void)
{
    SidebandFixture f;
    configureSidebandFixture(f, meshtastic_Config_LoRaConfig_RegionCode_EU_868,
                             meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, "MediumFast");
    const uint8_t sf9 = sidebandIdForSf(f, 9);
    TEST_ASSERT_TRUE_MESSAGE(channels.channelOnPath(1, f.refs[sf9]), "MediumFast channel belongs to the SF9 sideband");
    TEST_ASSERT_FALSE_MESSAGE(channels.channelOnPath(1, f.refs[0]), "MediumFast channel is not on path 0");
    TEST_ASSERT_FALSE_MESSAGE(channels.channelOnPath(1, f.refs[sidebandIdForSf(f, 8)]), "one channel belongs to one SF only");
    TEST_ASSERT_FALSE_MESSAGE(channels.channelOnPath(1, f.refs[sidebandIdForSf(f, 10)]), "one channel belongs to one SF only");
    TEST_ASSERT_TRUE_MESSAGE(channels.channelOnPath(0, f.refs[0]), "blank primary stays on the intended path");
    TEST_ASSERT_FALSE_MESSAGE(channels.channelOnPath(0, f.refs[sf9]), "blank channel does not inherit a sideband");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE((uint8_t)(1u << sf9), channels.pathMaskFor(1),
                                    "MediumFast channel mask is the sideband bit only");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, channels.pathMaskFor(0), "blank channel mask stays path 0 only");
    TEST_ASSERT_FALSE_MESSAGE(f.offDefault[sf9], "EU_868 250 kHz presets share the default slot");
    TEST_ASSERT_EQUAL_UINT32(1, radioPathSlotNumber(f.paths[sf9]));
    TEST_ASSERT_EQUAL_UINT32(1, radioPathPresetDefaultSlot(f.paths[sf9].region, f.paths[sf9].preset));
}

void test_sidebandHandSetSlotJoinsAndIsMarkedOffDefaultSlot(void)
{
    SidebandFixture f;
    configureSidebandFixture(f, meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST,
                             "MediumSlow", nullptr, 48);
    const uint8_t sf10 = sidebandIdForSf(f, 10);
    TEST_ASSERT_TRUE_MESSAGE(channels.channelOnPath(1, f.refs[sf10]), "hand-set slot still joins the matching SF10 sideband");
    TEST_ASSERT_FALSE(channels.channelOnPath(1, f.refs[0]));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE((uint8_t)(1u << sf10), channels.pathMaskFor(1), "hand-set slot channel belongs only to SF10");
    TEST_ASSERT_TRUE_MESSAGE(f.offDefault[sf10], "hand-set slot off the preset default is marked");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(48, radioPathSlotNumber(f.paths[sf10]), "node slot is available");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(52, radioPathPresetDefaultSlot(f.paths[sf10].region, f.paths[sf10].preset),
                                     "preset default slot is available");
}

void test_sidebandHandSetDefaultSlotJoinsWithoutMark(void)
{
    SidebandFixture f;
    configureSidebandFixture(f, meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST,
                             "MediumSlow", nullptr, 52);
    const uint8_t sf10 = sidebandIdForSf(f, 10);
    TEST_ASSERT_TRUE_MESSAGE(channels.channelOnPath(1, f.refs[sf10]), "the preset's default slot still joins SF10");
    TEST_ASSERT_FALSE_MESSAGE(f.offDefault[sf10], "the preset's default slot set by hand is not marked");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(52, radioPathSlotNumber(f.paths[sf10]), "node slot is available");
    TEST_ASSERT_TRUE(radioPathPresetMatchesDefaultFrequency(f.paths[sf10], f.paths[sf10].preset));
}

void test_sidebandOverrideFrequencyJoinsAndIsMarked(void)
{
    SidebandFixture f;
    configureSidebandFixture(f, meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST,
                             "MediumFast", nullptr, 0, 915.0f);
    const uint8_t sf9 = sidebandIdForSf(f, 9);
    TEST_ASSERT_TRUE_MESSAGE(channels.channelOnPath(1, f.refs[sf9]), "override frequency still joins the matching SF9 sideband");
    TEST_ASSERT_FALSE(channels.channelOnPath(1, f.refs[0]));
    TEST_ASSERT_TRUE_MESSAGE(f.offDefault[sf9], "override frequency off the preset default is marked");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radioPathSlotNumber(f.paths[sf9]), "override frequency has no slot number");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(45, radioPathPresetDefaultSlot(f.paths[sf9].region, f.paths[sf9].preset),
                                     "preset default slot is available");
    TEST_ASSERT_FALSE(radioPathPresetMatchesDefaultFrequency(f.paths[sf9], f.paths[sf9].preset));
}

#if RADIO_PATHS_AUTO_SIDEBANDS
void test_sidebandRebuildMarksOffDefaultSlotAndLogsOnce(void)
{
    const LoRaRadioType savedType = radioType;
    radioType = LR2021_RADIO;
    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    config = meshtastic_LocalConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.channel_num = 48;
    config.lora.tx_enabled = true;
    channelFile.channels_count = 2;
    meshtastic_Channel &primary = channelFile.channels[0];
    primary = meshtastic_Channel_init_zero;
    primary.index = 0;
    primary.has_settings = true;
    primary.role = meshtastic_Channel_Role_PRIMARY;
    primary.settings.psk.size = 1;
    primary.settings.psk.bytes[0] = 1;
    meshtastic_Channel &secondary = channelFile.channels[1];
    secondary = meshtastic_Channel_init_zero;
    secondary.index = 1;
    secondary.has_settings = true;
    secondary.role = meshtastic_Channel_Role_SECONDARY;
    strncpy(secondary.settings.name, "MediumSlow", sizeof(secondary.settings.name) - 1);
    secondary.settings.psk.size = 1;
    secondary.settings.psk.bytes[0] = 1;
    channels.onConfigChanged();
    initRegion();

    const auto savedLogLevel = portduino_config.logoutputlevel;
    portduino_config.logoutputlevel = level_info;
    SlotLogCapture capture;
    console->setDestination(&capture);
    const bool rebuilt = radioPathService.rebuildFromSettings();
    console->setDestination(&Serial);
    portduino_config.logoutputlevel = savedLogLevel;
    radioType = savedType;

    TEST_ASSERT_TRUE(rebuilt);
    uint8_t sf10Id = RADIO_PATH_INVALID_ID;
    for (uint8_t id = 1; id < radioPathService.publishedPathCount(); id++) {
        RadioPath path;
        TEST_ASSERT_TRUE(radioPathService.resolve(radioPathService.refFor(id), path));
        if (path.spreadFactor == 10) {
            sf10Id = id;
            TEST_ASSERT_TRUE_MESSAGE(radioPathService.pathSidebandOffDefaultSlot(radioPathService.refFor(id)),
                                     "SF10 path joined off its default slot is marked");
            TEST_ASSERT_EQUAL_UINT32(48, radioPathSlotNumber(path));
        } else {
            TEST_ASSERT_FALSE(radioPathService.pathSidebandOffDefaultSlot(radioPathService.refFor(id)));
        }
    }
    TEST_ASSERT_NOT_EQUAL_MESSAGE(RADIO_PATH_INVALID_ID, sf10Id, "fixture has an SF10 sideband");
    TEST_ASSERT_TRUE(channels.channelOnPath(1, radioPathService.refFor(sf10Id)));
    TEST_ASSERT_FALSE(channels.channelOnPath(1, radioPathService.refFor(0)));
    const char *line = "Sideband channel MediumSlow is on slot 48, not its default slot 52 (SF10)";
    TEST_ASSERT_TRUE_MESSAGE(capture.text.find(line) != std::string::npos, "off-default sideband join is logged at INFO");
}
#endif

#if RADIO_PATHS_AUTO_SIDEBANDS && !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
static void
setupDefaultSidebandFixture(meshtastic_Config_LoRaConfig_RegionCode region,
                            meshtastic_Config_LoRaConfig_ModemPreset preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST,
                            uint32_t channelNum = 0)
{
    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    config = meshtastic_LocalConfig_init_zero;
    config.lora.region = region;
    owner = meshtastic_User_init_zero;
    channels.initDefaults();
    config.has_lora = true;
    config.lora.region = region;
    config.lora.use_preset = true;
    config.lora.modem_preset = preset;
    config.lora.channel_num = channelNum;
    config.lora.tx_enabled = true;
    channels.onConfigChanged();
    initRegion();
    radioType = LR2021_RADIO;
}

static bool runFreshSidebandSyncWithoutDisk()
{
    NodeDB *saved = nodeDB;
    nodeDB = nullptr;
    const bool changed = applyFreshSidebandChannelsAfterDetection();
    nodeDB = saved;
    return changed;
}

static bool applyPresetChangeAndSync(meshtastic_Config_LoRaConfig_RegionCode region,
                                     meshtastic_Config_LoRaConfig_ModemPreset preset, uint32_t channelNum = 0)
{
    config.lora.region = region;
    config.lora.use_preset = true;
    config.lora.modem_preset = preset;
    config.lora.channel_num = channelNum;
    channels.onConfigChanged();
    initRegion();
    AutoSidebandPreset presets[MAX_NUM_CHANNELS];
    const uint8_t count = radioPathService.automaticSidebandPresets(presets, MAX_NUM_CHANNELS);
    const bool changed = channels.syncDefaultSidebandChannels(presets, count);
    if (changed)
        channels.onConfigChanged();
    return changed;
}

static void test_sidebandDefaultChannels_freshStartCreatesNearestFirst(void)
{
    const LoRaRadioType savedType = radioType;
    setupDefaultSidebandFixture(meshtastic_Config_LoRaConfig_RegionCode_US);
    TEST_ASSERT_TRUE(runFreshSidebandSyncWithoutDisk());
    TEST_ASSERT_FALSE_MESSAGE(channels.takeFreshDefaultsPending(), "fresh default creation is consumed once");

    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_PRIMARY, channels.getByIndex(0).role);
    TEST_ASSERT_EQUAL_STRING("", channels.getByIndex(0).settings.name);
    TEST_ASSERT_EQUAL_UINT8(1, channels.getByIndex(0).settings.psk.size);
    TEST_ASSERT_EQUAL_UINT8(0x01, channels.getByIndex(0).settings.psk.bytes[0]);

    const char *expectedNames[] = {"MediumSlow", "MediumFast", "ShortSlow"};
    for (uint8_t slot = 1; slot <= 3; slot++) {
        const meshtastic_Channel &ch = channels.getByIndex(slot);
        TEST_ASSERT_EQUAL(meshtastic_Channel_Role_SECONDARY, ch.role);
        TEST_ASSERT_EQUAL_STRING(expectedNames[slot - 1], ch.settings.name);
        TEST_ASSERT_EQUAL_UINT8(0, ch.settings.psk.size);
        TEST_ASSERT_FALSE(ch.settings.uplink_enabled);
        TEST_ASSERT_FALSE(ch.settings.downlink_enabled);
        TEST_ASSERT_TRUE(ch.settings.has_module_settings);
        TEST_ASSERT_EQUAL_UINT32(0, ch.settings.module_settings.position_precision);
        TEST_ASSERT_FALSE(ch.settings.module_settings.is_muted);
    }
    for (uint8_t slot = 4; slot < MAX_NUM_CHANNELS; slot++)
        TEST_ASSERT_EQUAL(meshtastic_Channel_Role_DISABLED, channels.getByIndex(slot).role);

    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    const uint8_t sf10Id = 3;
    const uint8_t sf9Id = 2;
    const uint8_t sf8Id = 1;
    TEST_ASSERT_TRUE(channels.channelOnPath(1, radioPathService.refFor(sf10Id)));
    TEST_ASSERT_TRUE(channels.channelOnPath(2, radioPathService.refFor(sf9Id)));
    TEST_ASSERT_TRUE(channels.channelOnPath(3, radioPathService.refFor(sf8Id)));
    TEST_ASSERT_FALSE(channels.channelOnPath(1, radioPathService.refFor(0)));
    TEST_ASSERT_TRUE(channels.isDefaultChannel(1));
    TEST_ASSERT_TRUE(channels.isDefaultChannel(2));
    TEST_ASSERT_TRUE(channels.isDefaultChannel(3));
    TEST_ASSERT_FALSE_MESSAGE(runFreshSidebandSyncWithoutDisk(), "no ordinary-boot recreation after the fresh flag is consumed");
    radioType = savedType;
}

static void test_sidebandDefaultChannels_customPrimaryLicensedAndWideGetNone(void)
{
    const LoRaRadioType savedType = radioType;

    setupDefaultSidebandFixture(meshtastic_Config_LoRaConfig_RegionCode_US);
    meshtastic_Channel primary = channels.getByIndex(0);
    strncpy(primary.settings.name, "Home", sizeof(primary.settings.name) - 1);
    channels.setChannel(primary);
    channels.onConfigChanged();
    TEST_ASSERT_FALSE(runFreshSidebandSyncWithoutDisk());
    for (uint8_t slot = 1; slot < MAX_NUM_CHANNELS; slot++)
        TEST_ASSERT_EQUAL(meshtastic_Channel_Role_DISABLED, channels.getByIndex(slot).role);

    // Named after the preset by hand, so it is the user's own channel and not the default one.
    setupDefaultSidebandFixture(meshtastic_Config_LoRaConfig_RegionCode_US);
    primary = channels.getByIndex(0);
    strncpy(primary.settings.name, "LongFast", sizeof(primary.settings.name) - 1);
    channels.setChannel(primary);
    channels.onConfigChanged();
    TEST_ASSERT_FALSE(runFreshSidebandSyncWithoutDisk());

    setupDefaultSidebandFixture(meshtastic_Config_LoRaConfig_RegionCode_US);
    primary = channels.getByIndex(0);
    primary.settings.psk.size = 16;
    memset(primary.settings.psk.bytes, 0x42, 16);
    channels.setChannel(primary);
    channels.onConfigChanged();
    TEST_ASSERT_FALSE(runFreshSidebandSyncWithoutDisk());
    for (uint8_t slot = 1; slot < MAX_NUM_CHANNELS; slot++)
        TEST_ASSERT_EQUAL(meshtastic_Channel_Role_DISABLED, channels.getByIndex(slot).role);

    setupDefaultSidebandFixture(meshtastic_Config_LoRaConfig_RegionCode_US);
    owner.is_licensed = true;
    TEST_ASSERT_FALSE(runFreshSidebandSyncWithoutDisk());
    for (uint8_t slot = 1; slot < MAX_NUM_CHANNELS; slot++)
        TEST_ASSERT_EQUAL(meshtastic_Channel_Role_DISABLED, channels.getByIndex(slot).role);
    owner.is_licensed = false;

    setupDefaultSidebandFixture(meshtastic_Config_LoRaConfig_RegionCode_LORA_24);
    TEST_ASSERT_FALSE(runFreshSidebandSyncWithoutDisk());
    for (uint8_t slot = 1; slot < MAX_NUM_CHANNELS; slot++)
        TEST_ASSERT_EQUAL(meshtastic_Channel_Role_DISABLED, channels.getByIndex(slot).role);
    radioType = savedType;
}

static void test_sidebandDefaultChannels_deletedStaysUntilSettingsChange(void)
{
    const LoRaRadioType savedType = radioType;
    setupDefaultSidebandFixture(meshtastic_Config_LoRaConfig_RegionCode_US);
    TEST_ASSERT_TRUE(runFreshSidebandSyncWithoutDisk());

    meshtastic_Channel deleted = channels.getByIndex(2);
    deleted.role = meshtastic_Channel_Role_DISABLED;
    channels.setChannel(deleted);
    channels.onConfigChanged();
    TEST_ASSERT_FALSE(runFreshSidebandSyncWithoutDisk());
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Channel_Role_DISABLED, channels.getByIndex(2).role,
                              "deleted side channel stays deleted");

    TEST_ASSERT_TRUE_MESSAGE(applyPresetChangeAndSync(meshtastic_Config_LoRaConfig_RegionCode_US,
                                                      meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST),
                             "a preset change adds missing side channel");
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Channel_Role_SECONDARY, channels.getByIndex(2).role,
                              "the settings change fills a side channel again");
    TEST_ASSERT_EQUAL_STRING("ShortFast", channels.getByIndex(2).settings.name);
    TEST_ASSERT_EQUAL_UINT8(0, channels.getByIndex(2).settings.psk.size);
    radioType = savedType;
}

static void test_sidebandDefaultChannels_presetChangeRenamesAndRemoves(void)
{
    const LoRaRadioType savedType = radioType;
    setupDefaultSidebandFixture(meshtastic_Config_LoRaConfig_RegionCode_US);
    TEST_ASSERT_TRUE(runFreshSidebandSyncWithoutDisk());

    TEST_ASSERT_TRUE(applyPresetChangeAndSync(meshtastic_Config_LoRaConfig_RegionCode_US,
                                              meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST));
    TEST_ASSERT_EQUAL_STRING("MediumSlow", channels.getByIndex(1).settings.name);
    TEST_ASSERT_EQUAL_STRING_MESSAGE("ShortFast", channels.getByIndex(2).settings.name,
                                     "obsolete firmware channel renamed to the missing new side preset");
    TEST_ASSERT_EQUAL_STRING("ShortSlow", channels.getByIndex(3).settings.name);

    TEST_ASSERT_TRUE(applyPresetChangeAndSync(meshtastic_Config_LoRaConfig_RegionCode_EU_868,
                                              meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW));
    TEST_ASSERT_EQUAL_STRING_MESSAGE("LongMod", channels.getByIndex(1).settings.name,
                                     "firmware channel renamed to the only matching EU LongSlow sideband preset");
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Channel_Role_DISABLED, channels.getByIndex(2).role, "surplus firmware channel removed");
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Channel_Role_DISABLED, channels.getByIndex(3).role, "surplus firmware channel removed");
    radioType = savedType;
}

// The same fields as a channel the firmware makes, but made by the user, or made by the firmware and then edited.
static void test_sidebandDefaultChannels_lookalikeAndEditedChannelsAreTheUsers(void)
{
    const LoRaRadioType savedType = radioType;
    setupDefaultSidebandFixture(meshtastic_Config_LoRaConfig_RegionCode_US);
    TEST_ASSERT_TRUE(runFreshSidebandSyncWithoutDisk());
    meshtastic_Channel own = channels.getByIndex(1);
    own.index = 5;
    own.settings.id = 0;
    strncpy(own.settings.name, "LongSlow", sizeof(own.settings.name) - 1);
    channels.setChannel(own);

    const meshtastic_Channel untouched = channels.getByIndex(1);
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0, channels.claimedByUser(untouched).settings.id, "sending it back unchanged claims nothing");
    meshtastic_Channel renamed = channels.getByIndex(2);
    strncpy(renamed.settings.name, "LongMod", sizeof(renamed.settings.name) - 1);
    channels.setChannel(channels.claimedByUser(renamed));
    channels.onConfigChanged();

    (void)applyPresetChangeAndSync(meshtastic_Config_LoRaConfig_RegionCode_US,
                                   meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST);
    TEST_ASSERT_EQUAL_STRING_MESSAGE("LongSlow", channels.getByIndex(5).settings.name, "the user's channel must stay");
    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_SECONDARY, channels.getByIndex(5).role);
    TEST_ASSERT_EQUAL_STRING_MESSAGE("LongMod", channels.getByIndex(2).settings.name, "an edited channel is the user's");
    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_SECONDARY, channels.getByIndex(2).role);
    radioType = savedType;
}

static void test_sidebandDefaultChannels_userModifiedAndExistingNamesUntouched(void)
{
    const LoRaRadioType savedType = radioType;
    setupDefaultSidebandFixture(meshtastic_Config_LoRaConfig_RegionCode_US);
    TEST_ASSERT_TRUE(runFreshSidebandSyncWithoutDisk());

    meshtastic_Channel muted = channels.getByIndex(3);
    muted.settings.module_settings.is_muted = true;
    channels.setChannel(muted);
    meshtastic_Channel userShortFast = meshtastic_Channel_init_zero;
    userShortFast.index = 5;
    userShortFast.has_settings = true;
    userShortFast.role = meshtastic_Channel_Role_SECONDARY;
    userShortFast.settings.psk.size = 1;
    userShortFast.settings.psk.bytes[0] = 2;
    strncpy(userShortFast.settings.name, "ShortFast", sizeof(userShortFast.settings.name) - 1);
    channels.setChannel(userShortFast);
    channels.onConfigChanged();

    TEST_ASSERT_TRUE(applyPresetChangeAndSync(meshtastic_Config_LoRaConfig_RegionCode_US,
                                              meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST));
    TEST_ASSERT_TRUE_MESSAGE(channels.getByIndex(3).settings.module_settings.is_muted, "user-modified channel stays untouched");
    TEST_ASSERT_EQUAL_STRING("ShortSlow", channels.getByIndex(3).settings.name);
    TEST_ASSERT_EQUAL_STRING_MESSAGE("ShortFast", channels.getByIndex(5).settings.name, "existing user name stays untouched");
    TEST_ASSERT_EQUAL_UINT8(2, channels.getByIndex(5).settings.psk.bytes[0]);
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Channel_Role_DISABLED, channels.getByIndex(2).role,
                              "obsolete firmware slot removed when the user already supplies the name");
    radioType = savedType;
}

static void test_sidebandDefaultChannels_isDefaultUnderKeyInheritance(void)
{
    const LoRaRadioType savedType = radioType;
    setupDefaultSidebandFixture(meshtastic_Config_LoRaConfig_RegionCode_US);
    TEST_ASSERT_TRUE(runFreshSidebandSyncWithoutDisk());
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_TRUE(channels.isDefaultChannel(1));
    TEST_ASSERT_TRUE(channels.isDefaultChannel(2));
    TEST_ASSERT_TRUE(channels.isDefaultChannel(3));

    meshtastic_Channel primary = channels.getByIndex(0);
    primary.settings.psk.size = 16;
    memset(primary.settings.psk.bytes, 0x5A, 16);
    channels.setChannel(primary);
    channels.onConfigChanged();
    TEST_ASSERT_EQUAL_UINT8(16, channels.getKey(1).length);
    TEST_ASSERT_EQUAL_UINT8(0x5A, channels.getKey(1).bytes[0]);
    TEST_ASSERT_FALSE_MESSAGE(channels.isDefaultChannel(1), "private primary inherited key is not default");
    TEST_ASSERT_FALSE(channels.isDefaultChannel(2));
    TEST_ASSERT_FALSE(channels.isDefaultChannel(3));
    TEST_ASSERT_FALSE(channels.isDefaultChannel(0));

    primary.settings.psk.size = 0;
    memset(primary.settings.psk.bytes, 0, sizeof(primary.settings.psk.bytes));
    channels.setChannel(primary);
    channels.onConfigChanged();
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, channels.getKey(1).length, "side channel inherits an unencrypted primary");
    TEST_ASSERT_FALSE_MESSAGE(channels.isDefaultChannel(1), "an unencrypted side channel is not the default-key channel");
    radioType = savedType;
}

static void test_sidebandDefaultChannels_privatePrimaryFollowsSlotAndPreset()
{
    const LoRaRadioType savedType = radioType;
    setupDefaultSidebandFixture(meshtastic_Config_LoRaConfig_RegionCode_US);
    TEST_ASSERT_TRUE(runFreshSidebandSyncWithoutDisk());
    meshtastic_Channel primary = channels.getByIndex(0);
    primary.settings.psk.size = 16;
    memset(primary.settings.psk.bytes, 0x42, 16);
    channels.setChannel(primary);
    channels.onConfigChanged();
    nodeDB->noteCommittedLoraSettings();

    config.lora.channel_num = 48;
    bool changed = false;
    TEST_ASSERT_TRUE(nodeDB->applyCommittedRadioConfig(&changed));
    TEST_ASSERT_FALSE_MESSAGE(changed, "slot change keeps the existing side channels unchanged");
    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_SECONDARY, channels.getByIndex(1).role);
    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_SECONDARY, channels.getByIndex(2).role);
    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_SECONDARY, channels.getByIndex(3).role);
    TEST_ASSERT_EQUAL_STRING("MediumSlow", channels.getByIndex(1).settings.name);
    TEST_ASSERT_EQUAL_STRING("MediumFast", channels.getByIndex(2).settings.name);
    TEST_ASSERT_EQUAL_STRING("ShortSlow", channels.getByIndex(3).settings.name);
    TEST_ASSERT_EQUAL_UINT8(16, channels.getKey(1).length);
    TEST_ASSERT_EQUAL_UINT8(0x42, channels.getKey(1).bytes[0]);

    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    changed = false;
    TEST_ASSERT_TRUE(nodeDB->applyCommittedRadioConfig(&changed));
    TEST_ASSERT_TRUE_MESSAGE(changed, "preset change renames firmware side channels under a private primary");
    TEST_ASSERT_EQUAL_STRING("MediumSlow", channels.getByIndex(1).settings.name);
    TEST_ASSERT_EQUAL_STRING("ShortFast", channels.getByIndex(2).settings.name);
    TEST_ASSERT_EQUAL_STRING("ShortSlow", channels.getByIndex(3).settings.name);
    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_SECONDARY, channels.getByIndex(1).role);
    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_SECONDARY, channels.getByIndex(2).role);
    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_SECONDARY, channels.getByIndex(3).role);
    TEST_ASSERT_EQUAL_UINT8(16, channels.getKey(1).length);
    TEST_ASSERT_EQUAL_UINT8(0x42, channels.getKey(3).bytes[0]);
    for (uint8_t slot = 4; slot < MAX_NUM_CHANNELS; slot++)
        TEST_ASSERT_EQUAL(meshtastic_Channel_Role_DISABLED, channels.getByIndex(slot).role);

    setupDefaultSidebandFixture(meshtastic_Config_LoRaConfig_RegionCode_US);
    TEST_ASSERT_TRUE(runFreshSidebandSyncWithoutDisk());
    primary = channels.getByIndex(0);
    strncpy(primary.settings.name, "Home", sizeof(primary.settings.name) - 1);
    channels.setChannel(primary);
    channels.onConfigChanged();
    nodeDB->noteCommittedLoraSettings();
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    changed = false;
    TEST_ASSERT_TRUE(nodeDB->applyCommittedRadioConfig(&changed));
    TEST_ASSERT_TRUE_MESSAGE(changed, "preset change renames firmware side channels under a named primary");
    TEST_ASSERT_EQUAL_STRING("Home", channels.getByIndex(0).settings.name);
    TEST_ASSERT_EQUAL_STRING("ShortFast", channels.getByIndex(2).settings.name);
    TEST_ASSERT_EQUAL_STRING("ShortSlow", channels.getByIndex(3).settings.name);
    for (uint8_t slot = 4; slot < MAX_NUM_CHANNELS; slot++)
        TEST_ASSERT_EQUAL(meshtastic_Channel_Role_DISABLED, channels.getByIndex(slot).role);
    radioType = savedType;
}
#endif

static void configureBeaconTargetOriginFixture(bool secondTarget, PathRef &targetA, PathRef &targetB)
{
    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    config = meshtastic_LocalConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    channelFile.channels_count = 1;
    meshtastic_Channel &ch = channelFile.channels[0];
    ch = meshtastic_Channel_init_zero;
    ch.index = 0;
    ch.has_settings = true;
    ch.role = meshtastic_Channel_Role_PRIMARY;
    strncpy(ch.settings.name, "shared", sizeof(ch.settings.name) - 1);
    ch.settings.psk.size = 1;
    ch.settings.psk.bytes[0] = 1;
    channels.onConfigChanged();

    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.broadcast_targets_count = secondTarget ? 2 : 1;
    moduleConfig.mesh_beacon.broadcast_targets[0].has_preset = true;
    moduleConfig.mesh_beacon.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    if (secondTarget) {
        moduleConfig.mesh_beacon.broadcast_targets[1].has_preset = true;
        moduleConfig.mesh_beacon.broadcast_targets[1].preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST;
    }
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    targetA = radioPathService.beaconPathForTarget(0);
    TEST_ASSERT_TRUE(targetA.valid());
    TEST_ASSERT_EQUAL_INT((int)RadioPathRole::BeaconTarget, (int)radioPathService.pathRole(targetA));
    TEST_ASSERT_TRUE(channels.channelOnPath(0, targetA));
    if (secondTarget) {
        targetB = radioPathService.beaconPathForTarget(1);
        TEST_ASSERT_TRUE(targetB.valid());
        TEST_ASSERT_EQUAL_INT((int)RadioPathRole::BeaconTarget, (int)radioPathService.pathRole(targetB));
        TEST_ASSERT_TRUE(channels.channelOnPath(0, targetB));
        TEST_ASSERT_FALSE(targetA == targetB);
    }
}

static meshtastic_MeshPacket *makeLocalDm(NodeNum peer, PacketId id, bool wantAck, bool pki = false)
{
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    p->from = nodeDB->getNodeNum();
    p->to = peer;
    p->id = id;
    p->channel = 0;
    p->want_ack = wantAck;
    p->hop_limit = 3;
    p->transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p->pki_encrypted = pki;
    p->decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    p->decoded.payload.size = 2;
    memcpy(p->decoded.payload.bytes, "dm", 2);
    return p;
}

void test_origin_dmOnReceivePlacedBeaconTarget(void)
{
    PathRef target, unused;
    configureBeaconTargetOriginFixture(false, target, unused);
    const PathRef refs[1] = {target};
    radioPathService.noteReceivePlacedPaths(refs, 1);
    TEST_ASSERT_FALSE(radioPathService.singlePath());
    const NodeNum peer = 0x22223333;
    nodeDB->noteRfEvidence(peer, target, 0, true);

    // Channel 0 shared by path 0 and a receive-placed SF9 target. A DM to a peer
    // heard directly there goes out on that target, with the intended path as its compatible fallback.
    meshtastic_MeshPacket *dm = makeLocalDm(peer, 0x71600001, true);
    TxIntent intent;
    intent.localOrigin = true;
    TEST_ASSERT_TRUE_MESSAGE(RadioPathHooks::selectTx(*dm, intent), "DM to peer heard on target must select the target");
    PacketContext ctx;
    TEST_ASSERT_TRUE(packetPool.readPacketContext(dm, ctx));
    TEST_ASSERT_TRUE_MESSAGE(ctx.path == target, "DM must go out on the receive-placed beacon target");
    TEST_ASSERT_TRUE_MESSAGE(ctx.fallbackPath == radioPathService.intendedPath(), "shared channel gives an intended fallback");
    TEST_ASSERT_EQUAL_UINT8(0, ctx.channelIndex);
    packetPool.release(dm);
}

void test_origin_txOnlyBeaconTargetNeverChosen(void)
{
    PathRef receiveTarget, txOnlyTarget;
    configureBeaconTargetOriginFixture(true, receiveTarget, txOnlyTarget);
    const PathRef refs[1] = {receiveTarget};
    radioPathService.noteReceivePlacedPaths(refs, 1);
    TEST_ASSERT_FALSE(radioPathService.singlePath());
    const NodeNum peer = 0x22223334;
    nodeDB->noteRfEvidence(peer, txOnlyTarget, 0, true);

    meshtastic_MeshPacket *dm = makeLocalDm(peer, 0x71600002, true);
    TxIntent intent;
    intent.localOrigin = true;
    TEST_ASSERT_TRUE(RadioPathHooks::selectTx(*dm, intent));
    PacketContext ctx;
    TEST_ASSERT_TRUE(packetPool.readPacketContext(dm, ctx));
    TEST_ASSERT_TRUE_MESSAGE(ctx.path == radioPathService.intendedPath(),
                             "a TX-only beacon target is never chosen even with direct evidence");
    packetPool.release(dm);
}

void test_origin_unprovenTargetWithoutWantAckFallsBackToIntended(void)
{
    PathRef target, unused;
    configureBeaconTargetOriginFixture(false, target, unused);
    const PathRef refs[1] = {target};
    radioPathService.noteReceivePlacedPaths(refs, 1);
    const NodeNum peer = 0x22223335;
    nodeDB->noteRfEvidence(peer, target, 0, true);

    meshtastic_MeshPacket *dm = makeLocalDm(peer, 0x71600003, false);
    TxIntent intent;
    intent.localOrigin = true;
    TEST_ASSERT_TRUE(RadioPathHooks::selectTx(*dm, intent));
    PacketContext ctx;
    TEST_ASSERT_TRUE(packetPool.readPacketContext(dm, ctx));
    TEST_ASSERT_TRUE_MESSAGE(ctx.path == radioPathService.intendedPath(),
                             "unproven side evidence without want_ack must not probe the target");
    packetPool.release(dm);
}

void test_origin_targetProbeFallbackAndSuppression(void)
{
    PathRef target, unused;
    configureBeaconTargetOriginFixture(false, target, unused);
    const PathRef refs[1] = {target};
    radioPathService.noteReceivePlacedPaths(refs, 1);
    const NodeNum peer = 0x22223336;
    nodeDB->noteRfEvidence(peer, target, 0, true);

    meshtastic_MeshPacket *probe = makeLocalDm(peer, 0x71600004, true);
    TxIntent intent;
    intent.localOrigin = true;
    TEST_ASSERT_TRUE(RadioPathHooks::selectTx(*probe, intent));
    PacketContext ctx;
    TEST_ASSERT_TRUE(packetPool.readPacketContext(probe, ctx));
    TEST_ASSERT_TRUE(ctx.path == target);
    TEST_ASSERT_TRUE(ctx.fallbackPath == radioPathService.intendedPath());
    packetPool.release(probe);

    nodeDB->notePathFailure(peer, target, Time::getMillis() + 60000);
    meshtastic_MeshPacket *suppressed = makeLocalDm(peer, 0x71600005, true);
    TEST_ASSERT_TRUE(RadioPathHooks::selectTx(*suppressed, intent));
    TEST_ASSERT_TRUE(packetPool.readPacketContext(suppressed, ctx));
    TEST_ASSERT_TRUE_MESSAGE(ctx.path == radioPathService.intendedPath(),
                             "a suppressed target is skipped in favour of the intended path");
    packetPool.release(suppressed);
}

void test_origin_pkiDmHeardOnlyOnTargetStaysThereNoFallback(void)
{
    PathRef target, unused;
    configureBeaconTargetOriginFixture(false, target, unused);
    const PathRef refs[1] = {target};
    radioPathService.noteReceivePlacedPaths(refs, 1);
    const NodeNum peer = 0x22223337;
    nodeDB->noteRfEvidence(peer, target, RADIO_PATH_CHANNEL_INVALID, true);

    meshtastic_MeshPacket *dm = makeLocalDm(peer, 0x71600006, true, true);
    TxIntent intent;
    intent.localOrigin = true;
    intent.explicitChannel = true;
    intent.channel = 0;
    TEST_ASSERT_TRUE(RadioPathHooks::selectTx(*dm, intent));
    PacketContext ctx;
    TEST_ASSERT_TRUE(packetPool.readPacketContext(dm, ctx));
    TEST_ASSERT_TRUE_MESSAGE(ctx.path == target, "PKI DM heard only on target goes out there");
    TEST_ASSERT_FALSE_MESSAGE(ctx.fallbackPath.valid(), "no intended evidence means no intended fallback");
    TEST_ASSERT_EQUAL_UINT8(0, dm->channel);
    packetPool.release(dm);
}

void test_sidebandEU868_primaryChannelNeverLeavesPath0(void)
{
    SidebandFixture f;
    configureSidebandFixture(f, meshtastic_Config_LoRaConfig_RegionCode_EU_868,
                             meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, nullptr,
                             "MediumFast"); // stale primary name from a preset change
    const uint8_t sf9 = sidebandIdForSf(f, 9);
    TEST_ASSERT_TRUE_MESSAGE(channels.channelOnPath(0, f.refs[0]), "primary channel must stay on path 0");
    TEST_ASSERT_FALSE_MESSAGE(channels.channelOnPath(0, f.refs[sf9]), "primary channel must never move to a sideband");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, channels.pathMaskFor(0), "primary channel keeps path-0-only mask");
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.channelForPath(f.refs[0], 0) == 0, "path 0 still has its lead channel");
    RadioPath side;
    TEST_ASSERT_TRUE(radioPathService.resolve(f.refs[sf9], side));
}

void test_sidebandUS_movesMediumFastChannelAndMarksOffDefaultSlot(void)
{
    SidebandFixture f;
    configureSidebandFixture(f, meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST,
                             "MediumFast");
    const uint8_t sf9 = sidebandIdForSf(f, 9);
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, (int)f.paths[sf9].preset,
                                  "SF9 carries the matching preset for naming");
    TEST_ASSERT_FALSE_MESSAGE(radioPathPresetMatchesDefaultFrequency(f.paths[sf9], f.paths[sf9].preset),
                              "US LongFast slot differs from MediumFast's default slot");
    TEST_ASSERT_TRUE_MESSAGE(channels.channelOnPath(1, f.refs[sf9]), "US MediumFast channel joins SF9");
    TEST_ASSERT_FALSE_MESSAGE(channels.channelOnPath(1, f.refs[0]), "US MediumFast channel leaves path 0");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE((uint8_t)(1u << sf9), channels.pathMaskFor(1), "US MediumFast channel mask is SF9 only");
    TEST_ASSERT_TRUE_MESSAGE(f.offDefault[sf9], "US MediumFast join is marked off its default slot");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(20, radioPathSlotNumber(f.paths[sf9]), "node slot is available");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(45, radioPathPresetDefaultSlot(f.paths[sf9].region, f.paths[sf9].preset),
                                     "preset default slot is available");
}

void test_sidebandEU868_decodesMediumFastOnlyOnItsSideband(void)
{
    SidebandFixture f;
    configureSidebandFixture(f, meshtastic_Config_LoRaConfig_RegionCode_EU_868,
                             meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, "MediumFast");
    const uint8_t sf9 = sidebandIdForSf(f, 9);
    const int16_t hash = channels.hashForPath(1, f.refs[sf9]);
    TEST_ASSERT_GREATER_OR_EQUAL_INT16_MESSAGE(0, hash, "MediumFast channel hash on its path");
    meshtastic_MeshPacket frame = makeSidebandChannelFrame(1, (uint8_t)hash, 0x71580001);

    RxContext rxSf9;
    rxSf9.path = f.refs[sf9];
    rxSf9.flags = RX_CONTEXT_VALID | RX_CONTEXT_PHYSICAL;
    meshtastic_MeshPacket decoded = frame;
    TEST_ASSERT_EQUAL_INT(DecodeState::DECODE_SUCCESS, testPerhapsDecode(&decoded, &rxSf9));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, decoded.channel, "SF9 MediumFast frame lands on the MediumFast channel");
    TEST_ASSERT_EQUAL_INT(meshtastic_PortNum_POSITION_APP, decoded.decoded.portnum);

    RxContext rxHome = rxSf9;
    rxHome.path = f.refs[0];
    meshtastic_MeshPacket wrong = frame;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(DecodeState::DECODE_SUCCESS, testPerhapsDecode(&wrong, &rxHome),
                                  "the same SF9 frame must never decode on channel 0 / path 0");
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_MeshPacket_encrypted_tag, wrong.which_payload_variant,
                              "failed decode leaves the frame opaque, not decoded as channel 0");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE((uint8_t)hash, wrong.channel, "failed decode leaves the wire hash, not channel 0");
    TEST_ASSERT_FALSE_MESSAGE(channels.decryptForHash(1, (uint8_t)hash, f.refs[0]),
                              "channel membership rejects MediumFast on path 0");
}

void test_sidebandWithNoChannel_doesNotDecodeAndRelaysOpaque(void)
{
    SidebandFixture f;
    configureSidebandFixture(f, meshtastic_Config_LoRaConfig_RegionCode_EU_868,
                             meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    const uint8_t sf9 = sidebandIdForSf(f, 9);
    // Encrypt with the only configured channel (LongFast channel 0) but listen on SF9: the sideband
    // has no member, so it must not decode it (and must not fall back to channel 0).
    const int16_t hash0 = channels.hashForPath(0, f.refs[0]);
    TEST_ASSERT_GREATER_OR_EQUAL_INT16(0, hash0);
    meshtastic_MeshPacket frame = makeSidebandChannelFrame(0, (uint8_t)hash0, 0x71580002);
    RxContext rxSf9;
    rxSf9.path = f.refs[sf9];
    rxSf9.flags = RX_CONTEXT_VALID | RX_CONTEXT_PHYSICAL;
    meshtastic_MeshPacket decoded = frame;
    TEST_ASSERT_EQUAL_INT_MESSAGE(DecodeState::DECODE_OPAQUE, testPerhapsDecode(&decoded, &rxSf9),
                                  "no-member SF9 does not decode channel traffic");
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_encrypted_tag, decoded.which_payload_variant);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(RADIO_PATH_CHANNEL_INVALID, radioPathService.channelForPath(f.refs[sf9], 0),
                                    "channelForPath must not fall back to channel 0 on a no-member sideband");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(RADIO_PATH_CHANNEL_INVALID,
                                    radioPathService.channelForPath(f.refs[sf9], RADIO_PATH_CHANNEL_INVALID),
                                    "an unset channel must not fall back to channel 0");

    // Relay the opaque frame on the arrival SF9 path, preserving its ciphertext and wire hash.
    meshtastic_MeshPacket *relay = packetPool.allocCopy(frame);
    TEST_ASSERT_NOT_NULL(relay);
    TEST_ASSERT_TRUE(radioPathService.bindRxContext(relay, rxSf9));
    TxIntent intent;
    intent.localOrigin = false;
    TEST_ASSERT_TRUE_MESSAGE(RadioPathHooks::selectTx(*relay, intent), "opaque relay binds its arrival sideband");
    PacketContext ctx;
    TEST_ASSERT_TRUE(packetPool.readPacketContext(relay, ctx));
    TEST_ASSERT_TRUE_MESSAGE(ctx.path == f.refs[sf9], "opaque relay stays on arrival SF9 path");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE((uint8_t)hash0, relay->channel, "opaque relay keeps the received wire hash");
    TEST_ASSERT_EQUAL_UINT8(RADIO_PATH_CHANNEL_INVALID, ctx.channelIndex);

    OwnerTestRadio radio;
    radio.packetTimeMs = 10;
    TEST_ASSERT_TRUE(radio.reconfigure());
    TEST_ASSERT_TRUE(RadioPathHooks::prepareTx(radio, *relay));
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, f.paths[sf9].frequencyMHz, radio.getResolvedPath().frequencyMHz);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(9, radio.getResolvedPath().spreadFactor, "relay transmits on SF9");
    RadioPathHooks::finishTx(radio, *relay, TxOutcome::Dropped);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(11, radio.getResolvedPath().spreadFactor, "finishTx restores intended SF11");
}

void test_sidebandEU868_sendsOnChannelSfAndChannel0StaysIntended(void)
{
    SidebandFixture f;
    configureSidebandFixture(f, meshtastic_Config_LoRaConfig_RegionCode_EU_868,
                             meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, "MediumFast");
    const uint8_t sf9 = sidebandIdForSf(f, 9);
    OwnerTestRadio radio;
    radio.packetTimeMs = 10;
    TEST_ASSERT_TRUE(radio.reconfigure());

    auto makeBroadcast = [](NodeNum from, PacketId id, ChannelIndex channel) {
        meshtastic_MeshPacket *p = packetPool.allocZeroed();
        TEST_ASSERT_NOT_NULL(p);
        p->from = from;
        p->to = NODENUM_BROADCAST;
        p->id = id;
        p->channel = channel;
        p->hop_limit = 3;
        p->hop_start = 3;
        p->transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
        p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        p->decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
        p->decoded.payload.size = 4;
        memcpy(p->decoded.payload.bytes, "side", 4);
        return p;
    };

    // An explicit message on the MediumFast channel goes out on SF9, never SF11.
    meshtastic_MeshPacket *medium = makeBroadcast(nodeDB->getNodeNum(), 0x71580003, 1);
    TxIntent intent;
    intent.localOrigin = true;
    intent.explicitChannel = true;
    intent.channel = 1;
    TEST_ASSERT_TRUE(RadioPathHooks::selectTx(*medium, intent));
    PacketContext ctx;
    TEST_ASSERT_TRUE(packetPool.readPacketContext(medium, ctx));
    TEST_ASSERT_TRUE_MESSAGE(ctx.path == f.refs[sf9], "channel 1 selects its SF9 sideband path");
    TEST_ASSERT_EQUAL_UINT8(1, ctx.channelIndex);
    TEST_ASSERT_TRUE(RadioPathHooks::prepareTx(radio, *medium));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(9, radio.getResolvedPath().spreadFactor, "MediumFast send uses SF9");
    RadioPathHooks::finishTx(radio, *medium, TxOutcome::Sent);
    TEST_ASSERT_EQUAL_UINT8(11, radio.getResolvedPath().spreadFactor);

    // A broadcast on channel 0 (the node's default/position/telemetry channel) stays on SF11.
    radio.targetReconfigures = 0;
    meshtastic_MeshPacket *home = makeBroadcast(nodeDB->getNodeNum(), 0x71580004, 0);
    TxIntent homeIntent;
    homeIntent.localOrigin = true;
    homeIntent.explicitChannel = false;
    homeIntent.channel = 0;
    TEST_ASSERT_TRUE(RadioPathHooks::selectTx(*home, homeIntent));
    TEST_ASSERT_TRUE(packetPool.readPacketContext(home, ctx));
    TEST_ASSERT_TRUE_MESSAGE(ctx.path == f.refs[0], "own default channel-0 broadcast stays on intended path");
    TEST_ASSERT_EQUAL_UINT8(0, ctx.channelIndex);
    TEST_ASSERT_TRUE(RadioPathHooks::prepareTx(radio, *home));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, radio.targetReconfigures, "channel 0 needs no sideband retune");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(11, radio.getResolvedPath().spreadFactor, "channel 0 uses SF11 only");
    RadioPathHooks::finishTx(radio, *home, TxOutcome::Sent);
}

void test_sidebandDecodedRelayAndReplyStayOnArrivalPath(void)
{
    SidebandFixture f;
    configureSidebandFixture(f, meshtastic_Config_LoRaConfig_RegionCode_EU_868,
                             meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, "MediumFast");
    const uint8_t sf9 = sidebandIdForSf(f, 9);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, radioPathService.channelForPath(f.refs[sf9], 1),
                                    "reply channel resolves to the MediumFast member on arrival SF9");
    RxContext rxSf9;
    rxSf9.path = f.refs[sf9];
    rxSf9.flags = RX_CONTEXT_VALID | RX_CONTEXT_PHYSICAL;

    meshtastic_MeshPacket *relay = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(relay);
    relay->from = 0x11223344;
    relay->to = NODENUM_BROADCAST;
    relay->id = 0x71580005;
    relay->channel = 1;
    relay->hop_limit = 1;
    relay->hop_start = 2;
    relay->transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    relay->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    relay->decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    relay->decoded.payload.size = 2;
    memcpy(relay->decoded.payload.bytes, "hi", 2);
    TEST_ASSERT_TRUE(radioPathService.bindRxContext(relay, rxSf9));
    TxIntent intent;
    intent.localOrigin = false;
    TEST_ASSERT_TRUE(RadioPathHooks::selectTx(*relay, intent));
    PacketContext ctx;
    TEST_ASSERT_TRUE(packetPool.readPacketContext(relay, ctx));
    TEST_ASSERT_TRUE_MESSAGE(ctx.path == f.refs[sf9], "decoded relay stays on arrival SF9");
    TEST_ASSERT_EQUAL_UINT8(1, relay->channel);
    packetPool.release(relay);

    // Reply bound to the same arrival path/channel index stays on SF9.
    meshtastic_MeshPacket *reply = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(reply);
    reply->from = nodeDB->getNodeNum();
    reply->to = 0x11223344;
    reply->id = 0x71580006;
    reply->channel = radioPathService.channelForPath(f.refs[sf9], 1);
    reply->hop_limit = 1;
    reply->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    reply->decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    TEST_ASSERT_TRUE(radioPathService.bindPacket(reply, f.refs[sf9], reply->channel));
    TEST_ASSERT_TRUE(packetPool.readPacketContext(reply, ctx));
    TEST_ASSERT_TRUE(ctx.path == f.refs[sf9]);
    TEST_ASSERT_EQUAL_UINT8(1, ctx.channelIndex);
    packetPool.release(reply);
}

/* A private channel is heard on every SF we listen on, but what we start ourselves leaves on the intended SF.
 * Answers go back where the request came from.
 * The secondary here is the sideband's own public channel: nothing private may be answered or relayed on it. */
void test_sidebandPrivateChannel_receivesOnEverySfAndSendsOnIntended(void)
{
    SidebandFixture f;
    configureSidebandFixture(f, meshtastic_Config_LoRaConfig_RegionCode_EU_868,
                             meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, "MediumFast");
    const uint8_t sf9 = sidebandIdForSf(f, 9);
    meshtastic_Channel &primary = channelFile.channels[0];

    for (const char *name : {"private", ""}) { // a blank name follows the path's preset, so its hash differs per SF
        memset(primary.settings.name, 0, sizeof(primary.settings.name));
        strncpy(primary.settings.name, name, sizeof(primary.settings.name) - 1);
        primary.settings.psk.size = 16;
        memset(primary.settings.psk.bytes, 0x42, 16);
        uint8_t masks[MAX_NUM_CHANNELS] = {1, (uint8_t)(1u << sf9)};
        channels.onConfigChanged();
        channels.applyPathTable(f.paths, f.count, masks, radioPathService.channelRevision());

        for (uint8_t id = 0; id < f.count; id++) {
            const int16_t hash = channels.receiveHashForPath(0, f.refs[id]);
            TEST_ASSERT_GREATER_OR_EQUAL_INT16_MESSAGE(0, hash, "private channel has a hash on every listened path");
            meshtastic_MeshPacket frame = makeSidebandChannelFrame(0, (uint8_t)hash, 0x71590001 + id);
            RxContext rx;
            rx.path = f.refs[id];
            rx.flags = RX_CONTEXT_VALID | RX_CONTEXT_PHYSICAL;
            TEST_ASSERT_EQUAL_INT_MESSAGE(DecodeState::DECODE_SUCCESS, testPerhapsDecode(&frame, &rx), "decodes on each SF");
            TEST_ASSERT_EQUAL_UINT8(0, frame.channel);
            TEST_ASSERT_EQUAL_INT_MESSAGE(DecodeState::DECODE_SUCCESS, testPerhapsDecode(&frame, &rx),
                                          "an already decoded packet passes again");
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, radioPathService.replyChannelFor(f.refs[id], 0),
                                            "answers keep the private channel");
        }
        TEST_ASSERT_FALSE_MESSAGE(channels.channelOnPath(0, f.refs[sf9]), "receiving gives no right to send there");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, radioPathService.replyChannelFor(f.refs[sf9], 1), "SF9's own channel answers itself");

        // SF9 has a channel of its own, but an ACK uses the private one unless the peer is known on SF9's.
        const NodeNum peer = 0x11223377;
        meshtastic_NodeInfoLite *node = nodeDB->getOrCreateMeshNode(peer);
        TEST_ASSERT_NOT_NULL(node);
        node->channel = 0;
        TEST_ASSERT_EQUAL_UINT8(0, radioPathService.ackChannelFor(f.refs[sf9], 0, peer));
        meshtastic_MeshPacket *ack = packetPool.allocZeroed();
        TEST_ASSERT_NOT_NULL(ack);
        ack->from = nodeDB->getNodeNum();
        ack->to = peer;
        ack->id = 0x71590020;
        ack->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        ack->decoded.portnum = meshtastic_PortNum_ROUTING_APP;
        TEST_ASSERT_TRUE(radioPathService.bindPacket(ack, f.refs[sf9], 0));
        TxIntent ackIntent;
        ackIntent.localOrigin = true;
        TEST_ASSERT_TRUE(RadioPathHooks::selectTx(*ack, ackIntent));
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, ack->channel, "the ACK keeps the private channel");
        packetPool.release(ack);
        node->channel = 1;
        TEST_ASSERT_EQUAL_UINT8(1, radioPathService.ackChannelFor(f.refs[sf9], 0, peer));

        // A relayed traceroute is encoded again: same SF, same key and the hash its neighbours use.
        RxContext rxSf9;
        rxSf9.path = f.refs[sf9];
        rxSf9.flags = RX_CONTEXT_VALID | RX_CONTEXT_PHYSICAL;
        for (const bool ours : {false, true}) {
            meshtastic_MeshPacket *p = packetPool.allocZeroed();
            TEST_ASSERT_NOT_NULL(p);
            p->from = ours ? nodeDB->getNodeNum() : 0x11223344;
            p->to = 0x11223355;
            p->id = 0x71590010;
            p->hop_limit = 1;
            p->hop_start = 2;
            p->transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
            p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
            p->decoded.portnum = meshtastic_PortNum_TRACEROUTE_APP;
            p->decoded.payload.size = 2;
            TEST_ASSERT_TRUE(radioPathService.bindRxContext(p, rxSf9));
            TxIntent intent;
            intent.localOrigin = false;
            TEST_ASSERT_TRUE(RadioPathHooks::selectTx(*p, intent));
            PacketContext ctx;
            TEST_ASSERT_TRUE(packetPool.readPacketContext(p, ctx));
            TEST_ASSERT_TRUE_MESSAGE(ctx.path == f.refs[sf9], "a relay stays on the SF it was heard on");
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, p->channel, "and never moves to SF9's public channel");
            TEST_ASSERT_EQUAL_INT_MESSAGE(ours ? meshtastic_Routing_Error_NO_CHANNEL : meshtastic_Routing_Error_NONE,
                                          perhapsEncode(p), "only a relay may be encoded on a receive-only path");
            if (!ours)
                TEST_ASSERT_EQUAL_UINT8((uint8_t)channels.receiveHashForPath(0, f.refs[sf9]), p->channel);
            packetPool.release(p);
        }
    }

    primary.settings.psk.size = 1; // back to a public key: path 0 only, as before
    primary.settings.psk.bytes[0] = 1;
    TEST_ASSERT_FALSE_MESSAGE(channels.channelReceivesOnPath(0, f.refs[sf9]), "a public channel stays off the sidebands");
    TEST_ASSERT_EQUAL_INT16(-1, channels.receiveHashForPath(0, f.refs[sf9]));
}

void test_sidebandNoChannelPkiDmWithoutIntendedEvidenceDoesNotRetryIntended(void)
{
    SidebandFixture f;
    configureSidebandFixture(f, meshtastic_Config_LoRaConfig_RegionCode_EU_868,
                             meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    const uint8_t sf9 = sidebandIdForSf(f, 9);
    const NodeNum peer = 0x11223345;
    nodeDB->noteRfEvidence(peer, f.refs[sf9], RADIO_PATH_CHANNEL_INVALID, true);

    auto makePkiDm = [&](PacketId id) {
        meshtastic_MeshPacket *p = packetPool.allocZeroed();
        TEST_ASSERT_NOT_NULL(p);
        p->from = nodeDB->getNodeNum();
        p->to = peer;
        p->id = id;
        p->channel = 0;
        p->want_ack = true;
        p->hop_limit = 3;
        p->transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
        p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        p->pki_encrypted = true;
        p->decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
        p->decoded.payload.size = 2;
        memcpy(p->decoded.payload.bytes, "pk", 2);
        return p;
    };

    TxIntent intent;
    intent.localOrigin = true;
    intent.explicitChannel = true; // phone user sent channel 0; PKI still uses peer evidence
    intent.channel = 0;
    meshtastic_MeshPacket *dm = makePkiDm(0x71580007);
    TEST_ASSERT_TRUE_MESSAGE(RadioPathHooks::selectTx(*dm, intent), "PKI DM works on a sideband with no channel members");
    PacketContext ctx;
    TEST_ASSERT_TRUE(packetPool.readPacketContext(dm, ctx));
    TEST_ASSERT_TRUE_MESSAGE(ctx.path == f.refs[sf9], "PKI DM selects the peer's heard sideband");
    TEST_ASSERT_FALSE_MESSAGE(ctx.fallbackPath.valid(), "no intended-path evidence means no retry on the intended path");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(RADIO_PATH_CHANNEL_INVALID, ctx.channelIndex,
                                    "sideband PKI DM must not fall back to channel 0");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, dm->channel, "PKI keeps its wire channel 0");
    packetPool.release(dm);

    // Once the peer is also heard on the intended path, the sideband probe may fall back there.
    nodeDB->noteRfEvidence(peer, f.refs[0], 0, true);
    nodeDB->noteRfEvidence(peer, f.refs[sf9], RADIO_PATH_CHANNEL_INVALID, true); // keep sideband as last heard
    dm = makePkiDm(0x71580008);
    TEST_ASSERT_TRUE(RadioPathHooks::selectTx(*dm, intent));
    TEST_ASSERT_TRUE(packetPool.readPacketContext(dm, ctx));
    TEST_ASSERT_TRUE(ctx.path == f.refs[sf9]);
    TEST_ASSERT_TRUE_MESSAGE(ctx.fallbackPath == f.refs[0], "with intended-path evidence, a sideband timeout may retry there");
    packetPool.release(dm);
}
#endif

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
void test_channels_pathMasksAndBlankNameHashCache()
{
    configureChannelPathFixture();
    const PathRef home = radioPathService.refFor(0);
    const PathRef target = radioPathService.refFor(1);
    TEST_ASSERT_TRUE(home.valid());
    TEST_ASSERT_TRUE(target.valid());
    RadioPath copied[MAX_RADIO_PATHS];
    PathRef copiedRefs[MAX_RADIO_PATHS];
    TEST_ASSERT_EQUAL_UINT8(2, radioPathService.copyPublishedPaths(copied, copiedRefs, MAX_RADIO_PATHS));
    TEST_ASSERT_TRUE(copiedRefs[0] == home);
    TEST_ASSERT_TRUE(copiedRefs[1] == target);
    TEST_ASSERT_EQUAL_UINT8(1, channels.pathMaskFor(0));
    TEST_ASSERT_EQUAL_UINT8(3, channels.pathMaskFor(1));
    TEST_ASSERT_EQUAL_UINT8(1, channels.pathMaskFor(2));
    TEST_ASSERT_EQUAL_UINT8(channels.getPrimaryIndex(), radioPathService.intendedLeadChannel());
    TEST_ASSERT_TRUE(channels.channelOnPath(2, home));
    TEST_ASSERT_TRUE(channels.channelOnPath(1, home));
    TEST_ASSERT_TRUE(channels.channelOnPath(1, target));
    TEST_ASSERT_FALSE(channels.channelOnPath(0, target));
    TEST_ASSERT_FALSE(channels.channelOnPath(2, target));

    const int16_t homeHash = channels.hashForPath(1, home);
    const int16_t targetHash = channels.hashForPath(1, target);
    TEST_ASSERT_EQUAL_INT16(channels.hashFor(1, "LongFast"), homeHash);
    TEST_ASSERT_EQUAL_INT16(channels.hashFor(1, "MediumFast"), targetHash);
    TEST_ASSERT_NOT_EQUAL_MESSAGE(homeHash, targetHash, "blank channel name must hash under the path's preset");
    TEST_ASSERT_EQUAL_INT16(-1, channels.hashForPath(0, target));
    TEST_ASSERT_EQUAL_STRING("MediumFast", channels.getNameForPath(1, target));
    TEST_ASSERT_EQUAL_STRING("Other", channels.getNameForPath(2, home));
}
#endif

static void configureBeaconDedupFixture(uint8_t channelCount)
{
    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    channelFile.channels_count = channelCount;
    for (uint8_t i = 0; i < channelCount; i++) {
        meshtastic_Channel &ch = channelFile.channels[i];
        ch = meshtastic_Channel_init_zero;
        ch.index = i;
        ch.has_settings = true;
        ch.role = i == 0 ? meshtastic_Channel_Role_PRIMARY : meshtastic_Channel_Role_SECONDARY;
        ch.settings.psk.size = 1;
        ch.settings.psk.bytes[0] = i + 1;
        if (i > 0) {
            ch.settings.name[0] = (char)('A' + i);
            ch.settings.name[1] = '\0';
        }
    }
}

void test_beaconTargetResolverReportsDistinctSkipReasons()
{
    configureBeaconDedupFixture(2);
    channels.onConfigChanged();
    const uint32_t homeSlot = 1;
    meshtastic_ModuleConfig_MeshBeaconConfig_BroadcastTarget bt =
        meshtastic_ModuleConfig_MeshBeaconConfig_BroadcastTarget_init_zero;
    BeaconTargetResolution r;

    bt.has_channel_index = true;
    bt.channel_index = 9;
    r = resolveBeaconTarget(config.lora, channels, homeSlot, &bt);
    TEST_ASSERT_EQUAL_INT((int)BeaconTargetSkip::ChannelIndexOutOfRange, (int)r.skip);

    channelFile.channels[1].role = meshtastic_Channel_Role_DISABLED;
    bt.channel_index = 1;
    r = resolveBeaconTarget(config.lora, channels, homeSlot, &bt);
    TEST_ASSERT_EQUAL_INT((int)BeaconTargetSkip::ChannelUnusable, (int)r.skip);
    channelFile.channels[1].role = meshtastic_Channel_Role_SECONDARY;

    bt.has_channel_index = false;
    bt.has_preset = true;
    bt.preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO;
    bt.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868; // EU_868 does not offer SHORT_TURBO
    r = resolveBeaconTarget(config.lora, channels, homeSlot, &bt);
    TEST_ASSERT_EQUAL_INT((int)BeaconTargetSkip::PresetInvalidForRegion, (int)r.skip);

    bt.preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    bt.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    bt.has_frequency_slot = true;
    bt.frequency_slot = 9999; // past US slot count
    r = resolveBeaconTarget(config.lora, channels, homeSlot, &bt);
    TEST_ASSERT_EQUAL_INT((int)BeaconTargetSkip::FrequencySlotOutOfRegion, (int)r.skip);

    bt.has_frequency_slot = false;
    r = resolveBeaconTarget(config.lora, channels, homeSlot, &bt);
    TEST_ASSERT_EQUAL_INT((int)BeaconTargetSkip::None, (int)r.skip);
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, (int)r.target.preset);
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_RegionCode_US, (int)r.target.region);
    TEST_ASSERT_EQUAL_UINT8(channels.getPrimaryIndex(), r.target.channelIndex);
    TEST_ASSERT_EQUAL_STRING("MediumFast", r.target.channelName); // blank primary -> target preset display name
    TEST_ASSERT_TRUE(r.target.slot >= 1);
    TEST_ASSERT_FALSE(r.target.homeRadio);
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
// EU_866 allows a client 2.5%, EU_868 10%. A beacon that only visits EU_866 must not hold the node's own traffic to 2.5%.
void test_activeDutyCycle_ignoresBeaconOnlyRegion()
{
    configureBeaconDedupFixture(1);
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    auto &bt = moduleConfig.mesh_beacon.broadcast_targets[0];
    bt.has_preset = true;
    bt.preset = meshtastic_Config_LoRaConfig_ModemPreset_LITE_FAST;
    bt.region = meshtastic_Config_LoRaConfig_RegionCode_EU_866;
    initRegion();
    channels.onConfigChanged();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());

    RadioPath target;
    TEST_ASSERT_TRUE(radioPathService.resolve(radioPathService.beaconPathForTarget(0), target));
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_EU_866, target.region);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 10.0f, getEffectiveDutyCycle());
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, 2.5f, getEffectiveDutyCycle(&target), "the beacon itself keeps its region's limit");
}

void test_rebuild_dedupsBeaconPhyAcrossChannelsAndHome()
{
    configureBeaconDedupFixture(3);
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.broadcast_targets_count = 2;
    for (uint8_t i = 0; i < 2; i++) {
        auto &bt = moduleConfig.mesh_beacon.broadcast_targets[i];
        bt.has_channel_index = true;
        bt.channel_index = i + 1;
        bt.has_preset = true;
        bt.preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
        bt.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
        bt.has_frequency_slot = true;
        bt.frequency_slot = 1;
    }
    channels.onConfigChanged();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(2, radioPathService.publishedPathCount(), "identical PHYs must merge into one path");

    const PathRef home = radioPathService.refFor(0);
    const PathRef target = radioPathService.refFor(1);
    TEST_ASSERT_TRUE(target.valid());
    TEST_ASSERT_TRUE(radioPathService.beaconPathForTarget(0) == target);
    TEST_ASSERT_TRUE(radioPathService.beaconPathForTarget(1) == target);
    TEST_ASSERT_TRUE(channels.channelOnPath(1, target));
    TEST_ASSERT_TRUE(channels.channelOnPath(2, target));
    TEST_ASSERT_TRUE(channels.channelOnPath(2, home));

    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    auto &bt = moduleConfig.mesh_beacon.broadcast_targets[0];
    bt.has_preset = false;
    bt.has_frequency_slot = false;
    channels.onConfigChanged();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, radioPathService.publishedPathCount(), "target matching the home PHY reuses path 0");
    TEST_ASSERT_TRUE(radioPathService.beaconPathForTarget(0) == radioPathService.refFor(0));
    TEST_ASSERT_TRUE(channels.channelOnPath(1, radioPathService.refFor(0)));
}

void test_beaconPathsChangedTracksOnlyTargetFields()
{
    configureBeaconDedupFixture(2);
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    auto &bt = moduleConfig.mesh_beacon.broadcast_targets[0];
    bt.has_channel_index = true;
    bt.channel_index = 1;
    channels.onConfigChanged();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_FALSE(radioPathService.beaconPathsChanged());

    moduleConfig.mesh_beacon.broadcast_interval_secs = 7200;
    moduleConfig.mesh_beacon.broadcast_message[0] = 'x';
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.beaconPathsChanged(), "non-path beacon fields do not dirty the registry");

    bt.has_preset = true;
    bt.preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    TEST_ASSERT_TRUE(radioPathService.beaconPathsChanged());
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_FALSE(radioPathService.beaconPathsChanged());

    bt.has_frequency_slot = true;
    bt.frequency_slot = 2;
    TEST_ASSERT_TRUE(radioPathService.beaconPathsChanged());
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_FALSE(radioPathService.beaconPathsChanged());

    moduleConfig.has_mesh_beacon = false;
    TEST_ASSERT_TRUE(radioPathService.beaconPathsChanged());
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_FALSE(radioPathService.beaconPathsChanged());
}

void test_unknownPhysicalCaptureSidecarAndClone()
{
    radioPathService.reset();
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    RxContext rx;
    rx.airtimeMs = 123;
    rx.radio = 0;
    rx.detector = 1;
    rx.flags = RX_CONTEXT_PHYSICAL;
    TEST_ASSERT_FALSE(radioPathService.hasUnknownRxCapture(p));
    TEST_ASSERT_TRUE(radioPathService.bindUnknownRxCapture(p, rx));
    TEST_ASSERT_TRUE(radioPathService.hasUnknownRxCapture(p));
    TEST_ASSERT_FALSE(rxContextIsValid(radioPathService.rxContextFor(p)));
    TEST_ASSERT_FALSE(radioPathService.validateRxContext(rx));
    TEST_ASSERT_FALSE(radioPathService.markRxAuthenticated(p));
    TEST_ASSERT_FALSE(radioPathService.bindUnknownRxCapture(p, RxContext{}));
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.hasUnknownRxCapture(p), "a synthetic context must not rewrite unknown capture");

    meshtastic_MeshPacket *copy = packetPool.allocRadioCopy(*p);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_TRUE(radioPathService.hasUnknownRxCapture(copy));
    TEST_ASSERT_FALSE(radioPathService.isPinned());
    packetPool.release(p);
    packetPool.release(copy);
}
#endif

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
void test_rxContext_captureValidationDetectorMappingAndRelease()
{
    configureChannelPathFixture();
    const PathRef home = radioPathService.refFor(0);
    const PathRef target = radioPathService.refFor(1);
    RxContext rx;
    rx.path = home;
    rx.radio = 0;
    rx.detector = 0;
    rx.flags = RX_CONTEXT_VALID;
    TEST_ASSERT_TRUE(radioPathService.validateRxContext(rx));

    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_TRUE(radioPathService.bindRxContext(p, rx));
    TEST_ASSERT_TRUE(radioPathService.isPinned());
    const RxContext bound = radioPathService.rxContextFor(p);
    TEST_ASSERT_TRUE(rxContextIsValid(bound));
    TEST_ASSERT_TRUE(bound.path == home);
    TEST_ASSERT_TRUE(radioPathService.markRxAuthenticated(p));
    TEST_ASSERT_TRUE(radioPathService.rxContextFor(p).flags & RX_CONTEXT_AUTHENTICATED);

    meshtastic_MeshPacket *copy = packetPool.allocRadioCopy(*p);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_TRUE(radioPathService.rxContextFor(copy).path == home);
    packetPool.release(p);
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.isPinned(), "radio clone must retain the captured path");
    packetPool.release(copy);
    TEST_ASSERT_FALSE(radioPathService.isPinned());

    RadioPath paths[MAX_RADIO_PATHS];
    PathRef refs[MAX_RADIO_PATHS];
    const uint8_t count = radioPathService.copyPublishedPaths(paths, refs, MAX_RADIO_PATHS);
    TEST_ASSERT_TRUE(radioPathService.publish(paths, count));
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.validateRxContext(rx), "capture from a retired generation must be rejected");
    meshtastic_MeshPacket *stale = packetPool.allocZeroed();
    TEST_ASSERT_FALSE(radioPathService.bindRxContext(stale, rx));
    packetPool.release(stale);

    PathRef detectors[4] = {home, target, PathRef{}, PathRef{}};
    RxContext out;
    TEST_ASSERT_TRUE(lr2021RxContextForDetector(0x01, detectors, 2, 0, out));
    TEST_ASSERT_EQUAL_UINT8(0, out.detector);
    TEST_ASSERT_TRUE(out.path == home);
    TEST_ASSERT_TRUE(lr2021RxContextForDetector(0x02, detectors, 2, 0, out));
    TEST_ASSERT_EQUAL_UINT8(1, out.detector);
    TEST_ASSERT_TRUE(out.path == target);
    TEST_ASSERT_FALSE(lr2021RxContextForDetector(0x00, detectors, 2, 0, out));
    TEST_ASSERT_FALSE(lr2021RxContextForDetector(0x03, detectors, 2, 0, out));
    TEST_ASSERT_FALSE(lr2021RxContextForDetector(0x0c, detectors, 2, 0, out));
    TEST_ASSERT_FALSE(lr2021RxContextForDetector(0x04, detectors, 2, 0, out));
    PathRef missing[2] = {home, PathRef{}};
    TEST_ASSERT_FALSE(lr2021RxContextForDetector(0x02, missing, 2, 0, out));
}
#endif

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
// A privacy check on a bound packet has to look at the channel it will go out on, not at where the peer was last heard.
void test_effectiveChannel_boundPacketKeepsItsChannel()
{
    configureChannelPathFixture();
    myNodeInfo.my_node_num = 0x0A0A0A0A;
    const NodeNum peer = 0x0B0B0B0B;
    const PathRef home = radioPathService.refFor(0), side = radioPathService.refFor(1);
    const PathRef placed[2] = {home, side};
    radioPathService.noteReceivePlacedPaths(placed, 2);
    TEST_ASSERT_FALSE(radioPathService.singlePath());
    uint8_t sideChannel = 1;
    while (sideChannel < channels.getNumChannels() && !channels.channelOnPath(sideChannel, side))
        sideChannel++;
    TEST_ASSERT_LESS_THAN_UINT8(channels.getNumChannels(), sideChannel);
    nodeDB->noteRfEvidence(peer, side, sideChannel, true);

    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    p->from = myNodeInfo.my_node_num;
    p->to = peer;
    p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p->decoded.portnum = meshtastic_PortNum_WAYPOINT_APP;
    const ChannelIndex unbound = getEffectiveChannelIndex(p);
    TEST_ASSERT_TRUE(radioPathService.bindPacket(p, home, 0));
    const ChannelIndex bound = getEffectiveChannelIndex(p);
    packetPool.release(p);
    nodeDB->eraseRfEvidence(peer);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(sideChannel, unbound, "with no channel given, it is where the peer was last heard");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, bound, "once bound, channel 0 is channel 0");
}

void test_sendLocal_packetFromThirdNodeKeepsChannelAndIntendedPath()
{
    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    config = meshtastic_LocalConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    channelFile.channels_count = 2;
    meshtastic_Channel &primary = channelFile.channels[0];
    primary = meshtastic_Channel_init_zero;
    primary.index = 0;
    primary.has_settings = true;
    primary.role = meshtastic_Channel_Role_PRIMARY;
    strncpy(primary.settings.name, "Home", sizeof(primary.settings.name) - 1);
    primary.settings.psk.size = 16;
    memset(primary.settings.psk.bytes, 0x80, primary.settings.psk.size);
    primary.settings.has_module_settings = true;
    meshtastic_Channel &side = channelFile.channels[1];
    side = meshtastic_Channel_init_zero;
    side.index = 1;
    side.has_settings = true;
    side.role = meshtastic_Channel_Role_SECONDARY;
    strncpy(side.settings.name, "MediumSlow", sizeof(side.settings.name) - 1);
    side.settings.psk.size = 1;
    side.settings.psk.bytes[0] = 1;
    side.settings.has_module_settings = true;
    channels.onConfigChanged();

    RadioPath paths[2] = {};
    paths[0].region = meshtastic_Config_LoRaConfig_RegionCode_US;
    paths[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    paths[0].usePreset = true;
    paths[0].frequencyMHz = 915.0f;
    paths[0].bandwidthKHz = 250.0f;
    paths[0].spreadFactor = 11;
    paths[0].codingRate = 5;
    paths[0].slot = 1;
    paths[0].preambleLength = 16;
    paths[0].syncWord = RADIO_PATH_SYNC_WORD;
    paths[0].flags = RADIO_PATH_FLAG_EXPLICIT_HEADER | RADIO_PATH_FLAG_CRC;
    paths[1] = paths[0];
    paths[1].preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW;
    paths[1].spreadFactor = 10;
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 2));
    uint8_t masks[MAX_NUM_CHANNELS] = {};
    masks[0] = 1u;
    masks[1] = 2u;
    channels.applyPathTable(paths, 2, masks, radioPathService.channelRevision());
    const PathRef home = radioPathService.refFor(0);
    const PathRef sideRef = radioPathService.refFor(1);
    const PathRef placed[2] = {home, sideRef};
    radioPathService.noteReceivePlacedPaths(placed, 2);
    TEST_ASSERT_FALSE(radioPathService.singlePath());
    TEST_ASSERT_TRUE(channels.channelOnPath(0, home));
    TEST_ASSERT_FALSE(channels.channelOnPath(0, sideRef));
    TEST_ASSERT_TRUE(channels.channelOnPath(1, sideRef));

    const NodeNum local = nodeDB->getNodeNum();
    const NodeNum peer = local ^ 0x22223333;
    const NodeNum third = local ^ 0x33334444;
    nodeDB->noteRfEvidence(peer, sideRef, 1, true);
    nodeDB->notePathAck(peer, sideRef);
    uint8_t lastPath = RADIO_PATH_INVALID_ID;
    uint8_t lastChannel = RADIO_PATH_CHANNEL_INVALID;
    TEST_ASSERT_TRUE(nodeDB->getLastHeardPair(peer, lastPath, lastChannel));
    TEST_ASSERT_EQUAL_UINT8(1, lastPath);
    TEST_ASSERT_EQUAL_UINT8(1, lastChannel);

    SendLocalCaptureRouter capture;
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    p->from = third;
    p->to = peer;
    p->id = 0x71590001;
    p->channel = 0;
    p->want_ack = false;
    p->hop_limit = 3;
    p->hop_start = 3;
    p->transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p->decoded.portnum = meshtastic_PortNum_STORE_FORWARD_APP;
    p->decoded.payload.size = 1;
    p->decoded.payload.bytes[0] = 0;
    TEST_ASSERT_EQUAL(ERRNO_OK, capture.sendLocal(p, RX_SRC_LOCAL));

    TEST_ASSERT_EQUAL_UINT32(1, capture.sentPackets.size());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, capture.sentPackets[0].channel, "a packet from another node keeps channel 0");
    TEST_ASSERT_TRUE_MESSAGE(capture.sentPaths[0] == home, "it stays on the intended path, not the peer's side path");
    TEST_ASSERT_EQUAL_UINT8(0, capture.sentChannels[0]);
}

void test_ownerWireHashOverrideReachesEncodedHeader()
{
    configureChannelPathFixture();
    const PathRef target = radioPathService.refFor(1);
    const char *mediumFast =
        DisplayFormatters::getModemPresetDisplayName(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, false, true);
    const int16_t targetHash = channels.hashFor(1, mediumFast);
    TEST_ASSERT_GREATER_OR_EQUAL_INT16(0, targetHash);

    const NodeNum savedNodeNum = myNodeInfo.my_node_num;
    myNodeInfo.my_node_num = 0xAAAA0001;
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    p->from = myNodeInfo.my_node_num;
    p->to = NODENUM_BROADCAST;
    p->id = 0x71000004;
    p->channel = 1; // target path's channel index; the bound wire-hash override then replaces it during encode
    p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p->decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    p->decoded.payload.size = 8;
    for (size_t i = 0; i < 8; i++)
        p->decoded.payload.bytes[i] = (uint8_t)i;
    TEST_ASSERT_TRUE(radioPathService.bindPacket(p, target, 1, targetHash));
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, perhapsEncode(p));
    TEST_ASSERT_EQUAL_HEX16((uint16_t)targetHash, p->channel);

    OwnerTestRadio radio;
    TEST_ASSERT_EQUAL_UINT8_MESSAGE((uint8_t)targetHash, radio.encodeHeaderChannel(p),
                                    "the wire header must carry the bound target hash, not the committed channel hash");
    TEST_ASSERT_NOT_EQUAL_MESSAGE((uint8_t)channels.getHash(0), (uint8_t)targetHash, "fixture needs a distinct committed hash");
    packetPool.release(p);
    myNodeInfo.my_node_num = savedNodeNum;
}

void test_single_path_beacon_target_keeps_beacon_hook_owner()
{
    configureOwnerChannelFixture();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    auto &bt = moduleConfig.mesh_beacon.broadcast_targets[0];
    bt.has_preset = true;
    bt.preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    bt.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    channels.onConfigChanged();
    OwnerTestRadio radio;
    TEST_ASSERT_TRUE(radio.reconfigure());
    const RadioPath home = radio.getResolvedPath();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(2, radioPathService.publishedPathCount(), "home plus TX-only beacon target");
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.singlePath(), "one intended path plus TX-only beacon stays single-path");
    const PathRef beaconRef = radioPathService.beaconPathForTarget(0);
    TEST_ASSERT_TRUE(beaconRef.valid());
    TEST_ASSERT_EQUAL_INT((int)RadioPathRole::BeaconTarget, (int)radioPathService.pathRole(beaconRef));
    RadioPath target;
    TEST_ASSERT_TRUE(radioPathService.resolve(beaconRef, target));
    radioPathService.noteReceivePlacedPaths(&beaconRef, 1);
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.singlePath(),
                              "a beacon target placed as a receive detector leaves single-path mode");
    radioPathService.noteReceivePlacedPaths(nullptr, 0);
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.singlePath(), "a TX-only beacon target stays on the single-path fast path");

    meshtastic_MeshPacket *ordinary = packetPool.allocZeroed();
    ordinary->from = 0xAAAA0001;
    ordinary->to = NODENUM_BROADCAST;
    ordinary->id = 0x71570001;
    ordinary->channel = 0x22;
    ordinary->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    TxIntent intent;
    intent.localOrigin = true;
    intent.explicitChannel = true;
    intent.channel = ordinary->channel;
    TEST_ASSERT_FALSE_MESSAGE(RadioPathHooks::selectTx(*ordinary, intent), "ordinary packet leaves the hook inert");
    packetPool.release(ordinary);

    Time::setTestMillis(1000);
    meshtastic_MeshPacket *beacon = packetPool.allocZeroed();
    beacon->from = 0xAAAA0001;
    beacon->to = NODENUM_BROADCAST;
    beacon->id = 0x71570002;
    beacon->channel = 0x22;
    beacon->want_ack = false;
    beacon->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    TEST_ASSERT_TRUE(radioPathService.bindPacket(beacon, beaconRef, 0, -1, 1, 2000));
    TEST_ASSERT_TRUE_MESSAGE(RadioPathHooks::prepareTx(radio, *beacon), "beacon target packet still retunes under owner hook");
    TEST_ASSERT_EQUAL_INT(1, radio.targetReconfigures);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, target.frequencyMHz, radio.getResolvedPath().frequencyMHz);
    RadioPathHooks::finishTx(radio, *beacon, TxOutcome::Deferred);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, home.frequencyMHz, radio.getResolvedPath().frequencyMHz);
    TEST_ASSERT_TRUE(packetPool.owns(beacon));
    TEST_ASSERT_TRUE(RadioPathHooks::prepareTx(radio, *beacon));
    RadioPathHooks::finishTx(radio, *beacon, TxOutcome::Sent);
    TEST_ASSERT_FALSE(packetPool.owns(beacon));
    TEST_ASSERT_FALSE(radioPathService.isPinned());
    Time::useRealClock();
}

// A stored coding_rate higher than the preset CR stays on the resolved home path and survives the
// beacon-target switch and restore: applyPathSnapshot() must put cr back to the stored CR, not the
// preset's CR.
void test_beaconTargetRestoreKeepsCustomCodingRateUnderPreset()
{
    configureOwnerChannelFixture();
    config.lora.coding_rate = 8; // LONG_FAST preset CR is 5; stored CR8 wins under use_preset
    channels.onConfigChanged();

    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    auto &bt = moduleConfig.mesh_beacon.broadcast_targets[0];
    bt.has_preset = true;
    bt.preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    bt.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;

    OwnerTestRadio radio;
    TEST_ASSERT_TRUE(radio.reconfigure());
    const RadioPath home = radio.getResolvedPath();
    TEST_ASSERT_EQUAL_INT((int)meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, (int)home.preset);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(8, home.codingRate, "stored CR8 must override LONG_FAST preset CR5");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(8, radio.getCr(), "applyPathSnapshot must load the home path's CR8 into cr");

    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    const PathRef beaconRef = radioPathService.beaconPathForTarget(0);
    TEST_ASSERT_TRUE(beaconRef.valid());
    TEST_ASSERT_EQUAL_INT((int)RadioPathRole::BeaconTarget, (int)radioPathService.pathRole(beaconRef));
    RadioPath target;
    TEST_ASSERT_TRUE(radioPathService.resolve(beaconRef, target));
    TEST_ASSERT_EQUAL_INT((int)meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, (int)target.preset);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(8, target.codingRate, "stored CR8 carries onto the target path");

    Time::setTestMillis(1000);
    meshtastic_MeshPacket *beacon = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(beacon);
    beacon->from = 0xAAAA0001;
    beacon->to = NODENUM_BROADCAST;
    beacon->id = 0x71570003;
    beacon->channel = 0x22;
    beacon->want_ack = false;
    beacon->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    TEST_ASSERT_TRUE(radioPathService.bindPacket(beacon, beaconRef, 0, -1, 1, 2000));
    TEST_ASSERT_TRUE_MESSAGE(RadioPathHooks::prepareTx(radio, *beacon), "beacon target TX must switch to the target path");
    TEST_ASSERT_EQUAL_INT(1, radio.targetReconfigures);
    TEST_ASSERT_EQUAL_INT((int)meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, (int)radio.getResolvedPath().preset);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(8, radio.getCr(), "target path programming must keep CR8");

    RadioPathHooks::finishTx(radio, *beacon, TxOutcome::Sent);
    TEST_ASSERT_FALSE(packetPool.owns(beacon));
    TEST_ASSERT_EQUAL_INT((int)meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, (int)radio.getResolvedPath().preset);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, home.frequencyMHz, radio.getResolvedPath().frequencyMHz);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(8, radio.getResolvedPath().codingRate,
                                    "restore must reapply the stored CR8 on the home path");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(8, radio.getCr(), "restore's applyPathSnapshot must restore cr to CR8");
    TEST_ASSERT_FALSE(radioPathService.isPinned());
    Time::useRealClock();
}

void test_encrypted_relay_binds_arrival_side_detector_path()
{
    configureOwnerChannelFixture();
    OwnerTestRadio radio;
    TEST_ASSERT_TRUE(radio.reconfigure());
    const RadioPath home = radio.getResolvedPath();
    const meshtastic_Config_LoRaConfig targetCfg =
        presetLora(meshtastic_Config_LoRaConfig_RegionCode_EU_868, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW);
    const RadioPath target = ownerPathFor(targetCfg, "Home");
    RadioPath paths[2] = {home, target};
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 2));
    const PathRef targetRef = radioPathService.refFor(1);

    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    p->from = 0xBBBB0002;
    p->to = NODENUM_BROADCAST;
    p->id = 0x71560001;
    p->channel = 0x55;
    p->want_ack = false;
    p->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p->encrypted.size = 20;
    for (size_t i = 0; i < p->encrypted.size; i++)
        p->encrypted.bytes[i] = (uint8_t)(0xA0 + i);
    uint8_t saved[20];
    memcpy(saved, p->encrypted.bytes, sizeof(saved));
    RxContext rx;
    rx.path = targetRef;
    rx.flags = RX_CONTEXT_VALID;
    TEST_ASSERT_TRUE(radioPathService.bindRxContext(p, rx));
    TxIntent intent;
    intent.localOrigin = false;
    TEST_ASSERT_TRUE_MESSAGE(RadioPathHooks::selectTx(*p, intent), "encrypted relay must bind its captured arrival path");
    PacketContext ctx;
    TEST_ASSERT_TRUE(packetPool.readPacketContext(p, ctx));
    TEST_ASSERT_TRUE_MESSAGE((ctx.flags & PACKET_CONTEXT_BOUND) != 0, "relay must become TX-bound");
    TEST_ASSERT_TRUE(ctx.path == targetRef);
    TEST_ASSERT_EQUAL_HEX8_MESSAGE(0x55, p->channel, "encrypted relay keeps its wire channel hash");
    TEST_ASSERT_EQUAL_MEMORY(saved, p->encrypted.bytes, sizeof(saved));
    TEST_ASSERT_TRUE_MESSAGE(RadioPathHooks::prepareTx(radio, *p), "relay must retune the target path");
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, target.frequencyMHz, radio.getResolvedPath().frequencyMHz);
    RadioPathHooks::finishTx(radio, *p, TxOutcome::Dropped);
    TEST_ASSERT_FALSE(radioPathService.isPinned());
}

void test_single_path_hooks_are_inert()
{
    configureOwnerChannelFixture();
    OwnerTestRadio radio;
    radio.packetTimeMs = 123;
    TEST_ASSERT_TRUE(radio.reconfigure());
    const RadioPath home = radio.getResolvedPath();
    TEST_ASSERT_TRUE(radioPathService.publish(&home, 1));
    TEST_ASSERT_TRUE(radioPathService.singlePath());

    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    p->from = 0xAAAA0001;
    p->to = NODENUM_BROADCAST;
    p->id = 0x71550001;
    p->channel = 0x33;
    p->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p->encrypted.size = 16;
    for (size_t i = 0; i < p->encrypted.size; i++)
        p->encrypted.bytes[i] = (uint8_t)(0x40 + i);
    TxIntent intent;
    intent.localOrigin = true;
    intent.explicitChannel = true;
    intent.channel = p->channel;
    TEST_ASSERT_FALSE_MESSAGE(RadioPathHooks::selectTx(*p, intent), "single-path selection hook must be inert");
    PacketContext ctx;
    TEST_ASSERT_TRUE(packetPool.readPacketContext(p, ctx));
    TEST_ASSERT_FALSE_MESSAGE((ctx.flags & PACKET_CONTEXT_BOUND) != 0, "single path must leave packet sidecar unbound");
    TEST_ASSERT_EQUAL_UINT8(0x33, p->channel);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0x33, radio.encodeHeaderChannel(p), "single-path frame header is unchanged");

    meshtastic_MeshPacket *bound = packetPool.allocZeroed();
    bound->from = p->from;
    bound->to = p->to;
    bound->id = 0x71550002;
    bound->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    bound->encrypted.size = 16;
    for (size_t i = 0; i < bound->encrypted.size; i++)
        bound->encrypted.bytes[i] = (uint8_t)(0x40 + i);
    TEST_ASSERT_TRUE(radioPathService.bindPacket(bound, radioPathService.refFor(0), 0, -1, 0xff, 0));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(radio.getRetransmissionMsec(p), radio.getRetransmissionMsec(bound),
                                     "single-path retry timing must ignore the sidecar path snapshot");
    TEST_ASSERT_FALSE_MESSAGE(RadioPathHooks::pathOfPacket(*bound).valid(), "single-path packet lookup must be inert");

    RxStatus status;
    status.detectorValid = true;
    status.detector = 0;
    const RxContext rx = RadioPathHooks::captureRx(radio, status);
    TEST_ASSERT_FALSE_MESSAGE(rxContextIsValid(rx), "single-path capture must be inert");
    TEST_ASSERT_FALSE_MESSAGE((rx.flags & RX_CONTEXT_PHYSICAL) != 0, "single path must not tag legacy RX as unknown physical");
    TEST_ASSERT_TRUE_MESSAGE(RadioPathHooks::prepareTx(radio, *bound), "single-path prepare hook must be inert");

    packetPool.release(bound);
    packetPool.release(p);
}

void test_activePathsShareStrictestDutyCycleLimit()
{
    const auto savedRegion = config.lora.region;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();
    radioPathService.reset();
    RadioPath path;
    path.frequencyMHz = 869.525f;
    path.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    TEST_ASSERT_TRUE(radioPathService.publish(&path, 1));
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, 10.0f, getEffectiveDutyCycle(),
                                     "an active EU_868 path caps the shared TX window while home is US");
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 10.0f, getEffectiveDutyCycle(&path));
    radioPathService.reset();
    config.lora.region = savedRegion;
    initRegion();
}

void test_ownerTx_targetSwitchesAndCadBusyRestoreOrder()
{
    configureOwnerChannelFixture();
    OwnerTestRadio radio;
    TEST_ASSERT_TRUE(radio.reconfigure());
    const RadioPath home = radio.getResolvedPath();
    const meshtastic_Config_LoRaConfig targetCfg =
        presetLora(meshtastic_Config_LoRaConfig_RegionCode_EU_868, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW);
    const RadioPath target = ownerPathFor(targetCfg, "Home");
    RadioPath paths[2] = {home, target};
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 2));
    const PathRef targetRef = radioPathService.refFor(1);

    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    p->id = 0x71000001;
    TEST_ASSERT_TRUE(radioPathService.bindPacket(p, targetRef, 0, 0x42, 1, 0));

    TEST_ASSERT_TRUE(RadioPathHooks::prepareTx(radio, *p));
    TEST_ASSERT_EQUAL_INT(1, radio.targetReconfigures);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, target.frequencyMHz, radio.getResolvedPath().frequencyMHz);

    // CAD busy defers the packet: the home path is restored but ownership stays with the queue.
    RadioPathHooks::finishTx(radio, *p, TxOutcome::Deferred);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, home.frequencyMHz, radio.getResolvedPath().frequencyMHz);
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_RegionCode_US, radio.getResolvedPath().region);
    TEST_ASSERT_TRUE_MESSAGE(packetPool.owns(p), "a deferred packet still belongs to the TX queue");
    TEST_ASSERT_TRUE(radioPathService.isPinned());

    TEST_ASSERT_TRUE(RadioPathHooks::prepareTx(radio, *p));
    TEST_ASSERT_EQUAL_INT(2, radio.targetReconfigures);
    RadioPathHooks::finishTx(radio, *p, TxOutcome::Sent);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, home.frequencyMHz, radio.getResolvedPath().frequencyMHz);
    TEST_ASSERT_FALSE(packetPool.owns(p));
    TEST_ASSERT_FALSE(radioPathService.isPinned());
}

void test_ownerTx_staleBeaconAndInvalidTargetDrop()
{
    configureOwnerChannelFixture();
    OwnerTestRadio radio;
    TEST_ASSERT_TRUE(radio.reconfigure());
    const RadioPath home = radio.getResolvedPath();
    RadioPath both[2] = {home, home};
    TEST_ASSERT_TRUE(radioPathService.publish(both, 2));
    const PathRef homeRef = radioPathService.refFor(0);

    Time::setTestMillis(1000);
    meshtastic_MeshPacket *beacon = packetPool.allocZeroed();
    TEST_ASSERT_TRUE(radioPathService.bindPacket(beacon, homeRef, 0, -1, 0xff, 2000));
    TEST_ASSERT_TRUE(RadioPathHooks::prepareTx(radio, *beacon));
    RadioPathHooks::finishTx(radio, *beacon, TxOutcome::Deferred);
    Time::setTestMillis(2000);
    TEST_ASSERT_FALSE_MESSAGE(RadioPathHooks::prepareTx(radio, *beacon), "an expired beacon must be dropped before key-up");
    RadioPathHooks::finishTx(radio, *beacon, TxOutcome::Dropped);
    TEST_ASSERT_FALSE(packetPool.owns(beacon));
    TEST_ASSERT_FALSE(radioPathService.isPinned());
    Time::useRealClock();

    RadioPath invalid = home;
    invalid.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    RadioPath paths[2] = {home, invalid};
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 2));
    const PathRef invalidRef = radioPathService.refFor(1);
    meshtastic_MeshPacket *bad = packetPool.allocZeroed();
    bad->id = 0x71000002;
    TEST_ASSERT_TRUE(radioPathService.bindPacket(bad, invalidRef, 0, -1, 0xff, 0));
    TEST_ASSERT_FALSE_MESSAGE(RadioPathHooks::prepareTx(radio, *bad), "an invalid target must be rejected, not sent on home");
    TEST_ASSERT_FALSE(radio.isDisabled());
    RadioPathHooks::finishTx(radio, *bad, TxOutcome::Dropped);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, radio.targetReconfigures, "invalid target must not program the radio");
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_RegionCode_US, radio.getResolvedPath().region);
    TEST_ASSERT_FALSE(packetPool.owns(bad));
    TEST_ASSERT_FALSE(radioPathService.isPinned());
}

void test_ownerTx_editMidSwitchSurvivesRestore()
{
    configureOwnerChannelFixture();
    OwnerTestRadio radio;
    TEST_ASSERT_TRUE(radio.reconfigure());
    const RadioPath home = radio.getResolvedPath();
    const meshtastic_Config_LoRaConfig targetCfg =
        presetLora(meshtastic_Config_LoRaConfig_RegionCode_EU_868, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW);
    const RadioPath target = ownerPathFor(targetCfg, "Home");
    RadioPath paths[2] = {home, target};
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 2));
    const PathRef targetRef = radioPathService.refFor(1);

    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    p->id = 0x71000003;
    TEST_ASSERT_TRUE(radioPathService.bindPacket(p, targetRef));
    TEST_ASSERT_TRUE(RadioPathHooks::prepareTx(radio, *p));
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, config.lora.modem_preset);

    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW;
    RadioPathHooks::finishTx(radio, *p, TxOutcome::Sent);
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW, radio.getResolvedPath().preset,
                                  "restore must read the edited committed config, not the pre-switch snapshot");
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_RegionCode_US, radio.getResolvedPath().region);
    TEST_ASSERT_FALSE(packetPool.owns(p));
}

void test_ownerTx_failedRestoreDisablesRadio()
{
    configureOwnerChannelFixture();
    OwnerTestRadio radio;
    TEST_ASSERT_TRUE(radio.reconfigure());
    const RadioPath home = radio.getResolvedPath();
    const meshtastic_Config_LoRaConfig targetCfg =
        presetLora(meshtastic_Config_LoRaConfig_RegionCode_EU_868, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW);
    const RadioPath target = ownerPathFor(targetCfg, "Home");
    RadioPath paths[2] = {home, target};
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 2));
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_TRUE(radioPathService.bindPacket(p, radioPathService.refFor(1)));
    TEST_ASSERT_TRUE(RadioPathHooks::prepareTx(radio, *p));

    radio.failRestore = true;
    RadioPathHooks::finishTx(radio, *p, TxOutcome::Dropped);
    TEST_ASSERT_TRUE_MESSAGE(radio.isDisabled(), "a failed restore must disable the interface");
    TEST_ASSERT_FALSE(packetPool.owns(p));
    TEST_ASSERT_FALSE(radioPathService.isPinned());
}
#endif

static meshtastic_MeshPacket *makeTimingPacket(PacketId id, const PathRef *path = nullptr, bool bind = false)
{
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    p->from = 0;
    p->to = NODENUM_BROADCAST;
    p->id = id;
    p->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p->encrypted.size = 16;
    for (size_t i = 0; i < p->encrypted.size; i++)
        p->encrypted.bytes[i] = (uint8_t)(0x40 + i);
    p->rx_snr = 10.0f;
    if (bind) {
        TEST_ASSERT_NOT_NULL(path);
        TEST_ASSERT_TRUE(radioPathService.bindPacket(p, *path, 0, -1, 0xff, 0));
    }
    return p;
}

static void expectDelayForSlot(OwnerTestRadio &radio, meshtastic_MeshPacket *p, uint32_t slot)
{
    const uint8_t weightedCw = radio.getCWsize(p->rx_snr);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE((2 * 8u + (1u << weightedCw)) * slot, radio.getTxDelayMsecWeightedWorst(p->rx_snr, p),
                                     "weighted worst uses the packet's slot");

    randomSeed(1234u);
    uint32_t weighted = radio.getTxDelayMsecWeighted(p);
    randomSeed(1234u);
    uint32_t expectedWeighted = (2u * 8u * slot) + (uint32_t)random(0, (long)(1u << weightedCw)) * slot;
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(expectedWeighted, weighted, "weighted delay uses the packet's slot");

    const uint8_t localCw = map(airTime->channelUtilizationPercent(), 0, 100, 3, 8);
    randomSeed(1234u);
    uint32_t local = radio.getTxDelayMsec(p);
    randomSeed(1234u);
    uint32_t expectedLocal = (uint32_t)random(0, (long)(1u << localCw)) * slot;
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(expectedLocal, local, "local delay uses the packet's slot");
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
static void configureTxTimingPaths(OwnerTestRadio &radio, RadioPath paths[2], PathRef refs[2])
{
    paths[0] = ownerPathFor(
        presetLora(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST), "Home");
    paths[1] = ownerPathFor(
        presetLora(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST), "Side");
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 2));
    refs[0] = radioPathService.refFor(0);
    refs[1] = radioPathService.refFor(1);
    TEST_ASSERT_TRUE(refs[0].valid() && refs[1].valid());
    TEST_ASSERT_FALSE(radioPathService.singlePath());
    TEST_ASSERT_TRUE_MESSAGE(radio.reconfigureWithPath(paths[1], refs[1]), "main detector SF7 snapshot");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(9, radio.slotTimeMsecPublic(), "SF7 250 kHz slot");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(44, radio.slotTimeForPathPublic(paths[0]), "SF11 250 kHz slot");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(9, radio.slotTimeForPathPublic(paths[1]), "SF7 path slot");
}

void test_txDelays_useBoundPathSlots()
{
    configureOwnerChannelFixture();
    OwnerTestRadio radio;
    RadioPath paths[2];
    PathRef refs[2];
    configureTxTimingPaths(radio, paths, refs);

    meshtastic_MeshPacket *sf11 = makeTimingPacket(0x71000101, &refs[0], true);
    meshtastic_MeshPacket *sf7 = makeTimingPacket(0x71000102, &refs[1], true);
    TEST_ASSERT_EQUAL_UINT32(44, radio.slotTimeForPacketPublic(sf11));
    TEST_ASSERT_EQUAL_UINT32(9, radio.slotTimeForPacketPublic(sf7));
    expectDelayForSlot(radio, sf11, 44);
    expectDelayForSlot(radio, sf7, 9);

    meshtastic_MeshPacket *unbound = makeTimingPacket(0x71000103);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(radio.slotTimeMsecPublic(), radio.slotTimeForPacketPublic(unbound),
                                     "a packet without context keeps the member slotTimeMsec");
    expectDelayForSlot(radio, unbound, radio.slotTimeMsecPublic());

    packetPool.release(sf11);
    packetPool.release(sf7);
    packetPool.release(unbound);
}

void test_retransmissionFallback_usesIntendedPathOnMultiPath()
{
    configureOwnerChannelFixture();
    OwnerTestRadio radio;
    RadioPath paths[2];
    PathRef refs[2];
    configureTxTimingPaths(radio, paths, refs);
    radio.packetTimeMs = 1000;

    meshtastic_MeshPacket *intended = makeTimingPacket(0x71000201, &refs[0], true);
    meshtastic_MeshPacket *unbound = makeTimingPacket(0x71000202);
    const uint32_t retransIntended = radio.getRetransmissionMsec(intended);
    const uint32_t retransUnbound = radio.getRetransmissionMsec(unbound);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(retransIntended, retransUnbound,
                                     "a multi-path fallback uses the intended path's airtime and slot");
    const uint32_t airtime = radioPathTimeOnAirMsec(paths[0], 32 + sizeof(PacketHeader));
    const uint32_t expected = 2 * airtime + 56 * 44 + 4500;
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(expected, retransUnbound,
                                     "fallback timing matches intended path 0, not the SF7 main detector");

    packetPool.release(intended);
    packetPool.release(unbound);
}

void test_txDelay_oneReceivePathBeaconTargetUsesMemberSlot()
{
    PathRef target, unused;
    configureBeaconTargetOriginFixture(false, target, unused);
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.singlePath(), "a TX-only beacon target leaves one receive path");

    OwnerTestRadio radio;
    TEST_ASSERT_TRUE(radio.reconfigure());
    const uint32_t memberSlot = radio.slotTimeMsecPublic();
    TEST_ASSERT_EQUAL_UINT32(44, memberSlot);
    RadioPath targetPath;
    TEST_ASSERT_TRUE(radioPathService.resolve(target, targetPath));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(16, radio.slotTimeForPathPublic(targetPath), "SF9 target slot differs from home SF11");

    meshtastic_MeshPacket *p = makeTimingPacket(0x71000402, &target, true);
    MeshPacketQueue queue(4);
    TEST_ASSERT_TRUE(queue.enqueue(p));
    meshtastic_MeshPacket snapshot;
    PathRef frontPath;
    TEST_ASSERT_TRUE(queue.frontSnapshot(snapshot, &frontPath));
    TEST_ASSERT_TRUE(frontPath == target);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(memberSlot, radio.slotTimeForPathRefPublic(frontPath),
                                     "one receive path keeps the member slot for a TX-only target");
    expectDelayForSlot(radio, p, memberSlot);

    randomSeed(1234u);
    uint32_t frontDelay = radio.getTxDelayMsec(radio.slotTimeForPathRefPublic(frontPath));
    randomSeed(1234u);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE((uint32_t)random(0, 8) * memberSlot, frontDelay,
                                     "the queue-front delay matches the packet and clamp routes on one receive path");

    meshtastic_MeshPacket *popped = queue.dequeue();
    TEST_ASSERT_EQUAL_PTR(p, popped);
    packetPool.release(popped);
}

void test_txDelay_queueFrontUsesFrontBoundPath()
{
    configureOwnerChannelFixture();
    OwnerTestRadio radio;
    RadioPath paths[2];
    PathRef refs[2];
    configureTxTimingPaths(radio, paths, refs);

    meshtastic_MeshPacket *back = makeTimingPacket(0x71000301, &refs[1], true); // SF7
    back->priority = meshtastic_MeshPacket_Priority_BACKGROUND;
    meshtastic_MeshPacket *front = makeTimingPacket(0x71000302, &refs[0], true); // SF11
    front->priority = meshtastic_MeshPacket_Priority_HIGH;

    MeshPacketQueue queue(4);
    TEST_ASSERT_TRUE(queue.enqueue(back));
    TEST_ASSERT_TRUE(queue.enqueue(front));

    meshtastic_MeshPacket snapshot;
    PathRef frontPath;
    TEST_ASSERT_TRUE(queue.frontSnapshot(snapshot, &frontPath));
    TEST_ASSERT_EQUAL_UINT32(front->id, snapshot.id);
    TEST_ASSERT_TRUE_MESSAGE(frontPath == refs[0], "the queue front's bound path is reported, not the back packet's");
    const uint32_t frontSlot = radio.slotTimeForPathRefPublic(frontPath);
    TEST_ASSERT_EQUAL_UINT32(44, frontSlot);
    randomSeed(1234u);
    uint32_t delay = radio.getTxDelayMsec(frontSlot);
    randomSeed(1234u);
    TEST_ASSERT_EQUAL_UINT32((uint32_t)random(0, 8) * 44, delay);

    meshtastic_MeshPacket *popped = queue.dequeue();
    TEST_ASSERT_EQUAL_PTR(front, popped);
    packetPool.release(popped);
    TEST_ASSERT_TRUE(queue.frontSnapshot(snapshot, &frontPath));
    TEST_ASSERT_TRUE(frontPath == refs[1]);
    TEST_ASSERT_EQUAL_UINT32(9, radio.slotTimeForPathRefPublic(frontPath));
    popped = queue.dequeue();
    TEST_ASSERT_EQUAL_PTR(back, popped);
    packetPool.release(popped);
}

static void configureRankPaths(PathRef refs[3])
{
    radioPathService.reset();
    RadioPath base;
    base.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    base.preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    base.usePreset = true;
    RadioPath paths[3] = {base, base, base};
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 3));
    for (uint8_t i = 0; i < 3; i++)
        refs[i] = radioPathService.refFor(i);
    const PathRef placed[3] = {refs[0], refs[1], refs[2]};
    radioPathService.noteReceivePlacedPaths(placed, 3);
    TEST_ASSERT_FALSE(radioPathService.singlePath());
}

static meshtastic_MeshPacket *makeRankPacket(PacketId id, const PathRef *ref, meshtastic_MeshPacket_Priority pri, bool fromUs)
{
    meshtastic_MeshPacket *p = makeTimingPacket(id, ref, true);
    p->priority = pri;
    p->from = fromUs ? nodeDB->getNodeNum() : (nodeDB->getNodeNum() ^ 1);
    return p;
}

// The tie rule: equal priority orders by path rank (intended path 0 first, other paths 1), then
// mesh-before-local and arrival order. A lead local text must go ahead of a waiting side
// relay of the same priority; higher priority still wins; side-side and single-path order ignore rank.
static void test_queue_leadLocalTextPrecedesSideRelayOnEqualPriority()
{
    PathRef refs[3];
    configureRankPaths(refs);
    MeshPacketQueue q(4);
    meshtastic_MeshPacket *sideRelay = makeRankPacket(0x71002001, &refs[1], meshtastic_MeshPacket_Priority_HIGH, false);
    meshtastic_MeshPacket *leadLocal = makeRankPacket(0x71002002, &refs[0], meshtastic_MeshPacket_Priority_HIGH, true);
    TEST_ASSERT_TRUE(q.enqueue(sideRelay));
    TEST_ASSERT_TRUE(q.enqueue(leadLocal));

    meshtastic_MeshPacket *first = q.dequeue();
    meshtastic_MeshPacket *second = q.dequeue();
    const PacketId firstId = first ? first->id : 0;
    const PacketId secondId = second ? second->id : 0;
    packetPool.release(first);
    packetPool.release(second);
    TEST_ASSERT_EQUAL_HEX32_MESSAGE(0x71002002, firstId, "lead local text takes the front over equal-priority side relay");
    TEST_ASSERT_EQUAL_HEX32(0x71002001, secondId);
}

static void test_queue_higherPrioritySidePacketPrecedesLead()
{
    PathRef refs[3];
    configureRankPaths(refs);
    MeshPacketQueue q(4);
    meshtastic_MeshPacket *leadLocal = makeRankPacket(0x71002101, &refs[0], meshtastic_MeshPacket_Priority_DEFAULT, true);
    meshtastic_MeshPacket *sideRelay = makeRankPacket(0x71002102, &refs[1], meshtastic_MeshPacket_Priority_HIGH, false);
    TEST_ASSERT_TRUE(q.enqueue(leadLocal));
    TEST_ASSERT_TRUE(q.enqueue(sideRelay));

    meshtastic_MeshPacket *first = q.dequeue();
    meshtastic_MeshPacket *second = q.dequeue();
    const PacketId firstId = first ? first->id : 0;
    const PacketId secondId = second ? second->id : 0;
    packetPool.release(first);
    packetPool.release(second);
    TEST_ASSERT_EQUAL_HEX32_MESSAGE(0x71002102, firstId, "priority beats path rank");
    TEST_ASSERT_EQUAL_HEX32(0x71002101, secondId);
}

static void test_queue_twoSidePathsIgnoreRank()
{
    PathRef refs[3];
    configureRankPaths(refs);
    MeshPacketQueue q(4);
    meshtastic_MeshPacket *sideLocal = makeRankPacket(0x71002201, &refs[1], meshtastic_MeshPacket_Priority_HIGH, true);
    meshtastic_MeshPacket *sideMesh = makeRankPacket(0x71002202, &refs[2], meshtastic_MeshPacket_Priority_HIGH, false);
    TEST_ASSERT_TRUE(q.enqueue(sideLocal));
    TEST_ASSERT_TRUE(q.enqueue(sideMesh));

    meshtastic_MeshPacket *first = q.dequeue();
    meshtastic_MeshPacket *second = q.dequeue();
    const PacketId firstId = first ? first->id : 0;
    const PacketId secondId = second ? second->id : 0;
    packetPool.release(first);
    packetPool.release(second);
    TEST_ASSERT_EQUAL_HEX32_MESSAGE(0x71002202, firstId, "equal-rank side paths keep mesh-before-local");
    TEST_ASSERT_EQUAL_HEX32(0x71002201, secondId);

    meshtastic_MeshPacket *meshA = makeRankPacket(0x71002203, &refs[1], meshtastic_MeshPacket_Priority_HIGH, false);
    meshtastic_MeshPacket *meshB = makeRankPacket(0x71002204, &refs[2], meshtastic_MeshPacket_Priority_HIGH, false);
    TEST_ASSERT_TRUE(q.enqueue(meshA));
    TEST_ASSERT_TRUE(q.enqueue(meshB));
    first = q.dequeue();
    second = q.dequeue();
    const PacketId thirdId = first ? first->id : 0;
    const PacketId fourthId = second ? second->id : 0;
    packetPool.release(first);
    packetPool.release(second);
    TEST_ASSERT_EQUAL_HEX32_MESSAGE(0x71002203, thirdId, "equal-rank side mesh packets keep arrival order");
    TEST_ASSERT_EQUAL_HEX32(0x71002204, fourthId);
}

static void test_queue_pathRank_noUnknownStaleAndCachedWhileQueued()
{
    PathRef refs[3];
    configureRankPaths(refs);
    meshtastic_MeshPacket *intended = makeRankPacket(0x71002301, &refs[0], meshtastic_MeshPacket_Priority_HIGH, true);
    meshtastic_MeshPacket *side = makeRankPacket(0x71002302, &refs[1], meshtastic_MeshPacket_Priority_HIGH, true);
    meshtastic_MeshPacket *unbound = makeTimingPacket(0x71002303, nullptr, false);
    unbound->from = nodeDB->getNodeNum();
    TEST_ASSERT_EQUAL_UINT8(0, radioPathService.packetPathRank(*intended));
    TEST_ASSERT_EQUAL_UINT8(1, radioPathService.packetPathRank(*side));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, radioPathService.packetPathRank(*unbound), "no path has the default rank");

    // Enqueue while live intended: caches rank 0; resetting the path table leaves it rank 0 in queue.
    MeshPacketQueue q(4);
    meshtastic_MeshPacket *oldLead = makeRankPacket(0x71002304, &refs[0], meshtastic_MeshPacket_Priority_HIGH, true);
    TEST_ASSERT_TRUE(q.enqueue(oldLead));
    meshtastic_MeshPacket *stale = makeRankPacket(0x71002305, &refs[1], meshtastic_MeshPacket_Priority_HIGH, true);
    radioPathService.reset();
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, radioPathService.packetPathRank(*stale), "stale path has the default rank");
    TEST_ASSERT_EQUAL_UINT8(1, radioPathService.packetPathRank(*oldLead));
    configureRankPaths(refs);
    meshtastic_MeshPacket *newLead = makeRankPacket(0x71002306, &refs[0], meshtastic_MeshPacket_Priority_HIGH, true);
    TEST_ASSERT_TRUE(q.enqueue(newLead));
    meshtastic_MeshPacket *front = q.dequeue();
    meshtastic_MeshPacket *back = q.dequeue();
    const PacketId frontId = front ? front->id : 0;
    const PacketId backId = back ? back->id : 0;
    packetPool.release(front);
    packetPool.release(back);
    packetPool.release(intended);
    packetPool.release(side);
    packetPool.release(unbound);
    packetPool.release(stale);
    TEST_ASSERT_EQUAL_HEX32_MESSAGE(0x71002304, frontId, "queued packet keeps its cached lead rank after path table reset");
    TEST_ASSERT_EQUAL_HEX32(0x71002306, backId);
}
#endif

void test_queue_singlePathIgnoresRank()
{
    radioPathService.reset();
    MeshPacketQueue q(4);
    meshtastic_MeshPacket *local = makeTimingPacket(0x71002401, nullptr, false);
    local->priority = meshtastic_MeshPacket_Priority_HIGH;
    local->from = nodeDB->getNodeNum();
    meshtastic_MeshPacket *mesh = makeTimingPacket(0x71002402, nullptr, false);
    mesh->priority = meshtastic_MeshPacket_Priority_HIGH;
    mesh->from = nodeDB->getNodeNum() ^ 1;
    TEST_ASSERT_TRUE(q.enqueue(local));
    TEST_ASSERT_TRUE(q.enqueue(mesh));
    meshtastic_MeshPacket *first = q.dequeue();
    meshtastic_MeshPacket *second = q.dequeue();
    const PacketId firstId = first ? first->id : 0;
    const PacketId secondId = second ? second->id : 0;
    packetPool.release(first);
    packetPool.release(second);
    TEST_ASSERT_EQUAL_HEX32_MESSAGE(0x71002402, firstId, "single path keeps the mesh-before-local tie");
    TEST_ASSERT_EQUAL_HEX32(0x71002401, secondId);
}

void test_txTiming_singlePathUnchanged()
{
    configureOwnerChannelFixture();
    OwnerTestRadio radio;
    radio.packetTimeMs = 123;
    TEST_ASSERT_TRUE(radio.reconfigure());
    const RadioPath home = radio.getResolvedPath();
    TEST_ASSERT_TRUE(radioPathService.publish(&home, 1));
    TEST_ASSERT_TRUE(radioPathService.singlePath());
    const uint32_t slot = radio.slotTimeMsecPublic();
    TEST_ASSERT_EQUAL_UINT32(44, slot);

    const PathRef homeRef = radioPathService.refFor(0);
    meshtastic_MeshPacket *p = makeTimingPacket(0x71000401, &homeRef, true);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(slot, radio.slotTimeForPacketPublic(p), "one path ignores the packet path snapshot");
    expectDelayForSlot(radio, p, slot);
    TEST_ASSERT_EQUAL_UINT32((2 * 8u + (1u << 8)) * slot, radio.getTxDelayMsecWeightedWorst(10.0f));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2 * 123u + 56 * slot + 4500u, radio.getRetransmissionMsec(p),
                                     "one-path retransmission timing is unchanged");
    packetPool.release(p);
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
void test_ownerTargetSlotCompatibilityIgnoresHomePin()
{
    configureOwnerChannelFixture();
    config.lora.channel_num = 60; // home LongFast pin, past LongTurbo's slot count
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    auto &bt = moduleConfig.mesh_beacon.broadcast_targets[0];
    bt.has_preset = true;
    bt.preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_TURBO;
    channels.onConfigChanged();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    const PathRef target = radioPathService.beaconPathForTarget(0);
    TEST_ASSERT_TRUE_MESSAGE(target.valid(), "the home pin must not reject a target on another preset");
    RadioPath targetPath;
    TEST_ASSERT_TRUE(radioPathService.resolve(target, targetPath));
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_ModemPreset_LONG_TURBO, targetPath.preset);
    meshtastic_Config_LoRaConfig targetCfg = config.lora;
    targetCfg.channel_num = 0;
    targetCfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_TURBO;
    const uint32_t count = radioPathFrequencySlotCount(targetCfg, getRegion(targetPath.region));
    TEST_ASSERT_LESS_THAN_UINT32(count, targetPath.slot);

    OwnerTestRadio radio;
    TEST_ASSERT_TRUE(radio.reconfigure());
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_TRUE(radioPathService.bindPacket(p, target));
    TEST_ASSERT_TRUE_MESSAGE(RadioPathHooks::prepareTx(radio, *p), "target TX must not be gated by the home pin");
    RadioPathHooks::finishTx(radio, *p, TxOutcome::Dropped);
    TEST_ASSERT_FALSE(packetPool.owns(p));
}
#endif

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_resolveRadioPath_everyRegionPresetTunesDocumentedSlot);
    RUN_TEST(test_resolveRadioPath_customModemAndPresetCodingRate);
    RUN_TEST(test_resolveRadioPath_overrideFrequencyAndOffset);
    RUN_TEST(test_resolveRadioPath_powerClampAndLicensedOverride);
    RUN_TEST(test_resolveRadioPath_unsetRegionAndRegulatoryPin);
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    RUN_TEST(test_validateConfigLora_isPure);
#endif
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_ldroRuleMasksAndAirtime);
#endif
    RUN_TEST(test_resolveRadioPath_clampRecordsRepairs);
    RUN_TEST(test_radioDiscoveryRegionCorrection_onlyForIdentifiedRadioAndSetRegion);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_radioPathService_boundedTableBusyCommitAndStaleRefs);
    RUN_TEST(test_packetAllocator_sidecarLifecycleAndClone);
    RUN_TEST(test_packetAllocator_checkedOwnershipAndCloneFailure);
    RUN_TEST(test_radioPathService_generationInvalidatesBoundContext);
    RUN_TEST(test_packetContext_expiryRejectsStaleBoundBeacon);
    RUN_TEST(test_queueEviction_releasesSidecarRef);
#endif
    RUN_TEST(test_resolveRadioPath_ownSettingsAlwaysResolve);
    RUN_TEST(test_radioPathValidation_rejectsUnknownAndHamPaths);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
    RUN_TEST(test_lr2021ListenSet_validatorRuleBoundaries);
    RUN_TEST(test_lr2021ListenSet_validatorBudgetAndPinPermissiveCases);
    RUN_TEST(test_lr2021ListenSet_builderSidebandPreference);
    RUN_TEST(test_lr2021ListenSet_sideSfsForEveryLead);
    RUN_TEST(test_lr2021ListenSet_builderWidePolicyPriorityAndStableIds);
    RUN_TEST(test_sidebandDerivation_namesMatchPresetAndKeepParentRf);
    RUN_TEST(test_sidebandNoMatchingPreset_keepsParentIdentity);
    RUN_TEST(test_sidebandEU868_movesMediumFastChannelToSf9Only);
    RUN_TEST(test_sidebandHandSetSlotJoinsAndIsMarkedOffDefaultSlot);
    RUN_TEST(test_sidebandHandSetDefaultSlotJoinsWithoutMark);
    RUN_TEST(test_sidebandOverrideFrequencyJoinsAndIsMarked);
#if RADIO_PATHS_AUTO_SIDEBANDS
    RUN_TEST(test_sidebandRebuildMarksOffDefaultSlotAndLogsOnce);
#endif
#if RADIO_PATHS_AUTO_SIDEBANDS && !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
    RUN_TEST(test_sidebandDefaultChannels_freshStartCreatesNearestFirst);
    RUN_TEST(test_sidebandDefaultChannels_customPrimaryLicensedAndWideGetNone);
    RUN_TEST(test_sidebandDefaultChannels_deletedStaysUntilSettingsChange);
    RUN_TEST(test_sidebandDefaultChannels_presetChangeRenamesAndRemoves);
    RUN_TEST(test_sidebandDefaultChannels_lookalikeAndEditedChannelsAreTheUsers);
    RUN_TEST(test_sidebandDefaultChannels_userModifiedAndExistingNamesUntouched);
    RUN_TEST(test_sidebandDefaultChannels_isDefaultUnderKeyInheritance);
    RUN_TEST(test_sidebandDefaultChannels_privatePrimaryFollowsSlotAndPreset);
#endif
    RUN_TEST(test_origin_dmOnReceivePlacedBeaconTarget);
    RUN_TEST(test_origin_txOnlyBeaconTargetNeverChosen);
    RUN_TEST(test_origin_unprovenTargetWithoutWantAckFallsBackToIntended);
    RUN_TEST(test_origin_targetProbeFallbackAndSuppression);
    RUN_TEST(test_origin_pkiDmHeardOnlyOnTargetStaysThereNoFallback);
    RUN_TEST(test_sidebandEU868_primaryChannelNeverLeavesPath0);
    RUN_TEST(test_sidebandUS_movesMediumFastChannelAndMarksOffDefaultSlot);
    RUN_TEST(test_sidebandEU868_decodesMediumFastOnlyOnItsSideband);
    RUN_TEST(test_sidebandWithNoChannel_doesNotDecodeAndRelaysOpaque);
    RUN_TEST(test_sidebandEU868_sendsOnChannelSfAndChannel0StaysIntended);
    RUN_TEST(test_sidebandDecodedRelayAndReplyStayOnArrivalPath);
    RUN_TEST(test_sidebandPrivateChannel_receivesOnEverySfAndSendsOnIntended);
    RUN_TEST(test_sidebandNoChannelPkiDmWithoutIntendedEvidenceDoesNotRetryIntended);
#endif
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_channels_pathMasksAndBlankNameHashCache);
#endif
    RUN_TEST(test_beaconTargetResolverReportsDistinctSkipReasons);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_activeDutyCycle_ignoresBeaconOnlyRegion);
    RUN_TEST(test_rebuild_dedupsBeaconPhyAcrossChannelsAndHome);
    RUN_TEST(test_beaconPathsChangedTracksOnlyTargetFields);
    RUN_TEST(test_unknownPhysicalCaptureSidecarAndClone);
#endif
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
    RUN_TEST(test_rxContext_captureValidationDetectorMappingAndRelease);
#endif
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_activePathsShareStrictestDutyCycleLimit);
    RUN_TEST(test_single_path_hooks_are_inert);
    RUN_TEST(test_effectiveChannel_boundPacketKeepsItsChannel);
    RUN_TEST(test_sendLocal_packetFromThirdNodeKeepsChannelAndIntendedPath);
    RUN_TEST(test_ownerWireHashOverrideReachesEncodedHeader);
    RUN_TEST(test_single_path_beacon_target_keeps_beacon_hook_owner);
    RUN_TEST(test_beaconTargetRestoreKeepsCustomCodingRateUnderPreset);
    RUN_TEST(test_encrypted_relay_binds_arrival_side_detector_path);
    RUN_TEST(test_ownerTx_targetSwitchesAndCadBusyRestoreOrder);
    RUN_TEST(test_ownerTx_staleBeaconAndInvalidTargetDrop);
    RUN_TEST(test_ownerTx_editMidSwitchSurvivesRestore);
    RUN_TEST(test_ownerTx_failedRestoreDisablesRadio);
#endif
    RUN_TEST(test_queue_singlePathIgnoresRank);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_txDelays_useBoundPathSlots);
    RUN_TEST(test_retransmissionFallback_usesIntendedPathOnMultiPath);
    RUN_TEST(test_txDelay_queueFrontUsesFrontBoundPath);
    RUN_TEST(test_txDelay_oneReceivePathBeaconTargetUsesMemberSlot);
    RUN_TEST(test_queue_leadLocalTextPrecedesSideRelayOnEqualPriority);
    RUN_TEST(test_queue_higherPrioritySidePacketPrecedesLead);
    RUN_TEST(test_queue_twoSidePathsIgnoreRank);
    RUN_TEST(test_queue_pathRank_noUnknownStaleAndCachedWhileQueued);
#endif
    RUN_TEST(test_txTiming_singlePathUnchanged);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_ownerTargetSlotCompatibilityIgnoresHomePin);
#endif
    exit(UNITY_END());
}

void loop() {}
