#pragma once

/**
 * Radio paths: one node using several sets of radio settings.
 *
 * A path is one complete set: region, frequency, bandwidth, spreading factor (SF), coding rate and power. The node keeps
 * them in a small numbered table, and each packet records the path it arrived on or will leave on. Sending on another
 * path never changes config.lora.
 *
 * A row is there for one of two reasons, or both:
 *   Listen  A detector receives on it. The LR2021 has four, a main and three side detectors, so it hears up to four SFs
 *           at once on one frequency and bandwidth. Every other radio has one.
 *   Visit   A beacon target. The radio retunes, runs CAD there, sends, and goes back to listening. The settings hold up to
 *           four.
 * Row 0 is the lead path: the settings the user configured, and always a listen row. A target that matches an
 * existing row shares it.
 *
 *   Lead       The path, SF or settings the user configured: row 0. What the node starts itself goes out here unless the
 *              channel or the peer calls for another path.
 *   Side       Any other path or SF a detector receives on.
 *   Sideband   A side path the node added by itself, on the lead path's frequency and bandwidth. Its role is Derived.
 *   Target     A path a beacon is sent to. It is only received on if it also gets a detector.
 *   Main and side detector
 *              Semtech's names for the LR2021's hardware, which say nothing about which SF leads. The main detector takes
 *              the lowest SF of the set when receiving, and the highest when checking several SFs with CAD.
 *   Primary and secondary
 *              Channels, never paths.
 *
 *   Board                Listen  Visit  Rows
 *   LR2021, Portduino         4      4     8
 *   Other radios              1      4     5
 *   STM32WL                   -      -     none: too little flash, so MESHTASTIC_EXCLUDE_RADIO_PATHS=1
 *
 * With two radios, each path is served by one of them: RadioPlacement.h says which, MultiRadioInterface.h how to build the
 * pair. The table does not grow. Radio 0 always listens on the lead path. Radio 1 listens on the first target it can, and on
 * an LR2021 those that fit beside it, so they stop being visits.
 *
 * With one listen row, routing behaves as it does without the feature.
 */

#include "MeshRadio.h"
#include "mesh/generated/meshtastic/channel.pb.h"
#include "mesh/generated/meshtastic/config.pb.h"
#include <cstdint>

#ifndef RADIO_PATHS_AUTO_SIDEBANDS
#define RADIO_PATHS_AUTO_SIDEBANDS 0
#endif

// Radios one node can run at once. meshtasticd picks its radios at run time; a board with two radios sets this to 2.
#ifndef MESHTASTIC_MAX_RADIOS
#if defined(ARCH_PORTDUINO) && !MESHTASTIC_EXCLUDE_RADIO_PATHS
#define MESHTASTIC_MAX_RADIOS 2
#else
#define MESHTASTIC_MAX_RADIOS 1
#endif
#endif
static_assert(MESHTASTIC_MAX_RADIOS >= 1 && MESHTASTIC_MAX_RADIOS <= 2, "interrupts are wired for two radios");
#if MESHTASTIC_MAX_RADIOS > 1 && MESHTASTIC_EXCLUDE_RADIO_PATHS
#error "Two radios need radio paths to tell their traffic apart"
#endif

// Rows in the path table, as explained at the top of this file. The radio is chosen at run time on Portduino.
constexpr uint8_t RADIO_PATH_VISITS = 4; // beacon targets in the settings
#if defined(USE_LR2021) || defined(ARCH_PORTDUINO)
constexpr uint8_t RADIO_PATH_LISTENS = 4; // main detector and three side detectors
#else
constexpr uint8_t RADIO_PATH_LISTENS = 1;
#endif
constexpr uint8_t MAX_RADIO_PATHS = RADIO_PATH_LISTENS + RADIO_PATH_VISITS;
// Path ids a peer can be heard on. With one detector in all only row 0 listens, so the per-peer records stay small.
constexpr uint8_t RADIO_PATH_HEARD_IDS = RADIO_PATH_LISTENS > 1 || MESHTASTIC_MAX_RADIOS > 1 ? MAX_RADIO_PATHS : 1;

constexpr uint8_t RADIO_PATH_INVALID_ID = 0xff;
constexpr uint32_t RADIO_PATH_SLOT_OVERRIDE = UINT32_MAX;
constexpr uint16_t RADIO_PATH_SYNC_WORD = 0x2b;
constexpr uint16_t RADIO_PATH_PREAMBLE_SUBGHZ = 16;
constexpr uint16_t RADIO_PATH_PREAMBLE_WIDE = 12;

enum RadioPathFlags : uint16_t {
    RADIO_PATH_FLAG_EXPLICIT_HEADER = 1u << 0,
    RADIO_PATH_FLAG_CRC = 1u << 1,
    RADIO_PATH_FLAG_INVERT_IQ = 1u << 2,
    RADIO_PATH_FLAG_LDRO = 1u << 3,
    RADIO_PATH_FLAG_WIDE_LORA = 1u << 4,
};

// Path reference held by queue/readout/attempt/listen state; generation serial prevents reuse.
struct PathRef {
    uint32_t generation = 0;
    uint8_t id = RADIO_PATH_INVALID_ID;
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    constexpr bool valid() const { return false; } // one path, never named, so checks for one compile away
#else
    bool valid() const { return generation != 0 && id < MAX_RADIO_PATHS; }
#endif
    bool operator==(const PathRef &other) const { return generation == other.generation && id == other.id; }
    bool operator!=(const PathRef &other) const { return !(*this == other); }
};

#if MESHTASTIC_EXCLUDE_RADIO_PATHS
inline void radioPathOnPacketFree(const PathRef &) {}
inline bool radioPathOnPacketClone(const PathRef &)
{
    return true;
}
#else
void radioPathOnPacketFree(const PathRef &ref);
bool radioPathOnPacketClone(const PathRef &ref);
#endif

enum PacketContextFlags : uint8_t {
    PACKET_CONTEXT_BOUND = 1u << 0,
    PACKET_CONTEXT_RX_TAGGED = 1u << 1,
    PACKET_CONTEXT_RX_UNKNOWN = 1u << 2,
};

enum RxContextFlags : uint8_t {
    RX_CONTEXT_VALID = 1u << 0,
    RX_CONTEXT_AUTHENTICATED = 1u << 1,
    RX_CONTEXT_DIRECT = 1u << 2,
    RX_CONTEXT_PHYSICAL = 1u << 3,
};

// Captured reception identity passed explicitly through RX consumers; default is unattributed.
struct RxContext {
    PathRef path;
    uint32_t airtimeMs = 0;
    uint8_t radio = 0xff;
    uint8_t detector = 0xff;
    uint8_t flags = 0;
    uint8_t reserved = 0;
};

#if MESHTASTIC_EXCLUDE_RADIO_PATHS
constexpr bool rxContextIsValid(const RxContext &) // nothing records an arrival path, so its users compile away
{
    return false;
}
#else
inline bool rxContextIsValid(const RxContext &rx)
{
    return (rx.flags & RX_CONTEXT_VALID) != 0 && rx.path.valid();
}
#endif

// Small pool-attached sidecar: RF reference plus per-packet wire/header metadata.
struct PacketContext {
    PathRef path;
    PathRef fallbackPath;
    uint32_t expiryMs = 0;
    uint32_t rxAirtimeMs = 0;
    int16_t wireHashOverride = -1;
    uint8_t hopOverride = 0xff;
    uint8_t channelIndex = 0;
    uint8_t flags = 0;
    uint8_t rxRadio = 0xff;
    uint8_t rxDetector = 0xff;
    uint8_t rxFlags = 0;
};
static_assert(sizeof(PacketContext) == 32, "packet sidecar must stay 32 bytes");

// Immutable RF-only description of one air interface, resolved from candidate settings.
struct RadioPath {
    float frequencyMHz = 0; // Carrier including frequency_offset.
    float bandwidthKHz = 250;
    float frequencyOffsetMHz = 0;
    uint32_t slot = 0; // 0-based frequency slot, or RADIO_PATH_SLOT_OVERRIDE.
    uint16_t preambleLength = RADIO_PATH_PREAMBLE_SUBGHZ;
    uint16_t syncWord = RADIO_PATH_SYNC_WORD;
    uint16_t flags = RADIO_PATH_FLAG_EXPLICIT_HEADER | RADIO_PATH_FLAG_CRC;
    meshtastic_Config_LoRaConfig_RegionCode region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    meshtastic_Config_LoRaConfig_ModemPreset preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    uint8_t spreadFactor = 11;
    uint8_t codingRate = 5;
    uint8_t rxGain = 0;
    uint8_t fem = 0;
    int8_t nominalPower = 0;
    int8_t power = 17; // Regional-clamped power before FEM/chip conversion.
    bool usePreset = true;
};

enum class RadioPathRole : uint8_t {
    Lead,
    BeaconTarget,
    Derived,
};

enum class RadioPathIssue : uint8_t {
    None = 0,
    RegionUnrecognized,
    RegionRequiresLicense,
    RadioUnsupported,
    PresetRegionSwap,
    PresetInvalidForRegion,
    BandwidthExceedsRegion,
    ChannelNumberInvalid,
    OverrideFrequencyOutOfBand,
    InvalidModulation,
};

struct RadioPathIssueRecord {
    RadioPathIssue code = RadioPathIssue::None;
    meshtastic_Config_LoRaConfig_ModemPreset preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    meshtastic_Config_LoRaConfig_RegionCode region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    meshtastic_Config_LoRaConfig_RegionCode swapRegion = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    float bandwidthKHz = 0;
    float spanKHz = 0;
    uint32_t slot = 0;
    uint32_t maxSlots = 0;
};

struct RadioPathResolveOptions {
    bool licensed = false;
    meshtastic_Config_LoRaConfig_RegionCode regulatoryPin = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    /// The node's own saved settings: report a region it may not use, but still resolve, or the radio would not start.
    bool ownSettings = false;
};

struct RadioPathResolution {
    RadioPath path;
    meshtastic_Config_LoRaConfig canonical = meshtastic_Config_LoRaConfig_init_zero;
    bool valid = true;
    bool usesDefaultFrequencySlot = true;
    bool customChannelName = false;
    uint8_t issueCount = 0;
    RadioPathIssueRecord issues[4];
};

// Pure resolver: no globals, logs or writes. When clamp is true, invalid fields are repaired
// and every repair is recorded in issues; when false, the first failure leaves valid false.
bool resolveRadioPath(const meshtastic_Config_LoRaConfig &candidate, const char *rawPrimaryChannelName,
                      const RadioPathResolveOptions &options, bool clamp, RadioPathResolution &out);

bool validateRadioPathConfig(const meshtastic_Config_LoRaConfig &candidate, RadioPathIssue *issue = nullptr);

// A region's offered preset whose bandwidth and spread factor match a sideband RF path.
bool radioPathPresetForBandwidthAndSf(meshtastic_Config_LoRaConfig_RegionCode region, float bandwidthKHz, uint8_t spreadFactor,
                                      meshtastic_Config_LoRaConfig_ModemPreset &preset);

struct AutoSidebandPreset {
    char name[12] = {};
    uint8_t spreadFactor = 0;
};

// The full display name of the region-offered preset matching a sideband's bandwidth and SF.
const char *radioPathSidebandChannelName(const RadioPath &path);

// The 1-based default frequency slot of an offered preset in a region, or 0 when unavailable.
uint32_t radioPathPresetDefaultSlot(meshtastic_Config_LoRaConfig_RegionCode regionCode,
                                    meshtastic_Config_LoRaConfig_ModemPreset preset);

// The 1-based frequency slot of a path, or 0 when the path uses an override frequency.
uint32_t radioPathSlotNumber(const RadioPath &path);

// True when that preset's default channel frequency slot is the frequency the path is on.
bool radioPathPresetMatchesDefaultFrequency(const RadioPath &path, meshtastic_Config_LoRaConfig_ModemPreset preset);

// A configured channel belongs to a sideband when it has an explicit name equal to that preset's default
// name. When offDefaultSlot is non-null it reports whether the path is off that preset's default slot.
bool radioPathSidebandChannelMatch(const RadioPath &path, const meshtastic_Channel &channel, bool *offDefaultSlot = nullptr);

class Channels;

// Apply sideband channel membership: paths marked as derived (parentIds[i] >= 0) claim matching
// non-primary channels, taking them off path 0 while preserving any explicit beacon-target bit.
// Updates pathChannels[i] with the first channel claimed when it is still invalid and pathChannels is non-null.
void radioPathAssignSidebandChannels(const RadioPath *paths, const int8_t *parentIds, uint8_t count, uint8_t *channelMasks,
                                     uint8_t *pathChannels, Channels &channels, bool *offDefaultSlots = nullptr);

const RegionInfo *
radioPathEffectiveRegion(const meshtastic_Config_LoRaConfig &candidate,
                         meshtastic_Config_LoRaConfig_RegionCode regulatoryPin = meshtastic_Config_LoRaConfig_RegionCode_UNSET);

const RegionInfo *radioPathRegionSwapForPreset(meshtastic_Config_LoRaConfig_RegionCode currentRegion,
                                               meshtastic_Config_LoRaConfig_ModemPreset preset);

uint32_t radioPathFrequencySlotCount(const meshtastic_Config_LoRaConfig &loraConfig, const RegionInfo *region);

uint32_t radioPathResolveFrequencySlot(const meshtastic_Config_LoRaConfig &loraConfig, const char *rawPrimaryChannelName,
                                       const RegionInfo *region = nullptr);

struct RadioDiscoveryCorrection {
    bool applies = false;
    meshtastic_Config_LoRaConfig_RegionCode region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
};

// Region correction for an identified radio that cannot tune the operator's configured region.
// Failed probes and unset regions never correct.
RadioDiscoveryCorrection radioDiscoveryRegionCorrection(meshtastic_Config_LoRaConfig_RegionCode configuredRegion,
                                                        bool radioIdentified, bool radioSupportsWideLora,
                                                        bool radioSupportsSubGhz);

/// LDRO decision for one SF and bandwidth: symbol time >= 16 ms.
bool radioPathLdroEnabled(uint8_t sf, float bandwidthKHz);

// Analytical LoRa time on air for an immutable RF path snapshot.
uint32_t radioPathTimeOnAirMsec(const RadioPath &path, uint32_t totalPacketLen);

// Validate an explicit RF path for regulatory eligibility, occupied range and radio capability.
RadioPathIssue validateRadioPathForHardware(
    const RadioPath &path, bool licensed, bool supportsWideLora, bool supportsSubGhz,
    meshtastic_Config_LoRaConfig_RegionCode regulatoryPin = meshtastic_Config_LoRaConfig_RegionCode_UNSET);
