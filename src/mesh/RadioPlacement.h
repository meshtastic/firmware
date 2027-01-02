#pragma once

#include "RadioPath.h"

/**
 * Which of the node's radios serves each path.
 *
 *   Home path   Where a radio sits and listens between transmissions. Radio 0's is always path 0, the lead path.
 *   Listening   A path one of the radio's detectors receives on: its home, and on an LR2021 whatever fits beside it.
 *   Visit       A path no detector receives on. Its radio retunes, runs CAD there, sends and goes home.
 *
 * In id order, a path goes to radio 0 if radio 0 can hear it beside the lead path, or becomes radio 1's home if radio 1 has
 * none and can listen on it. What is left is a visit. Radio 1 makes it if it can carry the path and has a home to return to,
 * so the lead path stays heard; otherwise radio 0 does.
 */

struct RadioCapability {
    bool wideLora = false;
    bool subGhz = true;
    uint8_t detectors = 1; // receivers that can share one frequency and bandwidth: 4 on the LR2021
    bool usable = false;   // false for a radio that is missing or failed; radio 0 is always planned for
};

struct RadioPlacement {
    uint8_t radioOf[MAX_RADIO_PATHS] = {};
    uint8_t home[MESHTASTIC_MAX_RADIOS]; // path id, or RADIO_PATH_INVALID_ID for a radio with nothing to do
    uint8_t listening = 0;               // bit per path id
    RadioPlacement()
    {
        for (uint8_t &id : home)
            id = RADIO_PATH_INVALID_ID;
        home[0] = 0;
    }
};

/// Pure planner. Bits in transmitOnly keep a path off every detector.
RadioPlacement planRadioPlacement(const RadioPath *paths, uint8_t count, uint8_t transmitOnly, const RadioCapability *radios,
                                  bool licensed, meshtastic_Config_LoRaConfig_RegionCode regulatoryPin);
