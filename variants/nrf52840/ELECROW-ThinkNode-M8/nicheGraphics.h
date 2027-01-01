#pragma once

#include "configuration.h"

#ifdef MESHTASTIC_INCLUDE_NICHE_GRAPHICS

#include "graphics/BaseUIEInkDisplay.h"
#include "graphics/eink/Panels/GDEY0154D67.h"

void setupNicheGraphics() {}

NicheGraphics::BaseUIEInkDisplay *setupNicheGraphicsBaseUI()
{
    NicheGraphics::Panels::GDEY0154D67 panel; // SPI1 and the PIN_EINK_* pins from variant.h
    auto *display = new NicheGraphics::BaseUIEInkDisplay(panel.create(), panel.rotation());
    // The same limit as under EInkDynamicDisplay on this board
    display->setDisplayResilience(20);
    return display;
}

#endif
