#pragma once

#include "mesh/CryptoEngine.h"
#include "mesh/RadioInterface.h"

#include <cstddef>
#include <cstdint>

/**
 * The sender's wire limits: how many bytes an item-frame body may use and how many short IDs a
 * listing or item-request frame may carry. The host builds them; nothing here reads config.
 *
 * Only the sender is clamped. Parsing still accepts the full wire maxima, so a peer that sends
 * wider frames is understood rather than refused.
 */
namespace sfppwire
{

// Signed Data around a body: portnum, payload tag + 2-byte length, the bitfield every originated packet
// carries, signature tag + length. With the 64-byte signature and 16-byte header, 166 bytes remain.
constexpr size_t kFrameDataEnvelopeBytes = 2 + 1 + 2 + 2 + 2;
constexpr size_t kMaxFrameBodyBytes =
    MAX_LORA_PAYLOAD_LEN - MESHTASTIC_HEADER_LENGTH - XEDDSA_SIGNATURE_SIZE - kFrameDataEnvelopeBytes;
static_assert(kMaxFrameBodyBytes == 166, "a signed item frame must use exactly the LoRa payload budget");

// The configurable ranges: the item-frame body and the short IDs per frame.
constexpr size_t kMinFrameBodyBytes = 48;
constexpr size_t kMaxShortIds = 40;
constexpr size_t kMinShortIdsPerFrame = 4;

struct WireLimits {
    size_t itemBodyMax = kMaxFrameBodyBytes;
    size_t maxIdsPerFrame = kMaxShortIds;
};

// The configured body limit, clamped to [kMinFrameBodyBytes, kMaxFrameBodyBytes].
size_t maxFrameBodyBytes(const WireLimits &limits);

// The configured short IDs per frame, clamped to the YAML range and then to the signed page ceiling.
size_t maxShortIdsPerFrame(const WireLimits &limits);

} // namespace sfppwire
