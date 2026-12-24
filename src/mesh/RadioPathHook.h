#pragma once

#include "MeshTypes.h"
#include "RadioPath.h"

class RadioInterface;

// What the driver should do with a packet after the path hook ran.
enum class TxOutcome : uint8_t {
    Sent,     // the radio reported the end of the transmission
    Aborted,  // launched, but cut short or failed: it may or may not have been on the air
    Dropped,  // packet will not be transmitted
    Deferred, // packet returned to the queue for another attempt
};

// Local routing intent that path selection needs but the packet header cannot carry.
struct TxIntent {
    bool explicitChannel = false;  // caller explicitly named p.channel (including channel 0)
    bool localOrigin = false;      // originated here rather than relayed or injected
    bool fromMqttDownlink = false; // non-RF MQTT ingress; bind channel mask without RF evidence
    uint8_t channel = 0;
};

// Synchronous readout status handed to captureRx (never read behind the driver's back).
struct RxStatus {
    uint32_t airtimeMs = 0;
    bool detectorValid = false;
    uint8_t detector = 0xff;
};

#if MESHTASTIC_EXCLUDE_RADIO_PATHS
/// Whole feature off: no path hooks are registered; implementations give single-path and beacon behaviour.
class RadioPathHooks
{
  public:
    /// False drops the packet. *retuned is set when the radio moved to a channel nobody has listened on yet, so the driver
    /// owes a fresh transmit delay before the scan.
    static bool prepareTx(RadioInterface &iface, meshtastic_MeshPacket &p, bool *retuned = nullptr);
    /// The attempt is over: restore the listen path, and free p unless it was deferred or the caller still needs it.
    static void finishTx(RadioInterface &iface, meshtastic_MeshPacket &p, TxOutcome outcome, bool release = true);
    /// Release a packet that leaves the queue without a TX attempt.
    static void dropQueued(RadioInterface &iface, meshtastic_MeshPacket &p);
    static float txDutyCycleLimit(const RadioInterface &iface, const meshtastic_MeshPacket &p);
    static bool selectTx(meshtastic_MeshPacket &p, const TxIntent &intent);
    static uint8_t channelForPacket(const meshtastic_MeshPacket &p);
    static PathRef pathOfPacket(const meshtastic_MeshPacket &p);
    static bool retainPath(PathRef ref);
    static void releasePath(PathRef ref);
    static RxContext captureRx(const RadioInterface &iface, const RxStatus &status);
    static uint32_t rxAirtimeMs(const RxContext &rx, uint32_t totalPacketLen, uint8_t rxCR, bool hasCRC, bool headerInfoValid);
};
#else
/**
 * A module's intrusive hook into the radio path lifecycle. The radio drivers know this interface
 * and nothing about the path service implementing it.
 */
class RadioPathHook
{
    friend class RadioPathHooks;

    RadioPathHook *nextHook = nullptr;
    static RadioPathHook *hookList;

  public:
    RadioPathHook();
    virtual ~RadioPathHook();

    /// Reserve/validate/program the TX path after queue ownership, before CAD/launch.
    virtual bool prepareTx(RadioInterface &iface, meshtastic_MeshPacket &p)
    {
        (void)iface;
        (void)p;
        return true;
    }

    /// Restore and release TX attempt state exactly once on every exit.
    virtual void finishTx(RadioInterface &iface, meshtastic_MeshPacket &p, TxOutcome outcome)
    {
        (void)iface;
        (void)p;
        (void)outcome;
    }

    /// Strictest duty-cycle limit applicable to this packet's target path.
    virtual float txDutyCycleLimit(const RadioInterface &iface, const meshtastic_MeshPacket &p) const
    {
        (void)iface;
        (void)p;
        return 100.0f;
    }

    /// Bind/select the packet's RF path before reliable copy allocation and encode.
    virtual bool selectTx(meshtastic_MeshPacket &p, const TxIntent &intent)
    {
        (void)p;
        (void)intent;
        return false;
    }

    /// Channel index resolved for an outgoing packet from the current path evidence.
    virtual uint8_t channelForPacket(const meshtastic_MeshPacket &p) const { return p.channel; }

    /// RF path currently attached to a packet (bound TX, captured RX, or invalid).
    virtual PathRef pathOfPacket(const meshtastic_MeshPacket &p) const
    {
        (void)p;
        return PathRef{};
    }

    /// Registry lifetime operations needed by readout pins; drivers call these instead of the registry.
    virtual bool retainPath(PathRef ref)
    {
        (void)ref;
        return false;
    }
    virtual void releasePath(PathRef ref) { (void)ref; }

    /// Build the RX context from synchronous readout status and the applied detector state.
    virtual RxContext captureRx(const RadioInterface &iface, const RxStatus &status) const
    {
        (void)iface;
        (void)status;
        return RxContext{};
    }

    /// Captured detector path airtime for an RX context, or 0 when the driver should use its own measurement.
    virtual uint32_t rxAirtimeMs(const RxContext &rx, uint32_t totalPacketLen, uint8_t rxCR, bool hasCRC,
                                 bool headerInfoValid) const
    {
        (void)rx;
        (void)totalPacketLen;
        (void)rxCR;
        (void)hasCRC;
        (void)headerInfoValid;
        return 0;
    }
};

/// Driver-side fan-out over the registered path hooks; no-ops when none are registered.
class RadioPathHooks
{
  public:
    /// False drops the packet. *retuned is set when the radio moved to a channel nobody has listened on yet, so the driver
    /// owes a fresh transmit delay before the scan.
    static bool prepareTx(RadioInterface &iface, meshtastic_MeshPacket &p, bool *retuned = nullptr);
    /// The attempt is over: restore the listen path, and free p unless it was deferred or the caller still needs it.
    static void finishTx(RadioInterface &iface, meshtastic_MeshPacket &p, TxOutcome outcome, bool release = true);
    /// Release a packet that leaves the queue without a TX attempt.
    static void dropQueued(RadioInterface &iface, meshtastic_MeshPacket &p);
    static float txDutyCycleLimit(const RadioInterface &iface, const meshtastic_MeshPacket &p);
    static bool selectTx(meshtastic_MeshPacket &p, const TxIntent &intent);
    static uint8_t channelForPacket(const meshtastic_MeshPacket &p);
    static PathRef pathOfPacket(const meshtastic_MeshPacket &p);
    static bool retainPath(PathRef ref);
    static void releasePath(PathRef ref);
    static RxContext captureRx(const RadioInterface &iface, const RxStatus &status);
    static uint32_t rxAirtimeMs(const RxContext &rx, uint32_t totalPacketLen, uint8_t rxCR, bool hasCRC, bool headerInfoValid);
};

#endif
