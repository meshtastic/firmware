#pragma once

#include "MeshTypes.h"
#include "RadioPath.h"
#include "concurrency/Lock.h"
#include "concurrency/LockGuard.h"

#include <queue>

/**
 * A priority queue of packets
 */
class MeshPacketQueue
{
    struct QueueEntry {
        meshtastic_MeshPacket *packet;
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
        static constexpr uint8_t pathRank = 0;
        QueueEntry(meshtastic_MeshPacket *p, uint8_t) : packet(p) {}
#else
        uint8_t pathRank;
#endif
    };

    size_t maxLen;
    std::vector<QueueEntry> queue;
    mutable concurrency::Lock lock;

    /** Replace a lower priority package in the queue with 'mp' (provided there are lower pri packages). Return true if replaced.
     */
    bool replaceLowerPriorityPacketLocked(meshtastic_MeshPacket *mp, uint8_t pathRank);
    /// Put an entry in its sorted place, before (ahead) or after the entries that rank equal to it.
    void insertLocked(const QueueEntry &entry, bool ahead);
    bool enqueueLocked(meshtastic_MeshPacket *p, uint8_t pathRank, bool *dropped = nullptr);

  public:
    explicit MeshPacketQueue(size_t _maxLen);

    /** enqueue a packet, return false if full
     * @param dropped Optional pointer to a bool that will be set to true if a packet was dropped
     */
    bool enqueue(meshtastic_MeshPacket *p, bool *dropped = nullptr);

    /** return true if the queue is empty */
    bool empty();

    /** return amount of free packets in Queue */
    size_t getFree()
    {
        concurrency::LockGuard guard(&lock);
        return maxLen - queue.size();
    }

    /** return total size of the Queue */
    size_t getMaxLen() { return maxLen; }

    meshtastic_MeshPacket *dequeue();

    meshtastic_MeshPacket *getFront();

    /** Copy the front packet under the queue lock so callers never dereference an unprotected queue pointer.
     *  When boundPath is non-null it receives the original front packet's bound path, or an invalid PathRef. */
    bool frontSnapshot(meshtastic_MeshPacket &out, PathRef *boundPath = nullptr) const;
    /** True when `p` is still the queue front. */
    bool frontIs(const meshtastic_MeshPacket *p) const;
    /** Reschedule the front packet's tx_after only if the complete packet identity still matches. */
    bool updateFrontTxAfter(const meshtastic_MeshPacket &expected, uint32_t txAfter);

    /** Atomically inspect the front packet, enforce its tx_after deadline and reserve it for TX.
     *  Returns null when empty or not yet due; waitMs is the remaining delay for a not-yet-due front. */
    meshtastic_MeshPacket *reserveFrontReady(uint32_t now, uint32_t &waitMs);

    /// Return a reserved packet ahead of its equals, where it was. Never evicts: the slot was its own.
    void requeueReserved(meshtastic_MeshPacket *p);

    /** Get a packet from this queue. Returns a pointer to the packet, or NULL if not found. */
    meshtastic_MeshPacket *getPacketFromQueue(NodeNum from, PacketId id, const PathRef *path = nullptr);

    /** Attempt to find and remove a packet from this queue.  Returns the packet which was removed from the queue.
     *  addressed_to: when non-zero, match only a packet whose `to` is exactly this node.
     *  path: when non-null, match only a packet bound to that RF path. */
    meshtastic_MeshPacket *remove(NodeNum from, PacketId id, bool tx_normal = true, bool tx_late = true, uint8_t hop_limit_lt = 0,
                                  NodeNum addressed_to = 0, const PathRef *path = nullptr);

    /* Attempt to find a packet from this queue. Return true if it was found. */
    bool find(const NodeNum from, const PacketId id, const PathRef *path = nullptr);
};