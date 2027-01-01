#pragma once
#if RADIOLIB_EXCLUDE_LR11X0 != 1
#include "RadioLibInterface.h"

// The pre-TX CAD exits straight to TX when the channel is clear (CAD exit mode LBT), with the payload written before
// it, instead of a verdict read and a separate SetTx. The chip keys up with no host call, so it must drive its own RF
// switch. A busy scan leaves the chip in standby, with no CAD->RX handoff; the caller restarts RX.
#ifndef LR11X0_CAD_LBT
#ifdef LR11X0_DIO_AS_RF_SWITCH
#define LR11X0_CAD_LBT 1
#else
#define LR11X0_CAD_LBT 0
#endif
#endif
#if LR11X0_CAD_LBT && !defined(LR11X0_DIO_AS_RF_SWITCH)
#error "LR11X0_CAD_LBT needs the chip's DIOs on the RF switch"
#endif

// After TX_DONE the LR11x0 waits in standby for the radio thread to restart RX, which a main-loop hold can stretch by
// hundreds of ms. With the readout task, the TX_DONE interrupt has the task restart it instead.
//
// Restarting RX after a frame is a standby and the whole RX setup again, deaf throughout, where a continuous RX is still
// listening. We pick that RX back up instead, once the chip reports it is still in RX.

/// RadioLib's LR11x0::readData() without its ClearRxBuffer, which zeroes the next frame as continuous RX writes it (#12228).
/// RadioLib moved that clear to finishReceive() in its PR #1958: delete this once the pin includes it.
template <class T> class LR11x0NoRxClear : public T
{
  public:
    using T::T;

    int16_t readData(uint8_t *data, size_t len) override
    {
        uint8_t modem = RADIOLIB_LR11X0_PACKET_TYPE_NONE;
        int16_t state = this->getPacketType(&modem);
        RADIOLIB_ASSERT(state);
        if (modem != RADIOLIB_LR11X0_PACKET_TYPE_LORA && modem != RADIOLIB_LR11X0_PACKET_TYPE_GFSK)
            return RADIOLIB_ERR_WRONG_MODEM;

        // As RadioLib: a header error counts only without a valid header, which may be left over from the previous frame
        const uint32_t flags = this->getIrqStatus();
        const bool crcBad = (flags & RADIOLIB_LR11X0_IRQ_CRC_ERR) ||
                            ((flags & RADIOLIB_LR11X0_IRQ_HEADER_ERR) && !(flags & RADIOLIB_LR11X0_IRQ_SYNC_WORD_HEADER_VALID));

        uint8_t offset = 0; // the chip moves the buffer base on every frame
        size_t length = this->getPacketLength(true, &offset);
        if (len != 0 && len < length)
            length = len;
        state = this->readBuffer8(data, length, offset);
        RADIOLIB_ASSERT(state);

        state = this->clearIrqState(RADIOLIB_LR11X0_IRQ_ALL);
        return crcBad ? RADIOLIB_ERR_CRC_MISMATCH : state;
    }
};

/**
 * \brief Adapter for LR11x0 radio family. Implements common logic for child classes.
 * \tparam T RadioLib module type for LR11x0: SX1262, SX1268.
 */
template <class T> class LR11x0Interface : public RadioLibInterface
{
  public:
    LR11x0Interface(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
                    RADIOLIB_PIN_TYPE busy);

    /// Initialise the Driver transport hardware and software.
    /// Make sure the Driver is properly configured before calling init().
    /// \return true if initialisation succeeded.
    virtual bool init() override;

    /// Apply any radio provisioning changes
    /// Make sure the Driver is properly configured before calling init().
    /// \return true if initialisation succeeded.
    virtual bool reconfigure() override;

    /// Prepare hardware for sleep.  Call this _only_ for deep sleep, not needed for light sleep.
    virtual bool sleep() override;

    bool isIRQPending() override { return lora.getIrqFlags() != 0; }

#ifdef LR11X0_AGC_RESET
    bool resetAGC() override;
#endif

  protected:
    /**
     * Specific module instance
     */
    LR11x0NoRxClear<T> lora;

    int16_t getCurrentRSSI() override;

    /// Transceiver firmware version as (major << 8 | minor), and which LR11x0 part this is. Captured at
    /// init() from getVersionInfo(); 0 if the query failed.
    uint16_t transceiverFw = 0;
    uint8_t transceiverDevice = 0;

    /**
     * Glue functions called from ISR land
     */
    virtual void clearRadioIsr() override;

    /**
     * Enable a particular ISR callback glue function
     */
    virtual void setRadioIsr(void (*callback)()) override { lora.setIrqAction(callback); }

    /** can we detect a LoRa preamble on the current channel? */
    virtual bool isChannelActive() override;

#if LR11X0_CAD_LBT
    /** No SetTx for the packet a clear LBT scan has already put on air */
    int16_t launchTransmit(size_t numbytes) override;
    /** Id and length of the packet a clear LBT scan put on air, or 0 */
    uint32_t lbtSentId = 0;
    size_t lbtSentLen = 0;
    /** The LBT scan: true if the channel is busy; a clear one has put scanForTx on air unless the scan failed */
    bool scanThenTransmit(ChannelScanConfig_t &cfg);
    /** stageMode(TX) and startChannelScan(cfg) for the LBT scan, as raw commands; the chip must be in standby */
    int16_t startLbtScan(const ChannelScanConfig_t &cfg, size_t numbytes);
#endif

    /** are we actively receiving a packet (only called during receiving state) */
    virtual bool isActivelyReceiving() override;

    /**
     * Start waiting to receive a message
     */
    virtual void startReceive() override;

    /**
     *  We override to turn on transmitter power as needed.
     */
    virtual void configHardwareForSend() override;

    /**
     * Add SNR data to received messages
     */
    virtual void addReceiveMetadata(meshtastic_MeshPacket *mp) override;

    virtual void setStandby() override;

    uint32_t getPacketTime(uint32_t pl, bool received) override { return computePacketTime(lora, pl, received); }

    bool readRxHeaderInfo(uint8_t &cr, bool &hasCRC) override
    {
        return lora.getLoRaRxHeaderInfo(&cr, &hasCRC) == RADIOLIB_ERR_NONE;
    }

    // LR1120/LR1121 work in both bands. 4 sub-GHz is the SWSD003 table's row we use; 8 on 2.4 GHz
    // matches SX1280, the other part sharing that band, so one mesh keeps one CW slot.
    uint8_t getCadSymbolCountSubGhz() const override { return 4; }
    uint8_t getCadSymbolCountWideLora() const override { return 8; }

  private:
    /** Program all modem parameters into the chip; returns the first RadioLib error, or RADIOLIB_ERR_NONE */
    int16_t programModemParams();
    /// setOutputPower() on the PA the board needs; LR11X0_FORCE_HP_PA forces the sub-GHz high-power PA.
    int16_t applyOutputPower();

    /** Reset and re-begin() a chip that lost its runtime configuration (reset/brownout) */
    bool reinitChip();

    /** setStandby()'s body, returning the standby error instead of asserting - for callers that can recover */
    int16_t trySetStandby();

#ifdef MESHTASTIC_RX_READOUT_TASK
    bool rearmReceiveFromIsr() override;
    void rearmReceiveFromTask() override;
    bool adoptReceiveArmedFromIsr() override;
    enum RearmState : uint8_t { REARM_NONE, REARM_PENDING, REARM_ARMED, REARM_FAILED };
    volatile uint8_t rearmState = REARM_NONE;
    volatile int16_t rearmErr = 0;
#endif

    /** The chip's mode (stat2 bits 3..1, as RADIOLIB_LR11X0_STAT_2_MODE_*), waiting out a passing FS; 0xFF on failure */
    uint8_t readChipMode();

    /** RX was armed continuous and nothing has taken the chip out of it since, so it is still listening */
    bool rxArmedContinuous = false;
    bool resumeRunningReceive() override;

    /** Recover a chip that lost its runtime state: hardware-reset via begin() and reprogram */
    bool recoverChipStateLoss() override
    {
        chipSetupIncomplete = !(reinitChip() && programModemParams() == RADIOLIB_ERR_NONE);
        return !chipSetupIncomplete;
    }

    /// A recovery reset the chip but failed part of its setup (CRC, regulator, RF switch table, modem params). Every RX
    /// start retries the recovery until one succeeds, so no RX entry point arms a chip that may hear nothing.
    volatile bool chipSetupIncomplete = false; // also read by the TX_DONE interrupt

    /** Reset the chip after a frame that can have slipped its RX buffer pointer (Lora-net/SWDR001#9); at most once a
     *  minute, so a chip that keeps slipping still spends nearly all its time listening */
    bool resyncRxBuffer() override;
    uint32_t lastRxResyncMs = 0; // 0: never

    /** The RX buffer pointer cannot be trusted after such a frame (Lora-net/SWDR001#9); restarting RX, about 1 ms, puts it
     *  right. The flag can also be left over from an earlier damaged header, when the restart was not needed. */
    bool rxBufferCanSlip() override { return true; }
    bool rxDoneWithHeaderError() override { return lora.getIrqFlags() & RADIOLIB_LR11X0_IRQ_HEADER_ERR; }
    bool restartReceiveFromTask() override;

    /// The TCXO Vref that init() settled on, so reinitChip() can begin() with the same oscillator setup
    float resolvedTcxoVoltage = 0;
};
#endif