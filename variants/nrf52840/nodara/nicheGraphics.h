#pragma once

#include "configuration.h"

#ifdef MESHTASTIC_INCLUDE_NICHE_GRAPHICS

#include "graphics/BaseUIEInkDisplay.h"
#include "graphics/eink/Panels/GDEY0213B74.h"

// The panel runs from its own LDO, which must be on before the controller is reset
class NodaraPanel : public NicheGraphics::Panels::GDEY0213B74
{
  protected:
    void prePowerOn() override
    {
        pinMode(PIN_EINK_POWER, OUTPUT);
        digitalWrite(PIN_EINK_POWER, EINK_POWER_ACTIVE);
        delay(50);
    }
};

void setupNicheGraphics() {}

NicheGraphics::BaseUIEInkDisplay *setupNicheGraphicsBaseUI()
{
    NodaraPanel panel; // SPI1 and the PIN_EINK_* pins from variant.h, rotation 3
    auto *display = new NicheGraphics::BaseUIEInkDisplay(panel.create(), panel.rotation());
    // The same limit as under EInkDynamicDisplay on this board
    display->setDisplayResilience(20);
    return display;
}

#endif
