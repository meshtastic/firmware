#pragma once

#include "configuration.h"

#if defined(RAK14014) || defined(HELTEC_MESH_NODE_T096) || defined(HELTEC_MESH_NODE_T1) || defined(USE_ARDUINO_GFX)
#define BASEUI_HAS_TFT_BRIGHTNESS 0
#else
#define BASEUI_HAS_TFT_BRIGHTNESS 1
#endif

// Match the existing brightness dispatch, including unsupported TFT backends.
#if !HAS_SCREEN || defined(USE_EINK)
#define BASEUI_HAS_BRIGHTNESS 0
#elif defined(ST7789_CS)
#define BASEUI_HAS_BRIGHTNESS BASEUI_HAS_TFT_BRIGHTNESS
#elif defined(USE_OLED) || defined(USE_SSD1306) || defined(USE_SH1106) || defined(USE_SH1107) || defined(USE_SPISSD1306)
#define BASEUI_HAS_BRIGHTNESS 1
#else
#define BASEUI_HAS_BRIGHTNESS 0
#endif

#if BASEUI_HAS_BRIGHTNESS && !defined(MESHTASTIC_LOCKDOWN)
#define BASEUI_HAS_IDLE_SCREEN 1
#else
#define BASEUI_HAS_IDLE_SCREEN 0
#endif
