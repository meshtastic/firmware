#include "Ax25UiCodec.h"
#if !MESHTASTIC_EXCLUDE_AX25_UI_CODEC
#include <cstring>

namespace meshtastic::transport
{
namespace
{
bool isCallsignCharacter(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool validAddress(const Ax25UiCodec::Address &address)
{
    if (address.ssid > 15 || !address.callsign[0])
        return false;
    for (size_t i = 0; i < sizeof(address.callsign); ++i) {
        if (!address.callsign[i])
            return true;
        if (i == 6 || !isCallsignCharacter(address.callsign[i]))
            return false;
    }
    return false;
}

void encodeAddress(const Ax25UiCodec::Address &address, bool last, bool commandBit, uint8_t *output)
{
    size_t length = strlen(address.callsign);
    for (size_t i = 0; i < 6; ++i)
        output[i] = static_cast<uint8_t>((i < length ? address.callsign[i] : ' ') << 1);
    output[6] = static_cast<uint8_t>(0x60 | (address.ssid << 1) | (commandBit ? 0x80 : 0) | (last ? 1 : 0));
}

bool decodeAddress(const uint8_t *input, Ax25UiCodec::Address &address)
{
    bool padding = false;
    size_t length = 0;
    for (size_t i = 0; i < 6; ++i) {
        if (input[i] & 1)
            return false;
        char c = static_cast<char>(input[i] >> 1);
        if (c == ' ') {
            padding = true;
        } else {
            if (padding || !isCallsignCharacter(c))
                return false;
            address.callsign[length++] = c;
        }
    }
    address.callsign[length] = '\0';
    address.ssid = (input[6] >> 1) & 15;
    return length != 0 && (input[6] & 0x60) == 0x60;
}
} // namespace

bool Ax25UiCodec::parseAddress(const char *text, Address &address)
{
    address = {};
    if (!text)
        return false;
    Address parsed;
    size_t i = 0;
    while (i < 6 && isCallsignCharacter(text[i])) {
        parsed.callsign[i] = text[i];
        ++i;
    }
    if (!i)
        return false;
    if (text[i] == '-') {
        ++i;
        if (text[i] < '0' || text[i] > '9')
            return false;
        unsigned ssid = static_cast<unsigned>(text[i++] - '0');
        if (text[i] >= '0' && text[i] <= '9') {
            ssid = ssid * 10 + static_cast<unsigned>(text[i++] - '0');
        }
        if (ssid > 15)
            return false;
        parsed.ssid = static_cast<uint8_t>(ssid);
    }
    if (text[i])
        return false;
    address = parsed;
    return true;
}

Ax25UiCodec::Result Ax25UiCodec::encode(const Address &destination, const Address &source, const uint8_t *information,
                                        size_t length, uint8_t *output, size_t capacity, size_t &written)
{
    written = 0;
    if (!output || (!information && length))
        return Result::InvalidArgument;
    if (!validAddress(destination) || !validAddress(source))
        return Result::InvalidAddress;
    if (length > MAX_INFORMATION_LENGTH)
        return Result::TooLong;
    if (capacity < HEADER_LENGTH + length)
        return Result::BufferTooSmall;
    encodeAddress(destination, false, true, output);
    encodeAddress(source, true, false, output + 7);
    output[14] = 0x03;
    output[15] = 0xf0;
    if (length)
        memcpy(output + HEADER_LENGTH, information, length);
    written = HEADER_LENGTH + length;
    return Result::Ok;
}

Ax25UiCodec::Result Ax25UiCodec::decode(const uint8_t *input, size_t length, FrameView &frame)
{
    frame = {};
    if (!input)
        return Result::InvalidArgument;
    if (length < HEADER_LENGTH)
        return Result::Truncated;
    if (length > MAX_FRAME_LENGTH)
        return Result::TooLong;
    FrameView decoded;
    if (!decodeAddress(input, decoded.destination) || !decodeAddress(input + 7, decoded.source))
        return Result::InvalidAddress;
    if ((input[6] & 1) || !(input[13] & 1) || input[14] != 0x03 || input[15] != 0xf0)
        return Result::Unsupported;
    const bool destinationC = (input[6] & 0x80) != 0;
    const bool sourceC = (input[13] & 0x80) != 0;
    if (destinationC == sourceC)
        return Result::Unsupported; // legacy v1 C-bit combinations are outside the v2.2 profile
    decoded.command = destinationC;
    decoded.information = input + HEADER_LENGTH;
    decoded.informationLength = length - HEADER_LENGTH;
    frame = decoded;
    return Result::Ok;
}

} // namespace meshtastic::transport
#endif // !MESHTASTIC_EXCLUDE_AX25_UI_CODEC
