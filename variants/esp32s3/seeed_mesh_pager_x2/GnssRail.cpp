#include "configuration.h"

#ifdef SEEED_MESHPAGER_X2

#include "DebugConfiguration.h"
#include "GpioLogic.h"
#if !MESHTASTIC_EXCLUDE_GPS
#include "gps/GPS.h"
#endif

// variant.cpp; kept apart because firmware headers and AudioBoard.h both define GpioPin.
bool x2SetGnssRail(bool on);

#if !MESHTASTIC_EXCLUDE_GPS
namespace
{
// The AG3335 main supply sits on the expander, so the GPS enable has to drive it there.
class GnssRail : public GpioPin
{
  public:
    void set(bool on) override
    {
        // The virtual pin never resends a level, so a failed write would leave the rail wrong.
        if (!x2SetGnssRail(on))
            LOG_ERROR("GNSS rail write failed, rail stays %s", on ? "off" : "on");
    }
};
GnssRail gnssRail;
} // namespace
#endif

void x2HookGnssRail()
{
#if !MESHTASTIC_EXCLUDE_GPS
    if (gps) {
        auto originalEnablePin = gps->enablePin;
        auto enablePin = new GpioVirtPin();
        new GpioUnaryTransformer(enablePin, new GpioSplitter(originalEnablePin, &gnssRail));
        gps->enablePin = enablePin;
        if (originalEnablePin->get() != GpioVirtPin::PinState::Unset)
            enablePin->set(originalEnablePin->get() == GpioVirtPin::PinState::On);
        return;
    }
#endif
    x2SetGnssRail(false); // no GPS object: don't leave the module powered
}

#endif
