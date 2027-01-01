#pragma once
#if RADIOLIB_EXCLUDE_SX126X != 1

#include "SX126xInterface.h"

/**
 * Our adapter for SX1268 radios
 */
class SX1268Interface : public SX126xInterface
{
  public:
    virtual float getFreq() override;

    SX1268Interface(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
                    RADIOLIB_PIN_TYPE busy);

  protected:
    SX1268 chip;

    int16_t beginChip(bool useRegulatorLDO) override
    {
        // RadioLib 8.0 takes the TCXO Vref and the regulator choice off begin()'s argument list: both are
        // members that begin() reads.
        chip.tcxoVoltage = radioLibTcxoVoltage(tcxoVoltage);
        chip.useRegulatorLDO = useRegulatorLDO;
        return chip.begin(loraBeginConfig());
    }

#ifdef SX126X_NO_POWER_OPTIMIZATION_TABLE
    int16_t setOutputPowerFixedPa(int8_t txPower) override { return chip.setOutputPower(txPower, false); }
#endif
};
#endif