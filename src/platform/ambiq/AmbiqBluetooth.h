#pragma once

#include "BluetoothCommon.h"
#include <Arduino.h>

// BLE on NimBLE-Arduino, which the Ambiq core bundles with an HCI transport to the controller in the chip
class AmbiqBluetooth : BluetoothApi
{
  public:
    void setup();
    void shutdown();
    void startDisabled();
    void resumeAdvertising();
    void clearBonds();
    bool isConnected();
    int getRssi();
    void sendLog(const uint8_t *logMessage, size_t length);
};
