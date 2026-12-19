/**
 * Tests for the radio configuration validation and clamping functions
 * introduced in the radio_interface_cherrypick branch.
 *
 * Targets:
 *  1. getRegion()
 *  2. RadioInterface::validateConfigRegion()
 *  3. RadioInterface::validateConfigLora()
 *  4. RadioInterface::clampConfigLora()
 *  5. RegionInfo preset lists (PRESETS_STD, PRESETS_EU_868, PRESETS_UNDEF)
 *  6. RadioInterface::frequencySlotCount() on real region tables
 *  7. ClientNotification.type on the paths that do not set it as a literal at the send site:
 *     AdminModule's channel-warning queue (queueChannelWarning()/flushChannelWarnings()) and
 *     RadioInterface::checkConfigRegion(), which hands its failure type to validateConfigRegion().
 *     Clients key off the type to localize or act on a notification instead of matching its
 *     text, so a path that drops it sends UNSET and the client falls back to text matching.
 *  8. delete_file_request refusing a path with a ".." component: the refusal must reach a
 *     want_response client as BAD_REQUEST, or the generic fallback acks it as deleted.
 */

#include "Channels.h"
#include "FSCommon.h"
#include "MeshRadio.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "RadioInterface.h"
#include "TestUtil.h"
#include "graphics/draw/MenuHandler.h"
#include "mesh/Channels.h"
#include "mesh/CryptoEngine.h" // crypto global: the tests swap in a stub engine to drive key derivation
#include "mesh/Router.h"       // router global: allocErrorResponse() allocates the reply through it
#include "modules/AdminModule.h"
#include "modules/NodeInfoModule.h"
#include <ErriezCRC32.h> // crc32Buffer(), for the my_node_num == crc32(public_key) invariant
#include <pb_decode.h>
#include <pb_encode.h>
#include <string>
#include <unity.h>
#include <vector>

#include "meshtastic/config.pb.h"
#include "support/AdminModuleTestShim.h"

extern uint32_t disableBluetoothCallCountForTest;
extern meshtastic_Channel dummyChannel; // Channels.cpp: what getByIndex() returns for an out-of-range index

// Every client notification the AdminModule emits flows through sendClientNotification();
// capture each formatted message so the warning/coalescing tests can assert on the exact
// set of messages produced by a sequence of admin messages. This shadows test/support/MockMeshService.h's
// release-only stub because these tests need to inspect the captured message text, not just avoid leaks.
static std::vector<std::string> capturedWarnings;
static std::vector<meshtastic_ClientNotification_NotificationType> capturedTypes; // parallel to capturedWarnings

class MockMeshService : public MeshService
{
  public:
    void sendClientNotification(meshtastic_ClientNotification *n) override
    {
        capturedWarnings.push_back(n->message);
        capturedTypes.push_back(n->type);
        releaseClientNotificationToPool(n);
    }

    // Counts entries into reloadConfig(). Lets a test assert a code path writes *once*, which
    // configChanged alone cannot show (a suppressed reload still persists).
    int reloadCalls = 0;
    bool lastRadioAffected = false;
    void reloadConfig(int saveWhat, bool radioAffected) override
    {
        reloadCalls++;
        lastRadioAffected = radioAffected;
        MeshService::reloadConfig(saveWhat, radioAffected);
    }
};

static MockMeshService *mockMeshService;

#if !MESHTASTIC_EXCLUDE_GPS && defined(ARCH_PORTDUINO)
#include "PowerMon.h"
#include "gps/GPS.h"

// GPS's constructor is private; GPS.h befriends this name for the native tests. enablePin is what createGps() would bind;
// setPowerState() writes through it.
class GpsTestShim : public GPS
{
  public:
    GpsTestShim() { enablePin = &pin; }

  private:
    GpioVirtPin pin;
};
static bool installedPowerMon = false; // setPowerState() also reports through powerMon, which boot normally creates
#endif

// -----------------------------------------------------------------------
// getRegion() tests
// -----------------------------------------------------------------------

static void test_getRegion_returnsCorrectRegion_US()
{
    const RegionInfo *r = getRegion(meshtastic_Config_LoRaConfig_RegionCode_US);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, r->code);
    TEST_ASSERT_EQUAL_STRING("US", r->name);
}

static void test_getRegion_returnsCorrectRegion_EU868()
{
    const RegionInfo *r = getRegion(meshtastic_Config_LoRaConfig_RegionCode_EU_868);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_EU_868, r->code);
    TEST_ASSERT_EQUAL_STRING("EU_868", r->name);
}

static void test_getRegion_returnsCorrectRegion_LORA24()
{
    const RegionInfo *r = getRegion(meshtastic_Config_LoRaConfig_RegionCode_LORA_24);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_LORA_24, r->code);
    TEST_ASSERT_TRUE(r->wideLora);
}

static void test_getRegion_unsetCodeReturnsUnsetEntry()
{
    const RegionInfo *r = getRegion(meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_UNSET, r->code);
    TEST_ASSERT_EQUAL_STRING("UNSET", r->name);
}

static void test_getRegion_unknownCodeFallsToUnset()
{
    // A code not in the table should iterate to the UNSET sentinel
    const RegionInfo *r = getRegion((meshtastic_Config_LoRaConfig_RegionCode)255);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_UNSET, r->code);
}

// -----------------------------------------------------------------------
// validateConfigRegion() tests
// -----------------------------------------------------------------------

static void test_validateConfigRegion_validRegionReturnsTrue()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_US;

    // Ensure owner is not licensed (should not matter for non-licensed-only regions)
    devicestate.owner.is_licensed = false;

    TEST_ASSERT_TRUE(RadioInterface::validateConfigRegion(cfg));
}

static void test_validateConfigRegion_unsetRegionReturnsTrue()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;

    devicestate.owner.is_licensed = false;

    // UNSET region has licensedOnly=false, so should pass
    TEST_ASSERT_TRUE(RadioInterface::validateConfigRegion(cfg));
}

static void test_validateConfigRegion_unknownCodeReturnsFalse()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = (meshtastic_Config_LoRaConfig_RegionCode)255;

    devicestate.owner.is_licensed = false;

    // Unknown code is not in the regions table; getRegion() returns the UNSET sentinel,
    // whose .code != 255, so validateConfigRegion should reject it.
    TEST_ASSERT_FALSE(RadioInterface::validateConfigRegion(cfg));
}

static void test_validateConfigRegion_anotherUnknownCodeReturnsFalse()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = (meshtastic_Config_LoRaConfig_RegionCode)99;

    devicestate.owner.is_licensed = true;

    // Unknown code should be rejected even when owner is licensed.
    TEST_ASSERT_FALSE(RadioInterface::validateConfigRegion(cfg));
}

// -----------------------------------------------------------------------
// validateConfigLora() tests
// -----------------------------------------------------------------------

static void test_validateConfigLora_validPresetForUS()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    cfg.use_preset = true;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;

    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(cfg));
}

static void test_validateConfigLora_allStdPresetsValidForUS()
{
    meshtastic_Config_LoRaConfig_ModemPreset stdPresets[] = {
        meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST,     meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW,
        meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW,   meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST,
        meshtastic_Config_LoRaConfig_ModemPreset_SHORT_SLOW,    meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST,
        meshtastic_Config_LoRaConfig_ModemPreset_LONG_MODERATE, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO,
        meshtastic_Config_LoRaConfig_ModemPreset_LONG_TURBO,    meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_TURBO,
    };

    for (size_t i = 0; i < sizeof(stdPresets) / sizeof(stdPresets[0]); i++) {
        meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
        cfg.region = meshtastic_Config_LoRaConfig_RegionCode_US;
        cfg.use_preset = true;
        cfg.modem_preset = stdPresets[i];
        TEST_ASSERT_TRUE_MESSAGE(RadioInterface::validateConfigLora(cfg), "Expected valid preset for US");
    }
}

static void test_validateConfigLora_turboPresetsInvalidForEU868()
{
    // EU_868 has PRESETS_EU_868 which excludes the 500 kHz turbo presets
    // (SHORT_TURBO, LONG_TURBO, MEDIUM_TURBO)
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    cfg.use_preset = true;

    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO;
    TEST_ASSERT_FALSE_MESSAGE(RadioInterface::validateConfigLora(cfg), "SHORT_TURBO should be invalid for EU_868");

    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_TURBO;
    TEST_ASSERT_FALSE_MESSAGE(RadioInterface::validateConfigLora(cfg), "LONG_TURBO should be invalid for EU_868");

    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_TURBO;
    TEST_ASSERT_FALSE_MESSAGE(RadioInterface::validateConfigLora(cfg), "MEDIUM_TURBO should be invalid for EU_868");
}

static void test_validateConfigLora_validPresetsForEU868()
{
    meshtastic_Config_LoRaConfig_ModemPreset eu868Presets[] = {
        meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST,     meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW,
        meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW,   meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST,
        meshtastic_Config_LoRaConfig_ModemPreset_SHORT_SLOW,    meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST,
        meshtastic_Config_LoRaConfig_ModemPreset_LONG_MODERATE,
    };

    for (size_t i = 0; i < sizeof(eu868Presets) / sizeof(eu868Presets[0]); i++) {
        meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
        cfg.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
        cfg.use_preset = true;
        cfg.modem_preset = eu868Presets[i];
        TEST_ASSERT_TRUE_MESSAGE(RadioInterface::validateConfigLora(cfg), "Expected valid preset for EU_868");
    }
}

static void test_validateConfigLora_customBandwidthTooWideForEU868()
{
    // EU_868 spans 869.4 - 869.65 = 0.25 MHz = 250 kHz
    // A 500 kHz custom BW should be rejected
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    cfg.use_preset = false;
    cfg.bandwidth = 500;
    cfg.spread_factor = 11;
    cfg.coding_rate = 5;

    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(cfg));
}

static void test_validateConfigLora_customBandwidthFitsUS()
{
    // US spans 902 - 928 = 26 MHz, so 250 kHz BW fits easily
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    cfg.use_preset = false;
    cfg.bandwidth = 250;
    cfg.spread_factor = 11;
    cfg.coding_rate = 5;

    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(cfg));
}

static void test_validateConfigLora_customBandwidthFitsEU868()
{
    // EU_868 spans 250 kHz, 125 kHz BW should fit
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    cfg.use_preset = false;
    cfg.bandwidth = 125;
    cfg.spread_factor = 12;
    cfg.coding_rate = 8;

    TEST_ASSERT_TRUE(RadioInterface::validateConfigLora(cfg));
}

static void test_validateConfigLora_bogusPresetRejected()
{
    // A fabricated preset value not in any list should be rejected
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    cfg.use_preset = true;
    cfg.modem_preset = (meshtastic_Config_LoRaConfig_ModemPreset)99;

    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(cfg));
}

static void test_validateConfigLora_unsetRegionAcceptsAnyRealPreset()
{
    // UNSET is "no region chosen yet", not a regulatory domain, so it must not invalidate
    // a preset the user already picked - whichever region that preset belongs to.
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    cfg.use_preset = true;

    const meshtastic_Config_LoRaConfig_ModemPreset realPresets[] = {
        meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST,   meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST,
        meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_TURBO,
        meshtastic_Config_LoRaConfig_ModemPreset_LITE_FAST,   meshtastic_Config_LoRaConfig_ModemPreset_NARROW_SLOW,
        meshtastic_Config_LoRaConfig_ModemPreset_TINY_FAST,
    };
    for (auto preset : realPresets) {
        cfg.modem_preset = preset;
        char msg[64];
        snprintf(msg, sizeof(msg), "preset %d should be valid for UNSET", (int)preset);
        TEST_ASSERT_TRUE_MESSAGE(RadioInterface::validateConfigLora(cfg), msg);
    }

    // A value no region offers is still invalid, so the clamp can repair it.
    cfg.modem_preset = (meshtastic_Config_LoRaConfig_ModemPreset)99;
    TEST_ASSERT_FALSE_MESSAGE(RadioInterface::validateConfigLora(cfg), "bogus preset should be invalid for UNSET");
}

static void test_isKnownModemPreset_matchesRegionTable()
{
    // Every preset some region offers is "known"...
    TEST_ASSERT_TRUE(isKnownModemPreset(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST));
    TEST_ASSERT_TRUE(isKnownModemPreset(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_TURBO));
    TEST_ASSERT_TRUE(isKnownModemPreset(meshtastic_Config_LoRaConfig_ModemPreset_LITE_SLOW));
    TEST_ASSERT_TRUE(isKnownModemPreset(meshtastic_Config_LoRaConfig_ModemPreset_TINY_SLOW));

    // ...and nothing else is, including the retired VERY_LONG_SLOW enum value.
    TEST_ASSERT_FALSE(isKnownModemPreset(meshtastic_Config_LoRaConfig_ModemPreset_VERY_LONG_SLOW));
    TEST_ASSERT_FALSE(isKnownModemPreset((meshtastic_Config_LoRaConfig_ModemPreset)99));
}

static void test_validateConfigLora_allPresetsValidForLORA24()
{
    // LORA_24 uses PROFILE_STD (10 presets) with wideLora=true
    meshtastic_Config_LoRaConfig_ModemPreset stdPresets[] = {
        meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST,     meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW,
        meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW,   meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST,
        meshtastic_Config_LoRaConfig_ModemPreset_SHORT_SLOW,    meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST,
        meshtastic_Config_LoRaConfig_ModemPreset_LONG_MODERATE, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO,
        meshtastic_Config_LoRaConfig_ModemPreset_LONG_TURBO,    meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_TURBO,
    };

    for (size_t i = 0; i < sizeof(stdPresets) / sizeof(stdPresets[0]); i++) {
        meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
        cfg.region = meshtastic_Config_LoRaConfig_RegionCode_LORA_24;
        cfg.use_preset = true;
        cfg.modem_preset = stdPresets[i];
        TEST_ASSERT_TRUE_MESSAGE(RadioInterface::validateConfigLora(cfg), "Expected valid preset for LORA_24");
    }
}

// -----------------------------------------------------------------------
// clampConfigLora() tests
// -----------------------------------------------------------------------

// NodeDB::clampLoadedLoraConfig() runs at boot, before onConfigChanged() renames a legacy "Default"
// primary to "". If it hashed "Default" as a custom channel name, an out-of-range channel_num would be
// clamped to that hash's slot instead of the preset's default slot, moving the node off its mesh.
static void test_clampLoadedLoraConfig_legacyDefaultPrimaryGetsThePresetSlot()
{
    channels.initDefaults();
    strncpy(channelFile.channels[0].settings.name, "Default", sizeof(channelFile.channels[0].settings.name));
    config.has_lora = true;
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    meshtastic_Config_LoRaConfig unset = config.lora;
    const uint32_t presetSlot = RadioInterface::resolveFrequencySlot(unset, "");
    config.lora.channel_num = 200; // more than US LongFast's 104 slots

    nodeDB->clampLoadedLoraConfig();

    // The bad pin is cleared, and the renamed primary resolves to the preset's slot, not hash("Default")
    TEST_ASSERT_EQUAL_UINT32(0, config.lora.channel_num);
    TEST_ASSERT_EQUAL_STRING("", channelFile.channels[0].settings.name);
    TEST_ASSERT_EQUAL_UINT32(presetSlot,
                             RadioInterface::resolveFrequencySlot(config.lora, channelFile.channels[0].settings.name));
}

// Channels::ensurePrimary() restores a PRIMARY when the saved table has none. The boot-time clamp must call it
// first: the clamp and the radio take the primary's name for the slot, and without a PRIMARY that is whatever
// name slot 0 holds.
static void test_clampLoadedLoraConfig_noPrimaryRestoresTheDefaultBeforeHashing()
{
    channels.initDefaults();
    channels.onConfigChanged();
    channelFile.channels[0].role = meshtastic_Channel_Role_DISABLED;
    strncpy(channelFile.channels[0].settings.name, "A", sizeof(channelFile.channels[0].settings.name));
    config.has_lora = true;
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    meshtastic_Config_LoRaConfig unset = config.lora;
    const uint32_t presetSlot = RadioInterface::resolveFrequencySlot(unset, "");
    config.lora.channel_num = 200; // more than US LongFast's 104 slots

    nodeDB->clampLoadedLoraConfig();

    TEST_ASSERT_EQUAL_UINT32(0, config.lora.channel_num);
    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_PRIMARY, channelFile.channels[0].role);
    TEST_ASSERT_EQUAL_STRING("", channelFile.channels[0].settings.name);
    TEST_ASSERT_EQUAL_UINT32(presetSlot,
                             RadioInterface::resolveFrequencySlot(config.lora, channelFile.channels[0].settings.name));
}

// A SECONDARY at the stale primary slot is promoted with its own key, not replaced by the default:
// replacing it would silently move the node to the public default channel.
static void test_onConfigChanged_noPrimaryPromotesTheSecondaryWithItsKey()
{
    channels.initDefaults();
    channels.onConfigChanged();
    meshtastic_Channel &ch = channelFile.channels[0];
    ch.role = meshtastic_Channel_Role_SECONDARY;
    strncpy(ch.settings.name, "private", sizeof(ch.settings.name));
    ch.settings.psk.size = 16;
    memset(ch.settings.psk.bytes, 0x5A, ch.settings.psk.size);

    channels.onConfigChanged();

    TEST_ASSERT_EQUAL(0, channels.getPrimaryIndex());
    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_PRIMARY, ch.role);
    TEST_ASSERT_EQUAL_STRING("private", ch.settings.name);
    TEST_ASSERT_EQUAL(16, ch.settings.psk.size);
    TEST_ASSERT_EQUAL_HEX8(0x5A, ch.settings.psk.bytes[0]);
}

// A SECONDARY with no settings must get the default, not be promoted: fixupChannel() disables a settings-less
// slot, so promoting it would leave the table with no PRIMARY again.
static void test_onConfigChanged_noPrimarySettingsLessSecondaryGetsTheDefault()
{
    channels.initDefaults();
    channels.onConfigChanged();
    meshtastic_Channel &ch = channelFile.channels[0];
    ch.role = meshtastic_Channel_Role_SECONDARY;
    ch.has_settings = false;

    channels.onConfigChanged();

    TEST_ASSERT_EQUAL(0, channels.getPrimaryIndex());
    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_PRIMARY, ch.role);
    TEST_ASSERT_TRUE(ch.has_settings);
    TEST_ASSERT_EQUAL(1, ch.settings.psk.size); // the default PSK index
}

// On a fresh install the boot-time clamp runs before initDefaults() fills the channel table. Restoring or fixing
// up slot 0 of the empty table writes getByIndex()'s shared dummy channel instead; with the default key in it,
// every out-of-range channel index resolves to a key, and setCrypto() reads hashes[] past its end
// (test_packet_signing's test_C13 caught this under AddressSanitizer).
static void test_clampLoadedLoraConfig_emptyTableLeavesTheDummyChannelAlone()
{
    dummyChannel = meshtastic_Channel_init_zero;
    dummyChannel.index = -1;
    memset(&channelFile, 0, sizeof(channelFile));
    config.has_lora = true;
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;

    nodeDB->clampLoadedLoraConfig();

    TEST_ASSERT_EQUAL(0, channelFile.channels_count);
    TEST_ASSERT_FALSE(dummyChannel.has_settings);
    TEST_ASSERT_EQUAL(0, dummyChannel.settings.psk.size);
    TEST_ASSERT_LESS_THAN(0, channels.getKey(MAX_NUM_CHANNELS).length);
}

// The default channel restored in place of a disabled slot is not an AEAD channel. A use_aead left on that slot
// would put 0xAE into its hash, so default-channel peers would no longer match it.
static void test_onConfigChanged_noPrimaryRestoredDefaultIsNotAead()
{
    channels.initDefaults();
    channels.onConfigChanged();
    meshtastic_Channel &ch = channelFile.channels[0];
    ch.role = meshtastic_Channel_Role_DISABLED;
    ch.settings.use_aead = true;

    channels.onConfigChanged();

    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_PRIMARY, ch.role);
    TEST_ASSERT_FALSE(ch.settings.use_aead);
    TEST_ASSERT_FALSE(channels.isAEADEnabled(0));
}

static void test_clampConfigLora_customBwTooWideClampedToDefaultBw()
{
    // EU_868 span is 250kHz. A 500kHz custom BW should be clamped to default preset BW.
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    cfg.use_preset = false;
    cfg.bandwidth = 500;
    cfg.spread_factor = 11;
    cfg.coding_rate = 5;

    RadioInterface::clampConfigLora(cfg);

    const RegionInfo *eu868 = getRegion(meshtastic_Config_LoRaConfig_RegionCode_EU_868);
    float expectedBw = modemPresetToBwKHz(eu868->getDefaultPreset(), eu868->wideLora);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, expectedBw, (float)cfg.bandwidth);
}

static void test_clampConfigLora_customBwValidLeftUnchanged()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    cfg.use_preset = false;
    cfg.bandwidth = 125;
    cfg.spread_factor = 12;
    cfg.coding_rate = 8;

    RadioInterface::clampConfigLora(cfg);

    TEST_ASSERT_EQUAL_UINT16(125, cfg.bandwidth);
}

static void test_clampConfigLora_bogusPresetOnUnsetClampedToLongFast()
{
    // UNSET's default preset is LONG_FAST; a value no region offers clamps to it
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    cfg.use_preset = true;
    cfg.modem_preset = (meshtastic_Config_LoRaConfig_ModemPreset)99;

    RadioInterface::clampConfigLora(cfg);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, cfg.modem_preset);
}

static void test_clampConfigLora_unsetRegionKeepsRealPreset()
{
    // The boot-time clamp (NodeDB::loadFromDisk) runs on every boot. While the region is
    // unset it must leave a real preset alone rather than rewriting it to LONG_FAST.
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    cfg.use_preset = true;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO;

    RadioInterface::clampConfigLora(cfg);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO, cfg.modem_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_UNSET, cfg.region);
}

static void test_clampConfigLora_invalidPresetOnLORA24ClampedToDefault()
{
    // LORA_24 uses PROFILE_STD; a bogus preset should clamp to LONG_FAST (first in PRESETS_STD)
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_LORA_24;
    cfg.use_preset = true;
    cfg.modem_preset = (meshtastic_Config_LoRaConfig_ModemPreset)99;

    RadioInterface::clampConfigLora(cfg);

    const RegionInfo *lora24 = getRegion(meshtastic_Config_LoRaConfig_RegionCode_LORA_24);
    TEST_ASSERT_EQUAL(lora24->getDefaultPreset(), cfg.modem_preset);
}

// -----------------------------------------------------------------------
// Region-locked preset swap tests (EU_868 / EU_866 / EU_N_868 trio)
// -----------------------------------------------------------------------

static void test_clampConfigLora_narrowPresetOnEU866SwapsToEUN868()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_EU_866;
    cfg.use_preset = true;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_NARROW_FAST;

    RadioInterface::clampConfigLora(cfg);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_EU_N_868, cfg.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_NARROW_FAST, cfg.modem_preset);
}

static void test_clampConfigLora_litePresetOnEU868SwapsToEU866()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    cfg.use_preset = true;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LITE_SLOW;

    RadioInterface::clampConfigLora(cfg);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_EU_866, cfg.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LITE_SLOW, cfg.modem_preset);
}

static void test_clampConfigLora_eu868PresetOnEUN868SwapsToEU868()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_EU_N_868;
    cfg.use_preset = true;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;

    RadioInterface::clampConfigLora(cfg);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_EU_868, cfg.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, cfg.modem_preset);
}

static void test_clampConfigLora_litePresetOnUSDoesNotSwap()
{
    // Previous region is not one of the swappable trio, so the preset clamps to the
    // region default instead of swapping regions.
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    cfg.use_preset = true;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LITE_FAST;

    RadioInterface::clampConfigLora(cfg);

    const RegionInfo *us = getRegion(meshtastic_Config_LoRaConfig_RegionCode_US);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, cfg.region);
    TEST_ASSERT_EQUAL(us->getDefaultPreset(), cfg.modem_preset);
}

static void test_clampConfigLora_narrowPresetOnHam125cmDoesNotSwap()
{
    // ITU2_125CM shares the NARROW presets, so they are valid there and nothing changes
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_ITU2_125CM;
    cfg.use_preset = true;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_NARROW_SLOW;

    RadioInterface::clampConfigLora(cfg);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_ITU2_125CM, cfg.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_NARROW_SLOW, cfg.modem_preset);
}

static void test_validateConfigLora_siblingLockedPresetStillFailsValidation()
{
    // Validation (no clamp) must keep failing so callers route into clampConfigLora,
    // which performs the region swap.
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_EU_866;
    cfg.use_preset = true;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_NARROW_FAST;

    TEST_ASSERT_FALSE(RadioInterface::validateConfigLora(cfg));
}

// -----------------------------------------------------------------------
// RegionInfo preset list integrity tests
// -----------------------------------------------------------------------

static void test_presetsStd_hasTenEntries()
{
    // PROFILE_STD should have exactly 10 presets (adds MEDIUM_TURBO to the turbo cluster)
    const RegionInfo *us = getRegion(meshtastic_Config_LoRaConfig_RegionCode_US);
    TEST_ASSERT_EQUAL(10, us->getNumPresets());
    TEST_ASSERT_EQUAL_PTR(PROFILE_STD.presets, us->getAvailablePresets());
}

static void test_presetsEU868_hasSevenEntries()
{
    const RegionInfo *eu = getRegion(meshtastic_Config_LoRaConfig_RegionCode_EU_868);
    TEST_ASSERT_EQUAL(7, eu->getNumPresets());
    TEST_ASSERT_EQUAL_PTR(PROFILE_EU868.presets, eu->getAvailablePresets());
}

static void test_presetsUndef_hasOneEntry()
{
    const RegionInfo *unset = getRegion(meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    TEST_ASSERT_EQUAL(1, unset->getNumPresets());
    TEST_ASSERT_EQUAL_PTR(PROFILE_UNDEF.presets, unset->getAvailablePresets());
}

static void test_defaultPresetIsInAvailablePresets()
{
    // For every region, the defaultPreset must appear in its own availablePresets list
    const RegionInfo *r = regions;
    while (true) {
        bool found = false;
        for (size_t i = 0; i < r->getNumPresets(); i++) {
            if (r->getAvailablePresets()[i] == r->getDefaultPreset()) {
                found = true;
                break;
            }
        }
        char msg[80];
        snprintf(msg, sizeof(msg), "Region %s defaultPreset not in availablePresets", r->name);
        TEST_ASSERT_TRUE_MESSAGE(found, msg);

        if (r->code == meshtastic_Config_LoRaConfig_RegionCode_UNSET)
            break; // UNSET is the sentinel, stop after it
        r++;
    }
}

static void test_regionFieldsAreSane()
{
    // Basic sanity check: all regions have freqEnd > freqStart and a non-null name
    const RegionInfo *r = regions;
    while (true) {
        char msg[80];
        snprintf(msg, sizeof(msg), "Region %s: freqEnd must be > freqStart", r->name);
        TEST_ASSERT_TRUE_MESSAGE(r->freqEnd > r->freqStart, msg);
        TEST_ASSERT_NOT_NULL(r->name);
        TEST_ASSERT_TRUE_MESSAGE(r->getNumPresets() > 0, "numPresets must be > 0");
        TEST_ASSERT_NOT_NULL(r->getAvailablePresets());

        if (r->code == meshtastic_Config_LoRaConfig_RegionCode_UNSET)
            break;
        r++;
    }
}

// The invariants the deleted shadow table asserted, run over the real region table. A wrong
// profile or region entry fails here; the synthetic table could not see it.
static void test_regionTable_profileInvariants()
{
    const RegionInfo *r = regions;
    while (true) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Region %s profile invariants", r->name);

        TEST_ASSERT_NOT_NULL_MESSAGE(r->profile, msg);
        TEST_ASSERT_TRUE_MESSAGE(r->profile->spacing >= 0.0f, msg);
        TEST_ASSERT_TRUE_MESSAGE(r->profile->padding >= 0.0f, msg);
        if (r->profile->spacing > 0.0f)
            TEST_ASSERT_TRUE_MESSAGE(r->profile->padding > 0.0f, msg);
        if (r->profile->licensedOnly) {
            TEST_ASSERT_FALSE_MESSAGE(r->profile->audioPermitted, msg);
            TEST_ASSERT_TRUE_MESSAGE(r->overrideSlot > 0, msg);
        }

        bool defaultFound = false;
        for (size_t i = 0; i < r->getNumPresets(); i++)
            if (r->getAvailablePresets()[i] == r->getDefaultPreset())
                defaultFound = true;
        TEST_ASSERT_TRUE_MESSAGE(defaultFound, msg);

        if (r->code == meshtastic_Config_LoRaConfig_RegionCode_UNSET)
            break;
        r++;
    }
}

static void test_onlyLORA24HasWideLora()
{
    // Verify that LORA_24 is the only region with wideLora=true
    const RegionInfo *r = regions;
    while (true) {
        char msg[80];
        if (r->code == meshtastic_Config_LoRaConfig_RegionCode_LORA_24) {
            snprintf(msg, sizeof(msg), "Region %s should have wideLora=true", r->name);
            TEST_ASSERT_TRUE_MESSAGE(r->wideLora, msg);
        } else {
            snprintf(msg, sizeof(msg), "Region %s should have wideLora=false", r->name);
            TEST_ASSERT_FALSE_MESSAGE(r->wideLora, msg);
        }

        if (r->code == meshtastic_Config_LoRaConfig_RegionCode_UNSET)
            break;
        r++;
    }
}

// -----------------------------------------------------------------------
// RadioInterface::frequencySlotCount() on real region tables
// -----------------------------------------------------------------------

// EU_868 fits exactly one 250 kHz LONG_FAST channel, and EU_866's PROFILE_LITE carries non-zero spacing and
// padding (0.4 + 2*0.0375 MHz around a 125 kHz LITE_FAST channel: 2.4 / 0.6 = 4 slots). A change to the spacing
// or padding terms of the slot formula moves the EU_866 count; US/LONG_FAST = 104 is pinned in test_mesh_beacon.
static void test_frequencySlotCount_realRegions()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.use_preset = true;

    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    TEST_ASSERT_EQUAL_UINT32(104, RadioInterface::frequencySlotCount(cfg));

    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    TEST_ASSERT_EQUAL_UINT32(1, RadioInterface::frequencySlotCount(cfg));

    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_EU_866;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LITE_FAST;
    TEST_ASSERT_EQUAL_UINT32(4, RadioInterface::frequencySlotCount(cfg));
}

// -----------------------------------------------------------------------
// handleSetConfig fromOthers dispatch tests
// -----------------------------------------------------------------------

// AdminModuleTestShim comes from test/support - the friend seam AdminModule.h declares.
static AdminModuleTestShim *testAdmin;
static NodeDB *savedNodeDB;
static NodeDB *replacementNodeDB;
static NodeInfoModule *savedNodeInfoModule;
static meshtastic_DeviceState savedDeviceState;
static meshtastic_User savedOwner;
static meshtastic_LocalConfig savedConfig;
static meshtastic_ChannelFile savedChannelFile;
// Only the ham dispatcher test installs a router (allocErrorResponse() allocates through it).
// Saved/torn down for every test so a failed assertion's longjmp cannot leave one dangling.
static Router *savedRouter;
static Router *hamMockRouter;

// Called from setUp/tearDown for every test, not opted into by a handful. A shared NodeDB plus
// unrestored config/owner/devicestate/channelFile means each test inherits whatever its
// predecessors left, and the admin handlers under test write all four.
static void replaceAdminRadioGlobals()
{
    savedNodeDB = nodeDB;
    savedNodeInfoModule = nodeInfoModule;
    savedRouter = router;
    savedDeviceState = devicestate;
    savedOwner = owner;
    savedConfig = config;
    savedChannelFile = channelFile;
    // Drop the persisted node database first: NodeDB's constructor reloads it, so without this the
    // "own NodeDB" is seeded with every node its predecessors left on disk - the per-suite sandbox
    // is the boundary against the *next* suite, not against earlier tests in this one. Observed
    // without it: getOrCreateMeshNode() eventually returns NULL, which it only does when the DB is
    // at MAX_NUM_NODES with no evictable (non-favorite/ignored/verified) candidate, and the test
    // that happens to run last fails. The exact accumulation path is not yet pinned down.
    FSCom.remove(nodeDatabaseFileName);
    replacementNodeDB = new NodeDB();
    nodeDB = replacementNodeDB;
}

// Defined with the crypto stub below; tearDown must undo an install even when a failed assertion
// longjmped out of the test body before it could.
static void dropRestoreCryptoStub();

static void restoreAdminRadioGlobals()
{
    dropRestoreCryptoStub();
    nodeInfoModule = savedNodeInfoModule;
    nodeDB = savedNodeDB;
    router = savedRouter;
    delete hamMockRouter;
    hamMockRouter = nullptr;
    delete replacementNodeDB;
    replacementNodeDB = nullptr;
    devicestate = savedDeviceState;
    owner = savedOwner;
    config = savedConfig;
    channelFile = savedChannelFile;
    initRegion();
}

static void installEncryptedAndAdminChannels()
{
    channels.initDefaults();
    meshtastic_Channel admin = meshtastic_Channel_init_zero;
    admin.index = 1;
    admin.role = meshtastic_Channel_Role_SECONDARY;
    admin.has_settings = true;
    strncpy(admin.settings.name, Channels::adminChannel, sizeof(admin.settings.name));
    admin.settings.psk.size = 16;
    memset(admin.settings.psk.bytes, 0xA5, admin.settings.psk.size);
    channels.setChannel(admin);

    meshtastic_Channel secondary = meshtastic_Channel_init_zero;
    secondary.index = 2;
    secondary.role = meshtastic_Channel_Role_SECONDARY;
    secondary.has_settings = true;
    strncpy(secondary.settings.name, "private", sizeof(secondary.settings.name));
    secondary.settings.psk.size = 32;
    memset(secondary.settings.psk.bytes, 0x5A, secondary.settings.psk.size);
    channels.setChannel(secondary);
}

static void assertLicensedChannelsSanitized()
{
    TEST_ASSERT_EQUAL(0, channels.getByIndex(0).settings.psk.size);
    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_DISABLED, channels.getByIndex(1).role);
    TEST_ASSERT_EQUAL(0, channels.getByIndex(1).settings.psk.size);
    TEST_ASSERT_EQUAL(0, channels.getByIndex(2).settings.psk.size);
}

static void test_handleSetOwner_persistsLicensedChannelSanitation()
{
    owner = meshtastic_User_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    installEncryptedAndAdminChannels();

    meshtastic_User licensed = meshtastic_User_init_zero;
    licensed.is_licensed = true;
    testAdmin->deferSaves();
    nodeInfoModule = reinterpret_cast<NodeInfoModule *>(1); // reloadOwner(false) only checks presence
    testAdmin->handleSetOwner(licensed);

    TEST_ASSERT_TRUE(testAdmin->savedSegments() & SEGMENT_CHANNELS);
    assertLicensedChannelsSanitized();

    uint8_t encoded[meshtastic_ChannelFile_size];
    const size_t encodedSize = pb_encode_to_bytes(encoded, sizeof(encoded), &meshtastic_ChannelFile_msg, &channelFile);
    TEST_ASSERT_GREATER_THAN(0, encodedSize);
    meshtastic_ChannelFile reloaded = meshtastic_ChannelFile_init_zero;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(encoded, encodedSize, &meshtastic_ChannelFile_msg, &reloaded));
    channelFile = reloaded;
    assertLicensedChannelsSanitized();
    TEST_ASSERT_FALSE_MESSAGE(channels.ensureLicensedOperation(), "sanitized reload must not trigger another persistence write");
}

// -----------------------------------------------------------------------
// handleSetHamMode() name assembly: the ham long_name rides behind the call
// sign with the "//" separator hams already use on the air.
// -----------------------------------------------------------------------

// Licensing a node touches channels, the NodeDB and the owner struct; an UNSET region keeps the
// keygen/identity-migration path out of these name-only assertions.
static void primeHamModeTest()
{
    owner = meshtastic_User_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    channels.initDefaults();
    nodeInfoModule = reinterpret_cast<NodeInfoModule *>(1); // reloadOwner(false) only checks presence
    testAdmin->deferSaves();
}

static void test_handleSetHamMode_appendsLongNameToCallSign()
{
    primeHamModeTest();

    meshtastic_HamParameters p = meshtastic_HamParameters_init_zero;
    strncpy(p.call_sign, "KD2ABC", sizeof(p.call_sign) - 1);
    strncpy(p.short_name, "ABC", sizeof(p.short_name) - 1);
    strncpy(p.long_name, "Attic Heltec", sizeof(p.long_name) - 1);
    TEST_ASSERT_TRUE(testAdmin->handleSetHamMode(p));

    TEST_ASSERT_EQUAL_STRING("KD2ABC//Attic Heltec", owner.long_name);
    TEST_ASSERT_EQUAL_STRING("ABC", owner.short_name);
    TEST_ASSERT_TRUE(owner.is_licensed);
}

// The widest pair the proto can carry (7 + 2 + 14) still has to arrive whole, or the operator
// silently loses the tail of the name they typed.
static void test_handleSetHamMode_widestPairSurvivesTheLongNameCap()
{
    primeHamModeTest();

    meshtastic_HamParameters p = meshtastic_HamParameters_init_zero;
    strncpy(p.call_sign, "KD2ABCD", sizeof(p.call_sign) - 1);
    strncpy(p.long_name, "Attic Heltec 3", sizeof(p.long_name) - 1);
    TEST_ASSERT_TRUE(testAdmin->handleSetHamMode(p));

    TEST_ASSERT_EQUAL_STRING("KD2ABCD//Attic Heltec 3", owner.long_name);
    TEST_ASSERT_LESS_OR_EQUAL(MAX_LONG_NAME_BYTES, strlen(owner.long_name));
}

static void test_handleSetHamMode_omittedLongNameKeepsCallSignAlone()
{
    primeHamModeTest();

    meshtastic_HamParameters p = meshtastic_HamParameters_init_zero;
    strncpy(p.call_sign, "KD2ABC", sizeof(p.call_sign) - 1);
    testAdmin->handleSetHamMode(p);

    TEST_ASSERT_EQUAL_STRING("KD2ABC", owner.long_name);
    TEST_ASSERT_TRUE(owner.is_licensed);
}

// long_name is optional both ways a client can leave it empty: a whitespace-only one is dropped
// (no dangling "//" on the air) instead of costing the operator the whole licensing request.
static void test_handleSetHamMode_blankLongNameIsIgnoredNotRejected()
{
    primeHamModeTest();

    meshtastic_HamParameters p = meshtastic_HamParameters_init_zero;
    strncpy(p.call_sign, "KD2ABC", sizeof(p.call_sign) - 1);
    strncpy(p.long_name, "   ", sizeof(p.long_name) - 1);
    testAdmin->handleSetHamMode(p);

    TEST_ASSERT_EQUAL_STRING("KD2ABC", owner.long_name);
    TEST_ASSERT_TRUE(owner.is_licensed);
}

// The call sign is required, unlike the two optional name fields: an empty one would license a
// node that never identifies itself, and once a long_name is set it would compose to a dangling
// "//Attic Heltec".
static void test_handleSetHamMode_blankCallSignIsRejected()
{
    primeHamModeTest();

    meshtastic_HamParameters missing = meshtastic_HamParameters_init_zero;
    strncpy(missing.long_name, "Attic Heltec", sizeof(missing.long_name) - 1);
    TEST_ASSERT_FALSE(testAdmin->handleSetHamMode(missing));

    TEST_ASSERT_EQUAL_STRING("", owner.long_name);
    TEST_ASSERT_FALSE(owner.is_licensed);

    primeHamModeTest();

    meshtastic_HamParameters whitespace = meshtastic_HamParameters_init_zero;
    strncpy(whitespace.call_sign, "   ", sizeof(whitespace.call_sign) - 1);
    TEST_ASSERT_FALSE(testAdmin->handleSetHamMode(whitespace));

    TEST_ASSERT_EQUAL_STRING("", owner.long_name);
    TEST_ASSERT_FALSE(owner.is_licensed);
}

// short_name is optional too, so a blank one keeps whatever the node was already called instead of
// blanking it - licensing the node must not cost the operator their existing short name.
static void test_handleSetHamMode_blankShortNameKeepsTheExistingOne()
{
    for (const char *blank : {"", "  "}) {
        primeHamModeTest();
        strncpy(owner.short_name, "OLD", sizeof(owner.short_name) - 1);

        meshtastic_HamParameters p = meshtastic_HamParameters_init_zero;
        strncpy(p.call_sign, "KD2ABC", sizeof(p.call_sign) - 1);
        strncpy(p.short_name, blank, sizeof(p.short_name) - 1);
        TEST_ASSERT_TRUE(testAdmin->handleSetHamMode(p));

        TEST_ASSERT_EQUAL_STRING("OLD", owner.short_name);
        TEST_ASSERT_EQUAL_STRING("KD2ABC", owner.long_name);
        TEST_ASSERT_TRUE(owner.is_licensed);
    }
}

// A rejection has to reach the client, not just the log: allocErrorResponse() builds the reply
// through the router, so this is the one ham test that needs one.
class HamModeMockRouter : public Router
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }
};

// Pull the Routing error out of the ack/nak a handler queued in myReply.
static bool decodeRoutingError(meshtastic_MeshPacket *reply, meshtastic_Routing_Error &out)
{
    if (!reply || reply->which_payload_variant != meshtastic_MeshPacket_decoded_tag)
        return false;
    if (reply->decoded.portnum != meshtastic_PortNum_ROUTING_APP)
        return false;
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    if (!pb_decode_from_bytes(reply->decoded.payload.bytes, reply->decoded.payload.size, &meshtastic_Routing_msg, &routing))
        return false;
    if (routing.which_variant != meshtastic_Routing_error_reason_tag)
        return false;
    out = routing.error_reason;
    return true;
}

// Handler-level rejection is invisible to a want_response client on its own: with no reply queued,
// handleReceivedProtobuf() falls through to its generic "ACK" and answers Routing_Error_NONE, so the
// app reports ham mode as enabled on a node that changed nothing. The dispatcher has to say
// BAD_REQUEST before that fallback runs.
static void test_handleSetHamMode_blankCallSignRepliesBadRequest()
{
    primeHamModeTest();
    hamMockRouter = new HamModeMockRouter();
    router = hamMockRouter;

    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_set_ham_mode_tag;
    strncpy(m.set_ham_mode.long_name, "Attic Heltec", sizeof(m.set_ham_mode.long_name) - 1);

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = 0; // local client, so the passkey gate is bypassed and the switch body runs
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.want_response = true;
    testAdmin->handleReceivedProtobuf(mp, &m);

    meshtastic_Routing_Error err = meshtastic_Routing_Error_NONE;
    TEST_ASSERT_TRUE_MESSAGE(decodeRoutingError(testAdmin->reply(), err), "a rejected request must queue an error reply");
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_BAD_REQUEST, err);
    TEST_ASSERT_FALSE(owner.is_licensed);
    testAdmin->drainReply();
}

// The other half of the pair: an accepted request still answers Routing_Error_NONE. Asserting both
// sides is the point - NONE is what the rejection path used to borrow, so a test that only checked
// the reject case could pass against a handler that answered NONE to everything.
static void test_handleSetHamMode_acceptedRequestAcksSuccess()
{
    primeHamModeTest();
    hamMockRouter = new HamModeMockRouter();
    router = hamMockRouter;

    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_set_ham_mode_tag;
    strncpy(m.set_ham_mode.call_sign, "KD2ABC", sizeof(m.set_ham_mode.call_sign) - 1);
    strncpy(m.set_ham_mode.long_name, "Attic Heltec", sizeof(m.set_ham_mode.long_name) - 1);

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = 0;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.want_response = true;
    testAdmin->handleReceivedProtobuf(mp, &m);

    meshtastic_Routing_Error err = meshtastic_Routing_Error_BAD_REQUEST;
    TEST_ASSERT_TRUE_MESSAGE(decodeRoutingError(testAdmin->reply(), err), "want_response must be answered");
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, err);
    TEST_ASSERT_EQUAL_STRING("KD2ABC//Attic Heltec", owner.long_name);
    TEST_ASSERT_TRUE(owner.is_licensed);
    testAdmin->drainReply();
}

// On meshtasticd FSCom is the host filesystem, so delete_file_request refuses a ".." component. With no
// reply queued that refusal fell through to the generic ACK, and the client was told Routing_Error_NONE.
static void test_deleteFileRequest_unsafePathRepliesBadRequest()
{
    hamMockRouter = new HamModeMockRouter(); // allocErrorResponse() goes through the router
    router = hamMockRouter;

    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_delete_file_request_tag;
    strncpy(m.delete_file_request, "../outside", sizeof(m.delete_file_request) - 1);

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = 0;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.want_response = true;
    testAdmin->handleReceivedProtobuf(mp, &m);

    meshtastic_Routing_Error err = meshtastic_Routing_Error_NONE;
    TEST_ASSERT_TRUE_MESSAGE(decodeRoutingError(testAdmin->reply(), err), "a refused delete must queue an error reply");
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_BAD_REQUEST, err);
    testAdmin->drainReply();
}

// The LORA_24 gate in handleReceivedProtobuf must ask the interface the router actually holds. It used
// to ask RadioLibInterface::instance, which is null for any interface that is not a local RadioLib chip
// (meshtasticd's transparent radio drives another node's chip), so LORA_24 was refused there even when
// the radio behind it does 2.4 GHz.
class WideLoraGateRadio : public RadioInterface
{
  public:
    explicit WideLoraGateRadio(bool wide) : wide(wide) {}
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }
    uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) override { return 100; }
    bool wideLora() override { return wide; }

  private:
    bool wide;
};

// Send set_config{region LORA_24} from a local client through a router whose interface reports
// `radioIsWide`, and return the Routing error the dispatcher answered with.
static meshtastic_Routing_Error setLora24Through(bool radioIsWide)
{
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    initRegion();
    testAdmin->deferSaves();
    hamMockRouter = new HamModeMockRouter();
    hamMockRouter->addInterface(std::unique_ptr<RadioInterface>(new WideLoraGateRadio(radioIsWide)));
    router = hamMockRouter;

    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_set_config_tag;
    m.set_config.which_payload_variant = meshtastic_Config_lora_tag;
    m.set_config.payload_variant.lora.region = meshtastic_Config_LoRaConfig_RegionCode_LORA_24;
    m.set_config.payload_variant.lora.use_preset = true;
    m.set_config.payload_variant.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = 0;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.want_response = true;
    testAdmin->handleReceivedProtobuf(mp, &m);

    meshtastic_Routing_Error err = meshtastic_Routing_Error_MAX_RETRANSMIT; // neither answer the test expects
    TEST_ASSERT_TRUE_MESSAGE(decodeRoutingError(testAdmin->reply(), err), "want_response must be answered");
    testAdmin->drainReply();
    return err;
}

static void test_setConfig_lora24_acceptedWhenTheRouterInterfaceDoes2_4GHz()
{
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, setLora24Through(true));
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_LORA_24, config.lora.region);
}

// The fail-closed half: an interface without 2.4 GHz still gets BAD_REQUEST and keeps its region.
static void test_setConfig_lora24_rejectedWhenTheRouterInterfaceCannot()
{
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_BAD_REQUEST, setLora24Through(false));
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, config.lora.region);
}

// A PKC admin request with want_ack and no want_response is answered by the module's ROUTING reply in place
// of the ACK. That reply must still encode: PKC never wraps a ROUTING packet, so a reply left marked
// pki_encrypted fails perhapsEncode and the sender hears nothing.
static void expectPkcAdminRoutingReplyEncodes(meshtastic_AdminMessage &m)
{
    static constexpr NodeNum REMOTE_ADMIN = 0x0B0B0B0B;
    myNodeInfo.my_node_num = 0x0A0A0A0A;
    channels.initDefaults();
    channels.onConfigChanged();
    config.security.admin_key_count = 1;
    config.security.admin_key[0].size = 32;
    memset(config.security.admin_key[0].bytes, 0xAA, 32);

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = REMOTE_ADMIN;
    mp.to = myNodeInfo.my_node_num;
    mp.id = 0x5151;
    mp.channel = 0; // a PKC packet arrives with channel hash 0, which resolves to the primary channel
    mp.want_ack = true;
    mp.pki_encrypted = true;
    mp.public_key.size = 32;
    memset(mp.public_key.bytes, 0xAA, 32);
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.want_response = false;
    meshtastic_AdminMessage session = meshtastic_AdminMessage_init_zero;
    testAdmin->setPassKey(&session); // a state-changing request must carry a live session key
    m.session_passkey = session.session_passkey;
    testAdmin->handleReceivedProtobuf(mp, &m);

    meshtastic_MeshPacket *reply = testAdmin->reply();
    TEST_ASSERT_NOT_NULL_MESSAGE(reply, "the request must queue a routing reply");
    TEST_ASSERT_EQUAL(meshtastic_PortNum_ROUTING_APP, reply->decoded.portnum);
    meshtastic_Routing_Error err = meshtastic_Routing_Error_NONE;
    TEST_ASSERT_TRUE(decodeRoutingError(reply, err));
    TEST_ASSERT_NOT_EQUAL_MESSAGE(meshtastic_Routing_Error_ADMIN_BAD_SESSION_KEY, err, "the request must pass the session gate");
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Routing_Error_NONE, perhapsEncode(reply), "the routing reply was dropped at encode");
    testAdmin->drainReply();
}

static void test_pkcAdminBadRequest_replyEncodes()
{
    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_get_channel_request_tag;
    m.get_channel_request = MAX_NUM_CHANNELS + 2; // out of range, so the handler answers BAD_REQUEST
    expectPkcAdminRoutingReplyEncodes(m);
}

static void test_pkcAdminBackupPreferencesReply_encodes()
{
    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_backup_preferences_tag;
    m.backup_preferences = meshtastic_AdminMessage_BackupLocation_FLASH;
    expectPkcAdminRoutingReplyEncodes(m);
}

// The legacy admin channel authorizes whoever holds its PSK. A PKI DM decodes as channel index 0, so with the
// primary channel named "admin" the name check used to accept a PKI DM from any key, ahead of the admin-key check,
// and that node could read and change the configuration. The name now counts only for channel-encrypted packets.
static meshtastic_Routing_Error remoteOwnerRequestOnAdminPrimary(bool pkiEncrypted, bool &adminReply)
{
    static constexpr NodeNum REMOTE = 0x0C0C0C0C;
    myNodeInfo.my_node_num = 0x0A0A0A0A;
    channels.initDefaults();
    strncpy(channels.getByIndex(0).settings.name, Channels::adminChannel, sizeof(channels.getByIndex(0).settings.name) - 1);
    channels.onConfigChanged();
    config.security.admin_channel_enabled = true;
    config.security.admin_key_count = 1;
    config.security.admin_key[0].size = 32;
    memset(config.security.admin_key[0].bytes, 0xAA, 32);

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = REMOTE;
    mp.to = myNodeInfo.my_node_num;
    mp.id = 0x5252;
    mp.channel = 0;
    mp.pki_encrypted = pkiEncrypted;
    if (pkiEncrypted) {
        mp.public_key.size = 32;
        memset(mp.public_key.bytes, 0xCC, 32); // not the admin key
    }
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.want_response = true;
    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_get_owner_request_tag;
    m.get_owner_request = true;
    testAdmin->handleReceivedProtobuf(mp, &m);

    meshtastic_MeshPacket *reply = testAdmin->reply();
    TEST_ASSERT_NOT_NULL_MESSAGE(reply, "the request must be answered");
    adminReply = reply->decoded.portnum == meshtastic_PortNum_ADMIN_APP;
    meshtastic_Routing_Error err = meshtastic_Routing_Error_NONE;
    if (!adminReply)
        TEST_ASSERT_TRUE(decodeRoutingError(reply, err));
    testAdmin->drainReply();
    config.security.admin_channel_enabled = false;
    channels.initDefaults(); // later tests expect the default primary name
    channels.onConfigChanged();
    return err;
}

static void test_adminChannelName_doesNotAuthorizeAPkiDm()
{
    bool adminReply = true;
    const meshtastic_Routing_Error err = remoteOwnerRequestOnAdminPrimary(true, adminReply);
    TEST_ASSERT_FALSE_MESSAGE(adminReply, "a PKI DM from a key that is not an admin key must not be served");
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_ADMIN_PUBLIC_KEY_UNAUTHORIZED, err);
}

static void test_adminChannelName_stillAuthorizesChannelTraffic()
{
    bool adminReply = false;
    remoteOwnerRequestOnAdminPrimary(false, adminReply);
    TEST_ASSERT_TRUE_MESSAGE(adminReply, "legacy admin over the channel keeps working");
}

static void test_bootDefense_sanitizesStaleLicensedChannelsOnce()
{
    owner = meshtastic_User_init_zero;
    owner.is_licensed = true;
    installEncryptedAndAdminChannels();

    TEST_ASSERT_TRUE(channels.ensureLicensedOperation());
    assertLicensedChannelsSanitized();
    TEST_ASSERT_FALSE_MESSAGE(channels.ensureLicensedOperation(), "boot sanitation must be idempotent");
}

static void test_restorePreferences_sanitizesLicensedBackupBeforeReturn()
{
    NodeDB *savedNodeDB = nodeDB;
    nodeDB = new NodeDB();
    const meshtastic_DeviceState savedDeviceState = devicestate;
    const meshtastic_ChannelFile savedChannelFile = channelFile;

    owner = meshtastic_User_init_zero;
    owner.is_licensed = true;
    installEncryptedAndAdminChannels();
    TEST_ASSERT_TRUE(nodeDB->backupPreferences(meshtastic_AdminMessage_BackupLocation_FLASH));

    owner.is_licensed = false;
    channels.initDefaults();
    TEST_ASSERT_TRUE(
        nodeDB->restorePreferences(meshtastic_AdminMessage_BackupLocation_FLASH, SEGMENT_DEVICESTATE | SEGMENT_CHANNELS));
    TEST_ASSERT_TRUE(owner.is_licensed);
    assertLicensedChannelsSanitized();
    TEST_ASSERT_FALSE_MESSAGE(channels.ensureLicensedOperation(), "restored licensed channels must remain sanitized");

    devicestate = savedDeviceState;
    channelFile = savedChannelFile;
    nodeDB->saveToDisk(SEGMENT_DEVICESTATE | SEGMENT_CHANNELS);
    FSCom.remove(backupFileName);
    delete nodeDB;
    nodeDB = savedNodeDB;
}

static meshtastic_Config makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode region, bool usePreset,
                                           meshtastic_Config_LoRaConfig_ModemPreset preset)
{
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_lora_tag;
    c.payload_variant.lora.region = region;
    c.payload_variant.lora.use_preset = usePreset;
    c.payload_variant.lora.modem_preset = preset;
    return c;
}

static void test_handleSetConfig_persistsLicensedFirstRegionIdentity()
{
    owner = meshtastic_User_init_zero;
    owner.is_licensed = true;
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    initRegion();

    testAdmin->deferSaves();
    const meshtastic_Config c =
        makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, true, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    testAdmin->handleSetConfig(c, false);

    const int expectedSegments = SEGMENT_CONFIG | SEGMENT_MODULECONFIG | SEGMENT_DEVICESTATE | SEGMENT_NODEDATABASE;
    TEST_ASSERT_EQUAL_INT(expectedSegments, testAdmin->savedSegments());
    TEST_ASSERT_EQUAL(32, config.security.private_key.size);
    TEST_ASSERT_EQUAL(32, owner.public_key.size);
}

// Unlicensed twin of the test above. Without the re-derivation the node signs broadcasts every receiver
// drops (verifyFirstContactNodeInfo: crc32(user.public_key) != from).
static void test_handleSetConfig_persistsUnlicensedFirstRegionIdentity()
{
    owner = meshtastic_User_init_zero;
    owner.is_licensed = false;
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    initRegion();

    testAdmin->deferSaves();
    const meshtastic_Config c =
        makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, true, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    testAdmin->handleSetConfig(c, false);

    const int expectedSegments = SEGMENT_CONFIG | SEGMENT_MODULECONFIG | SEGMENT_DEVICESTATE | SEGMENT_NODEDATABASE;
    TEST_ASSERT_EQUAL_INT(expectedSegments, testAdmin->savedSegments());
    TEST_ASSERT_EQUAL(32, config.security.private_key.size);
    TEST_ASSERT_EQUAL(32, config.security.public_key.size);
    TEST_ASSERT_EQUAL(32, owner.public_key.size);
    // The invariant: a node's mesh address is derived from its identity key.
    TEST_ASSERT_EQUAL_UINT32(crc32Buffer(config.security.public_key.bytes, config.security.public_key.size),
                             nodeDB->getNodeNum());
}

#if !MESHTASTIC_EXCLUDE_GPS && defined(ARCH_PORTDUINO)
// Puts the node on oldRegion with a GPS that is installed but disabled, saves a LoRa config for newRegion/newPreset through
// handleSetConfig, and returns whether the GPS came back on. A disabled GPS is what both the unset-region hold and a failed
// boot probe leave behind, so the save cannot tell them apart except by the old region.
static bool gpsEnabledAfterLoraSave(meshtastic_Config_LoRaConfig_RegionCode oldRegion,
                                    meshtastic_Config_LoRaConfig_RegionCode newRegion,
                                    meshtastic_Config_LoRaConfig_ModemPreset newPreset)
{
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = oldRegion;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_ENABLED;
    initRegion();

    if (!powerMon) {
        powerMonInit();
        installedPowerMon = true;
    }
    gps.reset(new GpsTestShim());
    gps->disable();
    TEST_ASSERT_FALSE_MESSAGE(gps->isEnabled(), "precondition: the GPS starts disabled");

    testAdmin->deferSaves();
    testAdmin->handleSetConfig(makeLoraSetConfig(newRegion, true, newPreset), false);
    return gps->isEnabled();
}

// Under test: the GPS re-enable in AdminModule::handleSetConfig's LoRa branch.
// Why: a LoRa save may bring back the GPS that an unset region held off, but a GPS that the boot probe gave up on is
// disabled too, and re-enabling it re-runs the probe, which busy-waits in the main loop and starves the radio thread.
// Regression guarded: every LoRa save, preset changes included, re-enabled a disabled GPS.
static void test_handleSetConfig_firstRegionBringsBackTheGps()
{
    TEST_ASSERT_TRUE(gpsEnabledAfterLoraSave(meshtastic_Config_LoRaConfig_RegionCode_UNSET,
                                             meshtastic_Config_LoRaConfig_RegionCode_US,
                                             meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST));
}

static void test_handleSetConfig_presetChangeLeavesADisabledGpsOff()
{
    TEST_ASSERT_FALSE(gpsEnabledAfterLoraSave(meshtastic_Config_LoRaConfig_RegionCode_US,
                                              meshtastic_Config_LoRaConfig_RegionCode_US,
                                              meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST));
}

static void test_handleSetConfig_regionChangeLeavesADisabledGpsOff()
{
    TEST_ASSERT_FALSE(gpsEnabledAfterLoraSave(meshtastic_Config_LoRaConfig_RegionCode_US,
                                              meshtastic_Config_LoRaConfig_RegionCode_EU_868,
                                              meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST));
}
#endif

static void test_handleSetConfig_fromOthers_invalidPresetRejected()
{
    // Baseline is not the region default (LONG_FAST), so a clamp cannot pass for a rejection
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    initRegion();

    // Build an admin set_config with an invalid preset for EU_868
    meshtastic_Config c = makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode_EU_868, true,
                                            meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO);

    testAdmin->handleSetConfig(c, true); // fromOthers = true

    // fromOthers=true: invalid preset should be rejected, old preset preserved
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, config.lora.modem_preset);
}

static void test_handleSetConfig_fromLocal_invalidPresetClamped()
{
    // Baseline is not the region default (LONG_FAST), so a rejection cannot pass for a clamp
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    initRegion();

    // Build an admin set_config with an invalid preset for EU_868
    meshtastic_Config c = makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode_EU_868, true,
                                            meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO);

    testAdmin->handleSetConfig(c, false); // fromOthers = false (local client)

    // fromOthers=false: invalid preset should be clamped to the region's default
    const RegionInfo *eu868 = getRegion(meshtastic_Config_LoRaConfig_RegionCode_EU_868);
    TEST_ASSERT_EQUAL(eu868->getDefaultPreset(), config.lora.modem_preset);
}

static void test_handleSetConfig_fromOthers_validPresetAccepted()
{
    // Set up baseline
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    initRegion();

    // Build an admin set_config with a valid preset for EU_868
    meshtastic_Config c = makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode_EU_868, true,
                                            meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST);

    testAdmin->handleSetConfig(c, true); // fromOthers = true

    // Valid preset should be accepted regardless of fromOthers
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, config.lora.modem_preset);
}

static void test_handleSetConfig_fromOthers_invalidChannelNumFullyRejected()
{
    // Rejecting a remote config must reject ALL of it: an invalid channel_num must not
    // leak into config.lora alongside the restored region/preset.
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.channel_num = 0;
    initRegion();

    meshtastic_Config c =
        makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, true, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    c.payload_variant.lora.channel_num = 5000; // far beyond US slot count

    testAdmin->handleSetConfig(c, true); // fromOthers = true

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, config.lora.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, config.lora.modem_preset);
    TEST_ASSERT_EQUAL_UINT32(0, config.lora.channel_num);
}

// clampBandwidthCode: an unset (0) bandwidth code maps to the default; any other code is left as-is.
static void test_clampBandwidthCode_zeroMapsToDefaultOthersUnchanged()
{
    TEST_ASSERT_NOT_EQUAL_UINT16(0, clampBandwidthCode(0)); // the point of the fix: 0 must not stay 0
    TEST_ASSERT_EQUAL_UINT16(bwKHzToCode(LORA_BW_DEFAULT_KHZ), clampBandwidthCode(0));
    TEST_ASSERT_EQUAL_UINT16(250, clampBandwidthCode(250));
    TEST_ASSERT_EQUAL_UINT16(125, clampBandwidthCode(125));
    TEST_ASSERT_EQUAL_UINT16(31, clampBandwidthCode(31));
}

// A custom (non-preset) config that leaves bandwidth at its proto zero-value must not persist as 0.
// Pre-fix it slipped past validateConfigLora() and the radio silently ran at the default while
// get_config still reported bandwidth 0. It is now coerced to the default code on ingest.
static void test_handleSetConfig_fromLocal_customBandwidthZeroClampedToDefault()
{
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    initRegion();

    meshtastic_Config c =
        makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, false, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    c.payload_variant.lora.spread_factor = 11;
    c.payload_variant.lora.coding_rate = 5;
    c.payload_variant.lora.bandwidth = 0; // the footgun: unset custom bandwidth

    testAdmin->handleSetConfig(c, false); // fromOthers = false (local client)

    TEST_ASSERT_FALSE(config.lora.use_preset);
    TEST_ASSERT_NOT_EQUAL_UINT16(0, config.lora.bandwidth); // must not persist as 0
    TEST_ASSERT_EQUAL_UINT16(bwKHzToCode(LORA_BW_DEFAULT_KHZ), config.lora.bandwidth);
}

// Remote admin (fromOthers) is subject to the same ingest clamp: a custom bandwidth 0 from another
// node is normalized to the default rather than persisted as 0 (it does not weaken the wholesale
// rejection of configs that actually fail validation - a 0 bandwidth already passed validation).
static void test_handleSetConfig_fromOthers_customBandwidthZeroClampedToDefault()
{
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    initRegion();

    meshtastic_Config c =
        makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, false, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    c.payload_variant.lora.spread_factor = 11;
    c.payload_variant.lora.coding_rate = 5;
    c.payload_variant.lora.bandwidth = 0;

    testAdmin->handleSetConfig(c, true); // fromOthers = true

    TEST_ASSERT_FALSE(config.lora.use_preset);
    TEST_ASSERT_EQUAL_UINT16(bwKHzToCode(LORA_BW_DEFAULT_KHZ), config.lora.bandwidth);
}

// In preset mode bandwidth 0 is the norm (the preset supplies it); the ingest clamp must leave it
// untouched so preset configs still read back bandwidth 0.
static void test_handleSetConfig_fromLocal_presetBandwidthZeroLeftUntouched()
{
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    initRegion();

    meshtastic_Config c =
        makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, true, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    c.payload_variant.lora.bandwidth = 0;

    testAdmin->handleSetConfig(c, false);

    TEST_ASSERT_TRUE(config.lora.use_preset);
    TEST_ASSERT_EQUAL_UINT16(0, config.lora.bandwidth);
}

// A custom (non-preset) config with an already-valid bandwidth must be preserved verbatim.
static void test_handleSetConfig_fromLocal_customBandwidthNonZeroPreserved()
{
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    initRegion();

    meshtastic_Config c =
        makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, false, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    c.payload_variant.lora.spread_factor = 11;
    c.payload_variant.lora.coding_rate = 5;
    c.payload_variant.lora.bandwidth = 125;

    testAdmin->handleSetConfig(c, false);

    TEST_ASSERT_FALSE(config.lora.use_preset);
    TEST_ASSERT_EQUAL_UINT16(125, config.lora.bandwidth);
}

// A security-config SET that omits the private key (partial/legacy client editing some other security field)
// must NOT regenerate our keypair: our NodeNum is crc32(public_key), so a new keypair would silently change
// our identity. The existing keypair has to be preserved.
static void test_handleSetConfig_security_preservesKeypairWhenPrivateOmitted()
{
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.security.private_key.size = 32;
    memset(config.security.private_key.bytes, 0x11, 32);
    config.security.public_key.size = 32;
    memset(config.security.public_key.bytes, 0x22, 32);

    // Incoming SET carries no private/public key, just another security field.
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_security_tag;
    c.payload_variant.security.serial_enabled = true;

    testAdmin->deferSaves();
    testAdmin->handleSetConfig(c, false);

    uint8_t expectedPriv[32];
    memset(expectedPriv, 0x11, 32);
    uint8_t expectedPub[32];
    memset(expectedPub, 0x22, 32);
    TEST_ASSERT_EQUAL_UINT(32, config.security.private_key.size);
    TEST_ASSERT_EQUAL_MEMORY(expectedPriv, config.security.private_key.bytes, 32);
    TEST_ASSERT_EQUAL_UINT(32, config.security.public_key.size);
    TEST_ASSERT_EQUAL_MEMORY(expectedPub, config.security.public_key.bytes, 32);
    // The non-key field still applies.
    TEST_ASSERT_TRUE(config.security.serial_enabled);
}

// A SET that DOES supply a full 32-byte keypair (legitimate key import) must apply it, not preserve the old one.
static void test_handleSetConfig_security_acceptsSuppliedKeypair()
{
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.security.private_key.size = 32;
    memset(config.security.private_key.bytes, 0x11, 32);
    config.security.public_key.size = 32;
    memset(config.security.public_key.bytes, 0x22, 32);

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_security_tag;
    c.payload_variant.security.private_key.size = 32;
    memset(c.payload_variant.security.private_key.bytes, 0x33, 32);
    c.payload_variant.security.public_key.size = 32;
    memset(c.payload_variant.security.public_key.bytes, 0x44, 32);

    testAdmin->deferSaves();
    testAdmin->handleSetConfig(c, false);

    uint8_t expectedPriv[32];
    memset(expectedPriv, 0x33, 32);
    uint8_t expectedPub[32];
    memset(expectedPub, 0x44, 32);
    TEST_ASSERT_EQUAL_MEMORY(expectedPriv, config.security.private_key.bytes, 32);
    TEST_ASSERT_EQUAL_MEMORY(expectedPub, config.security.public_key.bytes, 32);
}

// Issue #11073: "regenerate keys" sends a blank SecurityConfig holding only the new private key. Replacing
// the whole struct with it wiped the admin keys, locking the owner out of remote admin.
static void test_handleSetConfig_security_rotationPreservesAdminKeys()
{
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.security.private_key.size = 32;
    memset(config.security.private_key.bytes, 0x11, 32);
    config.security.public_key.size = 32;
    memset(config.security.public_key.bytes, 0x22, 32);
    config.security.admin_key_count = 2;
    config.security.admin_key[0].size = 32;
    memset(config.security.admin_key[0].bytes, 0xAA, 32);
    config.security.admin_key[1].size = 32;
    memset(config.security.admin_key[1].bytes, 0xBB, 32);
    config.security.is_managed = true;
    config.security.serial_enabled = true;
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT;

    // Exactly what the regenerate dialog emits.
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_security_tag;
    c.payload_variant.security.private_key.size = 32;
    memset(c.payload_variant.security.private_key.bytes, 0x33, 32);
    // A generated key arrives clamped; an unclamped one would be clamped in place on derivation.
    c.payload_variant.security.private_key.bytes[0] &= 0xF8;
    c.payload_variant.security.private_key.bytes[31] = (c.payload_variant.security.private_key.bytes[31] & 0x7F) | 0x40;
    uint8_t expectedPriv[32];
    memcpy(expectedPriv, c.payload_variant.security.private_key.bytes, 32);

    testAdmin->deferSaves();
    testAdmin->handleSetConfig(c, false);

    TEST_ASSERT_EQUAL_UINT(32, config.security.private_key.size);
    TEST_ASSERT_EQUAL_MEMORY(expectedPriv, config.security.private_key.bytes, 32);

    uint8_t expectedAdmin0[32], expectedAdmin1[32];
    memset(expectedAdmin0, 0xAA, 32);
    memset(expectedAdmin1, 0xBB, 32);
    TEST_ASSERT_EQUAL_UINT(2, config.security.admin_key_count);
    TEST_ASSERT_EQUAL_UINT(32, config.security.admin_key[0].size);
    TEST_ASSERT_EQUAL_MEMORY(expectedAdmin0, config.security.admin_key[0].bytes, 32);
    TEST_ASSERT_EQUAL_UINT(32, config.security.admin_key[1].size);
    TEST_ASSERT_EQUAL_MEMORY(expectedAdmin1, config.security.admin_key[1].bytes, 32);
    TEST_ASSERT_TRUE(config.security.is_managed);
    TEST_ASSERT_TRUE(config.security.serial_enabled);
    TEST_ASSERT_EQUAL(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT,
                      config.security.packet_signature_policy);
}

// The escape hatch: a SET that leaves the private key alone still clears admin keys.
static void test_handleSetConfig_security_clearsAdminKeysWhenKeypairUnchanged()
{
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.security.private_key.size = 32;
    memset(config.security.private_key.bytes, 0x11, 32);
    config.security.public_key.size = 32;
    memset(config.security.public_key.bytes, 0x22, 32);
    config.security.admin_key_count = 1;
    config.security.admin_key[0].size = 32;
    memset(config.security.admin_key[0].bytes, 0xAA, 32);

    // Same private key we already hold, empty admin key list.
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_security_tag;
    c.payload_variant.security.private_key.size = 32;
    memset(c.payload_variant.security.private_key.bytes, 0x11, 32);
    c.payload_variant.security.public_key.size = 32;
    memset(c.payload_variant.security.public_key.bytes, 0x22, 32);

    testAdmin->deferSaves();
    testAdmin->handleSetConfig(c, false);

    TEST_ASSERT_EQUAL_UINT(0, config.security.admin_key_count);
    TEST_ASSERT_EQUAL_UINT(0, config.security.admin_key[0].size);
}

// No low-entropy private key is published, so stand in for the engine to derive a blacklisted public
// key on demand. hash() is left real: the blacklist lookup runs through it.
static const uint8_t COMPROMISED_PUBLIC_KEY[32] = {0xac, 0xaf, 0x8c, 0x1c, 0x3c, 0x1c, 0x37, 0xac, 0x4f, 0x03, 0xa1,
                                                   0xe9, 0xfc, 0x37, 0x23, 0x29, 0xc8, 0xa3, 0x5d, 0x7f, 0x05, 0x26,
                                                   0xeb, 0x00, 0xbd, 0x26, 0xb8, 0x2e, 0xb1, 0x94, 0x7d, 0x24};

class RestoreDerivingCryptoEngine : public CryptoEngine
{
  public:
    bool regenerateSucceeds = true;
    bool derivesLowEntropy = true;
    const uint8_t *derivedKey = nullptr; // when set, regeneratePublicKey() yields exactly this key
    bool regeneratePublicKey(uint8_t *pubKey, uint8_t *privKey) override
    {
        if (!regenerateSucceeds)
            return false;
        if (derivedKey)
            memcpy(pubKey, derivedKey, 32);
        else if (derivesLowEntropy)
            memcpy(pubKey, COMPROMISED_PUBLIC_KEY, 32);
        else
            memset(pubKey, 0x7C, 32);
        return true;
    }
    bool mintsLowEntropy = false;
    std::vector<const uint8_t *> mintQueue; // keys generateKeyPair() hands out first, in order
    void generateKeyPair(uint8_t *pubKey, uint8_t *privKey) override
    {
        if (!mintQueue.empty()) {
            memcpy(pubKey, mintQueue.front(), 32);
            mintQueue.erase(mintQueue.begin());
        } else if (mintsLowEntropy)
            memcpy(pubKey, COMPROMISED_PUBLIC_KEY, 32);
        else
            memset(pubKey, 0x5E, 32);
        memset(privKey, 0x5F, 32);
    }
};

static CryptoEngine *savedCrypto;
static RestoreDerivingCryptoEngine *restoreCrypto;

// Installed here and torn down in restoreAdminRadioGlobals(), not at the end of the test body: a failed
// TEST_ASSERT longjmps straight out, which would leave later tests running against a freed stub.
static RestoreDerivingCryptoEngine *installRestoreCrypto()
{
    savedCrypto = crypto;
    restoreCrypto = new RestoreDerivingCryptoEngine();
    crypto = restoreCrypto;
    return restoreCrypto;
}

static void dropRestoreCryptoStub()
{
    if (!restoreCrypto)
        return;
    crypto = savedCrypto;
    delete restoreCrypto;
    restoreCrypto = nullptr;
}

// Arms a bare private-key restore: region set so keygen runs, private key present, public key absent.
static meshtastic_Config makeBareKeyRestoreConfig()
{
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_security_tag;
    c.payload_variant.security.private_key.size = 32;
    memset(c.payload_variant.security.private_key.bytes, 0x11, 32);
    return c;
}

static bool capturedWarningsContain(const char *needle)
{
    for (const std::string &w : capturedWarnings)
        if (w.find(needle) != std::string::npos)
            return true;
    return false;
}

// A restored private key deriving a blacklisted public key is rejected and rotated at set time, and
// the client is told why - not left to discover it after the next reboot.
static void test_handleSetConfig_security_lowEntropyRestoreWarnsAndRotates()
{
    installRestoreCrypto();

    const meshtastic_Config c = makeBareKeyRestoreConfig();
    testAdmin->deferSaves();
    testAdmin->handleSetConfig(c, false);

    TEST_ASSERT_TRUE(nodeDB->keyIsLowEntropy);
    TEST_ASSERT_EQUAL_UINT(32, config.security.public_key.size);
    TEST_ASSERT_TRUE(memcmp(COMPROMISED_PUBLIC_KEY, config.security.public_key.bytes, 32) != 0);
    TEST_ASSERT_FALSE(nodeDB->checkLowEntropyPublicKey(config.security.public_key));
    TEST_ASSERT_TRUE(capturedWarningsContain(LOW_ENTROPY_RESTORE_WARNING));
}

// A restore carrying a whole blacklisted pair must not skip validation just because it populated the
// public key too - that path reaches neither keygen branch, so the weak identity used to be kept.
static void test_handleSetConfig_security_lowEntropyFullKeypairRestoreIsRejected()
{
    installRestoreCrypto();

    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_security_tag;
    c.payload_variant.security.private_key.size = 32;
    memset(c.payload_variant.security.private_key.bytes, 0x11, 32);
    c.payload_variant.security.public_key.size = 32;
    memcpy(c.payload_variant.security.public_key.bytes, COMPROMISED_PUBLIC_KEY, 32);

    testAdmin->deferSaves();
    testAdmin->handleSetConfig(c, false);

    TEST_ASSERT_EQUAL_UINT(32, config.security.public_key.size);
    TEST_ASSERT_TRUE(memcmp(COMPROMISED_PUBLIC_KEY, config.security.public_key.bytes, 32) != 0);
    TEST_ASSERT_FALSE(nodeDB->checkLowEntropyPublicKey(config.security.public_key));
    TEST_ASSERT_TRUE(capturedWarningsContain(LOW_ENTROPY_RESTORE_WARNING));
}

// A blacklisted public key whose private key derives a clean one is only re-derived - the user's key
// does stick, so the "a new secure key was generated" warning would be a lie here.
static void test_handleSetConfig_security_reDerivedCleanKeyDoesNotWarn()
{
    installRestoreCrypto()->derivesLowEntropy = false;

    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_security_tag;
    c.payload_variant.security.private_key.size = 32;
    memset(c.payload_variant.security.private_key.bytes, 0x11, 32);
    c.payload_variant.security.public_key.size = 32;
    memcpy(c.payload_variant.security.public_key.bytes, COMPROMISED_PUBLIC_KEY, 32);

    testAdmin->deferSaves();
    testAdmin->handleSetConfig(c, false);

    // The supplied private key survives, and the blacklisted public key is replaced by its derivation.
    uint8_t expectedPriv[32];
    memset(expectedPriv, 0x11, 32);
    TEST_ASSERT_EQUAL_MEMORY(expectedPriv, config.security.private_key.bytes, 32);
    TEST_ASSERT_FALSE(nodeDB->checkLowEntropyPublicKey(config.security.public_key));
    TEST_ASSERT_TRUE(memcmp(COMPROMISED_PUBLIC_KEY, config.security.public_key.bytes, 32) != 0);
    TEST_ASSERT_FALSE(capturedWarningsContain(LOW_ENTROPY_RESTORE_WARNING));
}

// A replacement that is itself blacklisted leaves no identity behind - persisting a known-weak key
// would defeat the rejection this whole path exists for.
static void test_handleSetConfig_security_blacklistedMintLeavesNoKey()
{
    installRestoreCrypto()->mintsLowEntropy = true;

    const meshtastic_Config c = makeBareKeyRestoreConfig();
    testAdmin->deferSaves();
    testAdmin->handleSetConfig(c, false);

    TEST_ASSERT_EQUAL_UINT(0, config.security.private_key.size);
    TEST_ASSERT_EQUAL_UINT(0, config.security.public_key.size);
    TEST_ASSERT_FALSE(capturedWarningsContain(LOW_ENTROPY_RESTORE_WARNING));
}

// factory_reset_config keeps the private key and clears the public one, so the entry check sees no key
// and the boot-time derive path used to adopt whatever it produced - including a known-weak key.
static void test_generateCryptoKeyPair_derivedFromStoredPrivateIsChecked()
{
    installRestoreCrypto();
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();
    config.security.private_key.size = 32;
    memset(config.security.private_key.bytes, 0x11, 32);
    config.security.public_key.size = 0; // as installDefaultConfig(preserveKey = true) leaves it

    TEST_ASSERT_TRUE(nodeDB->generateCryptoKeyPair());

    TEST_ASSERT_TRUE(nodeDB->keyIsLowEntropy);
    TEST_ASSERT_TRUE(memcmp(COMPROMISED_PUBLIC_KEY, config.security.public_key.bytes, 32) != 0);
    TEST_ASSERT_FALSE(nodeDB->checkLowEntropyPublicKey(config.security.public_key));
}

// Same clear-and-fail on the boot path: a stored private key that derives nothing must not leave both
// sizes at 32, claiming a pair the node never got.
static void test_generateCryptoKeyPair_failedDerivationFromStoredPrivateClearsKeySizes()
{
    installRestoreCrypto()->regenerateSucceeds = false;
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();
    config.security.private_key.size = 32;
    memset(config.security.private_key.bytes, 0x11, 32);
    config.security.public_key.size = 0;

    TEST_ASSERT_FALSE(nodeDB->generateCryptoKeyPair());

    TEST_ASSERT_EQUAL_UINT(0, config.security.private_key.size);
    TEST_ASSERT_EQUAL_UINT(0, config.security.public_key.size);
}

// --- Key-derived node numbers in the reserved range (#12439) ---
//
// Under test, in src/mesh/NodeDB.cpp: NodeDB::keyYieldsReservedNodeNum(), NodeDB::generateCryptoKeyPair()
// (through generateBlacklistCheckedKeyPair() and derivePublicKeyFromPrivate()), NodeDB::ensurePkiIdentity()
// and NodeDB::createNewIdentity().
//
// my_node_num is crc32(public_key), and nothing checked that against the reserved numbers 0-9 and
// broadcast (0xFFFFFFFF). Number 0 is the one that hurts: the first send asserts on from == 0, and
// every reboot re-derives the same key and number, so the node crash-loops until it gets a new key.
// Number 1 collides with NODENUM_BROADCAST_NO_LORA. The number can't be rerolled - it must equal the
// key's CRC - so these pin that such a key is redrawn when minted and replaced when derived (the
// recovery path for a node already stuck), on boot, on admin keygen, and on the first-region path.
//
// The keys are 28 bytes of 0xA5 plus a 4-byte suffix solved to force the CRC32 (CRC32 is affine over
// GF(2)), since a real key landing there takes ~2^32/5 draws.
static const uint8_t KEY_CRC_0[32] = {0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5,
                                      0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5,
                                      0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0x98, 0xb5, 0x42, 0xed};
static const uint8_t KEY_CRC_1[32] = {0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5,
                                      0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5,
                                      0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xd9, 0xb3, 0x33, 0x36};
static const uint8_t KEY_CRC_9[32] = {0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5,
                                      0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5,
                                      0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0x94, 0x9e, 0x0e, 0x5b};
static const uint8_t KEY_CRC_10[32] = {0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5,
                                       0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5,
                                       0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0x16, 0x92, 0xec, 0xed};
static const uint8_t KEY_CRC_BROADCAST[32] = {0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5,
                                              0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5,
                                              0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xfa, 0x40, 0x64, 0x7f};

static meshtastic_Config_SecurityConfig_public_key_t publicKeyOf(const uint8_t *bytes)
{
    meshtastic_Config_SecurityConfig_public_key_t key = {};
    key.size = 32;
    memcpy(key.bytes, bytes, 32);
    return key;
}

// Our own number must be a usable one and must match the key it came from.
static void assertUsableIdentity()
{
    TEST_ASSERT_EQUAL_UINT(32, config.security.public_key.size);
    TEST_ASSERT_FALSE(NodeDB::keyYieldsReservedNodeNum(config.security.public_key));
    TEST_ASSERT_EQUAL_HEX32(crc32Buffer(config.security.public_key.bytes, 32), nodeDB->getNodeNum());
    TEST_ASSERT_TRUE(nodeDB->getNodeNum() >= 10 && nodeDB->getNodeNum() != NODENUM_BROADCAST);
}

// The vectors themselves, and both edges: 0, 1, 9 and broadcast are reserved; 10 and an ordinary CRC are not.
static void test_keyYieldsReservedNodeNum_matchesTheReservedRange()
{
    TEST_ASSERT_EQUAL_HEX32(0x00000000, crc32Buffer(KEY_CRC_0, 32));
    TEST_ASSERT_EQUAL_HEX32(0x00000001, crc32Buffer(KEY_CRC_1, 32));
    TEST_ASSERT_EQUAL_HEX32(0x00000009, crc32Buffer(KEY_CRC_9, 32));
    TEST_ASSERT_EQUAL_HEX32(0x0000000A, crc32Buffer(KEY_CRC_10, 32));
    TEST_ASSERT_EQUAL_HEX32(0xFFFFFFFF, crc32Buffer(KEY_CRC_BROADCAST, 32));
    TEST_ASSERT_TRUE(NodeDB::keyYieldsReservedNodeNum(publicKeyOf(KEY_CRC_0)));
    TEST_ASSERT_TRUE(NodeDB::keyYieldsReservedNodeNum(publicKeyOf(KEY_CRC_1)));
    TEST_ASSERT_TRUE(NodeDB::keyYieldsReservedNodeNum(publicKeyOf(KEY_CRC_9)));
    TEST_ASSERT_TRUE(NodeDB::keyYieldsReservedNodeNum(publicKeyOf(KEY_CRC_BROADCAST)));
    TEST_ASSERT_FALSE(NodeDB::keyYieldsReservedNodeNum(publicKeyOf(KEY_CRC_10)));
    uint8_t ordinary[32];
    memset(ordinary, 0xA5, 32); // CRC 0x775F2F85
    TEST_ASSERT_FALSE(NodeDB::keyYieldsReservedNodeNum(publicKeyOf(ordinary)));
}

// A freshly minted key whose CRC is 0 is drawn again rather than adopted as node 0.
static void test_generateCryptoKeyPair_mintedKeyForNodeZeroIsRedrawn()
{
    installRestoreCrypto()->mintQueue = {KEY_CRC_0};
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();

    TEST_ASSERT_TRUE(nodeDB->generateCryptoKeyPair());

    TEST_ASSERT_TRUE(memcmp(KEY_CRC_0, config.security.public_key.bytes, 32) != 0);
    assertUsableIdentity();
}

// The crash-loop recovery: a stored private key deriving node 0 is replaced at boot, not re-adopted.
static void test_generateCryptoKeyPair_storedKeyForNodeZeroIsReplacedAtBoot()
{
    installRestoreCrypto()->derivedKey = KEY_CRC_0;
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();
    config.security.private_key.size = 32;
    memset(config.security.private_key.bytes, 0x11, 32);
    config.security.public_key.size = 32;
    memcpy(config.security.public_key.bytes, KEY_CRC_0, 32); // as a stuck node has it saved

    TEST_ASSERT_TRUE(nodeDB->generateCryptoKeyPair());

    uint8_t storedPriv[32];
    memset(storedPriv, 0x11, 32);
    TEST_ASSERT_TRUE(memcmp(storedPriv, config.security.private_key.bytes, 32) != 0);
    assertUsableIdentity();
}

// Every reserved number is refused, not just 0: 1 is NODENUM_BROADCAST_NO_LORA, 9 the top of the
// range, 0xFFFFFFFF broadcast. Each is minted in turn ahead of a clean key.
static void test_generateCryptoKeyPair_everyReservedMintIsRedrawn()
{
    installRestoreCrypto()->mintQueue = {KEY_CRC_1, KEY_CRC_9, KEY_CRC_BROADCAST};
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();

    TEST_ASSERT_TRUE(nodeDB->generateCryptoKeyPair());

    TEST_ASSERT_TRUE(restoreCrypto->mintQueue.empty());
    assertUsableIdentity();
}

// The range ends at 9: a minted key for node 10, the first usable number, is kept on the first draw.
static void test_generateCryptoKeyPair_mintedKeyForNodeTenIsKept()
{
    installRestoreCrypto()->mintQueue = {KEY_CRC_10};
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();

    TEST_ASSERT_TRUE(nodeDB->generateCryptoKeyPair());

    TEST_ASSERT_EQUAL_MEMORY(KEY_CRC_10, config.security.public_key.bytes, 32);
    TEST_ASSERT_EQUAL_HEX32(10, nodeDB->getNodeNum());
}

// The draw is bounded at four: if every attempt is reserved, no key is kept rather than a reserved one.
static void test_generateCryptoKeyPair_onlyReservedMintsLeaveNoKey()
{
    installRestoreCrypto()->mintQueue = {KEY_CRC_0, KEY_CRC_0, KEY_CRC_0, KEY_CRC_0, KEY_CRC_0, KEY_CRC_0};
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();

    TEST_ASSERT_FALSE(nodeDB->generateCryptoKeyPair());

    TEST_ASSERT_EQUAL_UINT(2, restoreCrypto->mintQueue.size()); // exactly four of the six drawn
    TEST_ASSERT_EQUAL_UINT(0, config.security.private_key.size);
    TEST_ASSERT_EQUAL_UINT(0, config.security.public_key.size);
}

// Leaving our old number must remove only our own row: the removal compacts the next row into slot 0, and
// a remote node numbered 9 (legal before reserved numbers grew to 0-9) is not ours.
static void test_generateCryptoKeyPair_ordinaryRotationKeepsRemoteNodeNine()
{
    installRestoreCrypto();
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();

    const NodeNum oldSelf = 0x0A0B0C0D;
    meshtastic_NodeInfoLite self = meshtastic_NodeInfoLite_init_zero;
    self.num = oldSelf;
    meshtastic_NodeInfoLite remoteNine = meshtastic_NodeInfoLite_init_zero;
    remoteNine.num = 9;
    // Earlier tests can leave the table full, so lay out exactly [self, remote 9] rather than inserting.
    nodeDB->meshNodes->at(0) = self;
    nodeDB->meshNodes->at(1) = remoteNine;
    nodeDB->numMeshNodes = 2;
    myNodeInfo.my_node_num = oldSelf;

    TEST_ASSERT_TRUE(nodeDB->generateCryptoKeyPair()); // mints the clean 0x5E key: an ordinary rotation

    TEST_ASSERT_NULL(nodeDB->getMeshNode(oldSelf));
    TEST_ASSERT_NOT_NULL(nodeDB->getMeshNode(9));
    assertUsableIdentity();
}

// The first-region path mints through CryptoEngine::ensurePkiKeys(), not NodeDB's checked keygen, and
// switches number without a reboot - the route the issue traced to the node-0 crash.
static void test_ensurePkiIdentity_mintedKeyForNodeZeroIsRedrawn()
{
    installRestoreCrypto()->mintQueue = {KEY_CRC_0};
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    owner.is_licensed = false;

    nodeDB->ensurePkiIdentity();

    TEST_ASSERT_TRUE(memcmp(KEY_CRC_0, config.security.public_key.bytes, 32) != 0);
    TEST_ASSERT_EQUAL_MEMORY(config.security.public_key.bytes, owner.public_key.bytes, 32);
    assertUsableIdentity();
}

// keyIsLowEntropy survives from a boot-time regeneration, and generateCryptoKeyPair returns early on
// an unset region without clearing it. The restore warning must stay gated on this keygen running.
static void test_handleSetConfig_security_staleLowEntropyFlagDoesNotWarn()
{
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    initRegion();
    nodeDB->keyIsLowEntropy = true;

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_security_tag;
    c.payload_variant.security.private_key.size = 32;
    memset(c.payload_variant.security.private_key.bytes, 0x11, 32);

    testAdmin->deferSaves();
    testAdmin->handleSetConfig(c, false);

    TEST_ASSERT_FALSE(capturedWarningsContain(LOW_ENTROPY_RESTORE_WARNING));
}

// A private key that derives nothing usable must not leave sizes claiming a 32-byte pair behind:
// that state gets persisted, and every later keygen re-derives from the same dead key.
static void test_handleSetConfig_security_failedDerivationClearsKeySizes()
{
    installRestoreCrypto()->regenerateSucceeds = false;

    const meshtastic_Config c = makeBareKeyRestoreConfig();
    testAdmin->deferSaves();
    testAdmin->handleSetConfig(c, false);

    TEST_ASSERT_EQUAL_UINT(0, config.security.private_key.size);
    TEST_ASSERT_EQUAL_UINT(0, config.security.public_key.size);
    TEST_ASSERT_FALSE(capturedWarningsContain(LOW_ENTROPY_RESTORE_WARNING));
}

static void test_regionInfo_supportsPreset()
{
    const RegionInfo *eu868 = getRegion(meshtastic_Config_LoRaConfig_RegionCode_EU_868);
    TEST_ASSERT_TRUE(eu868->supportsPreset(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST));
    TEST_ASSERT_FALSE(eu868->supportsPreset(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO));
    TEST_ASSERT_FALSE(eu868->supportsPreset(meshtastic_Config_LoRaConfig_ModemPreset_NARROW_FAST));

    const RegionInfo *eu866 = getRegion(meshtastic_Config_LoRaConfig_RegionCode_EU_866);
    TEST_ASSERT_TRUE(eu866->supportsPreset(meshtastic_Config_LoRaConfig_ModemPreset_LITE_SLOW));
    TEST_ASSERT_FALSE(eu866->supportsPreset(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST));

    // UNSET enforces nothing (the radio is silent regardless), so it supports every real
    // preset - not just the LONG_FAST its own profile advertises as the default.
    const RegionInfo *unset = getRegion(meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    TEST_ASSERT_TRUE(unset->supportsPreset(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST));
    TEST_ASSERT_TRUE(unset->supportsPreset(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO));
    TEST_ASSERT_TRUE(unset->supportsPreset(meshtastic_Config_LoRaConfig_ModemPreset_NARROW_FAST));
    TEST_ASSERT_FALSE(unset->supportsPreset((meshtastic_Config_LoRaConfig_ModemPreset)99));
}

static void test_checkConfigRegion_quietCheckReportsReason()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    TEST_ASSERT_TRUE(RadioInterface::checkConfigRegion(cfg));

    cfg.region = (meshtastic_Config_LoRaConfig_RegionCode)254;
    char err[160] = {0};
    TEST_ASSERT_FALSE(RadioInterface::checkConfigRegion(cfg, err, sizeof(err)));
    TEST_ASSERT_TRUE_MESSAGE(strlen(err) > 0, "Expected a failure reason in errBuf");
}

static void test_checkConfigRegion_allowsProspectiveLicensedOwner()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_ITU1_2M;
    devicestate.owner.is_licensed = false;

    TEST_ASSERT_FALSE(RadioInterface::checkConfigRegion(cfg));
    TEST_ASSERT_TRUE(RadioInterface::checkConfigRegion(cfg, nullptr, 0, true));
}

static void test_handleSetConfig_fromOthers_siblingLockedPresetSwapsRegion()
{
    // Baseline: EU_866 (LITE profile)
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_866;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LITE_FAST;
    initRegion();

    // Remote admin keeps the region but selects a NARROW preset (locked to EU_N_868)
    meshtastic_Config c = makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode_EU_866, true,
                                            meshtastic_Config_LoRaConfig_ModemPreset_NARROW_FAST);

    testAdmin->handleSetConfig(c, true); // fromOthers = true

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_EU_N_868, config.lora.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_NARROW_FAST, config.lora.modem_preset);

    // Restore the region table pointer for subsequent tests
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    initRegion();
}

static void test_handleSetConfig_fromOthers_lockedPresetFromNonTrioRegionRejected()
{
    // Baseline: US is not one of the swappable trio, so a LITE preset must be rejected
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    initRegion();

    meshtastic_Config c =
        makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode_US, true, meshtastic_Config_LoRaConfig_ModemPreset_LITE_FAST);

    testAdmin->handleSetConfig(c, true); // fromOthers = true

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, config.lora.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, config.lora.modem_preset);
}

static void test_handleSetConfig_presetChosenBeforeRegionSurvives()
{
    // A fresh device: the user picks a preset in the app before choosing a region. The
    // unset region must not clamp that choice back to LONG_FAST.
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    initRegion();

    meshtastic_Config c = makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode_UNSET, true,
                                            meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST);

    testAdmin->handleSetConfig(c, false);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_UNSET, config.lora.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, config.lora.modem_preset);
}

static void test_handleSetConfig_unsettingRegionKeepsPreset()
{
    // Clearing the region is a valid request in its own right. It must take effect (and
    // disable tx) without discarding the config because the preset outlives the region.
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO;
    config.lora.tx_enabled = true;
    initRegion();

    meshtastic_Config c = makeLoraSetConfig(meshtastic_Config_LoRaConfig_RegionCode_UNSET, true,
                                            meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO);
    c.payload_variant.lora.tx_enabled = true;

    testAdmin->handleSetConfig(c, false);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_UNSET, config.lora.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO, config.lora.modem_preset);
    TEST_ASSERT_FALSE_MESSAGE(config.lora.tx_enabled, "unsetting the region must disable tx");

    // Restore the region table pointer for subsequent tests
    initRegion();
}

// -----------------------------------------------------------------------
// Channel-configuration warning + coalescing tests
//
// These exercise the real incoming-admin-message path (handleReceivedProtobuf):
// begin_edit_settings / set_channel / commit_edit_settings. Warnings raised while a
// transaction is open must be deferred and collapsed into a single notification at
// commit; outside a transaction each save emits its own single message immediately.
// -----------------------------------------------------------------------

static const uint8_t DEFAULT_KEY[] = {0x01};      // the well-known "default" PSK (AQ==)
static const uint8_t CUSTOM_KEY[] = {0x42, 0x17}; // any non-default key

// Count captured warnings whose text contains substr.
static int warningsContaining(const char *substr)
{
    int n = 0;
    for (const auto &w : capturedWarnings)
        if (w.find(substr) != std::string::npos)
            n++;
    return n;
}

static meshtastic_Channel makeChannel(int8_t index, meshtastic_Channel_Role role, const char *name, const uint8_t *psk,
                                      size_t pskLen)
{
    meshtastic_Channel ch = meshtastic_Channel_init_zero;
    ch.index = index;
    ch.role = role;
    ch.has_settings = true;
    strncpy(ch.settings.name, name, sizeof(ch.settings.name) - 1);
    ch.settings.psk.size = pskLen;
    for (size_t i = 0; i < pskLen; i++)
        ch.settings.psk.bytes[i] = psk[i];
    return ch;
}

// Dispatch one admin message as if it arrived from a local (from==0) client, which bypasses
// the passkey/authorization gates so the switch body runs.
static void sendAdmin(meshtastic_AdminMessage &m)
{
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = 0;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag; // required: handler drops non-decoded packets
    testAdmin->handleReceivedProtobuf(mp, &m);
}

static void sendSetChannel(const meshtastic_Channel &ch)
{
    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_set_channel_tag;
    m.set_channel = ch;
    sendAdmin(m);
}

static void sendBeginEdit()
{
    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_begin_edit_settings_tag;
    m.begin_edit_settings = true;
    sendAdmin(m);
}

static void sendCommitEdit()
{
    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_commit_edit_settings_tag;
    m.commit_edit_settings = true;
    sendAdmin(m);
}

// An admin message that changes nothing. It answers, so drain the reply or the packet pool leaks.
static void sendGetDeviceMetadata()
{
    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_get_device_metadata_request_tag;
    m.get_device_metadata_request = true;
    sendAdmin(m);
    testAdmin->drainReply();
}

// Preset = LongFast on US, unlicensed owner. "LongFast" is the display name we compare against.
static void usePresetLongFast()
{
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    initRegion();
    owner.is_licensed = false;
}

static void test_warn_singleChannel_variantName_oneSpecificMessage()
{
    usePresetLongFast();
    // Name is a case/space variant of the preset with the default key: a single name issue.
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "long fast", DEFAULT_KEY, 1));
    TEST_ASSERT_EQUAL_INT(1, (int)capturedWarnings.size());
    TEST_ASSERT_EQUAL_INT(1, warningsContaining("looks like a mistype of 'LongFast'"));
}

static void test_warn_singleChannel_nameAndPsk_collapsedToCatchAll()
{
    usePresetLongFast();
    // Variant name AND a non-default key: two issues on one channel collapse to one catch-all.
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "long fast", CUSTOM_KEY, 2));
    TEST_ASSERT_EQUAL_INT(1, (int)capturedWarnings.size());
    TEST_ASSERT_EQUAL_INT(1, warningsContaining("There may be name and PSK issues on channel 0"));
}

static void test_warn_cleanChannel_noMessage()
{
    usePresetLongFast();
    // Exact preset name + default key: nothing to warn about.
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "LongFast", DEFAULT_KEY, 1));
    TEST_ASSERT_EQUAL_INT(0, (int)capturedWarnings.size());
}

static void test_warn_transaction_multipleChannels_singleCoalescedMessage()
{
    usePresetLongFast();
    sendBeginEdit();
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "long fast", DEFAULT_KEY, 1));
    sendSetChannel(makeChannel(1, meshtastic_Channel_Role_SECONDARY, "long fast", DEFAULT_KEY, 1));
    // Nothing emitted yet - warnings are deferred until commit.
    TEST_ASSERT_EQUAL_INT(0, (int)capturedWarnings.size());

    sendCommitEdit();
    // Exactly one message, naming both channels.
    TEST_ASSERT_EQUAL_INT(1, (int)capturedWarnings.size());
    TEST_ASSERT_EQUAL_INT(1, warningsContaining("There may be name issues on channels 0, 1"));
}

static void test_warn_transaction_singleChannel_keepsSpecificMessage()
{
    usePresetLongFast();
    sendBeginEdit();
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "long fast", DEFAULT_KEY, 1));
    TEST_ASSERT_EQUAL_INT(0, (int)capturedWarnings.size());

    sendCommitEdit();
    // One flagged channel: the specific message verbatim, not the plural catch-all.
    TEST_ASSERT_EQUAL_INT(1, (int)capturedWarnings.size());
    TEST_ASSERT_EQUAL_INT(1, warningsContaining("looks like a mistype of 'LongFast'"));
    TEST_ASSERT_EQUAL_INT(0, warningsContaining("on channels"));
}

// An idle transaction is retired by the next admin message, flushing the warnings it held.
static void test_editTransaction_abandoned_isRetiredOnNextAdminMessage()
{
    usePresetLongFast();
    sendBeginEdit();
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "long fast", DEFAULT_KEY, 1));
    // Deferred, exactly as before: nothing emitted while the transaction looks alive.
    TEST_ASSERT_EQUAL_INT(0, (int)capturedWarnings.size());
    TEST_ASSERT_TRUE(testAdmin->editTransactionOpen());

    testAdmin->ageEditTransaction();
    sendGetDeviceMetadata(); // any later admin message, from any client

    TEST_ASSERT_FALSE(testAdmin->editTransactionOpen());
    TEST_ASSERT_EQUAL_INT(1, warningsContaining("looks like a mistype of 'LongFast'"));
}

// A write arriving after abandonment is saved, not deferred to a commit that never comes.
static void test_editTransaction_abandoned_laterWriteIsNoLongerDeferred()
{
    usePresetLongFast();
    sendBeginEdit();
    testAdmin->ageEditTransaction();

    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "long fast", DEFAULT_KEY, 1));

    // The write itself retired the stale transaction, so its own warning is emitted immediately.
    TEST_ASSERT_FALSE(testAdmin->editTransactionOpen());
    TEST_ASSERT_EQUAL_INT(1, warningsContaining("looks like a mistype of 'LongFast'"));
}

// A transaction still in use is left alone: each write refreshes the window.
static void test_editTransaction_active_isNotRetired()
{
    usePresetLongFast();
    sendBeginEdit();
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "long fast", DEFAULT_KEY, 1));
    sendSetChannel(makeChannel(1, meshtastic_Channel_Role_SECONDARY, "long fast", DEFAULT_KEY, 1));

    TEST_ASSERT_TRUE(testAdmin->editTransactionOpen());
    TEST_ASSERT_EQUAL_INT(0, (int)capturedWarnings.size());

    sendCommitEdit();
    TEST_ASSERT_FALSE(testAdmin->editTransactionOpen());
    TEST_ASSERT_EQUAL_INT(1, warningsContaining("There may be name issues on channels 0, 1"));
}

static void test_warn_license_noTransaction_emittedImmediately()
{
    usePresetLongFast();
    owner.is_licensed = true;
    // Setting a channel that still carries a key triggers ensureLicensedOperation() to strip it.
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "", CUSTOM_KEY, 2));
    TEST_ASSERT_EQUAL_INT(1, warningsContaining("Licensed mode activated"));
}

static void test_warn_license_transaction_coalescedToSingleMessage()
{
    usePresetLongFast();
    owner.is_licensed = true;
    sendBeginEdit();
    // Two separate triggers within one transaction (two channels with keys to strip).
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "", CUSTOM_KEY, 2));
    sendSetChannel(makeChannel(1, meshtastic_Channel_Role_SECONDARY, "", CUSTOM_KEY, 2));
    TEST_ASSERT_EQUAL_INT(0, (int)capturedWarnings.size());

    sendCommitEdit();
    // Collapsed to a single licensed-mode notice (and no channel warning, since names are blank).
    TEST_ASSERT_EQUAL_INT(1, warningsContaining("Licensed mode activated"));
    TEST_ASSERT_EQUAL_INT(1, (int)capturedWarnings.size());
}

// -----------------------------------------------------------------------
// ClientNotification.type tests
//
// A lone queued channel warning must keep the type it was queued with, including when it is
// held across an edit transaction; several warnings coalesced into one catch-all message must
// carry the matching CHANNEL_*_ISSUES type instead. Losing either sends the client UNSET, or a
// type that names the wrong fix.
// -----------------------------------------------------------------------

static void test_notificationType_loneChannelWarning_keepsItsType()
{
    usePresetLongFast();
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "long fast", DEFAULT_KEY, 1));
    TEST_ASSERT_EQUAL_INT(1, (int)capturedTypes.size());
    TEST_ASSERT_EQUAL(meshtastic_ClientNotification_NotificationType_CHANNEL_NAME_PRESET_MISTYPE_CLEAR_NAME, capturedTypes[0]);
}

static void test_notificationType_transaction_loneChannelWarning_keepsItsType()
{
    usePresetLongFast();
    sendBeginEdit();
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "long fast", DEFAULT_KEY, 1));
    sendCommitEdit();
    TEST_ASSERT_EQUAL_INT(1, (int)capturedTypes.size());
    TEST_ASSERT_EQUAL(meshtastic_ClientNotification_NotificationType_CHANNEL_NAME_PRESET_MISTYPE_CLEAR_NAME, capturedTypes[0]);
}

static void test_notificationType_transaction_coalescedWarnings_useCatchAllType()
{
    usePresetLongFast();
    sendBeginEdit();
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "long fast", DEFAULT_KEY, 1));
    sendSetChannel(makeChannel(1, meshtastic_Channel_Role_SECONDARY, "long fast", DEFAULT_KEY, 1));
    sendCommitEdit();
    TEST_ASSERT_EQUAL_INT(1, (int)capturedTypes.size());
    TEST_ASSERT_EQUAL(meshtastic_ClientNotification_NotificationType_CHANNEL_NAME_ISSUES, capturedTypes[0]);
}

static void test_notificationType_transaction_coalescedPskWarnings_usePskCatchAllType()
{
    usePresetLongFast();
    sendBeginEdit();
    // Blank names resolve to the preset; a non-default key on each is a PSK issue only.
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "", CUSTOM_KEY, 2));
    sendSetChannel(makeChannel(1, meshtastic_Channel_Role_SECONDARY, "", CUSTOM_KEY, 2));
    sendCommitEdit();
    TEST_ASSERT_EQUAL_INT(1, (int)capturedTypes.size());
    TEST_ASSERT_EQUAL(meshtastic_ClientNotification_NotificationType_CHANNEL_PSK_ISSUES, capturedTypes[0]);
}

static void test_notificationType_transaction_mixedWarnings_useNameAndPskCatchAllType()
{
    usePresetLongFast();
    sendBeginEdit();
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "long fast", DEFAULT_KEY, 1)); // name issue
    sendSetChannel(makeChannel(1, meshtastic_Channel_Role_SECONDARY, "", CUSTOM_KEY, 2));         // PSK issue
    sendCommitEdit();
    TEST_ASSERT_EQUAL_INT(1, (int)capturedTypes.size());
    TEST_ASSERT_EQUAL(meshtastic_ClientNotification_NotificationType_CHANNEL_NAME_AND_PSK_ISSUES, capturedTypes[0]);
}

static void test_notificationType_licensedMode_deferredNoticeKeepsItsType()
{
    usePresetLongFast();
    owner.is_licensed = true;
    sendBeginEdit();
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "", CUSTOM_KEY, 2));
    sendCommitEdit();
    TEST_ASSERT_EQUAL_INT(1, (int)capturedTypes.size());
    TEST_ASSERT_EQUAL(meshtastic_ClientNotification_NotificationType_LICENSED_MODE_ACTIVATED, capturedTypes[0]);
}

// checkConfigRegion() is the only place that knows why a region failed; validateConfigRegion()
// sends whatever type it reports, so a missing assignment there reaches the client as UNSET.
static void test_notificationType_checkConfigRegion_reportsFailureType()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    devicestate.owner.is_licensed = false;
    meshtastic_ClientNotification_NotificationType type = meshtastic_ClientNotification_NotificationType_UNSET;

    cfg.region = (meshtastic_Config_LoRaConfig_RegionCode)254;
    TEST_ASSERT_FALSE(RadioInterface::checkConfigRegion(cfg, nullptr, 0, false, &type));
    TEST_ASSERT_EQUAL(meshtastic_ClientNotification_NotificationType_LORA_REGION_UNRECOGNIZED, type);

    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_ITU1_2M;
    TEST_ASSERT_FALSE(RadioInterface::checkConfigRegion(cfg, nullptr, 0, false, &type));
    TEST_ASSERT_EQUAL(meshtastic_ClientNotification_NotificationType_LORA_REGION_REQUIRES_LICENSE, type);
}

static void test_notificationType_validateConfigRegion_sendsFailureType()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_ITU1_2M;
    devicestate.owner.is_licensed = false;

    TEST_ASSERT_FALSE(RadioInterface::validateConfigRegion(cfg));
    TEST_ASSERT_EQUAL_INT(1, (int)capturedTypes.size());
    TEST_ASSERT_EQUAL(meshtastic_ClientNotification_NotificationType_LORA_REGION_REQUIRES_LICENSE, capturedTypes[0]);
}

static void test_notificationType_clampConfigLora_channelNumOutOfRange()
{
    meshtastic_Config_LoRaConfig cfg = meshtastic_Config_LoRaConfig_init_zero;
    cfg.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    cfg.use_preset = true;
    cfg.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    cfg.channel_num = 5000; // far beyond the US slot count

    RadioInterface::clampConfigLora(cfg);

    TEST_ASSERT_EQUAL_INT(1, (int)capturedTypes.size());
    TEST_ASSERT_EQUAL(meshtastic_ClientNotification_NotificationType_LORA_CHANNEL_NUM_INVALID, capturedTypes[0]);
}

// -----------------------------------------------------------------------
// Node-DB admin metadata: favorite / ignore / mute
// -----------------------------------------------------------------------
//
// MeshService::reloadConfig() only re-derives the region and fires configChanged - which drives the
// live SX126x/RadioInterface reconfigure - when saveWhat includes SEGMENT_CONFIG or
// SEGMENT_CHANNELS. A pure node-DB metadata save must skip that reconfigure entirely. These watch
// service->configChanged directly, so widening the saveWhat mask or reordering the check is caught
// even though they run outside an edit transaction.
//
// Characterization: all three already hold on develop. They are worth pinning because that reload
// is the path implicated in the WisMesh Tag favourite-node crash, and nothing asserted it.

// Counts configChanged.notifyObservers() calls - the only externally visible signal that
// reloadConfig() took the radio-reconfigure branch.
class ConfigChangedCounter : public Observer<void *>
{
  public:
    int count = 0;

  protected:
    int onNotify(void *arg) override
    {
        count++;
        return 0;
    }
};

static const NodeNum TEST_NODE_NUM = 0x12345678;

static void test_setFavoriteNode_skipsRadioReload_butPersists()
{
    nodeDB->getOrCreateMeshNode(TEST_NODE_NUM);
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_set_favorite_node_tag;
    m.set_favorite_node = TEST_NODE_NUM;
    sendAdmin(m);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
    TEST_ASSERT_TRUE(nodeInfoLiteIsFavorite(nodeDB->getMeshNode(TEST_NODE_NUM)));
}

// The clear-side twin of each set: removal is a node-DB write too, so it must not reconfigure
// the radio either. Set and clear travel different admin tags, so one holding says nothing
// about the other.
static void test_removeFavoriteNode_skipsTheRadioReload()
{
    meshtastic_NodeInfoLite *node = nodeDB->getOrCreateMeshNode(TEST_NODE_NUM);
    nodeDB->setProtectedFlag(node, NODEINFO_BITFIELD_IS_FAVORITE_MASK, true);
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_remove_favorite_node_tag;
    m.remove_favorite_node = TEST_NODE_NUM;
    sendAdmin(m);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
    TEST_ASSERT_FALSE(nodeInfoLiteIsFavorite(nodeDB->getMeshNode(TEST_NODE_NUM)));
}

static void test_removeIgnoredNode_skipsRadioReload()
{
    meshtastic_NodeInfoLite *node = nodeDB->getOrCreateMeshNode(TEST_NODE_NUM);
    nodeDB->setProtectedFlag(node, NODEINFO_BITFIELD_IS_IGNORED_MASK, true);
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_remove_ignored_node_tag;
    m.remove_ignored_node = TEST_NODE_NUM;
    sendAdmin(m);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
    TEST_ASSERT_FALSE(nodeInfoLiteIsIgnored(nodeDB->getMeshNode(TEST_NODE_NUM)));
}

static void test_setIgnoredNode_skipsRadioReload_butPersists()
{
    nodeDB->getOrCreateMeshNode(TEST_NODE_NUM);
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_set_ignored_node_tag;
    m.set_ignored_node = TEST_NODE_NUM;
    sendAdmin(m);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
    TEST_ASSERT_TRUE(nodeInfoLiteIsIgnored(nodeDB->getMeshNode(TEST_NODE_NUM)));
}

static void test_toggleMutedNode_skipsRadioReload_butPersists()
{
    nodeDB->getOrCreateMeshNode(TEST_NODE_NUM);
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_toggle_muted_node_tag;
    m.toggle_muted_node = TEST_NODE_NUM;
    sendAdmin(m);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
    TEST_ASSERT_TRUE(nodeInfoLiteIsMuted(nodeDB->getMeshNode(TEST_NODE_NUM)));
}

// handleSetConfig() radio-reload gating (non-LoRa Config sub-messages)
//
// Config is a monolithic disk segment, so every handleSetConfig() sub-message persists
// SEGMENT_CONFIG. Only the lora sub-message actually feeds RadioInterface::reconfigure()
// (which reads config.lora); every other sub-message - device/position/power/network/
// display/bluetooth/security - must persist without firing the live SX126x reconfigure.
// This is the same crash class as the WisMesh Tag favorite-node bug, reached through a
// different admin message (a WiFi PSK change, a Bluetooth toggle, a keypair rotation, ...).
// As with the node-DB tests above, these run
// outside an edit transaction so saveChanges() reaches reloadConfig() directly; the
// deferred-transaction equivalents are further down.
// -----------------------------------------------------------------------

// Dispatch a set_config admin message carrying one Config sub-message.
static void sendSetConfig(const meshtastic_Config &c)
{
    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_set_config_tag;
    m.set_config = c;
    sendAdmin(m);
}

static void test_setConfigDevice_skipsRadioReload()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_device_tag;
    c.payload_variant.device = config.device; // no-op change; role stays put
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

static void test_setConfigPosition_skipsRadioReload()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

// position_tag has a second, nested saveChanges(SEGMENT_NODEDATABASE | SEGMENT_CONFIG, ...)
// when the GPS is turned off while not using a fixed position; that nested save must also
// skip the reload, so exercise it explicitly (not just the end-of-case save).
static void test_setConfigPosition_gpsOffNestedSave_skipsRadioReload()
{
    config.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_ENABLED;
    config.position.fixed_position = false;
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_DISABLED;
    c.payload_variant.position.fixed_position = false;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

static void test_setConfigPower_skipsRadioReload()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_power_tag;
    c.payload_variant.power = config.power;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

static void test_setConfigNetwork_skipsRadioReload()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_network_tag;
    c.payload_variant.network = config.network;
    strncpy(c.payload_variant.network.wifi_psk, "hunter2hunter2", sizeof(c.payload_variant.network.wifi_psk) - 1);
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

static void test_setConfigDisplay_skipsRadioReload()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_display_tag;
    c.payload_variant.display = config.display;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

static void test_setConfigBluetooth_skipsTheRadioReload()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_bluetooth_tag;
    c.payload_variant.bluetooth = config.bluetooth;
    c.payload_variant.bluetooth.enabled = !config.bluetooth.enabled;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

static void test_setConfigSecurity_skipsRadioReload()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_security_tag;
    // Supply a full keypair (both keys present) so the handler takes neither keygen branch -
    // keeps the test deterministic and off the crypto path; radioAffected is what's under test.
    c.payload_variant.security.private_key.size = 32;
    c.payload_variant.security.public_key.size = 32;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

// remove_fixed_position rides SEGMENT_CONFIG only because config.position.fixed_position
// shares the monolithic Config segment with config.lora; it must not reload the radio.
// (set_fixed_position is intentionally not covered here - it dereferences the global
// positionModule, which this unit-test harness does not construct.)
static void test_removeFixedPosition_skipsRadioReload()
{
    config.position.fixed_position = true;
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_remove_fixed_position_tag;
    m.remove_fixed_position = true;
    sendAdmin(m);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
    TEST_ASSERT_FALSE(config.position.fixed_position);
}

// Default-preservation guard: reloadConfig() callers that pass only saveWhat (MenuHandler,
// MenuApplet, portduino - ~35 sites) rely on radioAffected defaulting to true. Pin that: a
// SEGMENT_CONFIG or SEGMENT_CHANNELS save with the argument omitted must still reload.
static void test_reloadConfig_defaultRadioAffected_stillReloads()
{
    usePresetLongFast();
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    service->reloadConfig(SEGMENT_CONFIG);   // radioAffected defaulted
    service->reloadConfig(SEGMENT_CHANNELS); // radioAffected defaulted

    TEST_ASSERT_EQUAL_INT(2, counter.count);
}

// ...and the explicit opt-out must suppress the reload even with SEGMENT_CONFIG set,
// while the save-to-disk still happens (the whole point of separating the two concerns).
static void test_reloadConfig_radioAffectedFalse_skipsReload()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    service->reloadConfig(SEGMENT_CONFIG, /*radioAffected=*/false);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

static void test_setConfigBluetooth_noopSet_doesNotReboot()
{
    rebootAtMsec = 0;
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_bluetooth_tag;
    c.payload_variant.bluetooth = config.bluetooth;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

static void test_setConfigBluetooth_realChange_schedulesReboot()
{
    rebootAtMsec = 0;
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_bluetooth_tag;
    c.payload_variant.bluetooth = config.bluetooth;
    c.payload_variant.bluetooth.enabled = !config.bluetooth.enabled;
    sendSetConfig(c);

    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

static void test_setConfigNetwork_noopSet_doesNotReboot()
{
    rebootAtMsec = 0;
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_network_tag;
    c.payload_variant.network = config.network;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

static void test_setConfigNetwork_realChange_schedulesReboot()
{
    rebootAtMsec = 0;
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_network_tag;
    c.payload_variant.network = config.network;
    c.payload_variant.network.wifi_enabled = !config.network.wifi_enabled;
    sendSetConfig(c);

    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

// A boot-only field (GPIO) must still reboot - this stays true through Tier 2.
static void test_setConfigPosition_gpioChange_schedulesReboot()
{
    rebootAtMsec = 0;
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.rx_gpio = config.position.rx_gpio + 1;
    sendSetConfig(c);

    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

static void test_setConfigPosition_noopSet_doesNotReboot()
{
    rebootAtMsec = 0;
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position; // byte-identical to current
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

static void test_setConfigPosition_liveFieldChange_doesNotReboot()
{
    rebootAtMsec = 0;
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.position_broadcast_secs = config.position.position_broadcast_secs + 60;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

// A module-config-only save must never touch the radio. The frame-toggle menu persists
// moduleConfig.telemetry.*_screen_enabled this way; passing the mask without the explicit
// radioAffected=false would inherit the default of true and needlessly re-init the LoRa chip
// for a screen preference.
static void test_reloadConfig_moduleConfigSegment_skipsReload()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    service->reloadConfig(SEGMENT_MODULECONFIG, /*radioAffected=*/false);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

// reloadConfig() ends with an unconditional nodeDB->saveToDisk(saveWhat), *outside* the
// radioAffected guard. So with the flag false it is exactly equivalent to calling
// saveToDisk(saveWhat) directly - which is what licenses deleting the nine
// `saveToDisk(X); reloadConfig(X, ...)` double-writes from the InkHUD menu. If that
// equivalence ever stops holding, those deletions become silent data loss, so assert it here
// rather than trusting the reading of the code.
static void test_reloadConfig_radioAffectedFalse_isEquivalentToSaveToDisk()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    // Distinguishable value so we can tell a write happened at all.
    config.position.position_broadcast_secs = 4321;

    const int savesBefore = mockMeshService->reloadCalls;
    service->reloadConfig(SEGMENT_CONFIG, /*radioAffected=*/false);

    // No radio reconfigure...
    TEST_ASSERT_EQUAL_INT(0, counter.count);
    // ...and exactly one pass through reloadConfig, i.e. one save, not two.
    TEST_ASSERT_EQUAL_INT(savesBefore + 1, mockMeshService->reloadCalls);
    // The in-memory value survives the call (nothing clobbers config on the save path).
    TEST_ASSERT_EQUAL_UINT32(4321, config.position.position_broadcast_secs);
}

// The explicit shorter delay exists for one caller (InkHUD's wifi-recovery path). Assert the
// trailing parameter actually shortens the schedule rather than being silently ignored.
static void test_applyConfigChange_customRebootSeconds_isHonoured()
{
    rebootAtMsec = 0;
    service->applyConfigChange(SEGMENT_CONFIG, CONFIG_APPLY_REBOOT, 2);
    const uint32_t shortDelay = rebootAtMsec;

    rebootAtMsec = 0;
    service->applyConfigChange(SEGMENT_CONFIG, CONFIG_APPLY_REBOOT);
    const uint32_t defaultDelay = rebootAtMsec;

    TEST_ASSERT_NOT_EQUAL(0, shortDelay);
    TEST_ASSERT_TRUE(shortDelay < defaultDelay);
}

static void test_applyConfigChange_none_persists_andDoesNotReload()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);
    rebootAtMsec = 0;
    const int before = mockMeshService->reloadCalls;

    service->applyConfigChange(SEGMENT_CONFIG, CONFIG_APPLY_NONE);

    TEST_ASSERT_EQUAL_INT(0, counter.count);                         // no radio reconfigure
    TEST_ASSERT_EQUAL_INT(before + 1, mockMeshService->reloadCalls); // did persist, once
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);                       // no reboot
}

static void test_applyConfigChange_noRebootFlag_leavesRebootAtMsecClear()
{
    rebootAtMsec = 0;

    service->applyConfigChange(SEGMENT_MODULECONFIG, CONFIG_APPLY_NONE);

    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

static void test_applyConfigChange_radioAndRebootCompose()
{
    usePresetLongFast();
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);
    rebootAtMsec = 0;

    service->applyConfigChange(SEGMENT_CONFIG, CONFIG_APPLY_RADIO | CONFIG_APPLY_REBOOT);

    TEST_ASSERT_EQUAL_INT(1, counter.count);
    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

static void test_applyConfigChange_radioFlag_triggersReload()
{
    usePresetLongFast();
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);
    rebootAtMsec = 0;

    service->applyConfigChange(SEGMENT_CONFIG, CONFIG_APPLY_RADIO);

    TEST_ASSERT_EQUAL_INT(1, counter.count);
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec); // radio flag alone must not reboot
}

static void test_applyConfigChange_rebootFlag_setsRebootAtMsec()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);
    rebootAtMsec = 0;

    service->applyConfigChange(SEGMENT_CONFIG, CONFIG_APPLY_REBOOT);

    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
    TEST_ASSERT_EQUAL_INT(0, counter.count); // reboot flag alone must not touch the radio
}

// Read live by PositionModule every send, so this must persist without rebooting - that reboot
// is what PR #11181 removed, and this pins it down.
static void test_setSmartPositionEnabled_persistsWithoutReboot()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);
    rebootAtMsec = 0;
    config.position.position_broadcast_smart_enabled = false;

    graphics::menuHandler::setSmartPositionEnabled(true);

    TEST_ASSERT_TRUE(config.position.position_broadcast_smart_enabled);
    TEST_ASSERT_EQUAL_INT(0, counter.count);
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);

    graphics::menuHandler::setSmartPositionEnabled(false);
    TEST_ASSERT_FALSE(config.position.position_broadcast_smart_enabled);
}

// The bug fixed in commit 1: this used to change the flag and never persist it.
static void test_toggleTelemetryScreen_persistsWithoutRadioReloadOrReboot()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);
    rebootAtMsec = 0;
    moduleConfig.telemetry.environment_screen_enabled = false;
    const int before = mockMeshService->reloadCalls;

    graphics::menuHandler::toggleTelemetryScreen(moduleConfig.telemetry.environment_screen_enabled);

    TEST_ASSERT_TRUE(moduleConfig.telemetry.environment_screen_enabled); // flipped
    TEST_ASSERT_EQUAL_INT(before + 1, mockMeshService->reloadCalls);     // and persisted
    TEST_ASSERT_EQUAL_INT(0, counter.count);                             // a screen pref is not a radio change
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);                           // and needs no reboot
}

static void test_toggleTelemetryScreen_togglesBackOffAgain()
{
    moduleConfig.telemetry.power_screen_enabled = true;
    graphics::menuHandler::toggleTelemetryScreen(moduleConfig.telemetry.power_screen_enabled);
    TEST_ASSERT_FALSE(moduleConfig.telemetry.power_screen_enabled);
}

// saveToDisk(SEGMENT_MODULECONFIG) only serialises a sub-message whose has_* flag is set, so a
// field can be assigned, "saved", and still never reach disk - exactly the TAK bug fixed upstream
// in #11216. Drive the real toggle and assert the save path sets has_telemetry, rather than
// asserting values the test itself just wrote.
static void test_toggleTelemetryScreen_savePathSetsHasTelemetry()
{
    moduleConfig.has_telemetry = false;

    graphics::menuHandler::toggleTelemetryScreen(moduleConfig.telemetry.air_quality_screen_enabled);

    TEST_ASSERT_TRUE(moduleConfig.has_telemetry);
}

// A GPIO reassignment is boot-only however it arrives: the pin is claimed during GPS construction.
static void test_setConfigPosition_gpioChangeStillReboots()
{
    config.position.rx_gpio = 0; // known start state
    rebootAtMsec = 0;
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.rx_gpio = 17;
    sendSetConfig(c);

    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

static void test_setConfigPosition_gpsDisableIsLive_doesNotReboot()
{
    config.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_ENABLED; // known start state
    config.position.fixed_position = true; // keep the nested clearLocalPosition save out of this test
    rebootAtMsec = 0;

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_DISABLED;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_INT(meshtastic_Config_PositionConfig_GpsMode_DISABLED, (int)config.position.gps_mode);
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

static void test_setConfigPosition_gpsEnableIsLive_doesNotReboot()
{
    config.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_DISABLED; // known start state
    rebootAtMsec = 0;
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_ENABLED;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_INT(meshtastic_Config_PositionConfig_GpsMode_ENABLED, (int)config.position.gps_mode); // persisted
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
    TEST_ASSERT_EQUAL_INT(0, counter.count); // and still no reason to touch the radio
}

// ...and so does the reverse: there is no driver to enable until a boot has constructed one.
static void test_setConfigPosition_gpsFromNotPresent_stillReboots()
{
    config.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_NOT_PRESENT; // known start state
    rebootAtMsec = 0;
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_ENABLED;
    sendSetConfig(c);

    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

// The exemption is for gps_mode alone - it must not smuggle a genuinely boot-only field past the
// memcmp fail-safe when both change in the same set.
static void test_setConfigPosition_gpsToggleWithGpioChange_stillReboots()
{
    config.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_DISABLED; // known start state
    config.position.rx_gpio = 0;
    rebootAtMsec = 0;
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_ENABLED;
    c.payload_variant.position.rx_gpio = 17;
    sendSetConfig(c);

    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

// The live exemption is exactly one pair. Declaring the GPS absent tears down state that only
// boot rebuilds, so it stays on the reboot path...
static void test_setConfigPosition_gpsToNotPresent_stillReboots()
{
    config.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_ENABLED; // known start state
    config.position.fixed_position = true;
    rebootAtMsec = 0;
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_NOT_PRESENT;
    sendSetConfig(c);

    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

// ...and the reboot axis on its own: a boot-only field inside a transaction reboots at the commit
// without dragging the radio reconfigure along with it. rx_gpio rather than gps_mode - the latter
// is applied live now, so it would no longer exercise the reboot axis at all.
static void test_transaction_gpioSet_reboots_butDoesNotReloadRadio()
{
    config.position.rx_gpio = 0; // known start state
    rebootAtMsec = 0;
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.rx_gpio = 17;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec); // deferred until the commit

    sendCommitEdit();

    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

// Boot-only settings are not actually live in RAM. Expiry must finish the same reboot the commit
// would have requested, or it persists a value that cannot take effect until some unrelated reboot.
static void test_abandonedTransaction_rebootingFieldRebootsOnExpiry()
{
    config.position.rx_gpio = 0; // a genuinely boot-only field, so the drop is a real drop
    rebootAtMsec = 0;

    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.rx_gpio = 17;
    sendSetConfig(c);

    testAdmin->ageEditTransaction();
    sendGetDeviceMetadata();

    TEST_ASSERT_FALSE(testAdmin->editTransactionOpen());
    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
    TEST_ASSERT_EQUAL_UINT32(1, disableBluetoothCallCountForTest);
}

static void test_abandonedTransaction_timerExpiresWithoutAdminTraffic()
{
    config.position.rx_gpio = 0;
    rebootAtMsec = 0;

    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.rx_gpio = 17;
    sendSetConfig(c);

    testAdmin->ageEditTransaction();
    testAdmin->runTransactionTimer();

    TEST_ASSERT_FALSE(testAdmin->editTransactionOpen());
    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
    TEST_ASSERT_EQUAL_UINT32(1, disableBluetoothCallCountForTest);
}

static void test_editTransactionTimer_isDormantUntilTransactionBegins()
{
    TEST_ASSERT_FALSE(testAdmin->editTransactionTimerEnabled());
    TEST_ASSERT_EQUAL_UINT32(INT32_MAX, testAdmin->editTransactionTimerInterval());
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testAdmin->runTransactionTimer());

    sendBeginEdit();
    TEST_ASSERT_TRUE(testAdmin->editTransactionTimerEnabled());
    TEST_ASSERT_EQUAL_UINT32(60 * 1000, testAdmin->editTransactionTimerInterval());

    sendCommitEdit();
    TEST_ASSERT_FALSE(testAdmin->editTransactionTimerEnabled());
    TEST_ASSERT_EQUAL_UINT32(INT32_MAX, testAdmin->editTransactionTimerInterval());
    TEST_ASSERT_EQUAL_INT32(INT32_MAX, testAdmin->runTransactionTimer());
}

static meshtastic_Channel makePlainPrimaryChannel(const char *name)
{
    meshtastic_Channel channel = makeChannel(0, meshtastic_Channel_Role_PRIMARY, name, DEFAULT_KEY, 1);
    channel.settings.psk.size = 0;
    return channel;
}

static void sendSetConfig(const meshtastic_Config &c);
static void sendSetModuleConfig(const meshtastic_ModuleConfig &mc);

static void useLicensedHamNarrowSlow()
{
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_ITU2_125CM;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_NARROW_SLOW;
    owner.is_licensed = true;
    initRegion();
    RadioInterface::uses_default_frequency_slot = true;
}

static void test_setChannel_hamDefaultNameExplicitToImplicit_doesNotReloadRadio()
{
    useLicensedHamNarrowSlow();
    sendSetChannel(makePlainPrimaryChannel("NarrowSlow"));
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendSetChannel(makePlainPrimaryChannel(""));

    TEST_ASSERT_EQUAL_STRING("NarrowSlow", channels.getName(channels.getPrimaryIndex()));
    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

static void test_setChannel_hamDefaultNameImplicitToExplicit_doesNotReloadRadio()
{
    useLicensedHamNarrowSlow();
    sendSetChannel(makePlainPrimaryChannel(""));
    TEST_ASSERT_EQUAL_STRING("NarrowSlow", channels.getName(channels.getPrimaryIndex()));
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendSetChannel(makePlainPrimaryChannel("NarrowSlow"));

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

static void test_setChannel_mqttFlagChange_doesNotReloadRadio()
{
    usePresetLongFast();
    meshtastic_Channel channel = makeChannel(0, meshtastic_Channel_Role_PRIMARY, "LongFast", DEFAULT_KEY, 1);
    sendSetChannel(channel);
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    channel.settings.uplink_enabled = !channel.settings.uplink_enabled;
    sendSetChannel(channel);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

static void test_setChannel_noop_doesNotReloadRadio()
{
    usePresetLongFast();
    const meshtastic_Channel channel = makeChannel(0, meshtastic_Channel_Role_PRIMARY, "LongFast", DEFAULT_KEY, 1);
    sendSetChannel(channel);
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendSetChannel(channel);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

static void test_setChannel_primaryNameChange_triggersRadioReload()
{
    usePresetLongFast();
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "LongFast", DEFAULT_KEY, 1));
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "FieldTest", DEFAULT_KEY, 1));

    TEST_ASSERT_EQUAL_INT(1, counter.count);
}

static void test_setChannel_primaryNameChangeWithExplicitFrequency_doesNotReloadRadio()
{
    usePresetLongFast();
    config.lora.override_frequency = 915.0f;
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "LongFast", DEFAULT_KEY, 1));
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "FieldTest", DEFAULT_KEY, 1));

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

static void test_setChannel_primaryNameChangeWithPersistedHashSlot_reloadsRadio()
{
    usePresetLongFast();
    config.lora.channel_num = 1;
    // Native tests do not initialize the radio-derived default-slot flag.
    RadioInterface::uses_default_frequency_slot = true;
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "LongFast", DEFAULT_KEY, 1));
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "FieldTest", DEFAULT_KEY, 1));

    TEST_ASSERT_EQUAL_INT(1, counter.count);
}

static void test_setChannel_pskChange_doesNotReloadRadio()
{
    usePresetLongFast();
    meshtastic_Channel channel = makeChannel(0, meshtastic_Channel_Role_PRIMARY, "LongFast", DEFAULT_KEY, 1);
    sendSetChannel(channel);
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    channel.settings.psk.size = sizeof(CUSTOM_KEY);
    memcpy(channel.settings.psk.bytes, CUSTOM_KEY, sizeof(CUSTOM_KEY));
    sendSetChannel(channel);

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

static void test_setConfigLora_noop_doesNotReloadRadio()
{
    usePresetLongFast();
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_lora_tag;
    c.payload_variant.lora = config.lora;
    TEST_ASSERT_EQUAL_INT(0, counter.count);
    sendSetConfig(c);

    TEST_ASSERT_FALSE(mockMeshService->lastRadioAffected);
    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

// A LoRa field the modem derives nothing from, and the mutation that changes it. Driven one field
// per set: bundling them into a single message passes as long as *none* fires, so a field that gets
// mis-classified later hides behind its neighbours instead of naming itself.
struct LoraNonRadioField {
    const char *name;
    void (*mutate)(meshtastic_Config_LoRaConfig &);
};

// Persisted policy: read by the router, MQTT and duty-cycle logic, never by RadioInterface.
static const LoraNonRadioField loraPolicyFields[] = {
    {"hop_limit", [](meshtastic_Config_LoRaConfig &l) { l.hop_limit = l.hop_limit + 1; }},
    {"ignore_mqtt", [](meshtastic_Config_LoRaConfig &l) { l.ignore_mqtt = !l.ignore_mqtt; }},
    {"config_ok_to_mqtt", [](meshtastic_Config_LoRaConfig &l) { l.config_ok_to_mqtt = !l.config_ok_to_mqtt; }},
    {"override_duty_cycle", [](meshtastic_Config_LoRaConfig &l) { l.override_duty_cycle = !l.override_duty_cycle; }},
    {"ignore_incoming",
     [](meshtastic_Config_LoRaConfig &l) {
         l.ignore_incoming_count = 1;
         l.ignore_incoming[0] = 0x12345678;
     }},
};

// Applied live by the admin setter itself, so a full modem reconfigure would be redundant.
static const LoraNonRadioField loraLiveHardwareFields[] = {
    {"tx_enabled", [](meshtastic_Config_LoRaConfig &l) { l.tx_enabled = !l.tx_enabled; }},
    {"pa_fan_disabled", [](meshtastic_Config_LoRaConfig &l) { l.pa_fan_disabled = !l.pa_fan_disabled; }},
};

static void assertLoraFieldsDoNotReloadRadio(const LoraNonRadioField *fields, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        usePresetLongFast(); // reset, so the previous iteration's write doesn't carry over
        ConfigChangedCounter counter;
        counter.observe(&service->configChanged);

        meshtastic_Config c = meshtastic_Config_init_zero;
        c.which_payload_variant = meshtastic_Config_lora_tag;
        c.payload_variant.lora = config.lora;
        fields[i].mutate(c.payload_variant.lora);
        sendSetConfig(c);

        TEST_ASSERT_EQUAL_INT_MESSAGE(0, counter.count, fields[i].name);
    }
}

static void test_setConfigLora_policyOnlyChange_doesNotReloadRadio()
{
    assertLoraFieldsDoNotReloadRadio(loraPolicyFields, sizeof(loraPolicyFields) / sizeof(loraPolicyFields[0]));
}

static void test_setConfigLora_liveHardwareFields_dontReloadRadio()
{
    assertLoraFieldsDoNotReloadRadio(loraLiveHardwareFields, sizeof(loraLiveHardwareFields) / sizeof(loraLiveHardwareFields[0]));
}

static void test_setConfigLora_realChange_triggersRadioReload()
{
    usePresetLongFast();
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_lora_tag;
    c.payload_variant.lora = config.lora;
    c.payload_variant.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_INT(1, counter.count);
}

static void test_setConfigNetwork_redactedSecretNoop_doesNotReboot()
{
    strncpy(config.network.wifi_psk, "existing-test-secret", sizeof(config.network.wifi_psk) - 1);
    rebootAtMsec = 0;
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_network_tag;
    c.payload_variant.network = config.network;
    strncpy(c.payload_variant.network.wifi_psk, "sekrit", sizeof(c.payload_variant.network.wifi_psk) - 1);
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
    TEST_ASSERT_EQUAL_STRING("existing-test-secret", config.network.wifi_psk);
}

static void test_setConfigSecurity_noopSet_doesNotReboot()
{
    config.has_security = true;
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.security.private_key.size = 32;
    config.security.public_key.size = 32;
    memset(config.security.private_key.bytes, 0x11, 32);
    memset(config.security.public_key.bytes, 0x22, 32);
    rebootAtMsec = 0;

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_security_tag;
    c.payload_variant.security = config.security;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_UINT32(0, disableBluetoothCallCountForTest);
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

static void test_setConfigSecurity_realChange_schedulesReboot()
{
    config.has_security = true;
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.security.private_key.size = 32;
    config.security.public_key.size = 32;
    memset(config.security.private_key.bytes, 0x11, 32);
    memset(config.security.public_key.bytes, 0x22, 32);
    rebootAtMsec = 0;

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_security_tag;
    c.payload_variant.security = config.security;
    c.payload_variant.security.debug_log_api_enabled = true;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_UINT32(1, disableBluetoothCallCountForTest);
    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

static void test_setConfigSecurity_rejectedManagedNoop_doesNotReboot()
{
    config.has_security = true;
    config.security = meshtastic_Config_SecurityConfig_init_zero;
    config.security.private_key.size = 32;
    config.security.public_key.size = 32;
    memset(config.security.private_key.bytes, 0x11, 32);
    memset(config.security.public_key.bytes, 0x22, 32);
    rebootAtMsec = 0;

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_security_tag;
    c.payload_variant.security = config.security;
    c.payload_variant.security.is_managed = true;
    sendSetConfig(c);

    TEST_ASSERT_FALSE(config.security.is_managed);
    TEST_ASSERT_EQUAL_UINT32(0, disableBluetoothCallCountForTest);
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

static void test_setModuleConfigMqtt_realChangeRebootsAndDisablesBluetooth()
{
    moduleConfig.has_mqtt = true;
    moduleConfig.mqtt = meshtastic_ModuleConfig_MQTTConfig_init_zero;
    meshtastic_ModuleConfig mc = meshtastic_ModuleConfig_init_zero;
    mc.which_payload_variant = meshtastic_ModuleConfig_mqtt_tag;
    mc.payload_variant.mqtt = moduleConfig.mqtt;
    mc.payload_variant.mqtt.encryption_enabled = true;
    rebootAtMsec = 0;

    sendSetModuleConfig(mc);

    TEST_ASSERT_EQUAL_UINT32(1, disableBluetoothCallCountForTest);
    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

static void test_setModuleConfigMqtt_redactedSecretNoop_doesNotRebootOrDisableBluetooth()
{
    moduleConfig.has_mqtt = true;
    moduleConfig.mqtt = meshtastic_ModuleConfig_MQTTConfig_init_zero;
    strncpy(moduleConfig.mqtt.password, "actual-password", sizeof(moduleConfig.mqtt.password) - 1);
    meshtastic_ModuleConfig mc = meshtastic_ModuleConfig_init_zero;
    mc.which_payload_variant = meshtastic_ModuleConfig_mqtt_tag;
    mc.payload_variant.mqtt = moduleConfig.mqtt;
    strncpy(mc.payload_variant.mqtt.password, "sekrit", sizeof(mc.payload_variant.mqtt.password) - 1);
    rebootAtMsec = 0;

    sendSetModuleConfig(mc);

    TEST_ASSERT_EQUAL_STRING("actual-password", moduleConfig.mqtt.password);
    TEST_ASSERT_EQUAL_UINT32(0, disableBluetoothCallCountForTest);
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

static void test_setModuleConfigSerial_noop_doesNotRebootOrDisableBluetooth()
{
    moduleConfig.has_serial = true;
    moduleConfig.serial = meshtastic_ModuleConfig_SerialConfig_init_zero;
    meshtastic_ModuleConfig mc = meshtastic_ModuleConfig_init_zero;
    mc.which_payload_variant = meshtastic_ModuleConfig_serial_tag;
    mc.payload_variant.serial = moduleConfig.serial;
    rebootAtMsec = 0;

    sendSetModuleConfig(mc);

    TEST_ASSERT_EQUAL_UINT32(0, disableBluetoothCallCountForTest);
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

static void test_setModuleConfigSerial_realChangeRebootsAndDisablesBluetooth()
{
    moduleConfig.has_serial = true;
    moduleConfig.serial = meshtastic_ModuleConfig_SerialConfig_init_zero;
    meshtastic_ModuleConfig mc = meshtastic_ModuleConfig_init_zero;
    mc.which_payload_variant = meshtastic_ModuleConfig_serial_tag;
    mc.payload_variant.serial = moduleConfig.serial;
    mc.payload_variant.serial.echo = true;
    rebootAtMsec = 0;

    sendSetModuleConfig(mc);

    TEST_ASSERT_EQUAL_UINT32(1, disableBluetoothCallCountForTest);
    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

static void test_setModuleConfigTelemetry_noop_doesNotRebootOrDisableBluetooth()
{
    moduleConfig.has_telemetry = true;
    moduleConfig.telemetry = meshtastic_ModuleConfig_TelemetryConfig_init_zero;
    moduleConfig.telemetry.device_update_interval = 300;
    meshtastic_ModuleConfig mc = meshtastic_ModuleConfig_init_zero;
    mc.which_payload_variant = meshtastic_ModuleConfig_telemetry_tag;
    mc.payload_variant.telemetry = moduleConfig.telemetry;
    rebootAtMsec = 0;

    sendSetModuleConfig(mc);

    TEST_ASSERT_EQUAL_UINT32(0, disableBluetoothCallCountForTest);
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

static void test_setModuleConfigTelemetry_realChangeRebootsAndDisablesBluetooth()
{
    moduleConfig.has_telemetry = true;
    moduleConfig.telemetry = meshtastic_ModuleConfig_TelemetryConfig_init_zero;
    moduleConfig.telemetry.device_update_interval = 300;
    meshtastic_ModuleConfig mc = meshtastic_ModuleConfig_init_zero;
    mc.which_payload_variant = meshtastic_ModuleConfig_telemetry_tag;
    mc.payload_variant.telemetry = moduleConfig.telemetry;
    mc.payload_variant.telemetry.device_update_interval = 600;
    rebootAtMsec = 0;

    sendSetModuleConfig(mc);

    TEST_ASSERT_EQUAL_UINT32(1, disableBluetoothCallCountForTest);
    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

static void test_transaction_duplicateBegin_preservesRadioReload()
{
    usePresetLongFast();
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_lora_tag;
    c.payload_variant.lora = config.lora;
    c.payload_variant.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    sendSetConfig(c);
    sendBeginEdit();
    sendCommitEdit();

    TEST_ASSERT_EQUAL_INT(1, counter.count);
}

static void test_transaction_duplicateBegin_preservesReboot()
{
    config.position.rx_gpio = 0;
    rebootAtMsec = 0;

    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.rx_gpio = 17;
    sendSetConfig(c);
    sendBeginEdit();
    sendCommitEdit();

    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

static void test_transaction_liveOnlyCommit_doesNotDisableBluetooth()
{
    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.position_broadcast_secs = config.position.position_broadcast_secs + 60;
    sendSetConfig(c);
    sendCommitEdit();

    TEST_ASSERT_EQUAL_UINT32(0, disableBluetoothCallCountForTest);
}

static void test_transaction_mqttNoop_keepsBluetoothUntilCommit()
{
    moduleConfig.has_mqtt = true;
    moduleConfig.mqtt = meshtastic_ModuleConfig_MQTTConfig_init_zero;
    strncpy(moduleConfig.mqtt.password, "actual-password", sizeof(moduleConfig.mqtt.password) - 1);
    meshtastic_ModuleConfig mc = meshtastic_ModuleConfig_init_zero;
    mc.which_payload_variant = meshtastic_ModuleConfig_mqtt_tag;
    mc.payload_variant.mqtt = moduleConfig.mqtt;
    strncpy(mc.payload_variant.mqtt.password, "sekrit", sizeof(mc.payload_variant.mqtt.password) - 1);

    sendBeginEdit();
    sendSetModuleConfig(mc);
    TEST_ASSERT_EQUAL_UINT32(0, disableBluetoothCallCountForTest);
    sendCommitEdit();

    TEST_ASSERT_EQUAL_UINT32(0, disableBluetoothCallCountForTest);
}

static void test_transaction_mqttRealChange_disablesBluetoothAtCommit()
{
    moduleConfig.has_mqtt = true;
    moduleConfig.mqtt = meshtastic_ModuleConfig_MQTTConfig_init_zero;
    meshtastic_ModuleConfig mc = meshtastic_ModuleConfig_init_zero;
    mc.which_payload_variant = meshtastic_ModuleConfig_mqtt_tag;
    mc.payload_variant.mqtt = moduleConfig.mqtt;
    mc.payload_variant.mqtt.encryption_enabled = true;
    rebootAtMsec = 0;

    sendBeginEdit();
    sendSetModuleConfig(mc);
    TEST_ASSERT_EQUAL_UINT32(0, disableBluetoothCallCountForTest);
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
    sendCommitEdit();

    TEST_ASSERT_EQUAL_UINT32(1, disableBluetoothCallCountForTest);
    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

static void test_transaction_rebootingCommit_disablesBluetooth()
{
    config.position.rx_gpio = 0;
    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.rx_gpio = 17;
    sendSetConfig(c);
    sendCommitEdit();

    TEST_ASSERT_EQUAL_UINT32(1, disableBluetoothCallCountForTest);
}

static void test_transaction_serialNoop_keepsBluetoothUntilCommit()
{
    moduleConfig.has_serial = true;
    moduleConfig.serial = meshtastic_ModuleConfig_SerialConfig_init_zero;
    meshtastic_ModuleConfig mc = meshtastic_ModuleConfig_init_zero;
    mc.which_payload_variant = meshtastic_ModuleConfig_serial_tag;
    mc.payload_variant.serial = moduleConfig.serial;

    sendBeginEdit();
    sendSetModuleConfig(mc);
    TEST_ASSERT_EQUAL_UINT32(0, disableBluetoothCallCountForTest);
    sendCommitEdit();

    TEST_ASSERT_EQUAL_UINT32(0, disableBluetoothCallCountForTest);
}

static void test_transaction_serialRealChange_disablesBluetoothAtCommit()
{
    moduleConfig.has_serial = true;
    moduleConfig.serial = meshtastic_ModuleConfig_SerialConfig_init_zero;
    meshtastic_ModuleConfig mc = meshtastic_ModuleConfig_init_zero;
    mc.which_payload_variant = meshtastic_ModuleConfig_serial_tag;
    mc.payload_variant.serial = moduleConfig.serial;
    mc.payload_variant.serial.echo = true;
    rebootAtMsec = 0;

    sendBeginEdit();
    sendSetModuleConfig(mc);
    TEST_ASSERT_EQUAL_UINT32(0, disableBluetoothCallCountForTest);
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
    sendCommitEdit();

    TEST_ASSERT_EQUAL_UINT32(1, disableBluetoothCallCountForTest);
    TEST_ASSERT_NOT_EQUAL(0, rebootAtMsec);
}

static void assertUsToHamTransactionReloadsOnce(const char *channelName)
{
    usePresetLongFast();
    sendSetChannel(makeChannel(0, meshtastic_Channel_Role_PRIMARY, "", DEFAULT_KEY, 1));
    owner.is_licensed = true;
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_lora_tag;
    c.payload_variant.lora = config.lora;
    c.payload_variant.lora.region = meshtastic_Config_LoRaConfig_RegionCode_ITU2_125CM;
    c.payload_variant.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_NARROW_SLOW;
    sendSetConfig(c);
    sendSetChannel(makePlainPrimaryChannel(channelName));
    sendCommitEdit();

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_ITU2_125CM, config.lora.region);
    TEST_ASSERT_EQUAL_INT(1, counter.count);
}

static void test_transaction_usToHamWithExplicitDefaultName_reloadsRadioOnce()
{
    assertUsToHamTransactionReloadsOnce("NarrowSlow");
}

static void test_transaction_usToHamWithImplicitDefaultName_reloadsRadioOnce()
{
    assertUsToHamTransactionReloadsOnce("");
}

// -----------------------------------------------------------------------
// Node menu mute toggle (graphics::menuHandler::toggleNodeMuted)
// -----------------------------------------------------------------------
//
// Reachable only since the mute branch was lifted out of its banner-callback lambda; the lambda
// runs via screen->showOverlayBanner(), so nothing in MenuHandler.cpp was testable before.

#if HAS_SCREEN
static void test_toggleNodeMuted_flipsBitAndSkipsRadioReload()
{
    nodeDB->getOrCreateMeshNode(TEST_NODE_NUM);
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    graphics::menuHandler::toggleNodeMuted(TEST_NODE_NUM);
    TEST_ASSERT_TRUE(nodeInfoLiteIsMuted(nodeDB->getMeshNode(TEST_NODE_NUM)));
    TEST_ASSERT_EQUAL_INT(0, counter.count);

    graphics::menuHandler::toggleNodeMuted(TEST_NODE_NUM);
    TEST_ASSERT_FALSE(nodeInfoLiteIsMuted(nodeDB->getMeshNode(TEST_NODE_NUM)));
    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

static void test_toggleNodeMuted_unknownNodeDoesNothing()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    graphics::menuHandler::toggleNodeMuted(0xDEADBEEF); // never added to the DB

    TEST_ASSERT_EQUAL_INT(0, counter.count);
    TEST_ASSERT_NULL(nodeDB->getMeshNode(0xDEADBEEF));
}

// This was a characterization of a known defect: flipping one NodeInfoLite bit called bare
// nodeDB->saveToDisk(), rewriting all five segments. That fix has now landed, so the assertion
// is inverted as its earlier form said it would be - only nodes.proto comes back, and the other
// four stay gone. saveToDisk() is not virtual, so the mask is still observed through its effect.
static void test_toggleNodeMuted_writesOnlyTheNodeDatabase()
{
    nodeDB->getOrCreateMeshNode(TEST_NODE_NUM);

    const char *otherSegments[] = {configFileName, moduleConfigFileName, deviceStateFileName, channelFileName};
    for (const char *f : otherSegments)
        FSCom.remove(f);
    FSCom.remove(nodeDatabaseFileName);

    graphics::menuHandler::toggleNodeMuted(TEST_NODE_NUM);

    TEST_ASSERT_TRUE_MESSAGE(FSCom.exists(nodeDatabaseFileName), nodeDatabaseFileName);
    for (const char *f : otherSegments)
        TEST_ASSERT_FALSE_MESSAGE(FSCom.exists(f), f);
}

// -----------------------------------------------------------------------
// BaseUI region chooser preset default (graphics::menuHandler::presetForRegionSelection)
// -----------------------------------------------------------------------
//
// Out-of-box US setup starts on LongTurbo. Each guard below is load-bearing: widening the rule past
// "first region ever chosen, US, no preset on record" re-presets nodes that already have an opinion.

// `region` is the region still in place when the user highlights `selected`.
static meshtastic_Config_LoRaConfig loraAt(meshtastic_Config_LoRaConfig_RegionCode region,
                                           meshtastic_Config_LoRaConfig_ModemPreset preset, bool usePreset = true)
{
    meshtastic_Config_LoRaConfig lora = meshtastic_Config_LoRaConfig_init_default;
    lora.region = region;
    lora.modem_preset = preset;
    lora.use_preset = usePreset;
    return lora;
}

#ifndef USERPREFS_LORACONFIG_MODEM_PRESET
static void test_presetForRegionSelection_firstUsSelectionDefaultsToLongTurbo()
{
    const meshtastic_Config_LoRaConfig lora =
        loraAt(meshtastic_Config_LoRaConfig_RegionCode_UNSET, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_TURBO,
                      graphics::menuHandler::presetForRegionSelection(lora, meshtastic_Config_LoRaConfig_RegionCode_US));

    // Unusable unless US offers it: applyLoraRegion()'s reconciliation would throw it straight back.
    TEST_ASSERT_TRUE_MESSAGE(getRegion(meshtastic_Config_LoRaConfig_RegionCode_US)
                                 ->supportsPreset(meshtastic_Config_LoRaConfig_ModemPreset_LONG_TURBO),
                             "US no longer supports LongTurbo");
}
#else
// A pinned preset owns the decision outright.
static void test_presetForRegionSelection_pinnedUserprefWins()
{
    const meshtastic_Config_LoRaConfig_ModemPreset pinned = USERPREFS_LORACONFIG_MODEM_PRESET;
    const meshtastic_Config_LoRaConfig lora = loraAt(meshtastic_Config_LoRaConfig_RegionCode_UNSET, pinned);

    TEST_ASSERT_EQUAL(pinned, graphics::menuHandler::presetForRegionSelection(lora, meshtastic_Config_LoRaConfig_RegionCode_US));
}
#endif

// US on a node that already has a region is a region change, not first-time setup.
static void test_presetForRegionSelection_laterUsSelectionKeepsCurrentPreset()
{
    const meshtastic_Config_LoRaConfig lora =
        loraAt(meshtastic_Config_LoRaConfig_RegionCode_EU_868, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST,
                      graphics::menuHandler::presetForRegionSelection(lora, meshtastic_Config_LoRaConfig_RegionCode_US));
}

// The default is US-only; no other region's first selection is touched.
static void test_presetForRegionSelection_firstNonUsSelectionKeepsCurrentPreset()
{
    const meshtastic_Config_LoRaConfig lora =
        loraAt(meshtastic_Config_LoRaConfig_RegionCode_UNSET, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);

    for (auto region : {meshtastic_Config_LoRaConfig_RegionCode_EU_868, meshtastic_Config_LoRaConfig_RegionCode_ANZ,
                        meshtastic_Config_LoRaConfig_RegionCode_JP})
        TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST,
                          graphics::menuHandler::presetForRegionSelection(lora, region));
}

// A preset off the install default is a preference on record (phone app, admin, preset menu).
static void test_presetForRegionSelection_respectsAPresetAlreadyChosen()
{
    const meshtastic_Config_LoRaConfig lora =
        loraAt(meshtastic_Config_LoRaConfig_RegionCode_UNSET, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST,
                      graphics::menuHandler::presetForRegionSelection(lora, meshtastic_Config_LoRaConfig_RegionCode_US));
}

// use_preset false means raw bandwidth/SF/CR: rewriting modem_preset only misleads the preset menu.
static void test_presetForRegionSelection_ignoresNodesOnRawModemSettings()
{
    const meshtastic_Config_LoRaConfig lora = loraAt(meshtastic_Config_LoRaConfig_RegionCode_UNSET,
                                                     meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, /*usePreset=*/false);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST,
                      graphics::menuHandler::presetForRegionSelection(lora, meshtastic_Config_LoRaConfig_RegionCode_US));
}
#endif // HAS_SCREEN

// -----------------------------------------------------------------------
// Edit-transaction deferral: the per-field radio/reboot decisions must survive it
//
// Every test above runs outside a transaction, where reloadConfig()'s
// `saveWhat & (SEGMENT_CONFIG | SEGMENT_CHANNELS)` bitmask independently blocks a node-DB-only
// save from reaching the radio. Inside a transaction that safety net is gone: saveChanges()
// defers, and the commit persists under a fixed full-segment mask, so the bitmask passes and
// the only thing left deciding whether the SX126x is reconfigured is the accumulated
// radioAffected flag. Phone apps write config through transactions, so this is the path that
// matters most - and the one where an accidentally-defaulted `radioAffected = true` would
// silently reopen the WisMesh Tag favorite crash (#11146).
//
// These assert both axes independently: reloadCalls (did we write at all, and once) and
// configChanged (did the radio actually get reconfigured).
// -----------------------------------------------------------------------

static const NodeNum TXN_NODE_NUM = 0x0BADF00D;

// Dispatch a set_module_config admin message carrying one ModuleConfig sub-message.
static void sendSetModuleConfig(const meshtastic_ModuleConfig &mc)
{
    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_set_module_config_tag;
    m.set_module_config = mc;
    sendAdmin(m);
}

// The headline guard: favoriting a node inside a transaction must not reconfigure the radio when
// the transaction commits. Outside a transaction the segment bitmask makes this unreachable; here
// it is reachable, and only radioAffected=false keeps it shut.
static void test_transaction_favoriteNode_doesNotReloadRadioAtCommit()
{
    meshtastic_NodeInfoLite *node = nodeDB->getOrCreateMeshNode(TXN_NODE_NUM);
    nodeInfoLiteSetBit(node, NODEINFO_BITFIELD_IS_FAVORITE_MASK, false); // known start state
    rebootAtMsec = 0;
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendBeginEdit();
    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_set_favorite_node_tag;
    m.set_favorite_node = TXN_NODE_NUM;
    sendAdmin(m);

    // Deferred: nothing written, nothing reconfigured, while the transaction is open.
    TEST_ASSERT_EQUAL_INT(0, mockMeshService->reloadCalls);
    TEST_ASSERT_EQUAL_INT(0, counter.count);

    sendCommitEdit();

    TEST_ASSERT_EQUAL_INT(1, mockMeshService->reloadCalls); // written exactly once, at the commit
    TEST_ASSERT_EQUAL_INT(0, counter.count);                // ...but the radio was left alone
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);              // ...and so was the reboot
    TEST_ASSERT_TRUE(nodeInfoLiteIsFavorite(nodeDB->getMeshNode(TXN_NODE_NUM)));
}

// Same shape via the muted-node handler, which flips unconditionally (no protected-cap gate).
static void test_transaction_toggleMutedNode_doesNotReloadRadioAtCommit()
{
    nodeDB->getOrCreateMeshNode(TXN_NODE_NUM);
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendBeginEdit();
    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_toggle_muted_node_tag;
    m.toggle_muted_node = TXN_NODE_NUM;
    sendAdmin(m);
    sendCommitEdit();

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

// Module config never feeds RadioInterface::reconfigure() (which reads config.lora), so a
// module-config set inside a transaction must not reconfigure at commit either.
static void test_transaction_moduleConfigSet_doesNotReloadRadioAtCommit()
{
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendBeginEdit();
    meshtastic_ModuleConfig mc = meshtastic_ModuleConfig_init_zero;
    mc.which_payload_variant = meshtastic_ModuleConfig_telemetry_tag;
    mc.payload_variant.telemetry = moduleConfig.telemetry;
    mc.payload_variant.telemetry.device_update_interval = moduleConfig.telemetry.device_update_interval + 60;
    sendSetModuleConfig(mc);
    sendCommitEdit();

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

// The position case makes a *nested* saveChanges() call when the GPS is switched off with no
// fixed position. That inner call must not opt the whole transaction into a radio reload.
static void test_transaction_positionGpsOffNestedSave_doesNotReloadRadioAtCommit()
{
    config.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_ENABLED; // known start state
    config.position.fixed_position = false;                                      // required for the nested-save branch
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_DISABLED;
    sendSetConfig(c);
    sendCommitEdit();

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

// Regression guard the other way: a real LoRa change inside a transaction must still reconfigure
// the radio - once, at the commit. Narrowing must not have swallowed the legitimate case.
static void test_transaction_loraSet_stillReloadsRadioAtCommit()
{
    usePresetLongFast();
    rebootAtMsec = 0;
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_lora_tag;
    c.payload_variant.lora = config.lora;
    c.payload_variant.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_INT(0, counter.count); // still deferred

    sendCommitEdit();

    TEST_ASSERT_EQUAL_INT(1, counter.count);
    // LoRa applies live via the configChanged observer, so the region-already-set case must not
    // also reboot - the two axes are decided separately.
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

// A batch whose every member is live-appliable must come out of the commit doing neither.
static void test_transaction_liveOnlyBatch_neitherRebootsNorReloads()
{
    rebootAtMsec = 0;
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.position_broadcast_secs = config.position.position_broadcast_secs + 60;
    sendSetConfig(c);
    sendCommitEdit();

    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

// The accumulated decisions are per-transaction: a LoRa transaction must not leave the next,
// node-DB-only transaction reconfiguring the radio.
static void test_transaction_flagsDoNotLeakIntoTheNextTransaction()
{
    usePresetLongFast();
    nodeDB->getOrCreateMeshNode(TXN_NODE_NUM);

    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_lora_tag;
    c.payload_variant.lora = config.lora;
    c.payload_variant.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    sendSetConfig(c);
    sendCommitEdit();

    // Second transaction: node-DB metadata only. Start counting after the first commit.
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendBeginEdit();
    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_toggle_muted_node_tag;
    m.toggle_muted_node = TXN_NODE_NUM;
    sendAdmin(m);
    sendCommitEdit();

    TEST_ASSERT_EQUAL_INT(0, counter.count);
}

// A commit with no matching begin still persists (harmless), but must not invent a radio reload
// or a reboot out of the parameter defaults.
static void test_commitWithoutBegin_persistsButDoesNotReloadOrReboot()
{
    rebootAtMsec = 0;
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendCommitEdit();

    TEST_ASSERT_EQUAL_INT(1, mockMeshService->reloadCalls);
    TEST_ASSERT_EQUAL_INT(0, counter.count);
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

// The abandonment path retires a transaction *outside* commit_edit_settings, so it decides both
// axes on its own. It must reach the same answers the commit would have, not fall back to the
// old implicit "reload the radio" - an abandoned display-only batch has no more business
// reprogramming the SX126x than a committed one does.
static void test_abandonedTransaction_liveOnlyBatch_expiresWithoutReloadOrReboot()
{
    rebootAtMsec = 0;
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_position_tag;
    c.payload_variant.position = config.position;
    c.payload_variant.position.position_broadcast_secs = config.position.position_broadcast_secs + 60;
    sendSetConfig(c);

    const int before = mockMeshService->reloadCalls;
    testAdmin->ageEditTransaction();
    sendGetDeviceMetadata(); // any later admin message retires the stale transaction

    TEST_ASSERT_FALSE(testAdmin->editTransactionOpen());
    TEST_ASSERT_EQUAL_INT(before + 1, mockMeshService->reloadCalls); // the deferred write still lands
    TEST_ASSERT_EQUAL_INT(0, counter.count);
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

// The guard the other way: abandonment must not lose a real LoRa change's reconfigure either.
static void test_abandonedTransaction_loraSet_stillReloadsRadioOnExpiry()
{
    usePresetLongFast();
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_lora_tag;
    c.payload_variant.lora = config.lora;
    c.payload_variant.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    sendSetConfig(c);

    TEST_ASSERT_EQUAL_INT(0, counter.count); // deferred, as for any open transaction

    testAdmin->ageEditTransaction();
    sendGetDeviceMetadata();

    TEST_ASSERT_FALSE(testAdmin->editTransactionOpen());
    TEST_ASSERT_EQUAL_INT(1, counter.count);
}

// Expiry must consume-and-clear the accumulated decisions, not just read them. A begin would reset
// them anyway, so the leak only shows through the one path that consumes them without a begin: a
// stray commit. Left uncleared, it inherits the abandoned LoRa transaction's answer and reloads.
static void test_abandonedTransaction_flagsDoNotLeakIntoAStrayCommit()
{
    usePresetLongFast();

    sendBeginEdit();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_lora_tag;
    c.payload_variant.lora = config.lora;
    c.payload_variant.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    sendSetConfig(c);
    testAdmin->ageEditTransaction();
    sendGetDeviceMetadata(); // abandoned, not committed - this is where the flags must be cleared

    // Start counting after the expiry, so only the stray commit's reload would register.
    rebootAtMsec = 0;
    ConfigChangedCounter counter;
    counter.observe(&service->configChanged);

    sendCommitEdit(); // no matching begin

    TEST_ASSERT_EQUAL_INT(0, counter.count);
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

// -----------------------------------------------------------------------
// Test runner
// -----------------------------------------------------------------------

void setUp(void)
{
    mockMeshService = new MockMeshService();
    service = mockMeshService;
    testAdmin = new AdminModuleTestShim();
    disableBluetoothCallCountForTest = 0;
    capturedWarnings.clear();
    capturedTypes.clear();
    // Every test gets its own NodeDB and its own copy of the globals the admin handlers write.
    replaceAdminRadioGlobals();
}
void tearDown(void)
{
#if !MESHTASTIC_EXCLUDE_GPS && defined(ARCH_PORTDUINO)
    gps.reset();
    if (installedPowerMon) {
        delete powerMon;
        powerMon = nullptr;
        installedPowerMon = false;
    }
#endif
    restoreAdminRadioGlobals();
    service = nullptr;
    delete mockMeshService;
    mockMeshService = nullptr;
    delete testAdmin;
    testAdmin = nullptr;
}

void setup()
{
    delay(10);
    delay(2000);

    initializeTestEnvironment();

    UNITY_BEGIN();

    // getRegion()
    RUN_TEST(test_handleSetOwner_persistsLicensedChannelSanitation);
    RUN_TEST(test_handleSetHamMode_appendsLongNameToCallSign);
    RUN_TEST(test_handleSetHamMode_widestPairSurvivesTheLongNameCap);
    RUN_TEST(test_handleSetHamMode_omittedLongNameKeepsCallSignAlone);
    RUN_TEST(test_handleSetHamMode_blankLongNameIsIgnoredNotRejected);
    RUN_TEST(test_handleSetHamMode_blankShortNameKeepsTheExistingOne);
    RUN_TEST(test_handleSetHamMode_blankCallSignIsRejected);
    RUN_TEST(test_handleSetHamMode_blankCallSignRepliesBadRequest);
    RUN_TEST(test_handleSetHamMode_acceptedRequestAcksSuccess);
    RUN_TEST(test_deleteFileRequest_unsafePathRepliesBadRequest);
    RUN_TEST(test_setConfig_lora24_acceptedWhenTheRouterInterfaceDoes2_4GHz);
    RUN_TEST(test_setConfig_lora24_rejectedWhenTheRouterInterfaceCannot);
    RUN_TEST(test_pkcAdminBadRequest_replyEncodes);
    RUN_TEST(test_pkcAdminBackupPreferencesReply_encodes);
    RUN_TEST(test_adminChannelName_doesNotAuthorizeAPkiDm);
    RUN_TEST(test_adminChannelName_stillAuthorizesChannelTraffic);
    RUN_TEST(test_handleSetConfig_persistsLicensedFirstRegionIdentity);
    RUN_TEST(test_handleSetConfig_persistsUnlicensedFirstRegionIdentity);
#if !MESHTASTIC_EXCLUDE_GPS && defined(ARCH_PORTDUINO)
    RUN_TEST(test_handleSetConfig_firstRegionBringsBackTheGps);
    RUN_TEST(test_handleSetConfig_presetChangeLeavesADisabledGpsOff);
    RUN_TEST(test_handleSetConfig_regionChangeLeavesADisabledGpsOff);
#endif
    RUN_TEST(test_bootDefense_sanitizesStaleLicensedChannelsOnce);
    RUN_TEST(test_restorePreferences_sanitizesLicensedBackupBeforeReturn);
    RUN_TEST(test_getRegion_returnsCorrectRegion_US);
    RUN_TEST(test_getRegion_returnsCorrectRegion_EU868);
    RUN_TEST(test_getRegion_returnsCorrectRegion_LORA24);
    RUN_TEST(test_getRegion_unsetCodeReturnsUnsetEntry);
    RUN_TEST(test_getRegion_unknownCodeFallsToUnset);

    // validateConfigRegion()
    RUN_TEST(test_validateConfigRegion_validRegionReturnsTrue);
    RUN_TEST(test_validateConfigRegion_unsetRegionReturnsTrue);
    RUN_TEST(test_validateConfigRegion_unknownCodeReturnsFalse);
    RUN_TEST(test_validateConfigRegion_anotherUnknownCodeReturnsFalse);

    // validateConfigLora()
    RUN_TEST(test_validateConfigLora_validPresetForUS);
    RUN_TEST(test_validateConfigLora_allStdPresetsValidForUS);
    RUN_TEST(test_validateConfigLora_turboPresetsInvalidForEU868);
    RUN_TEST(test_validateConfigLora_validPresetsForEU868);
    RUN_TEST(test_validateConfigLora_customBandwidthTooWideForEU868);
    RUN_TEST(test_validateConfigLora_customBandwidthFitsUS);
    RUN_TEST(test_validateConfigLora_customBandwidthFitsEU868);
    RUN_TEST(test_validateConfigLora_bogusPresetRejected);
    RUN_TEST(test_validateConfigLora_unsetRegionAcceptsAnyRealPreset);
    RUN_TEST(test_isKnownModemPreset_matchesRegionTable);
    RUN_TEST(test_validateConfigLora_allPresetsValidForLORA24);

    // clampConfigLora()
    RUN_TEST(test_clampLoadedLoraConfig_legacyDefaultPrimaryGetsThePresetSlot);
    RUN_TEST(test_clampLoadedLoraConfig_noPrimaryRestoresTheDefaultBeforeHashing);
    RUN_TEST(test_onConfigChanged_noPrimaryPromotesTheSecondaryWithItsKey);
    RUN_TEST(test_onConfigChanged_noPrimarySettingsLessSecondaryGetsTheDefault);
    RUN_TEST(test_clampLoadedLoraConfig_emptyTableLeavesTheDummyChannelAlone);
    RUN_TEST(test_onConfigChanged_noPrimaryRestoredDefaultIsNotAead);
    RUN_TEST(test_clampConfigLora_customBwTooWideClampedToDefaultBw);
    RUN_TEST(test_clampConfigLora_customBwValidLeftUnchanged);
    RUN_TEST(test_clampConfigLora_bogusPresetOnUnsetClampedToLongFast);
    RUN_TEST(test_clampConfigLora_unsetRegionKeepsRealPreset);
    RUN_TEST(test_clampConfigLora_invalidPresetOnLORA24ClampedToDefault);

    // Region-locked preset swap
    RUN_TEST(test_clampConfigLora_narrowPresetOnEU866SwapsToEUN868);
    RUN_TEST(test_clampConfigLora_litePresetOnEU868SwapsToEU866);
    RUN_TEST(test_clampConfigLora_eu868PresetOnEUN868SwapsToEU868);
    RUN_TEST(test_clampConfigLora_litePresetOnUSDoesNotSwap);
    RUN_TEST(test_clampConfigLora_narrowPresetOnHam125cmDoesNotSwap);
    RUN_TEST(test_validateConfigLora_siblingLockedPresetStillFailsValidation);

    // RegionInfo preset list integrity
    RUN_TEST(test_presetsStd_hasTenEntries);
    RUN_TEST(test_presetsEU868_hasSevenEntries);
    RUN_TEST(test_presetsUndef_hasOneEntry);
    RUN_TEST(test_defaultPresetIsInAvailablePresets);
    RUN_TEST(test_regionFieldsAreSane);
    RUN_TEST(test_regionTable_profileInvariants);
    RUN_TEST(test_onlyLORA24HasWideLora);

    // RadioInterface::frequencySlotCount()
    RUN_TEST(test_frequencySlotCount_realRegions);

    // handleSetConfig fromOthers dispatch
    RUN_TEST(test_handleSetConfig_fromOthers_invalidPresetRejected);
    RUN_TEST(test_handleSetConfig_fromLocal_invalidPresetClamped);
    RUN_TEST(test_handleSetConfig_fromOthers_validPresetAccepted);
    RUN_TEST(test_handleSetConfig_fromOthers_invalidChannelNumFullyRejected);
    RUN_TEST(test_clampBandwidthCode_zeroMapsToDefaultOthersUnchanged);
    RUN_TEST(test_handleSetConfig_fromLocal_customBandwidthZeroClampedToDefault);
    RUN_TEST(test_handleSetConfig_fromOthers_customBandwidthZeroClampedToDefault);
    RUN_TEST(test_handleSetConfig_fromLocal_presetBandwidthZeroLeftUntouched);
    RUN_TEST(test_handleSetConfig_fromLocal_customBandwidthNonZeroPreserved);
    RUN_TEST(test_handleSetConfig_security_preservesKeypairWhenPrivateOmitted);
    RUN_TEST(test_handleSetConfig_security_acceptsSuppliedKeypair);
    RUN_TEST(test_handleSetConfig_security_rotationPreservesAdminKeys);
    RUN_TEST(test_handleSetConfig_security_clearsAdminKeysWhenKeypairUnchanged);
    RUN_TEST(test_handleSetConfig_security_lowEntropyRestoreWarnsAndRotates);
    RUN_TEST(test_handleSetConfig_security_lowEntropyFullKeypairRestoreIsRejected);
    RUN_TEST(test_handleSetConfig_security_reDerivedCleanKeyDoesNotWarn);
    RUN_TEST(test_handleSetConfig_security_blacklistedMintLeavesNoKey);
    RUN_TEST(test_generateCryptoKeyPair_derivedFromStoredPrivateIsChecked);
    RUN_TEST(test_generateCryptoKeyPair_failedDerivationFromStoredPrivateClearsKeySizes);
    RUN_TEST(test_keyYieldsReservedNodeNum_matchesTheReservedRange);
    RUN_TEST(test_generateCryptoKeyPair_mintedKeyForNodeZeroIsRedrawn);
    RUN_TEST(test_generateCryptoKeyPair_storedKeyForNodeZeroIsReplacedAtBoot);
    RUN_TEST(test_generateCryptoKeyPair_everyReservedMintIsRedrawn);
    RUN_TEST(test_generateCryptoKeyPair_mintedKeyForNodeTenIsKept);
    RUN_TEST(test_generateCryptoKeyPair_onlyReservedMintsLeaveNoKey);
    RUN_TEST(test_generateCryptoKeyPair_ordinaryRotationKeepsRemoteNodeNine);
    RUN_TEST(test_ensurePkiIdentity_mintedKeyForNodeZeroIsRedrawn);
    RUN_TEST(test_handleSetConfig_security_staleLowEntropyFlagDoesNotWarn);
    RUN_TEST(test_handleSetConfig_security_failedDerivationClearsKeySizes);
    RUN_TEST(test_regionInfo_supportsPreset);
    RUN_TEST(test_checkConfigRegion_quietCheckReportsReason);
    RUN_TEST(test_checkConfigRegion_allowsProspectiveLicensedOwner);
    RUN_TEST(test_handleSetConfig_fromOthers_siblingLockedPresetSwapsRegion);
    RUN_TEST(test_handleSetConfig_fromOthers_lockedPresetFromNonTrioRegionRejected);
    RUN_TEST(test_handleSetConfig_presetChosenBeforeRegionSurvives);
    RUN_TEST(test_handleSetConfig_unsettingRegionKeepsPreset);

    // Channel-configuration warning + coalescing
    RUN_TEST(test_warn_singleChannel_variantName_oneSpecificMessage);
    RUN_TEST(test_warn_singleChannel_nameAndPsk_collapsedToCatchAll);
    RUN_TEST(test_warn_cleanChannel_noMessage);
    RUN_TEST(test_warn_transaction_multipleChannels_singleCoalescedMessage);
    RUN_TEST(test_warn_transaction_singleChannel_keepsSpecificMessage);
    RUN_TEST(test_editTransaction_abandoned_isRetiredOnNextAdminMessage);
    RUN_TEST(test_editTransaction_abandoned_laterWriteIsNoLongerDeferred);
    RUN_TEST(test_editTransaction_active_isNotRetired);
    RUN_TEST(test_warn_license_noTransaction_emittedImmediately);
    RUN_TEST(test_warn_license_transaction_coalescedToSingleMessage);

    // ClientNotification.type
    RUN_TEST(test_notificationType_loneChannelWarning_keepsItsType);
    RUN_TEST(test_notificationType_transaction_loneChannelWarning_keepsItsType);
    RUN_TEST(test_notificationType_transaction_coalescedWarnings_useCatchAllType);
    RUN_TEST(test_notificationType_transaction_coalescedPskWarnings_usePskCatchAllType);
    RUN_TEST(test_notificationType_transaction_mixedWarnings_useNameAndPskCatchAllType);
    RUN_TEST(test_notificationType_licensedMode_deferredNoticeKeepsItsType);
    RUN_TEST(test_notificationType_checkConfigRegion_reportsFailureType);
    RUN_TEST(test_notificationType_validateConfigRegion_sendsFailureType);
    RUN_TEST(test_notificationType_clampConfigLora_channelNumOutOfRange);

    // Node-DB metadata saves must not reconfigure the radio
    RUN_TEST(test_setFavoriteNode_skipsRadioReload_butPersists);
    RUN_TEST(test_removeFavoriteNode_skipsTheRadioReload);
    RUN_TEST(test_setIgnoredNode_skipsRadioReload_butPersists);
    RUN_TEST(test_removeIgnoredNode_skipsRadioReload);
    RUN_TEST(test_toggleMutedNode_skipsRadioReload_butPersists);

    // handleSetConfig() radio-reload gating (non-LoRa Config sub-messages)
    RUN_TEST(test_setConfigDevice_skipsRadioReload);
    RUN_TEST(test_setConfigPosition_skipsRadioReload);
    RUN_TEST(test_setConfigPosition_gpsOffNestedSave_skipsRadioReload);
    RUN_TEST(test_setConfigPower_skipsRadioReload);
    RUN_TEST(test_setConfigNetwork_skipsRadioReload);
    RUN_TEST(test_setConfigDisplay_skipsRadioReload);
    RUN_TEST(test_setConfigBluetooth_skipsTheRadioReload);
    RUN_TEST(test_setConfigSecurity_skipsRadioReload);
    RUN_TEST(test_removeFixedPosition_skipsRadioReload);
    RUN_TEST(test_reloadConfig_defaultRadioAffected_stillReloads);
    RUN_TEST(test_reloadConfig_radioAffectedFalse_skipsReload);

    RUN_TEST(test_setConfigPosition_noopSet_doesNotReboot);
    RUN_TEST(test_setConfigPosition_gpioChange_schedulesReboot);
    RUN_TEST(test_setConfigNetwork_noopSet_doesNotReboot);
    RUN_TEST(test_setConfigNetwork_realChange_schedulesReboot);
    RUN_TEST(test_setConfigBluetooth_noopSet_doesNotReboot);
    RUN_TEST(test_setConfigBluetooth_realChange_schedulesReboot);
    RUN_TEST(test_setConfigPosition_liveFieldChange_doesNotReboot);
    RUN_TEST(test_reloadConfig_moduleConfigSegment_skipsReload);
    RUN_TEST(test_reloadConfig_radioAffectedFalse_isEquivalentToSaveToDisk);
    RUN_TEST(test_applyConfigChange_none_persists_andDoesNotReload);
    RUN_TEST(test_applyConfigChange_radioFlag_triggersReload);
    RUN_TEST(test_applyConfigChange_rebootFlag_setsRebootAtMsec);
    RUN_TEST(test_applyConfigChange_noRebootFlag_leavesRebootAtMsecClear);
    RUN_TEST(test_applyConfigChange_radioAndRebootCompose);
    RUN_TEST(test_applyConfigChange_customRebootSeconds_isHonoured);
    RUN_TEST(test_toggleTelemetryScreen_persistsWithoutRadioReloadOrReboot);
    RUN_TEST(test_toggleTelemetryScreen_togglesBackOffAgain);
    RUN_TEST(test_setSmartPositionEnabled_persistsWithoutReboot);
    RUN_TEST(test_toggleTelemetryScreen_savePathSetsHasTelemetry);
    RUN_TEST(test_setConfigPosition_gpioChangeStillReboots);
    RUN_TEST(test_setConfigPosition_gpsEnableIsLive_doesNotReboot);
    RUN_TEST(test_setConfigPosition_gpsDisableIsLive_doesNotReboot);
    RUN_TEST(test_setConfigPosition_gpsToNotPresent_stillReboots);
    RUN_TEST(test_setConfigPosition_gpsFromNotPresent_stillReboots);
    RUN_TEST(test_setConfigPosition_gpsToggleWithGpioChange_stillReboots);
    RUN_TEST(test_transaction_gpioSet_reboots_butDoesNotReloadRadio);
    RUN_TEST(test_setChannel_primaryNameChange_triggersRadioReload);
    RUN_TEST(test_setChannel_primaryNameChangeWithExplicitFrequency_doesNotReloadRadio);
    RUN_TEST(test_setChannel_primaryNameChangeWithPersistedHashSlot_reloadsRadio);
    RUN_TEST(test_setChannel_noop_doesNotReloadRadio);
    RUN_TEST(test_setChannel_mqttFlagChange_doesNotReloadRadio);
    RUN_TEST(test_setChannel_pskChange_doesNotReloadRadio);
    RUN_TEST(test_setChannel_hamDefaultNameImplicitToExplicit_doesNotReloadRadio);
    RUN_TEST(test_setChannel_hamDefaultNameExplicitToImplicit_doesNotReloadRadio);
    RUN_TEST(test_transaction_usToHamWithExplicitDefaultName_reloadsRadioOnce);
    RUN_TEST(test_transaction_usToHamWithImplicitDefaultName_reloadsRadioOnce);
    RUN_TEST(test_setConfigLora_realChange_triggersRadioReload);
    RUN_TEST(test_setConfigLora_noop_doesNotReloadRadio);
    RUN_TEST(test_setConfigLora_policyOnlyChange_doesNotReloadRadio);
    RUN_TEST(test_setConfigLora_liveHardwareFields_dontReloadRadio);
    RUN_TEST(test_setConfigNetwork_redactedSecretNoop_doesNotReboot);
    RUN_TEST(test_setConfigSecurity_noopSet_doesNotReboot);
    RUN_TEST(test_setConfigSecurity_realChange_schedulesReboot);
    RUN_TEST(test_setConfigSecurity_rejectedManagedNoop_doesNotReboot);
    RUN_TEST(test_setModuleConfigMqtt_redactedSecretNoop_doesNotRebootOrDisableBluetooth);
    RUN_TEST(test_setModuleConfigSerial_noop_doesNotRebootOrDisableBluetooth);
    RUN_TEST(test_setModuleConfigTelemetry_noop_doesNotRebootOrDisableBluetooth);
    RUN_TEST(test_setModuleConfigTelemetry_realChangeRebootsAndDisablesBluetooth);
    RUN_TEST(test_setModuleConfigMqtt_realChangeRebootsAndDisablesBluetooth);
    RUN_TEST(test_setModuleConfigSerial_realChangeRebootsAndDisablesBluetooth);
    RUN_TEST(test_transaction_mqttNoop_keepsBluetoothUntilCommit);
    RUN_TEST(test_transaction_mqttRealChange_disablesBluetoothAtCommit);
    RUN_TEST(test_transaction_serialNoop_keepsBluetoothUntilCommit);
    RUN_TEST(test_transaction_serialRealChange_disablesBluetoothAtCommit);
    RUN_TEST(test_transaction_liveOnlyCommit_doesNotDisableBluetooth);
    RUN_TEST(test_transaction_rebootingCommit_disablesBluetooth);
    RUN_TEST(test_transaction_duplicateBegin_preservesRadioReload);
    RUN_TEST(test_transaction_duplicateBegin_preservesReboot);
    RUN_TEST(test_abandonedTransaction_rebootingFieldRebootsOnExpiry);
    RUN_TEST(test_abandonedTransaction_timerExpiresWithoutAdminTraffic);
    RUN_TEST(test_editTransactionTimer_isDormantUntilTransactionBegins);
#if HAS_SCREEN
    // Node menu mute toggle
    RUN_TEST(test_toggleNodeMuted_flipsBitAndSkipsRadioReload);
    RUN_TEST(test_toggleNodeMuted_unknownNodeDoesNothing);
    RUN_TEST(test_toggleNodeMuted_writesOnlyTheNodeDatabase);

    // BaseUI region chooser preset default
#ifndef USERPREFS_LORACONFIG_MODEM_PRESET
    RUN_TEST(test_presetForRegionSelection_firstUsSelectionDefaultsToLongTurbo);
#else
    RUN_TEST(test_presetForRegionSelection_pinnedUserprefWins);
#endif
    RUN_TEST(test_presetForRegionSelection_laterUsSelectionKeepsCurrentPreset);
    RUN_TEST(test_presetForRegionSelection_firstNonUsSelectionKeepsCurrentPreset);
    RUN_TEST(test_presetForRegionSelection_respectsAPresetAlreadyChosen);
    RUN_TEST(test_presetForRegionSelection_ignoresNodesOnRawModemSettings);
#endif

    // Edit-transaction deferral (the path phone apps use)
    RUN_TEST(test_transaction_favoriteNode_doesNotReloadRadioAtCommit);
    RUN_TEST(test_transaction_toggleMutedNode_doesNotReloadRadioAtCommit);
    RUN_TEST(test_transaction_moduleConfigSet_doesNotReloadRadioAtCommit);
    RUN_TEST(test_transaction_positionGpsOffNestedSave_doesNotReloadRadioAtCommit);
    RUN_TEST(test_transaction_loraSet_stillReloadsRadioAtCommit);
    RUN_TEST(test_transaction_liveOnlyBatch_neitherRebootsNorReloads);
    RUN_TEST(test_transaction_flagsDoNotLeakIntoTheNextTransaction);
    RUN_TEST(test_commitWithoutBegin_persistsButDoesNotReloadOrReboot);
    RUN_TEST(test_abandonedTransaction_liveOnlyBatch_expiresWithoutReloadOrReboot);
    RUN_TEST(test_abandonedTransaction_loraSet_stillReloadsRadioOnExpiry);
    RUN_TEST(test_abandonedTransaction_flagsDoNotLeakIntoAStrayCommit);

    exit(UNITY_END());
}

void loop() {}
