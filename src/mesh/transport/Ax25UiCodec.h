#pragma once

#ifndef MESHTASTIC_EXCLUDE_AX25_UI_CODEC
#if defined(MESHTASTIC_MINIMIZE_BUILD) || (defined(ARDUINO) && !defined(ARCH_PORTDUINO))
#define MESHTASTIC_EXCLUDE_AX25_UI_CODEC 1
#else
#define MESHTASTIC_EXCLUDE_AX25_UI_CODEC 0
#endif
#endif

#if !MESHTASTIC_EXCLUDE_AX25_UI_CODEC

#include <cstddef>
#include <cstdint>

namespace meshtastic::transport
{

class Ax25UiCodec
{
  public:
    static constexpr size_t HEADER_LENGTH = 16;
    static constexpr size_t MAX_INFORMATION_LENGTH = 256;
    static constexpr size_t MAX_FRAME_LENGTH = HEADER_LENGTH + MAX_INFORMATION_LENGTH;

    struct Address {
        char callsign[7] = {};
        uint8_t ssid = 0;
    };

    enum class Result { Ok, InvalidArgument, InvalidAddress, TooLong, BufferTooSmall, Truncated, Unsupported };

    struct FrameView {
        Address destination;
        Address source;
        bool command = true;
        const uint8_t *information = nullptr;
        size_t informationLength = 0;
    };

    // Accept uppercase alphanumerics (1-6), optionally followed by -0 through -15.
    static bool parseAddress(const char *text, Address &address);

    // Buffers must not overlap. No FCS/flags; UI P/F=0, PID F0, no repeater addresses.
    static Result encode(const Address &destination, const Address &source, const uint8_t *information, size_t length,
                         uint8_t *output, size_t capacity, size_t &written);

    // On success the view borrows input until it changes; on failure the view is cleared.
    static Result decode(const uint8_t *input, size_t length, FrameView &frame);
};

} // namespace meshtastic::transport
#endif // !MESHTASTIC_EXCLUDE_AX25_UI_CODEC
