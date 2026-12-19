#pragma once
#ifndef _ACCELEROMETER_H_
#define _ACCELEROMETER_H_

#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_ACCELEROMETER

#include "../concurrency/OSThread.h"
#ifdef HAS_BMA423
#include "BMA423Sensor.h"
#endif
#ifdef HAS_BMI270
#include "BMI270Sensor.h"
#endif
#include "BMM150Sensor.h"
#include "BMX160Sensor.h"
#include "ICM20948Sensor.h"
#include "ICM42607PSensor.h"
#include "ISM330DHCXSensor.h"
#include "LIS3DHSensor.h"
#include "LSM6DS3Sensor.h"
#include "LSM6DSOXSensor.h"
#include "MPU6050Sensor.h"
#include "MPU9250Sensor.h"
#include "MotionSensor.h"
#include "QMI8658Sensor.h"

#include <memory>
#ifdef HAS_QMA6100P
#include "QMA6100PSensor.h"
#endif
#ifdef HAS_STK8XXX
#include "STK8XXXSensor.h"
#endif
#ifdef HAS_BHI260AP
#include "BHI260APSensor.h"
#endif

extern ScanI2C::DeviceAddress accelerometer_found;

class AccelerometerThread : public concurrency::OSThread
{
  private:
    std::unique_ptr<MotionSensor> sensor;
    bool isInitialised = false;

  public:
    explicit AccelerometerThread(ScanI2C::FoundDevice foundDevice) : OSThread("Accelerometer")
    {
        device = foundDevice;
        init();
    }

    explicit AccelerometerThread(ScanI2C::DeviceType type) : AccelerometerThread(ScanI2C::FoundDevice{type, accelerometer_found})
    {
    }

    void start()
    {
        init();
        setIntervalFromNow(0);
    };

    void calibrate(uint16_t forSeconds)
    {
        if (sensor) {
            sensor->calibrate(forSeconds);
        }
    }

    // True if the active sensor drives the compass heading in runOnce(). Callers must not
    // disable() the thread in this case, or the compass would freeze until the next reboot.
    bool providesHeading() const { return isInitialised && sensor && sensor->providesHeading(); }

#ifdef MESHTASTIC_INCLUDE_INKHUD
    MotionSensor *getStepSensor() const
    {
        return isInitialised && sensor->stepSource() != MotionSensor::StepSource::None ? sensor.get() : nullptr;
    }

    void setTrackingSteps(bool tracking)
    {
        auto &tracker = sensor->stepTracker();
        const bool restartPolling = tracking && !enabled;
        if (tracking && sensor->stepSource() == MotionSensor::StepSource::Hardware) {
            // Read queued totals before starting the session. If polling was stopped and no total
            // is available, the next report must establish the baseline.
            if (!sensor->syncStepCounter() && restartPolling)
                tracker.invalidateHardwareBaseline();
        }
        tracker.setTracking(tracking, Time::getMillisMonotonic());
        if (restartPolling) {
            motionStopRequested = true;
            enabled = true;
            start();
        } else if (!tracking && motionStopRequested) {
            disable();
        }
    }

    void resetStepSession()
    {
        // Apply queued hardware steps to the old session before clearing its total.
        sensor->syncStepCounter();
        sensor->stepTracker().reset(Time::getMillisMonotonic());
    }

    void setMotionPolling(bool requested)
    {
        motionStopRequested = !requested;
        if (requested && !enabled) {
            if (isInitialised)
                sensor->stepTracker().invalidateHardwareBaseline();
            enabled = true;
            start();
        } else if (!requested && !isTrackingSteps()) {
            disable();
        }
    }
#endif

  protected:
    int32_t runOnce() override
    {
        // Assume we should not keep the board awake
        canSleep = true;

        if (isInitialised) {
            const int32_t interval = sensor->runOnce();
#ifdef MESHTASTIC_INCLUDE_INKHUD
            if (isTrackingSteps() && sensor->stepSource() == MotionSensor::StepSource::Software &&
                interval > MOTION_SENSOR_CHECK_INTERVAL_MS)
                return MOTION_SENSOR_CHECK_INTERVAL_MS;
#endif
            return interval;
        }

        return MOTION_SENSOR_CHECK_INTERVAL_MS;
    }

  private:
#ifdef MESHTASTIC_INCLUDE_INKHUD
    bool motionStopRequested = false;
    bool isTrackingSteps() const { return isInitialised && sensor->stepTracker().isTracking(); }
#endif
    ScanI2C::FoundDevice device;

    void init()
    {
        if (isInitialised)
            return;

        if (device.address.port == ScanI2C::I2CPort::NO_I2C || device.address.address == 0 || device.type == ScanI2C::NONE) {
            LOG_DEBUG("AccelerometerThread Disable due to no sensors found");
            disable();
            return;
        }

        switch (device.type) {
#ifdef HAS_BMA423
        case ScanI2C::DeviceType::BMA423:
            sensor.reset(new BMA423Sensor(device));
            break;
#endif
#if __has_include(<Adafruit_MPU6050.h>)
        case ScanI2C::DeviceType::MPU6050:
            sensor.reset(new MPU6050Sensor(device));
            break;
#endif
        case ScanI2C::DeviceType::BMX160:
            sensor.reset(new BMX160Sensor(device));
            break;
#if __has_include(<Adafruit_LIS3DH.h>)
        case ScanI2C::DeviceType::LIS3DH:
        case ScanI2C::DeviceType::SC7A20:
            sensor.reset(new LIS3DHSensor(device));
            break;
#endif
#if __has_include(<Adafruit_LSM6DS3TRC.h>)
        case ScanI2C::DeviceType::LSM6DS3:
            sensor.reset(new LSM6DS3Sensor(device));
            break;
#endif
#if __has_include(<Adafruit_LSM6DSOX.h>)
        case ScanI2C::DeviceType::LSM6DSOX:
            sensor.reset(new LSM6DSOXSensor(device));
            break;
#endif
#if defined(MESHTASTIC_INCLUDE_INKHUD) && __has_include(<Adafruit_ISM330DHCX.h>)
        case ScanI2C::DeviceType::ISM330DHCX:
            sensor.reset(new ISM330DHCXSensor(device));
            break;
#endif
#ifdef HAS_STK8XXX
        case ScanI2C::DeviceType::STK8BAXX:
            sensor.reset(new STK8XXXSensor(device));
            break;
#endif
#if __has_include(<ICM_20948.h>)
        case ScanI2C::DeviceType::ICM20948:
            sensor.reset(new ICM20948Sensor(device));
            break;
#endif
        case ScanI2C::DeviceType::MPU9250:
            sensor.reset(new MPU9250Sensor(device));
            break;
#if __has_include(<ICM42670P.h>)
        case ScanI2C::DeviceType::ICM42607P:
            sensor.reset(new ICM42607PSensor(device));
            break;
#endif
#if __has_include(<DFRobot_BMM150.h>)
        case ScanI2C::DeviceType::BMM150:
            sensor.reset(new BMM150Sensor(device));
            break;
#endif
#ifdef HAS_BMI270
        case ScanI2C::DeviceType::BMI270:
            sensor.reset(new BMI270Sensor(device));
            break;
#endif
#ifdef HAS_QMA6100P
        case ScanI2C::DeviceType::QMA6100P:
            sensor.reset(new QMA6100PSensor(device));
            break;
#endif
#if __has_include(<SensorQMI8658.hpp>)
        case ScanI2C::DeviceType::QMI8658:
            sensor.reset(new QMI8658Sensor(device));
            break;
#endif
#ifdef HAS_BHI260AP
        case ScanI2C::DeviceType::BHI260AP:
            sensor.reset(new BHI260APSensor(device));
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
        LOG_DEBUG("AccelerometerThread::init %s", isInitialised ? "ok" : "failed");
    }

    // Copy constructor (not implemented / included to avoid cppcheck warnings)
    AccelerometerThread(const AccelerometerThread &other) : OSThread::OSThread("Accelerometer") { this->copy(other); }

    // Destructor (included to avoid cppcheck warnings)
    virtual ~AccelerometerThread() { clean(); }

    // Copy assignment (not implemented / included to avoid cppcheck warnings)
    AccelerometerThread &operator=(const AccelerometerThread &other)
    {
        this->copy(other);
        return *this;
    }

    // Take a very shallow copy (does not copy OSThread state nor the sensor object)
    // If for some reason this is ever used, make sure to call init() after any copy
    void copy(const AccelerometerThread &other)
    {
        if (this != &other) {
            clean();
            this->device = ScanI2C::FoundDevice(other.device.type,
                                                ScanI2C::DeviceAddress(other.device.address.port, other.device.address.address));
        }
    }

    // Cleanup resources
    void clean()
    {
        isInitialised = false;
        sensor.reset();
    }
};

#endif

#endif
