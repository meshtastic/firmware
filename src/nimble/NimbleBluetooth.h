#pragma once
#include "BluetoothCommon.h"
#include "Observer.h"

class NimbleBluetooth : BluetoothApi
{
  public:
    NimbleBluetooth();
    void setup();
    void shutdown();
    void deinit();
    void clearBonds();
    bool isActive();
    bool isConnected();
    int getRssi();
    void sendLog(const uint8_t *logMessage, size_t length);
    void startAdvertising();
    bool isDeInit = false;

  private:
    void setupService();
    // Light sleep freezes the BLE host, so a connected phone would time out mid-session.
    int preflightSleepCb(void *deepSleep) { return !deepSleep && isConnected() ? 1 : 0; }
    CallbackObserver<NimbleBluetooth, void *> preflightSleepObserver{this, &NimbleBluetooth::preflightSleepCb};
};

void setBluetoothEnable(bool enable);