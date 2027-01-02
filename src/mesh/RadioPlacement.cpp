#include "configuration.h"
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
#include "RadioListenSet.h"
#include "RadioPlacement.h"
#include <cmath>

// Heard by the same detector: power and coding rate don't matter to a receiver.
static bool sameReception(const RadioPath &a, const RadioPath &b)
{
    return std::fabs(a.frequencyMHz - b.frequencyMHz) < 1e-4f && std::fabs(a.bandwidthKHz - b.bandwidthKHz) < 1e-4f &&
           a.spreadFactor == b.spreadFactor && a.syncWord == b.syncWord && a.flags == b.flags;
}

RadioPlacement planRadioPlacement(const RadioPath *paths, uint8_t count, uint8_t transmitOnly, const RadioCapability *radios,
                                  bool licensed, meshtastic_Config_LoRaConfig_RegionCode regulatoryPin)
{
    RadioPlacement out;
    if (!paths || !count || count > MAX_RADIO_PATHS) {
        out.home[0] = RADIO_PATH_INVALID_ID;
        return out;
    }
    auto canCarry = [&](uint8_t radio, uint8_t id) {
        return (radio == 0 || radios[radio].usable) &&
               validateRadioPathForHardware(paths[id], licensed, radios[radio].wideLora, radios[radio].subGhz, regulatoryPin) ==
                   RadioPathIssue::None;
    };
    // An LR2021 refuses a listen path the others take, such as one with a very short preamble
    auto canListen = [&](uint8_t radio, uint8_t id) {
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
        if (radios[radio].detectors > 1 && validateListenSet(&paths[id], 1) != ListenSetIssue::None)
            return false;
#endif
        return canCarry(radio, id);
    };
    uint8_t placed = 0; // bit per path whose radio is settled

    for (uint8_t radio = 0; radio < MESHTASTIC_MAX_RADIOS; radio++) {
        if (radio) {
            for (uint8_t id = 1; id < count && out.home[radio] == RADIO_PATH_INVALID_ID; id++)
                if (!((placed | transmitOnly) & (1u << id)) && canListen(radio, id))
                    out.home[radio] = id;
            if (out.home[radio] == RADIO_PATH_INVALID_ID)
                continue;
        }
        const uint8_t home = out.home[radio];
        uint8_t heard = (uint8_t)(1u << home);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
        if (radios[radio].detectors > 1) {
            // The LR2021 driver makes its listen set from the same rules and the same candidates
            ListenCandidate candidates[MAX_RADIO_PATHS];
            uint8_t candidateCount = 0;
            for (uint8_t id = home; id < count; id++) {
                if (id != home && (((placed | transmitOnly) & (1u << id)) || !canCarry(radio, id)))
                    continue;
                ListenCandidate &c = candidates[candidateCount++];
                c.path = paths[id];
                c.pathId = c.order = id;
                c.kind = id == home ? ListenCandidateKind::Lead : ListenCandidateKind::Explicit;
            }
            ListenSetBuildOptions options;
            options.autoSidebands = false;
            const ListenSetPlan plan = buildListenSet(candidates, candidateCount, options);
            for (uint8_t i = 0; i < plan.count; i++)
                heard |= (uint8_t)(1u << plan.entries[i].pathId);
        }
#endif
        out.listening |= heard;
        for (uint8_t id = 0; id < count; id++) {
            bool here = heard & (1u << id);
            // A second row for what a detector already hears (another power, say) must not claim a radio of its own
            for (uint8_t other = 0; !here && !(placed & (1u << id)) && other < count; other++)
                here = (heard & (1u << other)) && sameReception(paths[id], paths[other]) && canCarry(radio, id);
            if (here) {
                out.radioOf[id] = radio;
                placed |= (uint8_t)(1u << id);
            }
        }
    }

    for (uint8_t id = 1; id < count; id++) {
        if (placed & (1u << id))
            continue;
        for (uint8_t radio = MESHTASTIC_MAX_RADIOS - 1; radio > 0; radio--)
            if (out.home[radio] != RADIO_PATH_INVALID_ID && canCarry(radio, id)) {
                out.radioOf[id] = radio;
                break;
            }
    }
    return out;
}
#endif
