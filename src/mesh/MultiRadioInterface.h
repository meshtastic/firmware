#pragma once

#include "RadioInterface.h"
#include "RadioPlacement.h"
#include <memory>

#if MESHTASTIC_MAX_RADIOS > 1
/**
 * Two radios behind the one interface the Router knows.
 *
 * Radio 0 and radio 1 are hardware, and the numbers never move. Whoever builds the pair decides which is which.
 *
 * To build a pair:
 *   1. Construct both radios. Don't call init() on either.
 *   2. Hand them to MultiRadioInterface, radio 0 first. This numbers them, which picks their interrupt handlers.
 *   3. If they can ever share a band, or share a PA, call setTransmitPeer() on each.
 *   4. Call init() on the MultiRadioInterface. It starts radio 1 only if a path needs it.
 *
 * A packet goes to the radio that serves its path, and to radio 0 if it has no path. Radio 0 carries the lead path and answers
 * for the node: reconfigure() fails only when radio 0 does. If radio 1 fails it is turned off until a restart, and its paths
 * become visits by radio 0, where radio 0 can carry them.
 *
 * A path no radio listens to is a visit: its radio retunes, runs CAD there, sends, and goes back.
 */
class MultiRadioInterface final : public RadioInterface
{
  public:
    /// Radio 1 may be null. One that isn't a RadioLibInterface must implement abandonWork(), or its queue outlives a failure.
    MultiRadioInterface(std::unique_ptr<RadioInterface> radio0, std::unique_ptr<RadioInterface> radio1);
    // A bare nullptr would otherwise pick the Radio1Maker constructor
    MultiRadioInterface(std::unique_ptr<RadioInterface> radio0, std::nullptr_t)
        : MultiRadioInterface(std::move(radio0), std::unique_ptr<RadioInterface>())
    {
    }

    /// Builds the driver to try next on radio 1's pins, not initialised, or null when there are no more.
    using Radio1Maker = std::unique_ptr<RadioInterface> (*)(uint8_t attempt);
    /// For a board whose second chip may be of any type. Radio 0 is already running. Follow with startOthers().
    MultiRadioInterface(std::unique_ptr<RadioInterface> runningRadio0, Radio1Maker makeRadio1);
    /// Place the paths and start radio 1, if a path needs it. Radio 0 must be running.
    void startOthers();

    RadioInterface *getRadio(uint8_t index) const { return index < MESHTASTIC_MAX_RADIOS ? radios[index].get() : nullptr; }

    bool init() override;
    bool reconfigure() override;
    bool sleep() override;
    bool canSleep(bool deepSleep = false) override;
    bool usesPin(uint32_t pin) const override;
    bool isIRQPending() override;
    void dropPathWork() override;
    void resumePathWork() override;

    ErrorCode send(meshtastic_MeshPacket *p) override;
    meshtastic_QueueStatus getQueueStatus() override;
    uint32_t getRetransmissionMsec(const meshtastic_MeshPacket *p) override;
    bool cancelSending(NodeNum from, PacketId id) override;
    bool cancelSendingTo(NodeNum from, PacketId id, NodeNum to) override;
    bool findInTxQueue(NodeNum from, PacketId id) override;
    void clampToLateRebroadcastWindow(NodeNum from, PacketId id) override;
    bool removePendingTXPacket(NodeNum from, PacketId id, uint32_t hop_limit_lt) override;
    bool cancelSendingOnPath(NodeNum from, PacketId id, const PathRef &path) override;
    bool cancelSendingToOnPath(NodeNum from, PacketId id, NodeNum to, const PathRef &path) override;
    bool findInTxQueueOnPath(NodeNum from, PacketId id, const PathRef &path) override;
    void clampToLateRebroadcastWindowOnPath(NodeNum from, PacketId id, const PathRef &path) override;
    bool removePendingTXPacketOnPath(NodeNum from, PacketId id, uint32_t hop_limit_lt, const PathRef &path) override;

    // Radio 0's answers, for what asks about the configured settings
    bool wideLora() override { return radios[0]->wideLora(); }
    bool supportsSubGhz() override { return radios[0]->supportsSubGhz(); }
    bool regionCorrectionRequired() const override { return radios[0]->regionCorrectionRequired(); }
    uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) override
    {
        return radios[0]->getPacketTime(totalPacketLen, received);
    }
    float getFreq() override { return radios[0]->getFreq(); }

  private:
    enum class State : uint8_t {
        Off,     // never initialised: no path has needed it
        Idle,    // initialised, in standby with nothing to listen to
        Running, // on its home path
        Failed,  // absent or given up
    };

    std::unique_ptr<RadioInterface> radios[MESHTASTIC_MAX_RADIOS];
    State states[MESHTASTIC_MAX_RADIOS] = {};
    bool pathWorkPaused = false;
    Radio1Maker makeRadio1 = nullptr; // set while radio 1's chip is unknown
    uint16_t triedRadio1 = 0;         // bit n: driver n was started and nothing answered

    void place();
    bool startOrProgram(uint8_t index);
    /// Try each driver on radio 1's pins, once. Only those with a path they can listen on are started, as a radio needs one to
    /// start; the rest wait for a settings change that gives them one.
    void findRadio1();
    /// Put every radio but radio 0 on its home path, placing the paths again each time one fails.
    void programOthers();
    /// Notice a radio that disabled itself, as the path service does to one that can't get back to its home path.
    void dropFailedRadios();
    bool isUp(uint8_t index) const { return states[index] == State::Idle || states[index] == State::Running; }
    RadioInterface &radioFor(const PathRef &path);
};
#endif
