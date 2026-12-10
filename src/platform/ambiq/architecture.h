#pragma once

#define ARCH_AMBIQ

//
// defaults for the Ambiq Apollo architecture
//

#ifndef HAS_BLUETOOTH
#define HAS_BLUETOOTH 1
#endif
#ifndef HAS_WIRE
#define HAS_WIRE 1
#endif
#ifndef HAS_GPS
#define HAS_GPS 1
#endif
#ifndef HAS_BUTTON
#define HAS_BUTTON 1
#endif
#ifndef HAS_TELEMETRY
#define HAS_TELEMETRY 1
#endif
#ifndef HAS_SENSOR
#define HAS_SENSOR 1
#endif
#ifndef HAS_RADIO
#define HAS_RADIO 1
#endif
#ifndef HAS_CPU_SHUTDOWN
#define HAS_CPU_SHUTDOWN 1
#endif

//
// set HW_VENDOR
//
#define HW_VENDOR meshtastic_HardwareModel_PRIVATE_HW

#ifdef __cplusplus
#include <stdint.h>
// In main-ambiq.cpp, until the core has tone()
void tone(uint8_t pin, unsigned int frequency, unsigned long duration = 0);
void noTone(uint8_t pin);
#endif

// The ARM_CM4F port of FreeRTOS has the function under its upstream name
#define xPortInIsrContext() xPortIsInsideInterrupt()
