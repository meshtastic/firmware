#include "MultiRadioInterface.h"

#if MESHTASTIC_MAX_RADIOS > 1
#include "NodeDB.h"
#include "RadioPathService.h"

MultiRadioInterface::MultiRadioInterface(std::unique_ptr<RadioInterface> radio0, std::unique_ptr<RadioInterface> radio1)
{
    radios[0] = std::move(radio0);
    radios[1] = std::move(radio1);
    for (uint8_t i = 0; i < MESHTASTIC_MAX_RADIOS; i++)
        if (radios[i])
            radios[i]->setRadioIndex(i);
        else
            states[i] = State::Failed;
}

MultiRadioInterface::MultiRadioInterface(std::unique_ptr<RadioInterface> runningRadio0, Radio1Maker makeRadio1)
    : makeRadio1(makeRadio1)
{
    radios[0] = std::move(runningRadio0);
    states[0] = State::Running;
}

void MultiRadioInterface::findRadio1()
{
    bool triedNow = false, allTried = true;
    for (uint8_t attempt = 0; (radios[1] = makeRadio1(attempt)); attempt++) {
        if (!(triedRadio1 & (1u << attempt))) {
            radios[1]->setRadioIndex(1);
            place(); // what it may listen on depends on what it is
            const PathRef home = radioPathService.homePath(1);
            if (home.valid()) {
                triedNow = true;
                triedRadio1 |= (uint16_t)(1u << attempt);
                radioPathService.noteReceivePlacedPaths(&home, 1, 1);
                if (startOrProgram(1)) {
                    makeRadio1 = nullptr;
                    break;
                }
                radioPathService.noteReceivePlacedPaths(nullptr, 0, 1);
            } else {
                allTried = false; // it may be this chip, once there is a path for it
            }
        }
        radios[1].reset();
    }
    active = this; // each driver tried took it
    if (radios[1])
        return;
    if (triedNow)
        LOG_ERROR("Radio 1 not found, its paths move to radio 0");
    if (allTried) {
        states[1] = State::Failed;
        makeRadio1 = nullptr;
    }
    place();
}

void MultiRadioInterface::dropFailedRadios()
{
    if (disabled)
        return; // all of them are off, and none failed
    bool any = false;
    for (uint8_t i = 1; i < MESHTASTIC_MAX_RADIOS; i++)
        if (isUp(i) && radios[i]->isDisabled()) {
            LOG_ERROR("Radio %u is off, its paths move to radio 0", (unsigned)i);
            states[i] = State::Failed;
            radios[i]->disable();     // it may have failed in the middle of a packet, with radio 0 waiting for the end of it
            radios[i]->abandonWork(); // or its packets would block every later settings change
            radioPathService.noteReceivePlacedPaths(nullptr, 0, i);
            any = true;
        }
    if (any)
        place();
}

void MultiRadioInterface::place()
{
    RadioPath paths[MAX_RADIO_PATHS];
    PathRef refs[MAX_RADIO_PATHS];
    const uint8_t count = radioPathService.copyPublishedPaths(paths, refs, MAX_RADIO_PATHS);
    uint8_t transmitOnly = 0;
    for (uint8_t i = 0; i < count; i++)
        if (!radioPathService.pathMayListen(refs[i]))
            transmitOnly |= (uint8_t)(1u << i);
    RadioCapability capability[MESHTASTIC_MAX_RADIOS];
    for (uint8_t i = 0; i < MESHTASTIC_MAX_RADIOS; i++)
        if (radios[i] && states[i] != State::Failed)
            capability[i] = {radios[i]->wideLora(), radios[i]->supportsSubGhz(), radios[i]->receiveDetectors(), true};
    meshtastic_Config_LoRaConfig_RegionCode pin = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
#ifdef REGULATORY_LORA_REGIONCODE
    pin = REGULATORY_LORA_REGIONCODE;
#endif
    radioPathService.setPlacement(planRadioPlacement(paths, count, transmitOnly, capability, devicestate.owner.is_licensed, pin));
}

bool MultiRadioInterface::startOrProgram(uint8_t index)
{
    const bool wasRunning = states[index] == State::Running;
    const bool ok =
        states[index] == State::Off ? radios[index]->init() : radios[index]->reconfigure() || radios[index]->retriesListening();
    if (!ok)
        return false;
    states[index] = State::Running;
    if (wasRunning)
        return true;
    if (pathWorkPaused)
        radios[index]->dropPathWork(); // started in the middle of a settings change, which resumes it with the others
    else
        radios[index]->resumePathWork();
    return true;
}

void MultiRadioInterface::programOthers()
{
    for (uint8_t i = 1; i < MESHTASTIC_MAX_RADIOS; i++) {
        if (states[i] == State::Failed)
            continue;
        if (!radios[i]) {
            findRadio1();
            continue;
        }
        const PathRef home = radioPathService.homePath(i);
        if (!home.valid()) {
            if (states[i] == State::Running) {
                radios[i]->dropPathWork(); // standby: what it hears now belongs to no path
                states[i] = State::Idle;
            }
            continue;
        }
        // Before the radio starts, so its first frame counts. An LR2021 reports its whole set over this.
        radioPathService.noteReceivePlacedPaths(&home, 1, i);
        if (startOrProgram(i))
            continue;
        LOG_ERROR("Radio %u failed, its paths move to radio 0", (unsigned)i);
        if (isUp(i)) {
            radios[i]->disable();
            radios[i]->abandonWork();
        } else {
            radios[i].reset(); // as initLoRa() does: sleeping a chip that never started can hang or assert
        }
        states[i] = State::Failed;
        radioPathService.noteReceivePlacedPaths(nullptr, 0, i);
        place();
    }
}

bool MultiRadioInterface::init()
{
    place();
    if (!radios[0]->init())
        return false;
    states[0] = State::Running;
    programOthers();
    return true;
}

void MultiRadioInterface::startOthers()
{
    place();
    programOthers();
}

bool MultiRadioInterface::reconfigure()
{
    dropFailedRadios();
    place();
    if (!radios[0]->reconfigure())
        return false;
    programOthers();
    return true;
}

bool MultiRadioInterface::sleep()
{
    dropFailedRadios();
    bool ok = true;
    for (uint8_t i = 0; i < MESHTASTIC_MAX_RADIOS; i++) {
        if (!isUp(i))
            continue;
        if (disabled)
            radios[i]->disable();
        else
            ok = radios[i]->sleep() && ok;
    }
    return ok;
}

bool MultiRadioInterface::canSleep(bool deepSleep)
{
    for (const auto &radio : radios)
        if (radio && !radio->canSleep(deepSleep))
            return false;
    return true;
}

bool MultiRadioInterface::usesPin(uint32_t pin) const
{
    for (const auto &radio : radios)
        if (radio && radio->usesPin(pin))
            return true;
    return false;
}

bool MultiRadioInterface::isIRQPending()
{
    for (uint8_t i = 0; i < MESHTASTIC_MAX_RADIOS; i++)
        if (isUp(i) && radios[i]->isIRQPending())
            return true;
    return false;
}

void MultiRadioInterface::dropPathWork()
{
    dropFailedRadios(); // standby on a chip that is asleep or dead can assert
    pathWorkPaused = true;
    for (uint8_t i = 0; i < MESHTASTIC_MAX_RADIOS; i++)
        if (isUp(i))
            radios[i]->dropPathWork();
}

void MultiRadioInterface::resumePathWork()
{
    pathWorkPaused = false;
    for (uint8_t i = 0; i < MESHTASTIC_MAX_RADIOS; i++)
        if (states[i] == State::Running)
            radios[i]->resumePathWork();
}

RadioInterface &MultiRadioInterface::radioFor(const PathRef &path)
{
    dropFailedRadios();
    return *radios[radioPathService.radioForPath(path)];
}

ErrorCode MultiRadioInterface::send(meshtastic_MeshPacket *p)
{
    if (disabled) {
        packetPool.release(p);
        return ERRNO_DISABLED;
    }
    return radioFor(radioPathService.pathOfPacket(*p)).send(p);
}

meshtastic_QueueStatus MultiRadioInterface::getQueueStatus()
{
    // The client can't say which radio its next packet is for, so promise no more than the fullest queue has left
    meshtastic_QueueStatus least = radios[0]->getQueueStatus();
    for (uint8_t i = 1; i < MESHTASTIC_MAX_RADIOS; i++) {
        if (states[i] != State::Running)
            continue;
        const meshtastic_QueueStatus qs = radios[i]->getQueueStatus();
        if (qs.free < least.free)
            least = qs;
    }
    return least;
}

uint32_t MultiRadioInterface::getRetransmissionMsec(const meshtastic_MeshPacket *p)
{
    return radioFor(radioPathService.pathOfPacket(*p)).getRetransmissionMsec(p);
}

// Without a path, a packet may be queued on any radio, so these reach all of them
bool MultiRadioInterface::cancelSending(NodeNum from, PacketId id)
{
    bool any = false;
    for (const auto &radio : radios)
        any = (radio && radio->cancelSending(from, id)) || any;
    return any;
}

bool MultiRadioInterface::cancelSendingTo(NodeNum from, PacketId id, NodeNum to)
{
    bool any = false;
    for (const auto &radio : radios)
        any = (radio && radio->cancelSendingTo(from, id, to)) || any;
    return any;
}

bool MultiRadioInterface::findInTxQueue(NodeNum from, PacketId id)
{
    for (const auto &radio : radios)
        if (radio && radio->findInTxQueue(from, id))
            return true;
    return false;
}

void MultiRadioInterface::clampToLateRebroadcastWindow(NodeNum from, PacketId id)
{
    for (const auto &radio : radios)
        if (radio)
            radio->clampToLateRebroadcastWindow(from, id);
}

bool MultiRadioInterface::removePendingTXPacket(NodeNum from, PacketId id, uint32_t hop_limit_lt)
{
    bool any = false;
    for (const auto &radio : radios)
        any = (radio && radio->removePendingTXPacket(from, id, hop_limit_lt)) || any;
    return any;
}

bool MultiRadioInterface::cancelSendingOnPath(NodeNum from, PacketId id, const PathRef &path)
{
    return radioFor(path).cancelSendingOnPath(from, id, path);
}

bool MultiRadioInterface::cancelSendingToOnPath(NodeNum from, PacketId id, NodeNum to, const PathRef &path)
{
    return radioFor(path).cancelSendingToOnPath(from, id, to, path);
}

bool MultiRadioInterface::findInTxQueueOnPath(NodeNum from, PacketId id, const PathRef &path)
{
    return radioFor(path).findInTxQueueOnPath(from, id, path);
}

void MultiRadioInterface::clampToLateRebroadcastWindowOnPath(NodeNum from, PacketId id, const PathRef &path)
{
    radioFor(path).clampToLateRebroadcastWindowOnPath(from, id, path);
}

bool MultiRadioInterface::removePendingTXPacketOnPath(NodeNum from, PacketId id, uint32_t hop_limit_lt, const PathRef &path)
{
    return radioFor(path).removePendingTXPacketOnPath(from, id, hop_limit_lt, path);
}
#endif
