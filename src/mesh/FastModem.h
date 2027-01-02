#pragma once

#include <stdint.h>

// Build flag for images with no room for GFSK (STM32WL). Code behind HAS_FAST_MODEM or isFastModem() is then dropped by the
// compiler; virtual functions, which it would keep for their vtable slot, are left out with #if.
#if MESHTASTIC_EXCLUDE_FAST_MODEM
static constexpr bool HAS_FAST_MODEM = false;
#else
static constexpr bool HAS_FAST_MODEM = true;
#endif

enum RadioModulation : uint8_t { MODULATION_LORA = 0, MODULATION_GFSK };

/// Sync word of every non-LoRa preset. No chip resets to it, so reading it back shows whether the chip kept its settings
static constexpr uint8_t FAST_SYNC_WORD[4] = {0x2D, 0x4B, 0xD4, 0x93};

/// Physical parameters of a non-LoRa preset
struct FastModemParams {
    RadioModulation modulation = MODULATION_LORA;
    uint16_t bitrateKbps = 0;  // raw on-air bit rate
    float bwKHz = 0;           // channel width, used for channel planning
    int8_t sensitivityDbm = 0; // SX1262 datasheet, BER 0.1 %, interpolated between its rows
    float freqDevKHz = 0;
    float rxBwKHz = 0; // receiver filter, DSB
};

/// GFSK time on air in microseconds: preamble, 4-byte sync word, length field, payload, 2-byte CRC
inline uint32_t gfskPacketTimeUs(uint32_t pl, uint32_t bitrateKbps, uint32_t preambleBits, uint32_t lengthFieldBits)
{
    uint32_t bits = preambleBits + 32 + lengthFieldBits + 8 * pl + 16;
    return (bits * 1000 + bitrateKbps - 1) / bitrateKbps;
}
