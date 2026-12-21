#include "FactoryProfile.h"
#include "Channels.h"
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
#include <stdlib.h>
#include <string.h>
#if !(MESHTASTIC_EXCLUDE_PKI)
#include "CryptoEngine.h" // defines TEST_CURVE25519_FIELD_OPS, which makes Curve25519::isWeakPoint() public
#include <Curve25519.h>
#endif

#if !MESHTASTIC_EXCLUDE_FACTORY_PROFILE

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

// Profiles are judged against stock defaults, so a build compiling its own LoRa, TX lock, admin keys, managed mode,
// MQTT login, rebroadcast mode or primary channel takes none: NodeDB re-applies some every boot, others block admin
#if defined(USERPREFS_CONFIG_LORA_REGION) || defined(USERPREFS_LORACONFIG_MODEM_PRESET) ||                                       \
    defined(USERPREFS_LORACONFIG_CHANNEL_NUM) || defined(USERPREFS_LORACONFIG_USE_PRESET) ||                                     \
    (defined(USERPREFS_LORA_TX_DISABLED) && USERPREFS_LORA_TX_DISABLED)
#define FACTORY_PROFILE_BUILD_SETS_RADIO 1
#endif
#if defined(USERPREFS_LORACONFIG_BANDWIDTH) || defined(USERPREFS_LORACONFIG_SPREAD_FACTOR) ||                                    \
    defined(USERPREFS_LORACONFIG_CODING_RATE) || defined(USERPREFS_LORACONFIG_OVERRIDE_FREQUENCY) ||                             \
    defined(USERPREFS_LORACONFIG_TX_POWER)
#define FACTORY_PROFILE_BUILD_SETS_MODEM 1
#endif
#if defined(USERPREFS_CONFIG_LORA_IGNORE_MQTT) || defined(USERPREFS_CONFIG_LORA_CONFIG_OK_TO_MQTT)
#define FACTORY_PROFILE_BUILD_SETS_MQTT_FLAGS 1
#endif
#if defined(USERPREFS_USE_ADMIN_KEY_0) || defined(USERPREFS_USE_ADMIN_KEY_1) || defined(USERPREFS_USE_ADMIN_KEY_2) ||            \
    (defined(USERPREFS_CONFIG_SECURITY_IS_MANAGED) && USERPREFS_CONFIG_SECURITY_IS_MANAGED)
#define FACTORY_PROFILE_BUILD_SETS_ADMIN 1
#endif
#if defined(USERPREFS_MQTT_USERNAME) || defined(USERPREFS_MQTT_PASSWORD) || defined(USERPREFS_CONFIG_DEVICE_REBROADCAST_MODE) || \
    defined(USERPREFS_CHANNEL_0_PSK)
#define FACTORY_PROFILE_BUILD_SETS_MESH 1
#endif
#if defined(FACTORY_PROFILE_BUILD_SETS_RADIO) || defined(FACTORY_PROFILE_BUILD_SETS_MODEM) ||                                    \
    defined(FACTORY_PROFILE_BUILD_SETS_MQTT_FLAGS) || defined(FACTORY_PROFILE_BUILD_SETS_ADMIN) ||                               \
    defined(FACTORY_PROFILE_BUILD_SETS_MESH)
constexpr bool kBuildCompilesOwnSettings = true;
#else
constexpr bool kBuildCompilesOwnSettings = false;
#endif

// Copy a setting the profile carries onto `dst`; strings need the same buffer size on both sides.
template <typename T> void assign(T &dst, const T &src)
{
    dst = src;
}

template <size_t N> void assign(char (&dst)[N], const char (&src)[N])
{
    memcpy(dst, src, N);
}

#define PROFILE_SET(dst, src, field)                                                                                             \
    do {                                                                                                                         \
        if ((src).has_##field)                                                                                                   \
            assign((dst).field, (src).field);                                                                                    \
    } while (0)

// The modem settings: exactly the profile's settings that Channels::initDefaultLoraConfig() resets.
void applyModem(const meshtastic_FactoryProfile_ConfigDefaults_LoRa &src, meshtastic_Config_LoRaConfig &dst)
{
    if (src.has_modem_preset)
        dst.use_preset = true; // a profile picks a preset, never a custom modem
    PROFILE_SET(dst, src, modem_preset);
    PROFILE_SET(dst, src, tx_power);
    PROFILE_SET(dst, src, channel_num);
}

void applyLora(const meshtastic_FactoryProfile_ConfigDefaults_LoRa &src, meshtastic_Config_LoRaConfig &dst)
{
    applyModem(src, dst);
    PROFILE_SET(dst, src, region);
    PROFILE_SET(dst, src, hop_limit);
    PROFILE_SET(dst, src, tx_enabled);
    PROFILE_SET(dst, src, ignore_mqtt);
    PROFILE_SET(dst, src, config_ok_to_mqtt);
}

void applyConfig(const meshtastic_FactoryProfile_ConfigDefaults &src, meshtastic_LocalConfig &dst)
{
    if (src.has_device) {
        dst.has_device = true;
        PROFILE_SET(dst.device, src.device, role);
        PROFILE_SET(dst.device, src.device, rebroadcast_mode);
        PROFILE_SET(dst.device, src.device, node_info_broadcast_secs);
        PROFILE_SET(dst.device, src.device, tzdef);
    }
    if (src.has_position) {
        dst.has_position = true;
        PROFILE_SET(dst.position, src.position, position_broadcast_secs);
        PROFILE_SET(dst.position, src.position, position_broadcast_smart_enabled);
        PROFILE_SET(dst.position, src.position, gps_mode);
    }
    if (src.has_network) {
        dst.has_network = true;
        PROFILE_SET(dst.network, src.network, wifi_enabled);
        PROFILE_SET(dst.network, src.network, wifi_ssid);
        PROFILE_SET(dst.network, src.network, wifi_psk);
    }
    if (src.has_lora) {
        dst.has_lora = true;
        applyLora(src.lora, dst.lora);
    }
    if (src.has_bluetooth) {
        dst.has_bluetooth = true;
        PROFILE_SET(dst.bluetooth, src.bluetooth, mode);
        PROFILE_SET(dst.bluetooth, src.bluetooth, fixed_pin);
    }
    if (src.has_security) {
        dst.has_security = true;
        const auto &sec = src.security;
        static_assert(sizeof(dst.security.admin_key) == sizeof(sec.admin_key), "admin key lists differ");
        // An empty list is an absent one on the wire, so it keeps the default keys
        if (sec.admin_key_count) {
            // AdminKeys trusts every 32-byte slot, so a default key left past the list would keep its access
            memset(dst.security.admin_key, 0, sizeof(dst.security.admin_key));
            dst.security.admin_key_count = sec.admin_key_count;
            for (pb_size_t i = 0; i < sec.admin_key_count; i++) {
                dst.security.admin_key[i].size = sec.admin_key[i].size;
                memcpy(dst.security.admin_key[i].bytes, sec.admin_key[i].bytes, sizeof(dst.security.admin_key[i].bytes));
            }
        }
        PROFILE_SET(dst.security, sec, is_managed);
    }
}

void applyModuleConfig(const meshtastic_FactoryProfile_ModuleConfigDefaults &src, meshtastic_LocalModuleConfig &dst)
{
    if (src.has_mqtt) {
        dst.has_mqtt = true;
        PROFILE_SET(dst.mqtt, src.mqtt, enabled);
        PROFILE_SET(dst.mqtt, src.mqtt, address);
        PROFILE_SET(dst.mqtt, src.mqtt, username);
        PROFILE_SET(dst.mqtt, src.mqtt, password);
        PROFILE_SET(dst.mqtt, src.mqtt, encryption_enabled);
        PROFILE_SET(dst.mqtt, src.mqtt, tls_enabled);
        PROFILE_SET(dst.mqtt, src.mqtt, root);
    }
}

#undef PROFILE_SET

// The radio as a stock device runs it (NodeDB and Channels defaults) with the profile's LoRa settings on top.
meshtastic_Config_LoRaConfig judgedLora(const meshtastic_FactoryProfile_ConfigDefaults &c)
{
    meshtastic_Config_LoRaConfig lora = meshtastic_Config_LoRaConfig_init_zero;
    lora.use_preset = true;
    lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    lora.tx_enabled = true;
    if (c.has_lora)
        applyLora(c.lora, lora);
    return lora;
}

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
    if (!region->supportsPreset(lora.modem_preset))
        return fail(errBuf, errLen, "lora.modem_preset %d not allowed in %s", lora.modem_preset, region->name);
    const uint32_t slots = RadioInterface::frequencySlotCount(lora);
    if (lora.channel_num > slots)
        return fail(errBuf, errLen, "lora.channel_num %u above the region's %u slots", (unsigned)lora.channel_num,
                    (unsigned)slots);
    return true;
}

bool isUsableAdminKey(const meshtastic_FactoryProfile_ConfigDefaults_Security_admin_key_t &key)
{
#if !(MESHTASTIC_EXCLUDE_PKI)
    // CryptoEngine::setDHPublicKey() refuses these, so nobody could ever authenticate with the key
    return key.size == 32 && !Curve25519::isWeakPoint(key.bytes);
#else
    return key.size == 32;
#endif
}

bool validateConfig(const meshtastic_FactoryProfile_ConfigDefaults &c, char *errBuf, size_t errLen)
{
    if (c.has_device) {
        const auto &d = c.device;
        if (d.has_role) {
            if (d.role > _meshtastic_Config_DeviceConfig_Role_MAX)
                return fail(errBuf, errLen, "device.role %d unknown", d.role);
            // Same restriction userPrefs applies: these roles are not handed out by a shared image
            if (d.role == meshtastic_Config_DeviceConfig_Role_ROUTER ||
                d.role == meshtastic_Config_DeviceConfig_Role_ROUTER_LATE ||
                d.role == meshtastic_Config_DeviceConfig_Role_LOST_AND_FOUND)
                return fail(errBuf, errLen, "device.role %d not allowed in a profile", d.role);
            // Deprecated: AdminModule turns these into CLIENT, so no client can set them either
            if (d.role == meshtastic_Config_DeviceConfig_Role_ROUTER_CLIENT ||
                d.role == meshtastic_Config_DeviceConfig_Role_REPEATER)
                return fail(errBuf, errLen, "device.role %d is deprecated", d.role);
        }
        if (d.has_rebroadcast_mode && d.rebroadcast_mode > _meshtastic_Config_DeviceConfig_RebroadcastMode_MAX)
            return fail(errBuf, errLen, "device.rebroadcast_mode %d unknown", d.rebroadcast_mode);
        // KNOWN_ONLY drops every sender the NodeDB lacks before decoding, the phone (sender 0) included,
        // and a new device knows nobody: it would hear no one and take no config
        if (d.has_rebroadcast_mode && d.rebroadcast_mode == meshtastic_Config_DeviceConfig_RebroadcastMode_KNOWN_ONLY)
            return fail(errBuf, errLen, "device.rebroadcast_mode KNOWN_ONLY would leave a new device deaf");
        if (d.has_node_info_broadcast_secs && d.node_info_broadcast_secs &&
            d.node_info_broadcast_secs < min_node_info_broadcast_secs)
            return fail(errBuf, errLen, "device.node_info_broadcast_secs below %u", (unsigned)min_node_info_broadcast_secs);
    }
    if (c.has_position && c.position.has_gps_mode && c.position.gps_mode > _meshtastic_Config_PositionConfig_GpsMode_MAX)
        return fail(errBuf, errLen, "position.gps_mode %d unknown", c.position.gps_mode);
    if (c.has_bluetooth) {
        if (c.bluetooth.has_mode && c.bluetooth.mode > _meshtastic_Config_BluetoothConfig_PairingMode_MAX)
            return fail(errBuf, errLen, "bluetooth.mode %d unknown", c.bluetooth.mode);
        if (c.bluetooth.has_fixed_pin && c.bluetooth.fixed_pin > kMaxBluetoothPin)
            return fail(errBuf, errLen, "bluetooth.fixed_pin %u is not six digits", (unsigned)c.bluetooth.fixed_pin);
    }
    const meshtastic_Config_LoRaConfig lora = judgedLora(c);
    if (!validateLora(lora, errBuf, errLen))
        return false;
    if (c.has_security) {
        const auto &sec = c.security;
        for (pb_size_t i = 0; i < sec.admin_key_count; i++) {
            if (sec.admin_key[i].size != 32)
                return fail(errBuf, errLen, "security.admin_key[%u] is %u bytes, not 32", (unsigned)i,
                            (unsigned)sec.admin_key[i].size);
            if (!isUsableAdminKey(sec.admin_key[i]))
                return fail(errBuf, errLen, "security.admin_key[%u] is not a usable public key", (unsigned)i);
        }
        if (!factoryProfileManagedUsable(sec, lora, kOwnerLicensedByDefault, errBuf, errLen))
            return false;
    }
    return true;
}

// MQTT::isValidConfig() takes the default server only on 1883 or 8883; the port is read as parseHostAndPort() reads it
bool mqttDefaultServerPortAllowed(const char *address)
{
    const char *colon = strchr(address, ':');
    if (!colon)
        return true; // no port given
    const size_t hostLen = colon - address;
    if (hostLen != strlen(default_mqtt_address) || strncmp(address, default_mqtt_address, hostLen) != 0)
        return true;
    const long port = strtol(colon + 1, nullptr, 10);
    return port < 1 || port > UINT16_MAX || port == 1883 || port == 8883; // an unusable port keeps the default
}

bool validateModuleConfig(const meshtastic_FactoryProfile_ModuleConfigDefaults &m, char *errBuf, size_t errLen)
{
    if (m.has_mqtt) {
        const auto &mqtt = m.mqtt;
        // Without an address the default public broker would receive these credentials
        const bool hasCredentials = (mqtt.has_username && mqtt.username[0]) || (mqtt.has_password && mqtt.password[0]);
        if (hasCredentials && !(mqtt.has_address && mqtt.address[0]))
            return fail(errBuf, errLen, "mqtt credentials need mqtt.address");
        if (mqtt.has_address && !mqttDefaultServerPortAllowed(mqtt.address))
            return fail(errBuf, errLen, "mqtt.address puts the default server on a port other than 1883 or 8883");
    }
    return true;
}

bool validateChannels(const meshtastic_FactoryProfile &p, char *errBuf, size_t errLen)
{
    // PKI admin decodes as channel 0, and AdminModule refuses admin on a channel named "admin" unless legacy admin is on
    if (p.channels_count > 0 && strcasecmp(p.channels[0].name, Channels::adminChannel) == 0)
        return fail(errBuf, errLen, "channels[0] can't be named %s: it would block PKI admin", Channels::adminChannel);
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

bool validateEventMode(const meshtastic_FactoryProfile &p, char *errBuf, size_t errLen)
{
    const auto &e = p.event_mode;
    if (e.has_hop_limit && e.hop_limit > HOP_MAX)
        return fail(errBuf, errLen, "event_mode.hop_limit %u above %u", (unsigned)e.hop_limit, (unsigned)HOP_MAX);
    if (e.edition < kFirstEventEdition || e.edition > _meshtastic_FirmwareEdition_MAX)
        return fail(errBuf, errLen, "event_mode.edition %d is not an event edition", e.edition);
    // A configured device's first event boot swaps its own LoRa for this one: with no region or TX it would go silent,
    // and a managed device would then refuse every admin
    const meshtastic_Config_LoRaConfig lora = judgedLora(p.config);
    if (!p.has_config || lora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET)
        return fail(errBuf, errLen, "event_mode needs lora.region");
    if (!lora.tx_enabled)
        return fail(errBuf, errLen, "event_mode needs lora.tx_enabled");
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

std::unique_ptr<meshtastic_FactoryProfile> newProfile()
{
    // Kept off the stack: the struct is about 3 KB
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

bool decodePayload(const uint8_t *slot, uint32_t len, meshtastic_FactoryProfile &profile, char *errBuf, size_t errLen)
{
    pb_istream_t stream = pb_istream_from_buffer(slot + FACTORY_PROFILE_HEADER_SIZE, len);
    if (pb_decode(&stream, &meshtastic_FactoryProfile_msg, &profile))
        return true;
    return fail(errBuf, errLen, "%s", PB_GET_ERROR(&stream));
}

// The one accept/reject decision, from the slot's own bytes and never device state, so every section of a
// profile is applied or none is.
FactoryProfileStatus checkSlot(const uint8_t *slot, size_t slotLen, meshtastic_FactoryProfile &profile, char *errBuf,
                               size_t errLen)
{
    uint32_t len = 0;
    const auto framing = checkFraming(slot, slotLen, len, errBuf, errLen);
    if (framing != FactoryProfileStatus::OK)
        return framing;
    if (!decodePayload(slot, len, profile, errBuf, errLen))
        return FactoryProfileStatus::DECODE_FAILED;
    if (profile.version == 0 || profile.version > FACTORY_PROFILE_FORMAT_VERSION) {
        fail(errBuf, errLen, "version %u", (unsigned)profile.version);
        return FactoryProfileStatus::UNSUPPORTED_VERSION;
    }
    if (!factoryProfileValidate(profile, errBuf, errLen))
        return FactoryProfileStatus::INVALID_VALUE;
    return FactoryProfileStatus::OK;
}

const uint8_t *slotOverride = nullptr;
enum class Verdict : uint8_t { UNKNOWN, ACCEPTED, NONE };
Verdict verdict = Verdict::UNKNOWN;
bool buildCompilesOwnSettings = kBuildCompilesOwnSettings; // only a test sets it otherwise
const meshtastic_FactoryProfile_OemSplash *cachedSplash = nullptr;
bool splashLoaded = false;

const uint8_t *activeSlot()
{
    return slotOverride ? slotOverride : factoryProfileEmbeddedSlot();
}

// Decide once per boot; the slot is in flash and never changes under us.
bool slotAccepted()
{
    if (verdict == Verdict::UNKNOWN) {
        verdict = Verdict::NONE;
        const uint8_t *slot = activeSlot();
        const bool hasPayload = readLe32(slot + 20) != 0; // an empty slot, the common case, needs no work and no log
        if (hasPayload && buildCompilesOwnSettings) {
            LOG_ERROR("Factory profile ignored: this build compiles settings a profile would have to replace");
        } else if (hasPayload) {
            char err[96] = "";
            auto status = FactoryProfileStatus::DECODE_FAILED;
            if (auto judged = newProfile())
                status = checkSlot(slot, FACTORY_PROFILE_SLOT_SIZE, *judged, err, sizeof(err));
            else
                fail(err, sizeof(err), "out of memory");
            if (status == FactoryProfileStatus::OK)
                verdict = Verdict::ACCEPTED;
            else
                LOG_ERROR("Factory profile ignored: %s %s", factoryProfileStatusName(status), err);
        }
    }
    return verdict == Verdict::ACCEPTED;
}

// The accepted profile, decoded again for each caller so none of it stays in RAM; nullptr when there is none.
std::unique_ptr<meshtastic_FactoryProfile> decodeAccepted()
{
    if (!slotAccepted())
        return nullptr;
    auto profile = newProfile();
    if (!profile) {
        LOG_ERROR("Factory profile section skipped: out of memory");
        return nullptr;
    }
    const uint8_t *slot = activeSlot();
    char err[96] = "";
    if (!decodePayload(slot, readLe32(slot + 20), *profile, err, sizeof(err))) {
        LOG_ERROR("Factory profile ignored: %s", err); // unreachable: these bytes already decoded once
        return nullptr;
    }
    return profile;
}

} // namespace

bool factoryProfileManagedUsable(const meshtastic_FactoryProfile_ConfigDefaults_Security &sec,
                                 const meshtastic_Config_LoRaConfig &lora, bool ownerLicensed, char *errBuf, size_t errLen)
{
    if (!sec.has_is_managed || !sec.is_managed)
        return true;
    // Managed mode refuses local admin, so remote PKI admin must work from the first boot
#if MESHTASTIC_EXCLUDE_PKI
    return fail(errBuf, errLen, "security.is_managed needs PKI, which this build leaves out");
#endif
    // A licensed owner skips PKI decryption (Router.cpp), so no admin could ever reach the device
    if (ownerLicensed)
        return fail(errBuf, errLen, "security.is_managed can't work on hardware that starts licensed");
    if (sec.admin_key_count == 0)
        return fail(errBuf, errLen, "security.is_managed needs an admin key");
    // No region means no key pair and no radio; no TX means no session passkey for the admin
    if (lora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET)
        return fail(errBuf, errLen, "security.is_managed needs lora.region");
    if (!lora.tx_enabled)
        return fail(errBuf, errLen, "security.is_managed needs lora.tx_enabled");
    return true;
}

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
    if (p.has_event_mode && !validateEventMode(p, errBuf, errLen))
        return false;
    return true;
}

FactoryProfileStatus factoryProfileDecode(const uint8_t *slot, size_t slotLen, meshtastic_FactoryProfile &profile, char *errBuf,
                                          size_t errLen)
{
    return checkSlot(slot, slotLen, profile, errBuf, errLen);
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

bool factoryProfileMergeConfig(meshtastic_LocalConfig &config, bool remoteAdminReachable)
{
    auto profile = decodeAccepted();
    if (!profile)
        return false;
    if (profile->has_config)
        applyConfig(profile->config, config);
    // Managed mode refuses local admin, so with no remote admin either it would lock out everyone
    if (config.security.is_managed && !remoteAdminReachable) {
        LOG_WARN("Factory profile managed mode left off: no admin can reach this device over the mesh");
        config.security.is_managed = false;
    }
    if (profile->has_fixed_position) {
        config.has_position = true;
        config.position.fixed_position = true;
    }
    LOG_INFO("Factory profile '%s' config applied", profile->name);
    return true;
}

bool factoryProfileMergeLoraModem(meshtastic_Config_LoRaConfig &lora)
{
    auto profile = decodeAccepted();
    if (!profile)
        return false;
    applyModem(profile->config.lora, lora);
    return true;
}

bool factoryProfileMergeModuleConfig(meshtastic_LocalModuleConfig &moduleConfig)
{
    auto profile = decodeAccepted();
    if (!profile)
        return false;
    if (profile->has_module_config)
        applyModuleConfig(profile->module_config, moduleConfig);
    if (!factoryProfileMqttUsable(moduleConfig.mqtt)) {
        // A client's set-config is refused the same way; never send the credentials in the clear
        LOG_WARN("Factory profile MQTT left off: this build can't run it as configured");
        moduleConfig.mqtt.enabled = false;
    }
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
    auto profile = decodeAccepted();
    if (!profile || !profile->config.device.has_role)
        return false;
    role = profile->config.device.role;
    return true;
}

bool factoryProfileMergeChannels(meshtastic_ChannelFile &channelFile)
{
    auto profile = decodeAccepted();
    if (!profile || profile->channels_count == 0)
        return false;
    factoryProfileApplyChannels(*profile, channelFile);
    LOG_INFO("Factory profile '%s' installed %u channels", profile->name, (unsigned)profile->channels_count);
    return true;
}

bool factoryProfileMergeOwner(meshtastic_User &owner)
{
    auto profile = decodeAccepted();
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
    auto profile = decodeAccepted();
    return profile && copyProfileString(profile->canned_messages, buf, bufSize);
}

bool factoryProfileRingtone(char *buf, size_t bufSize)
{
    auto profile = decodeAccepted();
    return profile && copyProfileString(profile->ringtone, buf, bufSize);
}

bool factoryProfileFixedPosition(meshtastic_Position &pos)
{
    auto profile = decodeAccepted();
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
    auto profile = decodeAccepted();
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
        auto profile = decodeAccepted();
        if (profile && factoryProfileHasSplash(*profile))
            cachedSplash = new (std::nothrow) meshtastic_FactoryProfile_OemSplash(profile->splash);
    }
    return cachedSplash;
}

#ifdef PIO_UNIT_TESTING
void factoryProfileUseSlotForTest(const uint8_t *slot)
{
    slotOverride = slot;
    buildCompilesOwnSettings = false;
    verdict = Verdict::UNKNOWN;
    delete cachedSplash;
    cachedSplash = nullptr;
    splashLoaded = false;
}

void factoryProfileAssumeBuildSettingsForTest(bool compiled)
{
    buildCompilesOwnSettings = compiled;
    verdict = Verdict::UNKNOWN;
}
#endif

#endif
