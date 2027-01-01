#pragma once

#include <stdint.h>

// Minimal QR encoder: ECC level M, versions 1-6 (21-41 modules, up to 106 bytes), byte mode only.

#define QR_ENCODE_MAX_VERSION 6
#define QR_ENCODE_SIZE(version) (4 * (version) + 17)
#define QR_ENCODE_BUFFER_SIZE(version) ((QR_ENCODE_SIZE(version) * QR_ENCODE_SIZE(version) + 7) / 8)

struct QrEncode {
    uint8_t version;
    uint8_t size;
    uint8_t mask;
    uint8_t *modules;
};

// modules must hold QR_ENCODE_BUFFER_SIZE(QR_ENCODE_MAX_VERSION) bytes; picks the smallest version that fits.
bool qrEncodeText(QrEncode *qr, uint8_t *modules, const char *text);
// Width in modules of the symbol qrEncodeText() would produce, without encoding; 0 if the text does not fit
uint8_t qrEncodeSize(const char *text);

// true for a dark module; false outside the symbol
bool qrGetModule(const QrEncode *qr, uint8_t x, uint8_t y);

// Whether the BLE Pair link may carry this PIN. A passkey has six digits but admin config stores any fixed_pin,
// and clients drop a pin below 100000 (meshtastic/design#177), so offering one only enlarges the symbol.
constexpr bool qrPairLinkCarriesPin(uint32_t pin)
{
    return pin >= 100000 && pin <= 999999;
}
