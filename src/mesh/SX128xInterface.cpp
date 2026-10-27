#if RADIOLIB_EXCLUDE_SX128X != 1
#include "SX128xInterface.h"
#include "Throttle.h"
#include "configuration.h"
#include "error.h"
#include "main.h"
#include "mesh/NodeDB.h"

#if ARCH_PORTDUINO
#include "PortduinoGlue.h"
#endif

// Peak-to-noise decision threshold for the CAD, the only CAD sensitivity control on this part.
// Reset value 0x32, well above every threshold AN1200.77 recommends.
#define SX1280_REG_CAD_DET_PEAK 0x0942

// Particular boards might define a different max power based on what their hardware can do
#if ARCH_PORTDUINO
#define SX128X_MAX_POWER portduino_config.sx128x_max_power
#endif
#ifndef SX128X_MAX_POWER
#define SX128X_MAX_POWER 13
#endif

template <typename T>
SX128xInterface<T>::SX128xInterface(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
                                    RADIOLIB_PIN_TYPE busy)
    : RadioLibInterface(hal, cs, irq, rst, busy, &lora), lora(&module)
{
    LOG_DEBUG_RADIO("SX128xInterface(cs=%d, irq=%d, rst=%d, busy=%d)", cs, irq, rst, busy);
}

/// Initialise the Driver transport hardware and software.
/// Make sure the Driver is properly configured before calling init().
/// \return true if initialisation succeeded.
template <typename T> bool SX128xInterface<T>::init()
{
#ifdef SX128X_POWER_EN
    pinMode(SX128X_POWER_EN, OUTPUT);
    digitalWrite(SX128X_POWER_EN, HIGH);
#endif

#ifdef RF95_FAN_EN
    pinMode(RF95_FAN_EN, OUTPUT);
    digitalWrite(RF95_FAN_EN, 1);
#endif

#if ARCH_PORTDUINO
    if (portduino_config.lora_rxen_pin.pin != RADIOLIB_NC) {
        pinMode(portduino_config.lora_rxen_pin.pin, OUTPUT);
        digitalWrite(portduino_config.lora_rxen_pin.pin, LOW); // Set low before becoming an output
    }
    if (portduino_config.lora_txen_pin.pin != RADIOLIB_NC) {
        pinMode(portduino_config.lora_txen_pin.pin, OUTPUT);
        digitalWrite(portduino_config.lora_txen_pin.pin, LOW); // Set low before becoming an output
    }
#else
#if defined(SX128X_RXEN) && (SX128X_RXEN != RADIOLIB_NC) // set not rx or tx mode
    pinMode(SX128X_RXEN, OUTPUT);
    digitalWrite(SX128X_RXEN, LOW); // Set low before becoming an output
#endif
#if defined(SX128X_TXEN) && (SX128X_TXEN != RADIOLIB_NC)
    pinMode(SX128X_TXEN, OUTPUT);
    digitalWrite(SX128X_TXEN, LOW);
#endif
#endif

    RadioLibInterface::init();

    if (!reinitChip(/*fromInit=*/true))
        return false;
    boundBusyWait();

    applyCadDetPeak(); // init() does not route through reconfigure(), so set it here too
    startReceive();    // start receiving

    return true;
}

// begin() and the chip-side setup that a reset chip loses. Shared by init() and by reconfigure()'s
// recovery of a chip that lost its state.
template <typename T> bool SX128xInterface<T>::reinitChip(bool fromInit)
{
    // Clamp here, not just in programModemParams(): applyModemConfig() resets `power` to the raw
    // config value, and the recovery path reaches begin() without passing through the params clamp
    limitPower(SX128X_MAX_POWER);

    preambleLength = 12; // 12 is the default for this chip, 32 does not RX at all

    int res = beginModem();
    // \todo Display actual typename of the adapter, not just `SX128x`
    LOG_INFO("SX128x init result %d", res);
    if (res == RADIOLIB_ERR_CHIP_NOT_FOUND || res == RADIOLIB_ERR_SPI_CMD_FAILED)
        return false;

    if ((config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_LORA_24) && (res == RADIOLIB_ERR_INVALID_FREQUENCY)) {
        // Boot-time only: rebooting out of a runtime recovery would reintroduce exactly the crash this
        // recovery path exists to avoid, and would do it while a config save is still pending.
        if (!fromInit) {
            LOG_ERROR("SX128x rejected the frequency during recovery; leaving region alone");
            return false;
        }
        LOG_WARN("Radio only supports 2.4GHz LoRa. Adjusting Region and rebooting");
        config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_LORA_24;
        nodeDB->saveToDisk(SEGMENT_CONFIG);
        delay(2000);
#if defined(ARCH_ESP32)
        ESP.restart();
#elif defined(ARCH_NRF52)
        nrf52FlashQuiesce(); // reset with the flash layer quiesced, like every other nRF52 reset path
        NVIC_SystemReset();
#else
        LOG_ERROR("FIXME implement reboot for this platform. Skip for now");
#endif
    }

    LOG_INFO("Frequency set to %f", getFreq());
    LOG_INFO("Bandwidth set to %f", bw);
    LOG_INFO("Power output set to %d", power);

#if defined(SX128X_TXEN) && (SX128X_TXEN != RADIOLIB_NC) && defined(SX128X_RXEN) && (SX128X_RXEN != RADIOLIB_NC)
    if (res == RADIOLIB_ERR_NONE) {
        lora.setRfSwitchPins(SX128X_RXEN, SX128X_TXEN);
        noteRfSwitchPins(SX128X_RXEN, SX128X_TXEN);
    }
#elif ARCH_PORTDUINO
    if (res == RADIOLIB_ERR_NONE && portduino_config.lora_rxen_pin.pin != RADIOLIB_NC &&
        portduino_config.lora_txen_pin.pin != RADIOLIB_NC) {
        lora.setRfSwitchPins(portduino_config.lora_rxen_pin.pin, portduino_config.lora_txen_pin.pin);
        noteRfSwitchPins(portduino_config.lora_rxen_pin.pin, portduino_config.lora_txen_pin.pin);
    }
#endif

    if (res == RADIOLIB_ERR_NONE) {
        // Standby and TX/RX fallback on STDBY_XOSC keep the TCXO powered
        // to avoid the TCXO startup time on each TX/RX transition.
        const int16_t xoscRes = lora.setStandbyXOSC(true);
        LOG_DEBUG("Keep TCXO on in standby, result: %d", xoscRes);

        res = lora.setCRC(2);
    }

    if (res != RADIOLIB_ERR_NONE)
        LOG_ERROR("SX128x re-init failed %s%d", radioLibErr, res);
    return res == RADIOLIB_ERR_NONE;
}

template <typename T> int16_t SX128xInterface<T>::beginModem()
{
    // Not LoRa-compatible on air: a 4-byte sync word keeps FLRC/GFSK meshes apart from other 2.4 GHz traffic.
    // Not const: setSyncWord() takes a mutable buffer.
    uint8_t fastSyncWord[4] = {0x2D, 0x4B, 0xD4, 0x93};
    int16_t res;

    switch (fastModem.modulation) {
    case MODULATION_FLRC: {
        // RadioLib FLRC coding rate codes: 2 = 1/2, 3 = 3/4, 4 = 1/1
        uint8_t flrcCr = fastModem.crNum == fastModem.crDen ? 4 : (fastModem.crNum == 3 ? 3 : 2);
        res = lora.beginFLRC(getFreq(), fastModem.bitrateKbps, flrcCr, power, FLRC_PREAMBLE_BITS, RADIOLIB_SHAPING_0_5);
        break;
    }
    case MODULATION_GFSK:
        // deviation = bitrate / 4 gives modulation index 0.5 (MSK-like, narrowest spectrum for the bitrate)
        res = lora.beginGFSK(getFreq(), fastModem.bitrateKbps, fastModem.bitrateKbps / 4.0f, power, GFSK_PREAMBLE_BITS);
        break;
    default:
        activeModulation = MODULATION_LORA;
        return lora.begin(getFreq(), bw, sf, cr, syncWord, power, preambleLength);
    }

    if (res == RADIOLIB_ERR_NONE)
        res = lora.setSyncWord(fastSyncWord, sizeof(fastSyncWord));
    if (res == RADIOLIB_ERR_NONE)
        res = lora.variablePacketLengthMode(maxFrameLen());
    activeModulation = res == RADIOLIB_ERR_NONE ? fastModem.modulation : MODULATION_LORA;
    LOG_INFO("SX128x %s %u kb/s, result %d", fastModem.modulation == MODULATION_FLRC ? "FLRC" : "GFSK", fastModem.bitrateKbps,
             res);
    return res;
}

template <typename T> int16_t SX128xInterface<T>::programModemParams()
{
    // FLRC/GFSK, or leaving them: the packet type changes, which takes the full begin sequence
    if (isFastModem() || activeModulation != MODULATION_LORA) {
        limitPower(SX128X_MAX_POWER);
        int16_t err = beginModem();
        if (err == RADIOLIB_ERR_NONE)
            err = lora.setCRC(2);
        if (err != RADIOLIB_ERR_NONE)
            LOG_ERROR("SX128X beginModem %s%d", radioLibErr, err);
        return err;
    }

    // configure publicly accessible settings
    int16_t err = lora.setSpreadingFactor(sf);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("SX128X setSpreadingFactor(%u) %s%d", sf, radioLibErr, err);
        return err;
    }

    err = lora.setBandwidth(bw);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("SX128X setBandwidth(%.1f) %s%d", bw, radioLibErr, err);
        return err;
    }

    err = lora.setCodingRate(cr, cr != 7); // use long interleaving except if CR is 4/7 which doesn't support it
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("SX128X setCodingRate(%u) %s%d", cr, radioLibErr, err);
        return err;
    }

    err = lora.setSyncWord(syncWord);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("SX128X setSyncWord %s%d", radioLibErr, err);
        return err;
    }

    err = lora.setPreambleLength(preambleLength);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("SX128X setPreambleLength(%u) %s%d", preambleLength, radioLibErr, err);
        return err;
    }

    err = lora.setFrequency(getFreq());
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("SX128X setFrequency(%.3f) %s%d", getFreq(), radioLibErr, err);
        return err;
    }

    limitPower(SX128X_MAX_POWER);

    err = lora.setOutputPower(power);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("SX128X setOutputPower(%d) %s%d", power, radioLibErr, err);
        return err;
    }

    return RADIOLIB_ERR_NONE;
}

template <typename T> bool SX128xInterface<T>::reconfigure()
{
    // A readout between these calls would clear the flags they set up, or move the chip out from under them
    RadioSequence seq(this);
    RadioLibInterface::reconfigure();

    // set mode to standby - a chip that lost its state to a reset/brownout can time out here,
    // so don't let setStandby()'s assert fire before the recovery below gets a chance
    int16_t err = trySetStandby();
    if (err == RADIOLIB_ERR_NONE)
        err = programModemParams();

    if (err != RADIOLIB_ERR_NONE) {
        // A chip that fails standby or rejects parameter programming (typically WRONG_MODEM, -20) has
        // lost its runtime configuration - packet type included - to a chip-internal reset or brownout.
        // Recover in place: begin() hardware-resets the chip and restores the LoRa packet type. Crashing
        // here instead would reboot before MeshService persists the config change that triggered us.
        RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
        LOG_ERROR("SX128x rejected modem params, chip state lost? Full re-init");
        if (!reinitChip() || (err = programModemParams()) != RADIOLIB_ERR_NONE) {
            LOG_ERROR("SX128x unrecoverable %s%d, radio down until reboot", radioLibErr, err);
            return false;
        }
        LOG_INFO("SX128x recovered after re-init");
    }

    applyCadDetPeak(); // depends on the sf/bw just set

    startReceive(); // restart receiving

    return true;
}

template <typename T> void SX128xInterface<T>::clearRadioIsr()
{
    lora.clearDio1Action();
}

/** Set the CAD peak-to-noise threshold for the current sf/bw. */
template <typename T> void SX128xInterface<T>::applyCadDetPeak()
{
    // AN1200.77 Table 1 calibrated PNR thresholds, rows BW 200/400/800/1600 kHz, columns SF5..SF12.
    // The note measures these for a 4-symbol window but states they apply to any window duration.
    // A new bandwidth or SF outside these needs a row adding; unmatched leaves the chip's own default.
    static constexpr uint8_t CAD_DET_PEAK[4][8] = {
        {22, 22, 23, 25, 25, 28, 32, 36}, // 203.125 kHz
        {20, 21, 22, 23, 25, 25, 29, 32}, // 406.25 kHz
        {20, 21, 21, 23, 25, 26, 27, 29}, // 812.5 kHz
        {19, 21, 21, 23, 24, 24, 27, 28}, // 1625 kHz
    };
    static constexpr float TABLE_BW_KHZ[4] = {203.125f, 406.25f, 812.5f, 1625.0f};
    if (isFastModem())
        return; // no CAD outside LoRa
    int bwIdx = -1;
    for (int i = 0; i < 4; i++) {
        if (bw > TABLE_BW_KHZ[i] - 1.0f && bw < TABLE_BW_KHZ[i] + 1.0f)
            bwIdx = i;
    }
    // Written through our own Module rather than lora.writeRegister(), which RadioLib keeps protected
    // unless RADIOLIB_LOW_LEVEL unlocks raw register access across every driver. Same SPI transaction:
    // SX128x::writeRegister() is a straight SPIwriteRegisterBurst, and begin() has already pointed
    // spiConfig at the 0x18 WriteRegister opcode by the time reconfigure() runs.
    if (bwIdx >= 0 && sf >= 5 && sf <= 12) {
        const uint8_t detPeak = CAD_DET_PEAK[bwIdx][sf - 5];
        module.SPIwriteRegisterBurst(SX1280_REG_CAD_DET_PEAK, &detPeak, 1);
    }
}

template <typename T> bool SX128xInterface<T>::wideLora()
{
    return true;
}

template <typename T> int16_t SX128xInterface<T>::trySetStandby()
{
    // Handle any pending interrupts before we force standby, but not a TX whose backoff timer is pending: it would start
    // here, before its delay is up, and the standby below would cut it off with its payload still in the radio
    checkNotificationExcept(TRANSMIT_DELAY_COMPLETED);

    int16_t err = lora.standby();

    if (err != RADIOLIB_ERR_NONE)
        LOG_ERROR("SX128x standby %s%d", radioLibErr, err);
#if ARCH_PORTDUINO
    if (portduino_config.lora_rxen_pin.pin != RADIOLIB_NC) {
        digitalWrite(portduino_config.lora_rxen_pin.pin, LOW);
    }
    if (portduino_config.lora_txen_pin.pin != RADIOLIB_NC) {
        digitalWrite(portduino_config.lora_txen_pin.pin, LOW);
    }
#else
#if defined(SX128X_RXEN) && (SX128X_RXEN != RADIOLIB_NC) // we have RXEN/TXEN control - turn off RX and TX power
    digitalWrite(SX128X_RXEN, LOW);
#endif
#if defined(SX128X_TXEN) && (SX128X_TXEN != RADIOLIB_NC)
    digitalWrite(SX128X_TXEN, LOW);
#endif
#endif
    isReceiving = false; // If we were receiving, not any more
    activeReceiveStart = 0;
    disableInterrupt();
    completeSending(); // If we were sending, not anymore
    RadioLibInterface::setStandby();
    return err;
}

template <typename T> void SX128xInterface<T>::setStandby()
{
    int16_t err = trySetStandby();
    assert(err == RADIOLIB_ERR_NONE);
}

/**
 * Add SNR data to received messages
 */
template <typename T> void SX128xInterface<T>::addReceiveMetadata(meshtastic_MeshPacket *mp)
{
    // LOG_DEBUG("PacketStatus %x", lora.getPacketStatus());
    mp->rx_snr = getRxSNR();
    mp->rx_rssi = lround(lora.getRSSI());
    mp->has_rx_rssi = true; // rx_rssi has explicit presence - a genuine reading must be marked present to survive encoding
    LOG_DEBUG_RADIO("Corrected frequency offset: %f", lora.getFrequencyError());
}

/** We override to turn on transmitter power as needed.
 */
template <typename T> void SX128xInterface<T>::configHardwareForSend()
{
#if ARCH_PORTDUINO
    if (portduino_config.lora_txen_pin.pin != RADIOLIB_NC) {
        digitalWrite(portduino_config.lora_txen_pin.pin, HIGH);
    }
    if (portduino_config.lora_rxen_pin.pin != RADIOLIB_NC) {
        digitalWrite(portduino_config.lora_rxen_pin.pin, LOW);
    }

#else
#if defined(SX128X_TXEN) && (SX128X_TXEN != RADIOLIB_NC) // we have RXEN/TXEN control - turn on TX power / off RX power
    digitalWrite(SX128X_TXEN, HIGH);
#endif
#if defined(SX128X_RXEN) && (SX128X_RXEN != RADIOLIB_NC)
    digitalWrite(SX128X_RXEN, LOW);
#endif
#endif

    RadioLibInterface::configHardwareForSend();
}

// For power draw measurements, helpful to force radio to stay sleeping
// #define SLEEP_ONLY

template <typename T> void SX128xInterface<T>::startReceive()
{
#ifdef SLEEP_ONLY
    sleep();
#else

#if ARCH_PORTDUINO
    if (portduino_config.lora_rxen_pin.pin != RADIOLIB_NC) {
        digitalWrite(portduino_config.lora_rxen_pin.pin, HIGH);
    }
    if (portduino_config.lora_txen_pin.pin != RADIOLIB_NC) {
        digitalWrite(portduino_config.lora_txen_pin.pin, LOW);
    }

#else
#if defined(SX128X_RXEN) && (SX128X_RXEN != RADIOLIB_NC) // we have RXEN/TXEN control - turn on RX power / off TX power
    digitalWrite(SX128X_RXEN, HIGH);
#endif
#if defined(SX128X_TXEN) && (SX128X_TXEN != RADIOLIB_NC)
    digitalWrite(SX128X_TXEN, LOW);
#endif
#endif

    RadioLibIrqFlags_t irqFlags = MESHTASTIC_RADIOLIB_IRQ_RX_FLAGS;
    if (isFastModem())
        irqFlags |= (1UL << RADIOLIB_IRQ_SYNC_WORD_VALID); // what isActivelyReceiving() looks for in these modes

    int16_t err = trySetStandby();
    // A transmit leaves its own length as the FLRC/GFSK max-length filter; restore the real maximum
    if (err == RADIOLIB_ERR_NONE && isFastModem())
        err = lora.variablePacketLengthMode(maxFrameLen());
    if (err == RADIOLIB_ERR_NONE)
        err = lora.startReceive(RADIOLIB_SX128X_RX_TIMEOUT_INF, irqFlags);

    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("SX128X startReceive %s%d", radioLibErr, err);
        if (maybeRecoverChipStateLoss())
            err = lora.startReceive(RADIOLIB_SX128X_RX_TIMEOUT_INF, irqFlags);
    }

    if (err != RADIOLIB_ERR_NONE) {
        // No assert: leave RX off rather than reboot; periodicRadioMaintenance() re-arms it, throttled
        LOG_ERROR("SX128X RX offline %s%d", radioLibErr, err);
        rxOffline = true;
        return;
    }

    RadioLibInterface::startReceive();

    // Must be done AFTER, starting transmit, because startTransmit clears (possibly stale) interrupt pending register bits
    enableInterrupt(isrRxLevel0);
    checkRxDoneIrqFlag();
#endif
}

/** Is the channel currently active? */
template <typename T> bool SX128xInterface<T>::isChannelActive()
{
    if (isFastModem()) {
        // No CAD outside LoRa: listen-before-talk on energy, plus any sync word already being received.
        // A fixed level would sit inside the noise of the wide FLRC/GFSK filters, so nodes would keep backing
        // off on an idle channel: busy = 10 dB over the larger of the mode's sensitivity and the noise floor.
        if (!isReceiving) {
            startReceive();
            delayMicroseconds(100);
        }
        if (isActivelyReceiving())
            return true;
        int32_t threshold = max((int32_t)fastModem.sensitivityDbm, (int32_t)getNoiseFloor()) + 10;
        int16_t rssi = getCurrentRSSI();
        if (rssi > threshold) {
            LOG_DEBUG("Channel busy, RSSI %d > %d dBm", rssi, threshold);
            return true;
        }
        return false;
    }

    // check if we can detect a LoRa preamble on the current channel.
    // symNum is the encoded SET_CAD_PARAMS value (symbol count in bits 7:5), not a raw count - pass the
    // CAD_ON_n_SYMB constant matching what getCadSymbolCount() reports, or the slot stops matching.
    // The PNR threshold is written once per config by applyCadDetPeak(), not here: nothing between the
    // scan and the transmit that follows it should cost an extra SPI round trip.

    // detPeak/detMin/exitMode below are ignored: SetCadParams (0x88) carries only cadSymbolNum, and
    // RadioLib's setCad() writes just that one byte. CAD always exits to STDBY_RC, so a busy channel
    // needs the caller's full re-arm; there is no in-chip CAD->RX handoff on this part.
    ChannelScanConfig_t cfg = {.cad = {.symNum = RADIOLIB_SX128X_CAD_ON_8_SYMB,
                                       .detPeak = 0,
                                       .detMin = 0,
                                       .exitMode = 0,
                                       .timeout = 0,
                                       .irqFlags = RADIOLIB_IRQ_CAD_DEFAULT_FLAGS,
                                       .irqMask = RADIOLIB_IRQ_CAD_DEFAULT_MASK}};
    int16_t result = trySetStandby();
    if (result == RADIOLIB_ERR_NONE) {
        result = lora.scanChannel(cfg);
        if (result == RADIOLIB_LORA_DETECTED)
            return true;
        if (result != RADIOLIB_CHANNEL_FREE)
            LOG_ERROR("SX128X scanChannel %s%d", radioLibErr, result);
        if (result != RADIOLIB_ERR_WRONG_MODEM)
            return false;
    }

    // standby failed or the LoRa modem type is gone - the chip lost its runtime state
    maybeRecoverChipStateLoss();
    return false; // report the channel free: a recovered chip can TX, a dead one fails startSend safely
}

/** Could we send right now (i.e. either not actively receiving or transmitting)? */
template <typename T> bool SX128xInterface<T>::isActivelyReceiving()
{
    if (isFastModem()) // no LoRa header or preamble flags in these modes; a valid sync word means a frame is arriving
        return receiveDetected(lora.getIrqStatus(), RADIOLIB_SX128X_IRQ_SYNC_WORD_VALID, RADIOLIB_SX128X_IRQ_SYNC_WORD_VALID);
    return receiveDetected(lora.getIrqStatus(), RADIOLIB_SX128X_IRQ_HEADER_VALID, RADIOLIB_SX128X_IRQ_PREAMBLE_DETECTED);
}

template <typename T> bool SX128xInterface<T>::sleep()
{
    // Not keeping config is busted - next time nrf52 board boots lora sending fails  tcxo related? - see datasheet
    // \todo Display actual typename of the adapter, not just `SX128x`
    LOG_DEBUG_RADIO("SX128x entering sleep mode"); // (FIXME, don't keep config)
    // trySetStandby() and the sleep command below are one sequence: a readout landing between them talks to a chip
    // that is on its way down, and the standby would be undone by the arm a readout's caller can follow it with.
    RadioSequence seq(this);
    (void)trySetStandby(); // Stop any pending operations - the chip is being put to sleep, a failure must not crash

    // turn off TCXO if it was powered
    // FIXME - this isn't correct
    // lora.setTCXO(0);

    // put chipset into sleep mode. Interrupts are not necessarily detached here - disable() and NodeDB's
    // config-reload park both reach this with the ISR still attached - so the lock above is what keeps
    // the readout task out of it rather than the absence of interrupts.
    bool keepConfig = true;
    lora.sleep(keepConfig); // Note: we do not keep the config, full reinit will be needed

#ifdef SX128X_POWER_EN
    digitalWrite(SX128X_POWER_EN, LOW);
#endif

    return true;
}

template <typename T> int16_t SX128xInterface<T>::getCurrentRSSI()
{
    float rssi = lora.getRSSI(false);
    return (int16_t)round(rssi);
}

template <typename T> float SX128xInterface<T>::getRxSNR()
{
    if (!isFastModem())
        return lora.getSNR();
    // FLRC/GFSK report no SNR. Derive one from the margin over sensitivity so SNR-weighted
    // rebroadcast delays keep working (far nodes, small margin, relay first).
    return constrain(lora.getRSSI() - fastModem.sensitivityDbm - 20.0f, -20.0f, 10.0f);
}

// FLRC framing: byte 0 is 0x00 for a whole packet, else 1|index(2)|count-1(2)|tag(3) then the packet id's low byte, so
// interleaved senders are told apart. Fragments are equal shares, so none falls under FLRC's 6-byte minimum.
template <typename T> int16_t SX128xInterface<T>::launchTransmit(size_t numbytes)
{
    if (!usesFragments())
        return RadioLibInterface::launchTransmit(numbytes);

    txFragLen = numbytes;
    txFragCount = fragmentCount(numbytes);
    txFragNext = 0;
    txFragTag = (txFragTag + 1) & 0x07;
    txFragId = (uint8_t)radioBuffer.header.id;
    return transmitFragment();
}

template <typename T> int16_t SX128xInterface<T>::transmitFragment()
{
    size_t per = (txFragLen + txFragCount - 1) / txFragCount;
    size_t off = txFragNext * per;
    size_t len = min(per, txFragLen - off);
    size_t hdr = 1;

    if (txFragCount == 1) {
        frameBuf[0] = 0;
    } else {
        frameBuf[0] = 0x80 | (txFragNext << 5) | ((txFragCount - 1) << 3) | txFragTag;
        frameBuf[1] = txFragId;
        hdr = 2;
    }
    memcpy(frameBuf + hdr, ((uint8_t *)&radioBuffer) + off, len);
    txFragNext++;
    return lora.startTransmit(frameBuf, len + hdr);
}

template <typename T> uint32_t SX128xInterface<T>::nextFrameDelayMsec()
{
    return (usesFragments() && sendingPacket && txFragNext < txFragCount) ? FRAG_GAP_MSEC : 0;
}

template <typename T> bool SX128xInterface<T>::sendNextFrame()
{
    if (!usesFragments() || !sendingPacket || txFragNext >= txFragCount)
        return false;

    int16_t res = transmitFragment();
    if (res != RADIOLIB_ERR_NONE) {
        LOG_ERROR("FLRC fragment %u/%u failed, error=%d", txFragNext, txFragCount, res);
        return false;
    }
    return true;
}

template <typename T> int SX128xInterface<T>::acceptFrame(size_t &length)
{
    if (!usesFragments())
        return RADIOLIB_ERR_NONE;

    uint8_t *frame = (uint8_t *)&radioBuffer;
    if (length < 2 || length > FLRC_MAX_FRAME)
        return RADIOLIB_ERR_PACKET_TOO_LONG;

    uint8_t hdr = frame[0];
    size_t len = length - 1;
    if (!(hdr & 0x80)) {
        memmove(frame, frame + 1, len);
        length = len;
        return RADIOLIB_ERR_NONE;
    }

    if (length < 3) {
        rxFragNext = 0xFF;
        return RX_FRAME_DROPPED;
    }
    len = length - 2; // fragments also carry the packet id byte
    uint8_t idx = (hdr >> 5) & 0x03, count = ((hdr >> 3) & 0x03) + 1, tag = hdr & 0x07, id = frame[1];
    if (idx == 0) {
        rxFragTag = tag;
        rxFragCount = count;
        rxFragId = id;
        rxFragNext = 0;
        rxFragLen = 0;
    }
    if (idx != rxFragNext || tag != rxFragTag || count != rxFragCount || id != rxFragId || rxFragLen + len > sizeof(rxFrag)) {
        LOG_DEBUG("Drop FLRC fragment %u/%u", idx, count);
        rxFragNext = 0xFF;
        return RX_FRAME_DROPPED;
    }
    memcpy(rxFrag + rxFragLen, frame + 2, len);
    rxFragLen += len;
    if (++rxFragNext < rxFragCount)
        return RX_FRAME_PARTIAL;

    memcpy(frame, rxFrag, rxFragLen);
    length = rxFragLen;
    rxFragNext = 0xFF;
    return RADIOLIB_ERR_NONE;
}

/// Time on air from the SX1280 datasheet formulas (FLRC 7.3.4, GFSK 7.1), validated against measurements on hardware.
/// For a received FLRC frame `pl` is the frame as read (header included); otherwise it is the whole packet.
template <typename T> uint32_t SX128xInterface<T>::fastPacketTimeMsec(uint32_t pl, bool received)
{
    uint32_t us = 0;
    if (pl == 0)
        return 1;
    if (fastModem.modulation == MODULATION_FLRC) {
        auto frameUs = [this](uint32_t len) {
            uint32_t uncoded = FLRC_PREAMBLE_BITS + 21 + 32 + 16;
            uint32_t raw = (len + 2) * 8 + (fastModem.crNum == fastModem.crDen ? 0 : 6);
            uint32_t coded = raw * fastModem.crDen / fastModem.crNum;
            return (uncoded + coded) * 1000 / fastModem.bitrateKbps;
        };
        if (received) {
            us = frameUs(pl);
        } else {
            uint8_t count = fragmentCount(pl);
            uint32_t per = (pl + count - 1) / count;
            for (uint8_t i = 0; i < count; i++)
                us += frameUs(min(per, pl - i * per) + (count == 1 ? 1 : 2));
            us += (count - 1) * FRAG_GAP_MSEC * 1000;
        }
    } else {
        uint32_t bits = GFSK_PREAMBLE_BITS + 32 + 9 + 8 * pl + 16;
        us = bits * 1000 / fastModem.bitrateKbps;
    }
    return max((uint32_t)1, (us + 999) / 1000);
}
#endif