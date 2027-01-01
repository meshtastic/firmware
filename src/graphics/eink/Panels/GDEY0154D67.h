#pragma once

#ifdef MESHTASTIC_INCLUDE_NICHE_GRAPHICS

#include "./PanelProfile.h"
#include "graphics/eink/Drivers/GDEY0154D67.h"

namespace NicheGraphics::Panels
{
class GDEY0154D67 : public PanelProfile
{
  public:
    NicheGraphics::Drivers::EInk *create() override
    {
        prePowerOn();
        SPIClass *spi = beginSpi();
        auto *driver = new NicheGraphics::Drivers::GDEY0154D67();
        driver->begin(spi, pinDC(), pinCS(), pinBusy(), pinReset());
        return driver;
    }
};
} // namespace NicheGraphics::Panels

#endif
