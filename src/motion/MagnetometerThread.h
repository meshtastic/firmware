#pragma once
#ifndef _MAGNETOMETER_THREAD_H_
#define _MAGNETOMETER_THREAD_H_

#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_MAGNETOMETER

#include "../concurrency/OSThread.h"
#include "BMM150Sensor.h"
#include "BMM350Sensor.h"
#include "IIS2MDCTRSensor.h"
#include "MMC5983MASensor.h"
#include "MotionSensor.h"
#include "QMC6309Sensor.h"

#include <memory>

extern ScanI2C::DeviceAddress magnetometer_found;

class MagnetometerThread : public concurrency::OSThread
{
  private:
    std::unique_ptr<MotionSensor> sensor;
    ScanI2C::FoundDevice device;
    bool isInitialised = false;

  public:
    explicit MagnetometerThread(ScanI2C::FoundDevice foundDevice) : OSThread("Magnetometer")
    {
        device = foundDevice;
        init();
    }

    explicit MagnetometerThread(ScanI2C::DeviceType type) : MagnetometerThread(ScanI2C::FoundDevice{type, magnetometer_found}) {}

    void start()
    {
        init();
        setIntervalFromNow(0);
    };

    void calibrate(uint16_t forSeconds)
    {
        if (sensor) {
            sensor->calibrate(forSeconds);
            setIntervalFromNow(0);
        }
    }

  protected:
    int32_t runOnce() override
    {
        canSleep = true;

        if (isInitialised)
            return sensor->runOnce();

        return MOTION_SENSOR_CHECK_INTERVAL_MS;
    }

  private:
    void init()
    {
        if (isInitialised) {
            return;
        }

        if (device.address.port == ScanI2C::I2CPort::NO_I2C || device.address.address == 0 || device.type == ScanI2C::NONE) {
            LOG_DEBUG("MagnetometerThread Disable due to no sensors found");
            disable();
            return;
        }

        switch (device.type) {
#if __has_include(<SparkFun_MMC5983MA_Arduino_Library.h>)
        case ScanI2C::DeviceType::MMC5983MA:
            sensor.reset(new MMC5983MASensor(device));
            break;
#endif
#if __has_include(<SensorQMC6309.hpp>)
        case ScanI2C::DeviceType::QMC6309:
            sensor.reset(new QMC6309Sensor(device));
            break;
#endif
#if __has_include(<DFRobot_BMM350.h>)
        case ScanI2C::DeviceType::BMM350:
            sensor.reset(new BMM350Sensor(device));
            break;
#endif
#if __has_include(<DFRobot_BMM150.h>) && !MESHTASTIC_EXCLUDE_ACCELEROMETER // keeps the driver out of plain ESP32 builds
        case ScanI2C::DeviceType::BMM150:
            sensor.reset(new BMM150Sensor(device));
            break;
#endif
#if !defined(ARCH_STM32WL) && !MESHTASTIC_EXCLUDE_I2C
        case ScanI2C::DeviceType::IIS2MDCTR:
            sensor.reset(new IIS2MDCTRSensor(device));
            break;
#endif
        default:
            disable();
            return;
        }

        isInitialised = sensor->init();
        if (!isInitialised) {
            clean();
        }
        LOG_DEBUG("MagnetometerThread::init %s", isInitialised ? "ok" : "failed");
    }

    MagnetometerThread(const MagnetometerThread &other) : OSThread::OSThread("Magnetometer") { this->copy(other); }

    virtual ~MagnetometerThread() { clean(); }

    MagnetometerThread &operator=(const MagnetometerThread &other)
    {
        this->copy(other);
        return *this;
    }

    void copy(const MagnetometerThread &other)
    {
        if (this != &other) {
            clean();
            this->device = ScanI2C::FoundDevice(other.device.type,
                                                ScanI2C::DeviceAddress(other.device.address.port, other.device.address.address));
        }
    }

    void clean()
    {
        isInitialised = false;
        sensor.reset();
    }
};

#endif

#endif
