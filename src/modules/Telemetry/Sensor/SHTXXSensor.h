#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR && __has_include(<SHTSensor.h>)

#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "TelemetrySensor.h"
#include <SHTSensor.h>

class SHTXXSensor : public TelemetrySensor
{
  private:
    SHTSensor sht;
    SHTSensor::SHTAccuracy accuracy{};
    bool setAccuracy(SHTSensor::SHTAccuracy newAccuracy);
    bool sts3x = false; // temperature-only STS3x at 0x4A/0x4B, which arduino-sht does not know
    bool readSts3x(float &temperature);

  public:
    SHTXXSensor();
    virtual bool getMetrics(meshtastic_Telemetry *measurement) override;
    virtual bool initDevice(TwoWire *bus, ScanI2C::FoundDevice *dev) override;
    void getSensorVariant(SHTSensor::SHTSensorType);
    const char *sensorVariant{};

    AdminMessageHandleResult handleAdminMessage(const meshtastic_MeshPacket &mp, meshtastic_AdminMessage *request,
                                                meshtastic_AdminMessage *response) override;
};

#endif