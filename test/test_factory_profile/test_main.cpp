// Factory profile slot: header checks, bounded decode, value validation and merge semantics.
//
// What is under test: factoryProfileDecode(), factoryProfileValidate(), the merges NodeDB and Channels
// call on first boot and factory reset (factoryProfileMergeConfig(), factoryProfileMergeModuleConfig(),
// factoryProfileMergeLoraModem(), factoryProfileMergeChannels(), factoryProfileMergeOwner(),
// factoryProfileRole(), factoryProfileCannedMessages(), factoryProfileFixedPosition()),
// factoryProfileMqttUsable(), factoryProfileApplyChannels(), factoryProfileApplyOwner(),
// factoryProfileHasSplash() and factoryProfileSplash() in src/mesh/FactoryProfile.cpp, the empty slot
// compiled into the image (factoryProfileEmbeddedSlot()), and the boot-splash view the screens draw from
// (graphics::bootSplashFromProfile() and graphics::getBootSplash() in src/graphics/BootSplash.h).
// The merge tests point the image's slot at a test buffer with factoryProfileUseSlotForTest().
//
// Why: a flasher writes this slot into a stock image, and the firmware applies it on first boot and
// on every factory reset. The bytes come from outside the build, so every one of them is untrusted.
// A profile must be all-or-nothing: if the header, CRC, decode, version or any value check fails,
// the firmware keeps its own defaults, and it decides that once, from the slot's bytes over the stock
// defaults, so no section lands while another is refused. Applied profiles are a merge onto the firmware
// defaults: a setting the writer left out keeps its default, and a setting written as 0, false or empty
// overrides a non-zero default. Every setting has explicit presence (proto3 optional) for that, so any
// language's generated code can write such a profile, and the settings use LocalConfig's field numbers,
// so a profile's bytes read the same as a LocalConfig's. One image goes to every device at an event, so a
// bad value can't be fixed per device: anything that would leave a device silent, locked or off its band
// plan is refused.
//
// Regressions guarded:
// - an empty stock slot being treated as a profile (every device would log or apply garbage)
// - a corrupt, truncated or oversized payload being applied instead of rejected
// - a payload from a newer format being half-applied by older firmware
// - a malformed or weak (low-order) admin key reaching config, which would install a key nobody can
//   authenticate with
// - a setting outside the profile reaching config from bytes that carry it (a writer encoding a whole
//   LocalConfig): a shared key pair would give every flashed device the same identity, a version stamp
//   would confuse the persistence upgrade check, and frequency or duty-cycle overrides or a custom modem
//   would take every device off its band plan
// - managed mode without a usable admin key, a region, TX, or PKI in the build: the device would refuse local
//   admin with no remote path left
// - managed mode applied when no admin can reach the device over the mesh (an owner already licensed, whom Router
//   skips PKI decryption for, or a boot that can't read its config and keeps the radio off): nobody could administer it
// - KNOWN_ONLY rebroadcast, managed or not: perhapsDecode() drops every sender the NodeDB lacks before decoding,
//   the phone's own packets (sender 0) included, and a new device knows nobody, so it would never learn a node and
//   would refuse every config change from its app
// - a primary channel named "admin", which AdminModule takes for the legacy admin channel, refusing every PKI
//   admin packet on it
// - ROUTER / ROUTER_LATE / LOST_AND_FOUND being handed out by a shared image (userPrefs forbids it too), or the
//   deprecated ROUTER_CLIENT / REPEATER, which no client can set
// - a NodeInfo interval under the mesh-wide floor, or a BLE PIN that isn't six digits
// - an unknown region, modem preset, role, rebroadcast mode, GPS mode or pairing mode, a preset or
//   2.4 GHz region the radio can't use (a region alone is judged with the stock LONG_FAST, which the radio
//   would otherwise clamp or swap to another region), a licensed-only region, a frequency slot past the region's
//   band, or hop_limit > 7
// - a channel with a PSK length the crypto layer cannot use, or the one-byte index 0 (encryption off)
// - MQTT credentials without a server address (the public broker would receive them), or the default server on a
//   port other than 1883 or 8883, which MQTT::isValidConfig() refuses from any app
// - a fixed position off the globe, or one without an altitude pinning the node at 0 m
// - an event_mode hop limit above 7, or an event_mode edition below 16 (stock or a project edition) or
//   past the last edition, so an event image could report itself as stock firmware
// - event_mode without a region or with TX off: a configured device's first event boot swaps its own LoRa for the
//   profile's, so it would go silent, and a managed device would then refuse every admin
// - a splash image whose byte count does not match its dimensions (the renderer would read past it)
// - a splash with neither text nor image replacing the stock boot logo with a blank screen, a
//   text-only splash handed to the renderer as an image, or a stock image showing a branded screen
// - the merge wiping defaults the profile never mentioned, or a setting written as 0, false or empty being
//   dropped so the default wins
// - a profile setting the merge forgets to apply, or one whose field number drifts from LocalConfig's
// - the decision depending on device state (a config-only reset keeps the device's key in the defaults),
//   or the sections deciding separately, so names or channels land while the config is refused
// - a profile applied on a build that compiles its own LoRa, admin key, managed or MQTT login settings, where
//   NodeDB's boot-time overrides would make the device run something other than what was checked
// - profile lists appended to the defaults' lists (overflow), a default admin key left past the profile's
//   list (AdminKeys trusts every 32-byte slot, so it would keep its access), the first-boot modem reset undoing the
//   profile's preset, TX power and slot, a profile's preset left unused behind a build's custom modem, a
//   profile role without its role defaults, or MQTT left on where the build can't run it

#include "MeshTypes.h" // Include BEFORE TestUtil.h
#include "TestUtil.h"
#include "configuration.h"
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
constexpr bool kAdminReachable = true; // as most boots merge the profile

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
    return factoryProfileDecode(slot, sizeof(slot), out, err, sizeof(err));
}

FactoryProfileStatus decodeFresh()
{
    static meshtastic_FactoryProfile out;
    return decode(out);
}

// Append `msg` to the payload as field `tag` of the profile, the way a writer encoding LocalConfig would.
size_t appendSubmessage(size_t len, pb_size_t tag, const pb_msgdesc_t *fields, const void *msg)
{
    pb_ostream_t os = pb_ostream_from_buffer(slot + FACTORY_PROFILE_HEADER_SIZE + len, FACTORY_PROFILE_PAYLOAD_MAX - len);
    TEST_ASSERT_TRUE(pb_encode_tag(&os, PB_WT_STRING, tag));
    TEST_ASSERT_TRUE(pb_encode_submessage(&os, fields, msg));
    len += os.bytes_written;
    writeHeader(len);
    return len;
}

meshtastic_FactoryProfile withUsLora()
{
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_lora = true;
    p.config.lora.has_region = true;
    p.config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    p.config.lora.has_modem_preset = true;
    p.config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    p.config.lora.has_hop_limit = true;
    p.config.lora.hop_limit = 3;
    return p;
}

// One usable admin key, 0x5a repeated
void addAdminKey(meshtastic_FactoryProfile &p, uint8_t fill = 0x5a)
{
    p.has_config = true;
    p.config.has_security = true;
    auto &key = p.config.security.admin_key[p.config.security.admin_key_count++];
    key.size = 32;
    memset(key.bytes, fill, 32);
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
                 factoryProfileDecode(factoryProfileEmbeddedSlot(), FACTORY_PROFILE_SLOT_SIZE, out, err, sizeof(err)));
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
    TEST_ASSERT_TRUE(out.config.lora.has_region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, out.config.lora.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, out.config.lora.modem_preset);
    TEST_ASSERT_FALSE(out.config.lora.has_tx_enabled); // never written, so the default stays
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
                 factoryProfileDecode(slot, FACTORY_PROFILE_HEADER_SIZE - 1, out, err, sizeof(err)));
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
                 factoryProfileDecode(slot, FACTORY_PROFILE_HEADER_SIZE + len - 1, out, err, sizeof(err)));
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

void test_managed_needs_admin_key_region_and_tx()
{
    // Managed mode refuses local admin, so the profile must leave a working remote PKI path from the first boot.
    auto p = withUsLora();
    p.config.has_security = true;
    p.config.security.has_is_managed = true;
    p.config.security.is_managed = true;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh()); // no admin key

    addAdminKey(p);
    buildSlot(p);
#if MESHTASTIC_EXCLUDE_PKI
    // No PKI in the build: nobody could ever administer the device remotely
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
    return;
#endif
    assertStatus(FactoryProfileStatus::OK, decodeFresh()); // TX left out: the stock default is on

    // No region: the device never makes a key pair and never transmits
    auto noRegion = p;
    noRegion.config.lora.has_region = false;
    buildSlot(noRegion);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    // TX off: the admin never gets a session passkey back
    p.config.lora.has_tx_enabled = true;
    p.config.lora.tx_enabled = false;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    // Managed mode written as off asks for none of it
    p.config.security.is_managed = false;
    p.config.security.admin_key_count = 0;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());
}

void test_managed_refused_where_owner_starts_licensed()
{
    // HAS_HAM_2M_ONLY hardware starts with a licensed owner, and Router skips PKI decryption for one, so managed mode
    // (no local admin) would lock everyone out. Native builds aren't licensed hardware, so pass the flag directly.
#if MESHTASTIC_EXCLUDE_PKI
    TEST_IGNORE_MESSAGE("managed mode needs PKI");
#else
    auto p = withUsLora();
    p.config.security.is_managed = true;
    p.config.security.has_is_managed = true;
    addAdminKey(p);
    meshtastic_Config_LoRaConfig lora = meshtastic_Config_LoRaConfig_init_zero;
    lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    lora.tx_enabled = true;
    TEST_ASSERT_TRUE(factoryProfileManagedUsable(p.config.security, lora, false));
    TEST_ASSERT_FALSE(factoryProfileManagedUsable(p.config.security, lora, true));

    // Managed mode off is fine on licensed hardware
    p.config.security.is_managed = false;
    TEST_ASSERT_TRUE(factoryProfileManagedUsable(p.config.security, lora, true));
#endif
}

void test_weak_admin_keys_rejected()
{
    // CryptoEngine::setDHPublicKey() refuses these points, so an admin holding one could never authenticate.
#if MESHTASTIC_EXCLUDE_PKI
    TEST_IGNORE_MESSAGE("a build without PKI never uses admin keys");
#endif
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_security = true;
    p.config.security.admin_key_count = 1;
    p.config.security.admin_key[0].size = 32;
    memset(p.config.security.admin_key[0].bytes, 0, 32);
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh()); // all zero

    p.config.security.admin_key[0].bytes[0] = 1;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh()); // the point 1

    memset(p.config.security.admin_key[0].bytes, 0x5a, 32);
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());
}

void test_known_only_rebroadcast_rejected()
{
    // KNOWN_ONLY drops a packet from a sender the NodeDB lacks before decoding it (perhapsDecode() in Router.cpp).
    // A packet from the device's own app carries sender 0, which is never in the NodeDB, so it is dropped too, and a
    // flashed or factory-reset device knows nobody. Unmanaged, the owner still can't change the mode from the app,
    // and a factory reset brings the profile's KNOWN_ONLY back; managed, the admin is a stranger as well.
    auto p = withUsLora();
    p.config.has_device = true;
    p.config.device.has_rebroadcast_mode = true;
    p.config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_KNOWN_ONLY;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

#if !(MESHTASTIC_EXCLUDE_PKI)
    addAdminKey(p);
    p.config.security.has_is_managed = true;
    p.config.security.is_managed = true;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
#endif

    // The modes on either side of KNOWN_ONLY decode packets from strangers, the app's and the admin's included
    for (auto mode :
         {meshtastic_Config_DeviceConfig_RebroadcastMode_ALL, meshtastic_Config_DeviceConfig_RebroadcastMode_LOCAL_ONLY,
          meshtastic_Config_DeviceConfig_RebroadcastMode_NONE,
          meshtastic_Config_DeviceConfig_RebroadcastMode_CORE_PORTNUMS_ONLY}) {
        p.config.device.rebroadcast_mode = mode;
        buildSlot(p);
        assertStatus(FactoryProfileStatus::OK, decodeFresh());
    }
}

void test_router_roles_rejected_client_mute_accepted()
{
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_device = true;
    const meshtastic_Config_DeviceConfig_Role blocked[] = {meshtastic_Config_DeviceConfig_Role_ROUTER,
                                                           meshtastic_Config_DeviceConfig_Role_ROUTER_LATE,
                                                           meshtastic_Config_DeviceConfig_Role_LOST_AND_FOUND};
    p.config.device.has_role = true;
    for (auto role : blocked) {
        p.config.device.role = role;
        buildSlot(p);
        assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
    }
    p.config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());
}

void test_deprecated_roles_rejected()
{
    // AdminModule turns ROUTER_CLIENT and REPEATER into CLIENT on a set-config, so a profile must not store either.
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_device = true;
    p.config.device.has_role = true;
    for (auto role : {meshtastic_Config_DeviceConfig_Role_ROUTER_CLIENT, meshtastic_Config_DeviceConfig_Role_REPEATER}) {
        p.config.device.role = role;
        buildSlot(p);
        assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
    }
    // Roles a client can still set stay accepted
    for (auto role : {meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE, meshtastic_Config_DeviceConfig_Role_TRACKER}) {
        p.config.device.role = role;
        buildSlot(p);
        assertStatus(FactoryProfileStatus::OK, decodeFresh());
    }
}

void test_node_info_interval_floor()
{
    // Same floor AdminModule enforces on a set-config: a shared image must not flood the mesh with NodeInfo.
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_device = true;
    p.config.device.has_node_info_broadcast_secs = true;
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
    p.config.device.has_role = true;
    p.config.device.role = (meshtastic_Config_DeviceConfig_Role)(_meshtastic_Config_DeviceConfig_Role_MAX + 1);
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    p = baseProfile();
    p.has_config = true;
    p.config.has_device = true;
    p.config.device.has_rebroadcast_mode = true;
    p.config.device.rebroadcast_mode =
        (meshtastic_Config_DeviceConfig_RebroadcastMode)(_meshtastic_Config_DeviceConfig_RebroadcastMode_MAX + 1);
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    p = baseProfile();
    p.has_config = true;
    p.config.has_position = true;
    p.config.position.has_gps_mode = true;
    p.config.position.gps_mode = (meshtastic_Config_PositionConfig_GpsMode)(_meshtastic_Config_PositionConfig_GpsMode_MAX + 1);
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    p = baseProfile();
    p.has_config = true;
    p.config.has_bluetooth = true;
    p.config.bluetooth.has_mode = true;
    p.config.bluetooth.mode =
        (meshtastic_Config_BluetoothConfig_PairingMode)(_meshtastic_Config_BluetoothConfig_PairingMode_MAX + 1);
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

void test_event_mode_bounds()
{
    auto p = withUsLora();
    p.has_event_mode = true;
    p.event_mode.edition = meshtastic_FirmwareEdition_HAMVENTION;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh()); // hop limit absent: the firmware's event default

    p.event_mode.has_hop_limit = true;
    p.event_mode.hop_limit = 0;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());
    p.event_mode.hop_limit = HOP_MAX;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());
    p.event_mode.hop_limit = HOP_MAX + 1;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
    p.event_mode.hop_limit = 3;

    // Below 16 are stock and project editions: an event image must not report itself as one
    const meshtastic_FirmwareEdition notEvents[] = {meshtastic_FirmwareEdition_VANILLA, meshtastic_FirmwareEdition_SMART_CITIZEN,
                                                    (meshtastic_FirmwareEdition)15, (meshtastic_FirmwareEdition)128};
    for (auto edition : notEvents) {
        p.event_mode.edition = edition;
        buildSlot(p);
        assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
    }
    const meshtastic_FirmwareEdition events[] = {meshtastic_FirmwareEdition_OPEN_SAUCE, meshtastic_FirmwareEdition_DIY_EDITION};
    for (auto edition : events) {
        p.event_mode.edition = edition;
        buildSlot(p);
        assertStatus(FactoryProfileStatus::OK, decodeFresh());
    }
}

void test_event_mode_needs_region_and_transmit()
{
    // NodeDB builds a configured device's first event config from its saved one with the profile's LoRa in place of
    // its own, keeping the rest, managed mode included. The event radio must be one an admin can reach.
    auto p = baseProfile();
    p.has_event_mode = true;
    p.event_mode.edition = meshtastic_FirmwareEdition_HAMVENTION;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh()); // no config at all

    p.has_config = true;
    p.config.has_lora = true;
    p.config.lora.has_hop_limit = true;
    p.config.lora.hop_limit = 3;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh()); // LoRa settings, no region

    p.config.lora.has_region = true;
    p.config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh()); // TX left at its default, on

    p.config.lora.has_tx_enabled = true;
    p.config.lora.tx_enabled = false;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    p.config.lora.tx_enabled = true;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());

    // The same radio with no event mode stays valid: a stock first boot asks for a region like any new device
    p.has_event_mode = false;
    p.config.lora.has_region = false;
    p.config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());
}

void test_frequency_slot_boundary()
{
    // The slot count comes from RadioInterface::frequencySlotCount(), the same arithmetic the radio tunes with.
    meshtastic_Config_LoRaConfig lora = meshtastic_Config_LoRaConfig_init_zero;
    lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    lora.use_preset = true;
    lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    const uint32_t slots = RadioInterface::frequencySlotCount(lora);
    TEST_ASSERT_GREATER_THAN_UINT32(1, slots);

    auto p = withUsLora();
    p.config.lora.has_channel_num = true;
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
    p.config.lora.has_channel_num = true;
    p.config.lora.channel_num = 20;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_preset_must_suit_region()
{
    // Checked against the real region table: EU_868 has no turbo presets, US does.
    auto p = withUsLora();
    p.config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());

    p.config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_region_without_preset_is_judged_on_long_fast()
{
    // A profile that leaves the preset out runs the stock LONG_FAST. EU_866 doesn't offer it, and the radio
    // would swap such a device to EU_868, so a region alone must allow LONG_FAST.
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_lora = true;
    p.config.lora.has_region = true;
    p.config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_866;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    p.config.lora.has_modem_preset = true;
    p.config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LITE_FAST;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());

    p = baseProfile();
    p.has_config = true;
    p.config.has_lora = true;
    p.config.lora.has_region = true;
    p.config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());
}

void test_licensed_region_rejected()
{
    // A profile can't make the owner licensed, so a ham-only region would never come on the air.
    auto p = withUsLora();
    p.config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_ITU1_2M;
    p.config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_TINY_FAST;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
}

void test_wide_lora_region_needs_a_wide_radio()
{
    // RadioInterface refuses LORA_24 on a sub-GHz radio, which would leave every flashed device silent.
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_lora = true;
    p.config.lora.has_region = true;
    p.config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_LORA_24;
    buildSlot(p);
#if defined(ARCH_PORTDUINO) || defined(USE_SX1280) || defined(USE_LR1120) || defined(USE_LR1121) || defined(USE_LR2021)
    assertStatus(FactoryProfileStatus::OK, decodeFresh());
#else
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
#endif
}

void test_bluetooth_pin_is_six_digits()
{
    // The nRF52 stack's setPIN() takes exactly six digits, so 1000000 would leave pairing broken.
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_bluetooth = true;
    p.config.bluetooth.has_mode = true;
    p.config.bluetooth.mode = meshtastic_Config_BluetoothConfig_PairingMode_FIXED_PIN;
    p.config.bluetooth.has_fixed_pin = true;
    p.config.bluetooth.fixed_pin = 999999;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());

    p.config.bluetooth.fixed_pin = 1000000;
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

void test_zero_index_psk_rejected()
{
    // A one-byte key is an index into the default keys; index 0 turns encryption off (Channels::getKey()).
    auto p = baseProfile();
    p.channels_count = 1;
    p.channels[0].psk.size = 1;
    p.channels[0].psk.bytes[0] = 0;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    for (uint8_t index : {1, 2, 10}) {
        p.channels[0].psk.bytes[0] = index;
        buildSlot(p);
        assertStatus(FactoryProfileStatus::OK, decodeFresh());
    }
}

void test_primary_channel_named_admin_rejected()
{
    // PKI admin packets decode as channel 0 (perhapsDecode() in Router.cpp), and AdminModule takes a channel named
    // "admin", in any case, for the legacy admin channel and refuses admin on it while admin_channel_enabled is off,
    // which a profile can't turn on. That name on the primary channel would block every remote admin, and leave a
    // managed device with no admin at all.
    auto p = baseProfile();
    p.channels_count = 2;
    for (pb_size_t i = 0; i < p.channels_count; i++) {
        p.channels[i].psk.size = 1;
        p.channels[i].psk.bytes[0] = 1;
    }
    for (const char *name : {"admin", "Admin", "ADMIN"}) {
        strcpy(p.channels[0].name, name);
        buildSlot(p);
        assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
    }

    // Only the exact name matches
    strcpy(p.channels[0].name, "admins");
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());

    // A secondary channel may carry it: PKI admin never decodes there
    strcpy(p.channels[0].name, "Event");
    strcpy(p.channels[1].name, "admin");
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());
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
    // PB_VALIDATE_UTF8 makes pb_encode refuse bad UTF-8 and pb_decode reject it, so encode a marker and patch it
    auto p = baseProfile();
    strcpy(p.long_name, "~A");
    const size_t len = buildSlot(p);
    uint8_t *payload = slot + FACTORY_PROFILE_HEADER_SIZE;
    uint8_t *marker = nullptr;
    for (size_t i = 0; i + 1 < len; i++) {
        if (payload[i] == '~' && payload[i + 1] == 'A')
            marker = payload + i;
    }
    TEST_ASSERT_NOT_NULL(marker);
    *marker = 0xC3; // lead byte with no continuation
    writeHeader(len);
    assertStatus(FactoryProfileStatus::DECODE_FAILED, decodeFresh());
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
    TEST_ASSERT_FALSE(factoryProfileMergeConfig(cfg, kAdminReachable));
    TEST_ASSERT_EQUAL_UINT32(3, cfg.lora.hop_limit);
    meshtastic_ChannelFile cf = meshtastic_ChannelFile_init_zero;
    TEST_ASSERT_FALSE(factoryProfileMergeChannels(cf));
    TEST_ASSERT_EQUAL_UINT32(0, cf.channels_count);
}

// ---- merges of the image's slot (pointed at a test slot) ----

meshtastic_FactoryProfile keyedUsProfile()
{
    auto p = withUsLora();
    p.config.lora.has_channel_num = true;
    p.config.lora.channel_num = 20;
    addAdminKey(p);
    return p;
}

void useSlot(const meshtastic_FactoryProfile &p)
{
    buildSlot(p);
    factoryProfileUseSlotForTest(slot);
}

void test_merge_keeps_defaults_the_profile_omits()
{
    // Only the region is in the profile: every other default stays, in the same section and in the others.
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_lora = true;
    p.config.lora.has_region = true;
    p.config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    useSlot(p);

    meshtastic_LocalConfig cfg = meshtastic_LocalConfig_init_zero;
    cfg.lora.use_preset = true;
    cfg.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    cfg.lora.hop_limit = 3;
    cfg.lora.tx_enabled = true;
    cfg.lora.tx_power = 17;
    cfg.device.node_info_broadcast_secs = 10800;
    cfg.position.position_broadcast_smart_enabled = true;
    strcpy(cfg.network.wifi_ssid, "Home");
    cfg.bluetooth.fixed_pin = 123456;
    TEST_ASSERT_TRUE(factoryProfileMergeConfig(cfg, kAdminReachable));

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_EU_868, cfg.lora.region);
    TEST_ASSERT_TRUE(cfg.lora.use_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST, cfg.lora.modem_preset);
    TEST_ASSERT_EQUAL_UINT32(3, cfg.lora.hop_limit);
    TEST_ASSERT_TRUE(cfg.lora.tx_enabled);
    TEST_ASSERT_EQUAL_INT8(17, cfg.lora.tx_power);
    TEST_ASSERT_EQUAL_UINT32(10800, cfg.device.node_info_broadcast_secs);
    TEST_ASSERT_TRUE(cfg.position.position_broadcast_smart_enabled);
    TEST_ASSERT_EQUAL_STRING("Home", cfg.network.wifi_ssid);
    TEST_ASSERT_EQUAL_UINT32(123456, cfg.bluetooth.fixed_pin);

    meshtastic_LocalModuleConfig mod = meshtastic_LocalModuleConfig_init_zero;
    mod.mqtt.encryption_enabled = true;
    strcpy(mod.mqtt.address, "mqtt.meshtastic.org");
    TEST_ASSERT_TRUE(factoryProfileMergeModuleConfig(mod));
    TEST_ASSERT_TRUE(mod.mqtt.encryption_enabled);
    TEST_ASSERT_EQUAL_STRING("mqtt.meshtastic.org", mod.mqtt.address);
}

void test_explicit_zero_settings_override_defaults()
{
    // The reason every setting has presence: 0, false and empty are values a profile can set, encoded by
    // ordinary generated code, and they must beat non-zero defaults instead of being dropped as absent.
    auto p = baseProfile();
    p.has_config = true;
    p.config.has_lora = true;
    p.config.lora.has_tx_enabled = true;
    p.config.lora.tx_enabled = false;
    p.config.lora.has_tx_power = true;
    p.config.lora.tx_power = 0;
    p.config.lora.has_hop_limit = true;
    p.config.lora.hop_limit = 0;
    p.config.has_position = true;
    p.config.position.has_position_broadcast_smart_enabled = true;
    p.config.position.position_broadcast_smart_enabled = false;
    p.config.has_network = true;
    p.config.network.has_wifi_ssid = true; // written as an empty string
    p.has_module_config = true;
    p.module_config.has_mqtt = true;
    p.module_config.mqtt.has_encryption_enabled = true;
    p.module_config.mqtt.encryption_enabled = false;
    useSlot(p);

    meshtastic_LocalConfig cfg = meshtastic_LocalConfig_init_zero;
    cfg.lora.tx_enabled = true;
    cfg.lora.tx_power = 17;
    cfg.lora.hop_limit = 3;
    cfg.position.position_broadcast_smart_enabled = true;
    strcpy(cfg.network.wifi_ssid, "Home");
    TEST_ASSERT_TRUE(factoryProfileMergeConfig(cfg, kAdminReachable));
    TEST_ASSERT_FALSE(cfg.lora.tx_enabled);
    TEST_ASSERT_EQUAL_INT8(0, cfg.lora.tx_power);
    TEST_ASSERT_EQUAL_UINT32(0, cfg.lora.hop_limit);
    TEST_ASSERT_FALSE(cfg.position.position_broadcast_smart_enabled);
    TEST_ASSERT_EQUAL_STRING("", cfg.network.wifi_ssid);

    meshtastic_LocalModuleConfig mod = meshtastic_LocalModuleConfig_init_zero;
    mod.mqtt.encryption_enabled = true;
    TEST_ASSERT_TRUE(factoryProfileMergeModuleConfig(mod));
    TEST_ASSERT_FALSE(mod.mqtt.encryption_enabled);
}

void test_local_config_bytes_apply_every_profile_setting()
{
    // The profile's settings keep LocalConfig's and LocalModuleConfig's field numbers and types, so those
    // messages' bytes are a valid profile and every setting in them lands. A number that drifts from
    // LocalConfig's, or a setting the merge forgets to copy, leaves a field here at its default.
#if MESHTASTIC_EXCLUDE_PKI
    TEST_IGNORE_MESSAGE("managed mode needs PKI");
#endif
    meshtastic_LocalConfig src = meshtastic_LocalConfig_init_zero;
    src.has_device = true;
    src.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE;
    src.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_LOCAL_ONLY;
    src.device.node_info_broadcast_secs = 7200;
    strcpy(src.device.tzdef, "EST5EDT,M3.2.0,M11.1.0");
    src.has_position = true;
    src.position.position_broadcast_secs = 1800;
    src.position.position_broadcast_smart_enabled = true;
    src.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_ENABLED;
    src.has_network = true;
    src.network.wifi_enabled = true;
    strcpy(src.network.wifi_ssid, "Event WiFi");
    strcpy(src.network.wifi_psk, "hunter22");
    src.has_lora = true;
    src.lora.use_preset = true;
    src.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    src.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    src.lora.hop_limit = 5;
    src.lora.tx_enabled = true;
    src.lora.tx_power = 20;
    src.lora.channel_num = 20;
    src.lora.ignore_mqtt = true;
    src.lora.config_ok_to_mqtt = true;
    src.has_bluetooth = true;
    src.bluetooth.mode = meshtastic_Config_BluetoothConfig_PairingMode_FIXED_PIN;
    src.bluetooth.fixed_pin = 123456;
    src.has_security = true;
    src.security.admin_key_count = 2;
    for (int i = 0; i < 2; i++) {
        src.security.admin_key[i].size = 32;
        memset(src.security.admin_key[i].bytes, 0x5a + i, 32);
    }
    src.security.is_managed = true;

    meshtastic_LocalModuleConfig srcModules = meshtastic_LocalModuleConfig_init_zero;
    srcModules.has_mqtt = true;
    srcModules.mqtt.enabled = true;
    strcpy(srcModules.mqtt.address, "mqtt.example.org");
    strcpy(srcModules.mqtt.username, "event");
    strcpy(srcModules.mqtt.password, "secret");
    srcModules.mqtt.encryption_enabled = true;
    srcModules.mqtt.tls_enabled = true;
    strcpy(srcModules.mqtt.root, "msh/US");

    size_t len = buildSlot(baseProfile());
    len = appendSubmessage(len, meshtastic_FactoryProfile_config_tag, &meshtastic_LocalConfig_msg, &src);
    appendSubmessage(len, meshtastic_FactoryProfile_module_config_tag, &meshtastic_LocalModuleConfig_msg, &srcModules);
    factoryProfileUseSlotForTest(slot);

    meshtastic_LocalConfig cfg = meshtastic_LocalConfig_init_zero;
    TEST_ASSERT_TRUE(factoryProfileMergeConfig(cfg, kAdminReachable));
    TEST_ASSERT_EQUAL(src.device.role, cfg.device.role);
    TEST_ASSERT_EQUAL(src.device.rebroadcast_mode, cfg.device.rebroadcast_mode);
    TEST_ASSERT_EQUAL_UINT32(src.device.node_info_broadcast_secs, cfg.device.node_info_broadcast_secs);
    TEST_ASSERT_EQUAL_STRING(src.device.tzdef, cfg.device.tzdef);
    TEST_ASSERT_EQUAL_UINT32(src.position.position_broadcast_secs, cfg.position.position_broadcast_secs);
    TEST_ASSERT_TRUE(cfg.position.position_broadcast_smart_enabled);
    TEST_ASSERT_EQUAL(src.position.gps_mode, cfg.position.gps_mode);
    TEST_ASSERT_TRUE(cfg.network.wifi_enabled);
    TEST_ASSERT_EQUAL_STRING(src.network.wifi_ssid, cfg.network.wifi_ssid);
    TEST_ASSERT_EQUAL_STRING(src.network.wifi_psk, cfg.network.wifi_psk);
    TEST_ASSERT_TRUE(cfg.lora.use_preset);
    TEST_ASSERT_EQUAL(src.lora.modem_preset, cfg.lora.modem_preset);
    TEST_ASSERT_EQUAL(src.lora.region, cfg.lora.region);
    TEST_ASSERT_EQUAL_UINT32(src.lora.hop_limit, cfg.lora.hop_limit);
    TEST_ASSERT_TRUE(cfg.lora.tx_enabled);
    TEST_ASSERT_EQUAL_INT8(src.lora.tx_power, cfg.lora.tx_power);
    TEST_ASSERT_EQUAL_UINT32(src.lora.channel_num, cfg.lora.channel_num);
    TEST_ASSERT_TRUE(cfg.lora.ignore_mqtt);
    TEST_ASSERT_TRUE(cfg.lora.config_ok_to_mqtt);
    TEST_ASSERT_EQUAL(src.bluetooth.mode, cfg.bluetooth.mode);
    TEST_ASSERT_EQUAL_UINT32(src.bluetooth.fixed_pin, cfg.bluetooth.fixed_pin);
    TEST_ASSERT_EQUAL_UINT32(2, cfg.security.admin_key_count);
    TEST_ASSERT_EQUAL_UINT32(32, cfg.security.admin_key[1].size);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(src.security.admin_key[1].bytes, cfg.security.admin_key[1].bytes, 32);
    TEST_ASSERT_TRUE(cfg.security.is_managed);

    meshtastic_LocalModuleConfig mod = meshtastic_LocalModuleConfig_init_zero;
    TEST_ASSERT_TRUE(factoryProfileMergeModuleConfig(mod));
    TEST_ASSERT_EQUAL(factoryProfileMqttUsable(srcModules.mqtt), mod.mqtt.enabled);
    TEST_ASSERT_EQUAL_STRING(srcModules.mqtt.address, mod.mqtt.address);
    TEST_ASSERT_EQUAL_STRING(srcModules.mqtt.username, mod.mqtt.username);
    TEST_ASSERT_EQUAL_STRING(srcModules.mqtt.password, mod.mqtt.password);
    TEST_ASSERT_TRUE(mod.mqtt.encryption_enabled);
    TEST_ASSERT_TRUE(mod.mqtt.tls_enabled);
    TEST_ASSERT_EQUAL_STRING(srcModules.mqtt.root, mod.mqtt.root);
}

void test_settings_outside_the_profile_never_land()
{
    // A writer that encodes a whole LocalConfig or LocalModuleConfig still sets only the profile's settings:
    // the key pair, version stamps, frequency and duty-cycle overrides, a custom modem, the signature policy
    // and whole sections the profile lacks are skipped, whatever their values, and the profile still applies.
    meshtastic_LocalConfig extra = meshtastic_LocalConfig_init_zero;
    extra.version = 7;
    extra.has_security = true;
    extra.security.private_key.size = 32;
    memset(extra.security.private_key.bytes, 0x99, 32);
    extra.security.public_key.size = 32;
    memset(extra.security.public_key.bytes, 0x98, 32);
    extra.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT;
    extra.has_lora = true;
    extra.lora.bandwidth = 125;
    extra.lora.spread_factor = 12;
    extra.lora.coding_rate = 8;
    extra.lora.override_frequency = 915.0f;
    extra.lora.frequency_offset = 0.5f;
    extra.lora.override_duty_cycle = true;
    extra.has_display = true;
    extra.display.screen_on_secs = 5;
    meshtastic_LocalModuleConfig extraModules = meshtastic_LocalModuleConfig_init_zero;
    extraModules.version = 7;
    extraModules.has_mqtt = true;
    extraModules.mqtt.proxy_to_client_enabled = true;
    extraModules.has_telemetry = true;
    extraModules.telemetry.device_update_interval = 5;
    // use_preset = false is a zero an encoder drops, so write it by hand
    const uint8_t presetOff[] = {
        (meshtastic_FactoryProfile_config_tag << 3) | 2,        4, (meshtastic_LocalConfig_lora_tag << 3) | 2, 2,
        (meshtastic_Config_LoRaConfig_use_preset_tag << 3) | 0, 0};

    size_t len = buildSlot(keyedUsProfile(), presetOff, sizeof(presetOff));
    len = appendSubmessage(len, meshtastic_FactoryProfile_config_tag, &meshtastic_LocalConfig_msg, &extra);
    appendSubmessage(len, meshtastic_FactoryProfile_module_config_tag, &meshtastic_LocalModuleConfig_msg, &extraModules);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());
    factoryProfileUseSlotForTest(slot);

    meshtastic_LocalConfig cfg = meshtastic_LocalConfig_init_zero;
    cfg.version = 24;
    cfg.security.private_key.size = 32;
    memset(cfg.security.private_key.bytes, 0x42, 32);
    cfg.security.public_key.size = 32;
    memset(cfg.security.public_key.bytes, 0x43, 32);
    cfg.lora.use_preset = true;
    cfg.display.screen_on_secs = 600;
    TEST_ASSERT_TRUE(factoryProfileMergeConfig(cfg, kAdminReachable));
    TEST_ASSERT_EQUAL_UINT32(24, cfg.version);
    TEST_ASSERT_EQUAL_UINT8(0x42, cfg.security.private_key.bytes[0]);
    TEST_ASSERT_EQUAL_UINT8(0x43, cfg.security.public_key.bytes[0]);
    TEST_ASSERT_EQUAL(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE,
                      cfg.security.packet_signature_policy);
    TEST_ASSERT_TRUE(cfg.lora.use_preset);
    TEST_ASSERT_EQUAL_UINT32(0, cfg.lora.bandwidth);
    TEST_ASSERT_EQUAL_UINT32(0, cfg.lora.spread_factor);
    TEST_ASSERT_EQUAL_UINT32(0, cfg.lora.coding_rate);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, cfg.lora.override_frequency);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, cfg.lora.frequency_offset);
    TEST_ASSERT_FALSE(cfg.lora.override_duty_cycle);
    TEST_ASSERT_EQUAL_UINT32(600, cfg.display.screen_on_secs);
    // The profile's own settings did land
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, cfg.lora.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, cfg.lora.modem_preset);
    TEST_ASSERT_EQUAL_UINT32(1, cfg.security.admin_key_count);

    meshtastic_Config_LoRaConfig reset = meshtastic_Config_LoRaConfig_init_zero;
    reset.use_preset = true;
    TEST_ASSERT_TRUE(factoryProfileMergeLoraModem(reset));
    TEST_ASSERT_TRUE(reset.use_preset);
    TEST_ASSERT_EQUAL_UINT32(0, reset.bandwidth);

    meshtastic_LocalModuleConfig mod = meshtastic_LocalModuleConfig_init_zero;
    mod.version = 24;
    TEST_ASSERT_TRUE(factoryProfileMergeModuleConfig(mod));
    TEST_ASSERT_EQUAL_UINT32(24, mod.version);
    TEST_ASSERT_FALSE(mod.mqtt.proxy_to_client_enabled);
    TEST_ASSERT_EQUAL_UINT32(0, mod.telemetry.device_update_interval);
}

void test_merge_profile_lists_replace_defaults()
{
    // Appending would overflow the 3-key array the defaults already fill, and reject the profile for it
    meshtastic_LocalConfig cfg = meshtastic_LocalConfig_init_zero;
    cfg.has_security = true;
    cfg.security.admin_key_count = 3;
    for (int i = 0; i < 3; i++) {
        cfg.security.admin_key[i].size = 32;
        memset(cfg.security.admin_key[i].bytes, 0x10 + i, 32);
    }
    auto p = keyedUsProfile();
    addAdminKey(p, 0x5b);
    useSlot(p);
    auto withProfileKeys = cfg;
    TEST_ASSERT_TRUE(factoryProfileMergeConfig(withProfileKeys, kAdminReachable));
    TEST_ASSERT_EQUAL_UINT32(2, withProfileKeys.security.admin_key_count);
    TEST_ASSERT_EQUAL_UINT8(0x5a, withProfileKeys.security.admin_key[0].bytes[0]);
    TEST_ASSERT_EQUAL_UINT8(0x5b, withProfileKeys.security.admin_key[1].bytes[0]);
    // The third default key is gone, not just uncounted: AdminKeys trusts any slot holding 32 bytes
    const uint8_t zeros[32] = {};
    TEST_ASSERT_EQUAL_UINT32(0, withProfileKeys.security.admin_key[2].size);
    TEST_ASSERT_EQUAL_MEMORY(zeros, withProfileKeys.security.admin_key[2].bytes, sizeof(zeros));

    // A profile with no keys keeps the defaults', even when it carries other security settings
    auto noKeys = withUsLora();
    noKeys.config.has_security = true;
    noKeys.config.security.has_is_managed = true;
    noKeys.config.security.is_managed = false;
    useSlot(noKeys);
    auto keepsDefaults = cfg;
    TEST_ASSERT_TRUE(factoryProfileMergeConfig(keepsDefaults, kAdminReachable));
    TEST_ASSERT_EQUAL_UINT32(3, keepsDefaults.security.admin_key_count);
    TEST_ASSERT_EQUAL_UINT8(0x12, keepsDefaults.security.admin_key[2].bytes[0]);
}

void test_merge_sets_fixed_position_flag()
{
    // NodeDB installs the profile's coordinates whenever fixed_position is on and none are stored
    auto p = baseProfile();
    p.has_fixed_position = true;
    p.fixed_position.latitude_i = 397000000;
    p.fixed_position.longitude_i = -841900000;
    useSlot(p);
    meshtastic_LocalConfig cfg = meshtastic_LocalConfig_init_zero;
    TEST_ASSERT_TRUE(factoryProfileMergeConfig(cfg, kAdminReachable));
    TEST_ASSERT_TRUE(cfg.position.fixed_position);

    useSlot(baseProfile());
    meshtastic_LocalConfig none = meshtastic_LocalConfig_init_zero;
    TEST_ASSERT_TRUE(factoryProfileMergeConfig(none, kAdminReachable));
    TEST_ASSERT_FALSE(none.position.fixed_position);
}

void test_fixed_position_altitude_only_when_set()
{
    // The altitude is optional, as in Position: coordinates alone leave it unset instead of 0 m
    auto p = baseProfile();
    p.has_fixed_position = true;
    p.fixed_position.latitude_i = 397000000;
    p.fixed_position.longitude_i = -841900000;
    useSlot(p);
    meshtastic_Position pos = meshtastic_Position_init_zero;
    TEST_ASSERT_TRUE(factoryProfileFixedPosition(pos));
    TEST_ASSERT_TRUE(pos.has_latitude_i);
    TEST_ASSERT_TRUE(pos.has_longitude_i);
    TEST_ASSERT_FALSE(pos.has_altitude);

    // An explicit 0 m is a real altitude
    p.fixed_position.has_altitude = true;
    p.fixed_position.altitude = 0;
    useSlot(p);
    meshtastic_Position seaLevel = meshtastic_Position_init_zero;
    TEST_ASSERT_TRUE(factoryProfileFixedPosition(seaLevel));
    TEST_ASSERT_TRUE(seaLevel.has_altitude);
    TEST_ASSERT_EQUAL_INT32(0, seaLevel.altitude);
}

void test_every_section_shares_one_decision()
{
    // A profile is applied whole or not at all: channels, names, messages and splash must not land
    // while the config they belong with was refused.
    auto p = keyedUsProfile();
    strcpy(p.short_name, "EVT");
    strcpy(p.canned_messages, "Hi|Bye");
    p.has_splash = true;
    strcpy(p.splash.text, "Event");
    p.has_fixed_position = true;
    p.fixed_position.latitude_i = 1;
    p.channels_count = 1;
    strcpy(p.channels[0].name, "Event");
    p.channels[0].psk.size = 1;
    p.channels[0].psk.bytes[0] = 1;
    p.config.has_device = true;
    p.config.device.has_role = true;
    p.config.device.role = meshtastic_Config_DeviceConfig_Role_TRACKER;

    auto expectAll = [](bool applied) {
        meshtastic_LocalConfig cfg = meshtastic_LocalConfig_init_zero;
        TEST_ASSERT_EQUAL(applied, factoryProfileMergeConfig(cfg, kAdminReachable));
        meshtastic_LocalModuleConfig mod = meshtastic_LocalModuleConfig_init_zero;
        TEST_ASSERT_EQUAL(applied, factoryProfileMergeModuleConfig(mod));
        meshtastic_Config_LoRaConfig lora = meshtastic_Config_LoRaConfig_init_zero;
        TEST_ASSERT_EQUAL(applied, factoryProfileMergeLoraModem(lora));
        meshtastic_ChannelFile cf = meshtastic_ChannelFile_init_zero;
        TEST_ASSERT_EQUAL(applied, factoryProfileMergeChannels(cf));
        meshtastic_User owner = meshtastic_User_init_zero;
        TEST_ASSERT_EQUAL(applied, factoryProfileMergeOwner(owner));
        char buf[64] = "";
        TEST_ASSERT_EQUAL(applied, factoryProfileCannedMessages(buf, sizeof(buf)));
        meshtastic_Position pos = meshtastic_Position_init_zero;
        TEST_ASSERT_EQUAL(applied, factoryProfileFixedPosition(pos));
        meshtastic_Config_DeviceConfig_Role role;
        TEST_ASSERT_EQUAL(applied, factoryProfileRole(role));
        TEST_ASSERT_EQUAL(applied, factoryProfileSplash() != nullptr);
    };
    useSlot(p);
    expectAll(true);

    p.config.security.admin_key[0].size = 31; // one bad value, in the config section only
    useSlot(p);
    expectAll(false);
}

void test_build_with_its_own_settings_ignores_profiles()
{
    // Profiles are judged against stock defaults. A build compiling its own region, modem, TX lock, admin keys, managed
    // mode or MQTT login isn't stock: NodeDB forces its LoRa settings back at every boot and restores its admin keys,
    // and MQTT would send its login to the profile's server. Such a build ignores every profile, whole, so what the
    // flasher checked is what a device runs. The native env compiles none of them; the hook stands in for one that does.
    useSlot(keyedUsProfile());
    factoryProfileAssumeBuildSettingsForTest(true);
    meshtastic_LocalConfig cfg = meshtastic_LocalConfig_init_zero;
    TEST_ASSERT_FALSE(factoryProfileMergeConfig(cfg, kAdminReachable));
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_UNSET, cfg.lora.region);
    TEST_ASSERT_EQUAL_UINT32(0, cfg.security.admin_key_count);
    meshtastic_Config_LoRaConfig lora = meshtastic_Config_LoRaConfig_init_zero;
    TEST_ASSERT_FALSE(factoryProfileMergeLoraModem(lora));

    // The same slot applies on a build without them
    factoryProfileAssumeBuildSettingsForTest(false);
    TEST_ASSERT_TRUE(factoryProfileMergeConfig(cfg, kAdminReachable));
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, cfg.lora.region);
    TEST_ASSERT_EQUAL_UINT32(1, cfg.security.admin_key_count);
}

void test_managed_left_off_where_no_admin_can_reach_it()
{
    // Managed mode refuses local admin, so it needs an admin who can reach the device over the mesh. NodeDB says when
    // none can this boot: a licensed owner (a factory reset or a lost config file keeps the flag) skips PKI decryption,
    // and a boot that can't read its config keeps the radio off. The verdict can't see either, so the merge leaves
    // managed mode off then and still applies the rest of the profile.
#if MESHTASTIC_EXCLUDE_PKI
    TEST_IGNORE_MESSAGE("managed mode needs PKI");
#else
    auto p = keyedUsProfile();
    p.config.security.has_is_managed = true;
    p.config.security.is_managed = true;
    useSlot(p);

    meshtastic_LocalConfig blocked = meshtastic_LocalConfig_init_zero;
    TEST_ASSERT_TRUE(factoryProfileMergeConfig(blocked, false));
    TEST_ASSERT_FALSE(blocked.security.is_managed);
    TEST_ASSERT_EQUAL_UINT32(1, blocked.security.admin_key_count);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, blocked.lora.region);

    meshtastic_LocalConfig reachable = meshtastic_LocalConfig_init_zero;
    TEST_ASSERT_TRUE(factoryProfileMergeConfig(reachable, kAdminReachable));
    TEST_ASSERT_TRUE(reachable.security.is_managed);
#endif
}

void test_lora_modem_survives_a_default_reset()
{
    // First boot clears the channel file, and Channels::initDefaults() then resets the modem to LONG_FAST;
    // the profile's preset, TX power and slot must come back on top, and nothing else in lora may move.
    auto p = keyedUsProfile();
    p.config.lora.has_tx_power = true;
    p.config.lora.tx_power = 0; // written as 0, the board's default, so it must replace the 17 below
    useSlot(p);
    meshtastic_Config_LoRaConfig lora = meshtastic_Config_LoRaConfig_init_zero;
    lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868; // whatever the device holds now
    lora.use_preset = true;
    lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    lora.hop_limit = 5;
    lora.tx_power = 17;
    TEST_ASSERT_TRUE(factoryProfileMergeLoraModem(lora));
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, lora.modem_preset);
    TEST_ASSERT_EQUAL_UINT32(20, lora.channel_num);
    TEST_ASSERT_EQUAL_INT8(0, lora.tx_power);
    TEST_ASSERT_TRUE(lora.use_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_EU_868, lora.region);
    TEST_ASSERT_EQUAL_UINT32(5, lora.hop_limit);

    // A build whose default is a custom modem (USERPREFS_LORACONFIG_USE_PRESET false) runs the profile's preset
    meshtastic_Config_LoRaConfig custom = meshtastic_Config_LoRaConfig_init_zero;
    custom.use_preset = false;
    custom.bandwidth = 125;
    custom.spread_factor = 10;
    custom.coding_rate = 6;
    custom.tx_power = 17;
    auto withPreset = custom;
    TEST_ASSERT_TRUE(factoryProfileMergeLoraModem(withPreset));
    TEST_ASSERT_TRUE(withPreset.use_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, withPreset.modem_preset);

    // A profile without modem settings leaves the reset modem as the build made it, custom or not
    auto regionOnly = baseProfile();
    regionOnly.has_config = true;
    regionOnly.config.has_lora = true;
    regionOnly.config.lora.has_region = true;
    regionOnly.config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    useSlot(regionOnly);
    auto keepsCustom = custom;
    TEST_ASSERT_TRUE(factoryProfileMergeLoraModem(keepsCustom));
    TEST_ASSERT_FALSE(keepsCustom.use_preset);
    TEST_ASSERT_EQUAL_UINT32(125, keepsCustom.bandwidth);
    TEST_ASSERT_EQUAL_INT8(17, keepsCustom.tx_power);
    TEST_ASSERT_EQUAL_UINT32(0, keepsCustom.channel_num);
}

void test_profile_role_only_when_set()
{
    // CLIENT is 0: written with its presence it still counts as the profile's choice, and left out it doesn't.
    useSlot(baseProfile());
    meshtastic_Config_DeviceConfig_Role role = meshtastic_Config_DeviceConfig_Role_SENSOR;
    TEST_ASSERT_FALSE(factoryProfileRole(role));

    auto p = baseProfile();
    p.has_config = true;
    p.config.has_device = true;
    p.config.device.has_role = true;
    p.config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    useSlot(p);
    TEST_ASSERT_TRUE(factoryProfileRole(role));
    TEST_ASSERT_EQUAL(meshtastic_Config_DeviceConfig_Role_CLIENT, role);

    p.config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_HIDDEN;
    useSlot(p);
    TEST_ASSERT_TRUE(factoryProfileRole(role));
    TEST_ASSERT_EQUAL(meshtastic_Config_DeviceConfig_Role_CLIENT_HIDDEN, role);

    // Other device settings without a role are no role
    p.config.device.has_role = false;
    p.config.device.has_node_info_broadcast_secs = true;
    p.config.device.node_info_broadcast_secs = 3600;
    useSlot(p);
    role = meshtastic_Config_DeviceConfig_Role_SENSOR;
    TEST_ASSERT_FALSE(factoryProfileRole(role));
    TEST_ASSERT_EQUAL(meshtastic_Config_DeviceConfig_Role_SENSOR, role);
}

void test_module_merge_leaves_unusable_mqtt_off()
{
    auto p = baseProfile();
    p.has_module_config = true;
    p.module_config.has_mqtt = true;
    p.module_config.mqtt.has_enabled = true;
    p.module_config.mqtt.enabled = true;
    p.module_config.mqtt.has_address = true;
    strcpy(p.module_config.mqtt.address, "mqtt.example.org");
    useSlot(p);
    meshtastic_LocalModuleConfig mod = meshtastic_LocalModuleConfig_init_zero;
    TEST_ASSERT_TRUE(factoryProfileMergeModuleConfig(mod));
    TEST_ASSERT_EQUAL(HAS_NETWORKING ? true : false, mod.mqtt.enabled);
    TEST_ASSERT_EQUAL_STRING("mqtt.example.org", mod.mqtt.address);

    // TLS on a build that can't do it would send the credentials in the clear
    p.module_config.mqtt.has_tls_enabled = true;
    p.module_config.mqtt.tls_enabled = true;
    useSlot(p);
    meshtastic_LocalModuleConfig tls = meshtastic_LocalModuleConfig_init_zero;
    TEST_ASSERT_TRUE(factoryProfileMergeModuleConfig(tls));
    meshtastic_ModuleConfig_MQTTConfig wanted = meshtastic_ModuleConfig_MQTTConfig_init_zero;
    wanted.enabled = true;
    wanted.tls_enabled = true;
    TEST_ASSERT_EQUAL(factoryProfileMqttUsable(wanted), tls.mqtt.enabled);
    TEST_ASSERT_TRUE(tls.mqtt.tls_enabled);
}

void test_mqtt_credentials_need_an_address()
{
    // Without an address MQTT falls back to the public broker, which would then receive the profile's credentials.
    auto p = withUsLora();
    p.has_module_config = true;
    p.module_config.has_mqtt = true;
    p.module_config.mqtt.has_username = true;
    strcpy(p.module_config.mqtt.username, "eventops");
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    auto passwordOnly = withUsLora();
    passwordOnly.has_module_config = true;
    passwordOnly.module_config.has_mqtt = true;
    passwordOnly.module_config.mqtt.has_password = true;
    strcpy(passwordOnly.module_config.mqtt.password, "secret");
    buildSlot(passwordOnly);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    // An empty address is no address
    p.module_config.mqtt.has_address = true;
    buildSlot(p);
    assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());

    strcpy(p.module_config.mqtt.address, "mqtt.example.org");
    buildSlot(p);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());

    // Empty credentials need no address
    auto empty = withUsLora();
    empty.has_module_config = true;
    empty.module_config.has_mqtt = true;
    empty.module_config.mqtt.has_username = true;
    empty.module_config.mqtt.has_password = true;
    buildSlot(empty);
    assertStatus(FactoryProfileStatus::OK, decodeFresh());
}

void test_mqtt_default_server_only_on_its_own_ports()
{
    // MQTT::isValidConfig() refuses the default server on any port but 1883 (plain) and 8883 (TLS), so no app can set
    // one, and a profile can't either. The port is read the way parseHostAndPort() reads it.
    auto p = withUsLora();
    p.has_module_config = true;
    p.module_config.has_mqtt = true;
    p.module_config.mqtt.has_address = true;
    const char *refused[] = {"mqtt.meshtastic.org:1884", "mqtt.meshtastic.org:1", "mqtt.meshtastic.org:65535"};
    for (const char *address : refused) {
        strcpy(p.module_config.mqtt.address, address);
        buildSlot(p);
        assertStatus(FactoryProfileStatus::INVALID_VALUE, decodeFresh());
    }

    // Its own ports, no port, a port the parser ignores (so the default stands), and other servers on any port
    const char *allowed[] = {"mqtt.meshtastic.org:1883",
                             "mqtt.meshtastic.org:8883",
                             "mqtt.meshtastic.org",
                             "mqtt.meshtastic.org:0",
                             "mqtt.meshtastic.org:65536",
                             "mqtt.meshtastic.org:x",
                             "mqtt.meshtastic.or:1884",
                             "mqtt.meshtastic.net:1884",
                             "mqtt.meshtastic.org.example:1884",
                             ":1884"};
    for (const char *address : allowed) {
        strcpy(p.module_config.mqtt.address, address);
        buildSlot(p);
        assertStatus(FactoryProfileStatus::OK, decodeFresh());
    }
}

void test_mqtt_usable_rules()
{
    meshtastic_ModuleConfig_MQTTConfig mqtt = meshtastic_ModuleConfig_MQTTConfig_init_zero;
    TEST_ASSERT_TRUE(factoryProfileMqttUsable(mqtt)); // off
    mqtt.enabled = true;
    TEST_ASSERT_EQUAL(HAS_NETWORKING ? true : false, factoryProfileMqttUsable(mqtt));
    mqtt.proxy_to_client_enabled = true; // the phone carries it: no network or TLS needed here
    mqtt.tls_enabled = true;
    TEST_ASSERT_TRUE(factoryProfileMqttUsable(mqtt));
    mqtt.proxy_to_client_enabled = false;
#if HAS_WIFI && __has_include(<WiFiClientSecure.h>)
    TEST_ASSERT_TRUE(factoryProfileMqttUsable(mqtt));
#else
    TEST_ASSERT_FALSE(factoryProfileMqttUsable(mqtt));
#endif
}

// ---- cross-repo contract ----

// Payload produced by the web flasher's encodeFactoryProfile() (meshtastic/web-flasher
// utils/factoryProfile/encode.ts) for a sample event profile. If either side changes field numbers or types,
// or a setting written as false stops carrying its presence, this stops decoding to the same values.
const uint8_t kFlasherPayload[] = {
    0x08, 0x01, 0x12, 0x0f, 0x48, 0x61, 0x6d, 0x76, 0x65, 0x6e, 0x74, 0x69, 0x6f, 0x6e, 0x20, 0x32, 0x30, 0x32, 0x37, 0x1a, 0x08,
    0x48, 0x61, 0x6d, 0x20, 0x4e, 0x6f, 0x64, 0x65, 0x22, 0x03, 0x48, 0x41, 0x4d, 0x2a, 0x34, 0x32, 0x08, 0x38, 0x01, 0x10, 0x04,
    0x58, 0x14, 0x40, 0x04, 0x0a, 0x02, 0x08, 0x01, 0x4a, 0x24, 0x20, 0x01, 0x1a, 0x20, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07,
    0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07,
    0x07, 0x07, 0x07, 0x07, 0x32, 0x18, 0x0a, 0x16, 0x08, 0x01, 0x12, 0x10, 0x6d, 0x71, 0x74, 0x74, 0x2e, 0x65, 0x78, 0x61, 0x6d,
    0x70, 0x6c, 0x65, 0x2e, 0x6f, 0x72, 0x67, 0x28, 0x00, 0x3a, 0x1e, 0x1a, 0x0a, 0x48, 0x61, 0x6d, 0x76, 0x65, 0x6e, 0x74, 0x69,
    0x6f, 0x6e, 0x12, 0x10, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x3a,
    0x08, 0x1a, 0x03, 0x4f, 0x70, 0x73, 0x12, 0x01, 0x01, 0x42, 0x06, 0x48, 0x69, 0x7c, 0x42, 0x79, 0x65, 0x5a, 0x11, 0x78, 0x3a,
    0x64, 0x3d, 0x34, 0x2c, 0x6f, 0x3d, 0x35, 0x2c, 0x62, 0x3d, 0x31, 0x30, 0x30, 0x3a, 0x63, 0x4a, 0x10, 0x0a, 0x02, 0x48, 0x56,
    0x10, 0x01, 0x18, 0x10, 0x20, 0x02, 0x2a, 0x04, 0x01, 0x02, 0x03, 0x04, 0x52, 0x15, 0x0d, 0x40, 0xbd, 0xa9, 0x17, 0x15, 0x20,
    0xa0, 0xd1, 0xcd, 0x18, 0xfb, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01};

void test_flasher_encoded_profile_decodes()
{
    memset(slot, 0, sizeof(slot));
    memcpy(slot + FACTORY_PROFILE_HEADER_SIZE, kFlasherPayload, sizeof(kFlasherPayload));
    writeHeader(sizeof(kFlasherPayload));

    static meshtastic_FactoryProfile p;
    assertStatus(FactoryProfileStatus::OK, decode(p));
    TEST_ASSERT_EQUAL_STRING("Hamvention 2027", p.name);
    TEST_ASSERT_EQUAL_STRING("Ham Node", p.long_name);
    TEST_ASSERT_EQUAL_STRING("HAM", p.short_name);
    TEST_ASSERT_TRUE(p.config.lora.has_region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_RegionCode_US, p.config.lora.region);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, p.config.lora.modem_preset);
    TEST_ASSERT_EQUAL_UINT32(20, p.config.lora.channel_num);
    TEST_ASSERT_EQUAL_UINT32(4, p.config.lora.hop_limit);
    TEST_ASSERT_FALSE(p.config.lora.has_tx_enabled);
    TEST_ASSERT_TRUE(p.config.device.has_role);
    TEST_ASSERT_EQUAL(meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE, p.config.device.role);
    TEST_ASSERT_TRUE(p.config.security.is_managed);
    TEST_ASSERT_EQUAL_UINT32(1, p.config.security.admin_key_count);
    TEST_ASSERT_EQUAL_UINT8(7, p.config.security.admin_key[0].bytes[31]);
    TEST_ASSERT_TRUE(p.module_config.mqtt.enabled);
    TEST_ASSERT_EQUAL_STRING("mqtt.example.org", p.module_config.mqtt.address);
    TEST_ASSERT_TRUE(p.module_config.mqtt.has_encryption_enabled);
    TEST_ASSERT_FALSE(p.module_config.mqtt.encryption_enabled);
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
    TEST_ASSERT_TRUE(p.fixed_position.has_altitude);
    TEST_ASSERT_EQUAL_INT32(-5, p.fixed_position.altitude);

    // Merged onto defaults: the explicit false wins, and what the profile leaves out stays
    factoryProfileUseSlotForTest(slot);
    meshtastic_LocalConfig cfg = meshtastic_LocalConfig_init_zero;
    cfg.lora.tx_enabled = true;
    cfg.lora.sx126x_rx_boosted_gain = true;
    TEST_ASSERT_TRUE(factoryProfileMergeConfig(cfg, kAdminReachable));
    TEST_ASSERT_TRUE(cfg.lora.tx_enabled);
    TEST_ASSERT_TRUE(cfg.lora.sx126x_rx_boosted_gain);
    TEST_ASSERT_TRUE(cfg.lora.use_preset);
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, cfg.lora.modem_preset);
    meshtastic_LocalModuleConfig mod = meshtastic_LocalModuleConfig_init_zero;
    mod.mqtt.encryption_enabled = true;
    TEST_ASSERT_TRUE(factoryProfileMergeModuleConfig(mod));
    TEST_ASSERT_FALSE(mod.mqtt.encryption_enabled);
}

void setUp(void) {}

void tearDown(void)
{
    factoryProfileUseSlotForTest(nullptr);
}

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
    RUN_TEST(test_short_admin_key_rejected);
    RUN_TEST(test_managed_needs_admin_key_region_and_tx);
    RUN_TEST(test_managed_refused_where_owner_starts_licensed);
    RUN_TEST(test_weak_admin_keys_rejected);
    RUN_TEST(test_known_only_rebroadcast_rejected);
    RUN_TEST(test_router_roles_rejected_client_mute_accepted);
    RUN_TEST(test_deprecated_roles_rejected);
    RUN_TEST(test_node_info_interval_floor);
    RUN_TEST(test_unknown_enums_rejected);
    RUN_TEST(test_hop_limit_boundary);
    RUN_TEST(test_event_mode_bounds);
    RUN_TEST(test_event_mode_needs_region_and_transmit);
    RUN_TEST(test_frequency_slot_boundary);
    RUN_TEST(test_frequency_slot_without_region_rejected);
    RUN_TEST(test_preset_must_suit_region);
    RUN_TEST(test_region_without_preset_is_judged_on_long_fast);
    RUN_TEST(test_licensed_region_rejected);
    RUN_TEST(test_wide_lora_region_needs_a_wide_radio);
    RUN_TEST(test_bluetooth_pin_is_six_digits);
    RUN_TEST(test_channel_psk_lengths);
    RUN_TEST(test_zero_index_psk_rejected);
    RUN_TEST(test_primary_channel_named_admin_rejected);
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
    RUN_TEST(test_apply_channels_sets_roles_and_disables_the_rest);
    RUN_TEST(test_apply_channels_without_channels_keeps_table);
    RUN_TEST(test_apply_owner_only_overrides_set_names);
    RUN_TEST(test_embedded_merges_change_nothing_on_stock_image);
    RUN_TEST(test_merge_keeps_defaults_the_profile_omits);
    RUN_TEST(test_explicit_zero_settings_override_defaults);
    RUN_TEST(test_local_config_bytes_apply_every_profile_setting);
    RUN_TEST(test_settings_outside_the_profile_never_land);
    RUN_TEST(test_merge_profile_lists_replace_defaults);
    RUN_TEST(test_merge_sets_fixed_position_flag);
    RUN_TEST(test_fixed_position_altitude_only_when_set);
    RUN_TEST(test_every_section_shares_one_decision);
    RUN_TEST(test_build_with_its_own_settings_ignores_profiles);
    RUN_TEST(test_managed_left_off_where_no_admin_can_reach_it);
    RUN_TEST(test_lora_modem_survives_a_default_reset);
    RUN_TEST(test_profile_role_only_when_set);
    RUN_TEST(test_module_merge_leaves_unusable_mqtt_off);
    RUN_TEST(test_mqtt_usable_rules);
    RUN_TEST(test_mqtt_credentials_need_an_address);
    RUN_TEST(test_mqtt_default_server_only_on_its_own_ports);
    RUN_TEST(test_flasher_encoded_profile_decodes);
    exit(UNITY_END());
}

void loop() {}
}
