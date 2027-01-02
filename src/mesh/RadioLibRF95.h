#pragma once
#if RADIOLIB_EXCLUDE_SX127X != 1
#include <RadioLib.h>

/*!
  \class RFM95

  \brief Derived class for %RFM95 modules. Overrides some methods from SX1278 due to different parameter ranges.
*/
class RadioLibRF95 : public SX1278
{
  public:
    // constructor

    /*!
      \brief Default constructor. Called from Arduino sketch when creating new LoRa instance.

      \param mod Instance of Module that will be used to communicate with the %LoRa chip.
    */
    explicit RadioLibRF95(Module *mod);

    // basic methods

    /*!
      \brief %LoRa modem initialization method. Must be called at least once from Arduino sketch to initialize the module.

      \param config Initialization configuration, as RadioLib 8.0 takes it.

      \param gain Gain of receiver LNA (low-noise amplifier). Can be set to any integer in range 1 to 6 where 1 is the highest
      gain. Set to 0 to enable automatic gain control (recommended).

      \returns \ref status_codes
    */
    int16_t begin(const ConfigLoRa_t &config, uint8_t gain = 0);

    // configuration methods

    /*!
      \brief Sets carrier frequency. Allowed values range from 868.0 MHz to 915.0 MHz.

      \param freq Carrier frequency to be set in Hz.

      \returns \ref status_codes
    */
    int16_t setFrequency(uint32_t freq) override;

    // Return true if we are actively receiving a message currently
    bool isReceiving();

    /// For debugging
    uint8_t readReg(uint8_t addr);

  protected:
    // since default current limit for SX126x/127x in updated RadioLib is 60mA
    // use the previous value
    float currentLimit = 100;
};
#endif