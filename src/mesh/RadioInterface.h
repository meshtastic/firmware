#pragma once

#include "MemoryPool.h"
#include "MeshTypes.h"
#include "Observer.h"
#include "PointerQueue.h"
#include "RadioPath.h"
#include "airtime.h"
#include "error.h"
#include <cstdint>
#include <memory>
#include <meshUtils.h> // for pow_of_2

#if HAS_LORA_FEM
#include "LoRaFEMInterface.h"
#endif

// Forward decl to avoid a direct include of generated config headers / full LoRaConfig definition in this widely-included file.
typedef struct _meshtastic_Config_LoRaConfig meshtastic_Config_LoRaConfig;

#define MAX_TX_QUEUE 16 // max number of packets which can be waiting for transmission

#define MAX_LORA_PAYLOAD_LEN 255 // max length of 255 per Semtech's datasheets on SX12xx
#define MESHTASTIC_HEADER_LENGTH 16
#define MESHTASTIC_PKC_OVERHEAD 12
#define MESHTASTIC_AEAD_OVERHEAD 12

#define PACKET_FLAGS_HOP_LIMIT_MASK 0x07
#define PACKET_FLAGS_WANT_ACK_MASK 0x08
#define PACKET_FLAGS_VIA_MQTT_MASK 0x10
#define PACKET_FLAGS_HOP_START_MASK 0xE0
#define PACKET_FLAGS_HOP_START_SHIFT 5

/**
 * This structure has to exactly match the wire layout when sent over the radio link.  Used to keep compatibility
 * with the old radiohead implementation.
 */
typedef struct {
    NodeNum to, from; // can be 1 byte or four bytes

    PacketId id; // can be 1 byte or 4 bytes

    /**
     * Usage of flags:
     *
     * The bottom three bits of flags are use to store hop_limit when sent over the wire.
     **/
    uint8_t flags;

    /** The channel hash - used as a hint for the decoder to limit which channels we consider */
    uint8_t channel;

    // Last byte of the NodeNum of the next-hop for this packet
    uint8_t next_hop;

    // Last byte of the NodeNum of the node that will relay/relayed this packet
    uint8_t relay_node;
} PacketHeader;

/**
 * This structure represent the structured buffer : a PacketHeader then the payload. The whole is
 * MAX_LORA_PAYLOAD_LEN + 1 length
 * It makes the use of its data easier, and avoids manipulating pointers (and potential non aligned accesses)
 */
typedef struct {
    /** The header, as defined just before */
    PacketHeader header;

    /** The payload, of maximum length minus the header, aligned just to be sure */
    uint8_t payload[MAX_LORA_PAYLOAD_LEN + 1 - sizeof(PacketHeader)] __attribute__((__aligned__));

} RadioBuffer;

/// On-air ceiling for MeshPacket.encrypted. RadioBuffer holds one byte more, but the PHY caps a whole
/// frame at MAX_LORA_PAYLOAD_LEN, so the header comes out of the same budget (matches perhapsEncode).
constexpr size_t MAX_RADIO_PAYLOAD_LEN = MAX_LORA_PAYLOAD_LEN - sizeof(PacketHeader);
static_assert(MAX_RADIO_PAYLOAD_LEN < sizeof(RadioBuffer::payload), "payload ceiling must fit the buffer");

/**
 * Basic operations all radio chipsets must implement.
 *
 * This defines the SOLE API for talking to radios (because soon we will have alternate radio implementations)
 */
class RadioInterface
{
    friend class MeshRadio; // for debugging we let that class touch pool

    CallbackObserver<RadioInterface, void *> preflightSleepObserver =
        CallbackObserver<RadioInterface, void *>(this, &RadioInterface::preflightSleepCb);

    CallbackObserver<RadioInterface, void *> notifyDeepSleepObserver =
        CallbackObserver<RadioInterface, void *>(this, &RadioInterface::notifyDeepSleepCb);

  protected:
    bool disabled = false;
    uint8_t radioIndex = 0; // which of the node's radios this is; 0 carries the lead path

    float bw = 125;
    uint8_t sf = 9;
    uint8_t cr = 5;

    // Fallback per-band counts for a driver that states nothing of its own. Every driver in the tree
    // states its own, and they do NOT all agree: the slot has to match the scan each part really runs,
    // so a mesh mixing RF95 (2.25 symbols, fixed in hardware) with SX126x/LR (4) runs two slot lengths.
    // Uncited on purpose - no single vendor note covers every part they cover. AN1200.77 backs the
    // 2.4 GHz figure for SX1280: a longer window moves P(Detection) away from P(False Detection).
    static constexpr uint8_t NUM_SYM_CAD = 4;
    static constexpr uint8_t NUM_SYM_CAD_24GHZ = 8;
    // Runs during RadioInterface's own construction, so it uses the fallbacks above, never a driver
    // override. applyModemConfig() recomputes it before anything reads it, and is authoritative.
    uint32_t slotTimeMsec = computeSlotTimeMsec();
    uint16_t preambleLength = 16; // 8 is default, but we use longer to increase the amount of sleep time when receiving
    static constexpr uint16_t preambleLengthDefault =
        16; // 8 is default, but we use longer to increase the amount of sleep time when receiving
    static constexpr uint16_t wideLoraPreambleLengthDefault = 12; // 12 is default for wide Lora
    uint32_t preambleTimeMsec = 165;                              // calculated on startup, this is the default for LongFast
    static constexpr uint32_t PROCESSING_TIME_MSEC =
        4500;                           // time to construct, process and construct a packet again (empirically determined)
    static constexpr uint8_t CWmin = 3; // minimum CWsize
    static constexpr uint8_t CWmax = 8; // maximum CWsize

    meshtastic_MeshPacket *sendingPacket = NULL; // The packet we are currently sending
    uint32_t lastTxStart = 0L;

    uint32_t computeSlotTimeMsec();

    /** Slot time in ms for one immutable RF path, using this driver's CAD symbol count for its band. */
    [[nodiscard]] uint32_t slotTimeForPath(const RadioPath &path) const;

    /** Slot time for a bound path reference; falls back to member slotTimeMsec when unresolved or feature off. */
    [[nodiscard]] uint32_t slotTimeForPathRef(const PathRef &pathRef) const;

    /** Slot time for the original pool packet's bound path; single path, no context or feature off keeps member slotTimeMsec. */
    [[nodiscard]] uint32_t slotTimeForPacket(const meshtastic_MeshPacket *p) const;

    /** Time on air for totalPacketLen bytes at the current modem settings, for radios that can't ask RadioLib. */
    [[nodiscard]] uint32_t computeTimeOnAirMsec(uint32_t totalPacketLen) const;

    // Symbols this part scans, declared per band: a part that works in both need not scan the same
    // length in each, and the parts sharing a band do not all agree. Each driver states its own, and
    // must pass a matching symNum - these are what size the CW slot, so a mismatch mis-scales backoff.
    virtual uint8_t getCadSymbolCountSubGhz() const { return NUM_SYM_CAD; }
    virtual uint8_t getCadSymbolCountWideLora() const { return NUM_SYM_CAD_24GHZ; }

    /** Whichever of the two applies to the band actually in use. */
    uint8_t getCadSymbolCount() const;

    /**
     * A temporary buffer used for sending/receiving packets, sized to hold the biggest buffer we might need
     * */
    RadioBuffer radioBuffer __attribute__((__aligned__));
    /**
     * Enqueue a received packet for the registered receiver, with its captured RF identity.
     */
    void deliverToReceiver(meshtastic_MeshPacket *p, const RxContext &rx = RxContext{});

  public:
    /** pool is the pool we will alloc our rx packets from
     */
    RadioInterface();

    virtual ~RadioInterface()
    {
        if (active == this)
            active = nullptr;
    }

    /// The radio constructed last and not yet destroyed: the one initLoRa() kept, or null.
    static RadioInterface *active;

    /// Which of the node's radios this is. Set on every radio before any of them runs init().
    virtual void setRadioIndex(uint8_t index) { radioIndex = index; }
    uint8_t getRadioIndex() const { return radioIndex; }

    /// Paths it can hear at once, all on one frequency and bandwidth.
    virtual uint8_t receiveDetectors() const { return 1; }

    /// True if this radio's driver drives pin (CS, IRQ, reset, busy, RF switch).
    virtual bool usesPin(uint32_t pin) const { return false; }

    /// Fires once per valid received LoRa packet (arg = sender NodeNum). Used e.g. to flash LED_LORA.
    static Observable<uint32_t> loraRxPacketObservable;

    /**
     * Coerce LoRa config fields (bandwidth/spread_factor) derived from presets.
     * This is used during early bootstrapping so UIs that display these fields directly remain consistent.
     */
    // static void bootstrapLoRaConfigFromPreset(meshtastic_Config_LoRaConfig &loraConfig); // maybe superseded?

    /**
     * Return true if we think the board can go to sleep (i.e. our tx queue is empty, we are not sending or receiving)
     *
     * This method must be used before putting the CPU into deep or light sleep.
     *
     * @param deepSleep true when the radio itself is about to be powered down (deep sleep or
     * shutdown) - an in-flight transmission then vetoes sleep, since it would be truncated on
     * air. false for a light sleep where the radio stays powered and finishes the TX on its own.
     */
    virtual bool canSleep(bool deepSleep = false) { return true; }

    virtual bool wideLora() { return false; }

    /// Whether the radio can tune sub-GHz bands. False for 2.4 GHz-only chips (SX128x);
    /// multiband chips like the LR1121 keep the default.
    virtual bool supportsSubGhz() { return true; }

    /// True when a successful chip identification rejected the configured region, deferring correction.
    virtual bool regionCorrectionRequired() const { return false; }

    /// Prepare hardware for sleep.  Call this _only_ for deep sleep, not needed for light sleep.
    virtual bool sleep() { return true; }

    /// It could not go back to its home path. True if it will keep trying by itself; otherwise it is turned off.
    virtual bool retriesListening() { return false; }

    /// Disable this interface (while disabled, no packets can be sent or received)
    void disable()
    {
        disabled = true;
        sleep();
    }
    bool isDisabled() const { return disabled; }

    /**
     * Send a packet (possibly by enquing in a private fifo).  This routine will
     * later free() the packet to pool.  This routine is not allowed to stall.
     * If the txmit queue is full it might return an error
     */
    virtual ErrorCode send(meshtastic_MeshPacket *p) = 0;

    /** Return TX queue status */
    [[nodiscard]] virtual meshtastic_QueueStatus getQueueStatus()
    {
        meshtastic_QueueStatus qs;
        qs.res = qs.mesh_packet_id = qs.free = qs.maxlen = 0;
        return qs;
    }

    /** Drop queued/captured path work before a registry rebuild invalidates generations. */
    virtual void dropPathWork() {}
    /** Drop everything queued or captured and stop taking in frames, without touching the chip: for a radio that has failed. */
    virtual void abandonWork() {}
    /** Resume ingress after a path-table refresh that did not reprogram the PHY. */
    virtual void resumePathWork() {}

    /** Attempt to cancel a previously sent packet.  Returns true if a packet was found we could cancel */
    virtual bool cancelSending(NodeNum from, PacketId id) { return false; }

    /** Like cancelSending(), but only if the queued packet is addressed to `to`. Returns true if one was cancelled */
    virtual bool cancelSendingTo(NodeNum from, PacketId id, NodeNum to) { return false; }

    /** Attempt to find a packet in the TxQueue. Returns true if the packet was found. */
    virtual bool findInTxQueue(NodeNum from, PacketId id) { return false; }

    // methods from radiohead

    /// Initialise the Driver transport hardware and software.
    /// Make sure the Driver is properly configured before calling init().
    /// \return true if initialisation succeeded.
    virtual bool init();

    /// Apply any radio provisioning changes
    /// Make sure the Driver is properly configured before calling init().
    /// \return true if initialisation succeeded.
    virtual bool reconfigure();

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    /** Reprogram the radio from an explicit RF path snapshot without consulting config.lora. */
    bool reconfigureWithPath(const RadioPath &path, const PathRef &pathRef = PathRef{});
#endif

    /** Refresh the applied path reference after a path-table rebuild left the lead path's settings unchanged. */
    bool refreshAppliedPath();

    /** The delay to use for retransmitting dropped packets */
    [[nodiscard]] virtual uint32_t getRetransmissionMsec(const meshtastic_MeshPacket *p);

    /** The delay to use when we want to send something. A null packet keeps the member slotTimeMsec. */
    [[nodiscard]] uint32_t getTxDelayMsec(const meshtastic_MeshPacket *p = nullptr);
    /** The delay to use when the caller has only a packet copy without context and passes its slot. */
    [[nodiscard]] uint32_t getTxDelayMsec(uint32_t slotMsec);

    /** The CW to use when calculating SNR_based delays */
    [[nodiscard]] uint8_t getCWsize(float snr);

    /** The worst-case SNR_based packet delay. A null packet keeps the member slotTimeMsec. */
    [[nodiscard]] uint32_t getTxDelayMsecWeightedWorst(float snr, const meshtastic_MeshPacket *p = nullptr);
    /** Worst-case delay with an explicit slot for a copy without context. */
    [[nodiscard]] uint32_t getTxDelayMsecWeightedWorst(float snr, uint32_t slotMsec);

    /** Returns true if we should rebroadcast early like a ROUTER */
    [[nodiscard]] bool shouldRebroadcastEarlyLikeRouter(meshtastic_MeshPacket *p);

    /** The delay to use when we want to flood a message. Use a weighted scale based on SNR */
    [[nodiscard]] uint32_t getTxDelayMsecWeighted(meshtastic_MeshPacket *p);
    /** Weighted delay with an explicit slot for a packet copy without context. */
    [[nodiscard]] uint32_t getTxDelayMsecWeighted(meshtastic_MeshPacket *p, uint32_t slotMsec);

    /** If the packet is not already in the late rebroadcast window, move it there */
    virtual void clampToLateRebroadcastWindow(NodeNum from, PacketId id) { return; }

    /**
     * If there is a packet pending TX in the queue with a worse hop limit, remove it pending replacement with a better version
     * @return Whether a pending packet was removed
     */
    virtual bool removePendingTXPacket(NodeNum from, PacketId id, uint32_t hop_limit_lt) { return false; }

#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    // One path, so these are the ordinary versions
    bool cancelSendingOnPath(NodeNum from, PacketId id, const PathRef &) { return cancelSending(from, id); }
    bool cancelSendingToOnPath(NodeNum from, PacketId id, NodeNum to, const PathRef &) { return cancelSendingTo(from, id, to); }
    bool findInTxQueueOnPath(NodeNum from, PacketId id, const PathRef &) { return findInTxQueue(from, id); }
    void clampToLateRebroadcastWindowOnPath(NodeNum from, PacketId id, const PathRef &)
    {
        clampToLateRebroadcastWindow(from, id);
    }
#else
    /** Internal path-scoped variants: act only on a queued packet bound to `path`. */
    virtual bool cancelSendingOnPath(NodeNum from, PacketId id, const PathRef &path)
    {
        (void)path;
        return false;
    }
    virtual bool cancelSendingToOnPath(NodeNum from, PacketId id, NodeNum to, const PathRef &path)
    {
        (void)to;
        (void)path;
        return false;
    }
    virtual bool findInTxQueueOnPath(NodeNum from, PacketId id, const PathRef &path)
    {
        (void)path;
        return false;
    }
    virtual void clampToLateRebroadcastWindowOnPath(NodeNum from, PacketId id, const PathRef &path)
    {
        (void)from;
        (void)id;
        (void)path;
    }
    /**
     * As removePendingTXPacket, but atomically only for a queued packet bound to `path`.
     * @return Whether a matching path-bound packet was removed
     */
    virtual bool removePendingTXPacketOnPath(NodeNum from, PacketId id, uint32_t hop_limit_lt, const PathRef &path)
    {
        (void)from;
        (void)id;
        (void)hop_limit_lt;
        (void)path;
        return false;
    }
#endif

    /**
     * Calculate airtime per
     * https://www.rs-online.com/designspark/rel-assets/ds-assets/uploads/knowledge-items/application-notes-for-the-internet-of-things/LoRa%20Design%20Guide.pdf
     * section 4
     *
     * @return num msecs for the packet
     */
    [[nodiscard]] uint32_t getPacketTime(const meshtastic_MeshPacket *p, bool received = false);
    [[nodiscard]] virtual uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) = 0;

    /**
     * Get the channel we saved.
     */
    [[nodiscard]] uint32_t getChannelNum();

    /**
     * Get the frequency we saved.
     */
    [[nodiscard]] virtual float getFreq();

    /** The immutable RF path last resolved from the committed config. */
    [[nodiscard]] const RadioPath &getResolvedPath() const { return resolvedPath; }

#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    bool readRxDetector(uint8_t &) const { return false; }
#else
    /** Path identity programmed for a detector; drivers expose their applied map only. */
    virtual PathRef appliedPathForDetector(uint8_t detector) const { return detector == 0 ? appliedPath : PathRef{}; }

    /** Read the detector that received the current frame (for drivers that report it). */
    virtual bool readRxDetector(uint8_t &detector) const
    {
        detector = appliedDetector;
        return true;
    }
#endif

    /// Some boards (1st gen Pinetab Lora module) have broken IRQ wires, so we need to poll via i2c registers
    virtual bool isIRQPending() { return false; }

    // Whether we use the default frequency slot given our LoRa config (region and modem preset)
    static bool uses_default_frequency_slot;

    // Whether we have a custom channel name
    static bool uses_custom_channel_name;

    static bool checkOrClampConfigLora(meshtastic_Config_LoRaConfig &loraConfig, bool clamp);

    // Check if a candidate region is compatible and valid, with no side effects (safe for
    // speculative UI checks). prospectiveLicensedOwner is for a UI flow that requires
    // confirmation before it sets the owner licensed. errBuf and errType, if given, receive the failure reason.
    static bool checkConfigRegion(const meshtastic_Config_LoRaConfig &loraConfig, char *errBuf = nullptr, size_t errLen = 0,
                                  bool prospectiveLicensedOwner = false,
                                  meshtastic_ClientNotification_NotificationType *errType = nullptr);

    // Check if a candidate region is compatible and valid. On failure, logs at ERROR,
    // records a critical error, and sends a client notification.
    static bool validateConfigRegion(const meshtastic_Config_LoRaConfig &loraConfig);

    // Check if a candidate radio configuration is valid.
    static bool validateConfigLora(const meshtastic_Config_LoRaConfig &loraConfig);

    // Make a candidate radio configuration valid, even if it isn't.
    static void clampConfigLora(meshtastic_Config_LoRaConfig &loraConfig);

    // How many frequency slots the config's region holds at the config's bandwidth. 0 for an UNSET region.
    static uint32_t frequencySlotCount(const meshtastic_Config_LoRaConfig &loraConfig);

    // The 1-based slot a config tunes for a channel name, and the only slot rule: an in-range channel_num wins,
    // else the region's override slot if it fits, else the name hash (the preset name where overrideSlot is -1).
    static uint32_t resolveFrequencySlot(const meshtastic_Config_LoRaConfig &loraConfig, const char *channelName);

    // If preset is locked to a sibling of currentRegion among the swappable EU regions
    // (EU_868/EU_866/EU_N_868), return the sibling region owning the preset, else nullptr.
    static const RegionInfo *regionSwapForPreset(meshtastic_Config_LoRaConfig_RegionCode currentRegion,
                                                 meshtastic_Config_LoRaConfig_ModemPreset preset);

  protected:
    int8_t power = 17;      // Final driver output after limitPower()
    RadioPath resolvedPath; // Last resolved RF path for the live config
    PathRef appliedPath;    // Generation reference programmed into the radio (invalid when unknown)
    uint8_t appliedDetector = 0;
    uint8_t syncWord = RADIO_PATH_SYNC_WORD;

    float savedFreq = 0;
    uint32_t savedChannelNum;

    void applyPathSnapshot(const RadioPath &path, const PathRef &pathRef);
    bool hasPendingPathOverride() const { return pathOverridePending; }
    const RadioPath &pendingPathOverride() const { return pendingPath; }
    const PathRef &pendingPathRefOverride() const { return pendingPathRef; }
    void setPendingPathOverride(const RadioPath &path, const PathRef &ref)
    {
        pendingPath = path;
        pendingPathRef = ref;
        pathOverridePending = true;
    }

    /***
     * given a packet set sendingPacket and decode the protobufs into radiobuf.  Returns # of bytes to send (including the
     * PacketHeader & payload).
     *
     * Used as the first step of
     */
    [[nodiscard]] size_t beginSending(meshtastic_MeshPacket *p);

    /** beginSending()'s encoding into radioBuffer, without claiming sendingPacket; returns the bytes to send */
    [[nodiscard]] size_t encodeRadioBuffer(meshtastic_MeshPacket *p);

    /**
     * Some regulatory regions limit xmit power.
     * This function should be called by subclasses after setting their desired power.  It might lower it
     */
    void limitPower(int8_t loraMaxPower, int8_t loraMinPower = INT8_MIN);

    /**
     * Save the frequency we selected for later reuse.
     */
    virtual void saveFreq(float savedFreq);

    /**
     * Save the channel we selected for later reuse.
     */
    virtual void saveChannelNum(uint32_t savedChannelNum);

    /**
     * Get current RSSI reading from the radio.
     * Returns 0 if not available.
     */
    virtual int16_t getCurrentRSSI() { return 0; }

  private:
    RadioPath pendingPath;
    PathRef pendingPathRef;
    bool pathOverridePending = false;

    /**
     * Convert our modemConfig enum into wf, sf, etc...
     *
     * These parameters will be pull from the channelSettings global
     */
    bool applyModemConfig();

    /// Take on the settings this radio listens with: the configured ones for radio 0, its home path for any other.
    bool applyHomePath();

    /// Return 0 if sleep is okay. A non-NULL argument means the radio is about to be powered
    /// down (deep sleep / shutdown), see doPreflightSleep()
    int preflightSleepCb(void *deepSleep = NULL) { return canSleep(deepSleep != NULL) ? 0 : 1; }

    int notifyDeepSleepCb(void *unused = NULL);
};

std::unique_ptr<RadioInterface> initLoRa();

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
/// True only when detection may rebuild paths and program the listen set: correction succeeded and reboot is not pending.
bool shouldPrepareRadioPathsAfterDetection(bool correctionOk, bool pathsAlreadyRebuilt, bool rebootScheduled);
/// Rebuild paths and program the listen set after an LR2021 detection; falls back to the lead path alone on failure.
bool prepareRadioPathsAfterDetection(RadioInterface *rIf, bool pathsAlreadyRebuilt);
#if RADIO_PATHS_AUTO_SIDEBANDS
/// Write fresh-start default sideband channels once after detection; returns true when channels changed.
bool applyFreshSidebandChannelsAfterDetection();
#endif
#endif

// True if pin belongs to the LoRa radio (its driver's pins, SPI bus or front end); config must not reuse it.
bool isRadioPin(uint32_t pin);

// What the plain-RX poll does with PREAMBLE/HEADER flags that no RX_DONE has consumed.
enum class StaleRxFlagAction : uint8_t { Keep, ClearPreamble, ClearHeaderErr, Rearm };

// RX_DONE clears every flag, so one still latched a max packet after first sight has no frame behind it.
// One header raises HEADER_VALID or HEADER_ERR and never both (SX1262 DS rev 2.1 table 13-29), so an error
// beside a valid header is an earlier frame's and is retired without touching the valid header's window.
// Where a header error wedges RX instead (SX1280 DS rev 3.3 16.2) the two together mean something else: RX
// could not have reached a later header while wedged, so the error is the NEWER of the two, the frame behind
// that valid header is dead, and only a re-arm gets the chip listening again - there is nothing left to abort.
constexpr StaleRxFlagAction staleRxFlagAction(bool validSeen, bool errSeen, bool errWedgesRx, uint32_t sinceFirstSeenMsec,
                                              uint32_t maxPacketTimeMsec)
{
    return validSeen && errSeen                     ? (errWedgesRx ? StaleRxFlagAction::Rearm : StaleRxFlagAction::ClearHeaderErr)
           : sinceFirstSeenMsec < maxPacketTimeMsec ? StaleRxFlagAction::Keep
           : validSeen                              ? StaleRxFlagAction::Rearm
           : !errSeen                               ? StaleRxFlagAction::ClearPreamble
           : errWedgesRx                            ? StaleRxFlagAction::Rearm
                                                    : StaleRxFlagAction::ClearHeaderErr;
}

// How long after a preamble sighting a frame we can decode would have latched HEADER_VALID: the rest of the preamble plus
// the ~12.25 symbols of sync word, SFD and explicit header, and 2 more because PREAMBLE_DETECTED dates from a look, not
// from the first symbol. Taken from sf and bw, never from preambleTimeMsec: that is whole milliseconds, and a wide-LoRa
// symbol is tens of microseconds, so the stored value truncates to 0 and would make every sighting peekable at once.
inline uint32_t preambleHeaderGraceMsec(uint8_t sf, float bwKhz, uint16_t preambleLength)
{
    const float symbolMsec = (float)pow_of_2(sf) / bwKhz; // bw is in kHz, so a symbol time comes out in milliseconds
    const float grace = symbolMsec * (preambleLength + 14.25f);
    const uint32_t whole = (uint32_t)grace;
    return grace > (float)whole ? whole + 1 : whole; // round up, so a sub-millisecond grace is never zero
}

/// Debug printing for packets
void printPacket(const char *prefix, const meshtastic_MeshPacket *p);
