#pragma once

#include "configuration.h"

#ifdef MESHTASTIC_INCLUDE_NICHE_GRAPHICS

#include "graphics/BaseUIEInkDisplay.h"
#include "graphics/eink/Panels/GDEQ031T10.h"

class TDeckMaxPanel : public NicheGraphics::Panels::GDEQ031T10
{
  protected:
    // EPD, SX1262 and SD share the default SPI bus and spiLock.
    SPIClass *beginSpi() override { return &SPI; }
};

void setupNicheGraphics() {}

NicheGraphics::BaseUIEInkDisplay *setupNicheGraphicsBaseUI()
{
    auto *panel = new TDeckMaxPanel();
    auto *display = new NicheGraphics::BaseUIEInkDisplay(panel->create(), panel->rotation());
    // Status display: favour FULL refreshes over long FAST streaks on this panel.
    display->setDisplayResilience(5);
    return display;
}

#endif
