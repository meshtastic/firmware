#include "UptimeClock.h"
#include "configuration.h"
#if HAS_WIFI
#include "NodeDB.h"
#include "concurrency/Periodic.h"
#include "gps/RTC.h"
#include "mesh/wifi/WiFiAPClient.h"

#include "main.h"
#include "mesh/api/WiFiServerAPI.h"
#include "target_specific.h"
#include <WiFi.h>

#if HAS_ETHERNET && defined(ARCH_ESP32)
#include <ETH.h>
#include <SPI.h>
#endif // HAS_ETHERNET

#if HAS_ETHERNET && defined(ETH_SHARED_SPI)
#include "platform/esp32/SharedBusEthernet.h"
#endif

#if HAS_ETHERNET && defined(USE_CH390D)
#include "ESP32_CH390.h"
#include "hal/spi_types.h"
#define ETH CH390
#endif // HAS_ETHERNET

#include <WiFiUdp.h>
#ifdef ARCH_ESP32
#if !MESHTASTIC_EXCLUDE_WEBSERVER
#include "mesh/http/WebServer.h"
#endif
#include <ESPmDNS.h>
#include <esp_wifi.h>
static void WiFiEvent(WiFiEvent_t event);
#elif defined(ARCH_RP2040)
#include <FreeRTOS.h>
#include <SimpleMDNS.h>
#include <atomic>
#include <task.h>
#endif

#include "Throttle.h"
#ifndef DISABLE_NTP
#include <NTPClient.h>
#endif

using namespace concurrency;

// NTP
WiFiUDP ntpUDP;

#ifndef DISABLE_NTP
NTPClient timeClient(ntpUDP, config.network.ntp_server);
#endif

uint8_t wifiDisconnectReason = 0;

// Stores our hostname
char ourHost[16];

// To replace blocking wifi connect delay with a non-blocking sleep
static unsigned long wifiReconnectStartMillis = 0;
static bool wifiReconnectPending = false;

bool APStartupComplete = 0;

unsigned long lastrun_ntp = 0;

bool needReconnect = true;   // If we create our reconnector, run it once at the beginning
bool isReconnecting = false; // If we are currently reconnecting

#ifdef ARCH_RP2040
// On the CYW43 under FreeRTOS even WiFi.beginNoBlock() holds the caller for several seconds (up to the WiFi timeout,
// 15 s); from the main loop that trips the 8 s hardware watchdog. Join from a short-lived task and poll for the link.
// Pinned to core 0: the CYW43 shim is written for the core-0 LWIP thread and its core assertions are NDEBUG-only.
// The claim is load/store only - ARMv6-M has no LDREX, so an exchange() would call libatomic.
static std::atomic<bool> wifiJoinRunning{false};
static uint32_t wifiJoinStartMillis = 0; // 0 = nothing in flight
// The task's own copy of the credentials, taken on the main loop where AdminModule writes config.network.
// Only written while no join holds the claim.
static char wifiJoinSsid[sizeof(config.network.wifi_ssid)];
static char wifiJoinPsk[sizeof(config.network.wifi_psk)];

static void wifiJoinTaskFn(void *)
{
    WiFi.beginNoBlock(wifiJoinSsid, wifiJoinPsk[0] ? wifiJoinPsk : NULL);
    wifiJoinRunning.store(false, std::memory_order_release);
    vTaskDelete(NULL);
}

static bool startWifiJoin()
{
    if (wifiJoinRunning.load(std::memory_order_acquire))
        return true; // previous join still in progress
    strncpy(wifiJoinSsid, config.network.wifi_ssid, sizeof(wifiJoinSsid) - 1);
    strncpy(wifiJoinPsk, config.network.wifi_psk, sizeof(wifiJoinPsk) - 1);
    wifiJoinRunning.store(true, std::memory_order_relaxed);
    uint32_t startedAt = millis();
    wifiJoinStartMillis = startedAt == 0 ? 1 : startedAt;
    if (xTaskCreateAffinitySet(wifiJoinTaskFn, "wifijoin", 1536, NULL, uxTaskPriorityGet(NULL), 1u << 0, NULL) != pdPASS) {
        LOG_ERROR("Could not start WiFi join task");
        wifiJoinRunning.store(false, std::memory_order_relaxed);
        wifiJoinStartMillis = 0;
        return false;
    }
    return true;
}
#endif
#if defined(USE_WS5500) || defined(USE_CH390D)
static volatile bool ethNetworkConnectedPending = false;
#endif

WiFiUDP syslogClient;
meshtastic::Syslog syslog(syslogClient);

Periodic *wifiReconnect;

#if defined(USE_WS5500) || defined(USE_CH390D)
static void onNetworkConnected();
static uint32_t lastEthIP = 0;
static int32_t ethNetworkConnectedPoll()
{
    if (ethNetworkConnectedPending) {
        ethNetworkConnectedPending = false;
        uint32_t ip = (uint32_t)ETH.localIP();
        bool ipChanged = APStartupComplete && ip != 0 && ip != lastEthIP;
        onNetworkConnected();
        if (ipChanged) {
            LOG_INFO("Ethernet IP changed (%u.%u.%u.%u), restarting mDNS", ip & 0xff, (ip >> 8) & 0xff, (ip >> 16) & 0xff,
                     (ip >> 24) & 0xff);
            MDNS.end();
            if (MDNS.begin("Meshtastic")) {
                MDNS.addService("meshtastic", "tcp", SERVER_API_DEFAULT_PORT);
                MDNS.addServiceTxt("meshtastic", "tcp", "shortname", String(owner.short_name));
                MDNS.addServiceTxt("meshtastic", "tcp", "id", String(nodeDB->getNodeId().c_str()));
                MDNS.addServiceTxt("meshtastic", "tcp", "pio_env", optstr(APP_ENV));
            }
        }
        if (ip != 0)
            lastEthIP = ip;
    }
    return 500;
}
#endif

#if defined(USE_WS5500) || defined(USE_CH390D)
// Needs the netif, so only valid after ETH.begin(). Failures fall back to DHCP
static void applyEthStaticIp()
{
    if (config.network.address_mode != meshtastic_Config_NetworkConfig_AddressMode_STATIC)
        return;

    if (config.network.ipv4_config.ip == 0)
        LOG_WARN("Static address mode but no IP configured, using DHCP");
    else if (!ETH.config(config.network.ipv4_config.ip, config.network.ipv4_config.gateway, config.network.ipv4_config.subnet,
                         config.network.ipv4_config.dns))
        LOG_ERROR("Failed to apply static IP to Ethernet, using DHCP");
}
#endif

#ifdef USE_WS5500
// Startup Ethernet
bool initEthernet()
{
    if (!config.network.eth_enabled)
        return false;

    // Register before begin(): static config can fire ETH_GOT_IP immediately
    WiFi.onEvent(WiFiEvent);

#ifdef ETH_SHARED_SPI
    // SharedBusEthernet takes spiLock around every W5500 transfer; Arduino's ETH cannot.
    if (!ETH.begin())
        return false;
#else
    if (!ETH.begin(ETH_PHY_W5500, 1, ETH_CS_PIN, ETH_INT_PIN, ETH_RST_PIN, SPI3_HOST, ETH_SCLK_PIN, ETH_MISO_PIN, ETH_MOSI_PIN))
        return false;
#endif

    applyEthStaticIp();
#if !MESHTASTIC_EXCLUDE_WEBSERVER
    createSSLCert(); // For WebServer
#endif
    new concurrency::Periodic("EthConnect", ethNetworkConnectedPoll);
    return true;
}
#endif

#ifdef USE_CH390D
// Startup Ethernet
bool initEthernet()
{
    if (!config.network.eth_enabled)
        return false;

    // Configure CH390
    ch390_config_t ch390_conf = CH390_DEFAULT_CONFIG();
    ch390_conf.spi_host = SPI3_HOST;
    ch390_conf.spi_cs_gpio = ETH_CS_PIN;
    ch390_conf.spi_sck_gpio = ETH_SCLK_PIN;
    ch390_conf.spi_mosi_gpio = ETH_MOSI_PIN;
    ch390_conf.spi_miso_gpio = ETH_MISO_PIN;
    ch390_conf.int_gpio = ETH_INT_PIN;
#ifdef ETH_RST_PIN
    ch390_conf.reset_gpio = ETH_RST_PIN;
#else
    ch390_conf.reset_gpio = -1;
#endif
    ch390_conf.spi_clock_mhz = 20;

    // Register before begin(): static config can fire ETH_GOT_IP immediately
    WiFi.onEvent(WiFiEvent);

    if (!ETH.begin(ch390_conf))
        return false;

    applyEthStaticIp();
#if !MESHTASTIC_EXCLUDE_WEBSERVER
    createSSLCert(); // For WebServer
#endif
    new concurrency::Periodic("EthConnect", ethNetworkConnectedPoll);
    return true;
}
#endif

static void onNetworkConnected()
{
    if (!APStartupComplete) {
        // Start web server
        LOG_INFO("Start network services");

        // start mdns
        if (!MDNS.begin("Meshtastic")) {
            LOG_ERROR("mDNS setup failed");
        } else {
            LOG_INFO("mDNS Host: Meshtastic.local");
            MDNS.addService("meshtastic", "tcp", SERVER_API_DEFAULT_PORT);
// ESPmDNS (ESP32) and SimpleMDNS (RP2040) have slightly different APIs for adding TXT records
#ifdef ARCH_ESP32
            MDNS.addServiceTxt("meshtastic", "tcp", "shortname", String(owner.short_name));
            MDNS.addServiceTxt("meshtastic", "tcp", "id", String(nodeDB->getNodeId().c_str()));
            MDNS.addServiceTxt("meshtastic", "tcp", "pio_env", optstr(APP_ENV));
            // ESP32 prints obtained IP address in WiFiEvent
#elif defined(ARCH_RP2040)
            MDNS.addServiceTxt("meshtastic", "shortname", owner.short_name);
            MDNS.addServiceTxt("meshtastic", "id", nodeDB->getNodeId().c_str());
            MDNS.addServiceTxt("meshtastic", "pio_env", optstr(APP_ENV));
            LOG_INFO("Obtained IP address: %s", WiFi.localIP().toString().c_str());
#endif
        }

#ifndef DISABLE_NTP
        LOG_INFO("Start NTP time client");
        timeClient.begin();
        timeClient.setUpdateInterval(60 * 60); // Update once an hour
#endif

        if (config.network.rsyslog_server[0]) {
            LOG_INFO("Start Syslog client");
            // Defaults
            int serverPort = 514;
            const char *serverAddr = config.network.rsyslog_server;
            String server = String(serverAddr);
            int delimIndex = server.indexOf(':');
            if (delimIndex > 0) {
                String port = server.substring(delimIndex + 1, server.length());
                server[delimIndex] = 0;
                serverPort = port.toInt();
                serverAddr = server.c_str();
            }
            syslog.server(serverAddr, serverPort);
            syslog.deviceHostname(getDeviceName());
            syslog.appName("Meshtastic");
            syslog.defaultPriority(LOGLEVEL_USER);
            syslog.enable();
        }

#if defined(ARCH_ESP32) && !MESHTASTIC_EXCLUDE_WEBSERVER
        if (config.display.displaymode != meshtastic_Config_DisplayConfig_DisplayMode_COLOR) {
            initWebServer();
        }
#endif
#if !MESHTASTIC_EXCLUDE_SOCKETAPI
        if (config.display.displaymode != meshtastic_Config_DisplayConfig_DisplayMode_COLOR) {
            initApiServer();
        }
#endif
        APStartupComplete = true;
    }

#if HAS_UDP_MULTICAST
    if (udpHandler && config.network.enabled_protocols & meshtastic_Config_NetworkConfig_ProtocolFlags_UDP_BROADCAST) {
        udpHandler->start();
    }
#endif
}

static int32_t reconnectWiFi()
{
    const char *wifiName = config.network.wifi_ssid;
    const char *wifiPsw = config.network.wifi_psk;

    if (config.network.wifi_enabled && needReconnect) {

        if (!*wifiPsw) // Treat empty password as no password
            wifiPsw = NULL;

        needReconnect = false;
        isReconnecting = true;

        // Make sure we clear old connection credentials
#ifdef ARCH_ESP32
        WiFi.disconnect(false, true);
#elif defined(ARCH_RP2040)
        WiFi.disconnect(false);
#endif
        LOG_INFO("Reconnecting to WiFi access point %s", wifiName);

        // Start the non-blocking wait for 5 seconds. 0 is this field's "not armed", so never store it as a time.
        uint32_t startedAt = millis();
        wifiReconnectStartMillis = startedAt == 0 ? 1 : startedAt;
        wifiReconnectPending = true;
        // Do not attempt to connect yet, wait for the next invocation
        return 5000; // Schedule next check soon
    }

    // Check if we are ready to proceed with the WiFi connection after the 5s wait
    if (wifiReconnectPending) {
        if (millis() - wifiReconnectStartMillis >= 5000) {
            if (!WiFi.isConnected()) {
#ifdef CONFIG_IDF_TARGET_ESP32C3
                WiFi.mode(WIFI_MODE_NULL);
                WiFi.useStaticBuffers(true);
                WiFi.mode(WIFI_STA);
#endif
#ifdef ARCH_RP2040
                startWifiJoin();
#else
                WiFi.begin(wifiName, wifiPsw);
#endif
            }
            isReconnecting = false;
            wifiReconnectPending = false;
        } else {
            // Still waiting for 5s to elapse
            return 100; // Check again soon
        }
    }

#ifndef DISABLE_NTP
    if (WiFi.isConnected() && (!Throttle::isWithinTimespanMs(lastrun_ntp, 43200000) || (lastrun_ntp == 0))) { // every 12 hours
        LOG_DEBUG("Update NTP time from %s", config.network.ntp_server);
        if (timeClient.forceUpdate()) {
            LOG_DEBUG("NTP success - set RTCQualityNTP if needed");

            struct timeval tv;
            tv.tv_sec = timeClient.getEpochTime();
            tv.tv_usec = 0;

            perhapsSetRTC(RTCQualityNTP, &tv);
            lastrun_ntp = Time::skipZero(Time::getMillis());
        } else {
            LOG_DEBUG("NTP Update failed");
        }
    }
#endif

    if (config.network.wifi_enabled && !WiFi.isConnected()) {
#ifdef ARCH_RP2040 // (ESP32 handles this in WiFiEvent)
        // CYW43::begin() can wait on the link past its own timeout with no deadline, never releasing the claim.
        if (wifiJoinStartMillis != 0 && wifiJoinRunning.load(std::memory_order_relaxed) &&
            Throttle::hasElapsed(wifiJoinStartMillis, 60000)) {
            LOG_ERROR("WiFi join stuck in the driver for 60 s, reboot to recover");
            wifiJoinStartMillis = 0; // say it once
            uint32_t rebootAt = millis() + 5000;
            rebootAtMsec = rebootAt == 0 ? 1 : rebootAt;
        }

        // Lost the link, or a join that has not come up within 30 s: start the join over once the join task is done.
        // 0 means not armed, and Throttle::hasElapsed() leaves that test to the caller.
        needReconnect = !wifiJoinRunning.load(std::memory_order_acquire) &&
                        (APStartupComplete || (!isReconnecting && wifiReconnectStartMillis != 0 &&
                                               Throttle::hasElapsed(wifiReconnectStartMillis, 30000)));
#endif
        return 1000; // check once per second
    } else {
        onNetworkConnected(); // will only do anything once (guarded by APStartupComplete)
#ifndef DISABLE_NTP
        if (lastrun_ntp == 0)
            return 5000; // NTP not yet synced, retry sooner
#endif
        return 300000; // every 5 minutes
    }
}

bool isWifiAvailable()
{

    if (config.network.wifi_enabled && (config.network.wifi_ssid[0])) {
        return true;
#if defined(USE_WS5500) || defined(USE_CH390D)
    } else if (config.network.eth_enabled) {
        return true;
#endif
#ifndef ARCH_PORTDUINO
    } else if (WiFi.status() == WL_CONNECTED) {
        // it's likely we have wifi now, but user intends to turn it off in config!
        return true;
#endif
    } else {
        return false;
    }
}

// Disable WiFi
void deinitWifi()
{
    LOG_INFO("WiFi deinit");

    if (isWifiAvailable()) {
#ifdef ARCH_ESP32
        WiFi.disconnect(true, false);
#elif defined(ARCH_RP2040)
        WiFi.disconnect(true);
#endif
        WiFi.mode(WIFI_OFF);
        LOG_INFO("WiFi Turned Off");
        // WiFi.printDiag(Serial);
    }
}

// Startup WiFi
bool initWifi()
{
    if (config.network.wifi_enabled && config.network.wifi_ssid[0]) {

        const char *wifiName = config.network.wifi_ssid;
        const char *wifiPsw = config.network.wifi_psk;

#ifndef ARCH_RP2040
        WiFi.persistent(false); // Disable flash storage for WiFi credentials
#endif
        if (!*wifiPsw) // Treat empty password as no password
            wifiPsw = NULL;

        if (*wifiName) {
            uint8_t dmac[6];
            getMacAddr(dmac);
            snprintf(ourHost, sizeof(ourHost), "Meshtastic-%02x%02x", dmac[4], dmac[5]);

            WiFi.mode(WIFI_STA);
            WiFi.setHostname(ourHost);

            if (config.network.address_mode == meshtastic_Config_NetworkConfig_AddressMode_STATIC &&
                config.network.ipv4_config.ip != 0) {
#ifdef ARCH_ESP32
                WiFi.config(config.network.ipv4_config.ip, config.network.ipv4_config.gateway, config.network.ipv4_config.subnet,
                            config.network.ipv4_config.dns);
#elif defined(ARCH_RP2040)
                WiFi.config(config.network.ipv4_config.ip, config.network.ipv4_config.dns, config.network.ipv4_config.gateway,
                            config.network.ipv4_config.subnet);
#endif
            }
#ifdef ARCH_ESP32
            // Register WiFi event handler BEFORE createSSLCert() to prevent race condition:
            // Without this, WiFi can auto-reconnect during cert generation and fire GOT_IP
            // before the handler is registered, causing onNetworkConnected() to never run.
            WiFi.onEvent(WiFiEvent);
            WiFi.setAutoReconnect(true);
            WiFi.setSleep(false);

            // This is needed to improve performance.
            esp_wifi_set_ps(WIFI_PS_NONE); // Disable radio power saving

            // The default fast scan joins the first AP found for the SSID scanning up from channel 1, ignoring signal.
            // Scan every channel so that, where several APs share the SSID, the node joins the strongest one.
            WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
            WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);

            WiFi.onEvent(
                [](WiFiEvent_t event, WiFiEventInfo_t info) {
                    LOG_WARN("WiFi lost connection. Reason: %d", info.wifi_sta_disconnected.reason);

                    /*
                        If we are disconnected from the AP for some reason,
                        save the error code.

                        For a reference to the codes:
                            https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-guides/wifi.html#wi-fi-reason-code
                    */
                    wifiDisconnectReason = info.wifi_sta_disconnected.reason;
                },
                WiFiEvent_t::ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
#endif

#ifndef ARCH_RP2040
#if !MESHTASTIC_EXCLUDE_WEBSERVER
            createSSLCert(); // For WebServer - called after WiFi.onEvent() to avoid race condition
#endif
#endif
            LOG_DEBUG("JOINING WIFI soon: ssid=%s", wifiName);
            wifiReconnect = new Periodic("WifiConnect", reconnectWiFi);
        }
        return true;
    } else {
        LOG_INFO("Not using WIFI");
        return false;
    }
}

#ifdef ARCH_ESP32
#if ESP_ARDUINO_VERSION <= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
// Most of the next 12 lines of code are adapted from espressif/arduino-esp32
// Licensed under the GNU Lesser General Public License v2.1
// https://github.com/espressif/arduino-esp32/blob/1f038677eb2eaf5e9ca6b6074486803c15468bed/libraries/WiFi/src/WiFiSTA.cpp#L755
esp_netif_t *get_esp_interface_netif(esp_interface_t interface);
IPv6Address GlobalIPv6()
{
    esp_ip6_addr_t addr;
    if (WiFiGenericClass::getMode() == WIFI_MODE_NULL) {
        return IPv6Address();
    }
    if (esp_netif_get_ip6_global(get_esp_interface_netif(ESP_IF_WIFI_STA), &addr)) {
        return IPv6Address();
    }
    return IPv6Address(addr.addr);
}
#endif
// Called by the Espressif SDK to
static void WiFiEvent(WiFiEvent_t event)
{
    LOG_DEBUG("Network-Event %d: ", event);

    switch (event) {
    case ARDUINO_EVENT_WIFI_READY:
        LOG_INFO("WiFi interface ready");
        break;
    case ARDUINO_EVENT_WIFI_SCAN_DONE:
        LOG_INFO("Completed scan for access points");
        break;
    case ARDUINO_EVENT_WIFI_STA_START:
        LOG_INFO("WiFi station started");
        break;
    case ARDUINO_EVENT_WIFI_STA_STOP:
        LOG_INFO("WiFi station stopped");
        syslog.disable();
        break;
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
        LOG_INFO("Connected to access point");
        if (config.network.ipv6_enabled) {
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
            if (!WiFi.enableIPv6()) {
                LOG_WARN("Failed to enable IPv6");
            }
#else
            if (!WiFi.enableIpV6()) {
                LOG_WARN("Failed to enable IPv6");
            }
#endif
        }
#ifdef WIFI_LED
        digitalWrite(WIFI_LED, LOW ^ WIFI_STATE_ON);
#endif
        break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
        LOG_INFO("Disconnected from WiFi access point");
#ifdef WIFI_LED
        digitalWrite(WIFI_LED, HIGH ^ WIFI_STATE_ON);
#endif
#if HAS_UDP_MULTICAST
        if (udpHandler) {
            udpHandler->stop();
        }
#endif
        if (!isReconnecting) {
            WiFi.disconnect(false, true);
            syslog.disable();
            needReconnect = true;
            wifiReconnect->setIntervalFromNow(1000);
        }
        break;
    case ARDUINO_EVENT_WIFI_STA_AUTHMODE_CHANGE:
        LOG_INFO("AP auth mode changed");
        break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
        LOG_INFO("Obtained IP address: %s", WiFi.localIP().toString().c_str());
        onNetworkConnected();
        break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP6:
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
        LOG_INFO("Obtained Local IP6 address: %s", WiFi.linkLocalIPv6().toString().c_str());
        LOG_INFO("Obtained GlobalIP6 address: %s", WiFi.globalIPv6().toString().c_str());
#else
        LOG_INFO("Obtained Local IP6 address: %s", WiFi.localIPv6().toString().c_str());
        LOG_INFO("Obtained GlobalIP6 address: %s", GlobalIPv6().toString().c_str());
#endif
        break;
    case ARDUINO_EVENT_WIFI_STA_LOST_IP:
        LOG_INFO("Lost IP address, reset to 0");
#if HAS_UDP_MULTICAST
        if (udpHandler) {
            udpHandler->stop();
        }
#endif
        if (!isReconnecting) {
            WiFi.disconnect(false, true);
            syslog.disable();
            needReconnect = true;
            wifiReconnect->setIntervalFromNow(1000);
        }
        break;
    case ARDUINO_EVENT_WPS_ER_SUCCESS:
        LOG_INFO("WPS: succeeded in enrollee mode");
        break;
    case ARDUINO_EVENT_WPS_ER_FAILED:
        LOG_INFO("WPS: failed in enrollee mode");
        break;
    case ARDUINO_EVENT_WPS_ER_TIMEOUT:
        LOG_INFO("WPS: timeout in enrollee mode");
        break;
    case ARDUINO_EVENT_WPS_ER_PIN:
        LOG_INFO("WPS: pin code in enrollee mode");
        break;
    case ARDUINO_EVENT_WPS_ER_PBC_OVERLAP:
        LOG_INFO("WPS: push button overlap in enrollee mode");
        break;
    case ARDUINO_EVENT_WIFI_AP_START:
        LOG_INFO("WiFi access point started");
#ifdef WIFI_LED
        digitalWrite(WIFI_LED, LOW ^ WIFI_STATE_ON);
#endif
        break;
    case ARDUINO_EVENT_WIFI_AP_STOP:
        LOG_INFO("WiFi access point stopped");
#ifdef WIFI_LED
        digitalWrite(WIFI_LED, HIGH ^ WIFI_STATE_ON);
#endif
        break;
    case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
        LOG_INFO("Client connected");
        break;
    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
        LOG_INFO("Client disconnected");
        break;
    case ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED:
        LOG_INFO("Assigned IP address to client");
        break;
    case ARDUINO_EVENT_WIFI_AP_PROBEREQRECVED:
        LOG_INFO("Received probe request");
        break;
    case ARDUINO_EVENT_WIFI_AP_GOT_IP6:
        LOG_INFO("IPv6 is preferred");
        break;
    case ARDUINO_EVENT_WIFI_FTM_REPORT:
        LOG_INFO("Fast Transition Management report");
        break;
    case ARDUINO_EVENT_ETH_START:
        LOG_INFO("Ethernet started");
        break;
    case ARDUINO_EVENT_ETH_STOP:
        syslog.disable();
        LOG_INFO("Ethernet stopped");
        break;
    case ARDUINO_EVENT_ETH_CONNECTED:
        LOG_INFO("Ethernet connected");
        break;
    case ARDUINO_EVENT_ETH_DISCONNECTED:
        syslog.disable();
#if HAS_UDP_MULTICAST
        if (udpHandler) {
            udpHandler->stop();
        }
#endif
        LOG_INFO("Ethernet disconnected");
        break;
    case ARDUINO_EVENT_ETH_GOT_IP:
#if defined(USE_WS5500) || defined(USE_CH390D)
        LOG_INFO("Obtained IP address: %s, %u Mbps, %s", ETH.localIP().toString().c_str(), ETH.linkSpeed(),
                 ETH.fullDuplex() ? "FULL_DUPLEX" : "HALF_DUPLEX");
        ethNetworkConnectedPending = true;
#endif
        break;
    case ARDUINO_EVENT_ETH_GOT_IP6:
#if defined(USE_CH390D)
        // The CH390 driver's ETH class doesn't expose the IPv6 address getters
        LOG_INFO("Obtained IP6 address");
#elif defined(USE_WS5500)
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
        LOG_INFO("Obtained Local IP6 address: %s", ETH.linkLocalIPv6().toString().c_str());
        LOG_INFO("Obtained GlobalIP6 address: %s", ETH.globalIPv6().toString().c_str());
#else
        LOG_INFO("Obtained IP6 address: %s", ETH.localIPv6().toString().c_str());
#endif
#endif
        break;
    case ARDUINO_EVENT_SC_SCAN_DONE:
        LOG_INFO("SmartConfig: Scan done");
        break;
    case ARDUINO_EVENT_SC_FOUND_CHANNEL:
        LOG_INFO("SmartConfig: Found channel");
        break;
    case ARDUINO_EVENT_SC_GOT_SSID_PSWD:
        LOG_INFO("SmartConfig: Got SSID and password");
        break;
    case ARDUINO_EVENT_SC_SEND_ACK_DONE:
        LOG_INFO("SmartConfig: Send ACK done");
        break;
    case ARDUINO_EVENT_PROV_INIT:
        LOG_INFO("Provision Init");
        break;
    case ARDUINO_EVENT_PROV_DEINIT:
        LOG_INFO("Provision Stopped");
        break;
    case ARDUINO_EVENT_PROV_START:
        LOG_INFO("Provision Started");
        break;
    case ARDUINO_EVENT_PROV_END:
        LOG_INFO("Provision End");
        break;
    case ARDUINO_EVENT_PROV_CRED_RECV:
        LOG_INFO("Provision Credentials received");
        break;
    case ARDUINO_EVENT_PROV_CRED_FAIL:
        LOG_INFO("Provision Credentials failed");
        break;
    case ARDUINO_EVENT_PROV_CRED_SUCCESS:
        LOG_INFO("Provision Credentials success");
        break;
    default:
        break;
    }
}
#endif

uint8_t getWifiDisconnectReason()
{
    return wifiDisconnectReason;
}
#endif // HAS_WIFI
