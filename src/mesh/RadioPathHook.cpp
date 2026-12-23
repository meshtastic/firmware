#include "configuration.h"
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
#include "RadioPathHook.h"

RadioPathHook *RadioPathHook::hookList = nullptr;

RadioPathHook::RadioPathHook()
{
    nextHook = hookList;
    hookList = this;
}

RadioPathHook::~RadioPathHook()
{
    for (RadioPathHook **slot = &hookList; *slot; slot = &(*slot)->nextHook) {
        if (*slot == this) {
            *slot = nextHook;
            break;
        }
    }
}

bool RadioPathHooks::prepareTx(RadioInterface &iface, meshtastic_MeshPacket &p, bool *)
{
    for (RadioPathHook *h = RadioPathHook::hookList; h; h = h->nextHook)
        if (!h->prepareTx(iface, p))
            return false;
    return true;
}

void RadioPathHooks::finishTx(RadioInterface &iface, meshtastic_MeshPacket &p, TxOutcome outcome, bool release)
{
    for (RadioPathHook *h = RadioPathHook::hookList; h; h = h->nextHook)
        h->finishTx(iface, p, outcome);
    // Release once after every hook has seen the packet, never from inside hook iteration.
    if (release && outcome != TxOutcome::Deferred)
        packetPool.release(&p);
}

void RadioPathHooks::dropQueued(RadioInterface &, meshtastic_MeshPacket &p)
{
    packetPool.release(&p);
}

float RadioPathHooks::txDutyCycleLimit(const RadioInterface &iface, const meshtastic_MeshPacket &p)
{
    float limit = 100.0f;
    for (RadioPathHook *h = RadioPathHook::hookList; h; h = h->nextHook) {
        const float hLimit = h->txDutyCycleLimit(iface, p);
        if (hLimit < limit)
            limit = hLimit;
    }
    return limit;
}

bool RadioPathHooks::selectTx(meshtastic_MeshPacket &p, const TxIntent &intent)
{
    bool handled = false;
    for (RadioPathHook *h = RadioPathHook::hookList; h; h = h->nextHook)
        if (h->selectTx(p, intent))
            handled = true;
    return handled;
}

uint8_t RadioPathHooks::channelForPacket(const meshtastic_MeshPacket &p)
{
    for (RadioPathHook *h = RadioPathHook::hookList; h; h = h->nextHook)
        return h->channelForPacket(p);
    return p.channel;
}

PathRef RadioPathHooks::pathOfPacket(const meshtastic_MeshPacket &p)
{
    for (RadioPathHook *h = RadioPathHook::hookList; h; h = h->nextHook) {
        const PathRef ref = h->pathOfPacket(p);
        if (ref.valid())
            return ref;
    }
    return PathRef{};
}

bool RadioPathHooks::retainPath(PathRef ref)
{
    for (RadioPathHook *h = RadioPathHook::hookList; h; h = h->nextHook)
        if (h->retainPath(ref))
            return true;
    return false;
}

void RadioPathHooks::releasePath(PathRef ref)
{
    for (RadioPathHook *h = RadioPathHook::hookList; h; h = h->nextHook)
        h->releasePath(ref);
}

uint32_t RadioPathHooks::rxAirtimeMs(const RxContext &rx, uint32_t totalPacketLen, uint8_t rxCR, bool hasCRC,
                                     bool headerInfoValid)
{
    for (RadioPathHook *h = RadioPathHook::hookList; h; h = h->nextHook) {
        const uint32_t msec = h->rxAirtimeMs(rx, totalPacketLen, rxCR, hasCRC, headerInfoValid);
        if (msec)
            return msec;
    }
    return 0;
}

RxContext RadioPathHooks::captureRx(const RadioInterface &iface, const RxStatus &status)
{
    for (RadioPathHook *h = RadioPathHook::hookList; h; h = h->nextHook) {
        const RxContext rx = h->captureRx(iface, status);
        if (rxContextIsValid(rx) || (rx.flags & RX_CONTEXT_PHYSICAL))
            return rx;
    }
    return RxContext{};
}

#else
#include "Channels.h"
#include "NodeDB.h"
#include "RadioPathHook.h"
#include "modules/MeshBeaconModule.h"

bool RadioPathHooks::prepareTx(RadioInterface &iface, meshtastic_MeshPacket &p, bool *retuned)
{
    // Never let a beacon with an unusable target fall through onto the home config
    if (MeshBeaconModule::beaconTxConfigInvalid(&p)) {
        LOG_DEBUG("Beacon: invalid TX radio config, drop packet 0x%08x", p.id);
        return false;
    }
    // perhapsEncode() hashed a blank-named channel under the running preset's name; the target preset's hash goes here.
    const MeshBeaconModule_TargetRadioSettings *s = MeshBeaconModule::getTargetRadioSettings(&p);
    if (s && s->channelHash >= 0)
        p.channel = (uint8_t)s->channelHash;
    const bool moved = MeshBeaconModule::reconfigureForBeaconTX(&iface, &p);
    if (retuned)
        *retuned = moved;
    return true;
}

void RadioPathHooks::dropQueued(RadioInterface &iface, meshtastic_MeshPacket &p)
{
    finishTx(iface, p, TxOutcome::Dropped);
}

void RadioPathHooks::finishTx(RadioInterface &iface, meshtastic_MeshPacket &p, TxOutcome outcome, bool release)
{
    if (outcome == TxOutcome::Deferred)
        return; // packet requeued; keep the switched beacon target until it transmits or drops
    // Clear first: the restore is refused while the switching packet still holds its entry
    MeshBeaconModule::clearTargetRadioSettings(&p);
    MeshBeaconModule::reconfigureForBeaconTX(&iface, nullptr);
    if (release)
        packetPool.release(&p);
}

float RadioPathHooks::txDutyCycleLimit(const RadioInterface &, const meshtastic_MeshPacket &)
{
    return getEffectiveDutyCycle();
}

bool RadioPathHooks::selectTx(meshtastic_MeshPacket &, const TxIntent &)
{
    return false;
}

uint8_t RadioPathHooks::channelForPacket(const meshtastic_MeshPacket &p)
{
    uint8_t chIndex = p.channel;
    if (nodeDB && isFromUs(&p) && !chIndex && !p.pki_encrypted && !isBroadcast(p.to)) {
        const meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(p.to);
        if (node)
            chIndex = node->channel;
    }
    return chIndex;
}

PathRef RadioPathHooks::pathOfPacket(const meshtastic_MeshPacket &)
{
    return PathRef{};
}

bool RadioPathHooks::retainPath(PathRef)
{
    return false;
}

void RadioPathHooks::releasePath(PathRef) {}

RxContext RadioPathHooks::captureRx(const RadioInterface &, const RxStatus &)
{
    return RxContext{};
}

uint32_t RadioPathHooks::rxAirtimeMs(const RxContext &, uint32_t, uint8_t, bool, bool)
{
    return 0;
}

#endif
