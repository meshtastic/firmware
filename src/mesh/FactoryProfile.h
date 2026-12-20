#pragma once

#include "configuration.h"
#include "mesh/generated/meshtastic/channel.pb.h"
#include "mesh/generated/meshtastic/deviceonly.pb.h"
#include "mesh/generated/meshtastic/factory_profile.pb.h"
#include "mesh/generated/meshtastic/localonly.pb.h"
#include "mesh/generated/meshtastic/mesh.pb.h"
#include <stddef.h>
#include <stdint.h>

// Factory defaults a flasher writes into a stock image (see FactoryProfile in factory_profile.proto).
// The slot is a fixed-size block in flash: a 32-byte header followed by the encoded FactoryProfile.

#define FACTORY_PROFILE_SLOT_SIZE 6144
#define FACTORY_PROFILE_HEADER_SIZE 32
#define FACTORY_PROFILE_HEADER_VERSION 1
#define FACTORY_PROFILE_FORMAT_VERSION 1
#define FACTORY_PROFILE_MAGIC_LEN 16
#define FACTORY_PROFILE_PAYLOAD_MAX (FACTORY_PROFILE_SLOT_SIZE - FACTORY_PROFILE_HEADER_SIZE)

static_assert(meshtastic_FactoryProfile_size <= FACTORY_PROFILE_PAYLOAD_MAX, "FactoryProfile no longer fits the slot");

// Header layout, little-endian:
//   0  magic[16]       "MeshFactoryProf" + NUL
//   16 header_version  u16, FACTORY_PROFILE_HEADER_VERSION
//   18 header_size     u16, FACTORY_PROFILE_HEADER_SIZE
//   20 payload_length  u32, 0 for an empty slot
//   24 payload_crc32   u32, CRC-32 (IEEE) of the payload bytes
//   28 reserved        u32, 0 (room for a signature reference)
// An unfilled slot has payload_length 0 and its payload bytes all zero.

enum class FactoryProfileStatus : uint8_t {
    OK,
    EMPTY,               // no profile written: stock behaviour
    BAD_HEADER,          // magic, header version or header size wrong
    BAD_LENGTH,          // payload length beyond the slot
    BAD_CRC,             // payload corrupt
    DECODE_FAILED,       // payload is not a FactoryProfile within this firmware's bounds
    UNSUPPORTED_VERSION, // FactoryProfile.version is 0 or newer than this firmware understands
    INVALID_VALUE,       // decoded, but a value is out of range or not allowed
};

#if MESHTASTIC_EXCLUDE_FACTORY_PROFILE
// Builds without flash to spare leave the slot out: no profile is ever found, so stock defaults stand.
inline bool factoryProfileMergeConfig(meshtastic_LocalConfig &, bool)
{
    return false;
}
inline bool factoryProfileMergeModuleConfig(meshtastic_LocalModuleConfig &)
{
    return false;
}
inline bool factoryProfileMergeChannels(meshtastic_ChannelFile &)
{
    return false;
}
inline bool factoryProfileMergeOwner(meshtastic_User &)
{
    return false;
}
inline bool factoryProfileMergeLoraModem(meshtastic_Config_LoRaConfig &)
{
    return false;
}
inline bool factoryProfileRole(meshtastic_Config_DeviceConfig_Role &)
{
    return false;
}
inline bool factoryProfileCannedMessages(char *, size_t)
{
    return false;
}
inline bool factoryProfileRingtone(char *, size_t)
{
    return false;
}
inline bool factoryProfileFixedPosition(meshtastic_Position &)
{
    return false;
}
inline bool factoryProfileEventMode(meshtastic_FactoryProfile_EventMode &)
{
    return false;
}
inline const meshtastic_FactoryProfile_OemSplash *factoryProfileSplash()
{
    return nullptr;
}
#else
const char *factoryProfileStatusName(FactoryProfileStatus status);

// Check the slot header and CRC, decode the payload into `profile` and validate it.
// Anything but OK leaves `profile` unspecified.
FactoryProfileStatus factoryProfileDecode(const uint8_t *slot, size_t slotLen, meshtastic_FactoryProfile &profile,
                                          char *errBuf = nullptr, size_t errLen = 0);

// Value checks run by factoryProfileDecode(); exposed for tests and writers.
bool factoryProfileValidate(const meshtastic_FactoryProfile &profile, char *errBuf = nullptr, size_t errLen = 0);

// Replace the channel table with the profile's channels. No-op when the profile has none.
void factoryProfileApplyChannels(const meshtastic_FactoryProfile &profile, meshtastic_ChannelFile &channelFile);

// Owner names; an empty name keeps the generated one.
void factoryProfileApplyOwner(const meshtastic_FactoryProfile &profile, meshtastic_User &owner);

// The slot compiled into this image.
const uint8_t *factoryProfileEmbeddedSlot();

// Merge the embedded profile onto installed defaults; every section shares one accept/reject decision per boot.
// True if applied, else the target is untouched. Only settings the profile carries change; its lists replace defaults.
// Without remoteAdminReachable (no admin can reach the device over the mesh this boot) managed mode is left off.
bool factoryProfileMergeConfig(meshtastic_LocalConfig &config, bool remoteAdminReachable);
bool factoryProfileMergeModuleConfig(meshtastic_LocalModuleConfig &moduleConfig);
bool factoryProfileMergeChannels(meshtastic_ChannelFile &channelFile);
bool factoryProfileMergeOwner(meshtastic_User &owner);

// Re-apply the profile's modem settings (preset, TX power, slot) after a LoRa default reset.
bool factoryProfileMergeLoraModem(meshtastic_Config_LoRaConfig &lora);

// The role the profile sets explicitly, so the caller can install that role's defaults first.
bool factoryProfileRole(meshtastic_Config_DeviceConfig_Role &role);

// Managed-mode checks run by factoryProfileValidate(), with the owner's licensed default passed in so tests
// can cover hardware that starts licensed (where PKI admin can't decrypt).
bool factoryProfileManagedUsable(const meshtastic_FactoryProfile_ConfigDefaults_Security &sec,
                                 const meshtastic_Config_LoRaConfig &lora, bool ownerLicensed, char *errBuf = nullptr,
                                 size_t errLen = 0);

// False when MQTT is on but this build can't run it as set (no network, or TLS it can't do).
bool factoryProfileMqttUsable(const meshtastic_ModuleConfig_MQTTConfig &mqtt);

// Copy the profile's canned messages / ringtone over the default in `buf`. False keeps `buf`.
bool factoryProfileCannedMessages(char *buf, size_t bufSize);
bool factoryProfileRingtone(char *buf, size_t bufSize);

// Fill `pos` with the profile's fixed position. False when the profile has none.
bool factoryProfileFixedPosition(meshtastic_Position &pos);

// The profile's event mode settings. False when it has none. Read once per boot through eventMode::active().
bool factoryProfileEventMode(meshtastic_FactoryProfile_EventMode &eventMode);

// True when the profile has a splash with something to draw: text, an image, or both.
bool factoryProfileHasSplash(const meshtastic_FactoryProfile &profile);

// The embedded profile's boot splash, decoded on first use and kept; nullptr when it has none.
const meshtastic_FactoryProfile_OemSplash *factoryProfileSplash();

#ifdef PIO_UNIT_TESTING
// Read `slot` instead of the image's own (nullptr restores it), judged as on a build with no settings of its own,
// and forget the cached decision and splash.
void factoryProfileUseSlotForTest(const uint8_t *slot);
// Judge the slot as on a build that compiles its own LoRa, admin key, managed or MQTT login settings, or not.
void factoryProfileAssumeBuildSettingsForTest(bool compiled);
#endif
#endif
