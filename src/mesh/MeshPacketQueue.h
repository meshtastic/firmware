#pragma once

#include "MeshTypes.h"

#include <queue>

/**
 * A priority queue of packets
 */
class MeshPacketQueue
{
    size_t maxLen;
    std::vector<meshtastic_MeshPacket *> queue;

    /** Replace a lower priority package in the queue with 'mp' (provided there are lower pri packages). Return true if replaced.
     */
    bool replaceLowerPriorityPacket(meshtastic_MeshPacket *mp, meshtastic_MeshPacket **evicted = nullptr);

  public:
    explicit MeshPacketQueue(size_t _maxLen);

    /** enqueue a packet, return false if full
     * @param dropped Optional pointer to a bool that will be set to true if a packet was dropped
     * @param evicted Optional out-pointer receiving any lower-priority packet evicted to make room (caller must release it)
     */
    bool enqueue(meshtastic_MeshPacket *p, bool *dropped = nullptr, meshtastic_MeshPacket **evicted = nullptr);

    /** return true if the queue is empty */
    bool empty();

    /** return amount of free packets in Queue */
    size_t getFree() { return maxLen - queue.size(); }

    /** return total size of the Queue */
    size_t getMaxLen() { return maxLen; }

    meshtastic_MeshPacket *dequeue();

    meshtastic_MeshPacket *getFront();

    /** Get a packet from this queue. Returns a pointer to the packet, or NULL if not found. */
    meshtastic_MeshPacket *getPacketFromQueue(NodeNum from, PacketId id);

    /** Attempt to find and remove a packet from this queue.  Returns the packet which was removed from the queue.
     *  addressed_to: when non-zero, match only a packet whose `to` is exactly this node. */
    meshtastic_MeshPacket *remove(NodeNum from, PacketId id, bool tx_normal = true, bool tx_late = true, uint8_t hop_limit_lt = 0,
                                  NodeNum addressed_to = 0);

    /* Attempt to find a packet from this queue. Return true if it was found. */
    bool find(const NodeNum from, const PacketId id);
};