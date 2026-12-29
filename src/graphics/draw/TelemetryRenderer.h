#pragma once

#include "modules/Telemetry/TelemetryScreen.h"
#if HAS_SCREEN && HAS_TELEMETRY_SCREEN
#include <OLEDDisplay.h>

namespace graphics
{
namespace TelemetryRenderer
{
void draw(OLEDDisplay *display, int16_t x, int16_t y, const char *title, const char *sender, uint32_t ageSecs,
          const std::vector<telemetryscreen::Row> &rows, int selected, telemetryscreen::Source source,
          telemetryscreen::Pages &pages, bool local);
} // namespace TelemetryRenderer
} // namespace graphics
#endif
