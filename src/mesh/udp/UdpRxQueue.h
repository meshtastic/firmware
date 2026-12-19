#pragma once

#include "concurrency/Lock.h"
#include "concurrency/LockGuard.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/// Datagrams taken from the UDP receive task and held for the main loop, which alone may touch the router and the
/// packet pool. Bounded: when it is full, newer datagrams are dropped, as the network may drop them anyway.
template <size_t Slots, size_t MaxLen> class UdpRxQueue
{
  public:
    /// From the receiving task. False if the datagram is too long or the queue is full.
    bool push(const uint8_t *data, size_t len)
    {
        if (len > MaxLen)
            return false;
        concurrency::LockGuard guard(&lock);
        if (count == Slots)
            return false;
        Slot &slot = slots[(head + count) % Slots];
        memcpy(slot.data, data, len);
        slot.len = len;
        count++;
        return true;
    }

    /// On the main loop: copies the oldest datagram into out (MaxLen bytes) and removes it. False if empty.
    bool pop(uint8_t *out, size_t &len)
    {
        concurrency::LockGuard guard(&lock);
        if (count == 0)
            return false;
        const Slot &slot = slots[head];
        memcpy(out, slot.data, slot.len);
        len = slot.len;
        head = (head + 1) % Slots;
        count--;
        return true;
    }

    /// On the main loop: passes up to Slots datagrams to fn(data, len), oldest first, and returns how many. Bounded so
    /// a receiving task that refills the queue as fast as fn empties it cannot hold the main loop.
    template <typename Fn> size_t drain(uint8_t *out, Fn &&fn)
    {
        size_t handled = 0;
        size_t len = 0;
        while (handled < Slots && pop(out, len)) {
            fn(out, len);
            handled++;
        }
        return handled;
    }

  private:
    struct Slot {
        size_t len;
        uint8_t data[MaxLen];
    };
    concurrency::Lock lock;
    Slot slots[Slots] = {};
    size_t head = 0;
    size_t count = 0;
};
