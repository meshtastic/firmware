#pragma once

#include <math.h>
#include <stdint.h>

// Build flag for images with no room for FLRC/GFSK (STM32WL): with this false the compiler drops the code behind it
#if MESHTASTIC_EXCLUDE_FAST_MODEM
static constexpr bool HAS_FAST_MODEM = false;
#else
static constexpr bool HAS_FAST_MODEM = true;
#endif

enum RadioModulation : uint8_t { MODULATION_LORA = 0, MODULATION_GFSK, MODULATION_FLRC };

/// Physical parameters of the FLRC / GFSK presets: SX128x at 2.4 GHz (FLRC and GFSK), SX126x sub-GHz (GFSK).
/// The narrow presets (NFSK_*) share this path although they are slow: "fast" here means "not LoRa".
struct FastModemParams {
    RadioModulation modulation = MODULATION_LORA;
    float bitrateKbps = 0; // raw on-air bit rate; the narrow presets go below 1 kb/s
    float bwKHz = 0;       // channel width, used for channel planning
    uint8_t crNum = 1;     // FLRC coding rate crNum/crDen (1/1 for GFSK)
    uint8_t crDen = 1;
    int8_t sensitivityDbm = 0; // datasheet (SX1280: PER 1 %; SX1262: BER 0.1 %, interpolated between its rows)
    float freqDevKHz = 0;      // sub-GHz GFSK deviation (the SX128x uses bit rate / 4, modulation index 0.5)
    float rxBwKHz = 0;         // sub-GHz GFSK receiver filter, DSB (the SX128x picks its own from the bit rate)
    uint8_t preambleBits = 32; // sub-GHz GFSK only; the SX128x drivers have their own
    // Frames of the fast presets last ~1 ms, so slots are bounded by MCU latency, not by a LoRa CAD
    uint16_t slotMsec = 1;
    // A receiver must read each frame out before the next one overwrites the chip buffer
    uint16_t minTxGapMsec = 10;
};

/**
 * GFSK time on air in microseconds: preamble, 4-byte sync word, length field, payload, 2-byte CRC. The SX126x and SX128x
 * presets share the sync word and CRC but not the preamble (32 bits, 128 on the narrow presets, vs 24) or the length field (8 vs
 * 9 bits).
 */
inline uint32_t gfskPacketTimeUs(uint32_t pl, float bitrateKbps, uint32_t preambleBits, uint32_t lengthFieldBits)
{
    uint32_t bits = preambleBits + 32 + lengthFieldBits + 8 * pl + 16;
    return (uint32_t)ceilf(bits * 1000.0f / bitrateKbps);
}
