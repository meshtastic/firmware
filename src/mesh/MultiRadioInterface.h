#pragma once

#include "RadioInterface.h"
#include "RadioPlacement.h"
#include <memory>

#if MESHTASTIC_MAX_RADIOS > 1
/**
 * Several radios behind the one interface the Router knows.
 *
 * A packet goes to the radio that serves its path, and to radio 0 if it has none. Radio 0 carries the lead path and answers
 * for the node: the settings are its own, and reconfigure() fails only when it does. Another radio that fails is turned off,
 * and its paths become visits by radio 0 where radio 0 can carry them. Nothing tries it again until a restart.
 *
 * Radios in range of each other on one band need RadioLibInterface::setTransmitPeer() as well; whoever builds them does it.
 */
class MultiRadioInterface final : public RadioInterface
{
  public:
    /// Takes both before either has run init(), as that is when a radio's index picks its interrupt handlers. The second may
    /// be null.
    MultiRadioInterface(std::unique_ptr<RadioInterface> lead, std::unique_ptr<RadioInterface> second);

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

    // The lead radio's answers, for what asks about the configured settings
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

    void place();
    bool startOrProgram(uint8_t index);
    /// Put every radio but the lead one on its home path, placing the paths again each time one fails.
    void programOthers();
    /// Notice a radio that disabled itself, as the path service does to one that can't get back to its home path.
    void dropFailedRadios();
    bool isUp(uint8_t index) const { return states[index] == State::Idle || states[index] == State::Running; }
    RadioInterface &radioFor(const PathRef &path);
};
#endif
