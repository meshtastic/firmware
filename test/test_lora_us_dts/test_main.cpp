// USERPREFS_LORA_US_DTS_ONLY: a build that can only operate as an FCC 47 CFR 15.247(a)(2) digital
// modulation system - US the only region, and every occupied channel at least 500 kHz wide.
//
// Under test:
//  - the reduced `regions[]` table and PROFILE_US_DTS in src/mesh/RadioInterface.cpp, seen through
//    getRegion(), isKnownModemPreset() and RadioInterface::checkConfigRegion();
//  - the DTS checks in RadioInterface::checkOrClampConfigLora() (via validateConfigLora() and
//    clampConfigLora()): the 500 kHz floor on custom bandwidth, a pinned channel_num on a blocked
//    edge slot, and the window check on override_frequency (+ frequency_offset);
//  - RadioInterface::isBlockedFrequencySlot() and the edge step in
//    RadioInterface::resolveFrequencySlot(), which every tuned and advertised slot goes through;
//  - the implied USERPREFS_CONFIG_LORA_REGION / USERPREFS_LORACONFIG_MODEM_PRESET defaults in
//    src/configuration.h, through what a fresh NodeDB installs.
//
// Why: the build exists so a grantee can certify hardware as a DTS device. Every route to the radio
// (admin set_config, the on-device menus, a stale saved config, a frequency override) ends in
// validateConfigRegion()/validateConfigLora() or in the boot clamp, so pinning those pins them all.
// A preset or custom bandwidth under 500 kHz, a region other than US, or a channel whose edges
// spill past 902-928 MHz would each put the device outside the rule it was certified under.
// The first and last 500 kHz slots (1 and 52) are blocked as well: their -6 dB channel edge sits on
// the band edge, which leaves the 15.247(d) out-of-band limit no room. A name that hashes to an
// edge slot steps one slot inward rather than rehashing, so every other name keeps the frequency
// stock US nodes compute for it.
//
// Regressions guarded: a non-US region becoming selectable again; LONG_FAST or another
// 125/250 kHz preset being accepted on US; a custom 250 kHz bandwidth passing validation; an
// override frequency (or offset) that moves the channel into an edge slot being accepted; slot 1
// or 52 being tuned, whether pinned or hashed; a non-edge hashed slot moving (stock interop lost);
// a fresh device booting on anything but US / LongTurbo.
//
// Under coverage-us-dts / native-windows-us-dts the flag is set and the locked cases run; under any
// other env the suite asserts the stock behaviour instead, which shows the flag is what changes it.

#include "MeshRadio.h"
#include "NodeDB.h"
#include "RadioInterface.h"
#include "TestUtil.h"
#include <unity.h>

#if defined(ARCH_PORTDUINO)
#define DTS_TEST_ENTRY extern "C"
#else
#define DTS_TEST_ENTRY
#endif

static meshtastic_Config_LoRaConfig presetConfig(meshtastic_Config_LoRaConfig_RegionCode region,
                                                 meshtastic_Config_LoRaConfig_ModemPreset preset)
{
    meshtastic_Config_LoRaConfig lora = meshtastic_Config_LoRaConfig_init_zero;
    lora.region = region;
    lora.use_preset = true;
    lora.modem_preset = preset;
    return lora;
}

static meshtastic_Config_LoRaConfig customConfig(float bwKHz)
{
    meshtastic_Config_LoRaConfig lora = meshtastic_Config_LoRaConfig_init_zero;
    lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    lora.use_preset = false;
    lora.bandwidth = bwKHzToCode(bwKHz);
    lora.spread_factor = 9;
    lora.coding_rate = 5;
    return lora;
}

void setUp(void) {}
void tearDown(void) {}

#if LORA_US_DTS_ONLY

static void test_getRegion_nonUsRegionIsUnrecognized(void)
{
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, getRegion(meshtastic_Config_LoRaConfig_RegionCode_US)->code);
    // Unknown codes resolve to the UNSET sentinel; checkConfigRegion() turns that into a rejection.
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_UNSET,
                      getRegion(meshtastic_Config_LoRaConfig_RegionCode_EU_868)->code);
    TEST_ASSERT_FALSE(
        RadioInterface::checkConfigRegion(presetConfig(meshtastic_Config_LoRaConfig_RegionCode_EU_868, PRESET(LONG_TURBO))));
    TEST_ASSERT_FALSE(
        RadioInterface::checkConfigRegion(presetConfig(meshtastic_Config_LoRaConfig_RegionCode_ANZ, PRESET(LONG_TURBO))));
    TEST_ASSERT_TRUE(
        RadioInterface::checkConfigRegion(presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, PRESET(LONG_TURBO))));
}

static void test_usProfile_offersOnly500kHzPresets(void)
{
    const RegionInfo *us = getRegion(meshtastic_Config_LoRaConfig_RegionCode_US);
    TEST_ASSERT_EQUAL_UINT(3, us->getNumPresets());
    const meshtastic_Config_LoRaConfig_ModemPreset *presets = us->getAvailablePresets();
    for (size_t i = 0; i < us->getNumPresets(); i++)
        TEST_ASSERT_EQUAL_FLOAT(500.0f, modemPresetToBwKHz(presets[i], us->wideLora));
    TEST_ASSERT_EQUAL(PRESET(LONG_TURBO), us->getDefaultPreset());
}

static void test_isKnownModemPreset_narrowPresetsUnknown(void)
{
    TEST_ASSERT_FALSE(isKnownModemPreset(PRESET(LONG_FAST)));
    TEST_ASSERT_FALSE(isKnownModemPreset(PRESET(SHORT_FAST)));
    TEST_ASSERT_FALSE(isKnownModemPreset(PRESET(LONG_SLOW)));
    TEST_ASSERT_TRUE(isKnownModemPreset(PRESET(SHORT_TURBO)));
    TEST_ASSERT_TRUE(isKnownModemPreset(PRESET(MEDIUM_TURBO)));
    TEST_ASSERT_TRUE(isKnownModemPreset(PRESET(LONG_TURBO)));
}

static void test_validateConfigLora_longFastRejectedAndClampedToLongTurbo(void)
{
    meshtastic_Config_LoRaConfig lora = presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, PRESET(LONG_FAST));
    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(lora));
    RadioInterface::clampConfigLora(lora);
    TEST_ASSERT_EQUAL(PRESET(LONG_TURBO), lora.modem_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, lora.region);
}

// Boundary pair: 500 kHz is the minimum the rule allows, so it must pass and the next code down fail.
static void test_validateConfigLora_customBandwidth500Accepted(void)
{
    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(customConfig(500.0f)));
}

static void test_validateConfigLora_customBandwidth250RejectedAndClampedTo500(void)
{
    meshtastic_Config_LoRaConfig lora = customConfig(250.0f);
    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(lora));
    RadioInterface::clampConfigLora(lora);
    TEST_ASSERT_EQUAL_FLOAT(500.0f, bwCodeToKHz(lora.bandwidth));
    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(lora));
}

// The window is 902.5-927.5 MHz (the band less one edge slot each side), and LongTurbo's edges sit
// 250 kHz either side of the tuned frequency, so 902.75 and 927.25 just fit and 902.7 does not.
static void test_validateConfigLora_overrideJustInsideEdgeSlotsAccepted(void)
{
    meshtastic_Config_LoRaConfig lora = presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, PRESET(LONG_TURBO));
    lora.override_frequency = 902.75f;
    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(lora));
    lora.override_frequency = 927.25f;
    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(lora));
}

static void test_validateConfigLora_overrideReachingAnEdgeSlotRejected(void)
{
    meshtastic_Config_LoRaConfig lora = presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, PRESET(LONG_TURBO));
    lora.override_frequency = 902.7f;
    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(lora));
    lora.override_frequency = 927.3f;
    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(lora));
}

static void test_validateConfigLora_overrideSpillingOutOfBandRejectedAndCleared(void)
{
    meshtastic_Config_LoRaConfig lora = presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, PRESET(LONG_TURBO));
    lora.override_frequency = 902.1f;
    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(lora));
    RadioInterface::clampConfigLora(lora);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, lora.override_frequency);

    lora.override_frequency = 433.0f;
    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(lora));
}

// The offset is added to the tuned frequency, so an in-band override can still be pushed out by it.
static void test_validateConfigLora_frequencyOffsetCountsTowardTheEdge(void)
{
    meshtastic_Config_LoRaConfig lora = presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, PRESET(LONG_TURBO));
    lora.override_frequency = 927.25f;
    lora.frequency_offset = 0.01f;
    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(lora));
}

static void test_isBlockedFrequencySlot_onlyFirstAndLast(void)
{
    meshtastic_Config_LoRaConfig lora = presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, PRESET(LONG_TURBO));
    const uint32_t n = RadioInterface::frequencySlotCount(lora);
    TEST_ASSERT_EQUAL_UINT32(52, n);
    TEST_ASSERT_TRUE(RadioInterface::isBlockedFrequencySlot(1, n));
    TEST_ASSERT_TRUE(RadioInterface::isBlockedFrequencySlot(52, n));
    TEST_ASSERT_FALSE(RadioInterface::isBlockedFrequencySlot(2, n));
    TEST_ASSERT_FALSE(RadioInterface::isBlockedFrequencySlot(51, n));
}

static void test_validateConfigLora_pinnedEdgeSlotRejectedAndCleared(void)
{
    meshtastic_Config_LoRaConfig lora = presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, PRESET(LONG_TURBO));
    lora.channel_num = 1;
    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(lora));
    lora.channel_num = 52;
    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(lora));
    RadioInterface::clampConfigLora(lora);
    TEST_ASSERT_EQUAL_UINT32(0, lora.channel_num);

    lora.channel_num = 2;
    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(lora));
    lora.channel_num = 51;
    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(lora));
}

// With 52 slots the names "o" and "n" hash to slots 1 and 52, "p" and "m" to 2 and 51.
static void test_resolveFrequencySlot_edgeHashStepsInwardOthersUnchanged(void)
{
    meshtastic_Config_LoRaConfig lora = presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, PRESET(LONG_TURBO));
    TEST_ASSERT_EQUAL_UINT32(2, RadioInterface::resolveFrequencySlot(lora, "o"));
    TEST_ASSERT_EQUAL_UINT32(51, RadioInterface::resolveFrequencySlot(lora, "n"));
    TEST_ASSERT_EQUAL_UINT32(2, RadioInterface::resolveFrequencySlot(lora, "p"));
    TEST_ASSERT_EQUAL_UINT32(51, RadioInterface::resolveFrequencySlot(lora, "m"));
    TEST_ASSERT_EQUAL_UINT32(14, RadioInterface::resolveFrequencySlot(lora, "")); // LongTurbo's own slot
}

static void test_freshNodeDB_installsUsAndLongTurbo(void)
{
    nodeDB = new NodeDB();
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, config.lora.region);
    TEST_ASSERT_TRUE(config.lora.use_preset);
    TEST_ASSERT_EQUAL(PRESET(LONG_TURBO), config.lora.modem_preset);
}

#else

static void test_stock_nonUsRegionsAndNarrowPresetsStillAccepted(void)
{
    TEST_ASSERT_TRUE(
        RadioInterface::checkConfigRegion(presetConfig(meshtastic_Config_LoRaConfig_RegionCode_EU_868, PRESET(LONG_FAST))));
    TEST_ASSERT_TRUE(
        RadioInterface::validateConfigLora(presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, PRESET(LONG_FAST))));
    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(customConfig(250.0f)));
    TEST_ASSERT_TRUE(isKnownModemPreset(PRESET(LONG_FAST)));
}

static void test_stock_edgeSlotsUsable(void)
{
    meshtastic_Config_LoRaConfig lora = presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, PRESET(LONG_TURBO));
    TEST_ASSERT_FALSE(RadioInterface::isBlockedFrequencySlot(1, 52));
    TEST_ASSERT_EQUAL_UINT32(1, RadioInterface::resolveFrequencySlot(lora, "o"));
    TEST_ASSERT_EQUAL_UINT32(52, RadioInterface::resolveFrequencySlot(lora, "n"));
    lora.channel_num = 1;
    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(lora));
}

static void test_stock_overrideFrequencyNotBoundsChecked(void)
{
    meshtastic_Config_LoRaConfig lora = presetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, PRESET(LONG_TURBO));
    lora.override_frequency = 902.1f;
    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(lora));
}

#endif

DTS_TEST_ENTRY void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
#if LORA_US_DTS_ONLY
    RUN_TEST(test_getRegion_nonUsRegionIsUnrecognized);
    RUN_TEST(test_usProfile_offersOnly500kHzPresets);
    RUN_TEST(test_isKnownModemPreset_narrowPresetsUnknown);
    RUN_TEST(test_validateConfigLora_longFastRejectedAndClampedToLongTurbo);
    RUN_TEST(test_validateConfigLora_customBandwidth500Accepted);
    RUN_TEST(test_validateConfigLora_customBandwidth250RejectedAndClampedTo500);
    RUN_TEST(test_validateConfigLora_overrideJustInsideEdgeSlotsAccepted);
    RUN_TEST(test_validateConfigLora_overrideReachingAnEdgeSlotRejected);
    RUN_TEST(test_validateConfigLora_overrideSpillingOutOfBandRejectedAndCleared);
    RUN_TEST(test_validateConfigLora_frequencyOffsetCountsTowardTheEdge);
    RUN_TEST(test_isBlockedFrequencySlot_onlyFirstAndLast);
    RUN_TEST(test_validateConfigLora_pinnedEdgeSlotRejectedAndCleared);
    RUN_TEST(test_resolveFrequencySlot_edgeHashStepsInwardOthersUnchanged);
    RUN_TEST(test_freshNodeDB_installsUsAndLongTurbo);
#else
    RUN_TEST(test_stock_nonUsRegionsAndNarrowPresetsStillAccepted);
    RUN_TEST(test_stock_edgeSlotsUsable);
    RUN_TEST(test_stock_overrideFrequencyNotBoundsChecked);
#endif
    exit(UNITY_END());
}

DTS_TEST_ENTRY void loop() {}
