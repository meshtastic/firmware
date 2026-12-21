#pragma once

#include <Arduino.h>

// Functions that are unique to particular target types (esp32, bare, nrf52 etc...)

// Enable/disable bluetooth.
void setBluetoothEnable(bool enable);

void getMacAddr(uint8_t *dmac);

// Fill addr (6 bytes, most significant first) with the address the BLE stack advertises on; false if unknown here.
bool getBluetoothAddr(uint8_t *addr);

#if defined(ARCH_ESP32) && !defined(CONFIG_IDF_TARGET_ESP32S2) && !MESHTASTIC_EXCLUDE_BLUETOOTH
// Whether setBluetoothEnable(true) brings NimBLE up this boot; false once WiFi has the radio
bool esp32BluetoothStackWanted();
#endif

// Fill deviceId (a caller-zeroed 16-byte buffer) with a stable silicon/factory id; return true, or
// false (buffer untouched) if none exists here. Writes only leading bytes. Per-arch: src/platform/<arch>/.
bool getDeviceId(uint8_t *deviceId);
