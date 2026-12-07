#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_AIR_QUALITY_SENSOR && __has_include(<SensirionI2CSgp40.h>)

#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "Observer.h"
#include "Sgp40VocEstimator.h"
#include "TelemetrySensor.h"
#include <SensirionI2CSgp40.h>

#define SGP40_NO_ERROR 0

class SGP40Sensor : public TelemetrySensor
{
  private:
    SensirionI2CSgp40 sgp40;
    Sgp40VocEstimator estimator;

    uint32_t lastSampleMs = 0; // 0 = no sample yet
    uint32_t lastIndexMs = 0;
    uint16_t lastVocIndex = 0;

    // Sensirion's documented defaults, 50 %RH and 25 degC. The index is a ratio against the
    // device's own learned baseline, so a constant offset here largely cancels out.
    uint16_t compensationRh = 0x8000;
    uint16_t compensationT = 0x6666;

    // Saved only on a controlled reboot and used once on the next boot, so a power cut or a long
    // power-off never resumes a stale baseline (Sensirion allows resuming within 10 minutes).
    static constexpr const char *stateFileName = "/prefs/sgp40.dat";
    void loadState();
    int beforeReboot(void *unused);
    CallbackObserver<SGP40Sensor, void *> rebootObserver =
        CallbackObserver<SGP40Sensor, void *>(this, &SGP40Sensor::beforeReboot);

  public:
    SGP40Sensor();

    /// Hook for a future shared RH/T source. Nothing calls it yet: no cross-sensor reading
    /// path exists, so the defaults above stand.
    void setCompensation(float rh, float tempC)
    {
        Sgp40VocEstimator::compensationTicks(rh, tempC, &compensationRh, &compensationT);
    }
    virtual bool initDevice(TwoWire *bus, ScanI2C::FoundDevice *dev) override;
    virtual bool getMetrics(meshtastic_Telemetry *measurement) override;
    virtual int32_t runOnce() override;

    /// The MOx hotplate has to run continuously: duty-cycling it on the telemetry interval
    /// destroys the thermal equilibrium the raw signal is referenced against.
    virtual bool canSleep() override { return false; }
};

#endif
