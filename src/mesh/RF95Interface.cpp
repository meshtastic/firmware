#if RADIOLIB_EXCLUDE_SX127X != 1
#include "RF95Interface.h"
#include "MeshRadio.h" // kinda yucky, but we need to know which region we are in
#include "RadioLibRF95.h"
#include "configuration.h"
#include "error.h"

#if ARCH_PORTDUINO
#include "PortduinoGlue.h"
#endif

#if ARCH_PORTDUINO
#define RF95_MAX_POWER portduino_config.rf95_max_power
#endif
#ifndef RF95_MAX_POWER
#define RF95_MAX_POWER 20
#endif

// if we use 20 we are limited to 1% duty cycle or hw might overheat.  For continuous operation set a limit of 17
// In theory up to 27 dBm is possible, but the modules installed in most radios can cope with a max of 20.  So BIG WARNING
// if you set power to something higher than 17 or 20 you might fry your board.

#if defined(RADIOMASTER_900_BANDIT_NANO) || defined(RADIOMASTER_900_BANDIT)
// Structure to hold DAC and DB values
typedef struct {
    uint8_t dac;
    uint8_t db;
} DACDB;

// Interpolation function
DACDB interpolate(uint8_t dbm, uint8_t dbm1, uint8_t dbm2, DACDB val1, DACDB val2)
{
    DACDB result;
    double fraction = (double)(dbm - dbm1) / (dbm2 - dbm1);
    result.dac = (uint8_t)(val1.dac + fraction * (val2.dac - val1.dac));
    result.db = (uint8_t)(val1.db + fraction * (val2.db - val1.db));
    return result;
}

// Function to find the correct DAC and DB values based on dBm using interpolation
DACDB getDACandDB(uint8_t dbm)
{
    // Predefined values
    static const struct {
        uint8_t dbm;
        DACDB values;
    }
#ifdef RADIOMASTER_900_BANDIT_NANO
    dbmToDACDB[] = {
        {20, {168, 2}}, // 100mW
        {24, {148, 6}}, // 250mW
        {27, {128, 9}}, // 500mW
        {30, {90, 12}}  // 1000mW
    };
#endif
#ifdef RADIOMASTER_900_BANDIT
    dbmToDACDB[] = {
        {20, {165, 2}}, // 100mW
        {24, {155, 6}}, // 250mW
        {27, {142, 9}}, // 500mW
        {30, {110, 10}} // 1000mW
    };
#endif
    const int numValues = sizeof(dbmToDACDB) / sizeof(dbmToDACDB[0]);

    // Find the interval dbm falls within and interpolate
    for (int i = 0; i < numValues - 1; i++) {
        if (dbm >= dbmToDACDB[i].dbm && dbm <= dbmToDACDB[i + 1].dbm) {
            return interpolate(dbm, dbmToDACDB[i].dbm, dbmToDACDB[i + 1].dbm, dbmToDACDB[i].values, dbmToDACDB[i + 1].values);
        }
    }

    // Return a default value if no match is found and default to 100mW
#ifdef RADIOMASTER_900_BANDIT_NANO
    DACDB defaultValue = {168, 2};
#endif
#ifdef RADIOMASTER_900_BANDIT
    DACDB defaultValue = {165, 2};
#endif
    return defaultValue;
}
#endif

RF95Interface::RF95Interface(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
                             RADIOLIB_PIN_TYPE busy)
    : RadioLibInterface(hal, cs, irq, rst, busy)
{
    LOG_DEBUG_RADIO("RF95Interface(cs=%d, irq=%d, rst=%d, busy=%d)", cs, irq, rst, busy);
}

/** Some boards require GPIO control of tx vs rx paths */
void RF95Interface::setTransmitEnable(bool txon)
{
#if defined(RF95_TXEN) && (RF95_TXEN != RADIOLIB_NC)
    digitalWrite(RF95_TXEN, txon ? 1 : 0);
#elif ARCH_PORTDUINO
    if (portduino_config.lora_txen_pin.pin != RADIOLIB_NC) {
        digitalWrite(portduino_config.lora_txen_pin.pin, txon ? 1 : 0);
    }
#endif

#if defined(RF95_RXEN) && (RF95_RXEN != RADIOLIB_NC)
    digitalWrite(RF95_RXEN, txon ? 0 : 1);
#elif ARCH_PORTDUINO
    if (portduino_config.lora_rxen_pin.pin != RADIOLIB_NC) {
        digitalWrite(portduino_config.lora_rxen_pin.pin, txon ? 0 : 1);
    }
#endif
}

/// Initialise the Driver transport hardware and software.
/// Make sure the Driver is properly configured before calling init().
/// \return true if initialisation succeeded.
bool RF95Interface::init()
{
#if defined(RF95_POWER_EN) && (RF95_POWER_EN != RADIOLIB_NC)
    pinMode(RF95_POWER_EN, OUTPUT);
    digitalWrite(RF95_POWER_EN, HIGH);
#endif

    RadioLibInterface::init();

#if defined(RADIOMASTER_900_BANDIT_NANO) || defined(RADIOMASTER_900_BANDIT)
    // DAC and DB values based on dBm using interpolation
    DACDB dacDbValues = getDACandDB(power);
    int8_t powerDAC = dacDbValues.dac;
    power = dacDbValues.db;
#endif

    lora.reset(new RadioLibRF95(&module));
    iface = lora.get();

#ifdef RF95_TCXO
    pinMode(RF95_TCXO, OUTPUT);
    digitalWrite(RF95_TCXO, 1);
#endif

    // enable PA
#ifdef RF95_PA_EN
#if defined(RF95_PA_DAC_EN)
#if defined(RADIOMASTER_900_BANDIT_NANO) || defined(RADIOMASTER_900_BANDIT)
    // Use calculated DAC value
    dacWrite(RF95_PA_EN, powerDAC);
#else
    // Use Value set in /*/variant.h
    dacWrite(RF95_PA_EN, RF95_PA_LEVEL);
#endif
#endif
#endif

    /*
    #define RF95_TXEN (22) // If defined, this pin should be set high prior to transmit (controls an external analog switch)
    #define RF95_RXEN (23) // If defined, this pin should be set high prior to receive (controls an external analog switch)
    */

#if defined(RF95_TXEN) && (RF95_TXEN != RADIOLIB_NC)
    pinMode(RF95_TXEN, OUTPUT);
    digitalWrite(RF95_TXEN, 0);
#endif

#if defined(RF95_FAN_EN) && (RF95_FAN_EN != RADIOLIB_NC)
    pinMode(RF95_FAN_EN, OUTPUT);
    digitalWrite(RF95_FAN_EN, 1);
#endif

#if defined(RF95_RXEN) && (RF95_RXEN != RADIOLIB_NC)
    pinMode(RF95_RXEN, OUTPUT);
    digitalWrite(RF95_RXEN, 1);
#endif
#if ARCH_PORTDUINO
    noteRfSwitchPins(portduino_config.lora_rxen_pin.pin, portduino_config.lora_txen_pin.pin);
    if (portduino_config.lora_txen_pin.pin != RADIOLIB_NC) {
        pinMode(portduino_config.lora_txen_pin.pin, OUTPUT);
        digitalWrite(portduino_config.lora_txen_pin.pin, 0);
    }
    if (portduino_config.lora_rxen_pin.pin != RADIOLIB_NC) {
        pinMode(portduino_config.lora_rxen_pin.pin, OUTPUT);
        digitalWrite(portduino_config.lora_rxen_pin.pin, 0);
    }
#endif
    setTransmitEnable(false);

#if defined(RADIOMASTER_900_BANDIT_NANO) || defined(RADIOMASTER_900_BANDIT)
    LOG_INFO("DAC output set to %d", powerDAC);
#endif

    if (!reinitChip())
        return false;

    startReceive(); // start receiving

    return true;
}

// begin() and the chip-side setup that a reset chip loses. Shared by init() and by reconfigure()'s
// recovery of a chip that lost its state.
bool RF95Interface::reinitChip()
{
    // Clamp here, not just in programModemParams(): applyModemConfig() resets `power` to the raw
    // config value, and the recovery path reaches begin() without passing through the params clamp
    limitPower(RF95_MAX_POWER);
#ifndef USE_RF95_RFO
    // PA_BOOST takes 2-17 dBm or exactly 20 dBm: RadioLib rejects 18 and 19 (CN's limit is 19)
    if (power > 17 && power < 20)
        power = 17;
#endif

    programmedTxPowerValid = false; // begin() resets the chip
    int res = lora->begin(getFreq(), bw, sf, cr, syncWord, power, preambleLength);
    LOG_INFO("RF95 init result %d", res);
    if (res == RADIOLIB_ERR_CHIP_NOT_FOUND || res == RADIOLIB_ERR_SPI_CMD_FAILED)
        return false;

    LOG_INFO("Frequency set to %f", getFreq());
    LOG_INFO("Bandwidth set to %f", bw);
    LOG_INFO("Power output set to %d", power);

    if (res == RADIOLIB_ERR_NONE) {
        noteProgrammedTxPower(power);
        res = lora->setCRC(RADIOLIB_SX126X_LORA_CRC_ON);
    }

    if (res != RADIOLIB_ERR_NONE)
        LOG_ERROR("RF95 re-init failed %s%d", radioLibErr, res);
    return res == RADIOLIB_ERR_NONE;
}

int8_t RF95Interface::clipChipOutputPower(int8_t targetDbm)
{
    if (!lora)
        return targetDbm;
    int8_t clipped = targetDbm;
#ifdef USE_RF95_RFO
    lora->checkOutputPower(targetDbm, &clipped, true);
#else
    lora->checkOutputPower(targetDbm, &clipped, false);
#endif
    return clipped;
}

int16_t RF95Interface::applyRuntimeTxPower(int8_t targetDbm)
{
    if (!lora)
        return RADIOLIB_ERR_UNKNOWN;
#ifdef USE_RF95_RFO
    return lora->setOutputPower(targetDbm, true);
#else
    return lora->setOutputPower(targetDbm);
#endif
}

void RF95Interface::clearRadioIsr()
{
    lora->clearDio0Action();
}

int16_t RF95Interface::programModemParams()
{
    // configure publicly accessible settings
    int16_t err = lora->setSpreadingFactor(sf);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("RF95 setSpreadingFactor(%u) %s%d", sf, radioLibErr, err);
        return err;
    }

    err = lora->setBandwidth(bw);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("RF95 setBandwidth(%.1f) %s%d", bw, radioLibErr, err);
        return err;
    }

    err = lora->setCodingRate(cr);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("RF95 setCodingRate(%u) %s%d", cr, radioLibErr, err);
        return err;
    }

    err = lora->setSyncWord(syncWord);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("RF95 setSyncWord %s%d", radioLibErr, err);
        return err;
    }

    err = lora->setCurrentLimit(currentLimit);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("RF95 setCurrentLimit %s%d", radioLibErr, err);
        return err;
    }

    err = lora->setPreambleLength(preambleLength);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("RF95 setPreambleLength(%u) %s%d", preambleLength, radioLibErr, err);
        return err;
    }

    err = lora->setFrequency(getFreq());
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("RF95 setFrequency(%.3f) %s%d", getFreq(), radioLibErr, err);
        return err;
    }

    limitPower(RF95_MAX_POWER);
#ifndef USE_RF95_RFO
    // PA_BOOST takes 2-17 dBm or exactly 20 dBm: RadioLib rejects 18 and 19 (CN's limit is 19)
    if (power > 17 && power < 20)
        power = 17;
#endif

    err = applyRuntimeTxPower(power);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("RF95 setOutputPower(%d) %s%d", power, radioLibErr, err);
        return err;
    }
    noteProgrammedTxPower(power);

    return RADIOLIB_ERR_NONE;
}

bool RF95Interface::reconfigure()
{
    // A readout between these calls would clear the flags they set up, or move the chip out from under them
    RadioSequence seq(this);
    RadioLibInterface::reconfigure();

    // set mode to standby - a chip that lost its state to a reset/brownout can fail here,
    // so don't let setStandby()'s assert fire before the recovery below gets a chance
    int16_t err = trySetStandby();
    if (err == RADIOLIB_ERR_NONE)
        err = programModemParams();

    if (err != RADIOLIB_ERR_NONE) {
        // A chip that fails standby or rejects parameter programming (typically WRONG_MODEM, -20) has
        // lost its runtime configuration to a chip-internal reset or brownout. Recover in place:
        // begin() reprograms the chip. Crashing here instead would reboot before MeshService persists
        // the config change that triggered us.
        RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
        LOG_ERROR("RF95 rejected modem params, chip state lost? Full re-init");
        if (!reinitChip() || (err = programModemParams()) != RADIOLIB_ERR_NONE) {
            LOG_ERROR("RF95 unrecoverable %s%d, radio down until reboot", radioLibErr, err);
            return false;
        }
        LOG_INFO("RF95 recovered after re-init");
    }

    startReceive(); // restart receiving

    return true;
}

/**
 * Add SNR data to received messages
 */
void RF95Interface::addReceiveMetadata(meshtastic_MeshPacket *mp)
{
    mp->rx_snr = lora->getSNR();
    mp->rx_rssi = lround(lora->getRSSI());
    mp->has_rx_rssi = true; // rx_rssi has explicit presence - a genuine reading must be marked present to survive encoding
    LOG_DEBUG_RADIO("Corrected frequency offset: %f", lora->getFrequencyError());
}

int16_t RF95Interface::trySetStandby()
{
    // Handle any pending interrupts before we force standby, but not a TX whose backoff timer is pending: it would start
    // here, before its delay is up, and the standby below would cut it off with its payload still in the radio
    checkNotificationExcept(TRANSMIT_DELAY_COMPLETED);

    int16_t err = lora->standby();
    if (err != RADIOLIB_ERR_NONE)
        LOG_ERROR("RF95 standby %s%d", radioLibErr, err);

    isReceiving = false; // If we were receiving, not any more
    disableInterrupt();
    completeSending(); // If we were sending, not anymore
    RadioLibInterface::setStandby();
    return err;
}

void RF95Interface::setStandby()
{
    int16_t err = trySetStandby();
    assert(err == RADIOLIB_ERR_NONE);
}

/** We override to turn on transmitter power as needed.
 */
void RF95Interface::configHardwareForSend()
{
    setTransmitEnable(true);

    RadioLibInterface::configHardwareForSend();
}

void RF95Interface::startReceive()
{
    setTransmitEnable(false);
    int16_t err = trySetStandby();
    if (err == RADIOLIB_ERR_NONE)
        err = lora->startReceive();

    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("RF95 startReceive %s%d", radioLibErr, err);
        if (maybeRecoverChipStateLoss())
            err = lora->startReceive();
    }

    if (err != RADIOLIB_ERR_NONE) {
        // No assert: leave RX off rather than reboot; periodicRadioMaintenance() re-arms it, throttled
        LOG_ERROR("RF95 RX offline %s%d", radioLibErr, err);
        rxOffline = true;
        return;
    }

    RadioLibInterface::startReceive();

    // Must be done AFTER, starting receive, because startReceive clears (possibly stale) interrupt pending register bits
    enableInterrupt(isrRxLevel0);
    checkRxDoneIrqFlag();
}

bool RF95Interface::isChannelActive()
{
    // check if we can detect a LoRa preamble on the current channel
    setTransmitEnable(false);
    int16_t result = trySetStandby(); // needed for smooth transition
    if (result == RADIOLIB_ERR_NONE) {
        result = lora->scanChannel();

        if (result == RADIOLIB_PREAMBLE_DETECTED) {
            // LOG_DEBUG("Channel is busy");
            return true;
        }
        if (result != RADIOLIB_CHANNEL_FREE)
            LOG_ERROR("RF95 isChannelActive %s%d", radioLibErr, result);
        if (result != RADIOLIB_ERR_WRONG_MODEM)
            return false;
    }

    // standby failed or the LoRa modem type is gone - the chip lost its runtime state
    maybeRecoverChipStateLoss();
    return false; // report the channel free: a recovered chip can TX, a dead one fails startSend safely
}

/** Could we send right now (i.e. either not actively receiving or transmitting)? */
bool RF95Interface::isActivelyReceiving()
{
    return lora->isReceiving();
}

bool RF95Interface::sleep()
{
    // put chipset into sleep mode. trySetStandby() and the sleep command below are one sequence: a readout landing
    // between them talks to a chip on its way down, and the standby would be undone by the arm its caller can follow
    // the readout with.
    RadioSequence seq(this);
    (void)trySetStandby(); // First cancel any active receiving/sending - going to sleep, a failure must not crash
    lora->sleep();

#if defined(RF95_POWER_EN) && (RF95_POWER_EN != RADIOLIB_NC)
    digitalWrite(RF95_POWER_EN, LOW);
#endif

#if defined(RF95_FAN_EN) && (RF95_FAN_EN != RADIOLIB_NC)
    digitalWrite(RF95_FAN_EN, 0);
#endif

    return true;
}

int16_t RF95Interface::getCurrentRSSI()
{
    float rssi = lora->getRSSI(false);
    return (int16_t)round(rssi);
}
#endif