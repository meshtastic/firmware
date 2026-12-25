#include "KissCodec.h"
#if !MESHTASTIC_EXCLUDE_KISS_CODEC

namespace meshtastic::transport
{

KissCodec::Result KissCodec::encode(uint8_t port, const uint8_t *payload, size_t length, uint8_t *output, size_t capacity,
                                    size_t &written)
{
    written = 0;
    if (port > 15 || !output || (!payload && length))
        return Result::InvalidArgument;
    const size_t overhead = port == 12 ? 4 : 3;
    if (capacity < overhead || length > capacity - overhead)
        return Result::BufferTooSmall;
    size_t needed = overhead + length;
    for (size_t i = 0; i < length; ++i) {
        if (payload[i] == FEND || payload[i] == FESC) {
            if (needed == capacity)
                return Result::BufferTooSmall;
            ++needed;
        }
    }
    output[written++] = FEND;
    if (port == 12) {
        output[written++] = FESC;
        output[written++] = TFEND;
    } else {
        output[written++] = static_cast<uint8_t>(port << 4);
    }
    for (size_t i = 0; i < length; ++i) {
        if (payload[i] == FEND || payload[i] == FESC) {
            output[written++] = FESC;
            output[written++] = payload[i] == FEND ? TFEND : TFESC;
        } else {
            output[written++] = payload[i];
        }
    }
    output[written++] = FEND;
    return Result::Ok;
}

KissParser::KissParser(uint8_t *buffer, size_t capacity) : buffer(buffer), capacity(buffer ? capacity : 0) {}

void KissParser::reset()
{
    state = State::Seeking;
    length = frameLength = 0;
    framePort = 0;
    haveType = false;
}

KissParser::Event KissParser::append(uint8_t byte)
{
    if (!haveType) {
        haveType = true;
        if (byte & 0x0f) {
            state = State::Discarding;
            return Event::UnsupportedCommand;
        }
        framePort = byte >> 4;
    } else {
        if (length == capacity) {
            state = State::Discarding;
            return Event::Oversized;
        }
        buffer[length++] = byte;
    }
    return Event::None;
}

KissParser::Event KissParser::feed(uint8_t byte)
{
    if (byte == KissCodec::FEND) {
        Event event = Event::None;
        if (state == State::Collecting && haveType) {
            frameLength = length;
            event = Event::Frame;
        } else if (state == State::Escaped) {
            event = Event::MalformedEscape;
        }
        state = State::Collecting;
        length = 0;
        haveType = false;
        return event;
    }
    if (state == State::Seeking || state == State::Discarding)
        return Event::None;
    if (state == State::Escaped) {
        if (byte != KissCodec::TFEND && byte != KissCodec::TFESC) {
            state = State::Discarding;
            return Event::MalformedEscape;
        }
        state = State::Collecting;
        return append(byte == KissCodec::TFEND ? KissCodec::FEND : KissCodec::FESC);
    }
    if (byte == KissCodec::FESC) {
        state = State::Escaped;
        return Event::None;
    }
    return append(byte);
}

} // namespace meshtastic::transport
#endif // !MESHTASTIC_EXCLUDE_KISS_CODEC
