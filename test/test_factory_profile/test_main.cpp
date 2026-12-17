// Factory profile slot: header checks, bounded decode, value validation and merge semantics.
//
// What is under test: factoryProfileDecode(), factoryProfileValidate(), factoryProfileApplyChannels(),
// factoryProfileApplyOwner(), factoryProfileHasSplash() and factoryProfileSplash() in
// src/mesh/FactoryProfile.cpp, the empty slot compiled into the image (factoryProfileEmbeddedSlot()),
// and the boot-splash view the screens draw from (graphics::bootSplashFromProfile() and
// graphics::getBootSplash() in src/graphics/BootSplash.h).
//
// Why: a flasher writes this slot into a stock image, and the firmware applies it on first boot and
// on every factory reset. The bytes come from outside the build, so every one of them is untrusted.
// A profile must be all-or-nothing: if the header, CRC, decode, version or any value check fails,
// the firmware keeps its own defaults. Applied profiles are a merge onto the firmware defaults, so
// a field the writer left out must keep its default, and a field written explicitly as zero/false
// must override a non-zero default.
//
// Regressions guarded:
// - an empty stock slot being treated as a profile (every device would log or apply garbage)
// - a corrupt, truncated or oversized payload being applied instead of rejected
// - a payload from a newer format being half-applied by older firmware
// - a shared private/public key or a malformed admin key reaching config.security, which would give
//   every flashed device the same identity or lock it with an unusable key
// - ROUTER / ROUTER_LATE / LOST_AND_FOUND being handed out by a shared image (userPrefs forbids it too)
// - a NodeInfo interval under the mesh-wide floor
// - an unknown region or modem preset, a frequency slot past the region's band, or hop_limit > 7
// - a channel with a PSK length the crypto layer cannot use
// - a fixed position off the globe
// - a splash image whose byte count does not match its dimensions (the renderer would read past it)
// - a splash with neither text nor image replacing the stock boot logo with a blank screen, a
//   text-only splash handed to the renderer as an image, or a stock image showing a branded screen
// - the merge wiping defaults the profile never mentioned, or being unable to set a field to false

#include "MeshTypes.h" // Include BEFORE TestUtil.h
#include "TestUtil.h"
#include "graphics/BootSplash.h"
#include "mesh/Default.h"
#include "mesh/FactoryProfile.h"
#include <ErriezCRC32.h>
#include <pb_encode.h>
#include <string.h>
#include <unity.h>

namespace
{

uint8_t slot[FACTORY_PROFILE_SLOT_SIZE];
char err[128];

void putLe16(uint8_t *p, uint16_t v)
{
    p[0] = v & 0xff;
    p[1] = v >> 8;
}

void putLe32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (v >> (8 * i)) & 0xff;
}

// Header in front of `len` payload bytes already at slot + FACTORY_PROFILE_HEADER_SIZE.
void writeHeader(uint32_t len)
{
    memcpy(slot, "MeshFactoryProf", 16);
    putLe16(slot + 16, FACTORY_PROFILE_HEADER_VERSION);
    putLe16(slot + 18, FACTORY_PROFILE_HEADER_SIZE);
    putLe32(slot + 20, len);
    putLe32(slot + 24, crc32Buffer(slot + FACTORY_PROFILE_HEADER_SIZE, len));
    putLe32(slot + 28, 0);
}

// Encode `p`, append `extra` raw payload bytes (for hand-built wire data), and frame it.
size_t buildSlot(const meshtastic_FactoryProfile &p, const uint8_t *extra = nullptr, size_t extraLen = 0)
{
    memset(slot, 0, sizeof(slot));
    pb_ostream_t os = pb_ostream_from_buffer(slot + FACTORY_PROFILE_HEADER_SIZE, FACTORY_PROFILE_PAYLOAD_MAX);
    TEST_ASSERT_TRUE(pb_encode(&os, &meshtastic_FactoryProfile_msg, &p));
    size_t len = os.bytes_written;
    if (extra) {
        memcpy(slot + FACTORY_PROFILE_HEADER_SIZE + len, extra, extraLen);
        len += extraLen;
    }
    writeHeader(len);
    return len;
}

meshtastic_FactoryProfile baseProfile()
{
    meshtastic_FactoryProfile p = meshtastic_FactoryProfile_init_zero;
    p.version = FACTORY_PROFILE_FORMAT_VERSION;
    strcpy(p.name, "Test Mesh");
    return p;
}

FactoryProfileStatus decode(meshtastic_FactoryProfile &out)
{
    out = meshtastic_FactoryProfile_init_zero;
    err[0] = '\0';
    return factoryProfileDecode(slot, sizeof(slot), out, false, err, sizeof(err));
}

FactoryProfileStatus decodeFresh()
{
    static meshtastic_FactoryProfile out;
    return decode(out);
}

meshtastic_FactoryProfile withUsLora()
{
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_lora = true;
    p.config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    p.config.lora.use_preset = true;
    p.config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    p.config.lora.hop_limit = 3;
    return p;
}

void assertStatus(FactoryProfileStatus expected, FactoryProfileStatus actual)
{
    TEST_ASSERT_EQUAL_STRING_MESSAGE(factoryProfileStatusName(expected), factoryProfileStatusName(actual), err);
}

} // namespace

// ---- slot framing ----

void test_embedded_slot_is_empty_and_well_formed()
{
    // A stock image must parse as EMPTY, not as a header error: flashers rely on finding a valid header.
    meshtastic_FactoryProfile out = meshtastic_FactoryProfile_init_zero;
    assertStatus(FactoryProfileStatus::EMPTY,
                 factoryProfileDecode(factoryProfileEmbeddedSlot(), FACTORY_PROFILE_SLOT_SIZE, out, false, err, sizeof(err)));
}

void test_valid_profile_round_trips()
{
    auto p = withUsLora();
    strcpy(p.long_name, "Event Node");
    strcpy(p.short_name, "EVT");
    buildSlot(p);

    meshtastic_FactoryProfile out;
    assertStatus(FactoryProfileStatus::OK, decode(out));
    TEST_ASSERT_EQUAL_STRING("Test Mesh", out.name);
    TEST_ASSERT_EQUAL_STRING("Event Node", out.long_name);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, out.config.lora.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, out.config.lora.modem_preset);
}

void test_bad_magic_rejected()
{
    buildSlot(baseProfile());
    slot[0] ^= 0x01;
    assertStatus(FactoryProfileStatus::BAD_HEADER, decodeFresh());
}

void test_unknown_header_version_rejected()
{
    buildSlot(baseProfile());
    putLe16(slot + 16, FACTORY_PROFILE_HEADER_VERSION + 1);
    assertStatus(FactoryProfileStatus::BAD_HEADER, decodeFresh());
}

void test_slot_shorter_than_header_rejected()
{
    meshtastic_FactoryProfile out = meshtastic_FactoryProfile_init_zero;
    assertStatus(FactoryProfileStatus::BAD_HEADER,
                 factoryProfileDecode(slot, FACTORY_PROFILE_HEADER_SIZE - 1, out, false, err, sizeof(err)));
}

void test_length_past_slot_rejected()
{
    buildSlot(baseProfile());
    putLe32(slot + 20, FACTORY_PROFILE_PAYLOAD_MAX + 1);
    assertStatus(FactoryProfileStatus::BAD_LENGTH, decodeFresh());
}

void test_length_exactly_filling_slot_is_not_a_length_error()
{
    // Boundary: payload_length == FACTORY_PROFILE_PAYLOAD_MAX is in range, so the next check (CRC) decides.
    buildSlot(baseProfile());
    putLe32(slot + 20, FACTORY_PROFILE_PAYLOAD_MAX);
    assertStatus(FactoryProfileStatus::BAD_CRC, decodeFresh());
}

void test_length_beyond_caller_buffer_rejected()
{
    // The caller's buffer can be shorter than a full slot; the length must be checked against it.
    size_t len = buildSlot(baseProfile());
    meshtastic_FactoryProfile out = meshtastic_FactoryProfile_init_zero;
    assertStatus(FactoryProfileStatus::BAD_LENGTH,
                 factoryProfileDecode(slot, FACTORY_PROFILE_HEADER_SIZE + len - 1, out, false, err, sizeof(err)));
}

void test_corrupt_payload_fails_crc()
{
    size_t len = buildSlot(withUsLora());
    slot[FACTORY_PROFILE_HEADER_SIZE + len - 1] ^= 0x40;
    assertStatus(FactoryProfileStatus::BAD_CRC, decodeFresh());
}

// ---- bounded decode ----

void test_oversized_string_fails_decode()
{
    // long_name is 25 bytes including NUL; a 30-byte string on the wire must not be truncated and applied.
    uint8_t wire[64];
    size_t n = 0;
    wire[n++] = 0x08; // version = 1
    wire[n++] = 0x01;
    wire[n++] = (meshtastic_FactoryProfile_long_name_tag << 3) | 2;
    wire[n++] = 30;
    memset(wire + n, 'A', 30);
    n += 30;
    memset(slot, 0, sizeof(slot));
    memcpy(slot + FACTORY_PROFILE_HEADER_SIZE, wire, n);
    writeHeader(n);
    assertStatus(FactoryProfileStatus::DECODE_FAILED, decodeFresh());
}

void test_ninth_channel_fails_decode()
{
    auto p = baseProfile();
    p.channels_count = 8;
    for (int i = 0; i < 8; i++) {
        p.channels[i].psk.size = 1;
        p.channels[i].psk.bytes[0] = 1;
    }
    size_t len = buildSlot(p);
    // Append one more channels entry (tag 7, length-delimited, psk = {1})
    const uint8_t ninth[] = {(7 << 3) | 2, 3, 0x12, 0x01, 0x01};
    memcpy(slot + FACTORY_PROFILE_HEADER_SIZE + len, ninth, sizeof(ninth));
    writeHeader(len + sizeof(ninth));
    assertStatus(FactoryProfileStatus::DECODE_FAILED, decodeFresh());
}

void test_truncated_payload_fails_decode()
{
    size_t len = buildSlot(withUsLora());
    writeHeader(len - 2); // valid CRC over a cut-off message
    assertStatus(FactoryProfileStatus::DECODE_FAILED, decodeFresh());
}

void test_version_zero_rejected()
{
    auto p = baseProfile();
    p.version = 0;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::UNSUPPORTED_VERSION, decodeFresh());
}

void test_newer_version_rejected()
{
    auto p = baseProfile();
    p.version = FACTORY_PROFILE_FORMAT_VERSION + 1;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::UNSUPPORTED_VERSION, decodeFresh());
}

// ---- value validation ----

void test_shared_private_key_rejected()
{
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_security = true;
    p.config.security.private_key.size = 32;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_shared_public_key_rejected()
{
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_security = true;
    p.config.security.public_key.size = 32;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_short_admin_key_rejected()
{
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_security = true;
    p.config.security.admin_key_count = 1;
    p.config.security.admin_key[0].size = 16;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_managed_with_admin_key_accepted_without_rejected()
{
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_security = true;
    p.config.security.is_managed = true;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    p.config.security.admin_key_count = 1;
    p.config.security.admin_key[0].size = 32;
    memset(p.config.security.admin_key[0].bytes, 0x5a, 32);
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());
}

void test_router_roles_rejected_client_mute_accepted()
{
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_device = true;
    const meshtastic_Config_DeviceConfig_Role blocked[] = {meshtastic_Config_DeviceConfig_Role_ROUTER,
                                                           meshtastic_Config_DeviceConfig_Role_ROUTER_LATE,
                                                           meshtastic_Config_DeviceConfig_Role_LOST_AND_FOUND};
    for (auto role : blocked) {
        p.config.device.role = role;
        buildSlot(p);
        assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
    }
    p.config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());
}

void test_node_info_interval_floor()
{
    // Same floor AdminModule enforces on a set-config: a shared image must not flood the mesh with NodeInfo.
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_device = true;
    p.config.device.node_info_broadcast_secs = min_node_info_broadcast_secs;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());

    p.config.device.node_info_broadcast_secs = min_node_info_broadcast_secs - 1;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_unknown_enums_rejected()
{
    auto p = withUsLora();
    p.config.lora.modem_preset = (meshtastic_Config_LoRaConfig_ModemPreset)(_meshtastic_Config_LoRaConfig_ModemPreset_MAX + 1);
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    p = withUsLora();
    p.config.lora.region = (meshtastic_Config_LoRaConfig_RegionCode)(_meshtastic_Config_LoRaConfig_RegionCode_MAX + 1);
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    p = baseProfile();
    p.has_config = true;
    p.config.has_device = true;
    p.config.device.role = (meshtastic_Config_DeviceConfig_Role)(_meshtastic_Config_DeviceConfig_Role_MAX + 1);
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_hop_limit_boundary()
{
    auto p = withUsLora();
    p.config.lora.hop_limit = HOP_MAX;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());

    p.config.lora.hop_limit = HOP_MAX + 1;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_frequency_slot_boundary()
{
    // The slot count comes from RadioInterface::frequencySlotCount(), the same arithmetic the radio tunes with.
    auto p = withUsLora();
    const uint32_t slots = RadioInterface::frequencySlotCount(p.config.lora);
    TEST_ASSERT_GREATER_THAN_UINT32(1, slots);

    p.config.lora.channel_num = slots;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());

    p.config.lora.channel_num = slots + 1;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_frequency_slot_without_region_rejected()
{
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_lora = true;
    p.config.lora.channel_num = 20;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_channel_psk_lengths()
{
    auto p = baseProfile();
    p.channels_count = 1;
    const struct {
        pb_size_t len;
        FactoryProfileStatus expected;
    } cases[] = {
        {0, FactoryProfileStatus::INVALID_VALUE},  {1, FactoryProfileStatus::OK},
        {5, FactoryProfileStatus::INVALID_VALUE},  {16, FactoryProfileStatus::OK},
        {31, FactoryProfileStatus::INVALID_VALUE}, {32, FactoryProfileStatus::OK},
    };
    for (const auto &c : cases) {
        p.channels[0].psk.size = c.len;
        memset(p.channels[0].psk.bytes, 0x11, sizeof(p.channels[0].psk.bytes));
        buildSlot(p);
        assertStatus(c.expected, decodeFresh());
    }
}

void test_channel_position_precision_boundary()
{
    auto p = baseProfile();
    p.channels_count = 1;
    p.channels[0].psk.size = 1;
    p.channels[0].psk.bytes[0] = 1;
    p.channels[0].has_module_settings = true;
    p.channels[0].module_settings.position_precision = 32;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());

    p.channels[0].module_settings.position_precision = 33;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_invalid_utf8_name_rejected()
{
    auto p = baseProfile();
    p.long_name[0] = (char)0xC3; // lead byte with no continuation
    p.long_name[1] = 'A';
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_splash_image_size_must_match_dimensions()
{
    auto p = baseProfile();
    p.has_splash = true;
    strcpy(p.splash.text, "Hamvention");
    p.splash.image_width = 50; // 7 bytes per row
    p.splash.image_height = 28;
    p.splash.image_xbm.size = 7 * 28;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());

    p.splash.image_xbm.size = 7 * 28 - 1;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_splash_dimension_boundaries()
{
    auto p = baseProfile();
    p.has_splash = true;
    p.splash.image_width = 128;
    p.splash.image_height = 64;
    p.splash.image_xbm.size = 16 * 64;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());

    p.splash.image_width = 129;
    p.splash.image_height = 8;
    p.splash.image_xbm.size = 17 * 8; // byte count matches, so only the width bound can reject it
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    p.splash.image_width = 128;
    p.splash.image_height = 65;
    p.splash.image_xbm.size = 16 * 64;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_splash_text_only_accepted()
{
    auto p = baseProfile();
    p.has_splash = true;
    strcpy(p.splash.text, "Club Net");
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());
}

void test_has_splash_needs_text_or_image()
{
    // A splash with neither text nor image would swap the stock boot logo for a blank screen.
    auto p = baseProfile();
    TEST_ASSERT_FALSE(factoryProfileHasSplash(p));
    p.has_splash = true;
    p.splash.font_size = meshtastic_FactoryProfile_OemSplash_FontSize_LARGE;
    TEST_ASSERT_FALSE(factoryProfileHasSplash(p));

    strcpy(p.splash.text, "Club Net");
    TEST_ASSERT_TRUE(factoryProfileHasSplash(p));
    p.has_splash = false; // a splash the decoder did not see is not shown
    TEST_ASSERT_FALSE(factoryProfileHasSplash(p));

    p.has_splash = true;
    p.splash.text[0] = '\0';
    p.splash.image_width = 8;
    p.splash.image_height = 1;
    p.splash.image_xbm.size = 1;
    TEST_ASSERT_TRUE(factoryProfileHasSplash(p));
}

void test_boot_splash_text_only_has_no_image()
{
    // The renderer centres the text when there is no image; a zero-size image pointer would hide that.
    meshtastic_FactoryProfile_OemSplash s = meshtastic_FactoryProfile_OemSplash_init_zero;
    strcpy(s.text, "Club Net");
    s.font_size = meshtastic_FactoryProfile_OemSplash_FontSize_SMALL;
    graphics::BootSplash out;
    graphics::bootSplashFromProfile(s, out);
    TEST_ASSERT_EQUAL_STRING("Club Net", out.text);
    TEST_ASSERT_EQUAL_UINT8(0, out.fontSize);
    TEST_ASSERT_NULL(out.xbm);
}

void test_boot_splash_carries_image_and_font()
{
    meshtastic_FactoryProfile_OemSplash s = meshtastic_FactoryProfile_OemSplash_init_zero;
    strcpy(s.text, "Hamvention");
    s.font_size = meshtastic_FactoryProfile_OemSplash_FontSize_LARGE;
    s.image_width = 50;
    s.image_height = 28;
    s.image_xbm.size = 7 * 28;
    s.image_xbm.bytes[0] = 0x81;
    graphics::BootSplash out;
    graphics::bootSplashFromProfile(s, out);
    TEST_ASSERT_EQUAL_UINT8(2, out.fontSize);
    TEST_ASSERT_EQUAL_UINT16(50, out.width);
    TEST_ASSERT_EQUAL_UINT16(28, out.height);
    TEST_ASSERT_EQUAL_PTR(s.image_xbm.bytes, out.xbm);
    TEST_ASSERT_EQUAL_PTR(s.text, out.text);
}

void test_boot_splash_absent_on_stock_image()
{
    // The test image's slot is empty, so there is no profile splash, on every ask (each boot-screen
    // frame asks). Without USERPREFS_OEM_* there is no branded screen and no doubled boot-logo time;
    // with them, the userPrefs splash is what the screens get.
    TEST_ASSERT_NULL(factoryProfileSplash());
    TEST_ASSERT_NULL(factoryProfileSplash());
    graphics::BootSplash out;
#if defined(USERPREFS_OEM_TEXT) && defined(USERPREFS_OEM_IMAGE_DATA)
    TEST_ASSERT_TRUE(graphics::getBootSplash(out));
    TEST_ASSERT_EQUAL_STRING(USERPREFS_OEM_TEXT, out.text);
#else
    TEST_ASSERT_FALSE(graphics::getBootSplash(out));
#endif
}

void test_fixed_position_range()
{
    auto p = baseProfile();
    p.has_fixed_position = true;
    p.fixed_position.latitude_i = 900000000;
    p.fixed_position.longitude_i = -1800000000;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());

    p.fixed_position.latitude_i = 900000001;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    p.fixed_position.latitude_i = 0;
    p.fixed_position.longitude_i = -1800000001;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

// ---- merge semantics ----

void test_merge_keeps_defaults_the_profile_omits()
{
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_lora = true;
    p.config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    p.config.lora.use_preset = true;
    buildSlot(p);

    meshtastic_FactoryProfile merged = meshtastic_FactoryProfile_init_zero;
    merged.has_config = true;
    merged.config.has_lora = true;
    merged.config.lora.hop_limit = 3;
    merged.config.lora.tx_enabled = true;
    merged.config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    merged.config.has_device = true;
    merged.config.device.node_info_broadcast_secs = 10800;
    assertStatus(FactoryProfileStatus::OK, factoryProfileDecode(slot, sizeof(slot), merged, true, err, sizeof(err)));

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_EU_868, merged.config.lora.region);
    TEST_ASSERT_EQUAL_UINT32(3, merged.config.lora.hop_limit);
    TEST_ASSERT_TRUE(merged.config.lora.tx_enabled);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, merged.config.lora.modem_preset);
    TEST_ASSERT_EQUAL_UINT32(10800, merged.config.device.node_info_broadcast_secs);
}

void test_merge_explicit_false_overrides_true_default()
{
    // proto3 encoders drop false, so a writer must emit the field explicitly; the merge must honour it.
    auto p = baseProfile();
    const uint8_t txOff[] = {
        (meshtastic_FactoryProfile_config_tag << 3) | 2,        4, (meshtastic_LocalConfig_lora_tag << 3) | 2, 2,
        (meshtastic_Config_LoRaConfig_tx_enabled_tag << 3) | 0, 0};
    buildSlot(p, txOff, sizeof(txOff));

    meshtastic_FactoryProfile merged = meshtastic_FactoryProfile_init_zero;
    merged.has_config = true;
    merged.config.has_lora = true;
    merged.config.lora.tx_enabled = true;
    merged.config.lora.hop_limit = 3;
    assertStatus(FactoryProfileStatus::OK, factoryProfileDecode(slot, sizeof(slot), merged, true, err, sizeof(err)));
    TEST_ASSERT_FALSE(merged.config.lora.tx_enabled);
    TEST_ASSERT_EQUAL_UINT32(3, merged.config.lora.hop_limit);
}

void test_merge_validates_the_merged_result()
{
    // The profile alone is valid, but merged onto these defaults the admin keys overflow the 3-key array.
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_security = true;
    p.config.security.admin_key_count = 2;
    p.config.security.admin_key[0].size = 32;
    p.config.security.admin_key[1].size = 32;
    buildSlot(p);

    meshtastic_FactoryProfile merged = meshtastic_FactoryProfile_init_zero;
    merged.has_config = true;
    merged.config.has_security = true;
    merged.config.security.admin_key_count = 2;
    merged.config.security.admin_key[0].size = 32;
    merged.config.security.admin_key[1].size = 32;
    TEST_ASSERT_TRUE(factoryProfileDecode(slot, sizeof(slot), merged, true, err, sizeof(err)) != FactoryProfileStatus::OK);
}

// ---- application ----

void test_apply_channels_sets_roles_and_disables_the_rest()
{
    auto p = baseProfile();
    p.channels_count = 2;
    strcpy(p.channels[0].name, "Event");
    p.channels[0].psk.size = 16;
    strcpy(p.channels[1].name, "Ops");
    p.channels[1].psk.size = 32;

    meshtastic_ChannelFile cf = meshtastic_ChannelFile_init_zero;
    cf.channels_count = 1;
    cf.channels[0].has_settings = true;
    strcpy(cf.channels[0].settings.name, "Old");
    factoryProfileApplyChannels(p, cf);

    TEST_ASSERT_EQUAL_UINT32(8, cf.channels_count);
    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_PRIMARY, cf.channels[0].role);
    TEST_ASSERT_EQUAL_STRING("Event", cf.channels[0].settings.name);
    TEST_ASSERT_EQUAL(meshtastic_Channel_Role_SECONDARY, cf.channels[1].role);
    TEST_ASSERT_EQUAL_STRING("Ops", cf.channels[1].settings.name);
    for (int i = 2; i < 8; i++) {
        TEST_ASSERT_EQUAL(meshtastic_Channel_Role_DISABLED, cf.channels[i].role);
        TEST_ASSERT_FALSE(cf.channels[i].has_settings);
        TEST_ASSERT_EQUAL(i, cf.channels[i].index);
    }
}

void test_apply_channels_without_channels_keeps_table()
{
    auto p = baseProfile();
    meshtastic_ChannelFile cf = meshtastic_ChannelFile_init_zero;
    cf.channels_count = 1;
    strcpy(cf.channels[0].settings.name, "Keep");
    factoryProfileApplyChannels(p, cf);
    TEST_ASSERT_EQUAL_UINT32(1, cf.channels_count);
    TEST_ASSERT_EQUAL_STRING("Keep", cf.channels[0].settings.name);
}

void test_apply_owner_only_overrides_set_names()
{
    auto p = baseProfile();
    strcpy(p.short_name, "EVT");
    meshtastic_User owner = meshtastic_User_init_zero;
    strcpy(owner.long_name, "Meshtastic abcd");
    strcpy(owner.short_name, "abcd");
    factoryProfileApplyOwner(p, owner);
    TEST_ASSERT_EQUAL_STRING("Meshtastic abcd", owner.long_name);
    TEST_ASSERT_EQUAL_STRING("EVT", owner.short_name);
}

void test_embedded_merges_change_nothing_on_stock_image()
{
    meshtastic_LocalConfig cfg = meshtastic_LocalConfig_init_zero;
    cfg.lora.hop_limit = 3;
    TEST_ASSERT_FALSE(factoryProfileMergeConfig(cfg));
    TEST_ASSERT_EQUAL_UINT32(3, cfg.lora.hop_limit);
    meshtastic_ChannelFile cf = meshtastic_ChannelFile_init_zero;
    TEST_ASSERT_FALSE(factoryProfileMergeChannels(cf));
    TEST_ASSERT_EQUAL_UINT32(0, cf.channels_count);
}

// ---- cross-repo contract ----

// Payload produced by the web flasher's encodeFactoryProfile() (meshtastic/web-flasher
// utils/factoryProfile/encode.ts) for a sample event profile. If either side changes field numbers,
// types or the explicit-zero rule, this stops decoding to the same values.
const uint8_t kFlasherPayload[] = {
    0x08, 0x01, 0x12, 0x0f, 0x48, 0x61, 0x6d, 0x76, 0x65, 0x6e, 0x74, 0x69, 0x6f, 0x6e, 0x20, 0x32, 0x30, 0x32, 0x37, 0x1a, 0x08,
    0x48, 0x61, 0x6d, 0x20, 0x4e, 0x6f, 0x64, 0x65, 0x22, 0x03, 0x48, 0x41, 0x4d, 0x2a, 0x38, 0x32, 0x0c, 0x38, 0x01, 0x08, 0x01,
    0x10, 0x04, 0x58, 0x14, 0x40, 0x04, 0x48, 0x00, 0x0a, 0x02, 0x08, 0x01, 0x4a, 0x24, 0x20, 0x01, 0x1a, 0x20, 0x07, 0x07, 0x07,
    0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07,
    0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x32, 0x16, 0x0a, 0x14, 0x08, 0x01, 0x12, 0x10, 0x6d, 0x71, 0x74, 0x74, 0x2e,
    0x65, 0x78, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x2e, 0x6f, 0x72, 0x67, 0x3a, 0x1e, 0x1a, 0x0a, 0x48, 0x61, 0x6d, 0x76, 0x65, 0x6e,
    0x74, 0x69, 0x6f, 0x6e, 0x12, 0x10, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09,
    0x09, 0x3a, 0x08, 0x1a, 0x03, 0x4f, 0x70, 0x73, 0x12, 0x01, 0x01, 0x42, 0x06, 0x48, 0x69, 0x7c, 0x42, 0x79, 0x65, 0x5a, 0x11,
    0x78, 0x3a, 0x64, 0x3d, 0x34, 0x2c, 0x6f, 0x3d, 0x35, 0x2c, 0x62, 0x3d, 0x31, 0x30, 0x30, 0x3a, 0x63, 0x4a, 0x10, 0x0a, 0x02,
    0x48, 0x56, 0x10, 0x01, 0x18, 0x10, 0x20, 0x02, 0x2a, 0x04, 0x01, 0x02, 0x03, 0x04, 0x52, 0x15, 0x0d, 0x40, 0xbd, 0xa9, 0x17,
    0x15, 0x20, 0xa0, 0xd1, 0xcd, 0x18, 0xfb, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01};

void test_flasher_encoded_profile_decodes()
{
    memset(slot, 0, sizeof(slot));
    memcpy(slot + FACTORY_PROFILE_HEADER_SIZE, kFlasherPayload, sizeof(kFlasherPayload));
    writeHeader(sizeof(kFlasherPayload));

    static meshtastic_FactoryProfile p;
    p = meshtastic_FactoryProfile_init_zero;
    p.has_config = true;
    p.config.has_lora = true;
    p.config.lora.tx_enabled = true;             // firmware default the profile turns off explicitly
    p.config.lora.sx126x_rx_boosted_gain = true; // firmware default the profile never mentions
    assertStatus(FactoryProfileStatus::OK, factoryProfileDecode(slot, sizeof(slot), p, true, err, sizeof(err)));

    TEST_ASSERT_EQUAL_STRING("Hamvention 2027", p.name);
    TEST_ASSERT_EQUAL_STRING("Ham Node", p.long_name);
    TEST_ASSERT_EQUAL_STRING("HAM", p.short_name);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, p.config.lora.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, p.config.lora.modem_preset);
    TEST_ASSERT_EQUAL_UINT32(20, p.config.lora.channel_num);
    TEST_ASSERT_EQUAL_UINT32(4, p.config.lora.hop_limit);
    TEST_ASSERT_FALSE(p.config.lora.tx_enabled);
    TEST_ASSERT_TRUE(p.config.lora.sx126x_rx_boosted_gain);
    TEST_ASSERT_EQUAL(meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE, p.config.device.role);
    TEST_ASSERT_TRUE(p.config.security.is_managed);
    TEST_ASSERT_EQUAL_UINT32(1, p.config.security.admin_key_count);
    TEST_ASSERT_EQUAL_UINT8(7, p.config.security.admin_key[0].bytes[31]);
    TEST_ASSERT_TRUE(p.module_config.mqtt.enabled);
    TEST_ASSERT_EQUAL_STRING("mqtt.example.org", p.module_config.mqtt.address);
    TEST_ASSERT_EQUAL_UINT32(2, p.channels_count);
    TEST_ASSERT_EQUAL_STRING("Hamvention", p.channels[0].name);
    TEST_ASSERT_EQUAL_UINT32(16, p.channels[0].psk.size);
    TEST_ASSERT_EQUAL_STRING("Ops", p.channels[1].name);
    TEST_ASSERT_EQUAL_UINT32(1, p.channels[1].psk.size);
    TEST_ASSERT_EQUAL_STRING("Hi|Bye", p.canned_messages);
    TEST_ASSERT_EQUAL_STRING("x:d=4,o=5,b=100:c", p.ringtone);
    TEST_ASSERT_EQUAL_STRING("HV", p.splash.text);
    TEST_ASSERT_EQUAL(meshtastic_FactoryProfile_OemSplash_FontSize_MEDIUM, p.splash.font_size);
    TEST_ASSERT_EQUAL_UINT32(4, p.splash.image_xbm.size);
    TEST_ASSERT_EQUAL_INT32(397000000, p.fixed_position.latitude_i);
    TEST_ASSERT_EQUAL_INT32(-841900000, p.fixed_position.longitude_i);
    TEST_ASSERT_EQUAL_INT32(-5, p.fixed_position.altitude);
}

void setUp(void) {}

void tearDown(void) {}

extern "C" {
void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_embedded_slot_is_empty_and_well_formed);
    RUN_TEST(test_valid_profile_round_trips);
    RUN_TEST(test_bad_magic_rejected);
    RUN_TEST(test_unknown_header_version_rejected);
    RUN_TEST(test_slot_shorter_than_header_rejected);
    RUN_TEST(test_length_past_slot_rejected);
    RUN_TEST(test_length_exactly_filling_slot_is_not_a_length_error);
    RUN_TEST(test_length_beyond_caller_buffer_rejected);
    RUN_TEST(test_corrupt_payload_fails_crc);
    RUN_TEST(test_oversized_string_fails_decode);
    RUN_TEST(test_ninth_channel_fails_decode);
    RUN_TEST(test_truncated_payload_fails_decode);
    RUN_TEST(test_version_zero_rejected);
    RUN_TEST(test_newer_version_rejected);
    RUN_TEST(test_shared_private_key_rejected);
    RUN_TEST(test_shared_public_key_rejected);
    RUN_TEST(test_short_admin_key_rejected);
    RUN_TEST(test_managed_with_admin_key_accepted_without_rejected);
    RUN_TEST(test_router_roles_rejected_client_mute_accepted);
    RUN_TEST(test_node_info_interval_floor);
    RUN_TEST(test_unknown_enums_rejected);
    RUN_TEST(test_hop_limit_boundary);
    RUN_TEST(test_frequency_slot_boundary);
    RUN_TEST(test_frequency_slot_without_region_rejected);
    RUN_TEST(test_channel_psk_lengths);
    RUN_TEST(test_channel_position_precision_boundary);
    RUN_TEST(test_invalid_utf8_name_rejected);
    RUN_TEST(test_splash_image_size_must_match_dimensions);
    RUN_TEST(test_splash_dimension_boundaries);
    RUN_TEST(test_splash_text_only_accepted);
    RUN_TEST(test_has_splash_needs_text_or_image);
    RUN_TEST(test_boot_splash_text_only_has_no_image);
    RUN_TEST(test_boot_splash_carries_image_and_font);
    RUN_TEST(test_boot_splash_absent_on_stock_image);
    RUN_TEST(test_fixed_position_range);
    RUN_TEST(test_merge_keeps_defaults_the_profile_omits);
    RUN_TEST(test_merge_explicit_false_overrides_true_default);
    RUN_TEST(test_merge_validates_the_merged_result);
    RUN_TEST(test_apply_channels_sets_roles_and_disables_the_rest);
    RUN_TEST(test_apply_channels_without_channels_keeps_table);
    RUN_TEST(test_apply_owner_only_overrides_set_names);
    RUN_TEST(test_embedded_merges_change_nothing_on_stock_image);
    RUN_TEST(test_flasher_encoded_profile_decodes);
    exit(UNITY_END());
}

void loop() {}
}
