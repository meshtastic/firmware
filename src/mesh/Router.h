#pragma once

#include "Channels.h"
#include "MemoryPool.h"
#include "MeshTypes.h"
#include "Observer.h"
#include "PacketHistory.h"
#include "PointerQueue.h"
#include "RadioInterface.h"
#include "concurrency/LockGuard.h"
#include "concurrency/OSThread.h"
#include <atomic>
#include <memory>

inline bool isCoordinatePortnum(meshtastic_PortNum portnum)
{
    return portnum == meshtastic_PortNum_POSITION_APP || portnum == meshtastic_PortNum_WAYPOINT_APP ||
           portnum == meshtastic_PortNum_MAP_REPORT_APP;
}

bool isBlockedEventCoordinatePacket(const meshtastic_MeshPacket *p);

// A waypoint the user marked local-only: stored on this device, never put on the air.
bool isLocalOnlyWaypoint(const meshtastic_MeshPacket *p);
// A waypoint from us that must stay off the air: local-only, or undecodable so its local-only flag can't be read.
bool isHeldWaypoint(const meshtastic_MeshPacket *p);
/// Retarget a locally-originated coordinate packet that would be blocked on the event channel onto the
/// position channel (see findPositionChannel). Returns true if p->channel was changed; false when the
/// packet is not a blocked event coordinate packet or no channel carries positions.
bool coerceCoordinatePacketToPositionChannel(meshtastic_MeshPacket *p);
bool willUsePki(const meshtastic_MeshPacket *p);

/// The channel index an outgoing packet is encrypted with: a DM from us with channel 0 that is not marked
/// pki_encrypted goes out on the channel its destination was last heard on.
ChannelIndex getEffectiveChannelIndex(const meshtastic_MeshPacket *p);

/// The RF path bound to a packet, or an invalid ref for legacy/unattributed packets.
PathRef radioPathOfPacket(const meshtastic_MeshPacket *p);

/// rx_time/has_rx_time for "now": a real epoch when the clock is trustworthy, else a
/// Time::getUptimeSecs() placeholder with valid=false. Uptime seconds are monotonic, so
/// reconciliation against a later epoch is exact at any age.
struct RxTimeStamp {
    uint32_t time;
    bool valid;
};
RxTimeStamp computeRxTimeStamp();

/// Stamp p->rx_time/p->has_rx_time with computeRxTimeStamp().
void stampRxTime(meshtastic_MeshPacket *p);

/**
 * A mesh aware router that supports multiple interfaces.
 */
class Router : protected concurrency::OSThread, protected PacketHistory
{
  public:
    // Refusal NAKs we sent for want_ack requests. Small and fixed; refusals are rare and an entry only has to
    // outlive the sender's few retransmissions. When one is evicted the duplicate gets the plain ACK as before.
    static constexpr uint8_t REFUSAL_CACHE_SIZE = 8; // 8 x 16 B = 128 B, no heap
    static constexpr uint32_t REFUSAL_TTL_MSEC = 5 * 60 * 1000;

  private:
    /// Packets which have just arrived from the radio, ready to be processed by this service and possibly
    /// forwarded to the phone.
    PointerQueue<meshtastic_MeshPacket> fromRadioQueue;

    struct RefusalRecord {
        NodeNum from;
        PacketId id;
        uint32_t atMsec;
        uint8_t error; // meshtastic_Routing_Error, never NONE; 0 marks an empty slot
    };
    RefusalRecord refusals[REFUSAL_CACHE_SIZE] = {};
    uint8_t nextRefusalSlot = 0;
    static_assert(sizeof(RefusalRecord) == 16, "refusal cache is budgeted at 16 B per entry");

  protected:
    std::unique_ptr<RadioInterface> iface = nullptr;
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    static constexpr bool pathTransactionOpen() { return false; }
#else
    /// Set while an owner settings transaction drains radio ingress/TX and publishes paths.
    std::atomic<bool> pathTransactionActive{false};
    mutable concurrency::Lock pathWorkLock;
    void beginPathTransaction()
    {
        concurrency::LockGuard guard(&pathWorkLock);
        pathTransactionActive.store(true, std::memory_order_relaxed);
    }
    bool pathTransactionOpen() const { return pathTransactionActive.load(std::memory_order_relaxed); }
#endif

  public:
    using PacketHistory::wasHeardFromSender;

  public:
    /**
     * Constructor
     *
     */
    Router();

    /**
     * Currently we only allow one interface, that may change in the future
     */
    void addInterface(std::unique_ptr<RadioInterface> _iface) { iface = std::move(_iface); }

    /**
     * Borrowed (non-owning) access to the radio interface - used by NodeDB
     * after a lockdown unlock so it can push the freshly-loaded config to
     * the SX12xx via reconfigure(). Returns nullptr when no radio has been
     * attached (e.g. ARCH_PORTDUINO simulator before SimRadio bind).
     */
    RadioInterface *getRadioIface() { return iface.get(); }

    /**
     * do idle processing
     * Mostly looking in our incoming rxPacket queue and calling handleReceived.
     */
    virtual int32_t runOnce() override;

    /**
     * Works like send, but if we are sending to the local node, we directly put the message in the receive queue.
     * This is the primary method used for sending packets, because it handles both the remote and local cases.
     *
     * NOTE: This method will free the provided packet (even if we return an error code)
     */
    ErrorCode sendLocal(meshtastic_MeshPacket *p, RxSource src = RX_SRC_RADIO);

    /** Attempt to cancel a previously sent packet.  Returns true if a packet was found we could cancel */
    bool cancelSending(NodeNum from, PacketId id);

    /** Attempt to find a packet in the TxQueue. Returns true if the packet was found. */
    bool findInTxQueue(NodeNum from, PacketId id);

    // Path-scoped internal queue helpers: when path is valid, only a packet bound to it matches.
    bool findInTxQueueOnPath(NodeNum from, PacketId id, const PathRef &path);
    bool cancelSendingOnPath(NodeNum from, PacketId id, const PathRef &path);
    bool cancelSendingToOnPath(NodeNum from, PacketId id, NodeNum to, const PathRef &path);

    /** Allocate and return a meshpacket which defaults as send to broadcast from the current node.
     * The returned packet is guaranteed to have a unique packet ID already assigned
     */
    [[nodiscard]] meshtastic_MeshPacket *allocForSending();

    /** Remember that (from, id) was answered with a refusal NAK, so a retransmitted duplicate gets the same answer.
     * Routing_Error_NONE forgets the entry: the latest processing of (from, id) was accepted. */
    void rememberRefusal(NodeNum from, PacketId id, meshtastic_Routing_Error err);

    /** The refusal sent for (from, id) still within REFUSAL_TTL_MSEC, or Routing_Error_NONE when there is none. */
    [[nodiscard]] meshtastic_Routing_Error refusalFor(NodeNum from, PacketId id) const;

    /** Return Underlying interface's TX queue status */
    [[nodiscard]] meshtastic_QueueStatus getQueueStatus();

    /** Drop queued/captured path work and pending retries before a settings commit rebuilds paths. */
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    void drainRadioPathWork() {}
    void resumeRadioPathWork() {}
#else
    virtual void drainRadioPathWork();
    /** End the owner path transaction: allow ingress and TX again and resume the radio. */
    virtual void resumeRadioPathWork();
#endif

    /**
     * The ack proof verdict sniffReceived() reached for this packet, or ACK_PROOF_ABSENT when it
     * reached none. Only valid until the next packet is sniffed.
     */
    virtual meshtastic_MeshPacket_AckProofStatus ackProofStatusFor(const meshtastic_MeshPacket &p) const
    {
        (void)p;
        return meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_ABSENT;
    }

    /// Router::send()'s hard duty-cycle gate: admits up to the whole duty cycle, including prospective airtime.
    static bool airUtilAllowsTx(float hourlyTxPercent, float effectiveDutyCycle, uint32_t airtimeMsec = 0)
    {
        const float prospectivePercent = ((float)airtimeMsec * 100.0f) / 3600000.0f;
        return !(hourlyTxPercent + prospectivePercent > effectiveDutyCycle);
    }

    /**
     * @return our local nodenum */
    [[nodiscard]] NodeNum getNodeNum();

    /** Wake up the router thread ASAP, because we just queued a message for it.
     * FIXME, this is kinda a hack because we don't have a nice way yet to say 'wake us because we are 'blocked on this queue'
     */
    void setReceivedMessage();

    /// True while handleReceived() is dispatching a packet on this router.
    bool isDispatching()
    {
        concurrency::LockGuard guard(&deferredLock);
        return handleDepth > 0;
    }

    /**
     * RadioInterface calls this to queue up packets that have been received from the radio.  The router is now responsible for
     * freeing the packet
     */
    virtual void enqueueReceivedMessage(meshtastic_MeshPacket *p);

    /**
     * Send a packet on a suitable interface.  This routine will
     * later free() the packet to pool.  This routine is not allowed to stall.
     * If the txmit queue is full it might return an error
     *
     * NOTE: This method will free the provided packet (even if we return an error code)
     */
    virtual ErrorCode send(meshtastic_MeshPacket *p);

    /**
     * Transparent mode: queue a client-built, already-encrypted frame on the radio exactly as given.
     * Only the radio's payload capacity is enforced; airtime rules are the client's. Always takes ownership of p.
     */
    ErrorCode sendTransparent(meshtastic_MeshPacket *p);

    /* Statistics for the amount of duplicate received packets and the amount of times we cancel a relay because someone did it
        before us */
    uint32_t rxDupe = 0, txRelayCanceled = 0;

  protected:
    friend class RoutingModule;

    /**
     * Should this incoming filter be dropped?
     *
     * FIXME, move this into the new RoutingModule and do the filtering there using the regular module logic
     *
     * Called immediately on reception, before any further processing.
     * @return true to abandon the packet
     */
    virtual bool shouldFilterReceived(const meshtastic_MeshPacket *p, const RxContext *rx = nullptr)
    {
        (void)rx;
        return false;
    }

    /** Relay an opaque packet without admitting it to local routing/history state. */
    virtual bool relayOpaquePacket(const meshtastic_MeshPacket *) { return false; }

    /**
     * ACK our own pending packet when we overhear it being relayed: (from/id), then our recorded frame
     * or, for re-encoded channel traffic, the same decoded message. Split out so it also runs when the
     * auth gate short-circuits a packet we cannot decrypt (a PKI DM we originated).
     */
    virtual void perhapsAckOurRelayedPacket(const meshtastic_MeshPacket *) {}

#if !MESHTASTIC_EXCLUDE_IMPLICIT_ACK_CHECK
    /** Called by send() with each encrypted frame we transmit, so a retransmitting router can record its wire form. */
    virtual void noteWireForm(const meshtastic_MeshPacket *) {}
#endif

    /**
     * Determine if hop_limit should be decremented for a relay operation.
     * Returns false (preserve hop_limit) only if all conditions are met:
     * - It's NOT the first hop (first hop must always decrement)
     * - Local device is a ROUTER, ROUTER_LATE, or CLIENT_BASE
     * - Previous relay is a favorite ROUTER, ROUTER_LATE, or CLIENT_BASE
     *
     * @param p The packet being relayed
     * @return true if hop_limit should be decremented, false to preserve it
     */
    bool shouldDecrementHopLimit(const meshtastic_MeshPacket *p);

    /**
     * Makes a packet as it arrived over the air (still encrypted) the frame a relay forwards from, for this
     * object's lifetime. Pass copy when the caller is about to decode that packet in place.
     */
    class ReceivedFrameScope
    {
      public:
        ReceivedFrameScope(Router &r, const meshtastic_MeshPacket *frame, bool copy = false);
        ~ReceivedFrameScope();
        ReceivedFrameScope(const ReceivedFrameScope &) = delete;
        ReceivedFrameScope &operator=(const ReceivedFrameScope &) = delete;

      private:
        Router &scopedRouter;
        const meshtastic_MeshPacket *previous;
        meshtastic_MeshPacket *owned = nullptr;
    };

    /**
     * Give a relay copy the payload exactly as it was received, so send() forwards that ciphertext instead of
     * re-encoding and re-encrypting the decoded packet. The copy stays decoded, to be encoded by send(), when the
     * received frame is not available for this packet or its payload was updated after decoding.
     */
    void useReceivedPayload(meshtastic_MeshPacket *relay) const;

    /// Swap p's decoded payload for an already encoded frame, so send() transmits those bytes instead of re-encoding.
    static void useEncodedPayload(meshtastic_MeshPacket *p, const pb_byte_t *bytes, pb_size_t size, uint8_t channel,
                                  bool pkiEncrypted);

    /// The received frame set by ReceivedFrameScope, or nullptr outside one.
    const meshtastic_MeshPacket *receivedFrame = nullptr;

    /**
     * Every (non duplicate) packet this node receives will be passed through this method.  This allows subclasses to
     * update routing tables etc... based on what we overhear (even for messages not destined to our node)
     */
    virtual void sniffReceived(const meshtastic_MeshPacket *p, const meshtastic_Routing *c);

    /**
     * Send an ack or a nak packet back towards whoever sent idFrom
     */
    void sendAckNak(meshtastic_Routing_Error err, NodeNum to, PacketId idFrom, ChannelIndex chIndex, uint8_t hopLimit = 0,
                    bool ackWantsAck = false, const meshtastic_MeshPacket *relaySource = nullptr,
                    const RxContext *arrival = nullptr);

    /** Answer an undecodable want_ack packet addressed to us with err, once per (from, id). */
    void nakUndecodable(const meshtastic_MeshPacket *p, meshtastic_Routing_Error err);

  private:
    /**
     * Called from loop()
     * Handle any packet that is received by an interface on this node.
     * Note: some packets may merely being passed through this node and will be forwarded elsewhere.
     *
     * Note: this packet will never be called for messages sent/generated by this node.
     * Note: this method will free the provided packet.
     */
    void perhapsHandleReceived(meshtastic_MeshPacket *p);

    /**
     * Called from perhapsHandleReceived() for radio ingress and from deliverLocal() for our own
     * loopback, so p may be locally generated. Does NOT free p; the caller still owns it.
     */
    void handleReceived(meshtastic_MeshPacket *p, RxSource src = RX_SRC_RADIO, const RxContext *rx = nullptr);

    /**
     * The body of handleReceived(): decode, run modules, publish to MQTT. Split out so the
     * depth-guarded drain in handleReceived() can process a deferred packet without re-entering
     * the drain (and without touching handleDepth) - keeping the stack flat.
     */
    void dispatchReceived(meshtastic_MeshPacket *p, RxSource src, const RxContext *rx = nullptr);

    /**
     * Publish a PKI DM between two other nodes to MQTT. Opaque to us, it never reaches the publish in
     * dispatchReceived(). Marks p pki_encrypted so MQTT files it under the PKI topic.
     */
    void perhapsUplinkOpaquePki(meshtastic_MeshPacket *p);

    /// (from, id) of recent opaque PKI uplinks, so the copy heard from each relay is published once.
    /// Separate from PacketHistory: opaque frames must not touch routing state.
    struct OpaqueUplink {
        NodeNum from;
        PacketId id;
    };
    static constexpr uint8_t opaqueUplinkCapacity = 8;
    OpaqueUplink opaqueUplinkSeen[opaqueUplinkCapacity] = {};
    uint8_t opaqueUplinkNext = 0;

    /// (from, id) of the undecodable frames the gate answered, so that a later copy of one is not answered again.
    /// The gate answers before shouldFilterReceived() files a frame, so PacketHistory never gets to drop that copy.
    struct UndecodableAnswer {
        NodeNum from;
        PacketId id;
    };
    static constexpr uint8_t undecodableAnswerCapacity = 8;
    UndecodableAnswer undecodableAnswered[undecodableAnswerCapacity] = {};
    uint8_t undecodableAnswerNext = 0;

    /**
     * Route a packet addressed to us (or a local broadcast we loop back) into handleReceived().
     * Called synchronously at the top level, but if a module sends this from inside callModules()
     * (handleDepth > 0) the packet is copied into the deferred queue instead, so we never stack a
     * second handleReceived() on top of a module handler - that nesting is what overflows the
     * nRF52 task stack on a config save. Does not consume p; the caller's existing free path is
     * unchanged.
     */
    void deliverLocal(meshtastic_MeshPacket *p, RxSource src);

    /// Depth of handleReceived() frames currently on the stack. >0 means a module is dispatching,
    /// so a locally-sent loopback packet must be deferred rather than handled synchronously.
    uint8_t handleDepth = 0;

    /// Guards handleDepth and the deferred ring below. nRF52 drives the router from the BLE task as
    /// well as the loop task, so both are read-modify-written from two tasks.
    concurrency::Lock deferredLock;

    /// A local loopback packet whose handleReceived() was deferred because it was produced from
    /// inside callModules(). The queue owns the packet; its RxSource travels with it so the drain
    /// dispatches it with the origin the sender intended (RX_SRC_LOCAL stays local).
    struct DeferredLocal {
        meshtastic_MeshPacket *p;
        RxSource src;
    };

    /// Fixed, small ring buffer of deferred local packets. A config save fans out only a few
    /// loopback packets (a self-addressed reply plus a nodeinfo/config broadcast or two), so four
    /// slots cover the realistic nesting. On overflow the deferral is dropped (the packet still
    /// followed its normal non-loopback path) rather than blocking or growing the heap.
    static constexpr uint8_t deferredLocalCapacity = 4;
    DeferredLocal deferredLocalQueue[deferredLocalCapacity];
    uint8_t deferredLocalHead = 0;  // index of the oldest queued entry
    uint8_t deferredLocalCount = 0; // entries currently queued

    /// Queue a deferred local packet. Returns false (and queues nothing) when full.
    /// Caller must hold deferredLock: the enqueue decision is atomic with the drain's depth update.
    bool enqueueDeferredLocal(meshtastic_MeshPacket *p, RxSource src);
    /// Pop the oldest deferred local packet into out. Returns false when empty.
    /// Caller must hold deferredLock.
    bool dequeueDeferredLocal(DeferredLocal &out);

    /** Frees the provided packet, and generates a NAK indicating the specifed error while sending */
    void abortSendAndNak(meshtastic_Routing_Error err, meshtastic_MeshPacket *p);

    /** Drop p, with a NAK if it is ours, and return the duty cycle error */
    ErrorCode dropForDutyCycle(meshtastic_MeshPacket *p);

#ifdef PIO_UNIT_TESTING
  public:
    /// High-water mark of handleDepth across this Router's life. The deferral must keep it at 1:
    /// a nested local send may never re-enter handleReceived() synchronously.
    uint8_t maxHandleDepthObserved = 0;
    /// Count of deferrals dropped because the queue was full or a copy could not be allocated.
    uint32_t deferredLocalDropped = 0;
    /// Number of deferred local packets currently queued.
    uint8_t deferredLocalPending() const { return deferredLocalCount; }
#endif
};

// DECODE_SIGNATURE_MISMATCH: a signature failed against the key we hold for the sender, or the one its NodeInfo claims.
enum DecodeState { DECODE_SUCCESS, DECODE_FAILURE, DECODE_OPAQUE, DECODE_FATAL, DECODE_POLICY_REJECT, DECODE_SIGNATURE_MISMATCH };
// SIGNATURE_MISMATCH_RELAY_ONLY: relay as OPAQUE_RELAY_ONLY, but it decrypted on a channel, so it is never uplinked as PKI.
enum class RoutingAuthVerdict {
    ACCEPT,
    OPAQUE_RELAY_ONLY,
    REJECT,
    NAK_UNKNOWN_PUBKEY,
    NAK_NO_CHANNEL,
    SIGNATURE_MISMATCH_RELAY_ONLY
};

/** FIXME - move this into a mesh packet class
 * Remove any encryption and decode the protobufs inside this packet (if necessary).
 * authenticate=false skips receive signature policy and NodeDB signer updates for our own recorded frame.
 *
 * @return true for success, false for corrupt packet.
 */
DecodeState perhapsDecode(meshtastic_MeshPacket *p, const RxContext *rx = nullptr, bool authenticate = true,
                          const PacketContext *originalContext = nullptr);

/** Apply receive authentication before routing state mutation; unknown-channel packets may remain opaque relay-only. */
RoutingAuthVerdict passesRoutingAuthGate(meshtastic_MeshPacket *p, const RxContext *rx = nullptr, RxContext *authOut = nullptr);
#ifdef PIO_UNIT_TESTING
uint32_t routingAuthEvaluationCount();
void resetRoutingAuthEvaluationCount();
/** Refill the admin-key fallback budget and re-stamp it against the clock in use right now. */
void resetAdminKeyFallbackBudget();
#endif

/** Return 0 for success or a Routing_Error code for failure
 */
meshtastic_Routing_Error perhapsEncode(meshtastic_MeshPacket *p);

#if !(MESHTASTIC_EXCLUDE_PKI) && !(MESHTASTIC_EXCLUDE_XEDDSA)
/** Enforce the configured XEdDSA receive policy. The caller must hold cryptLock.
 * Returns false when the packet must be dropped; *keyMismatch says whether a signature failed against a key. */
bool checkXeddsaReceivePolicy(meshtastic_MeshPacket *p, bool *keyMismatch = nullptr);
#endif

#if !(MESHTASTIC_EXCLUDE_PKI)
/**
 * Would perhapsEncode() PKC-encrypt this outgoing packet? Callers that must know the encryption a
 * packet will get before it is encoded (e.g. pinning a peer key at request time) have to ask this
 * rather than inspect p, whose pki_encrypted/public_key fields are only populated on the RX path.
 *
 * @param chIndex the channel index p carries before encoding rewrites it to a hash.
 * @param haveDestKey whether a public key for p->to was resolvable.
 * @param knownContext explicit sidecar scope when p is a non-pool stack scratch packet.
 */
bool wouldEncryptWithPKC(const meshtastic_MeshPacket *p, ChannelIndex chIndex, bool haveDestKey,
                         const PacketContext *knownContext = nullptr);
#endif

/** An encrypted unicast to us on channel 0 whose sender's key we hold in no tier the decryptor reads. */
bool isPkiFromUnknownKey(const meshtastic_MeshPacket *p);

/** Such a frame that asked for an answer and whose sender we may answer: answered with PKI_UNKNOWN_PUBKEY. */
bool wantsUnknownPublicKeyAnswer(const meshtastic_MeshPacket *p);

/** The same frame from a sender whose key we do hold, asking for an answer: one side's key is stale. Answered with
 * NO_CHANNEL. */
bool wantsStaleKeyAnswer(const meshtastic_MeshPacket *p);

extern Router *router;

/// Generate a unique packet id
// FIXME, move this someplace better
PacketId generatePacketId();

#define BITFIELD_WANT_RESPONSE_SHIFT 1
#define BITFIELD_OK_TO_MQTT_SHIFT 0
#define BITFIELD_WANT_RESPONSE_MASK (1 << BITFIELD_WANT_RESPONSE_SHIFT)
#define BITFIELD_OK_TO_MQTT_MASK (1 << BITFIELD_OK_TO_MQTT_SHIFT)
