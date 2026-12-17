#include "FactoryProfile.h"
#include "DebugConfiguration.h"
#include "Default.h"
#include "MeshTypes.h"
#include "RadioInterface.h"
#include "configuration.h"
#include "meshUtils.h"
#include <ErriezCRC32.h>
#include <memory>
#include <new>
#include <pb_decode.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#if !(MESHTASTIC_EXCLUDE_PKI)
#include "CryptoEngine.h" // defines TEST_CURVE25519_FIELD_OPS, which makes Curve25519::isWeakPoint() public
#include <Curve25519.h>
#endif

namespace
{

struct FactoryProfileSlot {
    uint8_t header[FACTORY_PROFILE_HEADER_SIZE];
    uint8_t payload[FACTORY_PROFILE_PAYLOAD_MAX];
};
static_assert(sizeof(FactoryProfileSlot) == FACTORY_PROFILE_SLOT_SIZE, "slot must be exactly its declared size");

// Flashers locate this block by its magic and header, so it must stay contiguous and in flash.
__attribute__((used, aligned(4))) const FactoryProfileSlot factoryProfileSlot = {
    {'M',
     'e',
     's',
     'h',
     'F',
     'a',
     'c',
     't',
     'o',
     'r',
     'y',
     'P',
     'r',
     'o',
     'f',
     0, // magic
     FACTORY_PROFILE_HEADER_VERSION,
     0,
     FACTORY_PROFILE_HEADER_SIZE,
     0,
     0,
     0,
     0,
     0,
     0,
     0,
     0,
     0,
     0,
     0,
     0,
     0},
    {},
};

// The magic is kept masked so the comparison does not plant a second copy for a flasher to find.
const uint8_t kMagicMasked[FACTORY_PROFILE_MAGIC_LEN] = {0xe8, 0xc0, 0xd6, 0xcd, 0xe3, 0xc4, 0xc6, 0xd1,
                                                         0xca, 0xd7, 0xdc, 0xf5, 0xd7, 0xca, 0xc3, 0xa5};
constexpr uint8_t kMagicMask = 0xA5;

uint16_t readLe16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

uint32_t readLe32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool fail(char *errBuf, size_t errLen, const char *fmt, ...)
{
    if (errBuf && errLen) {
        va_list args;
        va_start(args, fmt);
        vsnprintf(errBuf, errLen, fmt, args);
        va_end(args);
    }
    return false;
}

bool isValidUtf8(const char *s, size_t bufSize)
{
    char copy[256];
    if (bufSize > sizeof(copy))
        return false;
    memcpy(copy, s, bufSize);
    return !sanitizeUtf8(copy, bufSize);
}

// A 2.4 GHz region needs one of these radio drivers; on any other build the radio would refuse it
#if defined(ARCH_PORTDUINO) || defined(USE_SX1280) || defined(USE_LR1120) || defined(USE_LR1121) || defined(USE_LR2021)
constexpr bool kBuildHasWideLora = true;
#else
constexpr bool kBuildHasWideLora = false;
#endif

#ifdef HAS_HAM_2M_ONLY
constexpr bool kOwnerLicensedByDefault = true; // installDefaultDeviceState() starts this hardware licensed
#else
constexpr bool kOwnerLicensedByDefault = false;
#endif

#if HAS_WIFI && __has_include(<WiFiClientSecure.h>)
constexpr bool kBuildHasMqttTls = true; // the same test MQTT.h uses for MQTT_SUPPORTS_TLS
#else
constexpr bool kBuildHasMqttTls = false;
#endif

constexpr uint32_t kMaxBluetoothPin = 999999; // the nRF52 stack only takes exactly six digits

// Same rules as RadioInterface's LoRa checks, without their side effects: that path records critical
// errors, notifies clients and moves the default-slot flags, and a profile is checked before the radio exists.
bool validateLora(const meshtastic_Config_LoRaConfig &lora, char *errBuf, size_t errLen)
{
    if (lora.region > _meshtastic_Config_LoRaConfig_RegionCode_MAX)
        return fail(errBuf, errLen, "lora.region %d unknown", lora.region);
    if (lora.modem_preset > _meshtastic_Config_LoRaConfig_ModemPreset_MAX)
        return fail(errBuf, errLen, "lora.modem_preset %d unknown", lora.modem_preset);
    if (lora.hop_limit > HOP_MAX)
        return fail(errBuf, errLen, "lora.hop_limit %u above %u", (unsigned)lora.hop_limit, (unsigned)HOP_MAX);
    // Every device flashed from the image would leave the region's band plan or airtime limit
    if (lora.override_duty_cycle)
        return fail(errBuf, errLen, "lora.override_duty_cycle not allowed in a profile");
    if (lora.override_frequency != 0.0f || lora.frequency_offset != 0.0f)
        return fail(errBuf, errLen, "lora frequency overrides not allowed in a profile");
    if (!lora.use_preset) {
        if (lora.spread_factor < LORA_SF_MIN || lora.spread_factor > LORA_SF_MAX)
            return fail(errBuf, errLen, "lora.spread_factor %u outside %u..%u", (unsigned)lora.spread_factor,
                        (unsigned)LORA_SF_MIN, (unsigned)LORA_SF_MAX);
        if (lora.coding_rate < LORA_CR_MIN || lora.coding_rate > LORA_CR_MAX)
            return fail(errBuf, errLen, "lora.coding_rate %u outside %u..%u", (unsigned)lora.coding_rate, (unsigned)LORA_CR_MIN,
                        (unsigned)LORA_CR_MAX);
        if (lora.bandwidth == 0)
            return fail(errBuf, errLen, "lora.bandwidth needed without a preset");
    }
    if (lora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET) {
        if (lora.channel_num != 0)
            return fail(errBuf, errLen, "lora.channel_num needs lora.region");
        return true;
    }
    const RegionInfo *region = getRegion(lora.region);
    if (region->code != lora.region)
        return fail(errBuf, errLen, "lora.region %d not supported by this firmware", lora.region);
    if (region->profile->licensedOnly && !kOwnerLicensedByDefault)
        return fail(errBuf, errLen, "lora.region %s is for licensed operators only", region->name);
    if (region->wideLora && !kBuildHasWideLora)
        return fail(errBuf, errLen, "lora.region %s needs a 2.4 GHz radio this build lacks", region->name);
    if (lora.use_preset && !region->supportsPreset(lora.modem_preset))
        return fail(errBuf, errLen, "lora.modem_preset %d not allowed in %s", lora.modem_preset, region->name);
    if (!lora.use_preset) {
        const float slotMHz = region->profile->spacing + region->profile->padding * 2 + bwCodeToKHz(lora.bandwidth) / 1000;
        if (region->freqEnd - region->freqStart < slotMHz)
            return fail(errBuf, errLen, "lora.bandwidth %u wider than %s", (unsigned)lora.bandwidth, region->name);
    }
    const uint32_t slots = RadioInterface::frequencySlotCount(lora);
    if (lora.channel_num > slots)
        return fail(errBuf, errLen, "lora.channel_num %u above the region's %u slots", (unsigned)lora.channel_num,
                    (unsigned)slots);
    return true;
}

bool isUsableAdminKey(const meshtastic_Config_SecurityConfig_admin_key_t &key)
{
#if !(MESHTASTIC_EXCLUDE_PKI)
    // CryptoEngine::setDHPublicKey() refuses these, so nobody could ever authenticate with the key
    return key.size == 32 && !Curve25519::isWeakPoint(key.bytes);
#else
    return key.size == 32;
#endif
}

bool validateConfig(const meshtastic_LocalConfig &c, char *errBuf, size_t errLen)
{
    if (c.version)
        return fail(errBuf, errLen, "config.version belongs to the firmware");
    if (c.has_device) {
        const auto role = c.device.role;
        if (role > _meshtastic_Config_DeviceConfig_Role_MAX)
            return fail(errBuf, errLen, "device.role %d unknown", role);
        // Same restriction userPrefs applies: these roles are not handed out by a shared image
        if (role == meshtastic_Config_DeviceConfig_Role_ROUTER || role == meshtastic_Config_DeviceConfig_Role_ROUTER_LATE ||
            role == meshtastic_Config_DeviceConfig_Role_LOST_AND_FOUND)
            return fail(errBuf, errLen, "device.role %d not allowed in a profile", role);
        if (c.device.rebroadcast_mode > _meshtastic_Config_DeviceConfig_RebroadcastMode_MAX)
            return fail(errBuf, errLen, "device.rebroadcast_mode %d unknown", c.device.rebroadcast_mode);
        if (c.device.node_info_broadcast_secs && c.device.node_info_broadcast_secs < min_node_info_broadcast_secs)
            return fail(errBuf, errLen, "device.node_info_broadcast_secs below %u", (unsigned)min_node_info_broadcast_secs);
        if (c.device.buzzer_mode > _meshtastic_Config_DeviceConfig_BuzzerMode_MAX)
            return fail(errBuf, errLen, "device.buzzer_mode %d unknown", c.device.buzzer_mode);
    }
    if (c.has_position && c.position.gps_mode > _meshtastic_Config_PositionConfig_GpsMode_MAX)
        return fail(errBuf, errLen, "position.gps_mode %d unknown", c.position.gps_mode);
    if (c.has_network && c.network.address_mode > _meshtastic_Config_NetworkConfig_AddressMode_MAX)
        return fail(errBuf, errLen, "network.address_mode %d unknown", c.network.address_mode);
    if (c.has_display) {
        if (c.display.units > _meshtastic_Config_DisplayConfig_DisplayUnits_MAX)
            return fail(errBuf, errLen, "display.units %d unknown", c.display.units);
        if (c.display.displaymode > _meshtastic_Config_DisplayConfig_DisplayMode_MAX)
            return fail(errBuf, errLen, "display.displaymode %d unknown", c.display.displaymode);
    }
    if (c.has_bluetooth) {
        if (c.bluetooth.mode > _meshtastic_Config_BluetoothConfig_PairingMode_MAX)
            return fail(errBuf, errLen, "bluetooth.mode %d unknown", c.bluetooth.mode);
        if (c.bluetooth.fixed_pin > kMaxBluetoothPin)
            return fail(errBuf, errLen, "bluetooth.fixed_pin %u is not six digits", (unsigned)c.bluetooth.fixed_pin);
    }
    if (c.has_lora && !validateLora(c.lora, errBuf, errLen))
        return false;
    if (c.has_security) {
        const auto &sec = c.security;
        // Every device flashed from one profile would share this identity
        if (sec.private_key.size || sec.public_key.size)
            return fail(errBuf, errLen, "security keys must not be in a profile");
        for (pb_size_t i = 0; i < sec.admin_key_count; i++) {
            if (sec.admin_key[i].size != 32)
                return fail(errBuf, errLen, "security.admin_key[%u] is %u bytes, not 32", (unsigned)i,
                            (unsigned)sec.admin_key[i].size);
            if (!isUsableAdminKey(sec.admin_key[i]))
                return fail(errBuf, errLen, "security.admin_key[%u] is not a usable public key", (unsigned)i);
        }
        if (sec.packet_signature_policy > _meshtastic_Config_SecurityConfig_PacketSignaturePolicy_MAX)
            return fail(errBuf, errLen, "security.packet_signature_policy %d unknown", sec.packet_signature_policy);
        if (sec.is_managed) {
            // Managed mode refuses local admin, so remote PKI admin must work from the first boot
#if MESHTASTIC_EXCLUDE_PKI
            return fail(errBuf, errLen, "security.is_managed needs PKI, which this build leaves out");
#endif
            if (sec.admin_key_count == 0)
                return fail(errBuf, errLen, "security.is_managed needs an admin key");
            // No region means no key pair and no radio; no TX means no session passkey for the admin
            if (!c.has_lora || c.lora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET)
                return fail(errBuf, errLen, "security.is_managed needs lora.region");
            if (!c.lora.tx_enabled)
                return fail(errBuf, errLen, "security.is_managed needs lora.tx_enabled");
        }
    }
    return true;
}

bool validateModuleConfig(const meshtastic_LocalModuleConfig &m, char *errBuf, size_t errLen)
{
    if (m.version)
        return fail(errBuf, errLen, "module_config.version belongs to the firmware");
    return true;
}

bool validateChannels(const meshtastic_FactoryProfile &p, char *errBuf, size_t errLen)
{
    for (pb_size_t i = 0; i < p.channels_count; i++) {
        const auto &ch = p.channels[i];
        const auto pskLen = ch.psk.size;
        // Encryption off (no key, or the one-byte index 0) needs a licensed owner, which a profile can't set
        if (pskLen != 1 && pskLen != 16 && pskLen != 32)
            return fail(errBuf, errLen, "channels[%u].psk is %u bytes; must be 1, 16 or 32", (unsigned)i, (unsigned)pskLen);
        if (pskLen == 1 && ch.psk.bytes[0] == 0)
            return fail(errBuf, errLen, "channels[%u].psk index 0 turns encryption off", (unsigned)i);
        if (!isValidUtf8(ch.name, sizeof(ch.name)))
            return fail(errBuf, errLen, "channels[%u].name is not UTF-8", (unsigned)i);
        if (ch.has_module_settings && ch.module_settings.position_precision > 32)
            return fail(errBuf, errLen, "channels[%u].position_precision %u above 32", (unsigned)i,
                        (unsigned)ch.module_settings.position_precision);
    }
    return true;
}

// FirmwareEdition 16 to 126 are events and 127 is the DIY catch-all; below 16 are project editions
constexpr meshtastic_FirmwareEdition kFirstEventEdition = meshtastic_FirmwareEdition_OPEN_SAUCE;

bool validateEventMode(const meshtastic_FactoryProfile_EventMode &e, char *errBuf, size_t errLen)
{
    if (e.has_hop_limit && e.hop_limit > HOP_MAX)
        return fail(errBuf, errLen, "event_mode.hop_limit %u above %u", (unsigned)e.hop_limit, (unsigned)HOP_MAX);
    if (e.edition < kFirstEventEdition || e.edition > _meshtastic_FirmwareEdition_MAX)
        return fail(errBuf, errLen, "event_mode.edition %d is not an event edition", e.edition);
    return true;
}

bool validateSplash(const meshtastic_FactoryProfile_OemSplash &s, char *errBuf, size_t errLen)
{
    if (s.font_size > _meshtastic_FactoryProfile_OemSplash_FontSize_MAX)
        return fail(errBuf, errLen, "splash.font_size %d unknown", s.font_size);
    if (!isValidUtf8(s.text, sizeof(s.text)))
        return fail(errBuf, errLen, "splash.text is not UTF-8");
    const bool noImage = s.image_width == 0 && s.image_height == 0 && s.image_xbm.size == 0;
    if (noImage)
        return true;
    if (s.image_width < 1 || s.image_width > 128 || s.image_height < 1 || s.image_height > 64)
        return fail(errBuf, errLen, "splash image %ux%u outside 1x1..128x64", (unsigned)s.image_width, (unsigned)s.image_height);
    const size_t expected = (size_t)((s.image_width + 7) / 8) * s.image_height;
    if (s.image_xbm.size != expected)
        return fail(errBuf, errLen, "splash image is %u bytes, %ux%u needs %u", (unsigned)s.image_xbm.size,
                    (unsigned)s.image_width, (unsigned)s.image_height, (unsigned)expected);
    return true;
}

// Stock defaults whose value isn't the proto zero, so a profile is judged as the device will run it
void prefillStockDefaults(meshtastic_FactoryProfile &p)
{
    p.has_config = true;
    p.config.has_lora = true;
#ifdef USERPREFS_LORACONFIG_USE_PRESET
    p.config.lora.use_preset = USERPREFS_LORACONFIG_USE_PRESET;
#else
    p.config.lora.use_preset = true;
#endif
    p.config.lora.tx_enabled = true;
}

std::unique_ptr<meshtastic_FactoryProfile> newProfile()
{
    // Kept off the stack: the struct is several KB
    std::unique_ptr<meshtastic_FactoryProfile> p(new (std::nothrow) meshtastic_FactoryProfile());
    if (p)
        *p = meshtastic_FactoryProfile_init_zero;
    return p;
}

// Header, length and CRC. On OK `len` is the payload length.
FactoryProfileStatus checkFraming(const uint8_t *slot, size_t slotLen, uint32_t &len, char *errBuf, size_t errLen)
{
    if (!slot || slotLen < FACTORY_PROFILE_HEADER_SIZE) {
        fail(errBuf, errLen, "slot smaller than its header");
        return FactoryProfileStatus::BAD_HEADER;
    }
    for (size_t i = 0; i < FACTORY_PROFILE_MAGIC_LEN; i++) {
        if (slot[i] != (uint8_t)(kMagicMasked[i] ^ kMagicMask)) {
            fail(errBuf, errLen, "bad magic");
            return FactoryProfileStatus::BAD_HEADER;
        }
    }
    if (readLe16(slot + 16) != FACTORY_PROFILE_HEADER_VERSION || readLe16(slot + 18) != FACTORY_PROFILE_HEADER_SIZE) {
        fail(errBuf, errLen, "header version %u size %u", (unsigned)readLe16(slot + 16), (unsigned)readLe16(slot + 18));
        return FactoryProfileStatus::BAD_HEADER;
    }
    len = readLe32(slot + 20);
    if (len == 0)
        return FactoryProfileStatus::EMPTY;
    if (len > slotLen - FACTORY_PROFILE_HEADER_SIZE || len > FACTORY_PROFILE_PAYLOAD_MAX) {
        fail(errBuf, errLen, "payload length %u beyond slot", (unsigned)len);
        return FactoryProfileStatus::BAD_LENGTH;
    }
    const uint32_t crc = crc32Buffer(slot + FACTORY_PROFILE_HEADER_SIZE, len);
    if (crc != readLe32(slot + 24)) {
        fail(errBuf, errLen, "crc 0x%08x != 0x%08x", (unsigned)crc, (unsigned)readLe32(slot + 24));
        return FactoryProfileStatus::BAD_CRC;
    }
    return FactoryProfileStatus::OK;
}

bool decodePayload(const uint8_t *slot, uint32_t len, meshtastic_FactoryProfile &profile, bool mergeOntoExisting, char *errBuf,
                   size_t errLen)
{
    pb_istream_t stream = pb_istream_from_buffer(slot + FACTORY_PROFILE_HEADER_SIZE, len);
    const bool ok = mergeOntoExisting ? pb_decode_ex(&stream, &meshtastic_FactoryProfile_msg, &profile, PB_DECODE_NOINIT)
                                      : pb_decode(&stream, &meshtastic_FactoryProfile_msg, &profile);
    if (!ok)
        fail(errBuf, errLen, "%s", PB_GET_ERROR(&stream));
    return ok;
}

// The one accept/reject decision: the slot's own bytes over the stock defaults, never device state or a
// caller's prefill, so every section of a profile is applied or none is.
FactoryProfileStatus checkSlot(const uint8_t *slot, size_t slotLen, uint32_t &len, char *errBuf, size_t errLen)
{
    const auto framing = checkFraming(slot, slotLen, len, errBuf, errLen);
    if (framing != FactoryProfileStatus::OK)
        return framing;
    auto judged = newProfile();
    if (!judged) {
        fail(errBuf, errLen, "out of memory");
        return FactoryProfileStatus::DECODE_FAILED;
    }
    prefillStockDefaults(*judged);
    if (!decodePayload(slot, len, *judged, true, errBuf, errLen))
        return FactoryProfileStatus::DECODE_FAILED;
    if (judged->version == 0 || judged->version > FACTORY_PROFILE_FORMAT_VERSION) {
        fail(errBuf, errLen, "version %u", (unsigned)judged->version);
        return FactoryProfileStatus::UNSUPPORTED_VERSION;
    }
    if (!factoryProfileValidate(*judged, errBuf, errLen))
        return FactoryProfileStatus::INVALID_VALUE;
    return FactoryProfileStatus::OK;
}

const uint8_t *slotOverride = nullptr;
enum class Verdict : uint8_t { UNKNOWN, ACCEPTED, NONE };
Verdict verdict = Verdict::UNKNOWN;
const meshtastic_FactoryProfile_OemSplash *cachedSplash = nullptr;
bool splashLoaded = false;

const uint8_t *activeSlot()
{
    return slotOverride ? slotOverride : factoryProfileEmbeddedSlot();
}

// Decide once per boot; the slot is in flash and never changes under us.
bool slotAccepted(uint32_t &len)
{
    const uint8_t *slot = activeSlot();
    len = readLe32(slot + 20);
    if (verdict == Verdict::UNKNOWN) {
        verdict = Verdict::NONE;
        if (len != 0) { // the common case, a stock image, needs no work and no log
            char err[96] = "";
            const auto status = checkSlot(slot, FACTORY_PROFILE_SLOT_SIZE, len, err, sizeof(err));
            if (status == FactoryProfileStatus::OK)
                verdict = Verdict::ACCEPTED;
            else
                LOG_ERROR("Factory profile ignored: %s %s", factoryProfileStatusName(status), err);
        }
    }
    return verdict == Verdict::ACCEPTED;
}

// Decode the accepted profile onto a heap profile prepared by `prefill`.
template <typename Prefill> std::unique_ptr<meshtastic_FactoryProfile> decodeAccepted(Prefill prefill)
{
    uint32_t len = 0;
    if (!slotAccepted(len))
        return nullptr;
    auto profile = newProfile();
    if (!profile)
        return nullptr;
    prefill(*profile);
    char err[96] = "";
    if (!decodePayload(activeSlot(), len, *profile, true, err, sizeof(err))) {
        // Unreachable while every prefill starts its lists empty: these bytes already decoded once
        LOG_ERROR("Factory profile ignored: %s", err);
        return nullptr;
    }
    return profile;
}

// A list the profile carries replaces the default one; one it leaves out keeps the default.
template <typename Item, size_t N>
void keepDefaultList(pb_size_t &count, Item (&items)[N], pb_size_t defaultCount, const Item (&defaults)[N])
{
    if (count == 0) {
        count = defaultCount;
        memcpy(items, defaults, sizeof(items));
    }
}

void clearConfigLists(meshtastic_LocalConfig &c)
{
    c.security.admin_key_count = 0;
    c.lora.ignore_incoming_count = 0;
    c.power.ocv_count = 0;
}

} // namespace

const char *factoryProfileStatusName(FactoryProfileStatus status)
{
    switch (status) {
    case FactoryProfileStatus::OK:
        return "OK";
    case FactoryProfileStatus::EMPTY:
        return "EMPTY";
    case FactoryProfileStatus::BAD_HEADER:
        return "BAD_HEADER";
    case FactoryProfileStatus::BAD_LENGTH:
        return "BAD_LENGTH";
    case FactoryProfileStatus::BAD_CRC:
        return "BAD_CRC";
    case FactoryProfileStatus::DECODE_FAILED:
        return "DECODE_FAILED";
    case FactoryProfileStatus::UNSUPPORTED_VERSION:
        return "UNSUPPORTED_VERSION";
    case FactoryProfileStatus::INVALID_VALUE:
        return "INVALID_VALUE";
    }
    return "UNKNOWN";
}

bool factoryProfileValidate(const meshtastic_FactoryProfile &p, char *errBuf, size_t errLen)
{
    if (!isValidUtf8(p.name, sizeof(p.name)) || !isValidUtf8(p.long_name, sizeof(p.long_name)) ||
        !isValidUtf8(p.short_name, sizeof(p.short_name)) || !isValidUtf8(p.canned_messages, sizeof(p.canned_messages)) ||
        !isValidUtf8(p.ringtone, sizeof(p.ringtone)))
        return fail(errBuf, errLen, "a name, canned message or ringtone is not UTF-8");
    if (p.has_fixed_position) {
        const auto &pos = p.fixed_position;
        if (pos.latitude_i < -900000000 || pos.latitude_i > 900000000 || pos.longitude_i < -1800000000 ||
            pos.longitude_i > 1800000000)
            return fail(errBuf, errLen, "fixed_position %d,%d out of range", (int)pos.latitude_i, (int)pos.longitude_i);
    }
    if (p.has_config && !validateConfig(p.config, errBuf, errLen))
        return false;
    if (p.has_module_config && !validateModuleConfig(p.module_config, errBuf, errLen))
        return false;
    if (!validateChannels(p, errBuf, errLen))
        return false;
    if (p.has_splash && !validateSplash(p.splash, errBuf, errLen))
        return false;
    if (p.has_event_mode && !validateEventMode(p.event_mode, errBuf, errLen))
        return false;
    return true;
}

FactoryProfileStatus factoryProfileDecode(const uint8_t *slot, size_t slotLen, meshtastic_FactoryProfile &profile,
                                          bool mergeOntoExisting, char *errBuf, size_t errLen)
{
    uint32_t len = 0;
    const auto status = checkSlot(slot, slotLen, len, errBuf, errLen);
    if (status != FactoryProfileStatus::OK)
        return status;
    if (!decodePayload(slot, len, profile, mergeOntoExisting, errBuf, errLen))
        return FactoryProfileStatus::DECODE_FAILED;
    return FactoryProfileStatus::OK;
}

void factoryProfileApplyChannels(const meshtastic_FactoryProfile &profile, meshtastic_ChannelFile &channelFile)
{
    if (profile.channels_count == 0)
        return;
    const pb_size_t capacity = sizeof(channelFile.channels) / sizeof(channelFile.channels[0]);
    channelFile.channels_count = capacity;
    for (pb_size_t i = 0; i < capacity; i++) {
        meshtastic_Channel &ch = channelFile.channels[i];
        ch = meshtastic_Channel_init_zero;
        ch.index = i;
        if (i < profile.channels_count) {
            ch.has_settings = true;
            ch.settings = profile.channels[i];
            ch.role = i == 0 ? meshtastic_Channel_Role_PRIMARY : meshtastic_Channel_Role_SECONDARY;
        } else {
            ch.role = meshtastic_Channel_Role_DISABLED;
        }
    }
}

void factoryProfileApplyOwner(const meshtastic_FactoryProfile &profile, meshtastic_User &owner)
{
    if (profile.long_name[0]) {
        strncpy(owner.long_name, profile.long_name, sizeof(owner.long_name) - 1);
        owner.long_name[sizeof(owner.long_name) - 1] = '\0';
    }
    if (profile.short_name[0]) {
        strncpy(owner.short_name, profile.short_name, sizeof(owner.short_name) - 1);
        owner.short_name[sizeof(owner.short_name) - 1] = '\0';
    }
}

const uint8_t *factoryProfileEmbeddedSlot()
{
    const uint8_t *p = reinterpret_cast<const uint8_t *>(&factoryProfileSlot);
    // The compiler knows the slot's initial contents; stop it folding reads of bytes a flasher rewrites
    asm volatile("" : "+r"(p));
    return p;
}

bool factoryProfileMergeConfig(meshtastic_LocalConfig &config)
{
    auto profile = decodeAccepted([&](meshtastic_FactoryProfile &p) {
        p.has_config = true;
        p.config = config;
        clearConfigLists(p.config);
    });
    if (!profile)
        return false;
    auto &merged = profile->config;
    keepDefaultList(merged.security.admin_key_count, merged.security.admin_key, config.security.admin_key_count,
                    config.security.admin_key);
    keepDefaultList(merged.lora.ignore_incoming_count, merged.lora.ignore_incoming, config.lora.ignore_incoming_count,
                    config.lora.ignore_incoming);
    keepDefaultList(merged.power.ocv_count, merged.power.ocv, config.power.ocv_count, config.power.ocv);
    // The device's identity and the persistence stamp are never the profile's
    merged.version = config.version;
    merged.security.private_key = config.security.private_key;
    merged.security.public_key = config.security.public_key;
    if (profile->has_fixed_position) {
        merged.has_position = true;
        merged.position.fixed_position = true;
    }
#if MESHTASTIC_EXCLUDE_PKI || MESHTASTIC_EXCLUDE_XEDDSA
    // As on a client's set-config: a build without signing must not report a policy it can't enforce
    merged.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE;
#endif
    config = merged;
    LOG_INFO("Factory profile '%s' config applied", profile->name);
    return true;
}

bool factoryProfileMergeLoraModem(meshtastic_Config_LoRaConfig &lora)
{
    auto profile = decodeAccepted([&](meshtastic_FactoryProfile &p) {
        p.has_config = true;
        p.config.has_lora = true;
        p.config.lora = lora;
        p.config.lora.ignore_incoming_count = 0;
    });
    if (!profile)
        return false;
    const auto &m = profile->config.lora;
    // Exactly the fields Channels::initDefaultLoraConfig() resets
    lora.use_preset = m.use_preset;
    lora.modem_preset = m.modem_preset;
    lora.bandwidth = m.bandwidth;
    lora.spread_factor = m.spread_factor;
    lora.coding_rate = m.coding_rate;
    lora.tx_power = m.tx_power;
    lora.channel_num = m.channel_num;
    return true;
}

bool factoryProfileMergeModuleConfig(meshtastic_LocalModuleConfig &moduleConfig)
{
    auto profile = decodeAccepted([&](meshtastic_FactoryProfile &p) {
        p.has_module_config = true;
        p.module_config = moduleConfig;
        p.module_config.mesh_beacon.broadcast_targets_count = 0;
        p.module_config.remote_hardware.available_pins_count = 0;
    });
    if (!profile)
        return false;
    auto &merged = profile->module_config;
    keepDefaultList(merged.mesh_beacon.broadcast_targets_count, merged.mesh_beacon.broadcast_targets,
                    moduleConfig.mesh_beacon.broadcast_targets_count, moduleConfig.mesh_beacon.broadcast_targets);
    keepDefaultList(merged.remote_hardware.available_pins_count, merged.remote_hardware.available_pins,
                    moduleConfig.remote_hardware.available_pins_count, moduleConfig.remote_hardware.available_pins);
    merged.version = moduleConfig.version;
    if (!factoryProfileMqttUsable(merged.mqtt)) {
        // A client's set-config is refused the same way; never send the credentials in the clear
        LOG_WARN("Factory profile MQTT left off: this build can't run it as configured");
        merged.mqtt.enabled = false;
    }
    moduleConfig = merged;
    LOG_INFO("Factory profile '%s' module config applied", profile->name);
    return true;
}

bool factoryProfileMqttUsable(const meshtastic_ModuleConfig_MQTTConfig &mqtt)
{
    if (!mqtt.enabled || mqtt.proxy_to_client_enabled)
        return true;
    return HAS_NETWORKING && (!mqtt.tls_enabled || kBuildHasMqttTls);
}

bool factoryProfileRole(meshtastic_Config_DeviceConfig_Role &role)
{
    // Out-of-range start value, so a role the profile sets explicitly (even CLIENT, 0) shows up
    const auto unset = (meshtastic_Config_DeviceConfig_Role)(_meshtastic_Config_DeviceConfig_Role_MAX + 1);
    auto profile = decodeAccepted([&](meshtastic_FactoryProfile &p) {
        p.has_config = true;
        p.config.device.role = unset;
    });
    if (!profile || profile->config.device.role == unset)
        return false;
    role = profile->config.device.role;
    return true;
}

bool factoryProfileMergeChannels(meshtastic_ChannelFile &channelFile)
{
    auto profile = decodeAccepted([](meshtastic_FactoryProfile &) {});
    if (!profile || profile->channels_count == 0)
        return false;
    factoryProfileApplyChannels(*profile, channelFile);
    LOG_INFO("Factory profile '%s' installed %u channels", profile->name, (unsigned)profile->channels_count);
    return true;
}

bool factoryProfileMergeOwner(meshtastic_User &owner)
{
    auto profile = decodeAccepted([](meshtastic_FactoryProfile &) {});
    if (!profile || (!profile->long_name[0] && !profile->short_name[0]))
        return false;
    factoryProfileApplyOwner(*profile, owner);
    return true;
}

namespace
{
bool copyProfileString(const char *src, char *buf, size_t bufSize)
{
    if (!src[0] || !bufSize)
        return false;
    strncpy(buf, src, bufSize - 1);
    buf[bufSize - 1] = '\0';
    return true;
}
} // namespace

bool factoryProfileCannedMessages(char *buf, size_t bufSize)
{
    auto profile = decodeAccepted([](meshtastic_FactoryProfile &) {});
    return profile && copyProfileString(profile->canned_messages, buf, bufSize);
}

bool factoryProfileRingtone(char *buf, size_t bufSize)
{
    auto profile = decodeAccepted([](meshtastic_FactoryProfile &) {});
    return profile && copyProfileString(profile->ringtone, buf, bufSize);
}

bool factoryProfileFixedPosition(meshtastic_Position &pos)
{
    auto profile = decodeAccepted([](meshtastic_FactoryProfile &) {});
    if (!profile || !profile->has_fixed_position)
        return false;
    pos.latitude_i = profile->fixed_position.latitude_i;
    pos.has_latitude_i = true;
    pos.longitude_i = profile->fixed_position.longitude_i;
    pos.has_longitude_i = true;
    pos.altitude = profile->fixed_position.altitude;
    pos.has_altitude = profile->fixed_position.has_altitude;
    return true;
}

bool factoryProfileEventMode(meshtastic_FactoryProfile_EventMode &eventMode)
{
    auto profile = decodeAccepted([](meshtastic_FactoryProfile &) {});
    if (!profile || !profile->has_event_mode)
        return false;
    eventMode = profile->event_mode;
    LOG_INFO("Factory profile '%s' turns on event mode", profile->name);
    return true;
}

bool factoryProfileHasSplash(const meshtastic_FactoryProfile &profile)
{
    return profile.has_splash && (profile.splash.text[0] != '\0' || profile.splash.image_xbm.size > 0);
}

const meshtastic_FactoryProfile_OemSplash *factoryProfileSplash()
{
    // The boot screen asks on every frame: decode once and keep only the splash (about 1 KB)
    if (!splashLoaded) {
        splashLoaded = true;
        auto profile = decodeAccepted([](meshtastic_FactoryProfile &) {});
        if (profile && factoryProfileHasSplash(*profile))
            cachedSplash = new (std::nothrow) meshtastic_FactoryProfile_OemSplash(profile->splash);
    }
    return cachedSplash;
}

#ifdef PIO_UNIT_TESTING
void factoryProfileUseSlotForTest(const uint8_t *slot)
{
    slotOverride = slot;
    verdict = Verdict::UNKNOWN;
    delete cachedSplash;
    cachedSplash = nullptr;
    splashLoaded = false;
}
#endif
