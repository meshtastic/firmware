#include "RadioPath.h"
#include "Channels.h"
#include "DisplayFormatters.h"
#include <algorithm>
#include <cmath>
#include <cstring>

void resetPacketContext(PacketContext &out)
{
    out = PacketContext{};
}

namespace
{
constexpr uint8_t kMaxPathIssues = 4;

uint32_t radioPathHash(const char *str)
{
    uint32_t h = 5381;
    int c;
    while ((c = *str++) != 0)
        h = ((h << 5) + h) + (unsigned char)c;
    return h;
}

bool isSwappableEuRegion(meshtastic_Config_LoRaConfig_RegionCode code)
{
    return code == meshtastic_Config_LoRaConfig_RegionCode_EU_868 || code == meshtastic_Config_LoRaConfig_RegionCode_EU_866 ||
           code == meshtastic_Config_LoRaConfig_RegionCode_EU_N_868;
}

void addIssue(RadioPathResolution &out, RadioPathIssueRecord record)
{
    if (out.issueCount < kMaxPathIssues)
        out.issues[out.issueCount++] = record;
    else
        out.issues[kMaxPathIssues - 1] = record;
}
} // namespace

const RegionInfo *radioPathRegionSwapForPreset(meshtastic_Config_LoRaConfig_RegionCode currentRegion,
                                               meshtastic_Config_LoRaConfig_ModemPreset preset)
{
    if (!isSwappableEuRegion(currentRegion))
        return nullptr;
    const meshtastic_Config_LoRaConfig_RegionCode swappable[] = {meshtastic_Config_LoRaConfig_RegionCode_EU_868,
                                                                 meshtastic_Config_LoRaConfig_RegionCode_EU_866,
                                                                 meshtastic_Config_LoRaConfig_RegionCode_EU_N_868};
    for (auto code : swappable) {
        if (code == currentRegion)
            continue;
        const RegionInfo *sibling = getRegion(code);
        if (sibling->supportsPreset(preset))
            return sibling;
    }
    return nullptr;
}

const RegionInfo *radioPathEffectiveRegion(const meshtastic_Config_LoRaConfig &candidate,
                                           meshtastic_Config_LoRaConfig_RegionCode regulatoryPin)
{
    const auto code = regulatoryPin != meshtastic_Config_LoRaConfig_RegionCode_UNSET ? regulatoryPin : candidate.region;
    return getRegion(code);
}

uint32_t radioPathFrequencySlotCount(const meshtastic_Config_LoRaConfig &loraConfig, const RegionInfo *region)
{
    if (!region)
        region = getRegion(loraConfig.region);
    if (region->code == meshtastic_Config_LoRaConfig_RegionCode_UNSET)
        return 0;

    float bwKHz = loraConfig.use_preset ? modemPresetToBwKHz(loraConfig.modem_preset, region->wideLora)
                                        : clampBandwidthKHz(bwCodeToKHz(loraConfig.bandwidth));
    const float edges = region->profile->spacing + (region->profile->padding * 2);
    if (!loraConfig.use_preset && (region->freqEnd - region->freqStart) < edges + (bwKHz / 1000))
        bwKHz = bwCodeToKHz(bwKHzToCode(modemPresetToBwKHz(region->getDefaultPreset(), region->wideLora)));
    return (uint32_t)round((region->freqEnd - region->freqStart + region->profile->spacing) / (edges + (bwKHz / 1000)));
}

uint32_t radioPathResolveFrequencySlot(const meshtastic_Config_LoRaConfig &loraConfig, const char *rawLeadChannelName,
                                       const RegionInfo *region)
{
    if (!region)
        region = getRegion(loraConfig.region);
    const uint32_t numFreqSlots = radioPathFrequencySlotCount(loraConfig, region);
    if (loraConfig.channel_num > 0 && loraConfig.channel_num <= numFreqSlots)
        return loraConfig.channel_num;
    if (region->overrideSlot > 0 && (uint32_t)region->overrideSlot <= numFreqSlots)
        return (uint32_t)region->overrideSlot;
    if (!numFreqSlots)
        return 1;

    const char *presetName = DisplayFormatters::getModemPresetDisplayName(loraConfig.modem_preset, false, loraConfig.use_preset);
    const char *channelName = (rawLeadChannelName && *rawLeadChannelName) ? rawLeadChannelName : presetName;
    const char *hashOf = (region->overrideSlot == OVERRIDE_SLOT_PRESET_HASH) ? presetName : channelName;
    return (radioPathHash(hashOf) % numFreqSlots) + 1;
}

bool resolveRadioPath(const meshtastic_Config_LoRaConfig &candidate, const char *rawLeadChannelName,
                      const RadioPathResolveOptions &options, bool clamp, RadioPathResolution &out)
{
    out = RadioPathResolution{};
    meshtastic_Config_LoRaConfig lora = candidate;
    if (!std::isfinite(lora.override_frequency) || !std::isfinite(lora.frequency_offset)) {
        RadioPathIssueRecord rec;
        rec.code = RadioPathIssue::OverrideFrequencyOutOfBand;
        rec.region = lora.region;
        rec.preset = lora.modem_preset;
        addIssue(out, rec);
        if (!clamp) {
            out.valid = false;
            return false;
        }
        lora.override_frequency = 0;
        lora.frequency_offset = 0;
    }
    const auto effectiveCode =
        options.regulatoryPin != meshtastic_Config_LoRaConfig_RegionCode_UNSET ? options.regulatoryPin : lora.region;
    const RegionInfo *region = radioPathEffectiveRegion(lora, options.regulatoryPin);
    if (region->code != effectiveCode) {
        RadioPathIssueRecord rec;
        rec.code = RadioPathIssue::RegionUnrecognized;
        rec.region = effectiveCode;
        rec.preset = lora.modem_preset;
        addIssue(out, rec);
        out.valid = false;
        return false;
    }
    if (region->profile->licensedOnly && !options.licensed) {
        RadioPathIssueRecord rec;
        rec.code = RadioPathIssue::RegionRequiresLicense;
        rec.region = region->code;
        rec.preset = lora.modem_preset;
        addIssue(out, rec);
        out.valid = false;
        return false;
    }

    float checkBw = 0;
    if (lora.use_preset) {
        checkBw = modemPresetToBwKHz(lora.modem_preset, region->wideLora);
        if (!region->supportsPreset(lora.modem_preset)) {
            RadioPathIssueRecord rec;
            rec.preset = lora.modem_preset;
            rec.region = region->code;
            const bool pinned = options.regulatoryPin != meshtastic_Config_LoRaConfig_RegionCode_UNSET;
            const RegionInfo *swapRegion = pinned ? nullptr : radioPathRegionSwapForPreset(region->code, lora.modem_preset);
            if (swapRegion) {
                rec.code = RadioPathIssue::PresetRegionSwap;
                rec.swapRegion = swapRegion->code;
                addIssue(out, rec);
                if (!clamp) {
                    out.valid = false;
                    return false;
                }
                lora.region = swapRegion->code;
                region = swapRegion;
                checkBw = modemPresetToBwKHz(lora.modem_preset, region->wideLora);
            } else {
                rec.code = RadioPathIssue::PresetInvalidForRegion;
                addIssue(out, rec);
                if (!clamp) {
                    out.valid = false;
                    return false;
                }
                lora.modem_preset = region->getDefaultPreset();
                checkBw = modemPresetToBwKHz(lora.modem_preset, region->wideLora);
            }
        }
    } else {
        checkBw = clampBandwidthKHz(bwCodeToKHz(lora.bandwidth));
    }

    const float freqSlotWidth = region->profile->spacing + (region->profile->padding * 2) + (checkBw / 1000);
    if ((region->freqEnd - region->freqStart) < freqSlotWidth) {
        RadioPathIssueRecord rec;
        rec.code = RadioPathIssue::BandwidthExceedsRegion;
        rec.region = region->code;
        rec.bandwidthKHz = checkBw;
        rec.spanKHz = (region->freqEnd - region->freqStart) * 1000.0f;
        addIssue(out, rec);
        if (!clamp) {
            out.valid = false;
            return false;
        }
        lora.bandwidth = bwKHzToCode(modemPresetToBwKHz(region->getDefaultPreset(), region->wideLora));
    }

    const char *presetName = DisplayFormatters::getModemPresetDisplayName(lora.modem_preset, false, lora.use_preset);
    const char *leadName = (rawLeadChannelName && *rawLeadChannelName) ? rawLeadChannelName : presetName;
    bool usesDefaultSlot = false;
    if (lora.override_frequency == 0) {
        const uint32_t numFreqSlots = radioPathFrequencySlotCount(lora, region);
        meshtastic_Config_LoRaConfig unpinned = lora;
        unpinned.channel_num = 0;
        const uint32_t derivedSlot = radioPathResolveFrequencySlot(unpinned, rawLeadChannelName, region);
        usesDefaultSlot = (lora.channel_num == 0) || (lora.channel_num == derivedSlot);
        if (lora.channel_num > numFreqSlots) {
            RadioPathIssueRecord rec;
            rec.code = RadioPathIssue::ChannelNumberInvalid;
            rec.region = region->code;
            rec.slot = lora.channel_num;
            rec.maxSlots = numFreqSlots;
            addIssue(out, rec);
            if (!clamp) {
                out.valid = false;
                return false;
            }
            lora.channel_num = 0;
            usesDefaultSlot = true;
        }
    }
    out.usesDefaultFrequencySlot = usesDefaultSlot;
    out.customChannelName = strcmp(leadName, presetName) != 0;

    float bwKHz = 0;
    uint8_t sf = 0;
    uint8_t cr = 0;
    if (lora.use_preset) {
        uint8_t presetCr = 0;
        modemPresetToParams(lora.modem_preset, region->wideLora, bwKHz, sf, presetCr);
        cr = presetCr;
        if (lora.coding_rate >= 5 && lora.coding_rate <= 8 && lora.coding_rate > presetCr)
            cr = lora.coding_rate;
    } else {
        bwKHz = clampBandwidthKHz(bwCodeToKHz(lora.bandwidth));
        sf = lora.spread_factor;
        cr = lora.coding_rate;
    }

    if (sf < LORA_SF_MIN || sf > LORA_SF_MAX || cr < LORA_CR_MIN || cr > LORA_CR_MAX || bwKHz <= 0.0f || !(bwKHz > 0.0f)) {
        RadioPathIssueRecord rec;
        rec.code = RadioPathIssue::InvalidModulation;
        rec.region = region->code;
        rec.preset = lora.modem_preset;
        addIssue(out, rec);
        if (!clamp) {
            out.valid = false;
            return false;
        }
        if (!lora.use_preset) {
            lora.spread_factor = clampSpreadFactor(lora.spread_factor);
            lora.coding_rate = clampCodingRate(lora.coding_rate);
        }
        sf = lora.use_preset ? sf : lora.spread_factor;
        cr = lora.use_preset ? cr : lora.coding_rate;
        bwKHz = lora.use_preset ? bwKHz : clampBandwidthKHz(bwCodeToKHz(lora.bandwidth));
    }

    int8_t power = lora.tx_power;
    if ((power == 0) || ((power > region->powerLimit) && !options.licensed))
        power = region->powerLimit;
    if (power == 0)
        power = 17;

    uint32_t slot = 0;
    float frequency = 0;
    if (lora.override_frequency != 0) {
        frequency = lora.override_frequency;
        slot = RADIO_PATH_SLOT_OVERRIDE;
    } else {
        slot = radioPathResolveFrequencySlot(lora, rawLeadChannelName, region) - 1;
        const float width = region->profile->spacing + (region->profile->padding * 2) + (bwKHz / 1000);
        frequency = region->freqStart + (bwKHz / 2000) + region->profile->padding + (slot * width);
    }
    frequency += lora.frequency_offset;

    const float halfBwMHz = bwKHz / 2000.0f;
    const bool overrideFrequency = lora.override_frequency != 0;
    const float baseFrequency = frequency - lora.frequency_offset;
    // Slot-derived centres keep their documented overhang, but a frequency offset may not move the
    // occupied bandwidth further outside the band than the documented slot already did.
    const float allowedLow = overrideFrequency ? region->freqStart : std::min(region->freqStart, baseFrequency - halfBwMHz);
    const float allowedHigh = overrideFrequency ? region->freqEnd : std::max(region->freqEnd, baseFrequency + halfBwMHz);
    const bool bandOk = overrideFrequency
                            ? ((frequency - halfBwMHz >= region->freqStart) && (frequency + halfBwMHz <= region->freqEnd))
                            : ((baseFrequency >= region->freqStart) && (baseFrequency <= region->freqEnd) &&
                               (frequency - halfBwMHz >= allowedLow) && (frequency + halfBwMHz <= allowedHigh));
    if (!std::isfinite(frequency) || !std::isfinite(bwKHz) || !(bwKHz > 0.0f) || !bandOk ||
        (overrideFrequency && region->code == meshtastic_Config_LoRaConfig_RegionCode_UNSET)) {
        RadioPathIssueRecord rec;
        rec.code = RadioPathIssue::OverrideFrequencyOutOfBand;
        rec.region = region->code;
        rec.preset = lora.modem_preset;
        rec.bandwidthKHz = bwKHz;
        addIssue(out, rec);
        out.valid = false;
        return false;
    }

    RadioPath &path = out.path;
    path.frequencyMHz = frequency;
    path.bandwidthKHz = bwKHz;
    path.frequencyOffsetMHz = lora.frequency_offset;
    path.slot = slot;
    path.preambleLength = region->wideLora ? RADIO_PATH_PREAMBLE_WIDE : RADIO_PATH_PREAMBLE_SUBGHZ;
    path.syncWord = RADIO_PATH_SYNC_WORD;
    path.flags = RADIO_PATH_FLAG_EXPLICIT_HEADER | RADIO_PATH_FLAG_CRC;
    if (radioPathLdroEnabled(sf, bwKHz))
        path.flags |= RADIO_PATH_FLAG_LDRO;
    if (region->wideLora)
        path.flags |= RADIO_PATH_FLAG_WIDE_LORA;
    path.region = region->code;
    path.preset = lora.modem_preset;
    path.spreadFactor = sf;
    path.codingRate = cr;
    path.rxGain = lora.sx126x_rx_boosted_gain ? 1 : 0;
    path.fem = (uint8_t)lora.fem_lna_mode;
    path.nominalPower = lora.tx_power;
    path.power = power;
    path.usePreset = lora.use_preset;

    out.canonical = lora;
    out.canonical.tx_power = power;
    out.valid = true;
    return true;
}

bool radioPathPresetForBandwidthAndSf(meshtastic_Config_LoRaConfig_RegionCode regionCode, float bandwidthKHz,
                                      uint8_t spreadFactor, meshtastic_Config_LoRaConfig_ModemPreset &preset)
{
    const RegionInfo *region = getRegion(regionCode);
    if (!region || region->code != regionCode)
        return false;
    for (const meshtastic_Config_LoRaConfig_ModemPreset *p = region->getAvailablePresets(); *p != MODEM_PRESET_END; p++) {
        float presetBw = 0;
        uint8_t presetSf = 0, presetCr = 0;
        modemPresetToParams(*p, region->wideLora, presetBw, presetSf, presetCr);
        if (presetSf == spreadFactor && std::fabs(presetBw - bandwidthKHz) < 1e-3f) {
            preset = *p;
            return true;
        }
    }
    return false;
}

const char *radioPathSidebandChannelName(const RadioPath &path)
{
    meshtastic_Config_LoRaConfig_ModemPreset preset;
    if (!radioPathPresetForBandwidthAndSf(path.region, path.bandwidthKHz, path.spreadFactor, preset))
        return nullptr;
    const char *name = DisplayFormatters::getModemPresetDisplayName(preset, false, true);
    return name && strcmp(name, "Invalid") != 0 ? name : nullptr;
}

uint32_t radioPathPresetDefaultSlot(meshtastic_Config_LoRaConfig_RegionCode regionCode,
                                    meshtastic_Config_LoRaConfig_ModemPreset preset)
{
    const RegionInfo *region = getRegion(regionCode);
    if (!region || region->code != regionCode || !region->supportsPreset(preset))
        return 0;
    meshtastic_Config_LoRaConfig probe = meshtastic_Config_LoRaConfig_init_zero;
    probe.region = region->code;
    probe.use_preset = true;
    probe.modem_preset = preset;
    probe.channel_num = 0;
    probe.override_frequency = 0;
    return radioPathResolveFrequencySlot(probe, "", region);
}

uint32_t radioPathSlotNumber(const RadioPath &path)
{
    return path.slot == RADIO_PATH_SLOT_OVERRIDE ? 0 : path.slot + 1;
}

bool radioPathPresetMatchesDefaultFrequency(const RadioPath &path, meshtastic_Config_LoRaConfig_ModemPreset preset)
{
    const RegionInfo *region = getRegion(path.region);
    const uint32_t slot = radioPathPresetDefaultSlot(path.region, preset);
    if (!region || region->code != path.region || !slot)
        return false;
    const float bwKHz = modemPresetToBwKHz(preset, region->wideLora);
    const float width = region->profile->spacing + (region->profile->padding * 2) + (bwKHz / 1000.0f);
    if (!(width > 0.0f))
        return false;
    const float frequency =
        region->freqStart + (bwKHz / 2000.0f) + region->profile->padding + ((slot - 1) * width) + path.frequencyOffsetMHz;
    return std::fabs(frequency - path.frequencyMHz) < 1e-3f;
}

bool radioPathSidebandChannelMatch(const RadioPath &path, const meshtastic_Channel &channel, bool *offDefaultSlot)
{
    if (!channel.has_settings || channel.role == meshtastic_Channel_Role_DISABLED || channel.settings.name[0] == '\0')
        return false;
    meshtastic_Config_LoRaConfig_ModemPreset preset;
    if (!radioPathPresetForBandwidthAndSf(path.region, path.bandwidthKHz, path.spreadFactor, preset))
        return false;
    if (strcmp(channel.settings.name, DisplayFormatters::getModemPresetDisplayName(preset, false, true)) != 0)
        return false;
    if (offDefaultSlot)
        *offDefaultSlot = !radioPathPresetMatchesDefaultFrequency(path, preset);
    return true;
}

void radioPathAssignSidebandChannels(const RadioPath *paths, const int8_t *parentIds, uint8_t count, uint8_t *channelMasks,
                                     uint8_t *pathChannels, Channels &channels, bool *offDefaultSlots)
{
    if (!paths || !parentIds || !channelMasks || count == 0)
        return;
    if (offDefaultSlots)
        for (uint8_t i = 0; i < count; i++)
            offDefaultSlots[i] = false;
    const uint8_t primary = channels.getPrimaryIndex();
    for (uint8_t i = 1; i < count; i++) {
        if (parentIds[i] < 0 || parentIds[i] >= MAX_RADIO_PATHS)
            continue;
        bool matched = false;
        bool offDefault = false;
        for (uint8_t ch = 0; ch < MAX_NUM_CHANNELS && ch < channels.getNumChannels(); ch++) {
            bool channelOffDefault = false;
            if (ch == primary || !radioPathSidebandChannelMatch(paths[i], channels.getByIndex(ch), &channelOffDefault))
                continue;
            matched = true;
            offDefault = offDefault || channelOffDefault;
            // A sideband takes the channel off path 0; an explicit beacon target that named it keeps its bit.
            channelMasks[ch] &= (uint8_t)~1u;
            channelMasks[ch] |= (uint8_t)(1u << i);
            if (pathChannels && pathChannels[i] == 0xff)
                pathChannels[i] = ch;
        }
        if (offDefaultSlots && matched)
            offDefaultSlots[i] = offDefault;
    }
}

bool validateRadioPathConfig(const meshtastic_Config_LoRaConfig &candidate, RadioPathIssue *issue)
{
    RadioPathResolution res;
    const bool ok = resolveRadioPath(candidate, "", RadioPathResolveOptions{}, false, res);
    if (issue)
        *issue = res.issueCount ? res.issues[0].code : RadioPathIssue::None;
    return ok;
}

RadioDiscoveryCorrection radioDiscoveryRegionCorrection(meshtastic_Config_LoRaConfig_RegionCode configuredRegion,
                                                        bool radioIdentified, bool radioSupportsWideLora,
                                                        bool radioSupportsSubGhz)
{
    RadioDiscoveryCorrection correction;
    if (!radioIdentified || configuredRegion == meshtastic_Config_LoRaConfig_RegionCode_UNSET)
        return correction;
    if (configuredRegion == meshtastic_Config_LoRaConfig_RegionCode_LORA_24 && !radioSupportsWideLora) {
        correction.applies = true;
        correction.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    } else if (configuredRegion != meshtastic_Config_LoRaConfig_RegionCode_LORA_24 && !radioSupportsSubGhz &&
               radioSupportsWideLora) {
        correction.applies = true;
        correction.region = meshtastic_Config_LoRaConfig_RegionCode_LORA_24;
    }
    return correction;
}

bool radioPathLdroEnabled(uint8_t sf, float bandwidthKHz)
{
    if (sf < 5 || sf > 12 || !(bandwidthKHz > 0.0f))
        return false;
    return ((float)(1u << sf) / bandwidthKHz) >= 16.0f;
}

uint32_t radioPathTimeOnAirMsec(const RadioPath &path, uint32_t totalPacketLen)
{
    const float bandwidthHz = path.bandwidthKHz * 1000.0f;
    if (!(bandwidthHz > 0.0f) || path.spreadFactor < 5 || path.spreadFactor > 12 || path.codingRate < 5 || path.codingRate > 8)
        return 0;
    const float tSym = (1 << path.spreadFactor) / bandwidthHz;
    const bool lowDataOptEn = radioPathLdroEnabled(path.spreadFactor, path.bandwidthKHz);
    const float tPreamble = (path.preambleLength + 4.25f) * tSym;
    const float numPayloadSym =
        8 +
        std::max(ceilf((8.0f * totalPacketLen - 4 * path.spreadFactor + 28 + 16) / (4 * (path.spreadFactor - 2 * lowDataOptEn))) *
                     path.codingRate,
                 0.0f);
    return (uint32_t)((tPreamble + numPayloadSym * tSym) * 1000.0f);
}

RadioPathIssue validateRadioPathForHardware(const RadioPath &path, bool licensed, bool supportsWideLora, bool supportsSubGhz,
                                            meshtastic_Config_LoRaConfig_RegionCode regulatoryPin)
{
    const RegionInfo *region = getRegion(path.region);
    if (region->code != path.region || path.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET ||
        (regulatoryPin != meshtastic_Config_LoRaConfig_RegionCode_UNSET && path.region != regulatoryPin))
        return RadioPathIssue::RegionUnrecognized;
    if (region->profile->licensedOnly && !licensed)
        return RadioPathIssue::RegionRequiresLicense;
    if ((region->wideLora && !supportsWideLora) || (!region->wideLora && !supportsSubGhz))
        return RadioPathIssue::RadioUnsupported;
    if (!std::isfinite(path.frequencyMHz) || !std::isfinite(path.frequencyOffsetMHz) || !std::isfinite(path.bandwidthKHz) ||
        path.spreadFactor < LORA_SF_MIN || path.spreadFactor > LORA_SF_MAX || path.codingRate < LORA_CR_MIN ||
        path.codingRate > LORA_CR_MAX || !(path.bandwidthKHz > 0.0f))
        return RadioPathIssue::InvalidModulation;
    const float halfBwMHz = path.bandwidthKHz / 2000.0f;
    const float baseFrequency = path.frequencyMHz - path.frequencyOffsetMHz;
    const float width = region->profile->spacing + 2 * region->profile->padding + path.bandwidthKHz / 1000.0f;
    const float documentedCenter = region->freqStart + path.bandwidthKHz / 2000.0f + region->profile->padding + path.slot * width;
    const bool documentedSlot =
        path.slot != RADIO_PATH_SLOT_OVERRIDE && width > 0.0f && std::fabs(baseFrequency - documentedCenter) < 1e-3f;
    const float allowedLow = documentedSlot ? std::min(region->freqStart, baseFrequency - halfBwMHz) : region->freqStart;
    const float allowedHigh = documentedSlot ? std::max(region->freqEnd, baseFrequency + halfBwMHz) : region->freqEnd;
    if (!(baseFrequency >= region->freqStart) || !(baseFrequency <= region->freqEnd) ||
        !(path.frequencyMHz - halfBwMHz >= allowedLow) || !(path.frequencyMHz + halfBwMHz <= allowedHigh))
        return RadioPathIssue::OverrideFrequencyOutOfBand;
    if ((path.power > region->powerLimit) && !licensed)
        return RadioPathIssue::InvalidModulation;
    return RadioPathIssue::None;
}
