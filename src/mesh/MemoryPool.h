#pragma once

#include <Arduino.h>
#include <algorithm>
#include <assert.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "PointerQueue.h"
#include "configuration.h" // For LOG_WARN, LOG_DEBUG, LOG_HEAP
#include "memory/MemAudit.h"

struct PacketContext;
void resetPacketContext(PacketContext &out);

enum class PacketContextLookup : uint8_t { NotPool, NoContext, Present };

template <class T> class Allocator
{

  public:
    /// Optional memaudit tag: when set, live objects from this allocator are
    /// reported under it (+/- sizeof(T) per alloc/release).
    explicit Allocator(const char *auditTag = nullptr) : deleter([this](T *p) { this->release(p); }), auditTag(auditTag) {}
    virtual ~Allocator() {}

    /// Return a queable object which has been prefilled with zeros.  Return nullptr if no buffer is available
    /// Note: this method is safe to call from regular OR ISR code
    T *allocZeroed()
    {
        T *p = allocZeroed(0);
        if (!p) {
            LOG_WARN("Failed to allocate zeroed memory");
        }
        return p;
    }

    /// Return a queable object which has been prefilled with zeros - allow timeout to wait for available buffers (you probably
    /// don't want this version).
    T *allocZeroed(TickType_t maxWait)
    {
        T *p = alloc(maxWait);

        if (p)
            memset(p, 0, sizeof(T));
        return p;
    }

    /// Return a queable object which is a copy of some other object
    T *allocCopy(const T &src, TickType_t maxWait = portMAX_DELAY)
    {
        T *p = alloc(maxWait);
        if (!p) {
            LOG_WARN("Failed to allocate memory for copy");
            return nullptr;
        }

        *p = src;
        return p;
    }

    /// Variations of the above methods that return std::unique_ptr instead of raw pointers.
    using UniqueAllocation = std::unique_ptr<T, const std::function<void(T *)> &>;
    /// Return a queable object which has been prefilled with zeros.
    /// std::unique_ptr wrapped variant of allocZeroed().
    UniqueAllocation allocUniqueZeroed() { return UniqueAllocation(allocZeroed(), deleter); }
    /// Return a queable object which has been prefilled with zeros - allow timeout to wait for available buffers (you probably
    /// don't want this version).
    /// std::unique_ptr wrapped variant of allocZeroed(TickType_t maxWait).
    UniqueAllocation allocUniqueZeroed(TickType_t maxWait) { return UniqueAllocation(allocZeroed(maxWait), deleter); }
    /// Return a queable object which is a copy of some other object
    /// std::unique_ptr wrapped variant of allocCopy(const T &src, TickType_t maxWait).
    UniqueAllocation allocUniqueCopy(const T &src, TickType_t maxWait = portMAX_DELAY)
    {
        return UniqueAllocation(allocCopy(src, maxWait), deleter);
    }

#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    /// Whole feature off: no pool-attached packet sidecar; every pointer is a valid unbound packet.
    PacketContextLookup lookupPacketContext(const T *, PacketContext &out) const
    {
        resetPacketContext(out);
        return PacketContextLookup::NoContext;
    }
    bool readPacketContext(const T *, PacketContext &) const { return false; }
    template <typename F> bool updatePacketContext(T *, F &&) { return false; }
    bool owns(const T *) const { return false; }
    T *allocRadioCopy(const T &src) { return allocCopy(src); }
#else
    /// Optional pool-attached sidecar access, copied or updated under the pool lock.
    /// lookupPacketContext distinguishes non-pool pointers from pool packets with no sidecar data.
    virtual PacketContextLookup lookupPacketContext(const T *p, PacketContext &out) const
    {
        (void)p;
        (void)out;
        return PacketContextLookup::NotPool;
    }
    virtual bool readPacketContext(const T *p, PacketContext &out) const
    {
        (void)p;
        (void)out;
        return false;
    }
    virtual bool updatePacketContext(T *p, const std::function<bool(PacketContext &)> &fn)
    {
        (void)p;
        (void)fn;
        return false;
    }
    virtual bool owns(const T *p) const
    {
        (void)p;
        return false;
    }

    /// Explicit radio clone carries the sidecar/ref; ordinary allocCopy does not.
    virtual T *allocRadioCopy(const T &src) { return allocCopy(src); }
#endif

    /// Return a buffer for use by others
    virtual void release(T *p) = 0;

  protected:
    // Alloc some storage
    virtual T *alloc(TickType_t maxWait) = 0;

    // Report a live-object delta to memaudit (no-op when untagged)
    void auditAdd(int32_t delta)
    {
        if (auditTag)
            memaudit::add(auditTag, delta);
    }

  private:
    // std::unique_ptr Deleter function; calls release().
    const std::function<void(T *)> deleter;
    const char *auditTag; // memaudit tag, or nullptr for untracked pools
};

/**
 * An allocator that just uses regular free/malloc
 */
template <class T> class MemoryDynamic : public Allocator<T>
{
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    std::vector<T *> live;
#endif

  public:
    explicit MemoryDynamic(const char *auditTag = nullptr) : Allocator<T>(auditTag) {}

    /// Return a buffer for use by others
    virtual void release(T *p) override
    {
        if (p == nullptr)
            return;

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
        auto it = std::find(live.begin(), live.end(), p);
        if (it != live.end())
            live.erase(it);
#endif
        LOG_HEAP("Freeing 0x%x", p);

        this->auditAdd(-(int32_t)sizeof(T));
        free(p);
    }

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    bool owns(const T *p) const override { return p && std::find(live.begin(), live.end(), p) != live.end(); }
#endif

  protected:
    // Alloc some storage
    virtual T *alloc(TickType_t maxWait) override
    {
        T *p = (T *)malloc(sizeof(T));
        if (!p) {
            LOG_WARN("malloc(%u) failed, heap exhausted", (unsigned)sizeof(T));
            return nullptr;
        }
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
        live.push_back(p);
#endif
        this->auditAdd((int32_t)sizeof(T));
        return p;
    }
};

/**
 * A static memory pool that uses a fixed buffer instead of heap allocation
 */
template <class T, int MaxSize> class MemoryPool : public Allocator<T>
{
  private:
    T pool[MaxSize];
    bool used[MaxSize];

  public:
    explicit MemoryPool(const char *auditTag = nullptr) : Allocator<T>(auditTag), pool{}, used{}
    {
        // Arrays are now zero-initialized by member initializer list
        // pool array: all elements are default-constructed (zero for POD types)
        // used array: all elements are false (zero-initialized)
    }

    /// Return a buffer for use by others
    virtual void release(T *p) override
    {
        if (!p) {
            LOG_DEBUG("Failed to release memory, pointer is null");
            return;
        }

        // Find the index of this pointer in our pool
        int index = p - pool;
        if (index >= 0 && index < MaxSize) {
            assert(used[index]); // Should be marked as used
            used[index] = false;
            this->auditAdd(-(int32_t)sizeof(T));
            LOG_HEAP("Released static pool item %d at 0x%x", index, p);
        } else {
            LOG_WARN("Pointer 0x%x not from our pool", p);
        }
    }

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    bool owns(const T *p) const override
    {
        if (!p)
            return false;
        const uintptr_t addr = (uintptr_t)p;
        const uintptr_t base = (uintptr_t)pool;
        const uintptr_t end = base + sizeof(pool);
        if (addr < base || addr >= end || (addr - base) % sizeof(T) != 0)
            return false;
        return used[(addr - base) / sizeof(T)];
    }
#endif

  protected:
    // Alloc some storage from our static pool
    virtual T *alloc(TickType_t maxWait) override
    {
        // Find first free slot
        for (int i = 0; i < MaxSize; i++) {
            if (!used[i]) {
                used[i] = true;
                this->auditAdd((int32_t)sizeof(T));
                LOG_HEAP("Allocated static pool item %d at 0x%x", i, &pool[i]);
                return &pool[i];
            }
        }

        // No free slots available - return nullptr instead of asserting
        LOG_WARN("No free slots available in static memory pool");
        return nullptr;
    }
};
