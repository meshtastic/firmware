#pragma once

#include "MemoryPool.h"
#include "RadioPath.h"
#include "concurrency/Lock.h"
#include "concurrency/LockGuard.h"
#include <cstddef>
#include <cstring>

struct PacketEnvelope {
    meshtastic_MeshPacket packet;
    PacketContext context;
    uint32_t serial = 0; // allocation serial; catches release/rebind across a snapshot boundary
};
static_assert(offsetof(PacketEnvelope, packet) == 0, "packet must start the pool envelope for indexed lookup");

inline bool samePacketContext(const PacketContext &a, const PacketContext &b)
{
    return a.path == b.path && a.fallbackPath == b.fallbackPath && a.expiryMs == b.expiryMs && a.rxAirtimeMs == b.rxAirtimeMs &&
           a.wireHashOverride == b.wireHashOverride && a.hopOverride == b.hopOverride && a.channelIndex == b.channelIndex &&
           a.flags == b.flags && a.rxRadio == b.rxRadio && a.rxDetector == b.rxDetector && a.rxFlags == b.rxFlags;
}

inline void failNonPoolSidecarLookup(const void *p)
{
    // Callers propagate PacketContextLookup::NotPool as failure; no test-only abort so the same
    // checked-failure path can be exercised in native tests.
    (void)p;
}

// Pool-attached sidecar allocator: payload is the first member, context resets on allocation,
// ordinary allocCopy leaves it invalid, and allocRadioCopy explicitly copies/retains it.
class PacketAllocator : public Allocator<meshtastic_MeshPacket>
{
    Allocator<PacketEnvelope> &storage;
    mutable concurrency::Lock lock;
    uint32_t nextSerial = 1;

    PacketEnvelope *findEnvelope(const meshtastic_MeshPacket *p) const
    {
        if (!p)
            return nullptr;
        PacketEnvelope *e = reinterpret_cast<PacketEnvelope *>(const_cast<meshtastic_MeshPacket *>(p));
        return storage.owns(e) ? e : nullptr;
    }

    PacketEnvelope *allocEnvelopeLocked(TickType_t maxWait)
    {
        PacketEnvelope *e = storage.allocZeroed(maxWait);
        if (!e)
            return nullptr;
        e->context = PacketContext{};
        e->serial = nextSerial++;
        if (nextSerial == 0)
            nextSerial = 1;
        return e;
    }

  protected:
    meshtastic_MeshPacket *alloc(TickType_t maxWait) override
    {
        concurrency::LockGuard guard(&lock);
        PacketEnvelope *e = allocEnvelopeLocked(maxWait);
        return e ? &e->packet : nullptr;
    }

  public:
    explicit PacketAllocator(Allocator<PacketEnvelope> &storage) : Allocator<meshtastic_MeshPacket>(nullptr), storage(storage) {}

    void release(meshtastic_MeshPacket *p) override
    {
        if (!p)
            return;
        PathRef releasedRef;
        {
            concurrency::LockGuard guard(&lock);
            PacketEnvelope *e = findEnvelope(p);
            if (!e) {
                LOG_WARN("Pointer 0x%x not from packet pool", p);
                return;
            }
            releasedRef = e->context.path;
            e->context = PacketContext{};
            storage.release(e);
        }
        if (releasedRef.valid())
            radioPathOnPacketFree(releasedRef);
    }

    bool owns(const meshtastic_MeshPacket *p) const override
    {
        concurrency::LockGuard guard(&lock);
        return findEnvelope(p) != nullptr;
    }

    PacketContextLookup lookupPacketContext(const meshtastic_MeshPacket *p, PacketContext &out) const override
    {
        concurrency::LockGuard guard(&lock);
        const PacketEnvelope *e = findEnvelope(p);
        if (!e) {
            failNonPoolSidecarLookup(p);
            return PacketContextLookup::NotPool;
        }
        out = e->context;
        const bool present = out.flags != 0 || out.path.valid() || out.fallbackPath.valid() || out.expiryMs != 0 ||
                             out.wireHashOverride >= 0 || out.hopOverride != 0xff;
        return present ? PacketContextLookup::Present : PacketContextLookup::NoContext;
    }
    bool readPacketContext(const meshtastic_MeshPacket *p, PacketContext &out) const override
    {
        return lookupPacketContext(p, out) != PacketContextLookup::NotPool;
    }
    bool updatePacketContext(meshtastic_MeshPacket *p, const std::function<bool(PacketContext &)> &fn) override
    {
        concurrency::LockGuard guard(&lock);
        PacketEnvelope *e = findEnvelope(p);
        if (!e) {
            failNonPoolSidecarLookup(p);
            return false;
        }
        return fn(e->context);
    }

    meshtastic_MeshPacket *allocRadioCopy(const meshtastic_MeshPacket &src) override
    {
        // Validate and snapshot the source before allocating or reading its bytes. The allocation
        // serial re-checks that the same live envelope is still there after the registry retain.
        PacketContext srcCtx;
        uint32_t srcSerial = 0;
        {
            concurrency::LockGuard guard(&lock);
            const PacketEnvelope *srcEnv = findEnvelope(&src);
            if (!srcEnv) {
                failNonPoolSidecarLookup(&src);
                return nullptr;
            }
            srcCtx = srcEnv->context;
            srcSerial = srcEnv->serial;
        }

        const bool copyContext = srcCtx.path.valid() || (srcCtx.flags & PACKET_CONTEXT_RX_UNKNOWN);
        const bool retainPath = srcCtx.path.valid();
        if (retainPath && !radioPathOnPacketClone(srcCtx.path)) {
            LOG_WARN("Packet clone: source path no longer live");
            return nullptr;
        }

        meshtastic_MeshPacket *result = nullptr;
        bool rolledBack = false;
        {
            concurrency::LockGuard guard(&lock);
            const PacketEnvelope *srcEnv = findEnvelope(&src);
            if (!srcEnv || srcEnv->serial != srcSerial || !samePacketContext(srcEnv->context, srcCtx)) {
                rolledBack = true; // source released, recycled or rebound across the boundary
            } else if (PacketEnvelope *dstEnv = allocEnvelopeLocked(portMAX_DELAY)) {
                dstEnv->context = copyContext ? srcCtx : PacketContext{};
                memcpy(&dstEnv->packet, &srcEnv->packet, sizeof(meshtastic_MeshPacket));
                result = &dstEnv->packet;
            } else {
                rolledBack = true;
            }
        }
        if (rolledBack) {
            if (retainPath)
                radioPathOnPacketFree(srcCtx.path);
            return nullptr;
        }
        return result;
    }
};
