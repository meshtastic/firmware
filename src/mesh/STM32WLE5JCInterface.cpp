#include "configuration.h"

#ifdef ARCH_STM32WL
#include "STM32WLE5JCInterface.h"
#include "error.h"

#ifndef STM32WLx_MAX_POWER
#define STM32WLx_MAX_POWER 22
#endif

STM32WLE5JCInterface::STM32WLE5JCInterface(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq,
                                           RADIOLIB_PIN_TYPE rst, RADIOLIB_PIN_TYPE busy)
    : SX126xInterface(hal, cs, irq, rst, busy, chip), chip(&module)
{
}

bool STM32WLE5JCInterface::init()
{
    RadioLibInterface::init();

// https://github.com/Seeed-Studio/LoRaWan-E5-Node/blob/main/Middlewares/Third_Party/SubGHz_Phy/stm32_radio_driver/radio_driver.c
#if defined(SX126X_DIO3_TCXO_VOLTAGE)
    setTCXOVoltage(SX126X_DIO3_TCXO_VOLTAGE);
#endif

    lora.setRfSwitchTable(rfswitch_pins, rfswitch_table);

    limitPower(STM32WLx_MAX_POWER);

    // RadioLib 8.0 takes the TCXO Vref off begin()'s argument list: it is a member that begin() reads.
    chip.tcxoVoltage = radioLibTcxoVoltage(tcxoVoltage);
    int res = chip.begin(loraBeginConfig());

#if defined(TCXO_OPTIONAL)
    // If a TCXO was requested but isn't actually populated (e.g. non-T RAK3172), retry on XTAL
    if (res != RADIOLIB_ERR_NONE && res != RADIOLIB_ERR_CHIP_NOT_FOUND && tcxoVoltage > 0) {
        LOG_WARN("STM32WLx init failed with TCXO Vref %fV (err %d), retrying without TCXO", tcxoVoltage, res);
        setTCXOVoltage(0);
        chip.tcxoVoltage = RadioLibTCXOVoltage_t::VoltageNone;
        res = chip.begin(loraBeginConfig());
        if (res == RADIOLIB_ERR_NONE)
            LOG_INFO("STM32WLx init success without TCXO (XTAL mode)");
    }
#endif
    LOG_INFO("STM32WLx init result %d", res);

    LOG_INFO("Frequency set to %f", getFreq());
    LOG_INFO("Bandwidth set to %f", bw);
    LOG_INFO("Power output set to %d", power);

    if (res == RADIOLIB_ERR_NONE && tcxoVoltage > 0) {
        // Standby and TX/RX fallback on STDBY_XOSC keep the TCXO powered
        // to avoid the TCXO startup time on each TX/RX transition.
        const int16_t xoscRes = lora.setStandbyXOSC(true);
        LOG_DEBUG("Keep TCXO on in standby, result: %d", xoscRes);
    }

    if (res == RADIOLIB_ERR_NONE) {
        applyTcxoStartupDelay(lora, radioLibTcxoVoltage(tcxoVoltage));
        startReceive(); // start receiving
    }

    return res == RADIOLIB_ERR_NONE;
}

#endif // ARCH_STM32WL
