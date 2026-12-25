#pragma once

#ifndef MESHTASTIC_EXCLUDE_KISS_CODEC
#if defined(MESHTASTIC_MINIMIZE_BUILD) || (defined(ARDUINO) && !defined(ARCH_PORTDUINO))
#define MESHTASTIC_EXCLUDE_KISS_CODEC 1
#else
#define MESHTASTIC_EXCLUDE_KISS_CODEC 0
#endif
#endif

#if !MESHTASTIC_EXCLUDE_KISS_CODEC

#include <cstddef>
#include <cstdint>

namespace meshtastic::transport
{

class KissCodec
{
  public:
    static constexpr uint8_t FEND = 0xc0;
    static constexpr uint8_t FESC = 0xdb;
    static constexpr uint8_t TFEND = 0xdc;
    static constexpr uint8_t TFESC = 0xdd;
    enum class Result { Ok, InvalidArgument, BufferTooSmall };

    // Data commands only, ports 0-15. Buffers must not overlap. Empty payloads are allowed.
    static Result encode(uint8_t port, const uint8_t *payload, size_t length, uint8_t *output, size_t capacity, size_t &written);
};

class KissParser
{
  public:
    enum class Event { None, Frame, MalformedEscape, Oversized, UnsupportedCommand };

    // Caller owns storage for the decoded payload, exclusive of the KISS type byte.
    KissParser(uint8_t *buffer, size_t capacity);
    void reset();
    Event feed(uint8_t byte);
    uint8_t port() const { return framePort; }
    size_t size() const { return frameLength; }
    const uint8_t *data() const { return buffer; }

  private:
    enum class State { Seeking, Collecting, Escaped, Discarding };
    Event append(uint8_t byte);
    uint8_t *buffer;
    size_t capacity;
    size_t length = 0;
    size_t frameLength = 0;
    uint8_t framePort = 0;
    bool haveType = false;
    State state = State::Seeking;
};

} // namespace meshtastic::transport
#endif // !MESHTASTIC_EXCLUDE_KISS_CODEC
