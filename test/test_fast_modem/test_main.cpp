// Unit tests for the GFSK airtime formula (src/mesh/FastModem.h) and preset table (src/mesh/MeshRadio.h).
// Why: retry timeouts and duty-cycle accounting use this airtime, and a preset wider than its channel breaks the
// EU_868 limits silently. Regression guarded: a preset edit that no longer fits 250 kHz, or a wrong overhead.
#include "Arduino.h"
#include "TestUtil.h"
#include "mesh/MeshRadio.h"
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

static void test_gfskAirtime()
{
    // 32 preamble + 32 sync + 8 length + 800 payload + 16 CRC = 888 bits at 50 kb/s
    TEST_ASSERT_EQUAL_UINT32(17760, gfskPacketTimeUs(100, 50, 32, 8));
    // Largest frame at the slowest rate: 2128 bits at 25 kb/s
    TEST_ASSERT_EQUAL_UINT32(85120, gfskPacketTimeUs(255, 25, 32, 8));
    // Rounded up, never down
    TEST_ASSERT_EQUAL_UINT32(1, gfskPacketTimeUs(0, 1000000, 32, 8));
}

static void test_gfskPresets_fitTheirChannelAndFilter()
{
    for (int i = PRESET(GFSK_TURBO); i <= PRESET(GFSK_LONG); i++) {
        const auto preset = (meshtastic_Config_LoRaConfig_ModemPreset)i;
        FastModemParams p;
        TEST_ASSERT_TRUE(isFastModemPreset(preset));
        TEST_ASSERT_TRUE(fastModemParams(preset, false, p));
        TEST_ASSERT_EQUAL(MODULATION_GFSK, p.modulation);
        const float occupied = p.bitrateKbps + 2 * p.freqDevKHz;
        TEST_ASSERT_TRUE(occupied <= p.rxBwKHz);
        TEST_ASSERT_TRUE(p.rxBwKHz <= p.bwKHz);
        TEST_ASSERT_EQUAL_FLOAT(250.0f, p.bwKHz);
        TEST_ASSERT_FALSE(fastModemParams(preset, true, p)); // sub-GHz only
        TEST_ASSERT_EQUAL(MODULATION_LORA, p.modulation);
    }
}

static void test_loraPresets_areNotFastModem()
{
    for (int i = PRESET(LONG_FAST); i <= PRESET(MEDIUM_TURBO); i++) {
        FastModemParams p;
        TEST_ASSERT_FALSE(isFastModemPreset((meshtastic_Config_LoRaConfig_ModemPreset)i));
        TEST_ASSERT_FALSE(fastModemParams((meshtastic_Config_LoRaConfig_ModemPreset)i, false, p));
        TEST_ASSERT_EQUAL(MODULATION_LORA, p.modulation);
    }
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_gfskAirtime);
    RUN_TEST(test_gfskPresets_fitTheirChannelAndFilter);
    RUN_TEST(test_loraPresets_areNotFastModem);
    exit(UNITY_END());
}

void loop() {}
