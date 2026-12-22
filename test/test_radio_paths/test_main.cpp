// Tests resolveRadioPath() and validateRadioPathForHardware() in src/mesh/RadioPath.cpp,
// resolveBeaconTarget() in src/mesh/BeaconTargetResolver.cpp, and validateListenSet()
// and buildListenSet() in src/mesh/RadioListenSet.cpp.
// Pins documented slot centres, regional limits, modulation and detector placement so
// invalid candidates cannot be programmed.
// RadioPathService::publish(), bindPacket() and PacketAllocator radio copies must
// retain live generations and reject stale references without leaking ownership.
#include "BeaconTargetResolver.h"
#include "Channels.h"
#include "DisplayFormatters.h"
#include "MeshTypes.h"
#include "NodeDB.h"
#include "RadioListenSet.h"
#include "RadioPath.h"
#include "RadioPathService.h"
#include "TestUtil.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <unity.h>

void setUp() {}
void tearDown() {}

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
    TEST_ASSERT_FALSE_MESSAGE(resolveRadioPath(lora, "", RadioPathResolveOptions{}, false, res),
                              "offset moving occupied bandwidth below the band must be rejected");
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
static uint32_t expectedLdroAirtime(uint8_t sf, float bwKHz, uint8_t cr, uint16_t preamble, bool ldro, uint32_t len)
{
    const float tSym = (float)(1u << sf) / (bwKHz * 1000.0f);
    const float numer = 8.0f * len - 4.0f * sf + 28.0f + 16.0f;
    const float payload = std::max(std::ceil(numer / (4.0f * (sf - 2.0f * (ldro ? 1.0f : 0.0f)))), 0.0f);
    const float total = (preamble + 4.25f + 8.0f + payload * cr) * tSym;
    return (uint32_t)(total * 1000.0f);
}

void test_ldroRuleMasksAndAirtime()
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

void test_radioPathValidation_rejectsUnknownHamAndOutOfBandPaths()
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
    TEST_ASSERT_FALSE(resolveRadioPath(overrideLora, "", RadioPathResolveOptions{}, false, res));
    TEST_ASSERT_EQUAL_INT((int)RadioPathIssue::OverrideFrequencyOutOfBand, (int)res.issues[0].code);
    overrideLora.override_frequency = 915.5f;
    TEST_ASSERT_TRUE(resolveRadioPath(overrideLora, "", RadioPathResolveOptions{}, false, res));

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

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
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

#endif

static void configureBeaconDedupFixture(uint8_t channelCount)
{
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
    RUN_TEST(test_ldroRuleMasksAndAirtime);
#endif
    RUN_TEST(test_resolveRadioPath_clampRecordsRepairs);
    RUN_TEST(test_radioDiscoveryRegionCorrection_onlyForIdentifiedRadioAndSetRegion);
    RUN_TEST(test_radioPathValidation_rejectsUnknownHamAndOutOfBandPaths);
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    RUN_TEST(test_lr2021ListenSet_validatorRuleBoundaries);
    RUN_TEST(test_lr2021ListenSet_validatorBudgetAndPinPermissiveCases);
    RUN_TEST(test_lr2021ListenSet_builderSidebandPreference);
    RUN_TEST(test_lr2021ListenSet_builderWidePolicyPriorityAndStableIds);
    RUN_TEST(test_radioPathService_boundedTableBusyCommitAndStaleRefs);
    RUN_TEST(test_packetAllocator_sidecarLifecycleAndClone);
    RUN_TEST(test_radioPathService_generationInvalidatesBoundContext);
#endif
    RUN_TEST(test_beaconTargetResolverReportsDistinctSkipReasons);
    exit(UNITY_END());
}

void loop() {}
