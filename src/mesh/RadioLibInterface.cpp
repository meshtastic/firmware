#include "RadioLibInterface.h"
#include "MeshTypes.h"
#include "NodeDB.h"
#include "PowerMon.h"
#include "RadioPathHook.h"
#include "RadioPathService.h"
#include "Router.h"
#include "SPILock.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "configuration.h"
#if HAS_LORA_FEM
#include "LoRaFEMInterface.h"
#endif
#include "error.h"
#include "main.h"
#include "mesh-pb-constants.h"
#include <cmath>
#include <pb_decode.h>
#include <pb_encode.h>

#if ARCH_PORTDUINO
#include "PortduinoGlue.h"
#include "meshUtils.h"
#endif

// The chip's RSSI includes any FEM LNA gain ahead of it; refer it to the antenna so it does not step when the LNA switches
static int32_t rssiAtAntenna(int32_t chipRssi)
{
#if HAS_LORA_FEM
    return chipRssi - loraFEMInterface.getRxLnaGainDb();
#else
    return chipRssi;
#endif
}

void LockingArduinoHal::spiBeginTransaction()
{
    spiLock->lock();

    ArduinoHal::spiBeginTransaction();
}

void LockingArduinoHal::spiEndTransaction()
{
    ArduinoHal::spiEndTransaction();

    spiLock->unlock();
}

#if RADIO_SPI_BULK
void LockingArduinoHal::spiTransfer(uint8_t *out, size_t len, uint8_t *in)
{
#if defined(ARDUINO_ARCH_ESP32)
    spi->transferBytes(out, in, len);
#else
    spi->transfer(out, in, len); // on nRF52 one EasyDMA transfer, not one per byte
#endif
}
#endif

/// An untimed wait for one radio's BUSY. Per pin and task: the other radio's readout task runs commands in the middle of it.
struct BusyWait {
    uint32_t pin = RADIOLIB_NC;
    bool high = false; // found high since `since`, by `task`
    uint32_t since = 0;
    void *task = nullptr;
};
static BusyWait busyWaits[2];

#ifdef PIO_UNIT_TESTING
void *LockingArduinoHal::testTask;
#endif
static void *currentTask()
{
#if defined(PIO_UNIT_TESTING)
    return LockingArduinoHal::testTask;
#elif defined(HAS_FREE_RTOS)
    return xTaskGetCurrentTaskHandle();
#else
    return nullptr;
#endif
}

void LockingArduinoHal::watchBusyPin(uint32_t pin)
{
    if (pin == RADIOLIB_NC)
        return;
    for (BusyWait &wait : busyWaits) {
        if (wait.pin == RADIOLIB_NC || wait.pin == pin) {
            wait.pin = pin;
            return;
        }
    }
}

uint32_t LockingArduinoHal::limitBusyWait(uint32_t pin, uint32_t level)
{
    for (BusyWait &wait : busyWaits) {
        if (wait.pin != pin)
            continue;
        if (!level) {
            wait.high = false;
        } else if (!wait.high || wait.task != currentTask()) {
            wait.since = Time::getMillis();
            wait.task = currentTask();
            wait.high = true;
        } else if (Throttle::hasElapsed(wait.since, BUSY_WAIT_LIMIT_MS)) {
            LOG_ERROR("Radio BUSY (pin %u) stuck high", (unsigned)pin);
            wait.high = false;
            return 0;
        }
        break;
    }
    return level;
}

void LockingArduinoHal::noteTimedWait()
{
    for (BusyWait &wait : busyWaits)
        if (wait.high && wait.task == currentTask())
            wait.high = false;
}

RadioLibInterface::RadioLibInterface(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
                                     RADIOLIB_PIN_TYPE busy, PhysicalLayer *_iface)
    : NotifiedWorkerThread("RadioIf"), csPin(cs), module(hal, cs, irq, rst, busy), iface(_iface)
{
#if MESHTASTIC_MAX_RADIOS > 1
    (buildingRadio1 ? secondInstance : instance) = this;
#else
    instance = this;
#endif
    LockingArduinoHal::watchBusyPin(busy);

#if RADIO_SPI_BULK && !ARCH_PORTDUINO
    LOG_INFO("RADIO_SPI_BULK: one SPI transfer per radio command");
#endif

#ifdef MESHTASTIC_RX_READOUT_TASK
    // Before any sequence can start, not with the task in startReceive(): the first RadioSequence to wrap that call
    // would otherwise have taken nothing (the mutex was still null), leaving it with held == false while the task it
    // creates is already live and able to read out between the rest of that sequence's RadioLib calls.
    radioSeqMutex = xSemaphoreCreateRecursiveMutex();
    if (!radioSeqMutex)
        LOG_ERROR("No radio sequence mutex, RX readout task will not start");
#endif

    // Initialize unused sample slots to a sane default; sample count controls averaging.
    for (uint8_t i = 0; i < NOISE_FLOOR_SAMPLES; i++) {
        noiseFloorSamples[i] = NOISE_FLOOR_DEFAULT;
    }

#if defined(ARCH_STM32WL) && defined(USE_SX1262)
    module.setCb_digitalWrite(stm32wl_emulate_digitalWrite);
    module.setCb_digitalRead(stm32wl_emulate_digitalRead);
#endif
}

uint32_t RadioLibInterface::tcxoStartupDelayUs()
{
#if ARCH_PORTDUINO
    // 0 is an absent key; the build default applies
    if (portduino_config.dio3_tcxo_delay_us > 0)
        return (uint32_t)portduino_config.dio3_tcxo_delay_us;
    if (portduino_config.dio3_tcxo_delay_us < 0)
        LOG_WARN("Ignore Lora.DIO3_TCXO_DELAY_US %d, use %u us", portduino_config.dio3_tcxo_delay_us,
                 (unsigned)TCXO_STARTUP_DELAY_US);
#endif
    return TCXO_STARTUP_DELAY_US;
}

#ifdef ARCH_ESP32
// ESP32 doesn't use that flag
#define YIELD_FROM_ISR(x) portYIELD_FROM_ISR()
#else
#define YIELD_FROM_ISR(x) portYIELD_FROM_ISR(x)
#endif

void INTERRUPT_ATTR RadioLibInterface::isrLevel0Common(RadioLibInterface *radio, PendingISR cause)
{
    radio->disableInterrupt();

    BaseType_t xHigherPriorityTaskWoken;
    radio->notifyFromISR(&xHigherPriorityTaskWoken, cause, true);

    /* Force a context switch if xHigherPriorityTaskWoken is now set to pdTRUE.
    The macro used to do this is dependent on the port and may be called
    portEND_SWITCHING_ISR. */
    YIELD_FROM_ISR(xHigherPriorityTaskWoken);
}

void INTERRUPT_ATTR RadioLibInterface::isrRxLevel0()
{
    // With a readout task, it takes the frame out of the radio, and the interrupt stays enabled for the next one
    if (instance->rxDoneFromIsr())
        return;
    isrLevel0Common(instance, ISR_RX);
}

void INTERRUPT_ATTR RadioLibInterface::isrTxLevel0()
{
    // Before the notify: the handler that would otherwise re-arm RX can wait behind a main-loop hold.
    instance->rearmReceiveFromIsr();
    isrLevel0Common(instance, ISR_TX);
}

#if MESHTASTIC_MAX_RADIOS > 1
void INTERRUPT_ATTR RadioLibInterface::isrRxLevel1()
{
    if (secondInstance->rxDoneFromIsr())
        return;
    isrLevel0Common(secondInstance, ISR_RX);
}

void INTERRUPT_ATTR RadioLibInterface::isrTxLevel1()
{
    secondInstance->rearmReceiveFromIsr();
    isrLevel0Common(secondInstance, ISR_TX);
}

RadioLibInterface *RadioLibInterface::secondInstance;
bool RadioLibInterface::buildingRadio1;

void RadioLibInterface::setRadioIndex(uint8_t index)
{
    assert(!isrEverArmed && index < MESHTASTIC_MAX_RADIOS);
    RadioInterface::setRadioIndex(index);
    if (instance == this)
        instance = nullptr;
    if (secondInstance == this)
        secondInstance = nullptr;
    (index == 0 ? instance : secondInstance) = this;
}
#endif

RadioLibInterface::InterruptCallback RadioLibInterface::isrRxCallback() const
{
#if MESHTASTIC_MAX_RADIOS > 1
    if (radioIndex == 1)
        return isrRxLevel1;
#endif
    return isrRxLevel0;
}

RadioLibInterface::InterruptCallback RadioLibInterface::isrTxCallback() const
{
#if MESHTASTIC_MAX_RADIOS > 1
    if (radioIndex == 1)
        return isrTxLevel1;
#endif
    return isrTxLevel0;
}

/** Our ISR code currently needs this to find our active instance
 */
RadioLibInterface *RadioLibInterface::instance;

bool RadioLibInterface::usesPin(uint32_t pin) const
{
    const uint32_t pins[] = {csPin, module.getIrq(), module.getRst(), module.getGpio(), rfSwitchRxPin, rfSwitchTxPin};
    for (uint32_t p : pins) {
        if (p != RADIOLIB_NC && p == pin)
            return true;
    }
    return false;
}

#if MESHTASTIC_MAX_RADIOS > 1
void RadioLibInterface::setTransmitPeer(RadioLibInterface *peer, bool sharedPa)
{
    transmitPeer = peer;
    peerSharesPa = sharedPa;
}

bool RadioLibInterface::mustIdlePeer() const
{
    // By band, not by frequency: a transmitter a few MHz away can overload, or damage, a receiver next to it
    return peerSharesPa || getRegion(resolvedPath.region)->wideLora == getRegion(transmitPeer->resolvedPath.region)->wideLora;
}

bool RadioLibInterface::receptionPending()
{
    RadioSequence seq(this);
    // After a CAD handoff the chip is already receiving what the scan detected, before any flag says so
    return isReceiving && (cadHandoffRxStart || iface->checkIrq(RADIOLIB_IRQ_RX_DONE) == 1 || isActivelyReceiving());
}

/** Two looks further apart than this saw separate receptions, not one that never ends. */
static constexpr uint32_t PEER_BUSY_STALE_MS = 60000;

bool RadioLibInterface::beginCoordinatedTransmit()
{
    if (!transmitPeer || transmitPeer->disabled || !mustIdlePeer()) {
        peerBusySince = 0;
        return true;
    }
    RadioSequence peerSeq(transmitPeer); // one step: its readout task must not take a frame between the check and the standby
    if (transmitPeer->isSending())
        return false;
    if (transmitPeer->receptionPending()) {
        // A chip that has died can answer "receiving" for ever, and must not silence this radio with it
        const uint32_t now = Time::stampMillis();
        if (!peerBusySince || Throttle::hasElapsed(peerBusyLookMs, PEER_BUSY_STALE_MS) ||
            peerBusyRxGoodMs != transmitPeer->lastRxGoodMs)
            peerBusySince = now; // a new reception
        peerBusyLookMs = now;
        peerBusyRxGoodMs = transmitPeer->lastRxGoodMs;
        if (!Throttle::hasElapsed(peerBusySince, 4 * transmitPeer->maxRxFrameMsec()))
            return false;
        LOG_WARN("Radio %u has been receiving for %us, transmit anyway", (unsigned)transmitPeer->radioIndex,
                 (unsigned)((now - peerBusySince) / 1000));
    }
    peerBusySince = 0;
    holdsAir = true;
    transmitPeer->suspendForPeerTransmit();
    return true;
}

void RadioLibInterface::endCoordinatedTransmit()
{
    holdsAir = false;
    if (transmitPeer)
        transmitPeer->resumeAfterPeerTransmit(); // also one that moved into our band and waits, which we never stopped
}

void RadioLibInterface::endStuckTransmit()
{
    if (!transmitPeer || !sendingPacket || Throttle::isWithinTimespanMs(lastTxStart, 2 * txCapturedAirtimeMsec + 5000))
        return;
    LOG_ERROR("Radio %u never finished sending", (unsigned)radioIndex);
    RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_TRANSMIT_FAILED);
    (void)iface->standby(); // before the peer starts to listen again
    if (radioIndex != 0 && ++stuckTransmits >= MAX_RADIO1_RECOVERY_FAILURES) {
        RadioInterface::disable();
        return;
    }
    completeSending();
    rxOffline = true;
    periodicRadioMaintenance(); // re-inits it, and ends in a reboot, or in giving up on a radio 1, if it stays deaf
    setTransmitDelay();         // for the packets behind it, as no TX_DONE will do it
}

void RadioLibInterface::suspendForPeerTransmit()
{
    RadioSequence seq(this);
    // Not the driver's setStandby(): that runs pending notifications, and one could start a transmission here
    disableInterrupt();
    const int16_t err = iface->standby();
    if (err != RADIOLIB_ERR_NONE) // it has stopped answering, so waiting for it would only stop this radio too
        LOG_WARN("Radio %u standby for its peer's TX failed, error=%d", (unsigned)radioIndex, err);
    isReceiving = false;
    peerBusySince = 0; // the reception we may have been waiting for is over
    receiveHeld = true;
    activeReceiveStart = 0;
    preambleHoldStart = 0;
    preambleHoldHeaderSeen = false;
    discardUnreadRxFrame();
    RadioLibInterface::setStandby();
}

void RadioLibInterface::resumeAfterPeerTransmit()
{
    if (!receiveHeld)
        return;
    receiveHeld = false;
    if (disabled || rxPaused || isSending())
        return; // resumePathWork() restarts a paused radio
    RadioSequence seq(this);
    startReceive();
}
#endif

/** At most one busyRx deferral line per this interval; the line carries the count it stands for. */
#define BUSY_RX_LOG_INTERVAL_MS 30000

/** Could we send right now (i.e. either not actively receiving or transmitting)? */
bool RadioLibInterface::canSendImmediately()
{
    if (peerHoldsAir())
        return false; // our receiver is off until it ends, so a scan would hear nothing either
#if MESHTASTIC_MAX_RADIOS > 1
    if (setupLost) {
        preambleHoldStart = 0;
        return false;
    }
#endif

    // We wait _if_ we are partially though receiving a packet (rather than just merely waiting for one).
    // To do otherwise would be doubly bad because not only would we drop the packet that was on the way in,
    // we almost certainly guarantee no one outside will like the packet we are sending.
    bool busyTx = sendingPacket != NULL;
    // isActivelyReceiving() reads the chip over SPI. Unlocked, it can split the readout task's command and wedge BUSY for
    // RadioLib's whole BUSY timeout. The lock is recursive, so a caller already holding it re-enters.
    bool busyRx = false;
    if (isReceiving) {
        RadioSequence seq(this);
        busyRx = isActivelyReceiving();
    }

    if (busyTx || busyRx) {
        if (busyTx) {
            LOG_WARN("Can not send yet, busyTx");
        }
        // If we've been trying to send the same packet more than one minute and we haven't gotten a
        // TX IRQ from the radio, the radio is probably broken.
        if (busyTx && !Throttle::isWithinTimespanMs(lastTxStart, 60000)) {
            LOG_ERROR("Hardware Failure! busyTx >60s");
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_TRANSMIT_FAILED);
            // reboot in 5 seconds when this condition occurs.
            rebootAtMsec = Time::skipZero(lastTxStart + 65000);
        }
        if (busyRx) {
            // Normal on a busy channel, and checked on every attempt: log the count at most once per interval
            busyRxDeferred++;
            const uint32_t nowMs = Time::getMillis();
            if (lastBusyRxLogMs == 0 || Throttle::hasElapsed(lastBusyRxLogMs, BUSY_RX_LOG_INTERVAL_MS)) {
                LOG_WARN("Can not send yet, busyRx (%u deferred in %u ms)", (unsigned)busyRxDeferred,
                         (unsigned)(lastBusyRxLogMs ? nowMs - lastBusyRxLogMs : nowMs));
                busyRxDeferred = 0;
                lastBusyRxLogMs = Time::skipZero(nowMs);
            }
        }
        return false;
    } else
        return true;
}

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
uint32_t RadioLibInterface::receivePathPacketMsec(const RadioPath &path, uint32_t totalPacketLen, uint8_t codingRate,
                                                  bool crcEnabled) const
{
    DataRate_t dr = {};
    dr.lora.spreadingFactor = path.spreadFactor;
    dr.lora.bandwidth = path.bandwidthKHz;
    dr.lora.codingRate = codingRate;
    PacketConfig_t pc = {};
    pc.lora.preambleLength = path.preambleLength;
    pc.lora.implicitHeader = (path.flags & RADIO_PATH_FLAG_EXPLICIT_HEADER) == 0;
    pc.lora.crcEnabled = crcEnabled;
    pc.lora.ldrOptimize = (path.flags & RADIO_PATH_FLAG_LDRO) != 0;
    const RadioLibTime_t usec = iface->calculateTimeOnAir(modemType, dr, pc, totalPacketLen);
    if (!isRadioLibTimeError(usec))
        return (usec + 999) / 1000;
    RadioPath fallback = path;
    fallback.codingRate = codingRate;
    if (crcEnabled)
        fallback.flags |= RADIO_PATH_FLAG_CRC;
    else
        fallback.flags &= (uint16_t)~RADIO_PATH_FLAG_CRC;
    return radioPathTimeOnAirMsec(fallback, totalPacketLen);
}
#endif

uint32_t RadioLibInterface::receiveMaxPacketTimeMsec(uint32_t totalPacketLen)
{
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    return getPacketTime(totalPacketLen);
#else
    RadioPath paths[MAX_RADIO_PATHS];
    const uint8_t count = armedReceivePaths(paths, MAX_RADIO_PATHS);
    if (count <= 1)
        return getPacketTime(totalPacketLen);
    uint32_t maxMsec = 0;
    for (uint8_t i = 0; i < count; i++) {
        const uint32_t msec = receivePathPacketMsec(paths[i], totalPacketLen, paths[i].codingRate, true);
        if (msec > maxMsec)
            maxMsec = msec;
    }
    return maxMsec ? maxMsec : getPacketTime(totalPacketLen);
#endif
}

uint32_t RadioLibInterface::maxRxFrameMsec()
{
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    RadioPath paths[MAX_RADIO_PATHS];
    const uint8_t count = armedReceivePaths(paths, MAX_RADIO_PATHS);
    if (count > 1) {
        uint32_t maxMsec = 0;
        for (uint8_t i = 0; i < count; i++) {
            const uint32_t msec = receivePathPacketMsec(paths[i], MAX_LORA_PAYLOAD_LEN, 8, true);
            if (msec > maxMsec)
                maxMsec = msec;
        }
        if (maxMsec)
            return maxMsec;
    }
#endif
    // A sender's header can carry any CR up to 4/8, and a hold starts before that header can be read.
    DataRate_t dr = getDataRate();
    const uint8_t ourCR = dr.lora.codingRate;
    dr.lora.codingRate = 8;
    PacketConfig_t pc = getPacketConfig();
    pc.lora.crcEnabled = true;
    const RadioLibTime_t usec = iface->calculateTimeOnAir(modemType, dr, pc, MAX_LORA_PAYLOAD_LEN);
    if (!isRadioLibTimeError(usec))
        return (usec + 999) / 1000;
    // The fallback times the frame at our own CR, which is short of the 4/8 bound the hold is for, so scale it up.
    // The preamble does not scale with CR, so the result runs long - the safe direction for a hold.
    const uint32_t ourMsec = getPacketTime(MAX_LORA_PAYLOAD_LEN);
    const uint8_t scaleCR = (ourCR >= 5 && ourCR <= 8) ? ourCR : 8;
    return (uint32_t)(((uint64_t)ourMsec * 8 + scaleCR - 1) / scaleCR);
}

bool RadioLibInterface::preambleHoldActive()
{
    // Whatever sent the cleared preamble is off the air one max frame later.
    if (preambleHoldStart && !Throttle::isWithinTimespanMs(preambleHoldStart, maxRxFrameMsec()))
        preambleHoldStart = 0;
    return preambleHoldStart != 0;
}

void RadioLibInterface::holdOnPreamble()
{
    // During a hold a refire stays latched, so the first look after it sees an external source and holds again.
    if (preambleHoldActive())
        return;
    iface->clearIrq(1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED);
    preambleHoldStart = Time::skipZero(Time::getMillis());
    preambleHoldHeaderSeen = false; // nothing says this preamble belongs to a frame we can decode yet
    LOG_TRACE("Preamble seen, cleared, holding TX");
}

bool RadioLibInterface::preambleHoldPeekable()
{
    // A frame we could decode has shown its header by now, so what is left is noise or LoRa we cannot read. Neither is
    // worth the rest of a max-frame hold: let the pre-TX CAD listen and decide (#11933).
    uint32_t graceMsec = preambleHeaderGraceMsec(sf, bw, preambleLength);
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    RadioPath paths[MAX_RADIO_PATHS];
    const uint8_t count = armedReceivePaths(paths, MAX_RADIO_PATHS);
    if (count > 1) {
        graceMsec = 0;
        for (uint8_t i = 0; i < count; i++) {
            const uint32_t grace = preambleHeaderGraceMsec(paths[i].spreadFactor, paths[i].bandwidthKHz, paths[i].preambleLength);
            if (grace > graceMsec)
                graceMsec = grace;
        }
        if (!graceMsec)
            graceMsec = preambleHeaderGraceMsec(sf, bw, preambleLength);
    }
#endif
    return preambleHoldActive() && !preambleHoldHeaderSeen && Throttle::hasElapsed(preambleHoldStart, graceMsec);
}

bool RadioLibInterface::receiveDetected(uint16_t irq, unsigned long syncWordHeaderValidFlag, unsigned long preambleDetectedFlag)
{
    if (irq & syncWordHeaderValidFlag)
        preambleHoldHeaderSeen = true; // a real frame, so the hold is no longer a bare preamble the CAD may settle

    if (preambleHoldActive())
        return true;

    if (irq & syncWordHeaderValidFlag) {
        if (!activeReceiveStart) {
            activeReceiveStart = Time::skipZero(Time::getMillis());
        } else if (!Throttle::isWithinTimespanMs(activeReceiveStart, maxRxFrameMsec())) {
            // We should have gotten an RX_DONE IRQ by now if it was really a packet, so ignore HEADER_VALID flag
            activeReceiveStart = 0;
            LOG_TRACE("Ignore false header detection");
            return false;
        }
        return true;
    }

    if (irq & preambleDetectedFlag) {
        // Looks come once per CSMA backoff, too rarely to judge a preamble by symbol-time deadline (#11933).
        // Clear it so the next look sees only a fresh one, and hold TX meanwhile; a clear never aborts RX.
        holdOnPreamble();
        return true;
    }
    return false;
}

/// Send a packet (possibly by enquing in a private fifo).  This routine will
/// later free() the packet to pool.  This routine is not allowed to stall because it is called from
/// bluetooth comms code.  If the txmit queue is empty it might return an error
ErrorCode RadioLibInterface::send(meshtastic_MeshPacket *p)
{
    if (rxPaused) {
        LOG_WARN("Drop TX during owner path transaction");
        packetPool.release(p);
        return ERRNO_DISABLED;
    }

#ifndef DISABLE_WELCOME_UNSET

    if (config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_UNSET) {
        if (disabled || !config.lora.tx_enabled) {
            LOG_WARN("send - !config.lora.tx_enabled");
            packetPool.release(p);
            return ERRNO_DISABLED;
        }

    } else {
        LOG_WARN("send - lora tx disabled: Region unset");
        packetPool.release(p);
        return ERRNO_DISABLED;
    }

#else

    if (disabled || !config.lora.tx_enabled) {
        LOG_WARN("send - !config.lora.tx_enabled");
        packetPool.release(p);
        return ERRNO_DISABLED;
    }

#endif

    if (p->to == NODENUM_BROADCAST_NO_LORA) {
        LOG_DEBUG_RADIO("Drop no-LoRa pkt");
        return ERRNO_SHOULD_RELEASE;
    }

    // Sometimes when testing it is useful to be able to never turn on the xmitter
#ifndef LORA_DISABLE_SENDING
    printPacket("enqueue for send", p);

    LOG_TRACE("txGood=%d,txRelay=%d,rxGood=%d,rxBad=%d", txGood, txRelay, rxGood, rxBad);
    const meshtastic_MeshPacket *prevFront = txQueue.getFront();
    bool dropped = false;
    ErrorCode res = txQueue.enqueue(p, &dropped) ? ERRNO_OK : ERRNO_UNKNOWN;

    if (dropped) {
        txDrop++;
    }

    if (res != ERRNO_OK) { // we weren't able to queue it, so we must drop it to prevent leaks
        packetPool.release(p);
        return res;
    }

    // set (random) transmit delay to let others reconfigure their radio,
    // to avoid collisions and implement timing-based flooding.
    // Only allow shortening a pending TX timer when the front packet changed so
    // queuing behind an existing front packet does not re-roll its contention delay.
    setTransmitDelay(!txQueue.frontIs(prevFront));

    return res;
#else
    packetPool.release(p);
    return ERRNO_DISABLED;
#endif
}

meshtastic_QueueStatus RadioLibInterface::getQueueStatus()
{
    meshtastic_QueueStatus qs;

    qs.res = qs.mesh_packet_id = 0;
    qs.free = txQueue.getFree();
    qs.maxlen = txQueue.getMaxLen();

    return qs;
}

bool RadioLibInterface::canSleep(bool deepSleep)
{
    // A packet being actively transmitted has already left the TX queue (sendingPacket), so
    // check it separately. It only vetoes deep sleep: light sleep keeps the radio powered and
    // the TX finishes on its own, but deep sleep powers the radio down and would truncate the
    // packet on air.
    bool res = txQueue.empty() && !(deepSleep && isSending());
    if (!res) { // only print debug messages if we are vetoing sleep
        LOG_DEBUG_RADIO("Radio wait to sleep, txEmpty=%d, txInFlight=%d", txQueue.empty(), isSending());
    }
    return res;
}

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
void RadioLibInterface::resumePathWork()
{
    RadioSequence seq(this);
    if (rxPaused) {
        rxPaused = false;
        if (!disabled)
            startReceive();
    }
}
#endif

/** Allow other firmware components to ask whether we are currently sending a packet
Initially implemented to protect T-Echo's capacitive touch button from spurious presses during tx
*/
bool RadioLibInterface::isSending()
{
    return sendingPacket != NULL;
}

void RadioLibInterface::undoStart()
{
    RadioSequence seq(this); // so the task is waiting, not part way through a readout
    disableInterrupt();
#ifdef MESHTASTIC_RX_READOUT_TASK
    if (rxReadoutTask)
        vTaskDelete(rxReadoutTask);
    rxReadoutTask = nullptr;
    rxReadoutTaskTried = false;
#endif
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    abandonWork(); // a captured frame holds its path, and the path table can't change until it lets go
#endif
}

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
void RadioLibInterface::abandonWork()
{
    RadioSequence seq(this);
    rxPaused = true; // until resumePathWork(), which a failed radio never gets
    disableInterrupt();
    meshtastic_MeshPacket *p;
    while ((p = txQueue.dequeue()) != nullptr)
        packetPool.release(p);
#ifdef MESHTASTIC_RX_READOUT_TASK
    rxRearmFromTaskPending = false;
    // Only entries the consumer has not taken own a path reference; taken slots were cleared on dequeue.
    uint8_t tail = rxRingTail;
    const uint8_t head = rxRingHead;
    while (tail != head) {
        if (rxContextIsValid(rxRing[tail].info.rx))
            RadioPathHooks::releasePath(rxRing[tail].info.rx.path);
        rxRing[tail].info = CapturedRxInfo{};
        tail = (uint8_t)((tail + 1) % rxRingSize);
    }
    rxRingHead = rxRingTail = 0;
#endif
}

void RadioLibInterface::dropPathWork()
{
    RadioSequence seq(this);
    // Quiesce ingress before publication: ignore pending IRQ/readout work until explicit resumePathWork().
    rxPaused = true;
#ifdef MESHTASTIC_RX_READOUT_TASK
    rxRearmFromTaskPending = false;
#endif
    disableInterrupt();
    if (sendingPacket != nullptr) {
        (void)iface->standby(); // off the air before completeSending() lets the other radio listen again
        completeSending();      // releases the active packet and restores any target path through the hook
        rxPaused = true;
        disableInterrupt();
    }
    restorePendingPath();
    setStandby();
    isReceiving = false;
    abandonWork();
}
#endif

/** Attempt to cancel a previously sent packet.  Returns true if a packet was found we could cancel */
bool RadioLibInterface::cancelSending(NodeNum from, PacketId id)
{
    return releaseCancelled(txQueue.remove(from, id), id);
}

bool RadioLibInterface::cancelSendingTo(NodeNum from, PacketId id, NodeNum to)
{
    return releaseCancelled(txQueue.remove(from, id, true, true, 0, to), id);
}

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
bool RadioLibInterface::cancelSendingOnPath(NodeNum from, PacketId id, const PathRef &path)
{
    return releaseCancelled(txQueue.remove(from, id, true, true, 0, 0, &path), id);
}

bool RadioLibInterface::cancelSendingToOnPath(NodeNum from, PacketId id, NodeNum to, const PathRef &path)
{
    return releaseCancelled(txQueue.remove(from, id, true, true, 0, to, &path), id);
}
#endif

bool RadioLibInterface::releaseCancelled(meshtastic_MeshPacket *p, PacketId id)
{
    if (p) {
        RadioPathHooks::dropQueued(*this, *p); // free the packet we just removed
    }

    bool result = (p != NULL);
    LOG_DEBUG_RADIO("cancelSending id=0x%08x, removed=%d", id, result);
    return result;
}

/** Attempt to find a packet in the TxQueue. Returns true if the packet was found. */
bool RadioLibInterface::findInTxQueue(NodeNum from, PacketId id)
{
    return txQueue.find(from, id);
}

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
bool RadioLibInterface::findInTxQueueOnPath(NodeNum from, PacketId id, const PathRef &path)
{
    return txQueue.find(from, id, &path);
}
#endif

void RadioLibInterface::updateNoiseFloor()
{
    // Only sample from idle receive mode. TX/RX-critical paths must return to radio work quickly.
    if (!isReceiving || sendingPacket != NULL) {
        return;
    }
    // Ahead of the lock and the chip reads below, which then cost nothing on the iterations this skips
    if (Throttle::isWithinTimespanMs(lastNoiseFloorUpdate, NOISE_FLOOR_UPDATE_INTERVAL_MS)) {
        return;
    }

    int16_t rssi;
#if HAS_LORA_FEM
    bool lnaWindowDone = false, lnaWasOn = false;
    int16_t rssiOther = NOISE_FLOOR_INVALID;
#endif
    {
        // Three chip reads from the main loop, which holds no sequence of its own: unlocked, the readout task can land
        // between them and wedge BUSY for RadioLib's whole timeout, same as canSendImmediately() above.
        RadioSequence seq(this);
        if (isActivelyReceiving() || isIRQPending()) {
            return;
        }
        lastNoiseFloorUpdate = Time::getMillis();
        rssi = getCurrentRSSI();
#if HAS_LORA_FEM
        // Pair the reading with one on the other RX path; the lock keeps a transmit from starting while the LNA is switched
        if (loraFEMInterface.isLnaAuto()) {
            lnaWasOn = loraFEMInterface.isLnaEnabled();
            loraFEMInterface.setRxLnaPath(!lnaWasOn);
            delayMicroseconds(loraFEMInterface.getLnaSettleUs());
            rssiOther = getCurrentRSSI();
            if (isValidNoiseRssi(rssi) && isValidNoiseRssi(rssiOther)) {
                lnaWindowDone = loraFEMInterface.addLnaAutoSample(lnaWasOn ? rssi : rssiOther, lnaWasOn ? rssiOther : rssi);
            }
            loraFEMInterface.setRxLnaPath(loraFEMInterface.isLnaEnabled());
        }
#endif
    }
    if (!isValidNoiseRssi(rssi)) {
        LOG_DEBUG_RADIO("Skipping invalid RSSI reading: %d", rssi);
        return;
    }
#if HAS_LORA_FEM
    if (loraFEMInterface.isLnaAuto()) {
        LOG_DEBUG_RADIO("FEM LNA auto pair: %d dBm on, %d dBm bypassed", lnaWasOn ? rssi : rssiOther,
                        lnaWasOn ? rssiOther : rssi);
    }
    if (lnaWindowDone) {
        loraFEMInterface.saveLnaAutoDecision();
        const bool lnaOn = loraFEMInterface.isLnaEnabled();
        const float benefitDb = loraFEMInterface.getLnaAutoBenefitTenthsDb() / 10.0f;
        if (lnaOn == lnaWasOn) {
            LOG_DEBUG("FEM LNA auto: LNA buys %.1f dB, stays %s", benefitDb, lnaOn ? "in" : "bypassed");
        } else {
            LOG_INFO("FEM LNA auto: LNA buys %.1f dB, now %s", benefitDb, lnaOn ? "in" : "bypassed");
            // The window holds readings from the old path; restart it rather than average across the switch
            resetNoiseFloor();
            return;
        }
    }
#endif

    const int32_t sample = rssiAtAntenna(rssi);
    noiseFloorSamples[currentSampleIndex] = sample;
    currentSampleIndex++;

    if (currentSampleIndex >= NOISE_FLOOR_SAMPLES) {
        currentSampleIndex = 0;
        isNoiseFloorBufferFull = true;
    }

    currentNoiseFloor = getAverageNoiseFloorInternal();

    LOG_TRACE("Noise floor: %d dBm (samples: %d, latest: %d dBm)", currentNoiseFloor, getNoiseFloorSampleCountInternal(), sample);
}

uint8_t RadioLibInterface::getNoiseFloorSampleCountInternal() const
{
    return isNoiseFloorBufferFull ? NOISE_FLOOR_SAMPLES : currentSampleIndex;
}

int32_t RadioLibInterface::getAverageNoiseFloorInternal() const
{
    uint8_t sampleCount = getNoiseFloorSampleCountInternal();

    if (sampleCount == 0) {
        return NOISE_FLOOR_DEFAULT;
    }

    int32_t sum = 0;
    for (uint8_t i = 0; i < sampleCount; i++) {
        sum += noiseFloorSamples[i];
    }

    return sum / sampleCount;
}

int32_t RadioLibInterface::getAverageNoiseFloor()
{
    return getAverageNoiseFloorInternal();
}

int32_t RadioLibInterface::getNoiseFloor()
{
    return currentNoiseFloor;
}

bool RadioLibInterface::hasNoiseFloorSamples()
{
    return getNoiseFloorSampleCountInternal() > 0;
}

uint8_t RadioLibInterface::getNoiseFloorSampleCount()
{
    return getNoiseFloorSampleCountInternal();
}

void RadioLibInterface::resetNoiseFloor()
{
    currentSampleIndex = 0;
    isNoiseFloorBufferFull = false;
    currentNoiseFloor = NOISE_FLOOR_DEFAULT;
    LOG_DEBUG_RADIO("Noise floor reset - rolling window will restart");
}

bool RadioLibInterface::randomBytes(uint8_t *buffer, size_t length)
{
    if (!buffer || length == 0 || !iface) {
        return false;
    }

    // Older RadioLib versions only expose random(min, max), so fill the buffer byte-by-byte.
    for (size_t i = 0; i < length; ++i) {
        int32_t value = iface->random(0, 255);
        if (value < 0) {
            return false;
        }
        buffer[i] = static_cast<uint8_t>(value & 0xFF);
    }

    return true;
}

/** radio helper thread callback.
We never immediately transmit after any operation (either Rx or Tx). Instead we should wait a random multiple of
'slotTimes' (see definition in RadioInterface.h) taken from a contention window (CW) to lower the chance of collision.
The CW size is determined by setTransmitDelay() and depends either on the current channel utilization or SNR in case
of a flooding message. After this, we perform channel activity detection (CAD) and reset the transmit delay if it is
currently active.
*/
// In software-IRQ-poll mode (LORA_DIO1_SOFTWARE_POLL) a 1ms poll tick is almost always pending, so
// TX timers must be allowed to overwrite the pending notification or TX scheduling starves. On all
// other targets keep the historical non-overwriting behavior.
#ifdef LORA_DIO1_SOFTWARE_POLL
static constexpr bool txTimerOverwrite = true;
#else
static constexpr bool txTimerOverwrite = false;
#endif

// cppcheck-suppress constParameterPointer ; a function pointer can't meaningfully point to const
bool RadioLibInterface::isIsrTxCallback(void (*callback)())
{
#if MESHTASTIC_MAX_RADIOS > 1
    if (callback == isrTxLevel1)
        return true;
#endif
    return callback == isrTxLevel0;
}

void RadioLibInterface::scheduleIrqPollTick()
{
    // Never overwrite a pending notification (especially TRANSMIT_DELAY_COMPLETED),
    // otherwise poll ticks would starve TX scheduling.
    //
    // There is a single notification slot, so while a TX is queued and the radio is busy receiving,
    // the self-rescheduling TRANSMIT_DELAY_COMPLETED timer (which does overwrite, see txTimerOverwrite)
    // can keep the slot and prevent a poll tick from being scheduled. In that window a completing
    // RX/TX is not seen by the poll; RadioInterface's pollMissedIrqs() (~1s) is the backup that
    // recovers it, so the effect is bounded added latency under heavy contention, not a lost event.
    notifyLater(1, ISR_POLL_TICK, false);
}

void RadioLibInterface::deliverPendingIrqFromPoll(PendingISR cause)
{
    disableInterrupt(); // stop polling; this is the poll-path equivalent of isrLevel0Common()
    notify(cause, true);
}

void RadioLibInterface::onNotify(uint32_t notification)
{
    // Owner commit keeps ingress and TX paused until resumePathWork(); pending IRQs must not rearm or transmit.
    if (rxPaused)
        return;
    // Frames the readout task captured whose ISR_RX a later notification overwrote. Deliver them, and re-arm as ISR_RX
    // would unless this thread has moved the radio on.
    if (notification != ISR_RX && deliverCapturedFrames() && isReceiving)
        notify(ISR_RX, false);

    switch (notification) {
    case ISR_TX: {
        // The chip is deaf in standby until startReceive(), so the airtime log and printPacket() wait until after it.
        meshtastic_MeshPacket *sent;
        {
            // The detach, target restore and re-arm are one sequence: a readout between them would clear the flags
            // the arm sets up, and the next packet must not key up before the listen path is restored.
            RadioSequence seq(this);
            if (rxPaused)
                break;
            sent = handleTransmitInterrupt(); // already back on the listen path
            if (!disabled && (setupLost || !adoptReceiveArmedFromIsr()))
                startReceive();
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
            finishSentPacket(sent); // still in the sequence: until it is freed, sent pins the path table
#endif
        }
        setTransmitDelay();
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
        finishSentPacket(sent); // outside the lock: it only logs airtime and prints
#endif
        break;
    }
    case ISR_RX: {
        // Set false where the radio is to be left as it is. Never an early break: the task's notify(ISR_RX) may have
        // overwritten a pending TRANSMIT_DELAY_COMPLETED - one notification slot - so skipping the setTransmitDelay()
        // below would strand a queued packet until the next send() or radio interrupt happened to re-arm its timer.
        bool rearmWanted = true;
        if (rxReadoutActive()) {
            if (rxPaused)
                rearmWanted = false;
            // The readout task has already taken the frames out of the radio, so this makes no RadioLib calls and
            // deliberately runs outside the radio-sequence lock: it enqueues packets, and holding the lock across
            // that would delay the next readout for no reason.
            // A CAD handoff's frame among these ends its wait (handleReceiveInterrupt() clears cadHandoffRxStart).
            if (!rxPaused)
                deliverCapturedFrames();
            if (!isReceiving || rxPaused) {
                rearmWanted = false; // this thread has since moved the radio on (a scan or a TX): leave it there
            } else if (cadHandoffRxStart) {
                // No frame for the handoff. Its RX is still running, unless it ended without one, which the task leaves
                // to this thread: expired empty or a damaged header, with the chip possibly in standby.
                RadioSequence seq(this);
                if (!cadHandoffRxEnded())
                    rearmWanted = false; // the handoff's own RX is still running: nothing to re-arm
                else
                    handleReceiveInterrupt(); // logs it and clears the flags; the re-arm below puts the chip back in RX
            }
        } else {
            RadioSequence seq(this);
            handleReceiveInterrupt();
        }
        if (rearmWanted) {
            // Re-arm for the next packet, as one sequence. Where the radio can tell that its RX is still running,
            // rearmReceive() picks that RX back up instead of standing by first, so a second packet that is already
            // arriving is not aborted; the others restart RX.
            RadioSequence seq(this);
            if (!rxPaused)
                rearmReceive();
        }
        setTransmitDelay();
        break;
    }
    case ISR_POLL_TICK:
        handleSoftwareLoraIrqPoll();
        break;
    case TRANSMIT_DELAY_COMPLETED: {
        RadioSequence seq(this);
        if (rxPaused)
            break;
        if (txStageDueMs) {
            // Brought forward by scheduleTransmitDelayCompleted(): stage, then wait until the backoff really ends
            const uint32_t dueMs = txStageDueMs;
            txStageDueMs = 0;
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
            stageTxEarly(txQueue.getFront());
#else
            meshtastic_MeshPacket frontSnapshot;
            if (txQueue.frontSnapshot(frontSnapshot))
                stageTxEarly(&frontSnapshot);
#endif
            const uint32_t now = Time::getMillis();
            if (!Throttle::deadlinePassedAt(now, dueMs)) {
                notifyLater(dueMs - now, TRANSMIT_DELAY_COMPLETED, txTimerOverwrite);
                break;
            }
        }

        // If we are not currently in receive mode, then restart the random delay (this can happen if the main thread
        // has placed the unit into standby)  FIXME, how will this work if the chipset is in sleep mode?
        if (!txQueue.empty()) {
            const bool clear = canSendImmediately();
            // An old bare preamble is noise or LoRa we cannot decode; the CAD below judges the channel instead.
            const bool peek = !clear && sendingPacket == NULL && preambleHoldPeekable();
            // Snapshotted: the scan below can age the hold out, and the log would then read the cleared stamp.
            const uint32_t peekHoldStart = peek ? preambleHoldStart : 0;
            if (!clear && !peek) {
                setTransmitDelay(); // currently Rx/Tx-ing: reset random delay
            } else {
                const uint32_t now = Time::getMillis();
                // Inspection, deadline check and reservation are one queue-locked step, and the reservation happens
                // while holding the radio sequence so owner drain cannot miss a reserved packet.
                uint32_t waitMs = 0;
                meshtastic_MeshPacket *txp = txQueue.reserveFrontReady(now, waitMs);
                if (!txp) {
                    if (waitMs)
                        notifyLater(waitMs, TRANSMIT_DELAY_COMPLETED, txTimerOverwrite);
                    else
                        setTransmitDelay();
                } else {
                    restorePendingPath(); // a handoff that is still open has lost to this packet
                    bool retuned = false;
                    if (!RadioPathHooks::prepareTx(*this, *txp, &retuned)) {
                        RadioPathHooks::finishTx(*this, *txp, TxOutcome::Dropped);
                        setTransmitDelay();
                    } else if (retuned) {
                        txQueue.requeueReserved(txp);
                        setTransmitDelay(); // the radio config moved, so re-run the delay and scan on it
                    } else {
                        // Listen-before-talk: a CAD preamble scan immediately before we key up.
                        LOG_DEBUG_RADIO("CAD arm");
                        scanForTx = txp;
                        const bool channelActive = isChannelActive();
                        scanForTx = nullptr;
                        if (channelActive) { // currently traffic on the channel?
                            LOG_DEBUG_RADIO("CAD busy");
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
                            // The chip is already receiving what it detected. Going back now would lose that frame.
                            pathRestorePending = cadHandedToRx && radioPathService.txAttemptSwitched(*this);
                            if (!pathRestorePending)
#endif
                                RadioPathHooks::finishTx(*this, *txp, TxOutcome::Deferred);
                            txQueue.requeueReserved(txp);
                            rearmReceive();
                            setTransmitDelay();
                        } else {
                            LOG_DEBUG_RADIO("CAD free");
                            if (peek)
                                LOG_DEBUG_RADIO("Preamble hold released, CAD clear after %ums",
                                                Time::getMillis() - peekHoldStart);
                            // Send any outgoing packets we have ready as fast as possible to keep the time between channel scan
                            // and actual transmission as short as possible
                            startSend(txp);
                            LOG_TRACE("%d packets in TX queue", txQueue.getMaxLen() - txQueue.getFree());
                        }
                    }
                }
            }
        } else {
            // Do nothing, because the queue is empty
        }
        break;
    }
    default:
        assert(0); // We expected to receive a valid notification from the ISR
    }
}

void RadioLibInterface::setTransmitDelay(bool allowShorten)
{
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    meshtastic_MeshPacket *front = txQueue.getFront();
    if (!front)
        return; // noop if there's nothing in the queue
    meshtastic_MeshPacket &p = *front;
    const uint32_t slotMsec = slotTimeMsec;
#else
    meshtastic_MeshPacket p;
    PathRef frontPath;
    if (!txQueue.frontSnapshot(p, &frontPath)) {
        return; // noop if there's nothing in the queue
    }
    // The copy has no PacketContext; use the original front packet's bound path for its slot.
    const uint32_t slotMsec = slotTimeForPathRef(frontPath);
#endif

    // We want all sending/receiving to be done by our daemon thread.
    // We use a delay here because this packet might have been sent in response to a packet we just received.
    // So we want to make sure the other side has had a chance to reconfigure its radio.

    if (p.tx_after) {
        uint32_t now = Time::getMillis();
        if (Throttle::deadlinePassedAt(now, p.tx_after)) {
            // The initial late rebroadcast window has elapsed; use SNR-weighted rebroadcast backoff
            // while keeping tx_after non-zero so normal packets retain queue and eviction priority.
            p.tx_after = Time::timerEndsAtMillis(getTxDelayMsecWeighted(&p, slotMsec));
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
            if (!txQueue.updateFrontTxAfter(p, p.tx_after))
                return; // cancelled/replaced while planning the timer; the new front schedules itself
#endif
        }
        scheduleTransmitDelayCompleted(p.tx_after - now, allowShorten);
    } else if (p.rx_snr == 0 && p.rx_rssi == 0) {
        /* We assume if rx_snr = 0 and rx_rssi = 0, the packet was generated locally.
         *   This assumption is valid because of the offset generated by the radio to account for the noise
         *   floor.
         */
        startTransmitTimer(true, allowShorten, slotMsec);
    } else {
        // If there is a SNR, start a timer scaled based on that SNR.
        LOG_TRACE("rx_snr found. hop_limit:%d rx_snr:%f", p.hop_limit, p.rx_snr);
        startTransmitTimerRebroadcast(&p, allowShorten, slotMsec);
    }
}

void RadioLibInterface::startTransmitTimer(bool withDelay, bool allowShorten, uint32_t slotMsec)
{
    // If we have work to do and the timer wasn't already scheduled, schedule it now
    if (!txQueue.empty()) {
        uint32_t delay = !withDelay ? 1 : getTxDelayMsec(slotMsec);
        scheduleTransmitDelayCompleted(delay, allowShorten); // This will implicitly enable
    }
}

void RadioLibInterface::startTransmitTimerRebroadcast(meshtastic_MeshPacket *p, bool allowShorten, uint32_t slotMsec)
{
    // If we have work to do and the timer wasn't already scheduled, schedule it now
    if (!txQueue.empty()) {
        uint32_t delay = getTxDelayMsecWeighted(p, slotMsec);
        scheduleTransmitDelayCompleted(delay, allowShorten); // This will implicitly enable
    }
}

void RadioLibInterface::scheduleTransmitDelayCompleted(uint32_t delay, bool allowShorten)
{
    // Where the driver wants it, fire at once so the radio thread writes the payload while RX runs, then wait out the
    // rest of the backoff
    txStageDueMs = 0;
    if (delay >= TX_STAGE_EARLY_MIN_MS && wantsEarlyTxStage()) {
        txStageDueMs = Time::timerEndsAtMillis(delay);
        delay = 1;
    }
    if (allowShorten) {
        notifyLaterOrShorten(delay, TRANSMIT_DELAY_COMPLETED, txTimerOverwrite);
    } else {
        notifyLater(delay, TRANSMIT_DELAY_COMPLETED, txTimerOverwrite);
    }
}

/**
 * If the packet is not already in the late rebroadcast window, move it there
 */
void RadioLibInterface::clampToLateRebroadcastWindow(NodeNum from, PacketId id)
{
    // Look for non-late packets only, so we don't do this twice!
    meshtastic_MeshPacket *p = txQueue.remove(from, id, true, false);
    if (p) {
        if (shouldRebroadcastEarlyLikeRouter(p)) {
            // Keep the early slot, a late relay would defeat its purpose
            if (!txQueue.enqueue(p))
                packetPool.release(p);
            return;
        }
        p->tx_after = Time::timerEndsAtMillis(getTxDelayMsecWeightedWorst(p->rx_snr, p));
        bool dropped = false;
        if (txQueue.enqueue(p, &dropped)) {
            LOG_TRACE("Queue moved to late rebroadcast %ums", (uint32_t)(p->tx_after - millis()));
        } else {
            packetPool.release(p);
        }
        if (dropped) {
            txDrop++;
        }
    }
}

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
void RadioLibInterface::clampToLateRebroadcastWindowOnPath(NodeNum from, PacketId id, const PathRef &path)
{
    meshtastic_MeshPacket *p = txQueue.remove(from, id, true, false, 0, 0, &path);
    if (!p)
        return;
    if (shouldRebroadcastEarlyLikeRouter(p)) {
        if (!txQueue.enqueue(p))
            packetPool.release(p);
        return;
    }
    p->tx_after = Time::timerEndsAtMillis(getTxDelayMsecWeightedWorst(p->rx_snr, p));
    bool dropped = false;
    if (txQueue.enqueue(p, &dropped)) {
        LOG_TRACE("Queue moved to late rebroadcast %ums", (uint32_t)(p->tx_after - millis()));
    } else {
        packetPool.release(p);
    }
    if (dropped)
        txDrop++;
}
#endif

static bool releasePendingTXPacket(RadioInterface &iface, meshtastic_MeshPacket *p)
{
    if (!p)
        return false;
    LOG_DEBUG_RADIO("Drop pending-TX packet 0x%08x, hop limit %d", p->id, p->hop_limit);
    RadioPathHooks::dropQueued(iface, *p);
    return true;
}

/**
 * If there is a packet pending TX in the queue with a worse hop limit, remove it pending replacement with a better version
 * @return Whether a pending packet was removed
 */
bool RadioLibInterface::removePendingTXPacket(NodeNum from, PacketId id, uint32_t hop_limit_lt)
{
    return releasePendingTXPacket(*this, txQueue.remove(from, id, true, true, hop_limit_lt));
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
bool RadioLibInterface::removePendingTXPacketOnPath(NodeNum from, PacketId id, uint32_t hop_limit_lt, const PathRef &path)
{
    return releasePendingTXPacket(*this, txQueue.remove(from, id, true, true, hop_limit_lt, 0, &path));
}
#endif

meshtastic_MeshPacket *RadioLibInterface::handleTransmitInterrupt()
{
    // Null if we forced the device into standby, which already completed the send.
    meshtastic_MeshPacket *sent = detachSentPacket(TxOutcome::Sent);
#if MESHTASTIC_MAX_RADIOS > 1
    stuckTransmits = 0;
#endif
    powerMon->clearState(meshtastic_PowerMon_State_Lora_TXOn); // But our transmitter is definitely off now
    return sent;
}

void RadioLibInterface::completeSending()
{
    finishSentPacket(detachSentPacket(TxOutcome::Aborted)); // the transmit interrupt has not come
}

meshtastic_MeshPacket *RadioLibInterface::detachSentPacket(TxOutcome outcome)
{
    // Cleared first: printPacket() in finishSentPacket() can take a long time.
    auto p = sendingPacket;
    sendingPacket = NULL;
#ifdef LED_LORA
    digitalWrite(LED_LORA, LED_STATE_OFF);
#endif
    // Behind `if (p)`: completeSending() also runs on every setStandby(), which this restore can call
    if (p) {
        endCoordinatedTransmit(); // first: the peer is deaf until then, and the restore below takes a while
        RadioPathHooks::finishTx(*this, *p, outcome, false);
    }
    return p;
}

void RadioLibInterface::finishSentPacket(meshtastic_MeshPacket *p)
{
    if (!p)
        return;
    // Packet has been sent, count the PHY actually used for this attempt.
    uint32_t xmitMsec = txCapturedAirtimeMsec ? txCapturedAirtimeMsec : getPacketTime(p);
    txCapturedAirtimeMsec = 0;
    airTime->logAirtime(TX_LOG, xmitMsec);

    txGood++;
    if (!isFromUs(p))
        txRelay++;
    printPacket("Completed sending", p);

    // We are done sending that packet, release it
    packetPool.release(p);
}

/// Whether readData() came back with the chip's terminal flags still latched. Every driver decides a CRC or damaged-header
/// verdict BEFORE its clear and returns it after (SX126x asserts crcState one line past clearIrqStatus(); SX127x has no
/// early return at all), so those two codes mean the flags are already gone and clearing again could take the RX_DONE of a
/// frame that arrived meanwhile. Every other error - an Rx timeout, a failed SPI stream check or buffer read, a wrong
/// modem - returns before the clear, leaving the flags to be dropped by hand.
static bool readDataLeftIrqFlags(int16_t state)
{
    return state != RADIOLIB_ERR_NONE && state != RADIOLIB_ERR_CRC_MISMATCH && state != RADIOLIB_ERR_LORA_HEADER_DAMAGED;
}

/// Whether the chip refused the read or was not there. A data line that floats high reads as RX_DONE for ever, with a full-length
/// frame behind it each time.
static bool chipDidNotAnswer(int16_t state)
{
    return state == RADIOLIB_ERR_CHIP_NOT_FOUND || state == RADIOLIB_ERR_SPI_CMD_TIMEOUT ||
           state == RADIOLIB_ERR_SPI_CMD_INVALID || state == RADIOLIB_ERR_SPI_CMD_FAILED;
}

// Release a captured path reference unless ownership was moved into a packet.
struct RxPinGuard {
    PathRef ref;
    bool owned = false;
    ~RxPinGuard()
    {
        if (owned && ref.valid())
            RadioPathHooks::releasePath(ref);
    }
    void adopt(const PathRef &path)
    {
        ref = path;
        owned = path.valid();
    }
};

void RadioLibInterface::handleReceiveInterrupt(const CapturedRxInfo *captured)
{
    RxContext rx;
    RxPinGuard rxPin;
    if (captured) {
        rx = captured->rx;
        if (rxContextIsValid(rx))
            rxPin.adopt(rx.path);
        else if (rxContextIsValid(rx) == false)
            rx.flags &= (uint8_t)~RX_CONTEXT_VALID; // preserve the physical-capture marker for unknown attribution
    }
    if (rxPaused) // rxPin releases a consumed capture's retained path even when ingress is paused
        return;
    const bool wasCadHandoff = cadHandoffRxStart != 0;
    const bool restartWasPending = rxRestartPending; // by an earlier frame: this one may ask for a restart itself, below
    cadHandoffRxStart = 0;                           // this RX ends the wait either way; the outcome is logged below
    preambleHoldStart = 0;                           // likewise the reception a held preamble announced
    preambleHoldHeaderSeen = false;

    size_t length;
    if (captured) {
        length = captured->len; // the readout task already took the frame into radioBuffer
    } else {
        // when this is called, we should be in receive mode - if we are not, just jump out instead of bombing. Possible
        // Race Condition?
        if (!isReceiving) {
            LOG_ERROR("handleReceiveInterrupt called while not in rx mode");
            clearReadIrqs(); // nothing will read this frame out, and a latched RX_DONE holds DIO1 high
            return;
        }

        isReceiving = false;

        const bool haveFrame = iface->checkIrq(RADIOLIB_IRQ_RX_DONE) == 1;

        // A CAD handoff's RX window expired with nothing on air. There is no packet to read, so don't count
        // it as a bad one - the caller's rearmReceive() puts the radio back to listening.
        if (!haveFrame && iface->checkIrq(RADIOLIB_IRQ_TIMEOUT) == 1) {
            LOG_DEBUG_RADIO("CAD>RX empty");
            // Inside a handoff a damaged header's flags can be set alongside the timeout, both routed to DIO1:
            // clear them together, or the line stays asserted and the next frame's RX_DONE raises no edge. Plain
            // RX keeps leaving HEADER_ERR for checkStaleRxFlags() to judge.
            uint32_t endedIrqs = 1UL << RADIOLIB_IRQ_TIMEOUT;
            if (wasCadHandoff)
                endedIrqs |= cadHandoffRxErrorIrqs;
            iface->clearIrq(endedIrqs);
            return;
        }

        // The other frameless end of a handoff: a damaged header, raising CRC_ERR or HEADER_ERR with no RX_DONE
        // behind it. getPacketLength() would not be a frame's length here, so take the same exit as the empty
        // window, clearing what ended the RX instead of reading a packet that never arrived.
        if (wasCadHandoff && !haveFrame) {
            LOG_DEBUG_RADIO("CAD>RX damaged");
            iface->clearIrq(cadHandoffRxErrorIrqs);
            return;
        }

        // read the number of actually received bytes
        length = iface->getPacketLength();
        if (rxDoneWithHeaderError())
            rxRestartPending = true;
    }

    if (wasCadHandoff)
        LOG_DEBUG_RADIO("CAD>RX pkt");

    // Some drivers report this as a 16 bit value, so a bad readback can overrun radioBuffer in readData()
    if (length > sizeof(radioBuffer)) {
        LOG_ERROR("Ignore rx packet, bad length %u", (unsigned int)length);
        rxBad++;
        if (!captured) // for a captured frame the readout task's readData() already cleared them
            clearReadIrqs();
        return;
    }

    auto measureRxAirtime = [&]() -> uint32_t {
        if (rxContextIsValid(rx)) {
            uint8_t rxCodingRate = 0;
            bool hasCRC = true;
            bool headerInfoValid = false;
            if (captured) {
                headerInfoValid = captured->headerInfoValid;
                rxCodingRate = captured->rxCR;
                hasCRC = captured->hasCRC;
            } else {
                headerInfoValid = readRxHeaderInfo(rxCodingRate, hasCRC);
            }
            const uint32_t pathMsec = RadioPathHooks::rxAirtimeMs(rx, (uint32_t)length, rxCodingRate, hasCRC, headerInfoValid);
            if (pathMsec)
                return pathMsec;
        }
        rxCapturedHeader = captured; // null on the thread path, where the chip still holds this frame's status
        uint32_t msec = getPacketTime(length, true);
        rxCapturedHeader = nullptr;
        return msec;
    };
    uint32_t rxMsec = measureRxAirtime();

    // The chip checks a payload CRC only when the header says there is one, and every Meshtastic sender sets it
    bool headerOmitsCrc;
    if (captured) {
        headerOmitsCrc = captured->headerInfoValid && !captured->hasCRC;
    } else {
        uint8_t headerCR;
        bool headerHasCRC = true;
        RadioSequence seq(this);
        headerOmitsCrc = readRxHeaderInfo(headerCR, headerHasCRC) && !headerHasCRC;
    }

    // Asked before readData(), which empties the FIFO; the readout task asked it for a captured frame
    bool fifoShort = false;
    if (!captured) {
        RadioSequence seq(this);
        fifoShort = !rxFifoHoldsFrame(length);
    }

#ifndef DISABLE_WELCOME_UNSET
    if (config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET) {
        LOG_WARN("lora rx disabled: Region unset");
        airTime->logAirtime(RX_ALL_LOG, rxMsec);
        if (!captured) // for a captured frame the readout task's readData() already cleared them
            clearReadIrqs();
        return;
    }
#endif

    if (!captured && !radioPathService.singlePath()) {
        RxStatus status;
        status.detectorValid = readRxDetector(status.detector);
        rx = RadioPathHooks::captureRx(*this, status);
        if (rxContextIsValid(rx)) {
            if (RadioPathHooks::retainPath(rx.path))
                rxPin.adopt(rx.path);
            else {
                rx.path = PathRef{};
                rx.flags &= (uint8_t)~RX_CONTEXT_VALID; // keep RX_CONTEXT_PHYSICAL for unknown attribution
            }
        }
    }

    // readState is readData()'s own verdict, which alone says whether it left the IRQ flags latched
    const int readState = captured ? captured->state : iface->readData((uint8_t *)&radioBuffer, length);
    int state = readState;
    if (chipDidNotAnswer(readState)) {
        LOG_ERROR("Radio %u did not answer a read, error=%d", (unsigned)radioIndex, readState);
        rxBad++;          // no airtime: nothing says there was a frame
        rxOffline = true; // so that rearmReceive() starts RX afresh, which finds out whether the chip is there
        return;
    }
    if (state == RADIOLIB_ERR_NONE && headerOmitsCrc)
        state = RADIOLIB_ERR_LORA_HEADER_DAMAGED; // RadioLib's own verdict for this on SX127x
    if (state == RADIOLIB_ERR_NONE && fifoShort)
        state = RADIOLIB_ERR_PACKET_TOO_SHORT; // the FIFO's filler, not a frame
#if ARCH_PORTDUINO
    if (portduino_config.logoutputlevel == level_trace) {
        printBytes("Raw incoming packet: ", (uint8_t *)&radioBuffer, length);
    }
#endif
    if (rxFrameOverlapsTxStage(length) && state == RADIOLIB_ERR_NONE) { // called first: it tracks every readout
        // The chip's CRC covered what came over the air, not the buffer our payload was written into
        LOG_WARN("Drop rx packet, %u bytes: a TX payload was staged over its buffer while it arrived", (unsigned)length);
        rxBad++;
        airTime->logAirtime(RX_ALL_LOG, rxMsec);
        return;
    }
    if (state != RADIOLIB_ERR_NONE) {
        // Log PacketHeader similar to RadioInterface::printPacket so we can try to match RX errors to other packets in the logs.
        LOG_ERROR("Ignore rx packet, error=%d (maybe id=0x%08x fr=0x%08x to=0x%08x flags=0x%02x rxSNR=%g rxRSSI=%i "
                  "nextHop=0x%x relay=0x%x)",
                  state, radioBuffer.header.id, radioBuffer.header.from, radioBuffer.header.to, radioBuffer.header.flags,
                  captured ? captured->snr : iface->getSNR(), captured ? (long)captured->rssi : lround(iface->getRSSI()),
                  radioBuffer.header.next_hop, radioBuffer.header.relay_node);
        rxBad++;

        airTime->logAirtime(RX_ALL_LOG, rxMsec);
        // Only where readData() returned before its own clear. A CRC mismatch is the common error on a noisy
        // channel and comes back with the flags already cleared, so clearing again would drop the RX_DONE of a
        // frame that completed while this error was being logged. The task clears its own failed reads, so a
        // captured frame is never ours to clear.
        if (!captured && readDataLeftIrqFlags(readState))
            clearReadIrqs();

    } else {
        // Skip the 4 headers that are at the beginning of the rxBuf
        int32_t payloadLen = length - sizeof(PacketHeader);

        // check for short packets
        if (payloadLen < 0) {
            LOG_WARN("Ignore received packet too short");
            rxBad++;
            airTime->logAirtime(RX_ALL_LOG, rxMsec);
        } else if (radioBuffer.header.to == 0) {
            // No sender addresses node 0. An LR11x0 whose RX buffer pointer slipped reads each frame 4 bytes early, which
            // puts 4 zero bytes in `to`; relayed, such a frame would put garbage on the mesh.
            LOG_WARN("Ignore received packet to node 0 (fr=0x%08x id=0x%08x)", radioBuffer.header.from, radioBuffer.header.id);
            rxBad++;
            airTime->logAirtime(RX_ALL_LOG, rxMsec);
            // One such frame is often just a frame whose start was wiped in the buffer, and restarting RX is enough for a slip
            // too. A second after that restart means it did not help; one in the same batch comes before it.
            if (rxBufferCanSlip()) {
                if (lastFrameToNodeZero && !restartWasPending)
                    rxBufferSuspect = true;
                rxRestartPending = true;
                lastFrameToNodeZero = true;
            }
        } else {
            lastFrameToNodeZero = false;
            // Which path it arrived on is only known now, except for a captured frame, measured on it above
            if (!captured && rxContextIsValid(rx))
                rxMsec = measureRxAirtime();
            if (rxContextIsValid(rx))
                rx.airtimeMs = rxMsec;
            rxGood++;
            lastRxGoodMs = millis();
            // altered packet with "from == 0" can do Remote Node Administration without permission
            if (radioBuffer.header.from == 0) {
                LOG_WARN("Ignore received packet without sender");
                return;
            }

            // Note: we deliver _all_ packets to our router (i.e. our interface is intentionally promiscuous).
            // This allows the router and other apps on our node to sniff packets (usually routing) between other
            // nodes.
            meshtastic_MeshPacket *mp = packetPool.allocZeroed();
            if (!mp) {
                airTime->logAirtime(RX_LOG, rxMsec);
                return;
            }

            // Keep the assigned fields in sync with src/mqtt/MQTT.cpp:onReceiveProto
            mp->from = radioBuffer.header.from;
            mp->to = radioBuffer.header.to;
            mp->id = radioBuffer.header.id;
            mp->channel = radioBuffer.header.channel;
            assert(HOP_MAX <= PACKET_FLAGS_HOP_LIMIT_MASK); // If hopmax changes, carefully check this code
            mp->hop_limit = radioBuffer.header.flags & PACKET_FLAGS_HOP_LIMIT_MASK;
            mp->hop_start = (radioBuffer.header.flags & PACKET_FLAGS_HOP_START_MASK) >> PACKET_FLAGS_HOP_START_SHIFT;
            mp->want_ack = !!(radioBuffer.header.flags & PACKET_FLAGS_WANT_ACK_MASK);
            mp->via_mqtt = !!(radioBuffer.header.flags & PACKET_FLAGS_VIA_MQTT_MASK);
            // If hop_start is not set, next_hop and relay_node are invalid (firmware <2.3)
            mp->next_hop = mp->hop_start == 0 ? NO_NEXT_HOP_PREFERENCE : radioBuffer.header.next_hop;
            mp->relay_node = mp->hop_start == 0 ? NO_RELAY_NODE : radioBuffer.header.relay_node;

            if (captured) {
                // What addReceiveMetadata() reads, read by the task before the next frame could replace it
                mp->rx_snr = captured->snr;
                mp->rx_rssi = captured->rssi;
                mp->has_rx_rssi = true;
            } else {
                addReceiveMetadata(mp);
            }

            mp->which_payload_variant =
                meshtastic_MeshPacket_encrypted_tag; // Mark that the payload is still encrypted at this point
            assert(((uint32_t)payloadLen) <= sizeof(mp->encrypted.bytes));
            memcpy(mp->encrypted.bytes, radioBuffer.payload, payloadLen);
            mp->encrypted.size = payloadLen;

            printPacket("Lora RX", mp);

#ifdef LED_LORA
            loraRxPacketObservable.notifyObservers(mp->from);
#endif

            airTime->logAirtime(RX_LOG, rxMsec);

            deliverToReceiver(mp, rx);
        }
    }
}

void RadioLibInterface::startReceive()
{
#ifdef MESHTASTIC_RX_READOUT_TASK
    if (!rxReadoutTaskTried)
        startRxReadoutTask();
#endif
#if MESHTASTIC_MAX_RADIOS > 1
    if (setupLost && !chipRecoveryActive) { // a start that did not go through readyToListen()
        isReceiving = false;
        rxOffline = true;
        return;
    }
#endif
    isReceiving = true;
    // Drivers only reach here once the chip actually accepted the RX start, so the radio is alive again.
    // This is the sole place the recovery ladder is cleared - nothing short of an armed RX counts as fixed.
    rxOffline = false;
    chipRecoveryFailures = 0;
    rxFlagsSeenMs = 0;
    rxFlagsSeenHeader = false;
    rxFlagsSeenValidHeader = false;
    powerMon->setState(meshtastic_PowerMon_State_Lora_RXOn);
}

void RadioLibInterface::pollMissedIrqs()
{
    // RadioLibInterface::enableInterrupt uses EDGE-TRIGGERED interrupts. Poll as a backup to catch missed edges.
    // The main loop's flag reads are a sequence too: an LR11x0/LR20x0 status read zeroes RadioLib's per-Module SPI widths
    // for its transfer, so a readout landing inside one would take the chip's status bytes for the frame length.
    RadioSequence seq(this);
    if (rxPaused && radioIndex != 0)
        return; // no path needs it
    if (isReceiving) {
        checkRxDoneIrqFlag();
        checkCadHandoffTimeout();
        checkStaleRxFlags();
    }
    if (sendingPacket && !checkTxDoneIrqFlag()) {
#if MESHTASTIC_MAX_RADIOS > 1
        endStuckTransmit();
#endif
    }
}

bool RadioLibInterface::resetAGC()
{
    // Base implementation: no-op. Override in chip-specific subclasses.
    return false;
}

void RadioLibInterface::noteCadHandoffToRx()
{
    LOG_DEBUG_RADIO("CAD>RX started");
    cadHandedToRx = true;
    // Same clock Throttle compares against, so a native test can drive both across the wrap. 0 is the
    // "none outstanding" sentinel and getMillis() does land on it once per wrap, so step past it.
    const uint32_t now = Time::getMillis();
    cadHandoffRxStart = now ? now : 1;
}

bool RadioLibInterface::irqPolledOverUsb() const
{
#ifdef ARCH_PORTDUINO
    return portduino_config.lora_spi_dev == "ch341";
#else
    return false;
#endif
}

bool RadioLibInterface::restorePendingPath()
{
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    if (pathRestorePending) {
        pathRestorePending = false;
        radioPathService.restoreListen(*this);
        return true;
    }
#endif
    return false;
}

void RadioLibInterface::rearmReceive()
{
    if (disabled)
        return; // a listen path that could not be restored put the radio to sleep
    if (rxOffline) {
        rxRestartPending = false;
        cadHandedToRx = false;
        if (!restorePendingPath())
            startReceive();
        return;
    }
    if (rxBufferSuspect) {
        rxBufferSuspect = false;
        lastFrameToNodeZero = false; // the next reset takes two frames again
        if (resyncRxBuffer()) {
            rxRestartPending = false;
            cadHandedToRx = false; // the chip was reset: no RX is running to pick back up
            // A reset that left setup undone is periodicRadioMaintenance()'s to retry, through the recovery ladder
            if (!rxOffline && !restorePendingPath())
                startReceive();
            return;
        }
    }
    if (rxRestartPending) {
        rxRestartPending = false;
        cadHandedToRx = false;
        if (!restorePendingPath())
            startReceive(); // through standby, which puts the RX buffer pointer back; resuming would keep the slip
        return;
    }
    // The handoff's frame is in, or it ended without one
    if (!cadHandedToRx && !cadHandoffRxStart && restorePendingPath())
        return;
    // The flag is spent here, so every later call takes the full path - including RX_DONE after a
    // handoff, whose bounded RX has already dropped the chip to standby.
    if (!cadHandedToRx) {
        if (!resumeRunningReceive())
            startReceive();
        return;
    }
    cadHandedToRx = false;
    // Same order the drivers' own startReceive() uses: mark receiving BEFORE arming, or an ISR that
    // fires in between reaches handleReceiveInterrupt() while isReceiving is still false and is dropped.
    RadioLibInterface::startReceive();
    enableInterrupt(isrRxCallback());
    // The line is not known-low here, and the ISR is rising-edge: catch an RX_DONE that beat the arm.
    checkRxDoneIrqFlag();
}

bool RadioLibInterface::cadHandoffRxEnded()
{
    const uint32_t endIrqs = (1UL << RADIOLIB_IRQ_TIMEOUT) | cadHandoffRxErrorIrqs;
    return cadHandoffRxStart && (iface->getIrqFlags() & iface->getIrqMapped(endIrqs));
}

void RadioLibInterface::checkCadHandoffTimeout()
{
    // Backstop to the chip's own cadTimeout, which is the primary bound. Doubled so the hardware always
    // expires first; this only catches an RX whose timer stopped on a header that never completed.
    const uint32_t maxPacketTimeMsec = receiveMaxPacketTimeMsec(meshtastic_Constants_DATA_PAYLOAD_LEN + sizeof(PacketHeader));
    if (cadHandoffRxStart && Throttle::hasElapsed(cadHandoffRxStart, 2 * maxPacketTimeMsec)) {
        LOG_WARN("CAD>RX timeout");
        cadHandoffRxStart = 0;
        // Reached from the main loop, which holds no sequence of its own: a readout landing inside this
        // re-arm would clear the flags it sets up, exactly as it would on the radio thread's paths.
        RadioSequence seq(this);
        if (!restorePendingPath())
            startReceive();
    }
}

void RadioLibInterface::checkStaleRxFlags()
{
    // A handoff RX has its own timeout, and a pending RX_DONE is about to clear every flag itself.
    if (cadHandoffRxStart)
        return;
    // The flag read, the verdict drawn from it and the re-arm or clear that follows are one sequence: a readout
    // in between retires the very flags being judged, so the verdict would be drawn on flags that are gone.
    RadioSequence seq(this);
    const uint32_t irq = iface->getIrqFlags();
    if (irq & iface->getIrqMapped(1UL << RADIOLIB_IRQ_RX_DONE))
        return;
    const bool validSeen = irq & iface->getIrqMapped(1UL << RADIOLIB_IRQ_HEADER_VALID);
    // HEADER_ERR counts on its own: on SX1280 it leaves RX wedged with no RX_DONE or TIMEOUT to follow.
    const bool errSeen = irq & iface->getIrqMapped(1UL << RADIOLIB_IRQ_HEADER_ERR);
    const bool headerSeen = validSeen || errSeen;
    const bool preambleSeen = irq & iface->getIrqMapped(1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED);
    if (!headerSeen && !preambleSeen) {
        rxFlagsSeenMs = 0;
        rxFlagsSeenHeader = false;
        rxFlagsSeenValidHeader = false;
        return;
    }
    // A header's window starts when the header shows, not when an earlier bare preamble did - and a valid
    // header's starts over a failed header's, whose flag stays latched beside it and is not this frame's.
    if (!rxFlagsSeenMs || (headerSeen && !rxFlagsSeenHeader) || (validSeen && !rxFlagsSeenValidHeader)) {
        rxFlagsSeenMs = Time::skipZero(Time::getMillis());
        rxFlagsSeenHeader = headerSeen;
        rxFlagsSeenValidHeader = validSeen;
        return;
    }

    const uint32_t maxPacketTimeMsec = receiveMaxPacketTimeMsec(meshtastic_Constants_DATA_PAYLOAD_LEN + sizeof(PacketHeader));
    switch (staleRxFlagAction(validSeen, errSeen, headerErrWedgesRx(), Time::getMillis() - rxFlagsSeenMs, maxPacketTimeMsec)) {
    case StaleRxFlagAction::Keep:
        break;
    case StaleRxFlagAction::Rearm:
        LOG_DEBUG("RX header stale, re-arm");
        startReceive(); // clears rxFlagsSeenMs
        break;
    case StaleRxFlagAction::ClearHeaderErr:
        // A clear never aborts a reception, unlike the standby inside startReceive().
        LOG_DEBUG("RX header err stale, cleared");
        if (validSeen) { // a valid header beside it keeps the window this error did not start
            iface->clearIrq(1UL << RADIOLIB_IRQ_HEADER_ERR);
            break;
        }
        // The failed frame's own preamble is latched beside its error. Retiring one and not the other
        // leaves the next send's receiveDetected() holding TX a max packet over a frame already dead -
        // a wait the re-arm this replaces never cost, because its standby cleared both flags at once.
        iface->clearIrq((1UL << RADIOLIB_IRQ_HEADER_ERR) | (1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED));
        rxFlagsSeenMs = 0;
        rxFlagsSeenHeader = false;
        rxFlagsSeenValidHeader = false;
        break;
    case StaleRxFlagAction::ClearPreamble:
        // Also a clear, so also safe over a frame that may be arriving behind it.
        LOG_DEBUG("RX preamble stale, cleared");
        iface->clearIrq(1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED);
        rxFlagsSeenMs = 0;
        rxFlagsSeenHeader = false;
        rxFlagsSeenValidHeader = false;
        break;
    }
}

void RadioLibInterface::periodicRadioMaintenance()
{
    if (peerHoldsAir())
        return; // in standby on purpose, for the length of one packet
    if ((disabled || rxPaused) && radioIndex != 0)
        return; // given up or not needed, and upkeep would start it again. Radio 0 goes on: this is what reboots a deaf node.
    // Every startReceive() call site is event-driven (RX/TX ISR, the CAD-busy branch, reconfigure), and a
    // radio left with RX off can no longer raise an RX interrupt - on a node with nothing to transmit
    // nothing would ever re-arm it. This periodic tick is that retry; maybeRecoverChipStateLoss() throttles.
#if MESHTASTIC_MAX_RADIOS > 1
    if (radioIndex != 0 && isReceiving && !cadHandoffRxStart)
        (void)chipLostItsModem();
#endif
    if (rxOffline) {
        LOG_WARN("Radio RX offline, retrying");
        RadioSequence seq(this); // a re-init and the arm that follows it are one sequence
        if (maybeRecoverChipStateLoss() && !recoveryArmedReceive())
            startReceive();
#if MESHTASTIC_MAX_RADIOS > 1
        if (rxOffline && radioIndex != 0)
            loseSetup(); // still not listening, so its path must not count as heard
#endif
        return; // a chip just re-inited (or still dead) has no use for an AGC reset this tick
    }
    // resetAGC() ends in startReceive(), whose standby would run a queued packet's TX delay, start it and cut it off.
    if (hasQueuedTx())
        return;

    // A radio that is still decoding packets has gain that isn't stuck
    const bool hearing = lastRxGoodMs && Throttle::isWithinTimespanMs(lastRxGoodMs, AGC_IDLE_RESET_MS);
    if (hearing && lastAgcResetMs && Throttle::isWithinTimespanMs(lastAgcResetMs, AGC_FORCED_RESET_MS))
        return;
    // resetAGC() is a sequence end to end - warm sleep, RC standby, CALIBRATE_ALL, the re-applied settings and
    // the startReceive() that resumes - and the chip is not readable for any of it. Its own mid-packet bail is a
    // point check, so it cannot exclude a readout that starts just after it: the lock is what does.
    bool agcReset = false;
    {
        RadioSequence seq(this);
        agcReset = resetAGC();
    }
    if (agcReset) {
        const uint32_t now = millis();
        lastAgcResetMs = now ? now : 1;
    }
#if MESHTASTIC_MAX_RADIOS > 1
    if (rxOffline && radioIndex != 0)
        loseSetup(); // it died in the reset, and its path must not count as heard until the next tick
#endif
}

bool RadioLibInterface::maybeRecoverChipStateLoss()
{
    if (chipRecoveryActive)
        return false;
    // One attempt per window: the transient resets this recovers from need a single re-init, and a
    // chip that stays dead must not stall the TX/RX paths with a begin() attempt on every call
    if (lastChipRecoveryMs && Throttle::isWithinTimespanMs(lastChipRecoveryMs, 30 * 1000UL)) {
        LOG_DEBUG("Radio recovery suppressed, %us since the last attempt", (Time::getMillis() - lastChipRecoveryMs) / 1000);
        return false;
    }

    // The ladder counts re-arms, not re-inits: only RadioLibInterface::startReceive() clears the count, and
    // only once the chip really accepted RX. Judging the previous attempt here - a throttle window later,
    // after its retry - is what stops a begin() that succeeded while leaving RX dead from crediting itself.
    if (radioIndex != 0 && chipRecoveryFailures >= MAX_RADIO1_RECOVERY_FAILURES) {
        LOG_ERROR("Radio %u still deaf after %u re-inits, giving up on it", (unsigned)radioIndex, chipRecoveryFailures);
        disabled = true; // the node still has radio 0
        return false;
    }
    if (chipRecoveryFailures >= MAX_CHIP_RECOVERY_FAILURES && rebootAtMsec == 0) {
        // Attempts are a throttle window apart, so this is minutes of a provably deaf chip. begin() alone
        // clearly isn't reviving it; reboot to re-run init(), which redoes the power-on sequence it skips.
        LOG_ERROR("Radio still deaf after %u re-inits, rebooting", chipRecoveryFailures);
        rebootAtMsec = Time::timerEndsAtMillis(DEFAULT_REBOOT_SECONDS * 1000);
    }
    chipRecoveryFailures++;

    lastChipRecoveryMs = Time::skipZero(Time::getMillis());
    RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
    LOG_ERROR("Radio chip state lost mid-operation, re-init");
    RadioSequence seq(this); // begin() and the chip setup behind it must not be split by a readout
#if MESHTASTIC_MAX_RADIOS > 1
    const PathRef home = setupLost ? radioPathService.homePath(radioIndex) : PathRef{};
    if (home.valid())
        radioPathService.noteReceivePlacedPaths(&home, 1, radioIndex); // first, as an LR2021 reports its whole set over this
#endif
    chipRecoveryActive = true;
    bool recovered = recoverChipStateLoss();
    chipRecoveryActive = false;
#if MESHTASTIC_MAX_RADIOS > 1
    if (setupLost && !recovered)
        loseSetup();
    setupLost = setupLost && !recovered;
#endif
    LOG_INFO("Radio re-init %s", recovered ? "succeeded" : "failed");
    return recovered;
}

void RadioLibInterface::clearReadIrqs()
{
    // Everything readData() would have cleared: a HEADER_VALID left latched times the next frame's stale-flag
    // window from this dead frame, so checkStaleRxFlags() re-arms over the next frame instead of behind it.
    iface->clearIrq((1UL << RADIOLIB_IRQ_RX_DONE) | (1UL << RADIOLIB_IRQ_CRC_ERR) | (1UL << RADIOLIB_IRQ_HEADER_VALID) |
                    (1UL << RADIOLIB_IRQ_HEADER_ERR) | (1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED));
    discardUnreadRxFrame();
}

bool RadioLibInterface::checkRxDoneIrqFlag()
{
    if (iface->checkIrq(RADIOLIB_IRQ_RX_DONE)) {
        if (wakeRxReadout()) { // the readout task takes it, and notifies ISR_RX itself
            LOG_WARN("caught missed RX_DONE, woke the readout task");
            return true;
        }
        LOG_WARN("caught missed RX_DONE");
        notify(ISR_RX, true);
        return true;
    }
    return false;
}

#ifdef MESHTASTIC_RX_READOUT_TASK
// ESP-IDF counts a task's stack in bytes, the other ports in words
#ifdef ARCH_ESP32
#define RX_READOUT_STACK 4096
#else
#define RX_READOUT_STACK 512
#endif

bool RadioLibInterface::lockRadioSequence()
{
    // Null before the task exists, and there is nothing to exclude until then
    if (!radioSeqMutex)
        return false;
    return xSemaphoreTakeRecursive(radioSeqMutex, portMAX_DELAY) == pdTRUE;
}

void RadioLibInterface::unlockRadioSequence()
{
    if (radioSeqMutex)
        xSemaphoreGiveRecursive(radioSeqMutex);
}

void RadioLibInterface::startRxReadoutTask()
{
    rxReadoutTaskTried = true;
    // Created in the constructor, so a sequence already in flight is holding it as the task appears
    if (!radioSeqMutex) {
        LOG_ERROR("RX readout task not started, no mutex");
        return;
    }
    // Above the main loop, so a long hold there cannot delay a readout
    UBaseType_t priority = uxTaskPriorityGet(nullptr) + 2;
    if (priority < tskIDLE_PRIORITY + 3)
        priority = tskIDLE_PRIORITY + 3;
    if (priority > configMAX_PRIORITIES - 1)
        priority = configMAX_PRIORITIES - 1;
    // On the main loop's core, so the task preempts the loop as it would on one core: none of the loop's RadioLib calls
    // can fall between the task's.
    TaskHandle_t task = nullptr;
    int core = -1;
#ifdef ARCH_ESP32
    core = xPortGetCoreID();
    if (xTaskCreatePinnedToCore(rxReadoutTaskMain, "RxReadout", RX_READOUT_STACK, this, priority, &task, core) != pdPASS)
        task = nullptr;
#else
    if (xTaskCreate(rxReadoutTaskMain, "RxReadout", RX_READOUT_STACK, this, priority, &task) != pdPASS)
        task = nullptr;
#if defined(ARCH_RP2040) && configUSE_CORE_AFFINITY == 1 && configNUMBER_OF_CORES > 1
    if (task) {
        core = rp2040.cpuid();
        vTaskCoreAffinitySet(task, 1u << core);
    }
#endif
#endif
    rxReadoutTask = task;
    LOG_INFO("RX readout task %s, priority %u (loop %u), core %d", task ? "started" : "not started", (unsigned)priority,
             (unsigned)uxTaskPriorityGet(nullptr), core);
}

/// RX_DONE: wake the readout task and return. The radio is read there, with interrupts enabled, not here.
bool INTERRUPT_ATTR RadioLibInterface::rxDoneFromIsr()
{
    if (!rxReadoutTask)
        return false;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(rxReadoutTask, &woken);
    YIELD_FROM_ISR(woken);
    return true;
}

bool RadioLibInterface::wakeRxReadout()
{
    if (!rxReadoutTask)
        return false;
    // No wait here. This is called from inside driver RX arms, which hold the radio-sequence lock, so waiting for a
    // task that needs that same lock would deadlock. The lock is also what makes waiting unnecessary: the task
    // cannot touch the radio until the caller's sequence ends, and it notifies ISR_RX itself once it has.
    xTaskNotifyGive(rxReadoutTask);
    return true;
}

bool INTERRUPT_ATTR RadioLibInterface::requestRearmFromIsr()
{
    if (!rxReadoutTask)
        return false;
    rxRearmFromTaskPending = true;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(rxReadoutTask, &woken);
    YIELD_FROM_ISR(woken);
    return true;
}

void RadioLibInterface::rxReadoutTaskMain(void *arg)
{
    auto *self = static_cast<RadioLibInterface *>(arg);
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (self->rxRearmFromTaskPending) {
            self->rxRearmFromTaskPending = false;
            if (!self->rxPaused && !self->setupLost)
                self->rearmReceiveFromTask();
        }
        self->readOutFromTask();
    }
}

/// Restart RX on the readout task rather than on the radio thread: the main loop can be seconds behind, and until RX restarts
/// every frame is misread. Only a plain running RX; a scan's handoff, or a radio that moved on, is left to rearmReceive().
void RadioLibInterface::restartReceiveAfterHeaderError()
{
    rxRestartPending = !(isReceiving && !cadHandoffRxStart && !cadHandedToRx && restartReceiveFromTask());
    if (!rxRestartPending) {
        // The flags these timed went with the restart; the radio thread reads them inside its own sequence
        rxFlagsSeenMs = 0;
        rxFlagsSeenHeader = false;
        rxFlagsSeenValidHeader = false;
    }
}

/// The RadioLib calls handleReceiveInterrupt() and addReceiveMetadata() make, as soon as RX_DONE rises. Each takes the SPI
/// lock for itself; the radio-sequence lock below is what keeps the whole readout out of the radio thread's sequences.
void RadioLibInterface::readOutFromTask()
{
    // Never between the RadioLib calls of a sequence on the radio thread: readData() below clears the chip's IRQ
    // flags, and on SX128x drops it to standby, either of which would break a scan, arm or transmit in flight.
    RadioSequence seq(this);
    if (rxPaused || setupLost)
        return;
    if (iface->checkIrq(RADIOLIB_IRQ_RX_DONE) != 1) {
        // A CAD handoff's RX that ends without a frame (TIMEOUT, or CRC_ERR / HEADER_ERR on a damaged header) can leave the
        // chip in standby. The radio thread clears the flags and re-arms; cleared here instead, the handoff stays open,
        // the chip deaf, until checkCadHandoffTimeout(). Plain RX leaves HEADER_ERR for checkStaleRxFlags() to judge.
        if (cadHandoffRxEnded() && !notify(ISR_RX, !rxArmedBeforeTxDone)) {
            // The one notification slot already held a TX: that path re-arms RX itself, but nothing there would
            // clear a damaged header's flags, and a latched line raises no edge for the next frame's RX_DONE. So
            // clear them here, as this site did before the handoff end was handed to the radio thread, and leave
            // the open handoff to checkCadHandoffTimeout().
            iface->clearIrq(cadHandoffRxErrorIrqs);
        }
        return; // otherwise an edge for a frame already taken
    }
    const size_t len = iface->getPacketLength();
    const bool headerError = rxDoneWithHeaderError();
    const uint8_t head = rxRingHead;
    const uint8_t next = (uint8_t)((head + 1) % rxRingSize);
    if (len > sizeof(rxRing[0].data) || next == rxRingTail) {
        // A length that would overrun the buffer, or the thread has not taken the last 8: the frame is lost. Clear its
        // flags so the next RX_DONE raises a fresh edge.
        clearReadIrqs();
        if (len > sizeof(rxRing[0].data))
            rxReadoutBadLength = rxReadoutBadLength + 1;
        else
            rxReadoutDropped = rxReadoutDropped + 1;
        if (headerError)
            restartReceiveAfterHeaderError();
        notify(ISR_RX, !rxArmedBeforeTxDone); // for the counter line, and the re-arm
        return;
    }
    CapturedFrame &f = rxRing[head];
    const bool fifoShort = !rxFifoHoldsFrame(len); // before readData(), which empties the FIFO
    // Before readData(), which clears the chip for the next frame: the detector it reports is then that frame's
    f.info.rx = RxContext{};
    if (!radioPathService.singlePath()) {
        RxStatus status;
        status.detectorValid = readRxDetector(status.detector);
        f.info.rx = RadioPathHooks::captureRx(*this, status);
        if (rxContextIsValid(f.info.rx) && !RadioPathHooks::retainPath(f.info.rx.path)) {
            f.info.rx.path = PathRef{};                    // path retired between reception and readout
            f.info.rx.flags &= (uint8_t)~RX_CONTEXT_VALID; // keep the physical marker for unknown attribution
        }
    }
    f.info.state = iface->readData(f.data, len);
    if (readDataLeftIrqFlags(f.info.state)) {
        // This read came back before RadioLib's own clear, so RX_DONE is still latched for a frame nobody will ever
        // read. Drop it here, while we know that: leaving it would have checkRxDoneIrqFlag() wake this task again for
        // the same dead event, round after round. The radio thread cannot tell - a captured frame's flags are not its
        // to judge - which is why this belongs to the reader.
        clearReadIrqs();
    }
    if (f.info.state == RADIOLIB_ERR_NONE && fifoShort)
        f.info.state = RADIOLIB_ERR_PACKET_TOO_SHORT; // after the flag check: readData() cleared them as for a good frame
    f.info.snr = iface->getSNR();
    f.info.rssi = rssiAtAntenna(lround(iface->getRSSI()));
    f.info.len = (uint16_t)len;
    // Here, not where the radio thread accounts for the frame: by then the chip has been put back in RX - after a
    // resume it never left it - and its packet status describes the frame it is receiving now, not this one.
    f.info.headerInfoValid = readRxHeaderInfo(f.info.rxCR, f.info.hasCRC);
    if (headerError)
        restartReceiveAfterHeaderError();
    rxReadoutFrames = rxReadoutFrames + 1;
    __asm__ __volatile__("" ::: "memory"); // the entry is written before the head that publishes it
    rxRingHead = next;
    notify(ISR_RX, !rxArmedBeforeTxDone);
}

bool RadioLibInterface::takeCapturedFrame(CapturedRxInfo &info)
{
    // Serialise consumption with readOutFromTask() and dropPathWork() through the recursive radio sequence.
    RadioSequence seq(this);
    // The task's counters, logged from this thread whenever a frame was lost
    if (rxReadoutDropped != rxLoggedDropped || rxReadoutBadLength != rxLoggedBadLength) {
        rxLoggedDropped = rxReadoutDropped;
        rxLoggedBadLength = rxReadoutBadLength;
        LOG_WARN("RX readout task: %u frames read, %u dropped (ring full), %u bad length", (unsigned)rxReadoutFrames,
                 (unsigned)rxLoggedDropped, (unsigned)rxLoggedBadLength);
    }
    if (rxRingTail == rxRingHead)
        return false;
    __asm__ __volatile__("" ::: "memory"); // read the entry only after seeing the head that published it
    const uint8_t tail = rxRingTail;
    const CapturedFrame &f = rxRing[tail];
    info = f.info;
    memcpy(&radioBuffer, f.data, info.len);
    // Ownership of info.rx moves to the caller: clear the slot before advancing the tail so a drained
    // consumer slot can never be released a second time.
    rxRing[tail].info = CapturedRxInfo{};
    __asm__ __volatile__("" ::: "memory"); // and free its slot only after reading it
    rxRingTail = (uint8_t)((tail + 1) % rxRingSize);
    return true;
}

unsigned RadioLibInterface::deliverCapturedFrames()
{
    unsigned delivered = 0;
    CapturedRxInfo info;
    while (takeCapturedFrame(info)) {
        delivered++;
        handleReceiveInterrupt(&info);
    }
    return delivered;
}
#endif

bool RadioLibInterface::checkTxDoneIrqFlag()
{
    if (!iface->checkIrq(RADIOLIB_IRQ_TX_DONE))
        return false;
    LOG_WARN("caught missed TX_DONE");
    notify(ISR_TX, true);
    return true;
}

uint32_t RadioLibInterface::scanLimitMsec() const
{
    return 50 + (uint32_t)(40.0f * (float)(1UL << sf) / bw); // no scan is longer than 16 symbols
}

bool RadioLibInterface::waitForScanIrq()
{
    const uint32_t limitMs = scanLimitMsec();
    const uint32_t start = Time::getMillis();
    while (!module.hal->digitalRead(module.getIrq())) {
        if (Throttle::hasElapsed(start, limitMs)) {
            LOG_ERROR("Radio %u: no interrupt from the channel scan, check its IRQ pin", (unsigned)radioIndex);
            return false;
        }
        module.hal->yield();
    }
    return true;
}

int16_t RadioLibInterface::scanChannelBounded(const ChannelScanConfig_t &cfg)
{
    const int16_t state = iface->startChannelScan(cfg);
    if (state != RADIOLIB_ERR_NONE)
        return state;
    const uint32_t start = Time::getMillis();
    (void)waitForScanIrq();
    int16_t result = iface->getChannelScanResult();
    // An IRQ line that is stuck high ends the wait above at once, and a scan that hasn't ended would pass for a free channel
    while (result == RADIOLIB_ERR_UNKNOWN && !Throttle::hasElapsed(start, scanLimitMsec())) {
        module.hal->yield();
        result = iface->getChannelScanResult();
    }
    return result;
}

void RadioLibInterface::standbyFailed()
{
    assert(radioIndex != 0);
    LOG_ERROR("Radio %u does not answer", (unsigned)radioIndex);
    rxOffline = true;
}

#if MESHTASTIC_MAX_RADIOS > 1
bool RadioLibInterface::chipAnswers()
{
    RadioSequence seq(this);
    if (!isrEverArmed)
        module.init();                                   // its pins are not set up yet
    const bool started = module.spiConfig.parseStatusCb; // RadioLib can talk to it. On an LR chip that is so before begin().
    if (started && iface->standby() == RADIOLIB_ERR_NONE)
        return true;

    // The start of RadioLib's begin(), without its patience: reset, wait for BUSY, and see whether anything is there
    RadioLibHal *const hal = module.hal;
    module.init();
    if (module.getRst() != RADIOLIB_NC) {
        hal->pinMode(module.getRst(), hal->GpioModeOutput);
        hal->digitalWrite(module.getRst(), hal->GpioLevelLow);
        hal->delay(10);
        hal->digitalWrite(module.getRst(), hal->GpioLevelHigh);
        hal->delay(10);
    }
    if (module.getGpio() != RADIOLIB_NC) {
        hal->pinMode(module.getGpio(), hal->GpioModeInput);
        const uint32_t start = Time::getMillis();
        while (hal->digitalRead(module.getGpio())) { // an LR11x0 takes about 300 ms to start
            if (Throttle::hasElapsed(start, 900)) {
                LOG_WARN("Radio %u: BUSY stays high after a reset", (unsigned)radioIndex);
                return false;
            }
            hal->yield();
        }
    }
    if (started) {
        for (int i = 0; i < 5; i++) { // an SX126x can refuse its first commands
            if (iface->standby() == RADIOLIB_ERR_NONE)
                return true;
            hal->delay(10);
        }
        return false;
    }
    // GetStatus on an SX12xx, and nothing any of the others knows. Each answers with its status, and a bus with nothing on it
    // reads all zeros or all ones.
    uint8_t out[4] = {RADIOLIB_SX126X_CMD_GET_STATUS}, in[4] = {};
    hal->spiBeginTransaction();
    hal->digitalWrite(csPin, hal->GpioLevelLow);
    hal->spiTransfer(out, sizeof(out), in);
    hal->digitalWrite(csPin, hal->GpioLevelHigh);
    hal->spiEndTransaction();
    for (uint8_t b : in)
        if (b != 0x00 && b != 0xFF)
            return true;
    return false;
}

bool RadioLibInterface::retriesListening()
{
    if (radioIndex == 0)
        return false;
    loseSetup();
    return true;
}

void RadioLibInterface::loseSetup()
{
    isReceiving = false;
    rxOffline = setupLost = true;
    radioPathService.noteReceivePlacedPaths(nullptr, 0, radioIndex); // nobody hears its paths now
}

bool RadioLibInterface::readyToListen()
{
    if (!setupLost || chipRecoveryActive || maybeRecoverChipStateLoss())
        return true;
    rxOffline = true;
    return false;
}

bool RadioLibInterface::chipLostItsModem()
{
    RadioSequence seq(this);
    ModemType_t modem = RADIOLIB_MODEM_NONE;
    const int16_t res = iface->getModem(&modem);
    if (res == RADIOLIB_ERR_UNSUPPORTED || (res == RADIOLIB_ERR_NONE && modem == RADIOLIB_MODEM_LORA))
        return false;
    LOG_WARN("Radio %u lost its settings", (unsigned)radioIndex);
    loseSetup();
    return true;
}
#endif

void RadioLibInterface::configHardwareForSend()
{
    powerMon->setState(meshtastic_PowerMon_State_Lora_TXOn);
}

int16_t RadioLibInterface::launchTransmit(size_t numbytes)
{
    int16_t res = iface->startTransmit((uint8_t *)&radioBuffer, numbytes);
#if !RADIOLIB_SPI_PARANOID
    // Without paranoid SPI nothing reads SetTx's status (LR11x0/LR20x0 report it on the next transfer), so a refused
    // SetTx would wait for a TX_DONE that never comes. Chips without checkStatusCb (SX12xx) have nothing to read.
    if (res == RADIOLIB_ERR_NONE && module.spiConfig.checkStatusCb)
        res = module.spiConfig.checkStatusCb(&module);
#endif
    // This may be the chip refusing the coding rate set just before, which that call can't see
    if (res != RADIOLIB_ERR_NONE)
        longInterleavingOn = false;
    return res;
}

void RadioLibInterface::setStandby()
{
    // Any handoff is void once the chip leaves RX. Left set, the flag would make the next rearmReceive()
    // a no-op on a standby chip - deaf with no recovery - and the window would re-arm over a live packet.
    if (cadHandedToRx) // standby between the handoff and the re-arm that adopts it: should not happen
        LOG_WARN("CAD>RX void");
    cadHandedToRx = false;
    cadHandoffRxStart = 0;
    // Standby is what these ask for; left set, they would restart an RX that a CAD handoff started
    rxRestartPending = false;
    rxBufferSuspect = false;

    // neither sending nor receiving
    powerMon->clearState(meshtastic_PowerMon_State_Lora_RXOn);
    powerMon->clearState(meshtastic_PowerMon_State_Lora_TXOn);
}

/** start an immediate transmit */
bool RadioLibInterface::startSend(meshtastic_MeshPacket *txp)
{
    cadHandoffRxStart = 0; // TX ends any handoff wait; completeSending() re-arms RX itself
    // A peek reaches here with its hold still running; the CAD judged the channel clear and we are about to key up, so
    // the next packet must not wait out the rest of it.
    preambleHoldStart = 0;
    preambleHoldHeaderSeen = false;

    /* NOTE: Minimize the actions before startTransmit() to keep the time between
             channel scan and actual transmit as low as possible to avoid collisions. */
    if (disabled || !config.lora.tx_enabled) {
        LOG_WARN("Drop Tx packet: LoRa Tx disabled");
        RadioPathHooks::finishTx(*this, *txp, TxOutcome::Dropped);
        // We got here through isChannelActive(), which left the chip in standby for a transmit that is
        // no longer happening. Without this the node stays deaf until something else re-arms it.
        if (!disabled)
            startReceive();
        return false;
    } else {
        PacketContext ctx;
        const PacketContextLookup lookup = packetPool.lookupPacketContext(txp, ctx);
        if (lookup == PacketContextLookup::NotPool) {
            LOG_ERROR("Drop Tx: non-pool packet");
            RadioPathHooks::finishTx(*this, *txp, TxOutcome::Dropped);
            if (!disabled)
                startReceive();
            return false;
        }
        const bool hasCtx = lookup == PacketContextLookup::Present && ctx.path.valid();
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
        // Target-aware launch gate: only multi-path or a bound beacon target checks it.
        if (!config.lora.override_duty_cycle && airTime && radioPathService.usesTargetPathDutyLimit(*txp)) {
            const float duty = RadioPathHooks::txDutyCycleLimit(*this, *txp);
            const uint32_t prospectiveMsec = getPacketTime(txp, false);
            if (duty < 100 && !Router::airUtilAllowsTx(airTime->utilizationTXPercent(), duty, prospectiveMsec)) {
                LOG_WARN("Drop Tx 0x%08x: duty cycle exceeded for path", txp->id);
                RadioPathHooks::finishTx(*this, *txp, TxOutcome::Dropped);
                if (!disabled)
                    startReceive();
                setTransmitDelay(); // dropped front is gone; arm the next queued packet
                return false;
            }
        }
#endif
#if MESHTASTIC_MAX_RADIOS > 1
        const bool canLaunch = (radioIndex == 0 || !chipLostItsModem()) && beginCoordinatedTransmit();
#else
        const bool canLaunch = beginCoordinatedTransmit();
#endif
        if (!canLaunch) {
            // The peer is in the middle of a frame, or this chip needs a re-init first. Same exit as a busy scan.
            RadioPathHooks::finishTx(*this, *txp, TxOutcome::Deferred);
            txQueue.requeueReserved(txp);
            if (!disabled)
                startReceive();
            setTransmitDelay();
            return false;
        }
        configHardwareForSend(); // must be after setStandby

        if (hasCtx) {
            if (ctx.wireHashOverride >= 0)
                txp->channel = (uint8_t)ctx.wireHashOverride;
            if (ctx.hopOverride != 0xff)
                txp->hop_start = ctx.hopOverride;
        }
        size_t numbytes = beginSending(txp);
        txCapturedAirtimeMsec = getPacketTime(txp, false);

        int res = launchTransmit(numbytes);
        if (res != RADIOLIB_ERR_NONE) {
            LOG_ERROR("startTransmit failed, error=%d", res);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_RADIO_SPI_BUG);

            // This send failed, but make sure to 'complete' it properly
            completeSending();
            powerMon->clearState(meshtastic_PowerMon_State_Lora_TXOn); // Transmitter off now
            if (!disabled)
                startReceive(); // Restart receive mode (because startTransmit failed to put us in xmit mode)
        } else {
            // Must be done AFTER, starting transmit, because startTransmit clears (possibly stale) interrupt pending register
            // bits
            enableInterrupt(isrTxCallback());
            // unset-sentinel-ok: busyTx/sendingPacket is the armed flag, so 0 is a legal stamp
            lastTxStart = Time::getMillis();
            printPacket("Started Tx", txp);
#ifdef LED_LORA
            digitalWrite(LED_LORA, LED_STATE_ON);
#endif
        }

        return res == RADIOLIB_ERR_NONE;
    }
}

#ifdef PIO_UNIT_TESTING
void RadioLibInterface::clearTxQueueForTest()
{
    while (meshtastic_MeshPacket *p = txQueue.dequeue())
        packetPool.release(p);
}
#endif
