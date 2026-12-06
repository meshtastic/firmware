#pragma once

#ifdef MESHTASTIC_INCLUDE_NICHE_GRAPHICS

#include "./PanelProfile.h"
#include "graphics/eink/Drivers/LCMEN2R13EFC1.h"

namespace NicheGraphics::Panels
{
class LCMEN213EFC1 : public PanelProfile
{
  public:
    NicheGraphics::Drivers::EInk *create() override
    {
        prePowerOn();
        SPIClass *spi = beginSpi();
        auto *driver = new NicheGraphics::Drivers::LCMEN213EFC1();
        driver->begin(spi, pinDC(), pinCS(), pinBusy(), pinReset());
        return driver;
    }
    uint8_t rotation() const override { return 3; }
};
} // namespace NicheGraphics::Panels

#endif
