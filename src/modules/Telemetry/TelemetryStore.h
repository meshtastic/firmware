#pragma once

#include <initializer_list>
#include <new>
#include <stdint.h>
#include <string.h>

// No protobuf or config dependency, so this compiles on variants that exclude the sensors.

/// Which consumers have already taken a given reading
enum TelemetryPublishChannel : uint8_t {
    TELEMETRY_PUBLISHED_MESH = 1 << 0,
    TELEMETRY_PUBLISHED_PHONE = 1 << 1,
    TELEMETRY_PUBLISHED_MQTT = 1 << 2,
    // Taken by neither the broker nor the mesh: what the mesh fallback sends. A selector, not a mark
    TELEMETRY_PUBLISHED_MQTT_OR_MESH = TELEMETRY_PUBLISHED_MQTT | TELEMETRY_PUBLISHED_MESH,
};

template <typename T> struct TelemetryReading {
    T metrics{};
    uint32_t time = 0;         // seconds since 1970 when captured, 0 if the clock was not valid then
    uint32_t deltaSecs = 0;    // seconds since the previous stored reading, 0 if unknown
    uint8_t publishedMask = 0; // which consumers have taken it
    uint32_t seq = 0;          // store sequence, consecutive across reboots; 0 if the store does not number readings
};

/// Readings the local loop took between offloads, oldest first. at() copies because a backing store
/// need not be memory; indices are logical, so do not hold one across a push().
template <typename T> class TelemetryStore
{
  public:
    virtual ~TelemetryStore() = default;

    /// False only if nothing was stored; evicting the oldest to make room is the steady state.
    virtual bool push(const T &metrics, uint32_t time, uint32_t deltaSecs = 0) = 0;

    virtual uint16_t size() const = 0;
    virtual uint16_t capacity() const = 0;

    /// Oldest-first; false if i is out of range or the read failed.
    virtual bool at(uint16_t i, TelemetryReading<T> &out) = 0;
    virtual void markPublished(uint16_t i, TelemetryPublishChannel ch) = 0;
    /// Marks several readings at once; a file-backed store does it in one open and one flush
    virtual void markPublished(const uint16_t *indices, uint16_t n, TelemetryPublishChannel ch)
    {
        for (uint16_t k = 0; k < n; k++)
            markPublished(indices[k], ch);
    }

    /// Readings outlive a reboot or deep sleep
    virtual bool persistent() const { return false; }

    bool isEmpty() const { return size() == 0; }

    bool newest(TelemetryReading<T> &out) { return size() > 0 && at(size() - 1, out); }

    /// True when there is a newest reading that ch has not taken yet
    bool hasUnpublishedNewest(TelemetryPublishChannel ch)
    {
        TelemetryReading<T> r;
        return newest(r) && !(r.publishedMask & ch);
    }

    /// Readings ch has not taken (on a file-backed store each one costs a read)
    /// Readings from the oldest one ch has not taken through the newest: how near that one is to being overwritten
    uint16_t spanFromOldestUnpublished(TelemetryPublishChannel ch)
    {
        TelemetryReading<T> r;
        for (uint16_t i = 0; i < size(); i++)
            if (at(i, r) && !(r.publishedMask & ch))
                return size() - i;
        return 0;
    }

    void markNewestPublished(TelemetryPublishChannel ch)
    {
        if (size() > 0)
            markPublished(size() - 1, ch);
    }
};

/// Where a ring starts and how full it is
struct TelemetryRing {
    uint16_t head; // index of the oldest entry
    uint16_t count;
};

/// Ring in memory, lost on reset unless the caller provides memory that is not. On the heap it is already PSRAM-backed
/// past 2 KB on ESP32 via heap_caps_malloc_extmem_enable() in main.cpp, so no filesystem is needed to get there.
template <typename T> class RamTelemetryStore : public TelemetryStore<T>
{
    TelemetryReading<T> *readings = nullptr;
    uint16_t slots = 0;
    TelemetryRing ownRing{0, 0};
    TelemetryRing &ring;

  public:
    explicit RamTelemetryStore(uint16_t capacity) : slots(capacity), ring(ownRing)
    {
        if (slots > 0)
            readings = new (std::nothrow) TelemetryReading<T>[slots];
        if (!readings)
            slots = 0; // out of memory: store nothing rather than fault on every push
    }

    /// Over the caller's memory, carrying on with the readings it holds
    RamTelemetryStore(TelemetryReading<T> *memory, uint16_t capacity, TelemetryRing &memoryRing)
        : readings(memory), slots(capacity), ring(memoryRing)
    {
    }

    ~RamTelemetryStore() override
    {
        if (&ring == &ownRing)
            delete[] readings;
    }

    RamTelemetryStore(const RamTelemetryStore &) = delete;
    RamTelemetryStore &operator=(const RamTelemetryStore &) = delete;

    bool push(const T &metrics, uint32_t time, uint32_t deltaSecs = 0) override
    {
        if (slots == 0)
            return false;

        const uint16_t writeIdx = (ring.head + ring.count) % slots;
        readings[writeIdx].metrics = metrics;
        readings[writeIdx].time = time;
        readings[writeIdx].deltaSecs = deltaSecs;
        readings[writeIdx].publishedMask = 0;
        readings[writeIdx].seq = 0;

        if (ring.count < slots)
            ring.count++;
        else
            ring.head = (ring.head + 1) % slots; // the write above overwrote the old head

        return true;
    }

    uint16_t size() const override { return ring.count; }
    uint16_t capacity() const override { return slots; }

    bool at(uint16_t i, TelemetryReading<T> &out) override
    {
        if (i >= ring.count)
            return false;
        out = readings[(ring.head + i) % slots];
        return true;
    }

    using TelemetryStore<T>::markPublished;
    void markPublished(uint16_t i, TelemetryPublishChannel ch) override
    {
        if (i < ring.count)
            readings[(ring.head + i) % slots].publishedMask |= ch;
    }
};

/// Dates the readings taken without a valid clock from their neighbours, through deltaSecs. Ask oldest first.
/// newestTime is when the newest reading was taken, 0 if there is still no clock.
template <typename T> class TelemetryDating
{
    TelemetryStore<T> &store;
    uint32_t newestTime;
    uint16_t lastIndex = 0;
    uint32_t lastTime = 0;

    uint32_t backFromLaterReading(uint16_t i)
    {
        TelemetryReading<T> r;
        uint32_t gap = 0;
        for (uint16_t k = i + 1; k < store.size(); k++) {
            if (!store.at(k, r) || r.deltaSecs == 0)
                return 0;
            gap += r.deltaSecs;
            if (r.time)
                return r.time - gap;
        }
        return newestTime ? newestTime - gap : 0;
    }

  public:
    TelemetryDating(TelemetryStore<T> &store, uint32_t newestTime) : store(store), newestTime(newestTime) {}

    /// Capture time of reading r at index i, 0 if nothing dates it
    uint32_t timeOf(uint16_t i, const TelemetryReading<T> &r)
    {
        uint32_t t = r.time;
        if (!t && lastTime && r.deltaSecs && i == lastIndex + 1)
            t = lastTime + r.deltaSecs;
        else if (!t)
            t = backFromLaterReading(i);
        lastIndex = i;
        lastTime = t;
        return t;
    }
};

/// After a reboot the delta chain is broken, so readings without a time can't be placed any more: mark them taken
/// by every consumer so they are never sent. Returns how many the mesh had not had yet.
template <typename T> uint16_t dropTimelessTelemetryReadings(TelemetryStore<T> &store)
{
    uint16_t dropped = 0;
    TelemetryReading<T> r;
    for (uint16_t i = 0; i < store.size(); i++) {
        if (!store.at(i, r) || r.time != 0)
            continue;
        if (!(r.publishedMask & TELEMETRY_PUBLISHED_MESH))
            dropped++;
        for (TelemetryPublishChannel ch : {TELEMETRY_PUBLISHED_MESH, TELEMETRY_PUBLISHED_PHONE, TELEMETRY_PUBLISHED_MQTT}) {
            if (!(r.publishedMask & ch))
                store.markPublished(i, ch);
        }
    }
    return dropped;
}

/// Copy every readable reading, oldest first, with what each channel has had, so switching stores loses nothing
/// still readable. @return readings copied
template <typename T> uint16_t copyTelemetryReadings(TelemetryStore<T> &from, TelemetryStore<T> &to)
{
    uint16_t copied = 0;
    TelemetryReading<T> r;
    bool gap = false; // a reading was skipped, so the next one's delta no longer measures from its predecessor
    for (uint16_t i = 0; i < from.size(); i++) {
        if (!from.at(i, r) || !to.push(r.metrics, r.time, gap ? 0 : r.deltaSecs)) {
            gap = true;
            continue;
        }
        gap = false;
        for (TelemetryPublishChannel ch : {TELEMETRY_PUBLISHED_MESH, TELEMETRY_PUBLISHED_PHONE, TELEMETRY_PUBLISHED_MQTT}) {
            if (r.publishedMask & ch)
                to.markPublished(to.size() - 1, ch);
        }
        copied++;
    }
    return copied;
}
