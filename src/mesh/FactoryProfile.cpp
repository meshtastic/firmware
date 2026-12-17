#include "FactoryProfile.h"
#include "DebugConfiguration.h"
#include "Default.h"
#include "MeshTypes.h"
#include "RadioInterface.h"
#include "meshUtils.h"
#include <ErriezCRC32.h>
#include <memory>
#include <pb_decode.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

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

bool validateConfig(const meshtastic_LocalConfig &c, char *errBuf, size_t errLen)
{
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
    if (c.has_bluetooth && c.bluetooth.mode > _meshtastic_Config_BluetoothConfig_PairingMode_MAX)
        return fail(errBuf, errLen, "bluetooth.mode %d unknown", c.bluetooth.mode);
    if (c.has_lora) {
        const auto &lora = c.lora;
        if (lora.region > _meshtastic_Config_LoRaConfig_RegionCode_MAX)
            return fail(errBuf, errLen, "lora.region %d unknown", lora.region);
        if (lora.modem_preset > _meshtastic_Config_LoRaConfig_ModemPreset_MAX)
            return fail(errBuf, errLen, "lora.modem_preset %d unknown", lora.modem_preset);
        if (lora.hop_limit > HOP_MAX)
            return fail(errBuf, errLen, "lora.hop_limit %u above %u", (unsigned)lora.hop_limit, (unsigned)HOP_MAX);
        if (lora.region != meshtastic_Config_LoRaConfig_RegionCode_UNSET) {
            char why[96] = "";
            if (!RadioInterface::checkConfigRegion(lora, why, sizeof(why)))
                return fail(errBuf, errLen, "lora.region: %s", why);
            if (!RadioInterface::validateConfigLora(lora))
                return fail(errBuf, errLen, "lora settings invalid for region %d", lora.region);
            const uint32_t slots = RadioInterface::frequencySlotCount(lora);
            if (lora.channel_num > slots)
                return fail(errBuf, errLen, "lora.channel_num %u above the region's %u slots", (unsigned)lora.channel_num,
                            (unsigned)slots);
        } else if (lora.channel_num != 0) {
            return fail(errBuf, errLen, "lora.channel_num needs lora.region");
        }
    }
    if (c.has_security) {
        const auto &sec = c.security;
        // Every device flashed from one profile would share this identity
        if (sec.private_key.size || sec.public_key.size)
            return fail(errBuf, errLen, "security keys must not be in a profile");
        for (pb_size_t i = 0; i < sec.admin_key_count; i++) {
            if (sec.admin_key[i].size != 32)
                return fail(errBuf, errLen, "security.admin_key[%u] is %u bytes, not 32", (unsigned)i,
                            (unsigned)sec.admin_key[i].size);
        }
        if (sec.is_managed && sec.admin_key_count == 0)
            return fail(errBuf, errLen, "security.is_managed needs an admin key");
        if (sec.packet_signature_policy > _meshtastic_Config_SecurityConfig_PacketSignaturePolicy_MAX)
            return fail(errBuf, errLen, "security.packet_signature_policy %d unknown", sec.packet_signature_policy);
    }
    return true;
}

bool validateChannels(const meshtastic_FactoryProfile &p, char *errBuf, size_t errLen)
{
    for (pb_size_t i = 0; i < p.channels_count; i++) {
        const auto &ch = p.channels[i];
        const auto pskLen = ch.psk.size;
        // 1 is a default-key index; 0 (no encryption) needs a licensed owner, which a profile can't set
        if (pskLen != 1 && pskLen != 16 && pskLen != 32)
            return fail(errBuf, errLen, "channels[%u].psk is %u bytes; must be 1, 16 or 32", (unsigned)i, (unsigned)pskLen);
        if (!isValidUtf8(ch.name, sizeof(ch.name)))
            return fail(errBuf, errLen, "channels[%u].name is not UTF-8", (unsigned)i);
        if (ch.has_module_settings && ch.module_settings.position_precision > 32)
            return fail(errBuf, errLen, "channels[%u].position_precision %u above 32", (unsigned)i,
                        (unsigned)ch.module_settings.position_precision);
    }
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

// Decode the embedded slot onto a heap profile prepared by `prefill`. Kept off the stack: the
// struct is several KB.
template <typename Prefill> std::unique_ptr<meshtastic_FactoryProfile> decodeEmbedded(Prefill prefill)
{
    const uint8_t *slot = factoryProfileEmbeddedSlot();
    if (readLe32(slot + 20) == 0)
        return nullptr; // the common case: stock image, no work and no log
    std::unique_ptr<meshtastic_FactoryProfile> profile(new meshtastic_FactoryProfile());
    if (!profile)
        return nullptr;
    *profile = meshtastic_FactoryProfile_init_zero;
    prefill(*profile);
    char err[96] = "";
    const auto status = factoryProfileDecode(slot, FACTORY_PROFILE_SLOT_SIZE, *profile, true, err, sizeof(err));
    if (status != FactoryProfileStatus::OK) {
        LOG_ERROR("Factory profile ignored: %s %s", factoryProfileStatusName(status), err);
        return nullptr;
    }
    return profile;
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
    if (!validateChannels(p, errBuf, errLen))
        return false;
    if (p.has_splash && !validateSplash(p.splash, errBuf, errLen))
        return false;
    return true;
}

FactoryProfileStatus factoryProfileDecode(const uint8_t *slot, size_t slotLen, meshtastic_FactoryProfile &profile,
                                          bool mergeOntoExisting, char *errBuf, size_t errLen)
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
    const uint32_t len = readLe32(slot + 20);
    if (len == 0)
        return FactoryProfileStatus::EMPTY;
    if (len > slotLen - FACTORY_PROFILE_HEADER_SIZE || len > FACTORY_PROFILE_PAYLOAD_MAX) {
        fail(errBuf, errLen, "payload length %u beyond slot", (unsigned)len);
        return FactoryProfileStatus::BAD_LENGTH;
    }
    const uint8_t *payload = slot + FACTORY_PROFILE_HEADER_SIZE;
    const uint32_t crc = crc32Buffer(payload, len);
    if (crc != readLe32(slot + 24)) {
        fail(errBuf, errLen, "crc 0x%08x != 0x%08x", (unsigned)crc, (unsigned)readLe32(slot + 24));
        return FactoryProfileStatus::BAD_CRC;
    }

    pb_istream_t stream = pb_istream_from_buffer(payload, len);
    const bool ok = mergeOntoExisting ? pb_decode_ex(&stream, &meshtastic_FactoryProfile_msg, &profile, PB_DECODE_NOINIT)
                                      : pb_decode(&stream, &meshtastic_FactoryProfile_msg, &profile);
    if (!ok) {
        fail(errBuf, errLen, "%s", PB_GET_ERROR(&stream));
        return FactoryProfileStatus::DECODE_FAILED;
    }
    if (profile.version == 0 || profile.version > FACTORY_PROFILE_FORMAT_VERSION) {
        fail(errBuf, errLen, "version %u", (unsigned)profile.version);
        return FactoryProfileStatus::UNSUPPORTED_VERSION;
    }
    if (!factoryProfileValidate(profile, errBuf, errLen))
        return FactoryProfileStatus::INVALID_VALUE;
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
    auto profile = decodeEmbedded([&](meshtastic_FactoryProfile &p) {
        p.has_config = true;
        p.config = config;
    });
    if (!profile)
        return false;
    config = profile->config;
    LOG_INFO("Factory profile '%s' config applied", profile->name);
    return true;
}

bool factoryProfileMergeModuleConfig(meshtastic_LocalModuleConfig &moduleConfig)
{
    auto profile = decodeEmbedded([&](meshtastic_FactoryProfile &p) {
        p.has_module_config = true;
        p.module_config = moduleConfig;
    });
    if (!profile)
        return false;
    moduleConfig = profile->module_config;
    LOG_INFO("Factory profile '%s' module config applied", profile->name);
    return true;
}

bool factoryProfileMergeChannels(meshtastic_ChannelFile &channelFile)
{
    auto profile = decodeEmbedded([](meshtastic_FactoryProfile &) {});
    if (!profile || profile->channels_count == 0)
        return false;
    factoryProfileApplyChannels(*profile, channelFile);
    LOG_INFO("Factory profile '%s' installed %u channels", profile->name, (unsigned)profile->channels_count);
    return true;
}

bool factoryProfileMergeOwner(meshtastic_User &owner)
{
    auto profile = decodeEmbedded([](meshtastic_FactoryProfile &) {});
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
    auto profile = decodeEmbedded([](meshtastic_FactoryProfile &) {});
    return profile && copyProfileString(profile->canned_messages, buf, bufSize);
}

bool factoryProfileRingtone(char *buf, size_t bufSize)
{
    auto profile = decodeEmbedded([](meshtastic_FactoryProfile &) {});
    return profile && copyProfileString(profile->ringtone, buf, bufSize);
}

bool factoryProfileFixedPosition(meshtastic_Position &pos)
{
    auto profile = decodeEmbedded([](meshtastic_FactoryProfile &) {});
    if (!profile || !profile->has_fixed_position)
        return false;
    pos.latitude_i = profile->fixed_position.latitude_i;
    pos.has_latitude_i = true;
    pos.longitude_i = profile->fixed_position.longitude_i;
    pos.has_longitude_i = true;
    pos.altitude = profile->fixed_position.altitude;
    pos.has_altitude = true;
    return true;
}

bool factoryProfileHasSplash(const meshtastic_FactoryProfile &profile)
{
    return profile.has_splash && (profile.splash.text[0] != '\0' || profile.splash.image_xbm.size > 0);
}

const meshtastic_FactoryProfile_OemSplash *factoryProfileSplash()
{
    // The boot screen asks on every frame: decode once and keep only the splash (about 1 KB)
    static bool loaded = false;
    static meshtastic_FactoryProfile_OemSplash *splash = nullptr;
    if (!loaded) {
        loaded = true;
        auto profile = decodeEmbedded([](meshtastic_FactoryProfile &) {});
        if (profile && factoryProfileHasSplash(*profile))
            splash = new meshtastic_FactoryProfile_OemSplash(profile->splash);
    }
    return splash;
}
