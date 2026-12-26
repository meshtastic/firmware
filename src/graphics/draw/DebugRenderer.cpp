#include "configuration.h"
#if HAS_SCREEN
#include "../Screen.h"
#include "DebugRenderer.h"
#include "FSCommon.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "UIRenderer.h"
#include "airtime.h"
#include "gps/RTC.h"
#include "graphics/QrEncode.h"
#include "graphics/ScreenFonts.h"
#include "graphics/SharedUIDisplay.h"
#include "graphics/TFTColorRegions.h"
#include "graphics/TFTPalette.h"
#include "graphics/TimeFormatters.h"
#include "graphics/images.h"
#include "main.h"
#include "meshUtils.h"

#if HAS_WIFI && !defined(ARCH_PORTDUINO)
#include "mesh/wifi/WiFiAPClient.h"
#include <WiFi.h>
#ifdef ARCH_ESP32
#include "mesh/wifi/WiFiAPClient.h"
#endif
#if HAS_ETHERNET && defined(ETH_SHARED_SPI)
#include "platform/esp32/SharedBusEthernet.h"
#endif
#if HAS_ETHERNET && defined(USE_CH390D)
#include "ESP32_CH390.h"
#define ETH CH390
#endif
#endif

#include <DisplayFormatters.h>
#include <RadioLibInterface.h>
#include <target_specific.h>

using namespace meshtastic;

// External variables
extern std::unique_ptr<graphics::Screen> screen;
extern NodeStatus *nodeStatus;
extern AirTime *airTime;

// External functions from Screen.cpp
extern bool heartbeat;

namespace graphics
{
namespace DebugRenderer
{

#if HAS_WIFI && !defined(ARCH_PORTDUINO)
static void drawWiFiStatus(OLEDDisplay *display, int16_t x, int16_t y, int &line)
{
    const char *wifiName = config.network.wifi_ssid;

    if (WiFi.status() != WL_CONNECTED) {
        display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, "WiFi: Not Connected");
    } else {
        display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, "WiFi: Connected");

        char rssiStr[32];
        snprintf(rssiStr, sizeof(rssiStr), "RSSI: %d", WiFi.RSSI());
        display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, rssiStr);
    }

    /*
    - WL_CONNECTED: assigned when connected to a WiFi network;
    - WL_NO_SSID_AVAIL: assigned when no SSID are available;
    - WL_CONNECT_FAILED: assigned when the connection fails for all the attempts;
    - WL_CONNECTION_LOST: assigned when the connection is lost;
    - WL_DISCONNECTED: assigned when disconnected from a network;
    - WL_IDLE_STATUS: it is a temporary status assigned when WiFi.begin() is called and remains active until the number of
    attempts expires (resulting in WL_CONNECT_FAILED) or a connection is established (resulting in WL_CONNECTED);
    - WL_SCAN_COMPLETED: assigned when the scan networks is completed;
    - WL_NO_SHIELD: assigned when no WiFi shield is present;

    */
    if (WiFi.status() == WL_CONNECTED) {
        char ipStr[64];
        snprintf(ipStr, sizeof(ipStr), "IP: %s", WiFi.localIP().toString().c_str());
        display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, ipStr);
    } else if (WiFi.status() == WL_NO_SSID_AVAIL) {
        display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, "SSID Not Found");
    } else if (WiFi.status() == WL_CONNECTION_LOST) {
        display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, "Connection Lost");
    } else if (WiFi.status() == WL_IDLE_STATUS) {
        display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, "Idle ... Reconnecting");
    } else if (WiFi.status() == WL_CONNECT_FAILED) {
        display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, "Connection Failed");
    }
#ifdef ARCH_ESP32
    else {
        // Codes:
        // https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-guides/wifi.html#wi-fi-reason-code
        display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y,
                            WiFi.disconnectReasonName(static_cast<wifi_err_reason_t>(getWifiDisconnectReason())));
    }
#else
    else {
        char statusStr[32];
        snprintf(statusStr, sizeof(statusStr), "Unknown status: %d", WiFi.status());
        display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, statusStr);
    }
#endif

    char ssidStr[64];
    snprintf(ssidStr, sizeof(ssidStr), "SSID: %s", wifiName);
    display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, ssidStr);
}
#endif

// ****************************
// * WiFi Screen              *
// ****************************
void drawFrameWiFi(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
#if HAS_WIFI && !defined(ARCH_PORTDUINO)
    display->clear();
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    display->setFont(FONT_SMALL);
    int line = 1;

    bool showEth = false;
#if defined(USE_WS5500) || defined(USE_CH390D)
    // Same condition initWifi() uses to bring WiFi up
    const bool wifiConfigured = config.network.wifi_enabled && config.network.wifi_ssid[0];
    // Prefer Ethernet when it has link or WiFi is not in use
    showEth = config.network.eth_enabled && (ETH.linkUp() || !wifiConfigured);
#endif

    // === Set Title
    const char *titleStr = showEth ? "Ethernet" : "WiFi";

    // === Header ===
    graphics::drawCommonHeader(display, x, y, titleStr);
    y += BASEUI_BELOW_HEADER_MARGIN;

    if (showEth) {
#if defined(USE_WS5500) || defined(USE_CH390D)
        const uint32_t ip = (uint32_t)ETH.localIP();
        if (!ETH.linkUp()) {
            display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, "Ethernet: No Link");
        } else {
            display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y,
                                ip ? "Ethernet: Connected" : "Ethernet: Waiting for IP");

            char linkStr[32];
            snprintf(linkStr, sizeof(linkStr), "Link: %d Mbps %s", (int)ETH.linkSpeed(), ETH.fullDuplex() ? "Full" : "Half");
            display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, linkStr);
        }
        if (ip) {
            char ipStr[64];
            snprintf(ipStr, sizeof(ipStr), "IP: %s", ETH.localIP().toString().c_str());
            display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, ipStr);
        }
        if (wifiConfigured) {
            char wifiStr[64];
            if (WiFi.status() == WL_CONNECTED)
                snprintf(wifiStr, sizeof(wifiStr), "WiFi: %s", WiFi.localIP().toString().c_str());
            else
                snprintf(wifiStr, sizeof(wifiStr), "WiFi: Not Connected");
            display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, wifiStr);
        }
#endif
    } else {
        drawWiFiStatus(display, x, y, line);
    }

    display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line++] + y, "URL: http://meshtastic.local");

    graphics::drawCommonFooter(display, x, y);

    /* Display a heartbeat pixel that blinks every time the frame is redrawn */
#ifdef SHOW_REDRAWS
    if (heartbeat)
        display->setPixel(0, 0);
    heartbeat = !heartbeat;
#endif
#endif
}

// ****************************
// * LoRa Focused Screen      *
// ****************************
void drawLoRaFocused(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    display->clear();
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    display->setFont(FONT_SMALL);
    int line = 1;

    // === Set Title
    const char *titleStr = (currentResolution == ScreenResolution::High) ? "LoRa Info" : "LoRa";

    // === Header ===
    graphics::drawCommonHeader(display, x, y, titleStr);
    y += BASEUI_BELOW_HEADER_MARGIN;

    // === First Row: Region / BLE Name ===
    graphics::UIRenderer::drawNodes(display, x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line] + 2 + y, nodeStatus, 0,
                                    true, "");

    uint8_t dmac[6];
    char shortnameble[35];
    getMacAddr(dmac);
    snprintf(screen->ourId, sizeof(screen->ourId), "%02x%02x", dmac[4], dmac[5]);
    if (currentResolution == ScreenResolution::UltraLow) {
        snprintf(shortnameble, sizeof(shortnameble), "%s", screen->ourId);
    } else {
        snprintf(shortnameble, sizeof(shortnameble), "BLE: %s", screen->ourId);
    }
    int textWidth = display->getStringWidth(shortnameble);
    int nameX = (SCREEN_WIDTH - textWidth - BASEUI_BODY_LR_MARGIN);
    display->drawString(nameX, getTextPositions(display)[line++] + y, shortnameble);

    if (!graphics::isCompactPanel(display)) {
        // === Second Row: Role ===
        auto role = DisplayFormatters::getDeviceRole(config.device.role);
        char device_role[25];
        snprintf(device_role, sizeof(device_role), "Role: %s", role);
        textWidth = display->getStringWidth(device_role);
        nameX = (SCREEN_WIDTH - textWidth) / 2;
        display->drawString(nameX, getTextPositions(display)[line++] + y, device_role);
    }

    // === Third Row: Radio Preset ===
    // For custom modem settings show the actual parameters; for presets use the preset name.
    char modeStr[16];
    if (!config.lora.use_preset) {
        snprintf(modeStr, sizeof(modeStr), "BW%u-SF%u-CR%u", static_cast<unsigned>(config.lora.bandwidth),
                 static_cast<unsigned>(config.lora.spread_factor), static_cast<unsigned>(config.lora.coding_rate));
    } else {
        strncpy(modeStr, DisplayFormatters::getModemPresetDisplayName(config.lora.modem_preset, false, true),
                sizeof(modeStr) - 1);
        modeStr[sizeof(modeStr) - 1] = '\0';
    }

    char regionradiopreset[25];
    const char *region = myRegion ? myRegion->name : NULL;
    if (region != nullptr) {
        if (currentResolution == ScreenResolution::UltraLow) {
            snprintf(regionradiopreset, sizeof(regionradiopreset), "%s", region);
        } else {
            snprintf(regionradiopreset, sizeof(regionradiopreset), "%s/%s", region, modeStr);
        }
    }
    textWidth = display->getStringWidth(regionradiopreset);
    nameX = (SCREEN_WIDTH - textWidth) / 2;
    display->drawString(nameX, getTextPositions(display)[line++] + y, regionradiopreset);

    // === Fourth Row: Frequency / ChanNum ===
    char frequencyslot[35];
    char freqStr[16];
    float freq = RadioLibInterface::instance->getFreq();
    snprintf(freqStr, sizeof(freqStr), "%.3f", freq);
    if (config.lora.channel_num == 0) {
        if (currentResolution == ScreenResolution::UltraLow) {
            snprintf(frequencyslot, sizeof(frequencyslot), "%sMHz", freqStr);
        } else {
            snprintf(frequencyslot, sizeof(frequencyslot), "Freq: %sMHz", freqStr);
        }
    } else {
        if (currentResolution == ScreenResolution::UltraLow) {
            snprintf(frequencyslot, sizeof(frequencyslot), "%sMHz (%d)", freqStr, config.lora.channel_num);
        } else {
            snprintf(frequencyslot, sizeof(frequencyslot), "Freq: %sMHz (%d)", freqStr, config.lora.channel_num);
        }
    }
    size_t len = strlen(frequencyslot);
    if (len >= 4 && strcmp(frequencyslot + len - 4, " (0)") == 0) {
        frequencyslot[len - 4] = '\0'; // Remove the last three characters
    }
    textWidth = display->getStringWidth(frequencyslot);
    nameX = (SCREEN_WIDTH - textWidth) / 2;
    display->drawString(nameX, getTextPositions(display)[line++] + y, frequencyslot);

#if !defined(OLED_TINY)
    // === Fifth Row: Channel Utilization ===
    if (!config.lora.tx_enabled) {
        const char *txdisabled = "Transmit Disabled";
        textWidth = display->getStringWidth(txdisabled);
        display->drawString((SCREEN_WIDTH - textWidth) / 2, getTextPositions(display)[line] + y, txdisabled);
    } else {

        const char *chUtil = "ChUtil:";
        char chUtilPercentage[10];
        snprintf(chUtilPercentage, sizeof(chUtilPercentage), "%2.0f%%", airTime->channelUtilizationPercent());

        int chUtil_x = (currentResolution == ScreenResolution::High) ? display->getStringWidth(chUtil) + 10
                                                                     : display->getStringWidth(chUtil) + 5;
        int chUtil_y = getTextPositions(display)[line] + 3 + y;

        int chutil_bar_width = (currentResolution == ScreenResolution::High) ? 100 : 50;
        int chutil_bar_max_fill = chutil_bar_width - 2; // Account for border
        int chutil_bar_height = (currentResolution == ScreenResolution::High) ? 12 : 7;
        int extraoffset = (currentResolution == ScreenResolution::High) ? 6 : 3;
        int chutil_percent = airTime->channelUtilizationPercent();
        const int raw_chutil_percent = chutil_percent;

        int centerofscreen = SCREEN_WIDTH / 2;
        int total_line_content_width =
            (chUtil_x + chutil_bar_width + display->getStringWidth(chUtilPercentage) + extraoffset) / 2;
        int starting_position = centerofscreen - total_line_content_width;

        display->drawString(starting_position, getTextPositions(display)[line] + y, chUtil);

        // Force 61% or higher to show a full 100% bar, text would still show related percent.
        if (chutil_percent >= 61) {
            chutil_percent = 100;
        }

        // Weighting for nonlinear segments
        float milestone1 = 25;
        float milestone2 = 40;
        float weight1 = 0.45; // Weight for 0-25%
        float weight2 = 0.35; // Weight for 25-40%
        float weight3 = 0.20; // Weight for 40-100%
        float totalWeight = weight1 + weight2 + weight3;

        int seg1 = chutil_bar_max_fill * (weight1 / totalWeight);
        int seg2 = chutil_bar_max_fill * (weight2 / totalWeight);
        int seg3 = chutil_bar_max_fill - seg1 - seg2; // Remainder absorbs rounding errors

        int fillRight = 0;

        if (chutil_percent <= milestone1) {
            fillRight = (seg1 * (chutil_percent / milestone1));
        } else if (chutil_percent <= milestone2) {
            fillRight = seg1 + (seg2 * ((chutil_percent - milestone1) / (milestone2 - milestone1)));
        } else {
            fillRight = seg1 + seg2 + (seg3 * ((chutil_percent - milestone2) / (100 - milestone2)));
        }

        // Draw outline
        display->drawRect(starting_position + chUtil_x, chUtil_y, chutil_bar_width, chutil_bar_height);

        // Fill progress
        if (fillRight > 0) {
#if GRAPHICS_TFT_COLORING_ENABLED
            uint16_t UtilizationFillColor = TFTPalette::Good;
            if (raw_chutil_percent >= 60) {
                UtilizationFillColor = TFTPalette::Bad;
            } else if (raw_chutil_percent >= 35) {
                UtilizationFillColor = TFTPalette::Medium;
            }
            setAndRegisterTFTColorRole(TFTColorRole::UtilizationFill, UtilizationFillColor, TFTPalette::Black,
                                       starting_position + chUtil_x + 1, chUtil_y + 1, fillRight, chutil_bar_height - 2);
#endif
            display->fillRect(starting_position + chUtil_x + 1, chUtil_y + 1, fillRight, chutil_bar_height - 2);
        }

        display->drawString(starting_position + chUtil_x + chutil_bar_width + extraoffset, getTextPositions(display)[line++] + y,
                            chUtilPercentage);
    }
#endif
    graphics::drawCommonFooter(display, x, y);
}

// ****************************
// *      System Screen       *
// ****************************
void drawSystemScreen(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    display->clear();
    display->setFont(FONT_SMALL);
    display->setTextAlignment(TEXT_ALIGN_LEFT);

    // === Set Title
    const char *titleStr = "System";

    // === Header ===
    graphics::drawCommonHeader(display, x, y, titleStr);
    y += BASEUI_BELOW_HEADER_MARGIN;

    // === Layout ===
    int line = 1;
    const int barHeight = 6;
    const int labelX = x + BASEUI_BODY_LR_MARGIN;
    int barsOffset = (currentResolution == ScreenResolution::High) ? 24 : 0;
#if BASEUI_EINK_LAYOUT
#ifndef T_DECK_PRO
    barsOffset -= 12;
#endif
#if defined(T5_S3_EPAPER_PRO)
    barsOffset += 60;
#endif
#endif
    int barX = x + barsOffset;
    if (currentResolution == ScreenResolution::UltraLow) {
        barX += 45;
    } else {
        barX += 40;
    }
    auto drawUsageRow = [&](const char *label, uint32_t used, uint32_t total, bool isHeap = false) {
        if (total == 0)
            return;

        int percent = (used * 100) / total;

        char combinedStr[24];
        if (currentResolution == ScreenResolution::High) {
            snprintf(combinedStr, sizeof(combinedStr), "%s%3d%%  %u/%uKB", (percent > 80) ? "! " : "", percent, used / 1024,
                     total / 1024);
        } else {
            snprintf(combinedStr, sizeof(combinedStr), "%s%3d%%", (percent > 80) ? "! " : "", percent);
        }

        int textWidth = display->getStringWidth(combinedStr);
        int labelWidth = display->getStringWidth(label);
        if (barX < BASEUI_BODY_LR_MARGIN + labelWidth) {
            barX = BASEUI_BODY_LR_MARGIN + labelWidth;
        }
        int adjustedBarWidth = SCREEN_WIDTH - barX - textWidth - 6 - BASEUI_BODY_LR_MARGIN;
        if (adjustedBarWidth < 10)
            adjustedBarWidth = 10;

        int fillWidth = (used * adjustedBarWidth) / total;

        // Label
        display->setTextAlignment(TEXT_ALIGN_LEFT);
        display->drawString(labelX, getTextPositions(display)[line] + y, label);
#if !defined(OLED_TINY)
        // Bar
        int barY = getTextPositions(display)[line] + y + (FONT_HEIGHT_SMALL - barHeight) / 2;
        display->setColor(WHITE);
        display->drawRect(barX, barY, adjustedBarWidth, barHeight);

#if GRAPHICS_TFT_COLORING_ENABLED
        uint16_t UtilizationFillColor = TFTPalette::Good;
        if (percent >= 80) {
            UtilizationFillColor = TFTPalette::Bad;
        } else if (percent >= 60) {
            UtilizationFillColor = TFTPalette::Medium;
        }
        setAndRegisterTFTColorRole(TFTColorRole::UtilizationFill, UtilizationFillColor, TFTPalette::Black, barX + 1, barY + 1,
                                   fillWidth - 1, barHeight - 2);
#endif

        display->fillRect(barX, barY, fillWidth, barHeight);
        display->setColor(WHITE);
#endif
        // Value string
        display->setTextAlignment(TEXT_ALIGN_RIGHT);
        display->drawString(SCREEN_WIDTH - BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line] + y, combinedStr);
    };

    // === Memory values ===
    uint32_t heapUsed = memGet.getHeapSize() - memGet.getFreeHeap();
    uint32_t heapTotal = memGet.getHeapSize();

    uint32_t flashUsed = 0, flashTotal = 0;
#ifdef ESP32
#ifndef T5_S3_EPAPER_PRO
    uint32_t psramUsed = memGet.getPsramSize() - memGet.getFreePsram();
    uint32_t psramTotal = memGet.getPsramSize();
#endif
    flashUsed = FSCom.usedBytes();
    flashTotal = FSCom.totalBytes();
#endif

    uint32_t sdUsed = 0, sdTotal = 0;
    bool hasSD = false;
    /*
    #ifdef HAS_SDCARD
        hasSD = SD.cardType() != CARD_NONE;
        if (hasSD) {
            sdUsed = SD.usedBytes();
            sdTotal = SD.totalBytes();
        }
    #endif
    */
    // === Draw memory rows
    drawUsageRow("Heap:", heapUsed, heapTotal, true);
#ifdef ESP32
#ifndef T5_S3_EPAPER_PRO
    if (psramUsed > 0) {
        line += 1;
        drawUsageRow("PSRAM:", psramUsed, psramTotal);
    }
#endif
    if (flashTotal > 0) {
        line += 1;
        drawUsageRow("Flash:", flashUsed, flashTotal);
    }
#endif
    if (hasSD && sdTotal > 0) {
        line += 1;
        drawUsageRow("SD:", sdUsed, sdTotal);
    }

    display->setTextAlignment(TEXT_ALIGN_LEFT);
    // System Uptime
    if (graphics::isCompactPanel(display)) {
        line += 1;
    } else {
        if (line < 2) {
            line += 1;
        }
        line += 1;
    }

    char appversionstr[35];
    char appversionstr_formatted[40];

    const char *ver = optstr(APP_VERSION);
    char verbuf[32];
    strncpy(verbuf, ver, sizeof(verbuf) - 1);
    verbuf[sizeof(verbuf) - 1] = '\0';

    char *lastDot = strrchr(verbuf, '.');

    if (currentResolution == ScreenResolution::UltraLow) {
        if (lastDot != nullptr) {
            *lastDot = '\0';
        }
        snprintf(appversionstr, sizeof(appversionstr), "Ver: %s", verbuf);
    } else {
        if (lastDot) {
            size_t prefixLen = (size_t)(lastDot - verbuf);
            snprintf(appversionstr_formatted, sizeof(appversionstr_formatted), "Ver: %.*s", (int)prefixLen, verbuf);
            strncat(appversionstr_formatted, " (", sizeof(appversionstr_formatted) - strlen(appversionstr_formatted) - 1);
            strncat(appversionstr_formatted, lastDot + 1, sizeof(appversionstr_formatted) - strlen(appversionstr_formatted) - 1);
            strncat(appversionstr_formatted, ")", sizeof(appversionstr_formatted) - strlen(appversionstr_formatted) - 1);
            strncpy(appversionstr, appversionstr_formatted, sizeof(appversionstr) - 1);
            appversionstr[sizeof(appversionstr) - 1] = '\0';
        } else {
            snprintf(appversionstr, sizeof(appversionstr), "Ver: %s", verbuf);
        }
    }
    int textWidth = display->getStringWidth(appversionstr);
    int nameX = (SCREEN_WIDTH - textWidth) / 2;

    display->drawString(nameX, getTextPositions(display)[line++] + y, appversionstr);

    if (!graphics::isCompactPanel(display) &&
        (SCREEN_HEIGHT > 64 || (SCREEN_HEIGHT <= 64 && line <= 5))) { // Only show uptime if the screen can show it
        char uptimeStr[32] = "";
        getUptimeStr(millis(), "Up: ", uptimeStr, sizeof(uptimeStr));
        textWidth = display->getStringWidth(uptimeStr);
        nameX = (SCREEN_WIDTH - textWidth) / 2;
        display->drawString(nameX, getTextPositions(display)[line++] + y, uptimeStr);
    }

    if (SCREEN_HEIGHT > 64 || (SCREEN_HEIGHT <= 64 && line <= 5)) { // Only show API state if the screen can show it
        char api_state[32] = "";
#if defined(OLED_COMPACT_UI)
        const char *connection = "None";
        if (service->api_state == service->STATE_BLE) {
            connection = "BLE";
        } else if (service->api_state == service->STATE_WIFI) {
            connection = "WiFi";
        } else if (service->api_state == service->STATE_SERIAL) {
            connection = "USB";
        } else if (service->api_state == service->STATE_PACKET) {
            connection = "Local";
        } else if (service->api_state == service->STATE_HTTP) {
            connection = "HTTP";
        } else if (service->api_state == service->STATE_ETH) {
            connection = "Eth";
        }
        snprintf(api_state, sizeof(api_state), "App: %s", connection);
#else
        const char *clientWord = nullptr;

        // Determine if narrow or wide screen
        if (currentResolution == ScreenResolution::High) {
            clientWord = "Client";
        } else {
            clientWord = "App";
        }
        snprintf(api_state, sizeof(api_state), "No %ss Connected", clientWord);

        if (service->api_state == service->STATE_BLE) {
            snprintf(api_state, sizeof(api_state), "%s Connected (BLE)", clientWord);
        } else if (service->api_state == service->STATE_WIFI) {
            snprintf(api_state, sizeof(api_state), "%s Connected (WiFi)", clientWord);
        } else if (service->api_state == service->STATE_SERIAL) {
            snprintf(api_state, sizeof(api_state), "%s Connected (Serial)", clientWord);
        } else if (service->api_state == service->STATE_PACKET) {
            snprintf(api_state, sizeof(api_state), "%s Connected (Internal)", clientWord);
        } else if (service->api_state == service->STATE_HTTP) {
            snprintf(api_state, sizeof(api_state), "%s Connected (HTTP)", clientWord);
        } else if (service->api_state == service->STATE_ETH) {
            snprintf(api_state, sizeof(api_state), "%s Connected (Ethernet)", clientWord);
        }
#endif
        if (api_state[0] != '\0') {
            display->drawString((SCREEN_WIDTH - display->getStringWidth(api_state)) / 2, getTextPositions(display)[line++] + y,
                                api_state);
        }
    }

    graphics::drawCommonFooter(display, x, y);
}

// ****************************
// * Chirpy Screen      *
// ****************************
void drawChirpy(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    display->clear();
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    display->setFont(FONT_SMALL);
    int line = 1;
    int scale = 1;
    int iconX = SCREEN_WIDTH - chirpy_width - (chirpy_width / 3);
    int iconY = (SCREEN_HEIGHT - chirpy_height) / 2;
    int textX_offset = 10;
    if (currentResolution == ScreenResolution::High) {
        textX_offset = textX_offset * 4;
        scale = 2;
        iconX = SCREEN_WIDTH - (chirpy_width * 2) - ((chirpy_width * 2) / 3);
        iconY = (SCREEN_HEIGHT - (chirpy_height * 2)) / 2;
        const int bytesPerRow = (chirpy_width + 7) / 8;

        for (int yy = 0; yy < chirpy_height; ++yy) {
            const uint8_t *rowPtr = chirpy + yy * bytesPerRow;
            for (int xx = 0; xx < chirpy_width; ++xx) {
                const uint8_t byteVal = pgm_read_byte(rowPtr + (xx >> 3));
                const uint8_t bitMask = 1U << (xx & 7); // XBM is LSB-first
                if (byteVal & bitMask) {
                    display->fillRect(iconX + xx * scale, iconY + yy * scale, scale, scale);
                }
            }
        }
    } else {
        display->drawXbm(iconX, iconY, chirpy_width, chirpy_height, chirpy);
    }

#if GRAPHICS_TFT_COLORING_ENABLED
    // Colour Chirpy on colour displays. The glyph is a filled head silhouette whose eyes are holes
    // (off pixels), so two stacked regions render the proper mascot without a second bitmap:
    //   A) whole glyph -> green body / frame / legs
    //   B) the eye band -> black face, with the eye holes turning white via the region's off-colour
    // Start the face band one column in from the head's left edge (col 6) so that edge stays green,
    // matching the green column already left on the right edge (col 31).
    graphics::registerTFTColorRegionDirect(iconX, iconY, chirpy_width * scale, chirpy_height * scale,
                                           graphics::TFTPalette::MeshtasticGreen, graphics::getThemeBodyBg());
    graphics::registerTFTColorRegionDirect(iconX + 7 * scale, iconY + 12 * scale, 24 * scale, 16 * scale,
                                           graphics::TFTPalette::Black, graphics::TFTPalette::White);
#endif

    int textX = (display->getWidth() / 2) - textX_offset - (display->getStringWidth("Hello") / 2);
    display->drawString(textX, getTextPositions(display)[line++], "Hello");
    textX = (display->getWidth() / 2) - textX_offset - (display->getStringWidth("World!") / 2);
    display->drawString(textX, getTextPositions(display)[line++], "World!");
}

// The PIN the next pairing will ask for, when it is known in advance. ESP32 replaces a random PIN as each pairing
// starts, so the link and its QR follow it; nRF52 picks a random PIN only once pairing starts, so the link omits it.
static bool getPairingPin(uint32_t *pin)
{
#if defined(ARCH_ESP32) && !defined(CONFIG_IDF_TARGET_ESP32S2) && !MESHTASTIC_EXCLUDE_BLUETOOTH
    return nimbleBluetooth && nimbleBluetooth->getPasskey(pin) && qrPairLinkCarriesPin(*pin);
#elif defined(ARCH_NRF52)
    return nrf52Bluetooth && nrf52Bluetooth->getPasskey(pin) && qrPairLinkCarriesPin(*pin);
#else
    (void)pin;
    return false;
#endif
}

bool isPairLinkAdvertised()
{
#if defined(ARCH_ESP32) && !defined(CONFIG_IDF_TARGET_ESP32S2) && !MESHTASTIC_EXCLUDE_BLUETOOTH
    return esp32BluetoothStackWanted();
#else
    return config.bluetooth.enabled;
#endif
}

void drawFrameBluetoothPair(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    display->clear();
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    display->setFont(FONT_SMALL);
    graphics::drawCommonHeader(display, x, y, "Pair");

    uint32_t pin = 0;
    const bool hasPin = getPairingPin(&pin);
    char mac[18] = "";
    uint8_t addr[6];
    if (getBluetoothAddr(addr))
        formatMacAddr(addr, mac, sizeof(mac));

    // Re-encode only when the link changes, not on every redraw
    static char cachedLink[96];
    static uint8_t modules[QR_ENCODE_BUFFER_SIZE(QR_ENCODE_MAX_VERSION)];
    static QrEncode qr;
    static bool valid = false;
    const int top = getTextPositions(display)[1] + y;
    const int availH = display->getHeight() - (top - y);
    const int availW = display->getWidth();
    const int avail = availH < availW ? availH : availW;

    char link[sizeof(cachedLink)];
    snprintf(link, sizeof(link), "meshtastic://meshtastic/connections?address=x%s", mac);
    // The PIN makes a larger symbol (version 5), which a 72x40 panel cannot fit even with a 2-module quiet zone.
    // Without it the app asks for the PIN as usual.
    if (hasPin) {
        char withPin[sizeof(link)];
        snprintf(withPin, sizeof(withPin), "%s&pin=%06u", link, (unsigned)pin);
        const uint8_t size = qrEncodeSize(withPin);
        if (size && size + 2 * 2 <= avail)
            strcpy(link, withPin);
    }
    if (!mac[0]) {
        valid = false;
        cachedLink[0] = '\0'; // Re-encode once the address is back, even if unchanged
    } else if (strcmp(link, cachedLink) != 0) {
        strcpy(cachedLink, link);
        valid = qrEncodeText(&qr, modules, link);
    }

    if (!valid) {
        display->drawString(x + BASEUI_BODY_LR_MARGIN, top, "No BLE address");
        return;
    }

    // Largest whole-pixel scale that fits below the header, with the spec's 4-module quiet zone,
    // or 2 modules (which phones still read) when 4 won't fit at one pixel per module
    int quiet = 4;
    if (avail < qr.size + 2 * quiet)
        quiet = 2;
    const int span = qr.size + 2 * quiet;
    const int scale = avail / span;
    if (scale < 1) {
        display->drawString(x + BASEUI_BODY_LR_MARGIN, top, "Screen too small");
        return;
    }
    const int qrPx = span * scale;
    const int qrX = x + (availW - qrPx) / 2;
    const int qrY = top + (availH - qrPx) / 2;

    display->setColor(WHITE);
    display->fillRect(qrX, qrY, qrPx, qrPx);
    display->setColor(BLACK);
    for (uint8_t my = 0; my < qr.size; my++)
        for (uint8_t mx = 0; mx < qr.size; mx++)
            if (qrGetModule(&qr, mx, my))
                display->fillRect(qrX + (mx + quiet) * scale, qrY + (my + quiet) * scale, scale, scale);
    display->setColor(WHITE);
#if GRAPHICS_TFT_COLORING_ENABLED
    // Keep dark-on-light whatever the theme, so phone scanners read it
    graphics::registerTFTColorRegionDirect(qrX, qrY, qrPx, qrPx, graphics::TFTPalette::White, graphics::TFTPalette::Black);
#endif
}

} // namespace DebugRenderer
} // namespace graphics
#endif
