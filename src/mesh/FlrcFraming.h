#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/**
 * FLRC framing for the SX128x fast presets, kept free of radio and Arduino code so it can be tested natively.
 *
 * An FLRC frame carries at most MAX_FRAME bytes. Byte 0 is 0x00 for a whole packet. A packet that does not fit is split
 * into up to 3 equal fragments, each led by 2 bytes: 1|index(2)|count-1(2)|tag(3), then the low byte of the packet id, so
 * fragments of interleaved senders are told apart. Equal shares keep every fragment above FLRC's 6-byte minimum.
 */
namespace flrc
{

static constexpr size_t MAX_FRAME = 127;
static constexpr uint8_t MAX_FRAGMENTS = 3;

/** Frames needed for a packet of len bytes: a whole packet takes a 1-byte header, each fragment 2 */
inline uint8_t fragmentCount(size_t len)
{
    return len < MAX_FRAME ? 1 : (uint8_t)((len + MAX_FRAME - 3) / (MAX_FRAME - 2));
}

/** Payload bytes of fragment idx when a packet of len bytes is split into count frames */
inline size_t fragmentLen(size_t len, uint8_t count, uint8_t idx)
{
    size_t per = (len + count - 1) / count;
    size_t off = (size_t)idx * per;
    return off >= len ? 0 : (len - off < per ? len - off : per);
}

/** Write frame idx of packet[0..len) to out (at least MAX_FRAME bytes); returns the frame length */
inline size_t buildFrame(uint8_t *out, const uint8_t *packet, size_t len, uint8_t count, uint8_t idx, uint8_t tag, uint8_t id)
{
    size_t per = (len + count - 1) / count;
    size_t part = fragmentLen(len, count, idx);
    size_t hdr = 1;
    if (count == 1) {
        out[0] = 0;
    } else {
        out[0] = (uint8_t)(0x80 | (idx << 5) | ((count - 1) << 3) | (tag & 0x07));
        out[1] = id;
        hdr = 2;
    }
    memcpy(out + hdr, packet + (size_t)idx * per, part);
    return part + hdr;
}

/**
 * Receive side. One packet is reassembled at a time; while it is in progress the channel counts as busy (see
 * expectingMore()), so the gaps between its fragments are not taken for an idle channel.
 */
class Reassembler
{
  public:
    enum Result { COMPLETE = 0, PARTIAL = 1, DROPPED = 2, INVALID = 3 };

    /**
     * Take the frame in buf[0..length). COMPLETE leaves the packet in buf and its size in length. A fragment that starts
     * a new packet while another is still being reassembled is dropped, unless that one has gone stale: the packet in
     * progress is not thrown away for a sender that started in its gaps.
     * @param staleMs how long after a fragment the next one may still arrive
     */
    Result accept(uint8_t *buf, size_t &length, uint32_t nowMs, uint32_t staleMs)
    {
        if (length < 2 || length > MAX_FRAME)
            return INVALID;
        uint8_t hdr = buf[0];
        if (!(hdr & 0x80)) {
            length -= 1;
            memmove(buf, buf + 1, length);
            return COMPLETE;
        }
        if (length < 3)
            return DROPPED;
        size_t len = length - 2;
        uint8_t idx = (hdr >> 5) & 0x03, count = ((hdr >> 3) & 0x03) + 1, tag = hdr & 0x07, id = buf[1];
        if (count < 2 || count > MAX_FRAGMENTS || idx >= count)
            return DROPPED;
        bool busy = expectingMore(nowMs);
        if (idx == 0) {
            if (busy && !(tag == tag_ && id == id_))
                return DROPPED; // another sender's packet is half received: keep it
            tag_ = tag;
            id_ = id;
            count_ = count;
            next_ = 0;
            len_ = 0;
        } else if (!busy || idx != next_ || tag != tag_ || id != id_ || count != count_) {
            return DROPPED; // not the fragment the packet in progress is waiting for; that packet is unaffected
        }
        if (len_ + len > sizeof(data_)) {
            next_ = NONE;
            return DROPPED;
        }
        memcpy(data_ + len_, buf + 2, len);
        len_ += len;
        lastMs_ = nowMs;
        staleMs_ = staleMs;
        if (++next_ < count_)
            return PARTIAL;
        memcpy(buf, data_, len_);
        length = len_;
        next_ = NONE;
        return COMPLETE;
    }

    /** A packet is part received and its next fragment is still due */
    bool expectingMore(uint32_t nowMs) const { return next_ != NONE && (uint32_t)(nowMs - lastMs_) <= staleMs_; }

    void reset() { next_ = NONE; }

  private:
    static constexpr uint8_t NONE = 0xFF;
    uint8_t data_[256] = {};
    size_t len_ = 0;
    uint8_t tag_ = 0, id_ = 0, count_ = 0, next_ = NONE;
    uint32_t lastMs_ = 0, staleMs_ = 0;
};

/** Time on air of one FLRC frame of len bytes (SX1280 datasheet 7.3.4), in microseconds */
inline uint32_t frameTimeUs(uint32_t len, uint32_t bitrateKbps, uint8_t crNum, uint8_t crDen, uint32_t preambleBits)
{
    uint32_t uncoded = preambleBits + 21 + 32 + 16; // preamble, sync word header, sync word, header
    uint32_t raw = (len + 2) * 8 + (crNum == crDen ? 0 : 6);
    uint32_t coded = raw * crDen / crNum;
    return (uncoded + coded) * 1000 / bitrateKbps;
}

} // namespace flrc
