#pragma once
#if RADIOLIB_EXCLUDE_LR2021 != 1
#include "RadioLibInterface.h"

// After TX_DONE the LR2021 waits in standby for the radio thread to restart RX, which a main-loop hold can stretch. With the
// readout task, the TX_DONE interrupt has the task restart it instead.
//
// Restarting RX after a frame is a standby and the whole RX setup again, deaf throughout, where a continuous RX is still
// listening. We keep that RX running instead, checking the chip is still in RX first.

/**
 * \brief Adapter for LR20x0 radio family. Implements common logic for child classes.
 * \tparam T RadioLib module type for LR20x0, e.g. LR2021.
 */
template <class T> class LR20x0Interface : public RadioLibInterface
{
  public:
    LR20x0Interface(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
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

#ifdef LR20X0_AGC_RESET
    bool resetAGC() override;
#endif

  protected:
    /**
     * Specific module instance
     */
    T lora;
    /// When set, the next reconfigure() leaves RX arming to the caller (used to arm only after detector map publish).
    bool deferReconfigureStartReceive = false;

    /** Chip-side re-init shared by the band-hop and recovery paths: front-end GPIOs, begin(), CRC, RF switch, RX gain */
    bool fullBegin(float freq);

    int16_t getCurrentRSSI() override;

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

    /** are we actively receiving a packet (only called during receiving state) */
    virtual bool isActivelyReceiving() override;

    /**
     * Start waiting to receive a message
     */
    virtual void startReceive() override;

    /** Arm continuous RX; returns false when the chip rejects it and leaves rxOffline set. */
    bool armReceive();

    /**
     *  We override to turn on transmitter power as needed.
     */
    virtual void configHardwareForSend() override;

    /**
     * Add SNR data to received messages
     */
    virtual void addReceiveMetadata(meshtastic_MeshPacket *mp) override;

    virtual void setStandby() override;

    // GetLoraPacketStatus's coding rate accumulates the bitwise OR of every received header's rate since reset,
    // so one frame at another rate corrupts it for the session - it even reports values DS Table 9-4 does not define.
    // The frame was already decoded on its own header's rate, so time received frames on the configured one.
    uint32_t getPacketTime(uint32_t pl, bool received) override { return computePacketTime(lora, pl, received, false); }

    // LR2021 works in both bands. 4 sub-GHz is Table 6-19's row we use; 8 on 2.4 GHz matches SX1280,
    // the other part sharing that band, so one mesh keeps one CW slot.
    uint8_t getCadSymbolCountSubGhz() const override { return 4; }
    uint8_t getCadSymbolCountWideLora() const override { return 8; }

    /** Empty the TX FIFO of anything an earlier TX left behind, then hand the packet to RadioLib */
    int16_t launchTransmit(size_t numbytes) override;

    /** Empty the RX FIFO of a frame nothing read out: RadioLib empties it only at the end of readData() */
    void discardUnreadRxFrame() override;

    /** The RX FIFO's fill level against the frame length the chip reports; true where the level cannot be read */
    bool rxFifoHoldsFrame(size_t len) override;

    /** DC-DC regulator after every begin(), LDO if the variant defines LR2021_REGULATOR_LDO. Warn-only. */
    void applyRegulator();

  private:
    /** A FIFO's fill level in bytes, from GET_TX_FIFO_LEVEL or GET_RX_FIFO_LEVEL; false on SPI failure */
    bool readFifoLevel(uint16_t cmd, uint16_t &level);

    /** lora.begin() with the PRAM load armed for right after its chip reset */
    int16_t beginChip(float freq, float tcxoVoltage);

    /** Set by sleep(): the chip slept without retention and lost its PRAM, so the next reconfigure() runs begin() */
    bool patchLostInSleep = false;

    /** Last programmed carrier; LF/HF hops use full begin() (live setOutputPower returns -706). Per radio: two may differ. */
    float lastFreqMHz = 0;

    /** Board LF PA table after begin(); HF keeps RadioLib default. Warn-only on setOutputPower miss. */
    void applyCustomLfPaTable(float freq);

    /** Point RadioLib at the board LF PA table inside 500-1000 MHz, back at its default outside it. */
    void selectLfPaTable(float freq);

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

    /** The chip's mode (stat2 bits 2..0, as the LR20X0_CHIP_MODE_* below), waiting out a passing FS; 0xFF on SPI failure */
    uint8_t readChipMode();
    static constexpr uint8_t LR20X0_CHIP_MODE_STBY_RC = 1;
    static constexpr uint8_t LR20X0_CHIP_MODE_STBY_XOSC = 2;
    static constexpr uint8_t LR20X0_CHIP_MODE_FS = 3;
    static constexpr uint8_t LR20X0_CHIP_MODE_RX = 4;
    static constexpr uint8_t LR20X0_CHIP_MODE_TX = 5;

    /** RX was armed continuous and nothing has put the chip into standby since */
    bool rxArmedContinuous = false;
    bool resumeRunningReceive() override;

    /** Recover a chip that lost its runtime state via the same full begin() the band-hop path uses */
    bool recoverChipStateLoss() override { return fullBegin(getFreq()); }
};
#endif
