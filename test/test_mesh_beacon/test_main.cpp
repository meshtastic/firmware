/**
 * Unit tests for MeshBeaconModule:
 *  - AdminModule::handleSetModuleConfig validation (invalid/valid inputs)
 *  - MeshBeaconBroadcastModule payload cache lifecycle
 *  - MeshBeaconBroadcastModule::sendBeacon sends a correctly formed packet
 *  - MeshBeaconListenerModule offer caching and empty-message guard
 */

#include "TestUtil.h"
#include <unity.h>

#if defined(ARCH_PORTDUINO)
#define BEACON_TEST_ENTRY extern "C"
#else
#define BEACON_TEST_ENTRY
#endif

#if !MESHTASTIC_EXCLUDE_BEACON

#include "Default.h"
#include "DisplayFormatters.h"
#include "MeshRadio.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "RadioInterface.h"
#include "UptimeClock.h"
#include "airtime.h"
#include "mesh/TransmitHistory.h"
#include "modules/AdminModule.h"
#include "modules/MeshBeaconModule.h"
#include "support/AdminModuleTestShim.h"
#include "support/MockMeshService.h"
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <pb_decode.h>
#include <vector>

// ---------------------------------------------------------------------------
// Formatted diagnostic helper. TEST_MESSAGE emits a line into Unity's per-test
// output (shown inline alongside the :PASS/:FAIL result); use this when you need
// a printf-style formatted note tied to a specific assertion. Plain printf() also
// works for free-standing log lines (e.g. the group headers in setup() below).
// ---------------------------------------------------------------------------
#define MSG_BUF_LEN 256
#define TEST_MSG_FMT(fmt, ...)                                                                                                   \
    do {                                                                                                                         \
        char _buf[MSG_BUF_LEN];                                                                                                  \
        snprintf(_buf, sizeof(_buf), fmt, ##__VA_ARGS__);                                                                        \
        TEST_MESSAGE(_buf);                                                                                                      \
    } while (0)

namespace
{

constexpr NodeNum kLocalNode = 0xAAAA0001;
constexpr NodeNum kRemoteNode = 0xBBBB0002;

// MockMeshService (test/support) stubs the side-effecting virtuals; handleToRadio is non-virtual so
// it runs the real implementation - the router->sendLocal path is guarded by MockRouter below.

// ---------------------------------------------------------------------------
// MockRouter: captures every packet handed to send() instead of transmitting.
// ---------------------------------------------------------------------------
class MockRouter : public Router
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        // Capture the primary channel as seen AT send() time, so a test can show the beacon never
        // swaps another channel into it. p->channel is the table slot perhapsEncode() will key off.
        if (channelFile.channels_count > 0)
            primaryAtSend.push_back(channels.getByIndex(channels.getPrimaryIndex()).settings);
        sentPackets.push_back(*p);
        if (onSend)
            onSend();
        // Router::send() frees p on every path but ERRNO_SHOULD_RELEASE, which leaves it to the caller
        if (nextResult != ERRNO_SHOULD_RELEASE)
            packetPool.release(p);
        return nextResult;
    }

    ErrorCode nextResult = ERRNO_OK;
    // Runs inside send(), so a test can act while the broadcaster's runOnce() is still on the stack
    std::function<void()> onSend;

    // Locally-addressed packets land here instead of send().  Release immediately
    // rather than queuing into fromRadioQueue (which is never drained in tests).
    void enqueueReceivedMessage(meshtastic_MeshPacket *p) override { packetPool.release(p); }

    std::vector<meshtastic_MeshPacket> sentPackets;
    std::vector<meshtastic_ChannelSettings> primaryAtSend;
};

// AdminModuleTestShim (test/support) exposes protected handleSetModuleConfig.

} // namespace

// ---------------------------------------------------------------------------
// MeshBeaconBroadcastModuleTestShim - exposes private internals for testing. Outside the anonymous
// namespace so it is the class MeshBeaconBroadcastModule names as a friend.
// ---------------------------------------------------------------------------
class MeshBeaconBroadcastModuleTestShim : public MeshBeaconBroadcastModule
{
  public:
    using MeshBeaconBroadcastModule::payloadCache;
    using MeshBeaconBroadcastModule::payloadCacheDirty;
    using MeshBeaconBroadcastModule::payloadCacheSize;
    using MeshBeaconBroadcastModule::rebuildCache;
    using MeshBeaconBroadcastModule::runOnce;
    using MeshBeaconBroadcastModule::sendBeacon;

    void setThreadInterval(unsigned long ms) { static_cast<MeshBeaconBroadcastModule &>(*this).setInterval(ms); }
    unsigned long threadInterval() const { return static_cast<const MeshBeaconBroadcastModule &>(*this).interval; }
};

namespace
{

// ---------------------------------------------------------------------------
// MeshBeaconListenerModuleTestShim - exposes handleReceivedProtobuf.
// ---------------------------------------------------------------------------
class MeshBeaconListenerModuleTestShim : public MeshBeaconListenerModule
{
  public:
    using MeshBeaconListenerModule::handleReceivedProtobuf;
    using MeshBeaconListenerModule::wantPacket;
};

// ---------------------------------------------------------------------------
// Globals managed by setUp / tearDown.
// ---------------------------------------------------------------------------
static MockMeshService *mockSvc = nullptr;
static MockRouter *mockRouter = nullptr;
static AdminModuleTestShim *testAdmin = nullptr;
static AirTime *testAirTime = nullptr;

// ---------------------------------------------------------------------------
// Helper: build a ModuleConfig wrapper for the beacon case (mirrors the wire
// format used by set_module_config admin messages).
// ---------------------------------------------------------------------------
static meshtastic_ModuleConfig makeBeaconModuleConfig(meshtastic_ModuleConfig_MeshBeaconConfig bcfg)
{
    meshtastic_ModuleConfig mc = meshtastic_ModuleConfig_init_zero;
    mc.which_payload_variant = meshtastic_ModuleConfig_mesh_beacon_tag;
    mc.payload_variant.mesh_beacon = bcfg;
    return mc;
}

// ---------------------------------------------------------------------------
// Helper: reset module/device config to a known baseline.
// ---------------------------------------------------------------------------
static void resetConfig()
{
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    config = meshtastic_LocalConfig_init_zero;

    // Device is an EU_868 node with LONG_FAST - the starting point.
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    // Allow TX unconditionally so airtime checks don't block sendBeacon().
    config.lora.override_duty_cycle = true;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;

    myNodeInfo.my_node_num = kLocalNode;

    initRegion();
}

// Install a single PRIMARY channel with an explicit name + PSK, so a test can tell the primary apart
// from the channel a beacon is addressed at.
static void installTestPrimaryChannel(const char *name, const uint8_t *psk, size_t pskLen)
{
    channelFile.channels_count = 1;
    meshtastic_Channel &ch = channelFile.channels[0];
    ch = meshtastic_Channel_init_zero;
    ch.index = 0;
    ch.has_settings = true;
    ch.role = meshtastic_Channel_Role_PRIMARY;
    strncpy(ch.settings.name, name, sizeof(ch.settings.name) - 1);
    ch.settings.psk.size = (pb_size_t)pskLen;
    memcpy(ch.settings.psk.bytes, psk, pskLen);
    channels.onConfigChanged(); // set primaryIndex + recompute hashes
}

// Install a secondary channel at the given table index. Pass psk=nullptr/pskLen=0 for a blank slot
// (no name, no PSK) to exercise the "referenced slot is unconfigured" fallback.
static void installTestSecondaryChannel(uint8_t index, const char *name, const uint8_t *psk, size_t pskLen)
{
    if (channelFile.channels_count < (pb_size_t)(index + 1))
        channelFile.channels_count = index + 1;
    meshtastic_Channel &ch = channelFile.channels[index];
    ch = meshtastic_Channel_init_zero;
    ch.index = index;
    ch.has_settings = true;
    ch.role = meshtastic_Channel_Role_SECONDARY;
    if (name)
        strncpy(ch.settings.name, name, sizeof(ch.settings.name) - 1);
    if (psk && pskLen) {
        ch.settings.psk.size = (pb_size_t)pskLen;
        memcpy(ch.settings.psk.bytes, psk, pskLen);
    }
    channels.onConfigChanged();
}

// ===========================================================================
// Group 1: AdminModule config validation - bad inputs must be sanitised
// ===========================================================================

/**
 * Verify SHORT_TURBO is rejected when the region is EU_868 (turbo presets are not in that
 * region's allowed preset set). Important to catch regressions where admin stores unlawful
 * radio settings that would violate regional radio regulations.
 */
static void test_adminValidation_turboPresetOnEU868_isCleared(void)
{
    resetConfig();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.flags |= MESH_BEACON_FLAG_BROADCAST_ENABLED;
    bcfg.broadcast_targets_count = 1;
    bcfg.broadcast_targets[0].region = meshtastic_Config_LoRaConfig_RegionCode_EU_868; // an unset region resolves at send
    bcfg.broadcast_targets[0].has_preset = true;
    bcfg.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO;

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_TRUE(moduleConfig.has_mesh_beacon);
    TEST_ASSERT_FALSE_MESSAGE(moduleConfig.mesh_beacon.broadcast_targets[0].has_preset, "SHORT_TURBO must be cleared for EU_868");
}

/**
 * Verify LONG_TURBO is also cleared for EU_868, not just SHORT_TURBO.
 * Important to confirm rejection covers the entire turbo preset family rather than one variant.
 */
static void test_adminValidation_longTurboPresetOnEU868_isCleared(void)
{
    resetConfig();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_targets_count = 1;
    bcfg.broadcast_targets[0].region = meshtastic_Config_LoRaConfig_RegionCode_EU_868; // an unset region resolves at send
    bcfg.broadcast_targets[0].has_preset = true;
    bcfg.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_TURBO;

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_FALSE(moduleConfig.mesh_beacon.broadcast_targets[0].has_preset);
}

/**
 * Verify a turbo preset passes validation for US (PROFILE_STD allows all presets).
 * Important because the same preset that is illegal in EU_868 must be preserved in permissive regions.
 */
static void test_adminValidation_turboPresetOnUS_isAccepted(void)
{
    resetConfig();
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_targets_count = 1;
    bcfg.broadcast_targets[0].has_preset = true;
    bcfg.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO;

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_TRUE(moduleConfig.mesh_beacon.broadcast_targets[0].has_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO, moduleConfig.mesh_beacon.broadcast_targets[0].preset);
}

/**
 * Verify MEDIUM_TURBO is also cleared for EU_868. Like SHORT_TURBO/LONG_TURBO it is a 500 kHz preset
 * that does not fit EU_868's 250 kHz band, so it must not survive admin validation there.
 */
static void test_adminValidation_mediumTurboPresetOnEU868_isCleared(void)
{
    resetConfig();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_targets_count = 1;
    bcfg.broadcast_targets[0].region = meshtastic_Config_LoRaConfig_RegionCode_EU_868; // an unset region resolves at send
    bcfg.broadcast_targets[0].has_preset = true;
    bcfg.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_TURBO;

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_TRUE(moduleConfig.has_mesh_beacon);
    TEST_ASSERT_FALSE(moduleConfig.mesh_beacon.broadcast_targets[0].has_preset);
}

/**
 * Verify MEDIUM_TURBO passes validation for US (PROFILE_STD allows the full turbo family).
 * The same 500 kHz preset that is illegal in EU_868 must be preserved in permissive regions.
 */
static void test_adminValidation_mediumTurboPresetOnUS_isAccepted(void)
{
    resetConfig();
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_targets_count = 1;
    bcfg.broadcast_targets[0].has_preset = true;
    bcfg.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_TURBO;

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_TRUE(moduleConfig.mesh_beacon.broadcast_targets[0].has_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_TURBO,
                      moduleConfig.mesh_beacon.broadcast_targets[0].preset);
}

/**
 * Verify an out-of-range region code (255) is sanitised to UNSET rather than stored verbatim.
 * Important to prevent invalid proto enum values from reaching the broadcaster and being broadcast
 * over the air.
 */
static void test_adminValidation_unknownOfferRegion_isCleared(void)
{
    resetConfig();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_offer_region = (meshtastic_Config_LoRaConfig_RegionCode)255;

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_UNSET, moduleConfig.mesh_beacon.broadcast_offer_region);
}

/**
 * Verify a known-good offer region (US) is written through unchanged after admin validation.
 * Important as a positive-path control alongside the rejection tests.
 */
static void test_adminValidation_validOfferRegion_isPreserved(void)
{
    resetConfig();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_offer_region = meshtastic_Config_LoRaConfig_RegionCode_US;

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, moduleConfig.mesh_beacon.broadcast_offer_region);
}

/**
 * Verify an out-of-range region in a multi-target entry is sanitised to UNSET on write.
 * Important because an invalid enum must never reach the radio-switch path.
 */
static void test_adminValidation_targetUnknownRegion_isCleared(void)
{
    resetConfig();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_targets_count = 1;
    bcfg.broadcast_targets[0].region = (meshtastic_Config_LoRaConfig_RegionCode)255;

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_EQUAL(1, moduleConfig.mesh_beacon.broadcast_targets_count);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_UNSET, moduleConfig.mesh_beacon.broadcast_targets[0].region);
}

/**
 * Verify a preset that is illegal for a broadcast target's region clears that entry's preset,
 * and keeps its channel: a bad preset is no reason to move the target onto the primary.
 */
static void test_adminValidation_targetInvalidPresetForRegion_isCleared(void)
{
    resetConfig();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_targets_count = 1;
    bcfg.broadcast_targets[0].region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    bcfg.broadcast_targets[0].has_preset = true;
    bcfg.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO;
    bcfg.broadcast_targets[0].has_channel_index = true;
    bcfg.broadcast_targets[0].channel_index = 1;

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_FALSE_MESSAGE(moduleConfig.mesh_beacon.broadcast_targets[0].has_preset,
                              "SHORT_TURBO must be cleared for EU_868 target");
    TEST_ASSERT_TRUE(moduleConfig.mesh_beacon.broadcast_targets[0].has_channel_index);
    TEST_ASSERT_EQUAL_UINT32(1, moduleConfig.mesh_beacon.broadcast_targets[0].channel_index);
}

/**
 * Verify a channel_index beyond the channel-table capacity SURVIVES the write, and that the target it
 * names is skipped at send.
 *
 * Clearing the index instead would leave an unset-index target, which sendBeacon() sends on the primary -
 * under a name and key the operator never named. sanitizeConfig() also runs from loadFromDisk(), so a
 * cleared index would do that at every boot, not only on the admin write that set it.
 */
static void test_adminValidation_targetChannelIndexOutOfRange_isKeptAndSkipped(void)
{
    resetConfig();
    static const uint8_t homePsk[16] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    installTestPrimaryChannel("Home", homePsk, sizeof(homePsk));

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.has_broadcast_offer_preset = true; // content, so "nothing sent" is not vacuous
    bcfg.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    bcfg.broadcast_targets_count = 1;
    bcfg.broadcast_targets[0].has_channel_index = true;
    bcfg.broadcast_targets[0].channel_index = MAX_NUM_CHANNELS; // one past the last valid slot

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_TRUE_MESSAGE(moduleConfig.mesh_beacon.broadcast_targets[0].has_channel_index,
                             "an out-of-range index must be kept, so the target is skipped rather than moved");
    TEST_ASSERT_EQUAL_UINT32(MAX_NUM_CHANNELS, moduleConfig.mesh_beacon.broadcast_targets[0].channel_index);

    // And the stored config produces no beacon at all, rather than one on the primary.
    mockRouter->sentPackets.clear(); // only what sendBeacon() emits counts below
    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, mockRouter->sentPackets.size(),
                                     "an out-of-range index must skip the target, not use the primary");
}

/**
 * Verify an in-range channel_index survives admin validation unchanged.
 */
static void test_adminValidation_targetChannelIndexInRange_isPreserved(void)
{
    resetConfig();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_targets_count = 1;
    bcfg.broadcast_targets[0].has_channel_index = true;
    bcfg.broadcast_targets[0].channel_index = 0;

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_TRUE(moduleConfig.mesh_beacon.broadcast_targets[0].has_channel_index);
    TEST_ASSERT_EQUAL_UINT32(0, moduleConfig.mesh_beacon.broadcast_targets[0].channel_index);
}

/**
 * Verify a valid preset/region multi-target entry survives admin validation unchanged.
 * Positive-path control for the per-target validation.
 */
static void test_adminValidation_targetValidPresetForRegion_isPreserved(void)
{
    resetConfig();
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_targets_count = 1;
    bcfg.broadcast_targets[0].region = meshtastic_Config_LoRaConfig_RegionCode_US;
    bcfg.broadcast_targets[0].has_preset = true;
    bcfg.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO;

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_TRUE(moduleConfig.mesh_beacon.broadcast_targets[0].has_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO, moduleConfig.mesh_beacon.broadcast_targets[0].preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, moduleConfig.mesh_beacon.broadcast_targets[0].region);
}

/**
 * Verify AdminModule::handleSetModuleConfig() NUL-terminates broadcast_message within the generated field.
 * The cap keeps oversized beacon payloads from abusing airtime across the mesh, and it must follow the
 * proto's max_size: a hard-coded index 100 outlived the shrink of the field to 61 bytes (60 characters)
 * and wrote past the array. The input here is unterminated, so the admin path itself must terminate it.
 */
static void test_adminValidation_messageTooLong_isTruncatedToField(void)
{
    resetConfig();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    memset(bcfg.broadcast_message, 'A', sizeof(bcfg.broadcast_message));

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    const size_t last = sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1;
    TEST_ASSERT_EQUAL('\0', moduleConfig.mesh_beacon.broadcast_message[last]);
    TEST_ASSERT_EQUAL('A', moduleConfig.mesh_beacon.broadcast_message[last - 1]);
    TEST_ASSERT_EQUAL(last, strlen(moduleConfig.mesh_beacon.broadcast_message));
}

/**
 * Verify any non-zero interval below 3600 s is clamped up to the 1-hour minimum.
 * Important to prevent high-rate beacon floods from a misconfigured or malicious client.
 */
static void test_adminValidation_intervalTooLow_isClamped(void)
{
    resetConfig();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_interval_secs = 60; // way below minimum

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_EQUAL_UINT32(3600, moduleConfig.mesh_beacon.broadcast_interval_secs);
}

/**
 * Verify an interval above the minimum is kept up to the 10-day cap, and clamped to the cap above it.
 * Important to confirm the one-sided lower clamp is bounded, so a stored interval always fits the
 * remote-admin budget.
 */
static void test_adminValidation_intervalTooHigh_isCapped(void)
{
    resetConfig();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_interval_secs = 86400; // one day: inside the cap

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_EQUAL_UINT32(86400, moduleConfig.mesh_beacon.broadcast_interval_secs);

    bcfg.broadcast_interval_secs = 999999; // above the 10-day cap

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_EQUAL_UINT32(default_mesh_beacon_max_broadcast_interval_secs, moduleConfig.mesh_beacon.broadcast_interval_secs);
}

/**
 * Verify LONG_FAST (enum value 0) survives admin validation without being treated as 'absent'.
 * Important to guard the has_broadcast_offer_preset presence-flag fix against zero-value erasure.
 */
static void test_adminValidation_longFastOfferPreset_isPreserved(void)
{
    resetConfig();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.has_broadcast_offer_preset = true;
    bcfg.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_TRUE(moduleConfig.mesh_beacon.has_broadcast_offer_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, moduleConfig.mesh_beacon.broadcast_offer_preset);
}

/**
 * Verify that interval 0 (the documented 'use default' sentinel) is not raised to 3600 by the clamp.
 * Important because 0 and 3600 have different runtime semantics in runOnce via
 * Default::getConfiguredOrDefault.
 */
static void test_adminValidation_intervalZero_isNotClamped(void)
{
    resetConfig();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_interval_secs = 0;

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_EQUAL_UINT32(0, moduleConfig.mesh_beacon.broadcast_interval_secs);
}

/**
 * Verify that saving a new beacon config marks the broadcaster's payload cache dirty.
 * Important so the next TX re-encodes from the latest config rather than a pre-save stale snapshot.
 */
static void test_adminValidation_validSave_invalidatesCache(void)
{
    resetConfig();

    // Prime the broadcaster with a clean state so the dirty flag is known.
    std::unique_ptr<MeshBeaconBroadcastModuleTestShim> bcast(new MeshBeaconBroadcastModuleTestShim());
    meshBeaconBroadcastModule = bcast.get();
    bcast->payloadCacheDirty = false; // pretend it was freshly built

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.flags |= MESH_BEACON_FLAG_BROADCAST_ENABLED;
    strncpy(bcfg.broadcast_message, "hello", sizeof(bcfg.broadcast_message) - 1);

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_TRUE_MESSAGE(bcast->payloadCacheDirty, "Config save must mark payload cache dirty");

    meshBeaconBroadcastModule = nullptr;
}

// ===========================================================================
// Group 2: Broadcaster payload cache
// ===========================================================================

/**
 * Verify rebuildCache produces at least one encoded byte when broadcast_message is set.
 * Important as the most basic liveness check for the protobuf encoding path.
 */
static void test_broadcaster_rebuildCache_producesNonEmptyPayload(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "Test beacon", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    TEST_ASSERT_TRUE(bcast.payloadCacheDirty);

    bcast.rebuildCache();

    TEST_ASSERT_FALSE_MESSAGE(bcast.payloadCacheDirty, "rebuildCache must clear dirty flag");
    TEST_ASSERT_GREATER_THAN_MESSAGE(0, (int)bcast.payloadCacheSize, "rebuildCache must produce a non-empty payload");
}

// A second rebuild on an unchanged config must reproduce the first payload byte-for-byte.
// Comparing sizes only would pass a rebuild that changed content but not length.
static void test_broadcaster_rebuildCache_idempotent(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "idem", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.rebuildCache();
    const pb_size_t firstSize = bcast.payloadCacheSize;
    uint8_t first[sizeof(bcast.payloadCache)];
    memcpy(first, bcast.payloadCache, firstSize);

    bcast.rebuildCache();

    TEST_ASSERT_FALSE(bcast.payloadCacheDirty);
    TEST_ASSERT_EQUAL(firstSize, bcast.payloadCacheSize);
    TEST_ASSERT_EQUAL_MEMORY(first, bcast.payloadCache, firstSize);
}

/**
 * Verify the cached bytes round-trip through pb_decode back to the original message string.
 * Important to catch any protobuf field-tag or wire-type regression in the encoding path.
 */
static void test_broadcaster_rebuildCache_payloadDecodesCorrectly(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    const char *msg = "Hello, Meshtastic!";
    strncpy(moduleConfig.mesh_beacon.broadcast_message, msg, sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.rebuildCache();

    // Decode the cached bytes back into a MeshBeacon struct.
    meshtastic_MeshBeacon decoded = meshtastic_MeshBeacon_init_zero;
    pb_istream_t stream = pb_istream_from_buffer(bcast.payloadCache, bcast.payloadCacheSize);
    bool ok = pb_decode(&stream, &meshtastic_MeshBeacon_msg, &decoded);

    TEST_ASSERT_TRUE_MESSAGE(ok, "Cached payload must decode without error");
    TEST_ASSERT_EQUAL_STRING(msg, decoded.message);
}

/**
 * Verify offer_region and offer_preset are present in the encoded cache payload.
 * Important to confirm the offer-carrying path correctly uses the has_broadcast_offer_preset flag.
 */
static void test_broadcaster_rebuildCache_offerFieldsEncoded(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.broadcast_offer_region = meshtastic_Config_LoRaConfig_RegionCode_US;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "offer-test", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.rebuildCache();

    meshtastic_MeshBeacon decoded = meshtastic_MeshBeacon_init_zero;
    pb_istream_t stream = pb_istream_from_buffer(bcast.payloadCache, bcast.payloadCacheSize);
    pb_decode(&stream, &meshtastic_MeshBeacon_msg, &decoded);

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, decoded.offer_region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, decoded.offer_preset);
}

/**
 * Verify invalidateCache flips payloadCacheDirty back to true after a successful rebuild.
 * Important to confirm the cache-invalidation contract relied on by admin saves and config observers.
 */
static void test_broadcaster_invalidateCache_setsDirtyFlag(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.rebuildCache();
    TEST_ASSERT_FALSE(bcast.payloadCacheDirty);

    bcast.invalidateCache();
    TEST_ASSERT_TRUE(bcast.payloadCacheDirty);
}

// ===========================================================================
// Group 3: Broadcaster sendBeacon - packet structure
// ===========================================================================

/**
 * Verify the 'from' field is the local node number.
 * Important for correct source attribution in peer node tables that receive the beacon.
 */
static void test_broadcaster_sendBeacon_fromIsLocalNodeWhenUnset(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_BROADCAST_ENABLED;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "from-local", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_UINT32(kLocalNode, mockRouter->sentPackets[0].from);
}

/**
 * Verify the 'to' field is always NODENUM_BROADCAST regardless of other settings.
 * Important because beacons are mesh-wide announcements and must never be addressed to a single peer.
 */
static void test_broadcaster_sendBeacon_addressedToBroadcast(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "bcast-addr", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_UINT32(NODENUM_BROADCAST, mockRouter->sentPackets[0].to);
}

/**
 * Verify MESH_BEACON_APP portnum is used when the packet carries a radio offer payload.
 * Important so receivers use the structured protobuf decoder rather than treating it as raw text.
 */
static void test_broadcaster_sendBeacon_usesBeaconPortnum(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "portnum-check", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL(meshtastic_PortNum_MESH_BEACON_APP, mockRouter->sentPackets[0].decoded.portnum);
}

/**
 * Verify TEXT_MESSAGE_APP portnum is used when no offer content is present, even if a
 * broadcast target preset is set (that governs which radio config to use for TX, not portnum).
 * Important so standard clients display plain-text beacons without needing a MESH_BEACON_APP decoder.
 */
static void test_broadcaster_sendBeacon_fallsBackToTextMessagePortnum(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    const char *msg = "plain-text-beacon";
    strncpy(moduleConfig.mesh_beacon.broadcast_message, msg, sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);
    // Target preset set, but no offer - should still be TEXT_MESSAGE_APP
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    moduleConfig.mesh_beacon.broadcast_targets[0].has_preset = true;
    moduleConfig.mesh_beacon.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    const meshtastic_MeshPacket &p = mockRouter->sentPackets[0];
    TEST_ASSERT_EQUAL(meshtastic_PortNum_TEXT_MESSAGE_APP, p.decoded.portnum);
    TEST_ASSERT_EQUAL_UINT32(strlen(msg), p.decoded.payload.size);
    TEST_ASSERT_EQUAL_STRING_LEN(msg, (const char *)p.decoded.payload.bytes, p.decoded.payload.size);
}

/**
 * Verify the MESH_BEACON_APP payload decodes back to the original message string.
 * Important to catch encode/decode regressions in the full sendBeacon → wire → pb_decode round-trip.
 */
static void test_broadcaster_sendBeacon_payloadDecodesCorrectly(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    const char *msg = "Greetings from the beacon";
    strncpy(moduleConfig.mesh_beacon.broadcast_message, msg, sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    const meshtastic_MeshPacket &p = mockRouter->sentPackets[0];
    meshtastic_MeshBeacon decoded = meshtastic_MeshBeacon_init_zero;
    pb_istream_t stream = pb_istream_from_buffer(p.decoded.payload.bytes, p.decoded.payload.size);
    bool ok = pb_decode(&stream, &meshtastic_MeshBeacon_msg, &decoded);

    TEST_ASSERT_TRUE_MESSAGE(ok, "Sent payload must decode without error");
    TEST_ASSERT_EQUAL_STRING(msg, decoded.message);
}

/**
 * Verify a beacon with offer fields but no message text is still emitted on MESH_BEACON_APP.
 * Important because offer-only beacons are a valid use case that the early-return guard must not
 * suppress.
 */
static void test_broadcaster_sendBeacon_offerOnly_isSent(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL(meshtastic_PortNum_MESH_BEACON_APP, mockRouter->sentPackets[0].decoded.portnum);
}

/**
 * Verify runOnce sends exactly one packet when broadcast_enabled is true.
 * Important to confirm the OSThread timer callback drives the full send path end-to-end.
 */
static void test_broadcaster_runOnce_sendsWhenEnabled(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_BROADCAST_ENABLED;
    moduleConfig.mesh_beacon.broadcast_interval_secs = 3600;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "runOnce-enabled",
            sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.runOnce();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
}

/**
 * Verify runOnce transmits nothing when broadcast_enabled is false.
 * Important to confirm the feature can be cleanly disabled via remote admin without rebooting.
 */
static void test_broadcaster_runOnce_silentWhenDisabled(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags &= ~MESH_BEACON_FLAG_BROADCAST_ENABLED;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "runOnce-disabled",
            sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.runOnce();

    TEST_ASSERT_EQUAL_UINT32(0, mockRouter->sentPackets.size());
}

/**
 * Verify runOnce sleeps only the rest of the interval when the history shows a recent send.
 * Important because a reboot inside the window otherwise pushes the next beacon to boot + a full interval,
 * nearly doubling the gap on a long interval.
 */
static void test_broadcaster_runOnce_withinInterval_waitsRemainder(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_BROADCAST_ENABLED;
    moduleConfig.mesh_beacon.broadcast_interval_secs = 48 * 3600;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "remainder", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    const uint32_t intervalMs = 48UL * 3600 * 1000;
    const uint32_t elapsedMs = 12UL * 3600 * 1000;
    Time::setTestMillis(3600UL * 1000);
    TransmitHistory::getInstance()->setLastSentToMesh(meshtastic_PortNum_MESH_BEACON_APP); // tearDown frees it
    Time::advanceTestMillis(elapsedMs);

    MeshBeaconBroadcastModuleTestShim bcast;
    const int32_t next = bcast.runOnce();

    TEST_ASSERT_EQUAL_UINT32(0, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_INT32((int32_t)(intervalMs - elapsedMs), next);

    Time::advanceTestMillis((uint32_t)next);
    TEST_ASSERT_EQUAL_INT32((int32_t)intervalMs, bcast.runOnce());
    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
}

/**
 * Verify a due beacon held by the air-util limit retries on a capped doubling backoff, then sends once the limit clears.
 * Important because a held beacon otherwise waits a whole interval, and the TX budget it waits on clears within the hour.
 */
static void test_broadcaster_runOnce_airtimeHeld_backsOffThenSends(void)
{
    resetConfig();
    config.lora.override_duty_cycle = false; // EU_868 is 10% duty cycle, so the polite TX limit is 5%
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_BROADCAST_ENABLED;
    moduleConfig.mesh_beacon.broadcast_interval_secs = 48 * 3600;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "held", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);
    testAirTime->logAirtime(TX_LOG, 10 * 60 * 1000); // 10 minutes of TX in the last hour
    TEST_ASSERT_FALSE(testAirTime->isTxAllowedAirUtil());

    MeshBeaconBroadcastModuleTestShim bcast;
    const int32_t expected[] = {5, 10, 20, 40, 60, 60};
    for (int32_t minutes : expected)
        TEST_ASSERT_EQUAL_INT32(minutes * 60 * 1000, bcast.runOnce());
    TEST_ASSERT_EQUAL_UINT32(0, mockRouter->sentPackets.size());

    config.lora.override_duty_cycle = true;
    TEST_ASSERT_EQUAL_INT32(48 * 3600 * 1000, bcast.runOnce());
    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
}

/**
 * Verify saving the beacon config pulls the broadcaster's next run in from the old period.
 * Important because enabling broadcast or shortening the interval otherwise waits out the period in force.
 */
static void test_broadcaster_setModuleConfig_reschedulesSoon(void)
{
    resetConfig();
    MeshBeaconBroadcastModuleTestShim bcast;
    meshBeaconBroadcastModule = &bcast;
    bcast.setThreadInterval(48UL * 3600 * 1000);

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.flags = MESH_BEACON_FLAG_BROADCAST_ENABLED;
    bcfg.broadcast_interval_secs = 2 * 3600;
    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    TEST_ASSERT_EQUAL_UINT32(MESHMODULE_MIN_BROADCAST_DELAY_MS, bcast.threadInterval());
}

/**
 * Verify a config save that lands while runOnce() runs still shortens the next run.
 * Important because on nRF52 the BLE write callback saves on its own task, and run() applies runOnce()'s return after
 * any setIntervalFromNow() made meanwhile, which would leave the new config waiting out the old interval.
 */
static void test_broadcaster_rescheduleDuringRun_isKept(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_BROADCAST_ENABLED;
    moduleConfig.mesh_beacon.broadcast_interval_secs = 48 * 3600;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "mid-run", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    mockRouter->onSend = [&bcast]() { bcast.reschedule(); };
    TEST_ASSERT_EQUAL_INT32(MESHMODULE_MIN_BROADCAST_DELAY_MS, bcast.runOnce());
    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());

    mockRouter->onSend = nullptr;
    TEST_ASSERT_EQUAL_INT32(48 * 3600 * 1000, bcast.runOnce()); // the request does not outlive the run that saw it
}

// ===========================================================================
// Group 4: Listener - offer caching and guards
// ===========================================================================

// Helper: build a decoded MESH_BEACON_APP packet carrying the given MeshBeacon.
static meshtastic_MeshPacket makeBeaconPacket(const meshtastic_MeshBeacon &b, NodeNum from = kRemoteNode)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = from;
    p.to = NODENUM_BROADCAST;
    p.id = 0xDEAD0001;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_MESH_BEACON_APP;
    p.decoded.payload.size =
        (pb_size_t)pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_MeshBeacon_msg, &b);
    return p;
}

/**
 * Verify a beacon carrying preset and region offer fields is stored in lastReceivedOffer.
 * Important to confirm the client app's offer cache is populated correctly for join-offer UI flows.
 */
static void test_listener_receiveWithOffer_cachesOffer(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_LISTEN_ENABLED;

    MeshBeaconListenerModuleTestShim listener;
    MeshBeaconListenerModule::lastReceivedOffer = {};

    meshtastic_MeshBeacon b = meshtastic_MeshBeacon_init_zero;
    strncpy(b.message, "Join us on US/MEDIUM_FAST", sizeof(b.message) - 1);
    b.has_offer_preset = true;
    b.offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    b.offer_region = meshtastic_Config_LoRaConfig_RegionCode_US;

    meshtastic_MeshPacket mp = makeBeaconPacket(b);
    listener.handleReceivedProtobuf(mp, &b);

    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconListenerModule::lastReceivedOffer.valid, "Offer with preset must be cached");
    TEST_ASSERT_EQUAL(kRemoteNode, MeshBeaconListenerModule::lastReceivedOffer.sender);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, MeshBeaconListenerModule::lastReceivedOffer.preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, MeshBeaconListenerModule::lastReceivedOffer.region);
}

/**
 * Verify a beacon with a full ChannelSettings offer sets has_channel and copies the channel struct.
 * Important because the client app checks has_channel before rendering a channel join offer.
 */
static void test_listener_receiveWithChannelOffer_setsHasChannel(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_LISTEN_ENABLED;

    MeshBeaconListenerModuleTestShim listener;
    MeshBeaconListenerModule::lastReceivedOffer = {};

    meshtastic_MeshBeacon b = meshtastic_MeshBeacon_init_zero;
    strncpy(b.message, "Channel offer test", sizeof(b.message) - 1);
    b.has_offer_channel = true;
    b.offer_channel.channel_num = 5;
    strncpy(b.offer_channel.name, "TestNet", sizeof(b.offer_channel.name) - 1);

    meshtastic_MeshPacket mp = makeBeaconPacket(b);
    listener.handleReceivedProtobuf(mp, &b);

    TEST_ASSERT_TRUE(MeshBeaconListenerModule::lastReceivedOffer.valid);
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconListenerModule::lastReceivedOffer.has_channel,
                             "has_channel must be set when offer_channel is present");
    TEST_ASSERT_EQUAL_UINT32(5, MeshBeaconListenerModule::lastReceivedOffer.channel.channel_num);
}

/**
 * Verify a beacon with neither message text nor offer fields is silently discarded.
 * Important to avoid spurious cache updates and wasted inbox copies from empty-payload packets.
 */
static void test_listener_emptyMessageWithoutOffer_isDropped(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_LISTEN_ENABLED;

    MeshBeaconListenerModuleTestShim listener;
    MeshBeaconListenerModule::lastReceivedOffer = {};

    meshtastic_MeshBeacon b = meshtastic_MeshBeacon_init_zero;
    // message field intentionally left blank

    meshtastic_MeshPacket mp = makeBeaconPacket(b);
    listener.handleReceivedProtobuf(mp, &b);

    TEST_ASSERT_FALSE_MESSAGE(MeshBeaconListenerModule::lastReceivedOffer.valid, "Empty message must not update offer cache");
}

/**
 * Verify a LONG_FAST offer (preset enum value 0) with no message still populates the offer cache.
 * Important to guard the has_offer_preset fix - LONG_FAST must not be treated as 'no offer present'.
 */
static void test_listener_offerOnly_isCached(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_LISTEN_ENABLED;

    MeshBeaconListenerModuleTestShim listener;
    MeshBeaconListenerModule::lastReceivedOffer = {};

    meshtastic_MeshBeacon b = meshtastic_MeshBeacon_init_zero;
    b.has_offer_preset = true;
    b.offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;

    meshtastic_MeshPacket mp = makeBeaconPacket(b);
    listener.handleReceivedProtobuf(mp, &b);

    TEST_ASSERT_TRUE(MeshBeaconListenerModule::lastReceivedOffer.valid);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, MeshBeaconListenerModule::lastReceivedOffer.preset);
}

/**
 * Verify a null MeshBeacon pointer is handled gracefully and returns false without a crash.
 * Important to guard against the ProtobufModule base class passing nullptr on a decode failure.
 */
static void test_listener_nullBeacon_isDropped(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_LISTEN_ENABLED;

    MeshBeaconListenerModuleTestShim listener;
    MeshBeaconListenerModule::lastReceivedOffer = {};

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    bool result = listener.handleReceivedProtobuf(mp, nullptr);

    TEST_ASSERT_FALSE_MESSAGE(result, "Null beacon must return false");
    TEST_ASSERT_FALSE(MeshBeaconListenerModule::lastReceivedOffer.valid);
}

/**
 * Verify a text-only beacon (no offer fields set) does not mark the offer cache valid.
 * Important to prevent the client from showing a join dialog in response to plain-text beacons.
 */
static void test_listener_receiveWithNoOffer_cacheStaysInvalid(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_LISTEN_ENABLED;

    MeshBeaconListenerModuleTestShim listener;
    MeshBeaconListenerModule::lastReceivedOffer = {};

    meshtastic_MeshBeacon b = meshtastic_MeshBeacon_init_zero;
    strncpy(b.message, "No offer here", sizeof(b.message) - 1);
    // has_offer_preset == false, has_offer_channel == false

    meshtastic_MeshPacket mp = makeBeaconPacket(b);
    listener.handleReceivedProtobuf(mp, &b);

    TEST_ASSERT_FALSE_MESSAGE(MeshBeaconListenerModule::lastReceivedOffer.valid, "No offer fields → cache must stay invalid");
}

/**
 * Verify the listener does NOT unwrap a combined beacon's text into a synthesized TEXT_MESSAGE_APP.
 * The original MESH_BEACON_APP packet already reaches the client (the handler returns CONTINUE), so
 * a beacon-aware client reads `message` directly from it - injecting a copy would only duplicate it,
 * and re-injecting onto the mesh would amplify/re-attribute. So: nothing onto the mesh, nothing
 * synthesized to the phone, and the handler must not consume the packet.
 */
static void test_listener_textMessage_notUnwrapped(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_LISTEN_ENABLED;

    MeshBeaconListenerModuleTestShim listener;
    MeshBeaconListenerModule::lastReceivedOffer = {};

    meshtastic_MeshBeacon b = meshtastic_MeshBeacon_init_zero;
    strncpy(b.message, "hello mesh", sizeof(b.message) - 1);

    meshtastic_MeshPacket mp = makeBeaconPacket(b);
    bool consumed = listener.handleReceivedProtobuf(mp, &b);

    // CONTINUE (not STOP): the original MESH_BEACON_APP keeps flowing to the client, which reads
    // `message` from it - the simple path for a beacon-aware client.
    TEST_ASSERT_FALSE_MESSAGE(consumed, "Listener must not consume the beacon; the original must reach the client");
    // Nothing re-injected onto the mesh.
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, mockRouter->sentPackets.size(),
                                     "Received beacon text must not be re-injected into the mesh");
    // No synthesized TEXT_MESSAGE_APP delivered to the phone (no duplicate of the beacon's text).
    meshtastic_MeshPacket *toPhone = service->getForPhone();
    TEST_ASSERT_NULL_MESSAGE(toPhone, "Listener must not inject a duplicate text packet to the phone");
}

/**
 * Verify wantPacket returns false for MESH_BEACON_APP when listen_enabled is false.
 * Important to confirm the module opts out of processing when its config flag is cleared.
 */
static void test_listener_wantPacket_falseWhenDisabled(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags &= ~MESH_BEACON_FLAG_LISTEN_ENABLED;

    MeshBeaconListenerModuleTestShim listener;

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.decoded.portnum = meshtastic_PortNum_MESH_BEACON_APP;

    TEST_ASSERT_FALSE(listener.wantPacket(&mp));
}

/**
 * Verify wantPacket returns true for MESH_BEACON_APP packets when listen_enabled is true.
 * Important as a basic routing sanity check confirming the module is registered for its portnum.
 */
static void test_listener_wantPacket_trueWhenEnabled(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_LISTEN_ENABLED;

    MeshBeaconListenerModuleTestShim listener;

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.decoded.portnum = meshtastic_PortNum_MESH_BEACON_APP;

    TEST_ASSERT_TRUE(listener.wantPacket(&mp));
}

// ===========================================================================
// Group 6: Legacy split messages
// ===========================================================================

/**
 * Verify the first packet in a legacy-split send is MESH_BEACON_APP (the offer packet).
 * Important so receivers without a MESH_BEACON_APP decoder still get the text from packet B.
 */
static void test_broadcaster_legacySplit_firstPacketIsBeaconApp(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_LEGACY_SPLIT;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "split-offer-only",
            sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(2, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL(meshtastic_PortNum_MESH_BEACON_APP, mockRouter->sentPackets[0].decoded.portnum);
}

/**
 * Verify the MESH_BEACON_APP packet in a legacy-split send carries no message text.
 * Important so peers' MESH_BEACON_APP handlers do not duplicate the text already in packet B.
 */
static void test_broadcaster_legacySplit_firstPacketHasNoMessageText(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_LEGACY_SPLIT;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "hidden-in-split",
            sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(2, mockRouter->sentPackets.size());
    const meshtastic_MeshPacket &pA = mockRouter->sentPackets[0];
    meshtastic_MeshBeacon decodedA = meshtastic_MeshBeacon_init_zero;
    pb_istream_t stream = pb_istream_from_buffer(pA.decoded.payload.bytes, pA.decoded.payload.size);
    pb_decode(&stream, &meshtastic_MeshBeacon_msg, &decodedA);
    TEST_ASSERT_EQUAL_STRING_MESSAGE("", decodedA.message, "Offer-only MESH_BEACON_APP must have empty message");
}

/**
 * Verify the second packet in a legacy-split send is TEXT_MESSAGE_APP containing the message text.
 * Important so legacy clients that only handle TEXT_MESSAGE_APP receive the human-readable text.
 */
static void test_broadcaster_legacySplit_secondPacketIsTextMessage(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_LEGACY_SPLIT;
    const char *msg = "split-B-text";
    strncpy(moduleConfig.mesh_beacon.broadcast_message, msg, sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(2, mockRouter->sentPackets.size());
    const meshtastic_MeshPacket &pB = mockRouter->sentPackets[1];
    TEST_ASSERT_EQUAL(meshtastic_PortNum_TEXT_MESSAGE_APP, pB.decoded.portnum);
    TEST_ASSERT_EQUAL_STRING_LEN(msg, (const char *)pB.decoded.payload.bytes, pB.decoded.payload.size);
}

// ===========================================================================
// Group 7: Beacon channel addressing (target channel-table slot)
// ===========================================================================

/**
 * With no target channel_index, the beacon must be addressed at the primary channel, which stays
 * unchanged. Guards against the beacon churning the channel table when it isn't needed.
 */
static void test_broadcaster_noChannelOverride_doesNotSwapPrimary(void)
{
    resetConfig();
    static const uint8_t homePsk[16] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    installTestPrimaryChannel("Home", homePsk, sizeof(homePsk));

    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    // No target channel_index.

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_TRUE_MESSAGE(mockRouter->primaryAtSend.size() >= 1, "expected at least one send");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, mockRouter->sentPackets[0].channel, "beacon must be addressed at the primary slot");
    TEST_ASSERT_EQUAL_STRING_MESSAGE("Home", mockRouter->primaryAtSend[0].name,
                                     "primary must stay unchanged when no channel override is set");
}

/**
 * A broadcast_target whose channel_index points at a configured table slot must be addressed at THAT
 * slot, so perhapsEncode() encrypts with its key, and the primary must never be overwritten to get there.
 */
static void test_broadcaster_targetChannelIndex_usesTableSlot(void)
{
    resetConfig();
    static const uint8_t homePsk[16] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    static const uint8_t beaconPsk[16] = {0xBB, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                                          0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f};
    installTestPrimaryChannel("Home", homePsk, sizeof(homePsk));
    installTestSecondaryChannel(1, "BeaconNet", beaconPsk, sizeof(beaconPsk));

    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true; // content to send
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    moduleConfig.mesh_beacon.broadcast_targets[0].has_channel_index = true;
    moduleConfig.mesh_beacon.broadcast_targets[0].channel_index = 1;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_TRUE_MESSAGE(mockRouter->primaryAtSend.size() >= 1, "expected at least one send");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, mockRouter->sentPackets[0].channel, "beacon must be addressed at the referenced slot");
    const meshtastic_ChannelSettings &atSend = mockRouter->primaryAtSend[0];
    TEST_ASSERT_EQUAL_STRING_MESSAGE("Home", atSend.name, "primary must not be overwritten to reach the slot");
    TEST_ASSERT_EQUAL_UINT(sizeof(homePsk), atSend.psk.size);
    TEST_ASSERT_EQUAL_UINT8(0xAA, atSend.psk.bytes[0]);
}

/**
 * A broadcast_target whose channel_index points at a BLANK table slot (no name, no PSK) is skipped:
 * falling back would send under the primary's name and key, which is the preset default only when unnamed.
 */
static void test_broadcaster_targetChannelIndex_blankSlotSkipsTarget(void)
{
    resetConfig();
    static const uint8_t homePsk[16] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    installTestPrimaryChannel("Home", homePsk, sizeof(homePsk));
    installTestSecondaryChannel(1, nullptr, nullptr, 0); // blank slot: no name, no PSK

    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    moduleConfig.mesh_beacon.broadcast_targets[0].has_channel_index = true;
    moduleConfig.mesh_beacon.broadcast_targets[0].channel_index = 1;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    // Nothing goes out: the only target names an unusable slot, and is skipped rather than sent on the primary.
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, mockRouter->sentPackets.size(), "blank slot must skip the target, not use the primary");
}

/**
 * Two broadcast_targets that resolve to the same effective radio config (same preset/region/channel)
 * must produce only ONE beacon - the payload is identical, so re-broadcasting wastes airtime.
 */
static void test_broadcaster_duplicateTargets_dedupedToOnePacket(void)
{
    resetConfig();
    static const uint8_t homePsk[16] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    installTestPrimaryChannel("Home", homePsk, sizeof(homePsk));

    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    moduleConfig.mesh_beacon.broadcast_targets_count = 2;
    for (int i = 0; i < 2; i++) {
        moduleConfig.mesh_beacon.broadcast_targets[i].has_preset = true;
        moduleConfig.mesh_beacon.broadcast_targets[i].preset = meshtastic_Config_LoRaConfig_ModemPreset_NARROW_SLOW;
        moduleConfig.mesh_beacon.broadcast_targets[i].region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    }

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, mockRouter->sentPackets.size(), "duplicate targets must collapse to one beacon");
}

/**
 * Two distinct broadcast_targets (different presets) must BOTH be sent - dedup must not over-collapse.
 */
static void test_broadcaster_distinctTargets_bothSent(void)
{
    resetConfig();
    static const uint8_t homePsk[16] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    installTestPrimaryChannel("Home", homePsk, sizeof(homePsk));

    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    moduleConfig.mesh_beacon.broadcast_targets_count = 2;
    moduleConfig.mesh_beacon.broadcast_targets[0].has_preset = true;
    moduleConfig.mesh_beacon.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_NARROW_SLOW;
    moduleConfig.mesh_beacon.broadcast_targets[1].has_preset = true;
    moduleConfig.mesh_beacon.broadcast_targets[1].preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, mockRouter->sentPackets.size(), "distinct targets must each be sent");
}

// ---------------------------------------------------------------------------
// Radio switch/restore re-entrancy
// ---------------------------------------------------------------------------

/**
 * Stands in for a real driver on the restore path. RadioLibInterface::reconfigure() standbys the
 * chip, setStandby() calls completeSending(), and completeSending() calls back into
 * reconfigureForBeaconTX(iface, nullptr) - so reconfigure() re-entering is the normal case, not an
 * exotic one. Bounded, so a regression fails an assertion instead of overflowing the stack.
 */
class ReentrantRadioInterface : public RadioInterface
{
  public:
    static constexpr int kReentryLimit = 16;
    int reconfigureCalls = 0;
    bool reenterOnReconfigure = false;
    // Non-zero stand in for applyModemConfig() writing region-clamped values back into config.lora.
    int8_t txPowerOnReconfigure = 0;
    uint32_t bandwidthOnReconfigure = 0;

    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }

    uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) override
    {
        (void)totalPacketLen;
        (void)received;
        return 0;
    }

    bool reconfigure() override
    {
        reconfigureCalls++;
        if (txPowerOnReconfigure)
            config.lora.tx_power = txPowerOnReconfigure;
        if (bandwidthOnReconfigure)
            config.lora.bandwidth = bandwidthOnReconfigure;
        if (reenterOnReconfigure && reconfigureCalls < kReentryLimit)
            MeshBeaconModule::reconfigureForBeaconTX(this, nullptr);
        return true;
    }
};

/**
 * The restore must clear its guard before reconfiguring, or completeSending() re-enters the restore
 * branch and it reconfigures the radio once per level until the stack runs out. Seen in the field as
 * a run of "Beacon: restore radio config after TX" with a full applyModemConfig() between each.
 */
static void test_beaconRestore_isNotReenteredByCompleteSending(void)
{
    resetConfig();
    static const uint8_t homePsk[16] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    installTestPrimaryChannel("Home", homePsk, sizeof(homePsk));

    ReentrantRadioInterface radio;
    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x5EED0001;
    MeshBeaconModule::setTargetRadioSettings(&pkt, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);

    // Switch to the beacon config. Not the case under test, so leave re-entry off.
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, &pkt), "beacon switch should have applied");
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, config.lora.modem_preset,
                                  "switch must leave the radio on the beacon preset");

    // Now restore, with reconfigure() re-entering exactly as completeSending() does.
    MeshBeaconModule::clearTargetRadioSettings(&pkt);
    radio.reconfigureCalls = 0;
    radio.reenterOnReconfigure = true;
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, nullptr), "restore should have applied");

    TEST_ASSERT_EQUAL_INT_MESSAGE(1, radio.reconfigureCalls, "restore must reconfigure the radio exactly once");
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, config.lora.modem_preset,
                                  "restore must put the home preset back");
    TEST_ASSERT_EQUAL_STRING_MESSAGE("Home", channels.getByIndex(channels.getPrimaryIndex()).settings.name,
                                     "restore must put the home channel back");
}

/**
 * A second switch before the restore has run must survive the same re-entry. completeSending() calls
 * in with a null packet, which reads as "restore" - so without the guard it would undo the switch that
 * is still being applied, leaving the beacon to transmit on the home channel instead of its target.
 */
static void test_beaconSwitch_isNotUndoneByCompleteSending(void)
{
    resetConfig();
    static const uint8_t homePsk[16] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    installTestPrimaryChannel("Home", homePsk, sizeof(homePsk));

    ReentrantRadioInterface radio;
    meshtastic_MeshPacket first = meshtastic_MeshPacket_init_zero;
    first.id = 0x5EED0002;
    MeshBeaconModule::setTargetRadioSettings(&first, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, &first), "first switch should have applied");

    // Second switch with the restore still outstanding, and reconfigure() re-entering.
    meshtastic_MeshPacket second = meshtastic_MeshPacket_init_zero;
    second.id = 0x5EED0003;
    MeshBeaconModule::setTargetRadioSettings(&second, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    radio.reconfigureCalls = 0;
    radio.reenterOnReconfigure = true;
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, &second), "second switch should have applied");

    TEST_ASSERT_EQUAL_INT_MESSAGE(1, radio.reconfigureCalls, "second switch must reconfigure the radio exactly once");
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST, config.lora.modem_preset,
                                  "second switch must not be undone mid-flight");

    // The home config must still be recoverable afterwards - the snapshot survives a second switch.
    radio.reenterOnReconfigure = false;
    MeshBeaconModule::clearTargetRadioSettings(&first);
    MeshBeaconModule::clearTargetRadioSettings(&second);
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, nullptr), "restore should have applied");
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, config.lora.modem_preset,
                                  "restore must return to the home preset, not the first beacon target");
    TEST_ASSERT_EQUAL_STRING_MESSAGE("Home", channels.getByIndex(channels.getPrimaryIndex()).settings.name,
                                     "restore must return to the home channel");
}

/** A restore with nothing switched must do nothing at all - the guard is what makes re-entry safe. */
static void test_beaconRestore_withoutSwitch_isNoOp(void)
{
    resetConfig();
    ReentrantRadioInterface radio;

    // reconfigureForBeaconTX() keeps its switched/not-switched state in a function-local static, so an
    // earlier test that aborted mid-way can leave a switch outstanding. Drain it before asserting.
    MeshBeaconModule::reconfigureForBeaconTX(&radio, nullptr);

    radio.reconfigureCalls = 0;
    radio.reenterOnReconfigure = true;
    TEST_ASSERT_FALSE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, nullptr), "restore without a switch is a no-op");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, radio.reconfigureCalls, "no-op restore must not touch the radio");
}

/**
 * The restore is driven by "our beacon finished", not by "the radio changed state". completeSending()
 * clears a packet's target settings before restoring, so a caller that arrives without that - the
 * pre-TX channel scan standbys the radio, and setStandby() calls completeSending() - must be refused.
 * Otherwise the home config goes back under a beacon that has not keyed up yet, and it transmits on
 * the wrong preset with the beacon channel hash already stamped on it.
 */
static void test_beaconRestore_deferredUntilPacketCompletes(void)
{
    resetConfig();
    static const uint8_t homePsk[16] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    installTestPrimaryChannel("Home", homePsk, sizeof(homePsk));

    ReentrantRadioInterface radio;
    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x5EED0004;
    MeshBeaconModule::setTargetRadioSettings(&pkt, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, &pkt), "beacon switch should have applied");

    // The packet has not been sent yet, so its target settings are still live.
    radio.reconfigureCalls = 0;
    TEST_ASSERT_FALSE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, nullptr),
                              "restore must be refused while the beacon is still outstanding");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, radio.reconfigureCalls, "a refused restore must not touch the radio");
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, config.lora.modem_preset,
                                  "the beacon preset must still be in place when the packet keys up");

    // completeSending() clears the target settings first; only then is the restore ours to make.
    MeshBeaconModule::clearTargetRadioSettings(&pkt);
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, nullptr), "restore should have applied");
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, config.lora.modem_preset,
                                  "restore must put the home preset back");
    TEST_ASSERT_EQUAL_STRING_MESSAGE("Home", channels.getByIndex(channels.getPrimaryIndex()).settings.name,
                                     "restore must put the home channel back");
}

// ---------------------------------------------------------------------------
// MeshBeaconTxHook (the radio driver's view of the beacon)
// ---------------------------------------------------------------------------

/**
 * Normal traffic must pass straight through the hook: no radio switch, no drop, and nothing claimed
 * that would stop the driver listening on a busy channel.
 */
static void test_txHook_normalPacket_isSend(void)
{
    resetConfig();
    static const uint8_t homePsk[16] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    installTestPrimaryChannel("Home", homePsk, sizeof(homePsk));

    MeshBeaconTxHook hook;
    ReentrantRadioInterface radio;
    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x7A000001;

    TEST_ASSERT_EQUAL_INT_MESSAGE(RadioTxHook::PRETX_SEND, RadioTxHooks::beforeTransmit(&radio, &pkt),
                                  "a packet with no beacon target must transmit as usual");
    TEST_ASSERT_FALSE_MESSAGE(RadioTxHooks::holdsRadio(&pkt), "normal traffic must not claim the radio");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, radio.reconfigureCalls, "normal traffic must not reconfigure the radio");
}

/**
 * A beacon asks the driver for a fresh transmit delay, because the switch leaves the radio on a
 * channel the last channel scan never covered.
 */
static void test_txHook_beaconPacket_isDefer(void)
{
    resetConfig();
    static const uint8_t homePsk[16] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    installTestPrimaryChannel("Home", homePsk, sizeof(homePsk));

    MeshBeaconTxHook hook;
    ReentrantRadioInterface radio;
    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x7A000002;
    MeshBeaconModule::setTargetRadioSettings(&pkt, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);

    TEST_ASSERT_EQUAL_INT_MESSAGE(RadioTxHook::PRETX_DEFER, RadioTxHooks::beforeTransmit(&radio, &pkt),
                                  "a beacon switch must defer the transmit");
    TEST_ASSERT_TRUE_MESSAGE(RadioTxHooks::holdsRadio(&pkt), "a queued beacon must claim the radio");
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, config.lora.modem_preset,
                                  "the hook must leave the radio on the beacon preset");

    // packetReleased() is what the driver calls once the packet is sent, cancelled or dropped.
    RadioTxHooks::packetReleased(&radio, &pkt);
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, config.lora.modem_preset,
                                  "releasing the packet must put the home preset back");
    TEST_ASSERT_EQUAL_STRING_MESSAGE("Home", channels.getByIndex(channels.getPrimaryIndex()).settings.name,
                                     "releasing the packet must put the home channel back");
}

/**
 * SHORT_TURBO is not legal on EU_868, so the beacon has nowhere valid to transmit. The driver must be
 * told to drop it rather than let it fall through onto the home config.
 */
static void test_txHook_invalidTarget_isDrop(void)
{
    resetConfig();
    static const uint8_t homePsk[16] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    installTestPrimaryChannel("Home", homePsk, sizeof(homePsk));

    MeshBeaconTxHook hook;
    ReentrantRadioInterface radio;
    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x7A000003;
    MeshBeaconModule::setTargetRadioSettings(&pkt, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);

    TEST_ASSERT_EQUAL_INT_MESSAGE(RadioTxHook::PRETX_DROP, RadioTxHooks::beforeTransmit(&radio, &pkt),
                                  "an invalid target config must be dropped, not transmitted");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, radio.reconfigureCalls, "a dropped beacon must not reconfigure the radio");
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, config.lora.modem_preset,
                                  "a dropped beacon must leave the home preset alone");

    RadioTxHooks::packetReleased(&radio, &pkt); // the driver's drop path, so the sidecar entry is freed
    TEST_ASSERT_FALSE_MESSAGE(MeshBeaconModule::hasTargetRadioSettings(&pkt), "the dropped packet's target must be released");
}

/**
 * The hook list is what keeps the driver free of module includes: with nothing registered every call
 * is a no-op, so a build without the beacon module behaves exactly as one with beacons idle.
 */
static void test_txHook_unregistered_isNoOp(void)
{
    resetConfig();
    ReentrantRadioInterface radio;
    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x7A000004;
    MeshBeaconModule::setTargetRadioSettings(&pkt, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);

    TEST_ASSERT_EQUAL_INT_MESSAGE(RadioTxHook::PRETX_SEND, RadioTxHooks::beforeTransmit(&radio, &pkt),
                                  "with no hook registered even a beacon is ordinary traffic to the driver");
    TEST_ASSERT_FALSE_MESSAGE(RadioTxHooks::holdsRadio(&pkt), "with no hook registered nothing claims the radio");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, radio.reconfigureCalls, "with no hook registered the radio is never reconfigured");

    MeshBeaconModule::clearTargetRadioSettings(&pkt);
}

/**
 * A higher-priority packet can enqueue ahead of a still-queued beacon, so the driver asks the hook about
 * an untagged packet while the beacon that armed the switch is live. The restore gate is right to hold
 * off a release then, and wrong to hold off this: the untagged packet is about to key up, and without
 * the restore it transmits on the beacon's preset, slot and region.
 */
static void test_txHook_untaggedPacketAheadOfQueuedBeacon_restoresHome(void)
{
    resetConfig();
    static const uint8_t homePsk[16] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    installTestPrimaryChannel("Home", homePsk, sizeof(homePsk));

    MeshBeaconTxHook hook;
    ReentrantRadioInterface radio;

    // The beacon reaches the head of the queue and the hook switches the radio for it.
    meshtastic_MeshPacket beacon = meshtastic_MeshPacket_init_zero;
    beacon.id = 0x7A000005;
    MeshBeaconModule::setTargetRadioSettings(&beacon, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    TEST_ASSERT_EQUAL_INT_MESSAGE(RadioTxHook::PRETX_DEFER, RadioTxHooks::beforeTransmit(&radio, &beacon),
                                  "the beacon switch should have applied");
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, config.lora.modem_preset,
                                  "the radio must be on the beacon preset before the queue jump");

    // An ordinary packet now jumps the queue. The beacon is still queued, so its target is still live.
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::hasTargetRadioSettings(&beacon),
                             "the queued beacon must still hold its target, or this is not the case under test");
    meshtastic_MeshPacket ordinary = meshtastic_MeshPacket_init_zero;
    ordinary.id = 0x7A000006;

    TEST_ASSERT_EQUAL_INT_MESSAGE(RadioTxHook::PRETX_DEFER, RadioTxHooks::beforeTransmit(&radio, &ordinary),
                                  "restoring the radio owes the driver a fresh delay and scan");
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, config.lora.modem_preset,
                                  "an untagged packet must never transmit on the beacon preset");
    TEST_ASSERT_EQUAL_STRING_MESSAGE("Home", channels.getByIndex(channels.getPrimaryIndex()).settings.name,
                                     "an untagged packet must never transmit on the beacon channel");

    // The beacon is not lost by the restore: it switches the radio back when it next reaches the head.
    TEST_ASSERT_EQUAL_INT_MESSAGE(RadioTxHook::PRETX_DEFER, RadioTxHooks::beforeTransmit(&radio, &beacon),
                                  "the beacon must switch back when it reaches the head again");
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, config.lora.modem_preset,
                                  "the beacon must be back on its target preset");

    MeshBeaconModule::clearTargetRadioSettings(&beacon);
    RadioTxHooks::packetReleased(&radio, &beacon);
}

// ===========================================================================
// Group 9: Frequency slots (BroadcastTarget.frequency_slot, the offer's slot)
// ===========================================================================

static const uint8_t kHomePsk[16] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                     0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};

// The node on US/LONG_FAST, where slots are plentiful (104 at 250 kHz) and LongFast derives to slot 20.
static void resetConfigUS()
{
    resetConfig();
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();
}

static meshtastic_Config_LoRaConfig loraProbe(meshtastic_Config_LoRaConfig_RegionCode region,
                                              meshtastic_Config_LoRaConfig_ModemPreset preset, uint32_t slot)
{
    meshtastic_Config_LoRaConfig probe = config.lora;
    probe.use_preset = true;
    probe.region = region;
    probe.modem_preset = preset;
    probe.channel_num = slot;
    return probe;
}

// The offer a sent MESH_BEACON_APP packet carries.
static meshtastic_MeshBeacon decodeSentBeacon(size_t i)
{
    meshtastic_MeshBeacon b = meshtastic_MeshBeacon_init_zero;
    const meshtastic_MeshPacket &p = mockRouter->sentPackets[i];
    pb_istream_t stream = pb_istream_from_buffer(p.decoded.payload.bytes, p.decoded.payload.size);
    TEST_ASSERT_TRUE_MESSAGE(pb_decode(&stream, &meshtastic_MeshBeacon_msg, &b), "sent beacon must decode");
    return b;
}

/**
 * The slot rule the beacon shares with applyModemConfig(): an in-range pin wins, anything else derives, and a
 * blank name derives as the preset name. US LongFast landing on slot 20 is the value every US node runs.
 */
static void test_resolveFrequencySlot_pinWinsElseDerives(void)
{
    resetConfigUS();
    const auto us = meshtastic_Config_LoRaConfig_RegionCode_US;
    const auto longFast = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;

    TEST_ASSERT_EQUAL_UINT32(104, RadioInterface::frequencySlotCount(loraProbe(us, longFast, 0)));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(48, RadioInterface::resolveFrequencySlot(loraProbe(us, longFast, 48), "LongFast"),
                                     "an in-range pin must win");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(20, RadioInterface::resolveFrequencySlot(loraProbe(us, longFast, 0), "LongFast"),
                                     "unpinned LongFast derives to slot 20");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(20, RadioInterface::resolveFrequencySlot(loraProbe(us, longFast, 0), ""),
                                     "a blank name must derive as the preset name");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(20, RadioInterface::resolveFrequencySlot(loraProbe(us, longFast, 500), "LongFast"),
                                     "an out-of-range pin must derive, as applyModemConfig() does");
}

/**
 * RadioInterface::frequencySlotCount() must report no slots for UNSET, which is no band: its table entry spans
 * 902-928 MHz only as a placeholder. Counting that span (104 at LongFast) accepted beacon slot pins and derived
 * slots for a node with no region. An unknown region code resolves to UNSET and must count the same.
 */
static void test_frequencySlotCount_unsetRegionHoldsNone(void)
{
    resetConfigUS();
    const auto longFast = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;

    TEST_ASSERT_EQUAL_UINT32(
        0, RadioInterface::frequencySlotCount(loraProbe(meshtastic_Config_LoRaConfig_RegionCode_UNSET, longFast, 0)));
    TEST_ASSERT_EQUAL_UINT32(
        0, RadioInterface::frequencySlotCount(loraProbe((meshtastic_Config_LoRaConfig_RegionCode)255, longFast, 0)));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        1, RadioInterface::resolveFrequencySlot(loraProbe(meshtastic_Config_LoRaConfig_RegionCode_UNSET, longFast, 48), ""),
        "with no slots a pin cannot win, and UNSET resolves to slot 1");
}

/**
 * frequencySlotCount() must count a custom bandwidth wider than the region at the region default, because
 * checkOrClampConfigLora() clamps it to that before the radio tunes. Counting the raw 1625 kHz on EU_868 gave 0 slots,
 * so a target pinned to slot 1 there was skipped and an unpinned one was dropped at the TX gate.
 */
static void test_frequencySlotCount_overWideCustomBandwidth_countsRegionDefault(void)
{
    resetConfig();
    meshtastic_Config_LoRaConfig probe = config.lora;
    probe.use_preset = false;
    probe.bandwidth = 1600; // 1625 kHz, wider than EU_868's 250 kHz span

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, RadioInterface::frequencySlotCount(probe), "EU_868 holds one slot at its default");
}

/**
 * resolveFrequencySlot() must never return a slot past frequencySlotCount(). ITU2_125CM's override slot 37 does not
 * exist at a 1625 kHz custom bandwidth (3 slots), and returning it made the TX gate drop every unpinned target there.
 * Past the count it falls back to the channel-name hash.
 */
static void test_resolveFrequencySlot_overrideSlotPastCount_derives(void)
{
    resetConfig();
    meshtastic_Config_LoRaConfig probe = config.lora;
    probe.region = meshtastic_Config_LoRaConfig_RegionCode_ITU2_125CM;
    probe.use_preset = false;
    probe.bandwidth = 1600;
    probe.channel_num = 0;

    const uint32_t count = RadioInterface::frequencySlotCount(probe);
    const uint32_t slot = RadioInterface::resolveFrequencySlot(probe, "Home");
    TEST_ASSERT_EQUAL_UINT32(3, count);
    TEST_ASSERT_TRUE_MESSAGE(slot >= 1 && slot <= count, "the resolved slot must exist in the region");
}

/**
 * The switch must give back a custom bandwidth that applyModemConfig() clamped for a narrower target region. It
 * writes the clamp into config.lora.bandwidth, and without a restore the node kept the target's bandwidth after one
 * beacon, and the next save wrote it to flash.
 */
static void test_beaconSwitch_restoresClampedCustomBandwidth(void)
{
    resetConfigUS();
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
    config.lora.use_preset = false;
    config.lora.bandwidth = 500;

    ReentrantRadioInterface radio;
    radio.bandwidthOnReconfigure = 250; // EU_868's default, where 500 kHz does not fit
    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x7C000004;
    MeshBeaconModule::setTargetRadioSettings(&pkt, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_EU_868);
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, &pkt), "beacon switch should have applied");

    radio.bandwidthOnReconfigure = 0;
    MeshBeaconModule::clearTargetRadioSettings(&pkt);
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, nullptr), "restore should have applied");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(500, config.lora.bandwidth, "restore must undo the target region's bandwidth clamp");
}

/**
 * On a node with custom modem params (use_preset=false), a target that names a preset must go out on that preset, as
 * the proto's "Modem preset to use for this target" requires. The switch only set modem_preset, which
 * applyModemConfig() ignores without use_preset, so such beacons kept the node's custom SF/BW/CR and no node on the
 * target preset could decode them. A target that names no preset keeps the custom params, and use_preset is restored.
 */
static void test_broadcaster_customParamsNode_runsNamedTargetPreset(void)
{
    resetConfigUS();
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
    config.lora.use_preset = false;
    config.lora.bandwidth = 125;
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    moduleConfig.mesh_beacon.broadcast_targets_count = 2;
    moduleConfig.mesh_beacon.broadcast_targets[0].has_preset = true;
    moduleConfig.mesh_beacon.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    moduleConfig.mesh_beacon.broadcast_targets[1].region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(2, mockRouter->sentPackets.size());
    meshtastic_MeshPacket named = mockRouter->sentPackets[0];
    const MeshBeaconModule_TargetRadioSettings *s0 = MeshBeaconModule::getTargetRadioSettings(&named);
    const MeshBeaconModule_TargetRadioSettings *s1 = MeshBeaconModule::getTargetRadioSettings(&mockRouter->sentPackets[1]);
    TEST_ASSERT_NOT_NULL(s0);
    TEST_ASSERT_NOT_NULL(s1);
    TEST_ASSERT_TRUE_MESSAGE(s0->usePreset, "a named target preset must be run");
    TEST_ASSERT_FALSE_MESSAGE(s1->usePreset, "a target naming no preset keeps the custom params");

    ReentrantRadioInterface radio;
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, &named), "beacon switch should have applied");
    TEST_ASSERT_TRUE_MESSAGE(config.lora.use_preset, "the switch must run the target preset");
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, config.lora.modem_preset);

    MeshBeaconModule::clearTargetRadioSettings(&named);
    MeshBeaconModule::clearTargetRadioSettings(&mockRouter->sentPackets[1]);
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, nullptr), "restore should have applied");
    TEST_ASSERT_FALSE_MESSAGE(config.lora.use_preset, "restore must put the custom params back");
}

/**
 * A target that pins a slot must arm exactly that slot. NYMesh's MediumSlow slot 48 is the case the field
 * exists for: its hash would put a joiner on another frequency.
 */
static void test_broadcaster_pinnedTargetSlot_armsThatSlot(void)
{
    resetConfigUS();
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    auto &t = moduleConfig.mesh_beacon.broadcast_targets[0];
    t.has_preset = true;
    t.preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW;
    t.has_frequency_slot = true;
    t.frequency_slot = 48;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    const MeshBeaconModule_TargetRadioSettings *s = MeshBeaconModule::getTargetRadioSettings(&mockRouter->sentPackets[0]);
    TEST_ASSERT_NOT_NULL_MESSAGE(s, "a target on another preset must arm a radio switch");
    TEST_ASSERT_EQUAL_UINT16_MESSAGE(48, s->slot, "the pinned slot must be armed verbatim");
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW, s->preset);
    MeshBeaconModule::clearTargetRadioSettings(&mockRouter->sentPackets[0]);
}

/**
 * An unpinned target on another preset derives its slot from its own channel name on that preset, the way a
 * node running that channel would - never by reusing the home node's pinned channel_num.
 */
static void test_broadcaster_unpinnedTargetOnOtherPreset_derivesSlot(void)
{
    resetConfigUS();
    config.lora.channel_num = 7; // the home node's own pin, which must not leak into the target
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    moduleConfig.mesh_beacon.broadcast_targets[0].has_preset = true;
    moduleConfig.mesh_beacon.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    const uint32_t expected = RadioInterface::resolveFrequencySlot(
        loraProbe(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, 0), "Home");
    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    const MeshBeaconModule_TargetRadioSettings *s = MeshBeaconModule::getTargetRadioSettings(&mockRouter->sentPackets[0]);
    TEST_ASSERT_NOT_NULL(s);
    TEST_ASSERT_EQUAL_UINT16_MESSAGE(expected, s->slot, "unpinned slot must derive from the target channel's name");
    MeshBeaconModule::clearTargetRadioSettings(&mockRouter->sentPackets[0]);
}

/**
 * A blank-named channel on another preset goes out as that preset's default channel, so its wire hash must be
 * computed under the target preset's name - perhapsEncode() hashed it under the running one.
 */
static void test_broadcaster_blankChannelOnOtherPreset_carriesTargetPresetHash(void)
{
    resetConfigUS();
    static const uint8_t defaultPsk[1] = {0x01};
    installTestPrimaryChannel("", defaultPsk, sizeof(defaultPsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    moduleConfig.mesh_beacon.broadcast_targets[0].has_preset = true;
    moduleConfig.mesh_beacon.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    const char *mediumFast =
        DisplayFormatters::getModemPresetDisplayName(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, false, true);
    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    const MeshBeaconModule_TargetRadioSettings *s = MeshBeaconModule::getTargetRadioSettings(&mockRouter->sentPackets[0]);
    TEST_ASSERT_NOT_NULL(s);
    TEST_ASSERT_EQUAL_INT16_MESSAGE(channels.hashFor(0, mediumFast), s->channelHash,
                                    "wire hash must be the target preset's default channel hash");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(channels.getHash(0), s->channelHash, "the running preset's hash would reach nobody");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        RadioInterface::resolveFrequencySlot(
            loraProbe(meshtastic_Config_LoRaConfig_RegionCode_US, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, 0), ""),
        s->slot, "blank name must derive the target preset's default slot");
    MeshBeaconModule::clearTargetRadioSettings(&mockRouter->sentPackets[0]);
}

/**
 * A pin the target's region does not hold skips the target rather than beaconing somewhere else.
 * EU_868 has a single slot at 250 kHz.
 */
static void test_broadcaster_pinnedSlotOutsideRegion_skipsTarget(void)
{
    resetConfig();
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    moduleConfig.mesh_beacon.broadcast_targets[0].has_frequency_slot = true;
    moduleConfig.mesh_beacon.broadcast_targets[0].frequency_slot = 5;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, mockRouter->sentPackets.size(), "a slot the region lacks must skip the target");
}

/**
 * An unpinned target on the home radio but another channel stays on the home slot - secondary channels share
 * the primary's frequency - so it needs no radio switch, just the right channel index.
 */
static void test_broadcaster_secondaryChannelOnHomeRadio_needsNoSwitch(void)
{
    resetConfigUS();
    static const uint8_t otherPsk[16] = {0xBB, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                                         0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f};
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
    installTestSecondaryChannel(1, "Other", otherPsk, sizeof(otherPsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    moduleConfig.mesh_beacon.broadcast_targets[0].has_channel_index = true;
    moduleConfig.mesh_beacon.broadcast_targets[0].channel_index = 1;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_UINT8(1, mockRouter->sentPackets[0].channel);
    TEST_ASSERT_FALSE_MESSAGE(MeshBeaconModule::hasTargetRadioSettings(&mockRouter->sentPackets[0]),
                              "a secondary channel on the home radio must not switch the radio");
}

/**
 * offer_frequency_slot goes on the air only where a receiver could not derive it: a pin equal to the derived slot
 * costs nothing, a different one is sent.
 */
static void test_offer_slotSentOnlyWhenNotDerivable(void)
{
    resetConfigUS();
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    moduleConfig.mesh_beacon.broadcast_offer_region = meshtastic_Config_LoRaConfig_RegionCode_US;
    moduleConfig.mesh_beacon.has_broadcast_offer_frequency_slot = true;
    moduleConfig.mesh_beacon.broadcast_offer_frequency_slot = 20; // what US LongFast derives to anyway

    {
        MeshBeaconBroadcastModuleTestShim bcast;
        bcast.sendBeacon();
    }
    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    TEST_ASSERT_FALSE_MESSAGE(decodeSentBeacon(0).has_offer_frequency_slot, "a derivable slot must not be sent");

    moduleConfig.mesh_beacon.broadcast_offer_frequency_slot = 48;
    {
        MeshBeaconBroadcastModuleTestShim bcast;
        bcast.sendBeacon();
    }
    TEST_ASSERT_EQUAL_UINT32(2, mockRouter->sentPackets.size());
    const meshtastic_MeshBeacon b = decodeSentBeacon(1);
    TEST_ASSERT_TRUE_MESSAGE(b.has_offer_frequency_slot, "a pinned non-default slot must be sent");
    TEST_ASSERT_EQUAL_UINT32(48, b.offer_frequency_slot);
}

/**
 * An offer pinned to a slot its region lacks is withheld whole - joining the derived slot would put a receiver on
 * another mesh - while the text still goes out.
 */
static void test_offer_pinnedSlotOutsideRegion_withholdsOffer(void)
{
    resetConfig();
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
    moduleConfig.has_mesh_beacon = true;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "hello", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    moduleConfig.mesh_beacon.has_broadcast_offer_frequency_slot = true;
    moduleConfig.mesh_beacon.broadcast_offer_frequency_slot = 5; // EU_868 holds one slot

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_PortNum_TEXT_MESSAGE_APP, mockRouter->sentPackets[0].decoded.portnum,
                              "with the offer withheld only the text remains");
}

/** A received offer's slot is kept for the client, and a slot alone counts as offer content. */
static void test_listener_storesOfferFrequencySlot(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_LISTEN_ENABLED;

    MeshBeaconListenerModuleTestShim listener;
    MeshBeaconListenerModule::lastReceivedOffer = {};

    meshtastic_MeshBeacon b = meshtastic_MeshBeacon_init_zero;
    b.has_offer_frequency_slot = true;
    b.offer_frequency_slot = 48;

    meshtastic_MeshPacket mp = makeBeaconPacket(b);
    listener.handleReceivedProtobuf(mp, &b);

    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconListenerModule::lastReceivedOffer.valid, "a slot alone is offer content");
    TEST_ASSERT_TRUE(MeshBeaconListenerModule::lastReceivedOffer.has_frequency_slot);
    TEST_ASSERT_EQUAL_UINT32(48, MeshBeaconListenerModule::lastReceivedOffer.frequency_slot);
}

/**
 * FLAG_OFFER_OWN_SETTINGS on a radio running custom settings offers them, as Meshtastic Espana's "SFNarrow" mesh
 * runs: EU_868, 62.5 kHz, SF7, CR 4/5 on slot 4. A receiver cannot derive a slot for custom settings, so the slot
 * goes on the air even though nothing pinned it in the beacon config.
 */
static void test_ownSettingsOffer_customSettings_sendsModemAndSlot(void)
{
    resetConfig();
    config.lora.use_preset = false;
    config.lora.bandwidth = 62;
    config.lora.spread_factor = 7;
    config.lora.coding_rate = 5;
    config.lora.channel_num = 4;
    installTestPrimaryChannel("SFNarrow", kHomePsk, sizeof(kHomePsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags = MESH_BEACON_FLAG_OFFER_OWN_SETTINGS;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "hola", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    const meshtastic_MeshBeacon b = decodeSentBeacon(0);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_EU_868, b.offer_region);
    TEST_ASSERT_TRUE_MESSAGE(b.has_offer_custom_modem, "custom settings must be offered as a custom modem, never a preset");
    TEST_ASSERT_EQUAL_UINT32(62, b.offer_custom_modem.bandwidth);
    TEST_ASSERT_EQUAL_UINT32(7, b.offer_custom_modem.spread_factor);
    TEST_ASSERT_EQUAL_UINT32(5, b.offer_custom_modem.coding_rate);
    TEST_ASSERT_TRUE_MESSAGE(b.has_offer_frequency_slot, "a custom offer must always carry its frequency");
    TEST_ASSERT_EQUAL_UINT32(4, b.offer_frequency_slot);
}

/**
 * A radio off the slot grid offers its override frequency instead of a slot. MeshOregon's settings: US, 125 kHz,
 * SF8, CR 4/5 at 918.5 MHz, half a slot off the 125 kHz grid.
 */
static void test_ownSettingsOffer_overrideFrequency_sendsOverride(void)
{
    resetConfigUS();
    config.lora.use_preset = false;
    config.lora.bandwidth = 125;
    config.lora.spread_factor = 8;
    config.lora.coding_rate = 5;
    config.lora.override_frequency = 918.5f;
    installTestPrimaryChannel("MeshOregon", kHomePsk, sizeof(kHomePsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags = MESH_BEACON_FLAG_OFFER_OWN_SETTINGS;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "hello", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    const meshtastic_MeshBeacon b = decodeSentBeacon(0);
    TEST_ASSERT_TRUE(b.has_offer_custom_modem);
    TEST_ASSERT_FALSE(b.has_offer_preset);
    TEST_ASSERT_EQUAL_UINT32(125, b.offer_custom_modem.bandwidth);
    TEST_ASSERT_TRUE_MESSAGE(b.has_offer_override_frequency, "an override frequency must be offered as one, not as a slot");
    TEST_ASSERT_FLOAT_WITHIN(0.0005f, 918.5f, b.offer_override_frequency);
}

/**
 * A preset radio with an override frequency offers the preset plus the override, never a slot, and does not add
 * this radio's local crystal correction to the advertised frequency.
 */
static void test_ownSettingsOffer_presetWithOverride_sendsOverride(void)
{
    resetConfigUS();
    config.lora.override_frequency = 918.5f;
    config.lora.frequency_offset = 0.5f; // this radio's crystal, not the mesh's frequency
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags = MESH_BEACON_FLAG_OFFER_OWN_SETTINGS;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "hi", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    const meshtastic_MeshBeacon b = decodeSentBeacon(0);
    TEST_ASSERT_TRUE(b.has_offer_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, b.offer_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, b.offer_region);
    TEST_ASSERT_FALSE_MESSAGE(b.has_offer_frequency_slot, "an override frequency replaces the slot");
    TEST_ASSERT_TRUE(b.has_offer_override_frequency);
    TEST_ASSERT_FLOAT_WITHIN(0.0005f, 918.5f, b.offer_override_frequency);
}

/**
 * An override frequency whose channel would spill past the lower edge of the region's band is withheld too.
 */
static void test_ownSettingsOffer_overrideBelowBand_withholdsOffer(void)
{
    resetConfigUS();
    config.lora.use_preset = false;
    config.lora.bandwidth = 125;
    config.lora.spread_factor = 8;
    config.lora.coding_rate = 5;
    config.lora.override_frequency = 901.9f; // -62.5 kHz runs past US's 902.0 MHz edge
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags = MESH_BEACON_FLAG_OFFER_OWN_SETTINGS;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "hello", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_PortNum_TEXT_MESSAGE_APP, mockRouter->sentPackets[0].decoded.portnum,
                              "with the offer withheld only the text remains");
}

/**
 * An override frequency whose channel would spill past the region's band edge is not advertised: the offer is
 * withheld whole and only the text goes out, as for a pinned slot the region lacks.
 */
static void test_ownSettingsOffer_overrideOutOfBand_withholdsOffer(void)
{
    resetConfigUS();
    config.lora.use_preset = false;
    config.lora.bandwidth = 125;
    config.lora.spread_factor = 8;
    config.lora.coding_rate = 5;
    config.lora.override_frequency = 927.97f; // +62.5 kHz runs past US's 928.0 MHz edge
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags = MESH_BEACON_FLAG_OFFER_OWN_SETTINGS;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "hello", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_PortNum_TEXT_MESSAGE_APP, mockRouter->sentPackets[0].decoded.portnum,
                              "with the offer withheld only the text remains");
}

/**
 * On a preset radio the flag offers the running preset, and a slot only where a receiver would derive another one:
 * a blank primary on US LongFast derives slot 20 like every listener, while a pin to 48 must be sent.
 */
static void test_ownSettingsOffer_presetRadio_slotOnlyWhenPinned(void)
{
    resetConfigUS();
    installTestPrimaryChannel("", kHomePsk, sizeof(kHomePsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags = MESH_BEACON_FLAG_OFFER_OWN_SETTINGS;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "hi", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    {
        MeshBeaconBroadcastModuleTestShim bcast;
        bcast.sendBeacon();
    }
    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    meshtastic_MeshBeacon b = decodeSentBeacon(0);
    TEST_ASSERT_TRUE(b.has_offer_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, b.offer_preset);
    TEST_ASSERT_FALSE_MESSAGE(b.has_offer_frequency_slot, "a derivable slot must not be sent");

    config.lora.channel_num = 48;
    {
        MeshBeaconBroadcastModuleTestShim bcast;
        bcast.sendBeacon();
    }
    TEST_ASSERT_EQUAL_UINT32(2, mockRouter->sentPackets.size());
    b = decodeSentBeacon(1);
    TEST_ASSERT_TRUE_MESSAGE(b.has_offer_frequency_slot, "the radio's pinned slot must be sent");
    TEST_ASSERT_EQUAL_UINT32(48, b.offer_frequency_slot);
}

/**
 * With the flag set the combined payload is rebuilt each send, so a LoRa change that never touches the beacon
 * config still appears in the next beacon.
 */
static void test_ownSettingsOffer_rebuildsCacheWithoutConfigWrite(void)
{
    resetConfigUS();
    installTestPrimaryChannel("", kHomePsk, sizeof(kHomePsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags = MESH_BEACON_FLAG_OFFER_OWN_SETTINGS;
    strncpy(moduleConfig.mesh_beacon.broadcast_message, "hi", sizeof(moduleConfig.mesh_beacon.broadcast_message) - 1);

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();
    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    TEST_ASSERT_TRUE(decodeSentBeacon(0).has_offer_preset);

    // No beacon config write, and no invalidateCache(): the flag must force a rebuild from config.lora.
    config.lora.use_preset = false;
    config.lora.bandwidth = 125;
    config.lora.spread_factor = 8;
    config.lora.coding_rate = 5;

    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(2, mockRouter->sentPackets.size());
    const meshtastic_MeshBeacon b = decodeSentBeacon(1);
    TEST_ASSERT_TRUE_MESSAGE(b.has_offer_custom_modem, "a LoRa change with no beacon write must still be offered");
    TEST_ASSERT_EQUAL_UINT32(125, b.offer_custom_modem.bandwidth);
    TEST_ASSERT_EQUAL_UINT32(8, b.offer_custom_modem.spread_factor);
}

/**
 * While a beacon switch holds the radio on a target's preset, config.lora describes the target. The offer must
 * still describe the home radio, which is what homeLoraConfig() returns.
 */
static void test_ownSettingsOffer_whileSwitched_usesHomeSettings(void)
{
    resetConfig();
    config.lora.use_preset = false;
    config.lora.bandwidth = 62;
    config.lora.spread_factor = 7;
    config.lora.coding_rate = 5;
    config.lora.channel_num = 4;
    config.lora.override_frequency = 869.5f; // EU_868, inside the band with 62.5 kHz either side
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));

    ReentrantRadioInterface radio;
    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x5EED00A1;
    MeshBeaconModule::setTargetRadioSettings(&pkt, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, &pkt), "beacon switch should have applied");
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, config.lora.modem_preset);

    const meshtastic_Config_LoRaConfig home = MeshBeaconModule::homeLoraConfig();
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, home.modem_preset,
                              "the home config must read through the switch");
    TEST_ASSERT_FALSE(home.use_preset);
    TEST_ASSERT_EQUAL_UINT32(4, home.channel_num);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_EU_868, home.region);
    TEST_ASSERT_FLOAT_WITHIN(0.0005f, 869.5f, home.override_frequency);
    TEST_ASSERT_EQUAL_UINT32(62, home.bandwidth);
    TEST_ASSERT_EQUAL_UINT32(7, home.spread_factor);
    TEST_ASSERT_EQUAL_UINT32(5, home.coding_rate);

    meshtastic_MeshBeacon offer = meshtastic_MeshBeacon_init_zero;
    MeshBeaconModule::fillOwnSettingsOffer(offer);
    TEST_ASSERT_TRUE_MESSAGE(offer.has_offer_custom_modem, "the offer built during a switch must describe the home radio");
    TEST_ASSERT_EQUAL_UINT32(62, offer.offer_custom_modem.bandwidth);
    TEST_ASSERT_EQUAL_UINT32(7, offer.offer_custom_modem.spread_factor);
    TEST_ASSERT_EQUAL_UINT32(5, offer.offer_custom_modem.coding_rate);
    TEST_ASSERT_TRUE(offer.has_offer_override_frequency);
    TEST_ASSERT_FLOAT_WITHIN(0.0005f, 869.5f, offer.offer_override_frequency);

    MeshBeaconModule::clearTargetRadioSettings(&pkt);
    TEST_ASSERT_TRUE(MeshBeaconModule::reconfigureForBeaconTX(&radio, nullptr));
    TEST_ASSERT_FALSE(config.lora.use_preset);
    TEST_ASSERT_EQUAL_UINT32(4, config.lora.channel_num);
    TEST_ASSERT_FLOAT_WITHIN(0.0005f, 869.5f, config.lora.override_frequency);
    TEST_ASSERT_EQUAL_UINT32(62, config.lora.bandwidth);
}

/**
 * A home edit made while the beacon holds the radio survives the offer and the restore, matching the switch
 * restore's edit-aware rule.
 */
static void test_ownSettingsOffer_whileSwitched_keepsHomeEdit(void)
{
    resetConfig();
    config.lora.channel_num = 4; // the home pin
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));

    ReentrantRadioInterface radio;
    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x5EED00A2;
    MeshBeaconModule::setTargetRadioSettings(&pkt, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    TEST_ASSERT_TRUE(MeshBeaconModule::reconfigureForBeaconTX(&radio, &pkt));

    // An operator edit while the switch holds the radio: the live value no longer matches what it installed.
    config.lora.channel_num = 9;

    const meshtastic_Config_LoRaConfig home = MeshBeaconModule::homeLoraConfig();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(9, home.channel_num, "an edit made mid-switch must survive homeLoraConfig()");
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, home.modem_preset,
                              "an untouched field still reads home");

    MeshBeaconModule::clearTargetRadioSettings(&pkt);
    TEST_ASSERT_TRUE(MeshBeaconModule::reconfigureForBeaconTX(&radio, nullptr));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(9, config.lora.channel_num, "the restore must keep the edit too");
}

/**
 * A multi-target run switches twice before it restores. An operator edit made between the two switches must survive:
 * the second switch adopts it as home, so neither the restore nor homeLoraConfig() puts the pre-edit value back.
 */
static void test_beaconSwitch_secondSwitch_keepsHomeEdit(void)
{
    resetConfigUS();
    config.lora.channel_num = 4; // the home pin
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));

    ReentrantRadioInterface radio;
    meshtastic_MeshPacket first = meshtastic_MeshPacket_init_zero;
    first.id = 0x5EED00B1;
    meshtastic_MeshPacket second = meshtastic_MeshPacket_init_zero;
    second.id = 0x5EED00B2;
    MeshBeaconModule::setTargetRadioSettings(&first, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    MeshBeaconModule::setTargetRadioSettings(&second, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);

    TEST_ASSERT_TRUE(MeshBeaconModule::reconfigureForBeaconTX(&radio, &first));
    config.lora.channel_num = 9; // an operator edit while the first switch holds the radio
    TEST_ASSERT_TRUE(MeshBeaconModule::reconfigureForBeaconTX(&radio, &second));

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(9, MeshBeaconModule::homeLoraConfig().channel_num,
                                     "the edit must read as home during the second switch");

    MeshBeaconModule::clearTargetRadioSettings(&first);
    MeshBeaconModule::clearTargetRadioSettings(&second);
    TEST_ASSERT_TRUE(MeshBeaconModule::reconfigureForBeaconTX(&radio, nullptr));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(9, config.lora.channel_num, "the restore must keep the edit");
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, config.lora.modem_preset);
}

/**
 * A blank-named primary is named after the home preset, also while a beacon switch holds the radio on a target's
 * preset. Otherwise the offer's own slot is hashed from the target's name, and a slot the receiver would derive
 * anyway (US LongFast, slot 20) goes on the air as if it were pinned.
 */
static void test_ownSettingsOffer_whileSwitched_usesHomeName(void)
{
    resetConfigUS();
    installTestPrimaryChannel("", kHomePsk, sizeof(kHomePsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags = MESH_BEACON_FLAG_OFFER_OWN_SETTINGS;

    ReentrantRadioInterface radio;
    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x5EED00B3;
    MeshBeaconModule::setTargetRadioSettings(&pkt, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    TEST_ASSERT_TRUE(MeshBeaconModule::reconfigureForBeaconTX(&radio, &pkt));

    meshtastic_MeshBeacon b = meshtastic_MeshBeacon_init_zero;
    MeshBeaconModule::fillOffer(b, moduleConfig.mesh_beacon);
    TEST_ASSERT_TRUE(b.has_offer_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, b.offer_preset);
    TEST_ASSERT_FALSE_MESSAGE(b.has_offer_frequency_slot, "the home slot is derivable, so it must not be sent mid-switch");

    MeshBeaconModule::clearTargetRadioSettings(&pkt);
    TEST_ASSERT_TRUE(MeshBeaconModule::reconfigureForBeaconTX(&radio, nullptr));
}

/** A received custom offer is kept for the client: its modem and its override frequency. */
static void test_listener_storesCustomOffer(void)
{
    resetConfig();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.flags |= MESH_BEACON_FLAG_LISTEN_ENABLED;

    MeshBeaconListenerModuleTestShim listener;
    MeshBeaconListenerModule::lastReceivedOffer = {};

    meshtastic_MeshBeacon b = meshtastic_MeshBeacon_init_zero;
    b.has_offer_custom_modem = true;
    b.offer_custom_modem.bandwidth = 125;
    b.offer_custom_modem.spread_factor = 8;
    b.offer_custom_modem.coding_rate = 5;
    b.has_offer_override_frequency = true;
    b.offer_override_frequency = 918.5f;

    meshtastic_MeshPacket mp = makeBeaconPacket(b);
    listener.handleReceivedProtobuf(mp, &b);

    const auto &o = MeshBeaconListenerModule::lastReceivedOffer;
    TEST_ASSERT_TRUE_MESSAGE(o.valid, "a custom modem is offer content");
    TEST_ASSERT_FALSE(o.has_preset);
    TEST_ASSERT_TRUE(o.has_custom_modem);
    TEST_ASSERT_EQUAL_UINT32(125, o.custom_modem.bandwidth);
    TEST_ASSERT_EQUAL_UINT32(8, o.custom_modem.spread_factor);
    TEST_ASSERT_EQUAL_UINT32(5, o.custom_modem.coding_rate);
    TEST_ASSERT_FALSE(o.has_frequency_slot);
    TEST_ASSERT_TRUE(o.has_override_frequency);
    TEST_ASSERT_FLOAT_WITHIN(0.0005f, 918.5f, o.override_frequency);
}

/**
 * The clamps that keep a beacon config inside a PKC remote-admin response: undefined flag bits cleared, the interval
 * capped at 10 days, and the offered channel's id, channel_num and module_settings dropped. use_aead, name and PSK
 * are what a joiner needs, so they stay; uplink_enabled and downlink_enabled are left as the operator set them.
 */
static void test_adminValidation_clampsForAdminBudget(void)
{
    resetConfig();
    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.flags = 0xFFFFFFFF;
    bcfg.broadcast_interval_secs = 0xFFFFFFFF;
    bcfg.has_broadcast_offer_channel = true;
    strncpy(bcfg.broadcast_offer_channel.name, "Mesh", sizeof(bcfg.broadcast_offer_channel.name) - 1);
    bcfg.broadcast_offer_channel.psk.size = 1;
    bcfg.broadcast_offer_channel.psk.bytes[0] = 1;
    bcfg.broadcast_offer_channel.id = 0xFFFFFFFF;
    bcfg.broadcast_offer_channel.channel_num = 0xFFFFFFFF;
    bcfg.broadcast_offer_channel.has_module_settings = true;
    bcfg.broadcast_offer_channel.module_settings.position_precision = 32;
    bcfg.broadcast_offer_channel.module_settings.is_muted = true;
    bcfg.broadcast_offer_channel.use_aead = true;
    bcfg.broadcast_offer_channel.uplink_enabled = true;
    bcfg.broadcast_offer_channel.downlink_enabled = true;

    MeshBeaconModule::sanitizeConfig(bcfg);

    TEST_ASSERT_EQUAL_UINT32(MESH_BEACON_FLAG_LISTEN_ENABLED | MESH_BEACON_FLAG_BROADCAST_ENABLED |
                                 MESH_BEACON_FLAG_LEGACY_SPLIT | MESH_BEACON_FLAG_OFFER_OWN_SETTINGS,
                             bcfg.flags);
    TEST_ASSERT_EQUAL_UINT32(default_mesh_beacon_max_broadcast_interval_secs, bcfg.broadcast_interval_secs);
    TEST_ASSERT_EQUAL_UINT32(0, bcfg.broadcast_offer_channel.id);
    TEST_ASSERT_EQUAL_UINT32(0, bcfg.broadcast_offer_channel.channel_num);
    TEST_ASSERT_FALSE(bcfg.broadcast_offer_channel.has_module_settings);
    TEST_ASSERT_TRUE_MESSAGE(bcfg.broadcast_offer_channel.use_aead, "joiners need use_aead");
    TEST_ASSERT_TRUE_MESSAGE(bcfg.broadcast_offer_channel.uplink_enabled, "uplink_enabled is kept");
    TEST_ASSERT_TRUE_MESSAGE(bcfg.broadcast_offer_channel.downlink_enabled, "downlink_enabled is kept");
    TEST_ASSERT_EQUAL_STRING("Mesh", bcfg.broadcast_offer_channel.name);
    TEST_ASSERT_EQUAL_UINT32(1, bcfg.broadcast_offer_channel.psk.size);
}

/**
 * Admin clears a slot that can never be valid: 0, or one past an explicit region and preset. A pin against the
 * running region is kept, because the region it lands in can change before send time.
 */
static void test_adminValidation_frequencySlots(void)
{
    resetConfig();
    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_targets_count = 3;
    bcfg.broadcast_targets[0].has_frequency_slot = true; // 0 is forbidden
    bcfg.broadcast_targets[0].frequency_slot = 0;
    bcfg.broadcast_targets[1].has_frequency_slot = true; // EU_868 LongFast holds one slot
    bcfg.broadcast_targets[1].frequency_slot = 5;
    bcfg.broadcast_targets[1].region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    bcfg.broadcast_targets[1].has_preset = true;
    bcfg.broadcast_targets[1].preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    bcfg.broadcast_targets[2].has_frequency_slot = true; // running region: decided at send
    bcfg.broadcast_targets[2].frequency_slot = 5;
    bcfg.has_broadcast_offer_frequency_slot = true;
    bcfg.broadcast_offer_frequency_slot = 48;
    bcfg.broadcast_offer_region = meshtastic_Config_LoRaConfig_RegionCode_US;
    bcfg.has_broadcast_offer_preset = true;
    bcfg.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW;

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    const auto &stored = moduleConfig.mesh_beacon;
    TEST_ASSERT_FALSE_MESSAGE(stored.broadcast_targets[0].has_frequency_slot, "slot 0 must be cleared");
    TEST_ASSERT_FALSE_MESSAGE(stored.broadcast_targets[1].has_frequency_slot, "a slot past an explicit region must be cleared");
    TEST_ASSERT_TRUE_MESSAGE(stored.broadcast_targets[2].has_frequency_slot, "a pin on the running region must be kept");
    TEST_ASSERT_TRUE_MESSAGE(stored.has_broadcast_offer_frequency_slot, "a valid offer slot must be kept");
    TEST_ASSERT_EQUAL_UINT32(48, stored.broadcast_offer_frequency_slot);
}

/** The TX hook writes the target's wire hash into the header channel byte before encodeRadioBuffer() reads it. */
static void test_txHook_rewritesChannelHashForTarget(void)
{
    resetConfig();
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));

    MeshBeaconTxHook hook;
    ReentrantRadioInterface radio;
    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x7A000010;
    pkt.channel = 0x11; // what perhapsEncode() stamped
    MeshBeaconModule::setTargetRadioSettings(&pkt, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET, 0x42);

    RadioTxHooks::beforeTransmit(&radio, &pkt);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0x42, pkt.channel, "header must carry the target's channel hash");

    MeshBeaconModule::clearTargetRadioSettings(&pkt);
    RadioTxHooks::packetReleased(&radio, &pkt);
}

/** A beacon still queued a whole broadcast interval after it was armed is dropped, not sent on a stale config. */
static void test_txHook_staleBeacon_isDrop(void)
{
    resetConfig();
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
    Time::setTestMillis(1000);

    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x7A000011;
    MeshBeaconModule::setTargetRadioSettings(&pkt, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    TEST_ASSERT_FALSE_MESSAGE(MeshBeaconModule::beaconTxConfigInvalid(&pkt), "a fresh beacon is valid");

    Time::advanceTestMillis(default_mesh_beacon_min_broadcast_interval_secs * 1000 + 1);
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::beaconTxConfigInvalid(&pkt), "a beacon queued past its interval must drop");

    MeshBeaconModule::clearTargetRadioSettings(&pkt);
    Time::useRealClock();
}

/**
 * A beacon that lost its entry to a full table must be dropped at the radio: without the entry it would key up on
 * the home config with its target channel's key.
 */
static void test_txHook_evictedBeacon_isDrop(void)
{
    resetConfig();
    meshtastic_MeshPacket pkts[16];
    for (uint32_t i = 0; i < 16; i++) {
        pkts[i] = meshtastic_MeshPacket_init_zero;
        pkts[i].id = 0x7B000000 + i;
        MeshBeaconModule::setTargetRadioSettings(&pkts[i], meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, 0);
    }
    // The table is full long before the last insert, which evicts the previous one from the same slot.
    TEST_ASSERT_TRUE(MeshBeaconModule::hasTargetRadioSettings(&pkts[15]));
    TEST_ASSERT_FALSE(MeshBeaconModule::hasTargetRadioSettings(&pkts[14]));
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::beaconTxConfigInvalid(&pkts[14]), "an evicted beacon must be dropped");

    for (auto &p : pkts)
        MeshBeaconModule::clearTargetRadioSettings(&p);
    TEST_ASSERT_FALSE_MESSAGE(MeshBeaconModule::beaconTxConfigInvalid(&pkts[14]), "a released id is forgotten");
}

/** A beacon send() did not queue frees its entry, whichever way send() refused it. */
static void test_broadcaster_unqueuedSend_releasesTarget(void)
{
    const ErrorCode results[] = {ERRNO_SHOULD_RELEASE, ERRNO_NO_INTERFACES};
    for (const ErrorCode result : results) {
        resetConfig();
        installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
        moduleConfig.has_mesh_beacon = true;
        moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
        moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
        moduleConfig.mesh_beacon.broadcast_targets_count = 1;
        moduleConfig.mesh_beacon.broadcast_targets[0].has_preset = true;
        moduleConfig.mesh_beacon.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
        mockRouter->sentPackets.clear();
        mockRouter->nextResult = result;

        MeshBeaconBroadcastModuleTestShim bcast;
        bcast.sendBeacon();

        TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
        TEST_ASSERT_FALSE_MESSAGE(MeshBeaconModule::hasTargetRadioSettings(&mockRouter->sentPackets[0]),
                                  "an unqueued beacon must not hold a target entry");
    }
    mockRouter->nextResult = ERRNO_OK;
}

// ===========================================================================
// Group 10: Review fixes - TX gate, EU siblings, switch/restore fields, UTF-8 cap
// ===========================================================================

/**
 * The TX gate must judge a target by its own slot, never the home node's. A US node pinned to LongFast slot 60
 * beaconing to LongTurbo (52 slots) used to have every beacon dropped, because validateConfigLora() checked the
 * home channel_num against the target preset's slot count and recorded a critical error each time.
 */
static void test_txHook_homeSlotPastTargetRange_isNotDropped(void)
{
    resetConfigUS();
    config.lora.channel_num = 60;
    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x7C000001;
    MeshBeaconModule::setTargetRadioSettings(&pkt, meshtastic_Config_LoRaConfig_ModemPreset_LONG_TURBO, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_US);

    TEST_ASSERT_FALSE_MESSAGE(MeshBeaconModule::beaconTxConfigInvalid(&pkt), "the home slot must not gate a target's TX");
    MeshBeaconModule::clearTargetRadioSettings(&pkt);
}

/**
 * A preset owned by an EU sibling region must arm that sibling, as selecting the preset on the node itself would.
 * Armed on EU_868 instead, the gate dropped it, or the switch installed it where applyModemConfig() falls back to
 * the region default and sends the NarrowSlow hash and key on home LongFast.
 */
static void test_broadcaster_euSiblingPreset_armsSiblingRegion(void)
{
    resetConfig();
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.has_broadcast_offer_preset = true;
    moduleConfig.mesh_beacon.broadcast_offer_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    moduleConfig.mesh_beacon.broadcast_targets[0].has_preset = true;
    moduleConfig.mesh_beacon.broadcast_targets[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_NARROW_SLOW;

    MeshBeaconBroadcastModuleTestShim bcast;
    bcast.sendBeacon();

    TEST_ASSERT_EQUAL_UINT32(1, mockRouter->sentPackets.size());
    const MeshBeaconModule_TargetRadioSettings *s = MeshBeaconModule::getTargetRadioSettings(&mockRouter->sentPackets[0]);
    TEST_ASSERT_NOT_NULL(s);
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_RegionCode_EU_N_868, s->region,
                                  "NarrowSlow must run in its sibling region");
    TEST_ASSERT_FALSE_MESSAGE(MeshBeaconModule::beaconTxConfigInvalid(&mockRouter->sentPackets[0]),
                              "a sibling's preset must pass the TX gate");
    MeshBeaconModule::clearTargetRadioSettings(&mockRouter->sentPackets[0]);
}

/**
 * The switch must tune by slot and give back everything applyModemConfig() changed. A home override_frequency
 * left in place put every targeted beacon on the home frequency, and the target region's clamped tx_power was
 * never restored, so the node kept the lower limit and the next save wrote it to flash.
 */
static void test_beaconSwitch_tunesBySlot_restoresOverrideAndTxPower(void)
{
    resetConfigUS();
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));
    config.lora.override_frequency = 915.0f;
    config.lora.tx_power = 30;

    ReentrantRadioInterface radio;
    radio.txPowerOnReconfigure = 27; // EU_868's limit
    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x7C000002;
    MeshBeaconModule::setTargetRadioSettings(&pkt, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_EU_868);

    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, &pkt), "beacon switch should have applied");
    TEST_ASSERT_EQUAL_FLOAT_MESSAGE(0.0f, config.lora.override_frequency, "the switch must tune by slot");

    radio.txPowerOnReconfigure = 0;
    MeshBeaconModule::clearTargetRadioSettings(&pkt);
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, nullptr), "restore should have applied");
    TEST_ASSERT_EQUAL_FLOAT_MESSAGE(915.0f, config.lora.override_frequency, "restore must put the override back");
    TEST_ASSERT_EQUAL_INT8_MESSAGE(30, config.lora.tx_power, "restore must undo the target region's power clamp");
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_LoRaConfig_RegionCode_US, config.lora.region);
}

/**
 * A LoRa edit (admin, menu or wasm) that lands while a beacon holds the radio must survive the restore. Writing
 * the snapshot back unconditionally silently reverted it.
 */
static void test_beaconRestore_keepsEditMadeMidSwitch(void)
{
    resetConfig();
    installTestPrimaryChannel("Home", kHomePsk, sizeof(kHomePsk));

    ReentrantRadioInterface radio;
    meshtastic_MeshPacket pkt = meshtastic_MeshPacket_init_zero;
    pkt.id = 0x7C000003;
    MeshBeaconModule::setTargetRadioSettings(&pkt, meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW, 0, false,
                                             meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, &pkt), "beacon switch should have applied");

    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW; // the edit
    MeshBeaconModule::clearTargetRadioSettings(&pkt);
    TEST_ASSERT_TRUE_MESSAGE(MeshBeaconModule::reconfigureForBeaconTX(&radio, nullptr), "restore should have applied");
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW, config.lora.modem_preset,
                                  "an edit made mid-switch must not be reverted");
}

/**
 * The broadcast_message cap must not leave half a multi-byte character at the cut, which receivers render as
 * garbage or reject. 'a' plus 30 two-byte characters fills all 61 bytes, so the terminator lands on a trail byte.
 */
static void test_adminValidation_messageCutMidCharacter_isRepaired(void)
{
    resetConfig();

    meshtastic_ModuleConfig_MeshBeaconConfig bcfg = meshtastic_ModuleConfig_MeshBeaconConfig_init_zero;
    bcfg.broadcast_message[0] = 'a';
    for (size_t i = 1; i + 1 < sizeof(bcfg.broadcast_message); i += 2) {
        bcfg.broadcast_message[i] = (char)0xC3; // U+00E9
        bcfg.broadcast_message[i + 1] = (char)0xA9;
    }

    testAdmin->handleSetModuleConfig(makeBeaconModuleConfig(bcfg));

    const char *msg = moduleConfig.mesh_beacon.broadcast_message;
    const size_t len = strlen(msg);
    TEST_ASSERT_TRUE_MESSAGE(len > 0, "the message must survive");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0xC0, (uint8_t)msg[len - 1] & 0xC0, "the message must not end on a lead byte");
}

} // namespace

// ===========================================================================
// Unity lifecycle
// ===========================================================================

void setUp(void)
{
    testAirTime = new AirTime();
    airTime = testAirTime;

    mockSvc = new MockMeshService();
    service = mockSvc;

    mockRouter = new MockRouter();
    router = mockRouter;

    testAdmin = new AdminModuleTestShim();
}

void tearDown(void)
{
    meshBeaconBroadcastModule = nullptr;

    delete transmitHistory;
    transmitHistory = nullptr;
    Time::useRealClock();

    delete testAdmin;
    testAdmin = nullptr;

    // Drain any packets the listener delivered via sendToPhone() (toPhoneQueue takes ownership and
    // nothing else dequeues them in tests) so they are returned to packetPool - otherwise they leak
    // and LeakSanitizer aborts the process at exit.
    if (mockSvc) {
        meshtastic_MeshPacket *p;
        while ((p = mockSvc->getForPhone()) != nullptr)
            mockSvc->releaseToPool(p);
    }

    service = nullptr;
    delete mockSvc;
    mockSvc = nullptr;

    router = nullptr;
    delete mockRouter;
    mockRouter = nullptr;

    airTime = nullptr;
    delete testAirTime;
    testAirTime = nullptr;
}

BEACON_TEST_ENTRY void setup()
{
    delay(10);
    initializeTestEnvironment();
    UNITY_BEGIN();

    printf("\n=== AdminModule config validation ===\n");

    RUN_TEST(test_adminValidation_turboPresetOnEU868_isCleared);
    RUN_TEST(test_adminValidation_longTurboPresetOnEU868_isCleared);
    RUN_TEST(test_adminValidation_turboPresetOnUS_isAccepted);
    RUN_TEST(test_adminValidation_mediumTurboPresetOnEU868_isCleared);
    RUN_TEST(test_adminValidation_mediumTurboPresetOnUS_isAccepted);
    RUN_TEST(test_adminValidation_unknownOfferRegion_isCleared);
    RUN_TEST(test_adminValidation_validOfferRegion_isPreserved);
    RUN_TEST(test_adminValidation_targetUnknownRegion_isCleared);
    RUN_TEST(test_adminValidation_targetInvalidPresetForRegion_isCleared);
    RUN_TEST(test_adminValidation_targetValidPresetForRegion_isPreserved);
    RUN_TEST(test_adminValidation_targetChannelIndexOutOfRange_isKeptAndSkipped);
    RUN_TEST(test_adminValidation_targetChannelIndexInRange_isPreserved);
    RUN_TEST(test_adminValidation_messageTooLong_isTruncatedToField);
    RUN_TEST(test_adminValidation_intervalTooLow_isClamped);
    RUN_TEST(test_adminValidation_intervalTooHigh_isCapped);
    RUN_TEST(test_adminValidation_intervalZero_isNotClamped);
    RUN_TEST(test_adminValidation_longFastOfferPreset_isPreserved);
    RUN_TEST(test_adminValidation_validSave_invalidatesCache);

    printf("\n=== Broadcaster payload cache ===\n");

    RUN_TEST(test_broadcaster_rebuildCache_producesNonEmptyPayload);
    RUN_TEST(test_broadcaster_rebuildCache_idempotent);
    RUN_TEST(test_broadcaster_rebuildCache_payloadDecodesCorrectly);
    RUN_TEST(test_broadcaster_rebuildCache_offerFieldsEncoded);
    RUN_TEST(test_broadcaster_invalidateCache_setsDirtyFlag);

    printf("\n=== Broadcaster sendBeacon ===\n");

    RUN_TEST(test_broadcaster_sendBeacon_fromIsLocalNodeWhenUnset);
    RUN_TEST(test_broadcaster_sendBeacon_addressedToBroadcast);
    RUN_TEST(test_broadcaster_sendBeacon_usesBeaconPortnum);
    RUN_TEST(test_broadcaster_sendBeacon_fallsBackToTextMessagePortnum);
    RUN_TEST(test_broadcaster_sendBeacon_payloadDecodesCorrectly);
    RUN_TEST(test_broadcaster_sendBeacon_offerOnly_isSent);
    RUN_TEST(test_broadcaster_runOnce_sendsWhenEnabled);
    RUN_TEST(test_broadcaster_runOnce_silentWhenDisabled);
    RUN_TEST(test_broadcaster_runOnce_withinInterval_waitsRemainder);
    RUN_TEST(test_broadcaster_runOnce_airtimeHeld_backsOffThenSends);
    RUN_TEST(test_broadcaster_setModuleConfig_reschedulesSoon);
    RUN_TEST(test_broadcaster_rescheduleDuringRun_isKept);

    printf("\n=== Listener offer caching ===\n");

    RUN_TEST(test_listener_receiveWithOffer_cachesOffer);
    RUN_TEST(test_listener_receiveWithChannelOffer_setsHasChannel);
    RUN_TEST(test_listener_emptyMessageWithoutOffer_isDropped);
    RUN_TEST(test_listener_offerOnly_isCached);
    RUN_TEST(test_listener_nullBeacon_isDropped);
    RUN_TEST(test_listener_receiveWithNoOffer_cacheStaysInvalid);
    RUN_TEST(test_listener_textMessage_notUnwrapped);
    RUN_TEST(test_listener_wantPacket_falseWhenDisabled);
    RUN_TEST(test_listener_wantPacket_trueWhenEnabled);

    printf("\n=== Legacy split messages ===\n");

    RUN_TEST(test_broadcaster_legacySplit_firstPacketIsBeaconApp);
    RUN_TEST(test_broadcaster_legacySplit_firstPacketHasNoMessageText);
    RUN_TEST(test_broadcaster_legacySplit_secondPacketIsTextMessage);

    printf("\n=== Beacon-channel PSK swap ===\n");

    RUN_TEST(test_broadcaster_noChannelOverride_doesNotSwapPrimary);
    RUN_TEST(test_broadcaster_targetChannelIndex_usesTableSlot);
    RUN_TEST(test_broadcaster_targetChannelIndex_blankSlotSkipsTarget);
    RUN_TEST(test_broadcaster_duplicateTargets_dedupedToOnePacket);
    RUN_TEST(test_broadcaster_distinctTargets_bothSent);

    printf("\n=== Radio switch/restore re-entrancy ===\n");

    RUN_TEST(test_beaconRestore_isNotReenteredByCompleteSending);
    RUN_TEST(test_beaconSwitch_isNotUndoneByCompleteSending);
    RUN_TEST(test_beaconRestore_withoutSwitch_isNoOp);
    RUN_TEST(test_beaconRestore_deferredUntilPacketCompletes);

    printf("\n=== MeshBeaconTxHook ===\n");

    RUN_TEST(test_txHook_normalPacket_isSend);
    RUN_TEST(test_txHook_beaconPacket_isDefer);
    RUN_TEST(test_txHook_invalidTarget_isDrop);
    RUN_TEST(test_txHook_unregistered_isNoOp);
    RUN_TEST(test_txHook_untaggedPacketAheadOfQueuedBeacon_restoresHome);
    RUN_TEST(test_txHook_rewritesChannelHashForTarget);
    RUN_TEST(test_txHook_staleBeacon_isDrop);
    RUN_TEST(test_txHook_evictedBeacon_isDrop);

    printf("\n=== Frequency slots ===\n");

    RUN_TEST(test_resolveFrequencySlot_pinWinsElseDerives);
    RUN_TEST(test_frequencySlotCount_unsetRegionHoldsNone);
    RUN_TEST(test_frequencySlotCount_overWideCustomBandwidth_countsRegionDefault);
    RUN_TEST(test_resolveFrequencySlot_overrideSlotPastCount_derives);
    RUN_TEST(test_beaconSwitch_restoresClampedCustomBandwidth);
    RUN_TEST(test_broadcaster_customParamsNode_runsNamedTargetPreset);
    RUN_TEST(test_broadcaster_pinnedTargetSlot_armsThatSlot);
    RUN_TEST(test_broadcaster_unpinnedTargetOnOtherPreset_derivesSlot);
    RUN_TEST(test_broadcaster_blankChannelOnOtherPreset_carriesTargetPresetHash);
    RUN_TEST(test_broadcaster_pinnedSlotOutsideRegion_skipsTarget);
    RUN_TEST(test_broadcaster_secondaryChannelOnHomeRadio_needsNoSwitch);
    RUN_TEST(test_offer_slotSentOnlyWhenNotDerivable);
    RUN_TEST(test_offer_pinnedSlotOutsideRegion_withholdsOffer);
    RUN_TEST(test_listener_storesOfferFrequencySlot);
    RUN_TEST(test_ownSettingsOffer_customSettings_sendsModemAndSlot);
    RUN_TEST(test_ownSettingsOffer_overrideFrequency_sendsOverride);
    RUN_TEST(test_ownSettingsOffer_presetWithOverride_sendsOverride);
    RUN_TEST(test_ownSettingsOffer_overrideOutOfBand_withholdsOffer);
    RUN_TEST(test_ownSettingsOffer_overrideBelowBand_withholdsOffer);
    RUN_TEST(test_ownSettingsOffer_presetRadio_slotOnlyWhenPinned);
    RUN_TEST(test_ownSettingsOffer_rebuildsCacheWithoutConfigWrite);
    RUN_TEST(test_ownSettingsOffer_whileSwitched_usesHomeSettings);
    RUN_TEST(test_ownSettingsOffer_whileSwitched_keepsHomeEdit);
    RUN_TEST(test_beaconSwitch_secondSwitch_keepsHomeEdit);
    RUN_TEST(test_ownSettingsOffer_whileSwitched_usesHomeName);
    RUN_TEST(test_listener_storesCustomOffer);
    RUN_TEST(test_adminValidation_clampsForAdminBudget);
    RUN_TEST(test_adminValidation_frequencySlots);
    RUN_TEST(test_broadcaster_unqueuedSend_releasesTarget);

    printf("\n=== Review fixes ===\n");

    RUN_TEST(test_txHook_homeSlotPastTargetRange_isNotDropped);
    RUN_TEST(test_broadcaster_euSiblingPreset_armsSiblingRegion);
    RUN_TEST(test_beaconSwitch_tunesBySlot_restoresOverrideAndTxPower);
    RUN_TEST(test_beaconRestore_keepsEditMadeMidSwitch);
    RUN_TEST(test_adminValidation_messageCutMidCharacter_isRepaired);

    exit(UNITY_END());
}

BEACON_TEST_ENTRY void loop() {}

#else // MESHTASTIC_EXCLUDE_BEACON

void setUp(void) {}
void tearDown(void) {}

BEACON_TEST_ENTRY void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    exit(UNITY_END());
}

BEACON_TEST_ENTRY void loop() {}

#endif
