#pragma once

#include <cstddef>
#include <cstdint>

/// The Flipper's characteristics cap out here regardless of the negotiated MTU.
constexpr size_t FLIPPER_LINK_MAX_CHUNK = 244;

/// Largest payload one ATT write may carry: the MTU less the 3 byte ATT header, up to the Flipper's own cap.
constexpr size_t flipperLinkChunkSize(uint16_t mtu)
{
    constexpr uint16_t minMtu = 23; // BLE minimum, also covers ble_att_mtu() returning 0 for a dropped link
    const size_t payload = (mtu < minMtu ? minMtu : mtu) - 3;
    return payload < FLIPPER_LINK_MAX_CHUNK ? payload : FLIPPER_LINK_MAX_CHUNK;
}

/// Byte FIFO that drops the oldest data when full: the 0x94C3 framing resyncs, so losing the tail of
/// a stale frame costs less than losing the head of a fresh one.
template <size_t N> class FlipperLinkBuffer
{
  public:
    void push(uint8_t c)
    {
        buf[(tail + count) % N] = c;
        if (count == N)
            tail = (tail + 1) % N;
        else
            count++;
    }

    /// Next byte, or -1 when empty.
    int peek() const { return count ? buf[tail] : -1; }

    int pop()
    {
        const int c = peek();
        if (count) {
            tail = (tail + 1) % N;
            count--;
        }
        return c;
    }

    size_t size() const { return count; }
    void clear() { tail = count = 0; }

  private:
    uint8_t buf[N] = {0};
    size_t tail = 0; // read index
    size_t count = 0;
};
