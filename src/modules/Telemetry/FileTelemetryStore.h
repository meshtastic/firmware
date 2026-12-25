#pragma once

#include "DebugConfiguration.h"
#include "FSCommon.h"
#include "SPILock.h"
#include "TelemetryStore.h"
#include "concurrency/LockGuard.h"
#include <cstddef>
#include <string.h>
#include <type_traits>

// Read-write without truncating: "w" truncates on the string-mode backends, while the
// Adafruit/STM32 flag is already O_RDWR|O_CREAT.
#if defined(ARCH_NRF52) || defined(ARCH_NRF54L15) || defined(ARCH_STM32)
#define TELEMETRY_STORE_O_RW FILE_O_WRITE
#define TELEMETRY_STORE_O_CREATE FILE_O_WRITE
#else
#define TELEMETRY_STORE_O_RW "r+"
#define TELEMETRY_STORE_O_CREATE "w+"
#endif

/// The byte-level ring behind FileTelemetryStore, shared by every metric type: a record's metrics are copied in and
/// out by size and offset, so this is compiled once per filesystem type rather than once per metric type.
template <typename FsT> class FileTelemetryStoreCore
{
    static constexpr uint32_t MAGIC = 0x4D544853; // "MTHS"
    static constexpr uint16_t VERSION = 4;

    // Packed, and immutable once written: its layout has to be stable to reopen a file.
    struct __attribute__((packed)) Header {
        uint32_t magic;
        uint16_t version;
        uint16_t recordSize; // catches payload-layout drift across firmware builds
        uint16_t slots;
    };

    // Record layout (FileTelemetryStore::Record): seq, time, deltaSecs, publishedMask, metrics, seqEnd. seq orders the
    // ring (0 = empty slot); its copy at the tail catches a torn write, which lands a new head over a stale tail.
    static constexpr uint32_t SEQ_AT = 0, TIME_AT = 4, DELTA_AT = 8, MASK_AT = 12;
    const uint16_t recordSize, metricsAt, metricsSize, seqEndAt;
    uint8_t *buf = nullptr; // one record

    FsT &fs;
    const char *path;
    Header hdr = {};
    bool usable = false;   // readable: its readings stay available, also to a RAM fallback
    bool writable = false; // takes new readings and marks

    // Derived from the records on open, never persisted: a header committed per push could not
    // roll back a push that overwrote the oldest slot.
    uint16_t head = 0;
    uint16_t count = 0;
    uint32_t lastSeq = 0;

    uint32_t u32At(uint32_t at) const
    {
        uint32_t v;
        memcpy(&v, buf + at, sizeof(v));
        return v;
    }
    void setU32At(uint32_t at, uint32_t v) { memcpy(buf + at, &v, sizeof(v)); }
    bool bufValid() const { return u32At(SEQ_AT) != 0 && u32At(SEQ_AT) == u32At(seqEndAt); }

    uint32_t offsetOf(uint16_t slot) const { return sizeof(Header) + (uint32_t)slot * recordSize; }

    bool fileExists()
    {
        concurrency::LockGuard g(spiLock);
        return fs.exists(path);
    }

    /// false when the file cannot be opened, so its size is unknown
    bool fileSize(uint32_t &n)
    {
        concurrency::LockGuard g(spiLock);
        auto f = fs.open(path, FILE_O_READ);
        if (!f)
            return false;
        n = f.size();
        f.close();
        return true;
    }

    /// Into buf
    bool readSlot(uint16_t slot)
    {
        concurrency::LockGuard g(spiLock);
        return readSlotLocked(slot, buf);
    }

    bool readSlotLocked(uint16_t slot, uint8_t *into)
    {
        auto f = fs.open(path, FILE_O_READ);
        if (!f)
            return false;
        f.seek(offsetOf(slot));
        const bool ok = f.read(into, recordSize) == recordSize;
        f.close();
        return ok;
    }

    /// From buf
    bool writeSlot(uint16_t slot)
    {
        concurrency::LockGuard g(spiLock);
        auto f = fs.open(path, TELEMETRY_STORE_O_RW);
        if (!f)
            return false;
        f.seek(offsetOf(slot));
        bool ok = f.write(buf, recordSize) == recordSize;
        f.flush();
        f.close();
        if (!ok)
            return false;
        // Some backends (nRF52 LittleFS) report the bytes written and drop a failed commit in flush() and close():
        // a record is stored once it reads back
        const uint32_t seq = u32At(SEQ_AT), seqEnd = u32At(seqEndAt);
        auto r = fs.open(path, FILE_O_READ);
        if (!r)
            return false;
        uint32_t backSeq = 0, backEnd = 0;
        r.seek(offsetOf(slot) + SEQ_AT);
        ok = r.read((uint8_t *)&backSeq, sizeof(backSeq)) == sizeof(backSeq);
        r.seek(offsetOf(slot) + seqEndAt);
        ok = ok && r.read((uint8_t *)&backEnd, sizeof(backEnd)) == sizeof(backEnd);
        r.close();
        return ok && backSeq == seq && backEnd == seqEnd;
    }

    /// Header plus zeroed slots up front, so the file never grows later.
    bool create(uint16_t slots)
    {
        concurrency::LockGuard g(spiLock);
        // Explicit, because the flag-mode backends open read-write without truncating
        if (fs.exists(path))
            fs.remove(path);

        auto f = fs.open(path, TELEMETRY_STORE_O_CREATE);
        if (!f) {
            LOG_ERROR("Telemetry store: cannot create %s", path);
            return false;
        }

        hdr = {MAGIC, VERSION, recordSize, slots};
        bool ok = f.write((const uint8_t *)&hdr, sizeof(hdr)) == sizeof(hdr);

        memset(buf, 0, recordSize);
        for (uint16_t i = 0; ok && i < slots; i++)
            ok = f.write(buf, recordSize) == recordSize;

        f.flush();
        f.close();

        head = count = 0;
        lastSeq = 0;

        if (!ok)
            LOG_ERROR("Telemetry store: cannot preallocate %s, %u slots", path, (unsigned)slots);
        return ok;
    }

    enum class HeaderRead : uint8_t { Ok, Short, IoError };
    HeaderRead readHeader()
    {
        concurrency::LockGuard g(spiLock);
        auto f = fs.open(path, FILE_O_READ);
        if (!f)
            return HeaderRead::IoError;
        const bool ok = f.read((uint8_t *)&hdr, sizeof(hdr)) == sizeof(hdr);
        f.close();
        return ok ? HeaderRead::Ok : HeaderRead::Short;
    }

    /// Rebuild ring order from the records themselves; the oldest is the lowest sequence present.
    /// A torn slot between valid ones stays inside the span, unreadable through at(), so indices keep matching slots
    /// @return false if a slot could not be read at all (I/O), so the view may be incomplete
    bool scanSlots()
    {
        uint32_t oldestSeq = UINT32_MAX;
        uint16_t newest = 0;
        bool any = false;
        bool readAll = true;
        head = count = 0;
        lastSeq = 0;

        for (uint16_t i = 0; i < hdr.slots; i++) {
            if (!readSlot(i)) {
                readAll = false;
                continue;
            }
            if (!bufValid())
                continue; // empty, or torn mid-write

            any = true;
            const uint32_t seq = u32At(SEQ_AT);
            if (seq > lastSeq) {
                lastSeq = seq;
                newest = i;
            }
            if (seq < oldestSeq) {
                oldestSeq = seq;
                head = i;
            }
        }
        if (any)
            count = (newest + hdr.slots - head) % hdr.slots + 1;
        return readAll;
    }

  public:
    FileTelemetryStoreCore(const char *path, uint16_t slots, FsT &fs, uint16_t recordSize, uint16_t metricsAt,
                           uint16_t metricsSize, uint16_t seqEndAt)
        : recordSize(recordSize), metricsAt(metricsAt), metricsSize(metricsSize), seqEndAt(seqEndAt), fs(fs), path(path)
    {
        if (slots == 0)
            return;
        buf = new (std::nothrow) uint8_t[recordSize];
        if (!buf)
            return;

        // There but unreadable is an I/O error, not a layout change: keep the file and let the caller use RAM
        const bool exists = fileExists();
        const HeaderRead header = exists ? readHeader() : HeaderRead::Short;
        if (header == HeaderRead::IoError) {
            LOG_ERROR("Telemetry store: cannot open %s", path);
            return;
        }

        // A different payload layout or ring size cannot be read back - start over.
        if (header != HeaderRead::Ok || hdr.magic != MAGIC || hdr.version != VERSION || hdr.recordSize != recordSize ||
            hdr.slots != slots) {
            if (exists)
                LOG_INFO("Telemetry store: %s has a different layout, recreating", path);
            usable = writable = create(slots);
            return;
        }

        uint32_t size;
        if (!fileSize(size)) {
            LOG_ERROR("Telemetry store: cannot open %s", path);
            return;
        }
        // Shorter than the geometry its header claims: an interrupted preallocation leaves that,
        // and readSlot() would run off the end
        if (size < offsetOf(slots)) {
            LOG_WARN("Telemetry store: %s is short of its geometry, recreating", path);
            usable = writable = create(slots);
            return;
        }

        usable = writable = true;
        scanSlots();
        LOG_INFO("Telemetry store: %s reopened, %u/%u readings", path, (unsigned)count, (unsigned)hdr.slots);
    }

    ~FileTelemetryStoreCore() { delete[] buf; }

    FileTelemetryStoreCore(const FileTelemetryStoreCore &) = delete;
    FileTelemetryStoreCore &operator=(const FileTelemetryStoreCore &) = delete;

    bool push(const void *metrics, uint32_t time, uint32_t deltaSecs)
    {
        if (!writable || hdr.slots == 0)
            return false;

        memset(buf, 0, recordSize);
        setU32At(SEQ_AT, lastSeq + 1);
        setU32At(seqEndAt, lastSeq + 1);
        setU32At(TIME_AT, time);
        setU32At(DELTA_AT, deltaSecs);
        memcpy(buf + metricsAt, metrics, metricsSize);

        // A full ring overwrites its oldest slot, so a failed write here has already damaged it
        const uint16_t slot = (head + count) % hdr.slots;
        if (!writeSlot(slot)) {
            const uint32_t attemptedSeq = lastSeq + 1;
            const uint16_t oldHead = head, oldCount = count;
            const uint32_t oldSeq = lastSeq;
            memset(buf, 0, recordSize);
            if (!writeSlot(slot))
                writable = false; // what it holds can still be read
            // Order the ring from what the slots hold now: the failed write may still have landed in the oldest slot
            if (!scanSlots()) {
                // Unreadable slots would empty the view: keep the old one, minus the slot just written over
                head = oldHead;
                count = oldCount;
                lastSeq = oldSeq;
                if (count == hdr.slots) {
                    head = (head + 1) % hdr.slots;
                    count--;
                }
            }
            LOG_WARN("Telemetry store: %s slot %u write failed", path, (unsigned)slot);
            return lastSeq == attemptedSeq; // the write landed after all: stored, so not stored again elsewhere
        }

        // The record carries its own order, so this is bookkeeping, not a second commit that could
        // fail and leave the file describing a ring it no longer holds
        lastSeq++;
        if (count < hdr.slots)
            count++;
        else
            head = (head + 1) % hdr.slots; // the write above overwrote the old head

        return true;
    }

    uint16_t size() const { return usable ? count : 0; }
    uint16_t capacity() const { return writable ? hdr.slots : 0; }
    bool isUsable() const { return writable; }

    bool at(uint16_t i, void *metrics, uint32_t &time, uint32_t &deltaSecs, uint8_t &publishedMask, uint32_t &seq)
    {
        if (!usable || i >= count)
            return false;
        if (!readSlot((head + i) % hdr.slots) || !bufValid())
            return false;
        memcpy(metrics, buf + metricsAt, metricsSize);
        time = u32At(TIME_AT);
        deltaSecs = u32At(DELTA_AT);
        publishedMask = buf[MASK_AT];
        seq = u32At(SEQ_AT);
        return true;
    }

    void markPublished(uint16_t i, TelemetryPublishChannel ch) { markPublished(&i, 1, ch); }

    void markPublished(const uint16_t *indices, uint16_t n, TelemetryPublishChannel ch)
    {
        if (!writable)
            return;
        concurrency::LockGuard g(spiLock);
        auto f = fs.open(path, TELEMETRY_STORE_O_RW);
        if (!f)
            return;
        bool ok = true;
        for (uint16_t k = 0; k < n; k++) {
            if (indices[k] >= size())
                continue;
            // Just the mask byte; the metrics beside it are unchanged
            const uint32_t maskOffset = offsetOf((head + indices[k]) % hdr.slots) + MASK_AT;
            uint8_t mask = 0;
            f.seek(maskOffset);
            if (f.read(&mask, 1) != 1 || (mask & ch))
                continue; // already marked: skip the write rather than rewrite the same byte
            mask |= ch;
            f.seek(maskOffset);
            ok = f.write(&mask, 1) == 1 && ok;
        }
        f.flush();
        f.close();
        if (!ok)
            LOG_WARN("Telemetry store: %s mask write failed, some readings may resend", path);
    }

    static constexpr uint32_t headerBytes() { return sizeof(Header); }
};

/// Fixed-size ring in a preallocated file, so readings outlive a reboot or deep sleep. One
/// record-sized write per reading, so SD is the intended target and internal flash wears.
template <typename T, typename FsT = typename std::remove_reference<decltype(FSCom)>::type>
class FileTelemetryStore : public TelemetryStore<T>
{
    // Not packed: unaligned floats fault. The core reads and writes it by these offsets
    struct Record {
        uint32_t seq;
        uint32_t time;
        uint32_t deltaSecs;
        uint8_t publishedMask;
        T metrics;
        uint32_t seqEnd;
    };
    static_assert(offsetof(Record, time) == 4 && offsetof(Record, deltaSecs) == 8 && offsetof(Record, publishedMask) == 12,
                  "FileTelemetryStoreCore assumes this layout");

    FileTelemetryStoreCore<FsT> core;

  public:
    /// @param fs filesystem to keep it on; SD, PSRamFS, anything with the same open/exists subset.
    FileTelemetryStore(const char *path, uint16_t slots, FsT &fs = FSCom)
        : core(path, slots, fs, sizeof(Record), offsetof(Record, metrics), sizeof(T), offsetof(Record, seqEnd))
    {
    }

    bool push(const T &metrics, uint32_t time, uint32_t deltaSecs = 0) override { return core.push(&metrics, time, deltaSecs); }
    uint16_t size() const override { return core.size(); }
    uint16_t capacity() const override { return core.capacity(); }
    bool persistent() const override { return core.isUsable(); }

    bool at(uint16_t i, TelemetryReading<T> &out) override
    {
        return core.at(i, &out.metrics, out.time, out.deltaSecs, out.publishedMask, out.seq);
    }

    void markPublished(uint16_t i, TelemetryPublishChannel ch) override { core.markPublished(i, ch); }
    void markPublished(const uint16_t *indices, uint16_t n, TelemetryPublishChannel ch) override
    {
        core.markPublished(indices, n, ch);
    }

    /// False if the file could not be created or reopened for writing; caller should fall back to RAM
    bool isUsable() const { return core.isUsable(); }

    /// Bytes of file ahead of slot 0, so a test can reach the records without restating the layout
    static constexpr uint32_t headerBytes() { return FileTelemetryStoreCore<FsT>::headerBytes(); }
};

/// Deduces FsT so callers naming a non-default filesystem need not spell out the type.
template <typename T, typename FsT> FileTelemetryStore<T, FsT> *makeFileTelemetryStore(const char *path, uint16_t slots, FsT &fs)
{
    return new (std::nothrow) FileTelemetryStore<T, FsT>(path, slots, fs);
}
