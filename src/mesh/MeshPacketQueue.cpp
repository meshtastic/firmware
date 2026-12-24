#include "MeshPacketQueue.h"
#include "NodeDB.h"
#include "RadioPathService.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "concurrency/LockGuard.h"
#include "configuration.h"
#include <assert.h>

#include <algorithm>
#include <cstddef>
#include <cstring>

/// @return the priority of the specified packet
inline uint32_t getPriority(const meshtastic_MeshPacket *p)
{
    auto pri = p->priority;
    return pri;
}

/// @return "true" if "p1" is ordered before "p2"
bool CompareMeshPacketFunc(const meshtastic_MeshPacket *p1, uint8_t rank1, const meshtastic_MeshPacket *p2, uint8_t rank2)
{
    assert(p1 && p2);

    // If one packet is in the late transmit window, prefer the other one
    if ((bool)p1->tx_after != (bool)p2->tx_after) {
        return !p1->tx_after;
    }

    auto p1p = getPriority(p1), p2p = getPriority(p2);
    if (p1p != p2p)
        return p1p > p2p;
    if (rank1 != rank2)
        return rank1 < rank2;
    // For equal priority and rank, prefer packets already on mesh.
    return !isFromUs(p1) && isFromUs(p2);
}

static uint8_t packetPathRank(const meshtastic_MeshPacket *p)
{
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    (void)p;
    return 0;
#else
    if (radioPathService.singlePath())
        return 0;
    return radioPathService.packetPathRank(*p);
#endif
}

MeshPacketQueue::MeshPacketQueue(size_t _maxLen) : maxLen(_maxLen) {}

bool MeshPacketQueue::empty()
{
    concurrency::LockGuard guard(&lock);
    return queue.empty();
}

/**
 * Some clients might not properly set priority, therefore we fix it here.
 */
void fixPriority(meshtastic_MeshPacket *p)
{
    // We might receive acks from other nodes (and since generated remotely, they won't have priority assigned.  Check for that
    // and fix it
    if (p->priority == meshtastic_MeshPacket_Priority_UNSET) {
        // if a reliable message give a bit higher default priority
        p->priority = (p->want_ack ? meshtastic_MeshPacket_Priority_RELIABLE : meshtastic_MeshPacket_Priority_DEFAULT);
        if (p->which_payload_variant == meshtastic_MeshPacket_decoded_tag) {
            // if acks/naks give very high priority
            if (p->decoded.portnum == meshtastic_PortNum_ROUTING_APP) {
                p->priority = meshtastic_MeshPacket_Priority_ACK;
                // if text or admin, give high priority
            } else if (p->decoded.portnum == meshtastic_PortNum_TEXT_MESSAGE_APP ||
                       p->decoded.portnum == meshtastic_PortNum_ADMIN_APP) {
                p->priority = meshtastic_MeshPacket_Priority_HIGH;
                // if it is a response, give higher priority to let it arrive early and stop the request being relayed
            } else if (p->decoded.request_id != 0) {
                p->priority = meshtastic_MeshPacket_Priority_RESPONSE;
                // Also if we want a response, give a bit higher priority
            } else if (p->decoded.want_response) {
                p->priority = meshtastic_MeshPacket_Priority_RELIABLE;
            }
        }
    }
}

/** enqueue a packet, return false if full */
bool MeshPacketQueue::enqueue(meshtastic_MeshPacket *p, bool *dropped)
{
    const uint8_t rank = packetPathRank(p);
    concurrency::LockGuard guard(&lock);
    return enqueueLocked(p, rank, dropped);
}

bool MeshPacketQueue::enqueueLocked(meshtastic_MeshPacket *p, uint8_t rank, bool *dropped)
{
    // no space - try to replace a lower priority packet in the queue
    if (queue.size() >= maxLen) {
        bool replaced = replaceLowerPriorityPacketLocked(p, rank);
        if (!replaced) {
            LOG_WARN("TX queue is full, and there is no lower-priority packet available to evict in favour of 0x%08x", p->id);
        }
        if (dropped) {
            *dropped = true;
        }
        return replaced;
    }

    if (dropped) {
        *dropped = false;
    }

    insertLocked(QueueEntry{p, rank}, false); // behind its equals, to keep a stable order
    return true;
}

void MeshPacketQueue::insertLocked(const QueueEntry &entry, bool ahead)
{
    const auto before = [](const QueueEntry &lhs, const QueueEntry &rhs) {
        return CompareMeshPacketFunc(lhs.packet, lhs.pathRank, rhs.packet, rhs.pathRank);
    };
    // From the back, moving up what comes after it: std::vector's own insert() is a lot of code for this
    queue.push_back(entry);
    size_t i = queue.size() - 1;
    for (; i > 0 && (ahead ? !before(queue[i - 1], entry) : before(entry, queue[i - 1])); i--)
        queue[i] = queue[i - 1];
    queue[i] = entry;
}

meshtastic_MeshPacket *MeshPacketQueue::dequeue()
{
    concurrency::LockGuard guard(&lock);
    if (queue.empty()) {
        return NULL;
    }

    auto *p = queue.front().packet;
    queue.erase(queue.begin()); // Remove the highest-priority packet
    return p;
}

meshtastic_MeshPacket *MeshPacketQueue::getFront()
{
    concurrency::LockGuard guard(&lock);
    if (queue.empty()) {
        return NULL;
    }

    return queue.front().packet;
}

bool MeshPacketQueue::frontSnapshot(meshtastic_MeshPacket &out, PathRef *boundPath) const
{
    concurrency::LockGuard guard(&lock);
    if (queue.empty())
        return false;
    out = *queue.front().packet;
    if (boundPath) {
        *boundPath = PathRef{};
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
        PacketContext ctx;
        if (packetPool.lookupPacketContext(queue.front().packet, ctx) == PacketContextLookup::Present && ctx.path.valid())
            *boundPath = ctx.path;
#endif
    }
    return true;
}

bool MeshPacketQueue::frontIs(const meshtastic_MeshPacket *p) const
{
    concurrency::LockGuard guard(&lock);
    return !queue.empty() && queue.front().packet == p;
}

static bool samePacketIdentity(const meshtastic_MeshPacket &a, const meshtastic_MeshPacket &b)
{
    // Everything but tx_after, without copying two packets onto the stack
    constexpr size_t skipFrom = offsetof(meshtastic_MeshPacket, tx_after), skipTo = skipFrom + sizeof(a.tx_after);
    return memcmp(&a, &b, skipFrom) == 0 &&
           memcmp((const uint8_t *)&a + skipTo, (const uint8_t *)&b + skipTo, sizeof(a) - skipTo) == 0;
}

bool MeshPacketQueue::updateFrontTxAfter(const meshtastic_MeshPacket &expected, uint32_t txAfter)
{
    concurrency::LockGuard guard(&lock);
    if (queue.empty() || !samePacketIdentity(*queue.front().packet, expected))
        return false;
    queue.front().packet->tx_after = txAfter;
    return true;
}

meshtastic_MeshPacket *MeshPacketQueue::reserveFrontReady(uint32_t now, uint32_t &waitMs)
{
    waitMs = 0;
    concurrency::LockGuard guard(&lock);
    if (queue.empty())
        return nullptr;
    meshtastic_MeshPacket *p = queue.front().packet;
    if (p->tx_after && !Throttle::deadlinePassedAt(now, p->tx_after)) {
        waitMs = p->tx_after - now;
        return nullptr;
    }
    queue.erase(queue.begin());
    return p;
}

void MeshPacketQueue::requeueReserved(meshtastic_MeshPacket *p)
{
    const uint8_t rank = packetPathRank(p);
    concurrency::LockGuard guard(&lock);
    insertLocked(QueueEntry{p, rank}, true);
}

static bool queuePacketMatchesPath(const meshtastic_MeshPacket *p, const PathRef *path)
{
    if (!path)
        return true;
    PacketContext ctx;
    return packetPool.lookupPacketContext(p, ctx) == PacketContextLookup::Present && ctx.path.valid() && ctx.path == *path;
}

/** Get a packet from this queue. Returns a pointer to the packet, or NULL if not found. */
meshtastic_MeshPacket *MeshPacketQueue::getPacketFromQueue(NodeNum from, PacketId id, const PathRef *path)
{
    concurrency::LockGuard guard(&lock);
    for (auto it = queue.begin(); it != queue.end(); it++) {
        auto p = it->packet;
        if (getFrom(p) == from && p->id == id && queuePacketMatchesPath(p, path)) {
            return p;
        }
    }

    return NULL;
}

/** Attempt to find and remove a packet from this queue.  Returns a pointer to the removed packet, or NULL if not found */
meshtastic_MeshPacket *MeshPacketQueue::remove(NodeNum from, PacketId id, bool tx_normal, bool tx_late, uint8_t hop_limit_lt,
                                               NodeNum addressed_to, const PathRef *path)
{
    concurrency::LockGuard guard(&lock);
    for (auto it = queue.begin(); it != queue.end(); it++) {
        auto p = it->packet;
        if (getFrom(p) == from && p->id == id && ((tx_normal && !p->tx_after) || (tx_late && p->tx_after)) &&
            (!hop_limit_lt || p->hop_limit < hop_limit_lt) && (!addressed_to || p->to == addressed_to) &&
            queuePacketMatchesPath(p, path)) {
            queue.erase(it);
            return p;
        }
    }

    return NULL;
}

/* Attempt to find a packet from this queue. Return true if it was found. */
bool MeshPacketQueue::find(const NodeNum from, const PacketId id, const PathRef *path)
{
    return getPacketFromQueue(from, id, path) != NULL;
}

/**
 * Attempt to find a lower-priority packet in the queue and replace it with the provided one.
 * @return True if the replacement succeeded, false otherwise
 */
bool MeshPacketQueue::replaceLowerPriorityPacketLocked(meshtastic_MeshPacket *p, uint8_t pathRank)
{
    if (queue.empty()) {
        return false; // No packets to replace
    }

    const uint32_t now = Time::getMillis();
    auto *backPacket = queue.back().packet;

    // 1. First, scan the entire queue for the most-overdue eligible late packet (not just queue.back(),
    // which holds the most recently clamped lowest-priority late packet). Late packets have already
    // been rebroadcast by another node on the mesh, so an overdue late packet should always be evicted
    // before any un-relayed normal packet.
    const bool incomingOverdue = p->tx_after && Throttle::deadlinePassedAt(now, p->tx_after);
    const uint32_t incomingElapsed = incomingOverdue ? (now - p->tx_after) : 0;
    auto overdueIt = queue.end();
    uint32_t victimElapsed = 0;
    for (auto it = queue.begin(); it != queue.end(); ++it) {
        auto *candidate = it->packet;
        if (!candidate->tx_after || !Throttle::deadlinePassedAt(now, candidate->tx_after))
            continue;
        const uint32_t elapsed = now - candidate->tx_after;
        if (!p->tx_after || (incomingOverdue && elapsed < incomingElapsed)) {
            if (overdueIt == queue.end() || elapsed >= victimElapsed) {
                overdueIt = it;
                victimElapsed = elapsed;
            }
        }
    }
    if (overdueIt != queue.end()) {
        auto *victim = overdueIt->packet;
        int32_t dt = -(int32_t)victimElapsed;
        if (p->tx_after) {
            LOG_WARN("Dropping late packet 0x%08x with TX delay %dms to make room in the TX queue for packet 0x%08x with "
                     "TX delay %ums",
                     victim->id, dt, p->id, p->tx_after - now);
        } else {
            LOG_WARN("Dropping late packet 0x%08x with TX delay %dms to make room in the TX queue for packet 0x%08x "
                     "with no TX delay",
                     victim->id, dt, p->id);
        }
        queue.erase(overdueIt);
        packetPool.release(victim);
        enqueueLocked(p, pathRank);
        return true;
    }

    // 2. Next, if the back packet is a late packet with lower priority than the incoming packet,
    // evict it before touching any un-relayed normal packet.
    if (backPacket->tx_after && backPacket->priority < p->priority) {
        LOG_WARN("Dropping late packet 0x%08x to make room in the TX queue for higher-priority packet 0x%08x", backPacket->id,
                 p->id);
        queue.pop_back();
        packetPool.release(backPacket);
        enqueueLocked(p, pathRank);
        return true;
    }

    // 3. Finally, look for a lower-priority non-late packet to evict.
    if (!backPacket->tx_after && backPacket->priority < p->priority) {
        LOG_WARN("Dropping packet 0x%08x to make room in the TX queue for higher-priority packet 0x%08x", backPacket->id, p->id);
        queue.pop_back();
        packetPool.release(backPacket);
        enqueueLocked(p, pathRank);
        return true;
    }

    if (backPacket->tx_after) {
        auto it = queue.end();
        auto *refPacket = (--it)->packet;
        for (; refPacket->tx_after && it != queue.begin(); refPacket = (--it)->packet)
            ;
        if (!refPacket->tx_after && refPacket->priority < p->priority) {
            LOG_WARN("Dropping non-late packet 0x%08x to make room in the TX queue for higher-priority packet 0x%08x",
                     refPacket->id, p->id);
            queue.erase(it);
            packetPool.release(refPacket);
            enqueueLocked(p, pathRank);
            return true;
        }
    }

    return false;
}