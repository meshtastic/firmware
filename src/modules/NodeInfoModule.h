#pragma once
#include "ProtobufModule.h"
#include <map>

/**
 * NodeInfo module for sending/receiving NodeInfos into the mesh
 */
class NodeInfoModule : public ProtobufModule<meshtastic_User>, private concurrency::OSThread
{
    /// The id of the last packet we sent on each path, to allow us to cancel it if we make something fresher
    PacketId prevPacketIds[MAX_RADIO_PATHS] = {};

    uint32_t currentGeneration = 0;

  public:
    /** Constructor
     * name is for debugging output
     */
    NodeInfoModule();

    /**
     * Send our NodeInfo into the mesh. True only when a packet was handed to the router.
     */
    bool sendOurNodeInfo(NodeNum dest = NODENUM_BROADCAST, bool wantReplies = false, uint8_t channel = 0,
                         bool _shorterTimeout = false, const RxContext *arrival = nullptr);

    /**
     * Schedule an immediate NodeInfo periodic check.
     * Used when external conditions change (for example time source quality).
     */
    void triggerImmediateNodeInfoCheck();

#ifdef PIO_UNIT_TESTING
    /// Test-only reads of the routine-broadcast countdown a send re-arms. concurrency::OSThread is a
    /// private base, so only this class can reach it - a test shim cannot.
    unsigned long broadcastCountdownMsForTests() const { return interval; }
    void armBroadcastCountdownForTests(unsigned long ms) { setIntervalFromNow(ms); }
    /// The deadline the scheduler actually reads. interval alone cannot tell a deadline moved to
    /// now from one recomputed off a stale last_run, which is the regression worth catching.
    unsigned long broadcastDeadlineMsForTests() const { return _cached_next_run; }
    /// Pretend the periodic thread last ran ageMs ago, so those two deadlines differ by ageMs.
    void ageLastRunForTests(unsigned long ageMs) { runned(millis() - ageMs); }
#endif

  protected:
    /** Called to handle a particular incoming message

    @return true if you've guaranteed you've handled this message and no other handlers should be considered for it
    */
    virtual bool handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_User *p) override;

    /** Messages can be received that have the want_response bit set.  If set, this callback will be invoked
     * so that subclasses can (optionally) send a response back to the original sender.  */
    virtual meshtastic_MeshPacket *allocReply() override;

    /** Does our periodic broadcast */
    virtual int32_t runOnce() override;

  private:
    bool shorterTimeout = false;
    /// Set across sendOurNodeInfo()'s own allocReply(), so the transmit stamp waits for an accepted send.
    bool deferHistoryStamp = false;
    bool suppressReplyForCurrentRequest = false;
    /// Sender -> uptime seconds (Time::getUptimeSecs()) at our last reply. Seconds, not millis:
    /// the suppression window is hours wide. See handleReceivedProtobuf().
    /// Keyed by path as well: a reply on one is not heard on another.
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    using SeenKey = NodeNum;
    static SeenKey seenKey(NodeNum node, uint8_t) { return node; }
    static NodeNum seenNode(SeenKey key) { return key; }
#else
    using SeenKey = std::pair<NodeNum, uint8_t>;
    static SeenKey seenKey(NodeNum node, uint8_t pathId) { return {node, pathId}; }
    static NodeNum seenNode(const SeenKey &key) { return key.first; }
#endif
    std::map<SeenKey, uint32_t> lastNodeInfoSeen;
    /// Per-path send timestamps for the multi-path rate limit; single path uses TransmitHistory.
    uint32_t lastSentPathMsec[MAX_RADIO_PATHS] = {};
    /// Paths whose no-channel-member NodeInfo drop has already been logged.
    uint8_t noMemberWarnedMask = 0;
    /// The path table the per-path state above belongs to.
    uint32_t pathGeneration = 0;
    /// Arrival context for sendOurNodeInfo()'s own allocReply() rate check.
    const RxContext *replyArrivalPending = nullptr;

    uint8_t ratePathForCurrentReply() const;
    void forgetReplacedPaths();
    void stampNodeInfoSent(uint8_t pathId);
    void pruneLastNodeInfoCache();
};

extern NodeInfoModule *nodeInfoModule;
