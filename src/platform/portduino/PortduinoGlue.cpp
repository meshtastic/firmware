#include "CryptoEngine.h"
#include "HardwareRNG.h"
#include "PortduinoGPIO.h"
#include "SPIChip.h"
#include "mesh/RF95Interface.h"
#include "sleep.h"
#include "target_specific.h"

#include "ConfigCheck.h"
#include "FSCommon.h"
#include "PeripheralConfig.h"
#include "PortduinoGlue.h"
#include "SHA256.h"
#include "UptimeClock.h"
#include "WisBlockConfig.h"
#include "api/ServerAPI.h"
#include "mesh/Throttle.h"
#include "meshUtils.h"
#include "modules/Telemetry/Sensor/CommandSensorFields.h"
#include <ErriezCRC32.h>
#include <Utility.h>
#include <algorithm>
#include <array>
#include <assert.h>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <unistd.h>
#ifndef _WIN32
// Only the PORTDUINO_LINUX_HARDWARE block below calls ioctl() (HCIGETDEVINFO,
// for the BlueZ-derived MAC address); Windows has no <sys/ioctl.h>.
#include <sys/ioctl.h>
#endif
#if !defined(_WIN32) && !defined(ARCH_PORTDUINO_WASM)
// execCommand(): spawn a shell with a deadline and kill its process group on timeout.
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
#endif

#ifdef PORTDUINO_LINUX_HARDWARE
#include "linux/gpio/LinuxGPIOPin.h"
#include <bluetooth/bluetooth.h>
#include <bluetooth/hci.h>
#endif

#include "LinuxBluetooth.h"
#ifdef MESHTASTIC_LINUX_BLE
#include "mesh/NodeDB.h"               // config.bluetooth.enabled
extern LinuxBluetooth *linuxBluetooth; // defined in main.cpp
#endif

#ifdef PORTDUINO_LINUX_HARDWARE
#include <cxxabi.h>
#endif

#ifdef _WIN32
// Defined in WindowsMacAddr.cpp, which keeps <iphlpapi.h> out of this TU: it
// pulls in RPC/OLE headers that collide with the Arduino API.
bool portduinoWindowsPrimaryMac(uint8_t *dmac);
#include "windows/DataDirSecurity.h"
#include "windows/WindowsService.h"
#endif

#ifdef __APPLE__
// Used by getMacAddr()'s macOS fallback to read the en0 link-layer address.
// `getifaddrs()` is the BSD-portable way; `<net/if_dl.h>` provides the
// `sockaddr_dl` cast and the `LLADDR()` macro that points at the 6-byte MAC.
#include <cstring> // strcmp, memcpy
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#endif

#include "platform/portduino/USBHal.h"

portduino_config_struct portduino_config;
portduino_status_struct portduino_status;

std::ofstream traceFile;
std::ofstream JSONFile;
std::unique_ptr<Ch341Hal> ch341Hal;
char *configPath = nullptr;
char *optionMac = nullptr;
bool verboseEnabled = false;
bool yamlOnly = false;
bool configCheck = false;
// Every config file we attempted to load, in load order, for --check to report on.
std::vector<std::string> attemptedConfigFiles;

// ---------------------------------------------------------------------------
// RF switch table: chip-neutral storage, per-part translation
// ---------------------------------------------------------------------------

const RfSwitchModeName kRfSwitchModeNames[RFSW_MODE_COUNT] = {
    {"MODE_STBY", RFSW_STBY},   {"MODE_RX", RFSW_RX},       {"MODE_TX", RFSW_TX},     {"MODE_TX_HP", RFSW_TX_HP},
    {"MODE_TX_HF", RFSW_TX_HF}, {"MODE_RX_HF", RFSW_RX_HF}, {"MODE_GNSS", RFSW_GNSS}, {"MODE_WIFI", RFSW_WIFI},
};

const int8_t kLr11x0SwitchDios[5] = {5, 6, 7, 8, 10};
const int8_t kLr20x0SwitchDios[7] = {5, 6, 7, 8, 9, 10, 11};

const int8_t *rfSwitchDiosFor(lora_module_enum module, size_t *count)
{
    switch (module) {
    case use_lr1110:
    case use_lr1120:
    case use_lr1121:
        *count = sizeof(kLr11x0SwitchDios) / sizeof(kLr11x0SwitchDios[0]);
        return kLr11x0SwitchDios;
    case use_lr2021:
        *count = sizeof(kLr20x0SwitchDios) / sizeof(kLr20x0SwitchDios[0]);
        return kLr20x0SwitchDios;
    default:
        *count = 0;
        return nullptr;
    }
}

bool moduleUsesRfSwitchTable(lora_module_enum module)
{
    size_t count = 0;
    return rfSwitchDiosFor(module, &count) != nullptr;
}

size_t buildRfSwitchTable(uint32_t (&pins)[Module::RFSWITCH_MAX_PINS], Module::RfSwitchMode_t *table, size_t tableCapacity,
                          const int8_t *dioNumbers, const uint32_t *pinConsts, size_t dioCount, const int32_t *modeMap)
{
    for (size_t i = 0; i < Module::RFSWITCH_MAX_PINS; i++)
        pins[i] = RADIOLIB_NC;

    // A DIO this part cannot use leaves the slot at RADIOLIB_NC, so mode rows still line up.
    uint8_t usableSlots = 0;
    for (size_t i = 0; i < Module::RFSWITCH_MAX_PINS; i++) {
        const int8_t dio = portduino_config.rfswitch_dio_num[i];
        if (dio < 0)
            continue;
        for (size_t s = 0; s < dioCount; s++) {
            if (dioNumbers[s] == dio) {
                pins[i] = pinConsts[s];
                usableSlots |= (uint8_t)(1u << i);
                break;
            }
        }
    }

    size_t rows = 0;
    for (int m = 0; m < RFSW_MODE_COUNT && rows + 1 < tableCapacity; m++) {
        if (modeMap[m] == RFSW_MODE_UNSUPPORTED)
            continue;
        table[rows].mode = (uint32_t)modeMap[m];
        const uint8_t high = (uint8_t)(portduino_config.rfswitch_mode_high[m] & usableSlots);
        for (size_t i = 0; i < Module::RFSWITCH_MAX_PINS; i++)
            table[rows].values[i] = (high & (1u << i)) ? HIGH : LOW;
        rows++;
    }
    if (rows < tableCapacity)
        table[rows++] = END_OF_MODE_TABLE;
    return rows;
}

const char *argp_program_version = optstr(APP_VERSION);

char stdoutBuffer[512];

#ifdef MESHTASTIC_LINUX_BLE
// Long enough that a host which can never bring BLE up is not re-probing BlueZ on every PowerFSM
// transition, short enough that a bluetoothd still starting at boot is picked up without the user
// noticing the wait.
static constexpr uint32_t BLE_SETUP_RETRY_INTERVAL_MS = 30 * 1000;
#endif

// FIXME - move setBluetoothEnable into a HALPlatform class
void setBluetoothEnable(bool enable)
{
#ifdef MESHTASTIC_LINUX_BLE
    // Disable is not gated on the config flags: if BLE is running it must always be
    // stoppable, even after the device config was switched off underneath it.
    if (!enable) {
        if (linuxBluetooth) {
            // Stop advertising only; a live phone connection survives PowerFSM state
            // dips.
            linuxBluetooth->shutdown();
        }
        return;
    }
    // Opt-in twice: the config.yaml Bluetooth section must enable BLE on this
    // host, and the regular device config (like every other platform) must have
    // Bluetooth on.
    if (!portduino_config.bluetooth_enabled || !config.bluetooth.enabled)
        return;
    static uint32_t lastSetupMs = 0; // 0 = not attempted yet; stored through stampMillis()
    if (!linuxBluetooth) {
        LOG_INFO("Init LinuxBluetooth (adapter %s)", portduino_config.bluetooth_adapter.c_str());
        linuxBluetooth = new LinuxBluetooth();
        lastSetupMs = Time::stampMillis();
        linuxBluetooth->setup();
    } else if (!linuxBluetooth->isEnabled()) {
        // The backend exists but never came up -- bluetoothd was not ready, the adapter was
        // missing, or policy refused us. resumeAdvertising() returns immediately while disabled, so
        // without this a transient failure at boot would keep BLE off until the process restarted.
        //
        // Throttled because five PowerFSM state-entry handlers reach here, and each setup() opens a
        // system bus connection, spawns an event-loop thread and enumerates every BlueZ object
        // before giving up. On a host where BLE can never come up that cost, and the log line, would
        // otherwise repeat on every transition for as long as the daemon runs.
        if (lastSetupMs && !Throttle::hasElapsed(lastSetupMs, BLE_SETUP_RETRY_INTERVAL_MS))
            return;
        LOG_INFO("Retry LinuxBluetooth setup (adapter %s)", portduino_config.bluetooth_adapter.c_str());
        lastSetupMs = Time::stampMillis();
        linuxBluetooth->setup();
    } else {
        linuxBluetooth->resumeAdvertising();
    }
#endif
}

void cpuDeepSleep(uint32_t msecs)
{
    notImplemented("cpuDeepSleep");
}

void updateBatteryLevel(uint8_t level) NOT_IMPLEMENTED("updateBatteryLevel");

int TCPPort = SERVER_API_DEFAULT_PORT;
bool checkConfigPort = true;

// Long-only option: argp treats any key above the printable ASCII range as having no
// single-character equivalent.
#define OPT_CONFIG_CHECK 1001
#ifdef _WIN32
#define OPT_SERVICE 1002
#define OPT_SECURE_DATA_DIR 1003
#endif

static error_t parse_opt(int key, char *arg, struct argp_state *state)
{
    switch (key) {
    case OPT_CONFIG_CHECK:
        configCheck = true;
        break;
    case 'p':
        if (sscanf(arg, "%d", &TCPPort) < 1) {
            return ARGP_ERR_UNKNOWN;
        } else {
            checkConfigPort = false;
            printf("Using config file %d\n", TCPPort);
        }
        break;
    case 'c':
        configPath = arg;
        break;
    case 's':
        portduino_config.force_simradio = true;
        break;
    case 'h':
        optionMac = arg;
        break;
    case 'v':
        verboseEnabled = true;
        break;
    case 'y':
        yamlOnly = true;
        break;
#ifdef _WIN32
    case OPT_SERVICE:
        windowsServiceInit();
        break;
    case OPT_SECURE_DATA_DIR:
        exit(windowsSecureDataDir(arg) ? EXIT_SUCCESS : EXIT_FAILURE);
#endif
    case ARGP_KEY_ARG:
        return 0;
    default:
        return ARGP_ERR_UNKNOWN;
    }
    return 0;
}

// A kernel SPI transfer is capped by the spidev module's `bufsiz` parameter (4096 by default).
// LovyanGFX pushes the framebuffer in large chunks, so a display bigger than that budget fails
// deep inside the driver with a bare -EMSGSIZE. Check up front so the user gets told what to fix.
static void checkSpidevBufsiz()
{
    if (portduino_config.display_spi_dev == "" || portduino_config.displayWidth == 0 || portduino_config.displayHeight == 0) {
        return;
    }
    switch (portduino_config.displayPanel) {
    case no_screen:
    case x11:
    case fb:
    case hub75:
    case virtual_screen:
        return; // not driven over spidev
    default:
        break;
    }

    const long required = (long)portduino_config.displayWidth * portduino_config.displayHeight / 2 * 3;

    std::ifstream bufsizFile("/sys/module/spidev/parameters/bufsiz");
    long bufsiz = 0;
    if (!bufsizFile.is_open() || !(bufsizFile >> bufsiz)) {
        // spidev may be built into the kernel without exposing the parameter; nothing to check.
        return;
    }

    if (bufsiz < required) {
        std::cerr << "SPI display " << portduino_config.displayWidth << "x" << portduino_config.displayHeight
                  << " needs a spidev buffer of at least " << required << " bytes, but "
                  << "/sys/module/spidev/parameters/bufsiz is " << bufsiz << "." << std::endl;
        std::cerr << "Add 'spidev.bufsiz=" << required << "' to your kernel command line "
                  << "(/boot/firmware/cmdline.txt on Raspberry Pi OS) and reboot." << std::endl;
        std::cerr << "Or echo that value into /etc/modprobe.d/spidev.conf and reload the spidev module" << std::endl;
        exit(EXIT_FAILURE);
    }
}

void portduinoCustomInit()
{
    static struct argp_option options[] = {
        {"port", 'p', "PORT", 0, "The TCP port to use."},
        {"config", 'c', "CONFIG_PATH", 0, "Full path of the .yaml config file to use."},
        {"hwid", 'h', "HWID", 0, "The mac address to assign to this virtual machine"},
        {"sim", 's', 0, 0, "Run in Simulated radio mode"},
        {"verbose", 'v', 0, 0, "Set log level to full debug"},
        {"output-yaml", 'y', 0, 0, "Output config yaml and exit"},
        {"check", OPT_CONFIG_CHECK, 0, 0, "Check the configuration for problems, print a report, and exit"},
#ifdef _WIN32
        {"service", OPT_SERVICE, 0, 0, "Run as a Windows service"},
        {"secure-data-dir", OPT_SECURE_DATA_DIR, "PATH", 0,
         "Restrict a trusted data directory to SYSTEM and Administrators, and exit"},
#endif
        {0}};
    static void *childArguments;
    static char doc[] = "Meshtastic native build.";
    static char args_doc[] = "...";
    static struct argp argp = {options, parse_opt, args_doc, doc, 0, 0, 0};
    const struct argp_child child = {&argp, OPTION_ARG_OPTIONAL, 0, 0};
    portduinoAddArguments(child, childArguments);
}

void getMacAddr(uint8_t *dmac)
{
    // We should store this value, and short-circuit all this if it's already been set.
    if (optionMac != nullptr && strlen(optionMac) > 0) {
        if (strlen(optionMac) >= 12) {
            MAC_from_string(optionMac, dmac);
        } else {
            uint32_t hwId = {0};
            sscanf(optionMac, "%u", &hwId);
            dmac[0] = 0x80;
            dmac[1] = 0;
            dmac[2] = hwId >> 24;
            dmac[3] = hwId >> 16;
            dmac[4] = hwId >> 8;
            dmac[5] = hwId & 0xff;
        }
    } else if (portduino_config.mac_address.length() > 11) {
        MAC_from_string(portduino_config.mac_address, dmac);
        return;
    } else {
#ifdef PORTDUINO_LINUX_HARDWARE
        // Cache after the first successful read. The adapter address can't change at
        // runtime, this now gets called from BLE property getters on every bluetoothd
        // read (not just at startup), and the socket used to leak one fd per call.
        static uint8_t cachedMac[6];
        static bool macCached = false;
        if (macCached) {
            memcpy(dmac, cachedMac, 6);
            return;
        }
        struct hci_dev_info di = {0};
        // Read the adapter configured for BLE (Bluetooth.AdapterId) so the node
        // identity matches the advertised adapter; a name that doesn't parse as
        // hci<N> falls back to hci0, preserving the pre-BLE behavior.
        unsigned adapterIndex = 0;
        if (sscanf(portduino_config.bluetooth_adapter.c_str(), "hci%u", &adapterIndex) != 1)
            adapterIndex = 0;
        di.dev_id = adapterIndex;
        int btsock;
        btsock = socket(AF_BLUETOOTH, SOCK_RAW, 1);
        if (btsock < 0) { // If anything fails, just return with the default value
            return;
        }

        if (ioctl(btsock, HCIGETDEVINFO, (void *)&di)) {
            close(btsock);
            return;
        }
        close(btsock);

        dmac[0] = di.bdaddr.b[5];
        dmac[1] = di.bdaddr.b[4];
        dmac[2] = di.bdaddr.b[3];
        dmac[3] = di.bdaddr.b[2];
        dmac[4] = di.bdaddr.b[1];
        dmac[5] = di.bdaddr.b[0];
        memcpy(cachedMac, dmac, 6);
        macCached = true;
#elif defined(__APPLE__)
        // No BlueZ on macOS, but we can fall back to the host's primary
        // network interface MAC. `en0` is Wi-Fi on every shipping Mac
        // (Ethernet, when present, is en1 or higher), which gives the user
        // the same kind of stable, host-derived identifier that the BlueZ
        // path provides on Linux. If en0 isn't found or has no MAC, dmac is
        // left untouched and the caller's "Blank MAC Address not allowed!"
        // check will still fire - preserving existing behavior for users
        // who deliberately rely on --hwid or YAML override.
        struct ifaddrs *ifap = nullptr;
        if (getifaddrs(&ifap) == 0) {
            for (struct ifaddrs *p = ifap; p != nullptr; p = p->ifa_next) {
                if (p->ifa_addr == nullptr || p->ifa_addr->sa_family != AF_LINK) {
                    continue;
                }
                if (strcmp(p->ifa_name, "en0") != 0) {
                    continue;
                }
                auto *sdl = reinterpret_cast<struct sockaddr_dl *>(p->ifa_addr);
                if (sdl->sdl_alen == 6) {
                    memcpy(dmac, LLADDR(sdl), 6);
                    break;
                }
            }
            freeifaddrs(ifap);
        }
#elif defined(_WIN32)
        // No BlueZ on Windows; the host's primary adapter MAC is the equivalent
        // stable identifier. On failure dmac is untouched and the blank-MAC check fires.
        portduinoWindowsPrimaryMac(dmac);
#else
        // No platform-specific MAC source; leave dmac at its default. Caller
        // can override via the --hwid CLI flag or the YAML config.
        (void)dmac;
#endif
    }
}

bool getBluetoothAddr(uint8_t *addr)
{
    return false;
}

bool getDeviceId(uint8_t *deviceId)
{
    if (portduino_config.has_device_id) {
        memcpy(deviceId, portduino_config.device_id, sizeof(portduino_config.device_id));
        return true;
    }
    // Config-supplied id stays preferred: host NIC/BT MACs can be unstable (docker, multi-NIC).
    return getMacAddrDeviceId(deviceId);
}

std::string cleanupNameForAutoconf(std::string name)
{
    // Convert spaces -> dashes, lowercase

    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
        if (c == ' ') {
            return '-';
        }
        return (char)std::tolower(c);
    });

    return name;
}

// The Virtual panel has no hardware, so display and touch settings left in the config must not claim any.
static void releaseVirtualPanelHardware()
{
    if (portduino_config.displayPanel != virtual_screen)
        return;
    for (auto *pin : portduino_config.all_pins)
        if (pin->config_section == "Display" || pin->config_section == "Touchscreen")
            pin->enabled = false;
    portduino_config.touchscreenModule = no_touchscreen;
}

/** apps run under portduino can optionally define a portduinoSetup() to
 * use portduino specific init code (such as gpioBind) to setup portduino on their host machine,
 * before running 'arduino' code.
 */
#ifndef ARCH_PORTDUINO_WASM
static void refusePeripheralConflicts()
{
    const std::vector<std::string> problems = peripheralProblems();
    for (const auto &problem : problems)
        std::cout << "Config: ERROR " << problem << std::endl;
    if (!problems.empty())
        exit(EXIT_FAILURE);
}
#endif

#if !defined(_WIN32) && !defined(ARCH_PORTDUINO_WASM)
// Atomic, not volatile: the kernel may run the handler on any thread while the main loop reads the flag.
static std::atomic<bool> terminationRequested{false};
static_assert(std::atomic<bool>::is_always_lock_free, "a signal handler may only touch lock-free atomics");
static bool terminationTaken = false; // main loop only

// Signal context: only set the flag. Repeats are ignored: systemd signals the unit's main PID and its cgroup, so one
// stop can deliver two SIGTERMs. A hung shutdown is left to systemd's SIGKILL after TimeoutStopSec.
static void onTerminationSignal(int)
{
    terminationRequested.store(true);
}

void installTerminationHandler()
{
    struct sigaction sa = {};
    sa.sa_handler = onTerminationSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART; // blocking reads in other threads resume rather than fail with EINTR
    sigaction(SIGTERM, &sa, nullptr);
}

bool takeTerminationRequest()
{
    if (!terminationRequested.load() || terminationTaken)
        return false;
    terminationTaken = true;
    return true;
}
#endif

void portduinoSetup()
{
    int max_GPIO = 0;
    std::string gpioChipName = "gpiochip";
    portduino_config.displayPanel = no_screen;

    // Force stdout to be line buffered
    setvbuf(stdout, stdoutBuffer, _IOLBF, sizeof(stdoutBuffer));

    // We do this super early so that we can log from the rest of the init code
    concurrency::hasBeenSetup = true;

#if !defined(_WIN32) && !defined(ARCH_PORTDUINO_WASM)
    installTerminationHandler();
#endif
    consoleInit();

#ifdef ARCH_PORTDUINO_WASM
    // Browser build: no YAML/filesystem config. Apply a hardcoded SX1262/CH341
    // setup and create the WebUSB-backed Ch341Hal, then skip the Linux config path.
    {
        extern void wasm_config_apply();
        wasm_config_apply();
        ch341Hal = std::make_unique<Ch341Hal>(0, portduino_config.lora_usb_serial_num, portduino_config.lora_usb_vid,
                                              portduino_config.lora_usb_pid);
    }
    return;
#endif

    // An explicit -c is honored even under -s: it also carries non-radio settings
    // (EnableUDP, display, GPIO) that have to survive simulated mode.
    if (configPath != nullptr) {
        if (loadConfig(configPath)) {
            if (!yamlOnly && !configCheck)
                std::cout << "Using " << configPath << " as config file" << std::endl;
        } else if (!configCheck) {
            // In check mode the path is already in attemptedConfigFiles, so fall through
            // to runConfigCheck() and let it report the parse error with a file and line.
            std::cout << "Unable to use " << configPath << " as config file" << std::endl;
            exit(EXIT_FAILURE);
        }
    } else if (portduino_config.force_simradio) {
        // -s with no -c: the simulator brings its own defaults, so skip config discovery.
    } else if (access("config.yaml", R_OK) == 0) {
        if (loadConfig("config.yaml")) {
            if (!yamlOnly && !configCheck)
                std::cout << "Using local config.yaml as config file" << std::endl;
        } else if (!configCheck) {
            std::cout << "Unable to use local config.yaml as config file" << std::endl;
            exit(EXIT_FAILURE);
        }
#ifndef _WIN32 // there it would be C:\etc, which any user can create
    } else if (access("/etc/meshtasticd/config.yaml", R_OK) == 0) {
        if (loadConfig("/etc/meshtasticd/config.yaml")) {
            if (!yamlOnly && !configCheck)
                std::cout << "Using /etc/meshtasticd/config.yaml as config file" << std::endl;
        } else if (!configCheck) {
            std::cout << "Unable to use /etc/meshtasticd/config.yaml as config file" << std::endl;
            exit(EXIT_FAILURE);
        }
#endif
    } else {
        if (!yamlOnly && !configCheck)
            std::cout << "No 'config.yaml' found..." << std::endl;
        portduino_config.lora_module = use_simradio;
    }

    if (portduino_config.config_directory != "") {
        // The throwing form of directory_iterator turns an unreadable ConfigDirectory into an
        // uncaught filesystem_error and a SIGABRT, so take the error_code overload instead.
        std::error_code dirError;
        std::filesystem::directory_iterator entries{portduino_config.config_directory, dirError};
        if (dirError) {
            // Half a configuration is worse than none. --check continues so the report can say
            // so with the rest of the findings.
            if (!configCheck) {
                std::cout << "Unable to read ConfigDirectory " << portduino_config.config_directory << ": " << dirError.message()
                          << std::endl;
                exit(EXIT_FAILURE);
            }
        }
        for (const std::filesystem::directory_entry &entry : entries) {
            if (ends_with(entry.path().string(), ".yaml")) {
                if (!configCheck)
                    std::cout << "Also using " << entry << " as additional config file" << std::endl;
                // .string() rather than .c_str(): path::value_type is wchar_t on
                // Windows, and loadConfig() takes a const char *.
                loadConfig(entry.path().string().c_str());
            }
        }
    }

#ifndef ARCH_PORTDUINO_WASM
    if (!wisblockResolve() && !configCheck)
        exit(EXIT_FAILURE);
#endif

    // A product file loads last and can still change the panel, so with one to come the release waits for it.
    if (portduino_config.lora_module != use_autoconf || portduino_config.force_simradio || configCheck || yamlOnly)
        releaseVirtualPanelHardware();

#ifndef ARCH_PORTDUINO_WASM
    if (!configCheck && !portduino_config.force_simradio && portduino_config.lora_module != use_autoconf)
        refusePeripheralConflicts();
#endif

    // Applied after every config source: ConfigDirectory entries can set Lora.Module
    // too, and -s must win over all of them, including in --check / --output-yaml.
    if (portduino_config.force_simradio) {
        portduino_config.lora_module = use_simradio;
    }

#ifndef ARCH_PORTDUINO_WASM
    // --check wins over --output-yaml: asking for validation and getting a config dump
    // with no report at all would be the more surprising of the two outcomes.
    if (configCheck)
        exit(runConfigCheck(attemptedConfigFiles));

    if (yamlOnly) {
        std::cout << portduino_config.emit_yaml() << std::endl;
        exit(EXIT_SUCCESS);
    }
#endif

    if (portduino_config.force_simradio) {
        std::cout << "Running in simulated mode." << std::endl;
        portduino_config.MaxNodes = 200; // Default to 200 nodes
        // Set the random seed equal to TCPPort to have a different seed per instance
        uint32_t seed = TCPPort;
        HardwareRNG::seed(seed);
        randomSeed(seed);
        return;
    }

    // If LoRa `Module: auto` (default in config.yaml),
    // attempt to auto config based on Product Strings
    const bool radioFromProductFile = portduino_config.lora_module == use_autoconf;
    if (portduino_config.lora_module == use_autoconf) {
        bool found_hat = false;
        bool found_rak_eeprom = false;
        bool found_ch341 = false;

        char hat_vendor[96] = {0};
        char autoconf_product[96] = {0};
        // Try CH341
        try {
            std::cout << "autoconf: Looking for CH341 device..." << std::endl;
            auto probe = std::unique_ptr<Ch341Hal>(new Ch341Hal(0, portduino_config.lora_usb_serial_num,
                                                                portduino_config.lora_usb_vid, portduino_config.lora_usb_pid));
            probe->getProductString(autoconf_product, 95);
            std::cout << "autoconf: Found CH341 device " << autoconf_product << std::endl;

            found_ch341 = true;
        } catch (...) {
            std::cout << "autoconf: Could not locate CH341 device" << std::endl;
        }
#ifdef __linux__
        // Try Pi HAT+. Only Linux exposes the device tree.
        if (strlen(autoconf_product) < 6) {
            std::cout << "autoconf: Looking for Pi HAT+..." << std::endl;
            if (access("/proc/device-tree/hat/vendor", R_OK) == 0) {
                std::ifstream hatVendorFile("/proc/device-tree/hat/vendor");
                if (hatVendorFile.is_open()) {
                    hatVendorFile.read(hat_vendor, 95);
                    hatVendorFile.close();
                }
            }
            if (access("/proc/device-tree/hat/product", R_OK) == 0) {
                std::ifstream hatProductFile("/proc/device-tree/hat/product");
                if (hatProductFile.is_open()) {
                    hatProductFile.read(autoconf_product, 95);
                    hatProductFile.close();
                }
                std::cout << "autoconf: Found Pi HAT+ " << hat_vendor << " " << autoconf_product << " at /proc/device-tree/hat"
                          << std::endl;

                // check for custom data fields
                int i = 0;
                while (access(("/proc/device-tree/hat/custom_" + std::to_string(i)).c_str(), R_OK) == 0) {
                    std::ifstream customFieldFile(("/proc/device-tree/hat/custom_" + std::to_string(i)).c_str());
                    if (customFieldFile.is_open()) {
                        std::string customFieldName;
                        std::string customFieldValue;
                        getline(customFieldFile, customFieldName, ' ');
                        getline(customFieldFile, customFieldValue, ' ');
                        customFieldFile.close();

                        printf("autoconf: Found hat+ custom field %s: %s\n", customFieldName.c_str(), customFieldValue.c_str());
                        portduino_config.hat_plus_custom_fields[customFieldName] = customFieldValue;
                    }

                    i++;
                }

                // potential TODO: Validate that this is a real UUID
                std::ifstream hatUUID("/proc/device-tree/hat/uuid");
                char uuid[38] = {0};
                if (hatUUID.is_open()) {
                    hatUUID.read(uuid, 37);
                    hatUUID.close();
                    std::cout << "autoconf: UUID " << uuid << std::endl;
                    SHA256 uuid_hash;
                    uint8_t uuid_hash_bytes[32] = {0};

                    uuid_hash.reset();
                    uuid_hash.update(uuid, 37);
                    uuid_hash.finalize(uuid_hash_bytes, 32);

                    for (int j = 0; j < 16; j++) {
                        portduino_config.device_id[j] = uuid_hash_bytes[j];
                    }
                    portduino_config.has_device_id = true;
                    uint8_t dmac[6] = {0};
                    dmac[0] = (uuid_hash_bytes[17] << 4) | 2;
                    dmac[1] = uuid_hash_bytes[18];
                    dmac[2] = uuid_hash_bytes[19];
                    dmac[3] = uuid_hash_bytes[20];
                    dmac[4] = uuid_hash_bytes[21];
                    dmac[5] = uuid_hash_bytes[22];
                    char macBuf[13] = {0};
                    snprintf(macBuf, sizeof(macBuf), "%02X%02X%02X%02X%02X%02X", dmac[0], dmac[1], dmac[2], dmac[3], dmac[4],
                             dmac[5]);
                    portduino_config.mac_address = macBuf;
                    found_hat = true;
                }

            } else {
                std::cout << "autoconf: Could not locate Pi HAT+ at /proc/device-tree/hat" << std::endl;
            }
        }
#endif
        // attempt to load autoconf data from an EEPROM on 0x50
        //      RAK6421-13300-S1:aabbcc123456:5ba85807d92138b7519cfb60460573af:3061e8d8
        // <model string>:mac address :<16 random unique bytes in hexidecimal> : crc32
        // crc32 is calculated on the eeprom string up to but not including the final colon
        if (strlen(autoconf_product) < 6 && portduino_config.i2cdev != "") {
            try {
                char *mac_start = nullptr;
                char *devID_start = nullptr;
                char *crc32_start = nullptr;
                Wire.begin();
                Wire.beginTransmission(0x50);
                Wire.write(0x0);
                Wire.write(0x0);
                Wire.endTransmission();
                Wire.requestFrom((uint8_t)0x50, (uint8_t)75);
                uint8_t i = 0;
                delay(100);
                std::string autoconf_raw;
                while (Wire.available() && i < sizeof(autoconf_product)) {
                    autoconf_product[i] = Wire.read();
                    if (autoconf_product[i] == 0xff) {
                        autoconf_product[i] = 0x0;
                        break;
                    }
                    autoconf_raw += autoconf_product[i];
                    if (autoconf_product[i] == ':') {
                        autoconf_product[i] = 0x0;
                        if (mac_start == nullptr) {
                            mac_start = autoconf_product + i + 1;
                        } else if (devID_start == nullptr) {
                            devID_start = autoconf_product + i + 1;
                        } else if (crc32_start == nullptr) {
                            crc32_start = autoconf_product + i + 1;
                        }
                    }
                    i++;
                }
                if (crc32_start != nullptr && strlen(crc32_start) == 8) {
                    std::string crc32_str(crc32_start);
                    uint32_t crc32_value = 0;

                    // convert crc32 ascii to raw uint32
                    for (int j = 0; j < 4; j++) {
                        crc32_value += std::stoi(crc32_str.substr(j * 2, 2), nullptr, 16) << (3 - j) * 8;
                    }
                    std::cout << "autoconf: Found eeprom crc " << crc32_start << std::endl;

                    // set the autoconf string to blank and short circuit
                    if (crc32_value != crc32Buffer(autoconf_raw.c_str(), i - 9)) {
                        std::cout << "autoconf: crc32 mismatch, dropping " << std::endl;
                        autoconf_product[0] = 0x0;
                    } else {
                        std::cout << "autoconf: Found eeprom data " << autoconf_raw << std::endl;
                        found_rak_eeprom = true;
                        if (mac_start != nullptr) {
                            std::cout << "autoconf: Found mac data " << mac_start << std::endl;
                            if (strlen(mac_start) == 12)
                                portduino_config.mac_address = std::string(mac_start);
                        }
                        if (devID_start != nullptr) {
                            std::cout << "autoconf: Found deviceid data " << devID_start << std::endl;
                            if (strlen(devID_start) == 32) {
                                std::string devID_str(devID_start);
                                for (int j = 0; j < 16; j++) {
                                    portduino_config.device_id[j] = std::stoi(devID_str.substr(j * 2, 2), nullptr, 16);
                                }
                                portduino_config.has_device_id = true;
                            }
                        }
                    }
                } else {
                    std::cout << "autoconf: crc32 missing " << std::endl;
                    autoconf_product[0] = 0x0;
                }
            } catch (...) {
                std::cout << "autoconf: Could not locate EEPROM" << std::endl;
            }
        }
        // Load the config file based on the product string
        if (strlen(autoconf_product) > 0) {
            // From configProducts map in PortduinoGlue.h
            std::string product_config = "";

            if (configProducts.find(autoconf_product) != configProducts.end()) {
                product_config = configProducts.at(autoconf_product);
            } else {
                if (found_hat) {
                    product_config =
                        cleanupNameForAutoconf("lora-hat-" + std::string(hat_vendor) + "-" + autoconf_product + ".yaml");
                    if (strncmp(hat_vendor, "RAK", strlen("RAK")) == 0 &&
                        strncmp(autoconf_product, "6421 Pi Hat", strlen("6421 Pi Hat")) == 0) {
                        std::cout << "autoconf: Setting hardwareModel to RAK6421" << std::endl;
                        portduino_status.hardwareModel = meshtastic_HardwareModel_RAK6421;
                    }
                } else if (found_ch341) {
                    product_config = cleanupNameForAutoconf("lora-usb-" + std::string(autoconf_product) + ".yaml");
                    // look for more data after the null terminator
                    size_t len = strlen(autoconf_product);
                    if (len < 74) {
                        memcpy(portduino_config.device_id, autoconf_product + len + 1, 16);
                        if (!memfll(portduino_config.device_id, '\0', 16) && !memfll(portduino_config.device_id, 0xff, 16)) {
                            portduino_config.has_device_id = true;
                            if (strncmp(autoconf_product, "MESHSTICK 1262", strlen("MESHSTICK 1262")) == 0) {
                                std::cout << "autoconf: Setting hardwareModel to Meshstick 1262" << std::endl;
                                portduino_status.hardwareModel = meshtastic_HardwareModel_MESHSTICK_1262;
                            }
                        }
                    }
                }

                // Don't try to automatically find config for a device with RAK eeprom.
                if (found_rak_eeprom) {
                    std::cerr << "autoconf: Found unknown RAK product " << autoconf_product << std::endl;
                    exit(EXIT_FAILURE);
                }
                // The name comes from the device, so check it before using it as a path.
                if (!isValidFilename(product_config.c_str()) ||
                    access((portduino_config.available_directory + product_config).c_str(), R_OK) != 0) {
                    std::cerr << "autoconf: Unable to find config for " << autoconf_product << "(tried " << product_config << ")"
                              << std::endl;
                    exit(EXIT_FAILURE);
                }
            }

            if (loadConfig((portduino_config.available_directory + product_config).c_str())) {
                std::cout << "autoconf: Using " << product_config << " as config file for " << autoconf_product << std::endl;
                releaseVirtualPanelHardware();
            } else {
                std::cerr << "autoconf: Unable to use " << product_config << " as config file for " << autoconf_product
                          << std::endl;
                exit(EXIT_FAILURE);
            }
        } else {
            std::cerr << "autoconf: Could not locate any devices" << std::endl;
            exit(EXIT_FAILURE);
        }
    }

    // if we have s SPI display, check /sys/module/spidev/parameters/bufsiz
    // It needs to be at least width * height / 2 * 3
    // fail with a more useful error message.
    checkSpidevBufsiz();

    // if we're using a usermode driver, we need to initialize it here, to get a serial number back for mac address
    uint8_t dmac[6] = {0};
    if (portduino_config.lora_spi_dev == "ch341") {
        try {
            ch341Hal = std::make_unique<Ch341Hal>(0, portduino_config.lora_usb_serial_num, portduino_config.lora_usb_vid,
                                                  portduino_config.lora_usb_pid);
        } catch (std::exception &e) {
            std::cerr << e.what() << std::endl;
            std::cerr << "Could not initialize CH341 device!" << std::endl;
            exit(EXIT_FAILURE);
        }
        char serial[9] = {0};
        // Pass the full buffer size (9 = 8 chars + null) to getSerialString,
        // not 8. The function treats `len` as buffer size and reserves one
        // slot for the null terminator, so passing 8 produced a 7-char serial
        // and broke the `strlen(serial) == 8` check below - masked on Linux
        // by the BlueZ HCI MAC fallback in getMacAddr(), but on macOS (where
        // the BlueZ path is __linux__-guarded) it left mac_address empty and
        // meshtasticd refused to start.
        ch341Hal->getSerialString(serial, sizeof(serial));
        std::cout << "CH341 Serial " << serial << std::endl;
        char product_string[96] = {0};
        ch341Hal->getProductString(product_string, sizeof(product_string));
        std::cout << "CH341 Product " << product_string << std::endl;
        if (strlen(serial) == 8 && portduino_config.mac_address.length() < 12) {
            std::cout << "Deriving MAC address from Serial and Product String" << std::endl;
            uint8_t hash[104] = {0};
            memcpy(hash, serial, 8);
            memcpy(hash + 8, product_string, strlen(product_string));
            crypto->hash(hash, 8 + strlen(product_string));
            dmac[0] = (hash[0] << 4) | 2;
            dmac[1] = hash[1];
            dmac[2] = hash[2];
            dmac[3] = hash[3];
            dmac[4] = hash[4];
            dmac[5] = hash[5];
            char macBuf[13] = {0};
            sprintf(macBuf, "%02X%02X%02X%02X%02X%02X", dmac[0], dmac[1], dmac[2], dmac[3], dmac[4], dmac[5]);
            portduino_config.mac_address = macBuf;
        }
    }

    getMacAddr(dmac);
#ifndef PIO_UNIT_TESTING
    if (dmac[0] == 0 && dmac[1] == 0 && dmac[2] == 0 && dmac[3] == 0 && dmac[4] == 0 && dmac[5] == 0) {
        std::cout << "*** Blank MAC Address not allowed!" << std::endl;
        std::cout << "Please set a MAC Address in config.yaml using either MACAddress or MACAddressSource." << std::endl;
        exit(EXIT_FAILURE);
    }
#endif
    printf("MAC ADDRESS: %02X:%02X:%02X:%02X:%02X:%02X\n", dmac[0], dmac[1], dmac[2], dmac[3], dmac[4], dmac[5]);
    // Rather important to set this, if not running simulated.
    uint32_t seed = static_cast<uint32_t>(time(NULL));
    HardwareRNG::seed(seed);
    randomSeed(seed);

#ifndef ARCH_PORTDUINO_WASM
    if (radioFromProductFile)
        refusePeripheralConflicts();
#endif

    std::string defaultGpioChipName = gpioChipName + std::to_string(portduino_config.lora_default_gpiochip);

    std::set<int> used_pins;

    for (const auto *i : portduino_config.all_pins) {
        if (i->enabled && i->pin > max_GPIO) {
            max_GPIO = i->pin;
        }
    }

    for (auto i : portduino_config.extra_pins) {
        if (i.enabled && i.pin > max_GPIO) {
            max_GPIO = i.pin;
        }
    }
#ifndef ARCH_PORTDUINO_WASM
    for (const auto *i : peripheralPins()) {
        if (i->pin > max_GPIO) {
            max_GPIO = i->pin;
        }
    }
#endif

    gpioInit(max_GPIO + 1); // Done here so we can inform Portduino how many GPIOs we need.

    // A ch341 adapter drives its Lora pins over USB, and a transparent radio has none here: leave those lines alone.
    const bool loraPinsUnused = portduino_config.lora_spi_dev == "ch341" || portduino_config.lora_module == use_transparent;

    // Need to bind all the configured GPIO pins so they're not simulated
    // TODO: If one of these fails, we should log and terminate
    for (const auto *i : portduino_config.all_pins) {
        // In the case of a ch341 Lora device, we don't want to touch the system GPIO lines for Lora
        // Those GPIO are handled in our usermode driver instead.
        if (i->config_section == "Lora" && loraPinsUnused) {
            continue;
        }
        if (i->enabled) {
            if (used_pins.find(i->pin) != used_pins.end()) {
                printf("Pin %d is in use for multiple purposes\n", i->pin);
            } else {
                if (initGPIOPin(i->pin, gpioChipName + std::to_string(i->gpiochip), i->line) != ERRNO_OK) {
                    printf("Error setting pin number %d. It may not exist, or may already be in use.\n", i->line);
                    exit(EXIT_FAILURE);
                }
                used_pins.insert(i->pin);
            }
        }
    }
    printf("Initializing extra pins\n");
    for (auto i : portduino_config.extra_pins) {
        // In the case of a ch341 Lora device, we don't want to touch the system GPIO lines for Lora
        // Those GPIO are handled in our usermode driver instead.
        if (i.config_section == "Lora" && loraPinsUnused) {
            continue;
        }
        if (i.enabled) {
            if (used_pins.find(i.pin) != used_pins.end()) {
                printf("Pin %d is in use for multiple purposes\n", i.pin);
            } else {
                if (initGPIOPin(i.pin, gpioChipName + std::to_string(i.gpiochip), i.line) != ERRNO_OK) {
                    printf("Error setting pin number %d. It may not exist, or may already be in use.\n", i.line);
                    exit(EXIT_FAILURE);
                }
                used_pins.insert(i.pin);
            }
        }
    }
#ifndef ARCH_PORTDUINO_WASM
    for (const auto *i : peripheralPins()) {
        if (initGPIOPin(i->pin, gpioChipName + std::to_string(i->gpiochip), i->line) != ERRNO_OK) {
            printf("Error setting %s.%s (line %d). It may not exist, or may already be in use.\n", i->config_section.c_str(),
                   i->config_name.c_str(), i->line);
            exit(EXIT_FAILURE);
        }
    }
#endif

    // In one test, this dance seemed necessary to trigger the pin to detect properly.
    if (portduino_config.lora_pa_detect_pin.enabled && portduino_config.lora_module != use_transparent) {
        pinMode(portduino_config.lora_pa_detect_pin.pin, INPUT_PULLDOWN);
        sleep(1);
        if (digitalRead(portduino_config.lora_pa_detect_pin.pin) == LOW) {
            std::cout << "Pin " << portduino_config.lora_pa_detect_pin.pin << " PULLDOWN is LOW" << std::endl;
        }
        pinMode(portduino_config.lora_pa_detect_pin.pin, INPUT_PULLUP);
        sleep(1);
        if (digitalRead(portduino_config.lora_pa_detect_pin.pin) == HIGH) {
            std::cout << "Pin " << portduino_config.lora_pa_detect_pin.pin << " PULLUP is HIGH, dropping PA curve" << std::endl;
            portduino_config.num_pa_points = 1;
            portduino_config.tx_gain_lora[0] = 0;
        } else {
            std::cout << "Pin " << portduino_config.lora_pa_detect_pin.pin << " PULLUP is LOW, using PA curve" << std::endl;
        }

        // disable bias once finished
        pinMode(portduino_config.lora_pa_detect_pin.pin, INPUT);
    } else if (portduino_config.hat_plus_custom_fields.find("io_slot1") != portduino_config.hat_plus_custom_fields.end()) {
        printf("Hat+ io_slot1 is %s\n", portduino_config.hat_plus_custom_fields["io_slot1"].c_str());
        if (portduino_config.hat_plus_custom_fields["io_slot1"] != "RAK13302") {
            std::cout << "Hat+ io_slot1 is not RAK13302, skipping PA curve" << std::endl;
            portduino_config.num_pa_points = 1;
            portduino_config.tx_gain_lora[0] = 0;
        }
    }

    for (auto i : portduino_config.extra_pins) {
        // In the case of a ch341 Lora device, we don't want to touch the system GPIO lines for Lora
        // Those GPIO are handled in our usermode driver instead.
        if (i.config_section == "Lora" && loraPinsUnused) {
            continue;
        }
        if (i.enabled && i.default_high) {
            pinMode(i.pin, OUTPUT);
            digitalWrite(i.pin, HIGH);
        }
    }

    // Only initialize the radio pins when dealing with real, kernel controlled SPI hardware
    if (portduino_config.lora_spi_dev != "" && portduino_config.lora_spi_dev != "ch341") {
        SPI.begin(portduino_config.lora_spi_dev.c_str());
    }

    if (portduino_config.traceFilename != "") {
        try {
            traceFile.open(portduino_config.traceFilename, std::ios::out | std::ios::app);
        } catch (std::ofstream::failure &e) {
            std::cout << "*** traceFile Exception " << e.what() << std::endl;
            exit(EXIT_FAILURE);
        }
        if (!traceFile.is_open()) {
            std::cout << "*** traceFile open failure" << std::endl;
            exit(EXIT_FAILURE);
        }
    } else if (portduino_config.JSONFilename != "") {
        try {
            if (portduino_config.JSONFileRotate == 0) {
                JSONFile.open(portduino_config.JSONFilename, std::ios::out | std::ios::app);
            }
        } catch (std::ofstream::failure &e) {
            std::cout << "*** JSONFile Exception " << e.what() << std::endl;
            exit(EXIT_FAILURE);
        }
        if (!JSONFile.is_open()) {
            std::cout << "*** JSONFile open failure" << std::endl;
            exit(EXIT_FAILURE);
        }
    }
    if (verboseEnabled && portduino_config.logoutputlevel != level_trace) {
        portduino_config.logoutputlevel = level_debug;
    }
    if (portduino_config.lora_spi_dev != "") {
        portduinoSetOptions({.realHardware = true});
    }
    return;
}

int initGPIOPin(int pinNum, const std::string &gpioChipName, int line)
{
#ifdef PORTDUINO_LINUX_HARDWARE
    std::string gpio_name = "GPIO" + std::to_string(pinNum);
    std::cout << "Initializing " << gpio_name << " on chip " << gpioChipName << std::endl;
    try {
        auto csPin = std::make_unique<LinuxGPIOPin>(pinNum, gpioChipName.c_str(), line, gpio_name.c_str());
        csPin->setSilent();
        gpioBind(csPin.get());
        csPin.release(); // owned by the gpio table from here on
        return ERRNO_OK;
    } catch (...) {
        const std::type_info *t = abi::__cxa_current_exception_type();
        std::cout << "Warning, cannot claim pin " << gpio_name << (t ? t->name() : "null") << std::endl;
        return ERRNO_DISABLED;
    }
#else
    return ERRNO_OK;
#endif
}

#ifdef ARCH_PORTDUINO_WASM
// Browser node: configuration comes from the wasm_set_lora_* setters, not a YAML
// file. Reached only as dead code after portduinoSetup()'s early return; kept
// defined (and yaml-free) so those references still link.
bool loadConfig(const char *configPath)
{
    (void)configPath;
    return false;
}
#else
bool loadConfig(const char *configPath)
{
    // Recorded even when the load below fails: an unparseable config.d entry is skipped and its
    // return value discarded by the caller, so --check needs to know it was attempted.
    attemptedConfigFiles.push_back(configPath);

    YAML::Node yamlConfig;
    try {
        yamlConfig = YAML::LoadFile(configPath);
    } catch (YAML::Exception &e) {
        if (!configCheck)
            std::cout << "*** Exception " << e.what() << std::endl;
        return false;
    }
    wisblockNoteFile(yamlConfig, configPath);
    return applyConfig(yamlConfig);
}

bool applyConfig(YAML::Node yamlConfig)
{
    try {
        if (yamlConfig["Logging"]) {
            if (yamlConfig["Logging"]["LogLevel"].as<std::string>("info") == "trace") {
                portduino_config.logoutputlevel = level_trace;
            } else if (yamlConfig["Logging"]["LogLevel"].as<std::string>("info") == "debug") {
                portduino_config.logoutputlevel = level_debug;
            } else if (yamlConfig["Logging"]["LogLevel"].as<std::string>("info") == "info") {
                portduino_config.logoutputlevel = level_info;
            } else if (yamlConfig["Logging"]["LogLevel"].as<std::string>("info") == "warn") {
                portduino_config.logoutputlevel = level_warn;
            } else if (yamlConfig["Logging"]["LogLevel"].as<std::string>("info") == "error") {
                portduino_config.logoutputlevel = level_error;
            }
            portduino_config.traceFilename = yamlConfig["Logging"]["TraceFile"].as<std::string>("");
            portduino_config.JSONFilename = yamlConfig["Logging"]["JSONFile"].as<std::string>("");
            portduino_config.JSONFileRotate = yamlConfig["Logging"]["JSONFileRotate"].as<int>(0);
            portduino_config.JSONFilter = (_meshtastic_PortNum)yamlConfig["Logging"]["JSONFilter"].as<int>(0);
            if (yamlConfig["Logging"]["JSONFilter"].as<std::string>("") == "textmessage")
                portduino_config.JSONFilter = meshtastic_PortNum_TEXT_MESSAGE_APP;
            else if (yamlConfig["Logging"]["JSONFilter"].as<std::string>("") == "telemetry")
                portduino_config.JSONFilter = meshtastic_PortNum_TELEMETRY_APP;
            else if (yamlConfig["Logging"]["JSONFilter"].as<std::string>("") == "nodeinfo")
                portduino_config.JSONFilter = meshtastic_PortNum_NODEINFO_APP;
            else if (yamlConfig["Logging"]["JSONFilter"].as<std::string>("") == "position")
                portduino_config.JSONFilter = meshtastic_PortNum_POSITION_APP;
            else if (yamlConfig["Logging"]["JSONFilter"].as<std::string>("") == "waypoint")
                portduino_config.JSONFilter = meshtastic_PortNum_WAYPOINT_APP;
            else if (yamlConfig["Logging"]["JSONFilter"].as<std::string>("") == "neighborinfo")
                portduino_config.JSONFilter = meshtastic_PortNum_NEIGHBORINFO_APP;
            else if (yamlConfig["Logging"]["JSONFilter"].as<std::string>("") == "traceroute")
                portduino_config.JSONFilter = meshtastic_PortNum_TRACEROUTE_APP;
            else if (yamlConfig["Logging"]["JSONFilter"].as<std::string>("") == "detection")
                portduino_config.JSONFilter = meshtastic_PortNum_DETECTION_SENSOR_APP;
            else if (yamlConfig["Logging"]["JSONFilter"].as<std::string>("") == "paxcounter")
                portduino_config.JSONFilter = meshtastic_PortNum_PAXCOUNTER_APP;
            else if (yamlConfig["Logging"]["JSONFilter"].as<std::string>("") == "remotehardware")
                portduino_config.JSONFilter = meshtastic_PortNum_REMOTE_HARDWARE_APP;

            if (yamlConfig["Logging"]["AsciiLogs"]) {
                // Default is !isatty(1) but can be set explicitly in config.yaml
                portduino_config.ascii_logs = yamlConfig["Logging"]["AsciiLogs"].as<bool>();
                portduino_config.ascii_logs_explicit = true;
            }
        }
        if (yamlConfig["Lora"]) {

            if (yamlConfig["Lora"]["Module"]) {
                const std::string moduleName = yamlConfig["Lora"]["Module"].as<std::string>("");
                bool found = false;
                for (const auto &loraModule : portduino_config.loraModules) {
                    if (moduleName == loraModule.second) {
                        portduino_config.lora_module = loraModule.first;
                        found = true;
                        break;
                    }
                }
                if (!found && !configCheck) {
                    // --check names the valid modules in its report; exiting here would
                    // replace that with a bare one-liner.
                    std::cerr << "Unknown Lora.Module: " << moduleName << std::endl;
                    exit(EXIT_FAILURE);
                }
            }
            if (yamlConfig["Lora"]["TransparentDevice"])
                portduino_config.lora_transparent_device = yamlConfig["Lora"]["TransparentDevice"].as<std::string>("");
            if (yamlConfig["Lora"]["SX126X_MAX_POWER"])
                portduino_config.sx126x_max_power = yamlConfig["Lora"]["SX126X_MAX_POWER"].as<int>(22);
            if (yamlConfig["Lora"]["SX128X_MAX_POWER"])
                portduino_config.sx128x_max_power = yamlConfig["Lora"]["SX128X_MAX_POWER"].as<int>(13);
            if (yamlConfig["Lora"]["LR1110_MAX_POWER"])
                portduino_config.lr1110_max_power = yamlConfig["Lora"]["LR1110_MAX_POWER"].as<int>(22);
            if (yamlConfig["Lora"]["LR1120_MAX_POWER"])
                portduino_config.lr1120_max_power = yamlConfig["Lora"]["LR1120_MAX_POWER"].as<int>(13);
            if (yamlConfig["Lora"]["LR2021_MAX_POWER"])
                portduino_config.lr2021_max_power = yamlConfig["Lora"]["LR2021_MAX_POWER"].as<int>(22);
            if (yamlConfig["Lora"]["LR2021_MAX_POWER_HF"])
                portduino_config.lr2021_max_power_hf = yamlConfig["Lora"]["LR2021_MAX_POWER_HF"].as<int>(12);
            if (yamlConfig["Lora"]["RF95_MAX_POWER"])
                portduino_config.rf95_max_power = yamlConfig["Lora"]["RF95_MAX_POWER"].as<int>(20);

            if (yamlConfig["Lora"]["TX_GAIN_LORA"]) {
                YAML::Node tx_gain_node = yamlConfig["Lora"]["TX_GAIN_LORA"];
                if (tx_gain_node.IsSequence() && tx_gain_node.size() != 0) {
                    portduino_config.num_pa_points = min(tx_gain_node.size(), std::size(portduino_config.tx_gain_lora));
                    for (int i = 0; i < portduino_config.num_pa_points; i++) {
                        portduino_config.tx_gain_lora[i] = tx_gain_node[i].as<int>();
                    }
                } else {
                    portduino_config.num_pa_points = 1;
                    portduino_config.tx_gain_lora[0] = tx_gain_node.as<int>(0);
                }
            }

            if (portduino_config.lora_module != use_autoconf && portduino_config.lora_module != use_simradio &&
                portduino_config.lora_module != use_transparent && !portduino_config.force_simradio) {
                portduino_config.dio2_as_rf_switch = yamlConfig["Lora"]["DIO2_AS_RF_SWITCH"].as<bool>(false);
                portduino_config.dio3_tcxo_voltage = yamlConfig["Lora"]["DIO3_TCXO_VOLTAGE"].as<float>(0) * 1000;
                if (portduino_config.dio3_tcxo_voltage == 0 && yamlConfig["Lora"]["DIO3_TCXO_VOLTAGE"].as<bool>(false)) {
                    portduino_config.dio3_tcxo_voltage = 1800; // default millivolts for "true"
                }
                // A written-out false or 0 asks for DIO3 to be left alone, which stores the same as
                // an absent key. Kept apart so --check can see it contradict TCXO_OPTIONAL.
                portduino_config.dio3_tcxo_voltage_disabled =
                    yamlConfig["Lora"]["DIO3_TCXO_VOLTAGE"] && portduino_config.dio3_tcxo_voltage == 0;
                portduino_config.dio3_tcxo_delay_us = yamlConfig["Lora"]["DIO3_TCXO_DELAY_US"].as<int>(0);
                // Try both oscillators rather than requiring the user to know which is fitted.
                portduino_config.tcxo_optional = yamlConfig["Lora"]["TCXO_OPTIONAL"].as<bool>(false);

                // backwards API compatibility and to globally set gpiochip once
                portduino_config.lora_default_gpiochip = yamlConfig["Lora"]["gpiochip"].as<int>(0);
                for (auto this_pin : portduino_config.all_pins) {
                    if (this_pin->config_section == "Lora") {
                        readGPIOFromYaml(yamlConfig["Lora"][this_pin->config_name], *this_pin);
                    }
                }
            }

            if (yamlConfig["Lora"]["Enable_Pins"]) {
                for (auto extra_pin : yamlConfig["Lora"]["Enable_Pins"]) {
                    portduino_config.extra_pins.push_back(pinMapping());
                    portduino_config.extra_pins.back().config_section = "Lora";
                    portduino_config.extra_pins.back().config_name = "Enable_Pins";
                    portduino_config.extra_pins.back().enabled = true;
                    portduino_config.extra_pins.back().default_high = true;
                    readGPIOFromYaml(extra_pin, portduino_config.extra_pins.back());
                }
            }

            portduino_config.spiSpeed = yamlConfig["Lora"]["spiSpeed"].as<int>(2000000);
            if (yamlConfig["Lora"]["IgnoreRelayNodes"]) {
                const YAML::Node relayNodes = yamlConfig["Lora"]["IgnoreRelayNodes"];
                if (!relayNodes.IsSequence()) {
                    std::cout << "Lora.IgnoreRelayNodes must be a list of node numbers!" << std::endl;
                    if (!configCheck)
                        exit(EXIT_FAILURE);
                } else {
                    for (const auto &entry : relayNodes) {
                        uint32_t node = 0;
                        if (!nodeNumberFromYaml(entry, node)) {
                            const std::string written = entry.Scalar().empty() ? entry.Tag() : entry.Scalar();
                            std::cout << "Lora.IgnoreRelayNodes: '" << written << "' is not a node number!" << std::endl;
                            if (!configCheck)
                                exit(EXIT_FAILURE);
                            continue;
                        }
                        if (std::find(portduino_config.ignore_relay_nodes.begin(), portduino_config.ignore_relay_nodes.end(),
                                      node) == portduino_config.ignore_relay_nodes.end())
                            portduino_config.ignore_relay_nodes.push_back(node);
                    }
                }
            }
            portduino_config.lora_usb_serial_num = yamlConfig["Lora"]["USB_Serialnum"].as<std::string>("");
            portduino_config.lora_usb_pid = yamlConfig["Lora"]["USB_PID"].as<int>(0x5512);
            portduino_config.lora_usb_vid = yamlConfig["Lora"]["USB_VID"].as<int>(0x1A86);

            portduino_config.lora_spi_dev = yamlConfig["Lora"]["spidev"].as<std::string>("spidev0.0");
            if (portduino_config.lora_module == use_transparent) {
                portduino_config.lora_spi_dev = ""; // the radio is on the other node, so leave the SPI bus alone
            } else if (portduino_config.lora_spi_dev != "ch341") {
                if (portduino_config.lora_spi_dev.rfind("/dev/", 0) != 0)
                    portduino_config.lora_spi_dev = "/dev/" + portduino_config.lora_spi_dev;
                const int host = spiHostFromDevicePath(portduino_config.lora_spi_dev);
                if (host >= 0) {
                    portduino_config.lora_spi_dev_int = host;
                    // Let a display/touchscreen from an earlier config file keep its own bus.
                    // The touchscreen follows the display when it has no spidev of its own.
                    if (portduino_config.display_spi_dev.empty()) {
                        portduino_config.display_spi_dev_int = host;
                        if (portduino_config.touchscreen_spi_dev.empty())
                            portduino_config.touchscreen_spi_dev_int = host;
                    }
                } else {
                    LOG_WARN("Lora.spidev \"%s\" is not a usable spidev path; display and touch keep their own bus",
                             portduino_config.lora_spi_dev.c_str());
                }
            }
            if (yamlConfig["Lora"]["rfswitch_table"]) {
                portduino_config.has_rfswitch_table = true;
                // A later file's table fully replaces an earlier one, matching "last file wins"
                // for every other Lora: key, rather than leaving omitted pins/modes as carryover.
                for (int i = 0; i < 5; i++)
                    portduino_config.rfswitch_dio_num[i] = -1;
                for (int m = 0; m < RFSW_MODE_COUNT; m++) {
                    portduino_config.rfswitch_mode_present[m] = false;
                    portduino_config.rfswitch_mode_high[m] = 0;
                }
                const YAML::Node table = yamlConfig["Lora"]["rfswitch_table"];

                // Store the DIO number as written; the slot it maps to is per-radio. Anything
                // not spelled exactly "DIO<n>" (trailing junk included) leaves the slot unused.
                for (int i = 0; i < 5; i++) {
                    const std::string name = table["pins"][i].as<std::string>("");
                    int dioNum = 0;
                    if (sscanf(name.c_str(), "DIO%d", &dioNum) == 1 && dioNum >= 0 && dioNum <= INT8_MAX &&
                        name == "DIO" + std::to_string(dioNum))
                        portduino_config.rfswitch_dio_num[i] = (int8_t)dioNum;
                }

                for (int m = 0; m < RFSW_MODE_COUNT; m++) {
                    const YAML::Node row = table[kRfSwitchModeNames[m].name];
                    if (!row)
                        continue;
                    portduino_config.rfswitch_mode_present[m] = true;
                    // Fresh mask per row, not OR'd onto whatever was there - a re-parse must be able
                    // to clear a slot back to LOW, not just add HIGH bits.
                    uint8_t high = 0;
                    for (int i = 0; i < 5; i++)
                        if (row[i].as<std::string>("") == "HIGH")
                            high |= (uint8_t)(1u << i);
                    portduino_config.rfswitch_mode_high[m] = high;
                }
            }
            // IRQ DIO for the LR20x0 driver; unset leaves RadioLib's default of DIO5. LR2021_IRQ_DIO_NUM
            // is the older spelling, read only when the generic key is absent.
            const char *irqDioKey = yamlConfig["Lora"]["IRQ_DIO_NUM"]
                                        ? "IRQ_DIO_NUM"
                                        : (yamlConfig["Lora"]["LR2021_IRQ_DIO_NUM"] ? "LR2021_IRQ_DIO_NUM" : nullptr);
            if (irqDioKey) {
                const int irqDio = yamlConfig["Lora"][irqDioKey].as<int>(-1);
                if (irqDio >= kLr20x0IrqDioMin && irqDio <= kLr20x0IrqDioMax)
                    portduino_config.irq_dio_num = irqDio;
                else {
                    // Back to unset, or a valid value from an earlier config.d file would survive the
                    // warning and be used in place of the default it promises.
                    portduino_config.irq_dio_num = -1;
                    LOG_WARN("Lora.%s is %d, outside DIO%d-DIO%d; ignoring it and using the radio default", irqDioKey, irqDio,
                             kLr20x0IrqDioMin, kLr20x0IrqDioMax);
                }
            }
        }
        readGPIOFromYaml(yamlConfig["GPIO"]["User"], portduino_config.userButtonPin);
        if (yamlConfig["GPS"]) {
            std::string serialPath = yamlConfig["GPS"]["SerialPath"].as<std::string>("");
            if (serialPath != "") {
                Serial1.setPath(serialPath);
                portduino_config.gps_serial_path = serialPath;
                portduino_config.has_gps = 1;
            }
            std::string gpsdHost = yamlConfig["GPS"]["GpsdHost"].as<std::string>("");
            if (!gpsdHost.empty()) {
                if (portduino_config.has_gps) {
                    LOG_WARN("GPS config: both SerialPath and GpsdHost are set; GpsdHost takes priority");
                }
                int gpsdPort = yamlConfig["GPS"]["GpsdPort"].as<int>(2947);
                if (gpsdPort < 1 || gpsdPort > 65535) {
                    LOG_ERROR("GPS config: GpsdPort %d is out of range [1, 65535]; ignoring GPS config", gpsdPort);
                } else {
                    portduino_config.gpsd_host = gpsdHost;
                    portduino_config.gpsd_port = gpsdPort;
                    portduino_config.has_gps = 1;
                }
            }
        }
        // Only a file that names Path changes it, so a later config.d file cannot clear it by omission.
        if (yamlConfig["SerialModule"] && yamlConfig["SerialModule"]["Path"]) {
            portduino_config.serial_module_path = yamlConfig["SerialModule"]["Path"].as<std::string>("");
        }
        if (yamlConfig["GPIO"]["ExtraPins"]) {
            for (auto extra_pin : yamlConfig["GPIO"]["ExtraPins"]) {
                portduino_config.extra_pins.push_back(pinMapping());
                portduino_config.extra_pins.back().config_section = "GPIO";
                portduino_config.extra_pins.back().config_name = "ExtraPins";
                portduino_config.extra_pins.back().enabled = true;
                readGPIOFromYaml(extra_pin, portduino_config.extra_pins.back());
            }
        }

        if (yamlConfig["I2C"]) {
            portduino_config.i2cdev = yamlConfig["I2C"]["I2CDevice"].as<std::string>("");
        }
        peripheralsRead(yamlConfig);
        if (yamlConfig["Display"]) {

            for (const auto &screen_name : portduino_config.screen_names) {
                if (yamlConfig["Display"]["Panel"].as<std::string>("") == screen_name.second)
                    portduino_config.displayPanel = screen_name.first;
            }
            portduino_config.displayHeight = yamlConfig["Display"]["Height"].as<int>(0);
            portduino_config.displayWidth = yamlConfig["Display"]["Width"].as<int>(0);

            readGPIOFromYaml(yamlConfig["Display"]["DC"], portduino_config.displayDC, -1);
            readGPIOFromYaml(yamlConfig["Display"]["CS"], portduino_config.displayCS, -1);
            readGPIOFromYaml(yamlConfig["Display"]["Backlight"], portduino_config.displayBacklight, -1);
            readGPIOFromYaml(yamlConfig["Display"]["BacklightPWMChannel"], portduino_config.displayBacklightPWMChannel, -1);
            readGPIOFromYaml(yamlConfig["Display"]["Reset"], portduino_config.displayReset, -1);

            portduino_config.displayBacklightInvert = yamlConfig["Display"]["BacklightInvert"].as<bool>(false);
            portduino_config.displayRGBOrder = yamlConfig["Display"]["RGBOrder"].as<bool>(false);
            portduino_config.displayOffsetX = yamlConfig["Display"]["OffsetX"].as<int>(0);
            portduino_config.displayOffsetY = yamlConfig["Display"]["OffsetY"].as<int>(0);
            portduino_config.displayRotate = yamlConfig["Display"]["Rotate"].as<bool>(false);
            portduino_config.displayOffsetRotate = yamlConfig["Display"]["OffsetRotate"].as<int>(1);
            portduino_config.displayInvert = yamlConfig["Display"]["Invert"].as<bool>(false);
            portduino_config.displayBusFrequency = yamlConfig["Display"]["BusFrequency"].as<int>(40000000);
            if (yamlConfig["Display"]["spidev"]) {
                portduino_config.display_spi_dev = yamlConfig["Display"]["spidev"].as<std::string>("spidev0.1");
                if (!portduino_config.display_spi_dev.empty()) {
                    if (portduino_config.display_spi_dev.rfind("/dev/", 0) != 0)
                        portduino_config.display_spi_dev = "/dev/" + portduino_config.display_spi_dev;
                    const int host = spiHostFromDevicePath(portduino_config.display_spi_dev);
                    if (host >= 0) {
                        portduino_config.display_spi_dev_int = host;
                        if (portduino_config.touchscreen_spi_dev.empty())
                            portduino_config.touchscreen_spi_dev_int = host;
                    } else {
                        LOG_WARN("Display.spidev \"%s\" is not a usable spidev path", portduino_config.display_spi_dev.c_str());
                    }
                }
            }
#if !defined(HAS_HUB75_NATIVE)
            if (portduino_config.displayPanel == hub75 && !configCheck) {
                // --check still validates the rest of the file and reports this as a
                // finding, so it must not exit from inside the load.
                std::cerr << "HUB75 display panel selected, but this build does not support HUB75" << std::endl;
                exit(EXIT_FAILURE);
            }
#endif
            // HUB75 RGB matrix (Raspberry Pi). Options map onto rgb_matrix::RGBMatrix::Options +
            // RuntimeOptions; the library owns its GPIO pins so nothing is read via readGPIOFromYaml.
            if (portduino_config.displayPanel == hub75 && yamlConfig["Display"]["HUB75"]) {
                YAML::Node hub75 = yamlConfig["Display"]["HUB75"];
                portduino_config.hub75_hardware_mapping = hub75["HardwareMapping"].as<std::string>("regular");
                portduino_config.hub75_rows = hub75["Rows"].as<int>(64);
                portduino_config.hub75_cols = hub75["Cols"].as<int>(64);
                portduino_config.hub75_chain_length = hub75["ChainLength"].as<int>(1);
                portduino_config.hub75_parallel = hub75["Parallel"].as<int>(1);
                portduino_config.hub75_pwm_bits = hub75["PWMBits"].as<int>(11);
                portduino_config.hub75_pwm_lsb_nanoseconds = hub75["PWMLSBNanoseconds"].as<int>(130);
                portduino_config.hub75_brightness = hub75["Brightness"].as<int>(100);
                portduino_config.hub75_scan_mode = hub75["ScanMode"].as<int>(0);
                portduino_config.hub75_row_address_type = hub75["RowAddressType"].as<int>(0);
                portduino_config.hub75_multiplexing = hub75["Multiplexing"].as<int>(0);
                portduino_config.hub75_disable_hardware_pulsing = hub75["DisableHardwarePulsing"].as<bool>(false);
                portduino_config.hub75_show_refresh_rate = hub75["ShowRefreshRate"].as<bool>(false);
                portduino_config.hub75_inverse_colors = hub75["InverseColors"].as<bool>(false);
                portduino_config.hub75_led_rgb_sequence = hub75["RGBSequence"].as<std::string>("RGB");
                portduino_config.hub75_pixel_mapper_config = hub75["PixelMapper"].as<std::string>("");
                portduino_config.hub75_panel_type = hub75["PanelType"].as<std::string>("");
                portduino_config.hub75_limit_refresh_rate_hz = hub75["LimitRefreshRateHz"].as<int>(0);
                portduino_config.hub75_gpio_slowdown = hub75["GPIOSlowdown"].as<int>(1);
                // The BaseUI framebuffer geometry is the full panel size in pixels.
                portduino_config.displayWidth = portduino_config.hub75_cols * portduino_config.hub75_chain_length;
                portduino_config.displayHeight = portduino_config.hub75_rows * portduino_config.hub75_parallel;
            }
        }
        if (yamlConfig["Touchscreen"]) {
            if (yamlConfig["Touchscreen"]["Module"].as<std::string>("") == "XPT2046")
                portduino_config.touchscreenModule = xpt2046;
            else if (yamlConfig["Touchscreen"]["Module"].as<std::string>("") == "STMPE610")
                portduino_config.touchscreenModule = stmpe610;
            else if (yamlConfig["Touchscreen"]["Module"].as<std::string>("") == "GT911")
                portduino_config.touchscreenModule = gt911;
            else if (yamlConfig["Touchscreen"]["Module"].as<std::string>("") == "FT5x06")
                portduino_config.touchscreenModule = ft5x06;

            readGPIOFromYaml(yamlConfig["Touchscreen"]["CS"], portduino_config.touchscreenCS, -1);
            readGPIOFromYaml(yamlConfig["Touchscreen"]["IRQ"], portduino_config.touchscreenIRQ, -1);

            portduino_config.touchscreenBusFrequency = yamlConfig["Touchscreen"]["BusFrequency"].as<int>(1000000);
            portduino_config.touchscreenRotate = yamlConfig["Touchscreen"]["Rotate"].as<int>(-1);
            portduino_config.touchscreenI2CAddr = yamlConfig["Touchscreen"]["I2CAddr"].as<int>(-1);
            if (yamlConfig["Touchscreen"]["spidev"]) {
                portduino_config.touchscreen_spi_dev = yamlConfig["Touchscreen"]["spidev"].as<std::string>("");
                if (!portduino_config.touchscreen_spi_dev.empty()) {
                    if (portduino_config.touchscreen_spi_dev.rfind("/dev/", 0) != 0)
                        portduino_config.touchscreen_spi_dev = "/dev/" + portduino_config.touchscreen_spi_dev;
                    const int host = spiHostFromDevicePath(portduino_config.touchscreen_spi_dev);
                    if (host >= 0)
                        portduino_config.touchscreen_spi_dev_int = host;
                    else
                        LOG_WARN("Touchscreen.spidev \"%s\" is not a usable spidev path",
                                 portduino_config.touchscreen_spi_dev.c_str());
                }
            }
        }
        if (yamlConfig["Input"]) {
            portduino_config.keyboardDevice = (yamlConfig["Input"]["KeyboardDevice"]).as<std::string>("");
            portduino_config.pointerDevice = (yamlConfig["Input"]["PointerDevice"]).as<std::string>("");
            portduino_config.joystickDevice = (yamlConfig["Input"]["JoystickDevice"]).as<std::string>("");
            if (yamlConfig["Input"]["JoystickButtons"]) {
                // action name -> evdev button code (hex like 0x122 or decimal), or a list of codes
                // so several physical buttons drive the same action. Stored inverted as
                // code -> lowercase action name for the driver to look up per keypress.
                for (const auto &button : yamlConfig["Input"]["JoystickButtons"]) {
                    std::string action = button.first.as<std::string>("");
                    for (auto &c : action)
                        c = tolower(c);
                    if (action == "")
                        continue;
                    // A bare scalar is just a one-entry list.
                    std::vector<YAML::Node> codeNodes;
                    if (button.second.IsSequence())
                        for (const auto &codeNode : button.second)
                            codeNodes.push_back(codeNode);
                    else
                        codeNodes.push_back(button.second);
                    for (const auto &codeNode : codeNodes) {
                        int code = 0;
                        try {
                            // base 0 accepts hex (0x122) or decimal; a malformed value just skips this entry.
                            code = std::stoi(codeNode.as<std::string>(""), nullptr, 0);
                        } catch (const std::exception &) {
                            code = 0;
                        }
                        if (code != 0)
                            portduino_config.joystickButtons[code] = action;
                    }
                }
            }

            // Only when present, so a later config.d file with its own Input section keeps it.
            if (yamlConfig["Input"]["ArcadeBonnet"])
                portduino_config.arcadeBonnetAddress = yamlConfig["Input"]["ArcadeBonnet"].as<int>(0);
            if (yamlConfig["Input"]["ArcadeBonnetButtons"]) {
                // action name -> bonnet button name (1A..1F) or a list of them, stored inverted as
                // expander bit -> lowercase action, like JoystickButtons.
                for (const auto &button : yamlConfig["Input"]["ArcadeBonnetButtons"]) {
                    std::string action = button.first.as<std::string>("");
                    for (auto &c : action)
                        c = tolower(c);
                    if (action == "")
                        continue;
                    std::vector<YAML::Node> pinNodes;
                    if (button.second.IsSequence())
                        for (const auto &pinNode : button.second)
                            pinNodes.push_back(pinNode);
                    else
                        pinNodes.push_back(button.second);
                    for (const auto &pinNode : pinNodes) {
                        const int bit = arcadeBonnetPinBit(pinNode.as<std::string>(""));
                        if (bit >= 0)
                            portduino_config.arcadeBonnetButtons[bit] = action;
                    }
                }
            }

            readGPIOFromYaml(yamlConfig["Input"]["User"], portduino_config.userButtonPin);
            readGPIOFromYaml(yamlConfig["Input"]["TrackballUp"], portduino_config.tbUpPin);
            readGPIOFromYaml(yamlConfig["Input"]["TrackballDown"], portduino_config.tbDownPin);
            readGPIOFromYaml(yamlConfig["Input"]["TrackballLeft"], portduino_config.tbLeftPin);
            readGPIOFromYaml(yamlConfig["Input"]["TrackballRight"], portduino_config.tbRightPin);
            readGPIOFromYaml(yamlConfig["Input"]["TrackballPress"], portduino_config.tbPressPin);

            if (yamlConfig["Input"]["TrackballDirection"].as<std::string>("RISING") == "RISING") {
                portduino_config.tbDirection = 4;
            } else if (yamlConfig["Input"]["TrackballDirection"].as<std::string>("RISING") == "FALLING") {
                portduino_config.tbDirection = 3;
            }
        }

        if (yamlConfig["Webserver"]) {
            portduino_config.webserverport = (yamlConfig["Webserver"]["Port"]).as<int>(-1);
            portduino_config.webserver_http_port = (yamlConfig["Webserver"]["HTTPPort"]).as<int>(-1);
            portduino_config.webserver_http_bind_all = (yamlConfig["Webserver"]["HTTPBindAll"]).as<bool>(false);
            portduino_config.webserver_hostname = (yamlConfig["Webserver"]["Hostname"]).as<std::string>("");
            portduino_config.webserver_root_path =
                (yamlConfig["Webserver"]["RootPath"]).as<std::string>("/usr/share/meshtasticd/web");
            portduino_config.webserver_ssl_key_path =
                hostConfigPath((yamlConfig["Webserver"]["SSLKey"]).as<std::string>("/etc/meshtasticd/ssl/private_key.pem"));
            portduino_config.webserver_ssl_cert_path =
                hostConfigPath((yamlConfig["Webserver"]["SSLCert"]).as<std::string>("/etc/meshtasticd/ssl/certificate.pem"));
        }

        if (yamlConfig["Bluetooth"]) {
            // Assign per key, not per section. loadConfig() runs once for every file in config.d, so
            // reading an absent key as its default would let a later file that names only one of
            // these silently reset the other -- `AdapterId: hci1` alone would turn Bluetooth off,
            // and `Enabled: true` alone would drag the adapter back to hci0. Only what a file
            // actually says should override what an earlier one set.
            if (yamlConfig["Bluetooth"]["Enabled"])
                portduino_config.bluetooth_enabled = (yamlConfig["Bluetooth"]["Enabled"]).as<bool>(false);
            if (yamlConfig["Bluetooth"]["AdapterId"])
                portduino_config.bluetooth_adapter = (yamlConfig["Bluetooth"]["AdapterId"]).as<std::string>("hci0");
        }

        if (yamlConfig["HostMetrics"]) {
            portduino_config.hostMetrics_channel = (yamlConfig["HostMetrics"]["Channel"]).as<int>(0);
            portduino_config.hostMetrics_interval = (yamlConfig["HostMetrics"]["ReportInterval"]).as<int>(0);
            portduino_config.hostMetrics_user_command = (yamlConfig["HostMetrics"]["UserStringCommand"]).as<std::string>("");
        }

        // An empty `Sensors:` is null; skip it like any other empty section.
        if (yamlConfig["Sensors"] && !yamlConfig["Sensors"].IsNull()) {
            const YAML::Node sensors = yamlConfig["Sensors"];
            if (!sensors.IsSequence()) {
                std::cout << "Sensors must be a list of entries with a Type and a Command!" << std::endl;
                if (!configCheck)
                    exit(EXIT_FAILURE);
            } else {
                // Appended, like Security.AdminKeys, so each file in config.d can add its own sensors.
                for (const auto &entry : sensors) {
                    if (!entry.IsMap()) {
                        std::cout << "Sensors: each entry needs a Type and a Command!" << std::endl;
                        if (!configCheck)
                            exit(EXIT_FAILURE);
                        continue;
                    }
                    const std::string type = entry["Type"].as<std::string>("");
                    commandSensorConfig sensor;
                    sensor.type = CommandSensorFields::canonicalType(type);
                    sensor.command = entry["Command"].as<std::string>("");
                    sensor.scale = entry["Scale"].as<float>(1.0f);
                    if (!std::isfinite(sensor.scale))
                        sensor.scale = 1.0f;
                    if (sensor.type.empty() || sensor.command.empty()) {
                        if (sensor.type.empty())
                            std::cout << "Sensors: '" << type
                                      << "' is not a known Type. Valid: " << CommandSensorFields::knownTypes() << std::endl;
                        else
                            std::cout << "Sensors: the " << sensor.type << " entry has no Command!" << std::endl;
                        if (!configCheck)
                            exit(EXIT_FAILURE);
                        continue;
                    }
                    portduino_config.command_sensors.push_back(sensor);
                }
            }
        }

        if (yamlConfig["Security"] && yamlConfig["Security"]["AdminKeys"]) {
            const YAML::Node keys = yamlConfig["Security"]["AdminKeys"];
            if (!keys.IsSequence()) {
                std::cout << "Security.AdminKeys must be a list of base64 public keys!" << std::endl;
                if (!configCheck)
                    exit(EXIT_FAILURE);
            } else {
                // Appended, not assigned: loadConfig() runs once per file in config.d, so an
                // operator can drop in a file per admin. Duplicates are dropped, since each key
                // costs a trial decryption in Router's admin-key fallback.
                for (const auto &entry : keys) {
                    const std::string text = entry.as<std::string>("");
                    std::array<uint8_t, 32> key;
                    if (!adminKeyFromBase64(text, key)) {
                        std::cout << "Security.AdminKeys: '" << text << "' is not a 32-byte base64 public key!" << std::endl;
                        if (!configCheck)
                            exit(EXIT_FAILURE);
                        continue;
                    }
                    if (std::find(portduino_config.admin_keys.begin(), portduino_config.admin_keys.end(), key) !=
                        portduino_config.admin_keys.end())
                        continue;
                    if (portduino_config.admin_keys.size() >= PORTDUINO_MAX_ADMIN_KEYS) {
                        std::cout << "Security.AdminKeys: at most " << PORTDUINO_MAX_ADMIN_KEYS
                                  << " admin keys are supported, ignoring the rest!" << std::endl;
                        break;
                    }
                    portduino_config.admin_keys.push_back(key);
                }
            }
        }

        // Only when the key is present, so a later file in config.d can turn it off again.
        if (yamlConfig["Security"] && yamlConfig["Security"]["DMShell"])
            portduino_config.dmshell_enabled = (yamlConfig["Security"]["DMShell"]).as<bool>(false);

        if (yamlConfig["Config"]) {
            portduino_config.has_config_overrides = true;
            if (yamlConfig["Config"]["DisplayMode"]) {
                portduino_config.has_configDisplayMode = true;
                if ((yamlConfig["Config"]["DisplayMode"]).as<std::string>("") == "TWOCOLOR") {
                    portduino_config.configDisplayMode = meshtastic_Config_DisplayConfig_DisplayMode_TWOCOLOR;
                } else if ((yamlConfig["Config"]["DisplayMode"]).as<std::string>("") == "INVERTED") {
                    portduino_config.configDisplayMode = meshtastic_Config_DisplayConfig_DisplayMode_INVERTED;
                } else if ((yamlConfig["Config"]["DisplayMode"]).as<std::string>("") == "COLOR") {
                    portduino_config.configDisplayMode = meshtastic_Config_DisplayConfig_DisplayMode_COLOR;
                } else {
                    portduino_config.configDisplayMode = meshtastic_Config_DisplayConfig_DisplayMode_DEFAULT;
                }
            }
            if (yamlConfig["Config"]["StatusMessage"]) {
                portduino_config.has_statusMessage = true;
                portduino_config.statusMessage = (yamlConfig["Config"]["StatusMessage"]).as<std::string>("");
            }
            if ((yamlConfig["Config"]["EnableUDP"]).as<bool>(false)) {
                portduino_config.enable_UDP = true;
            }
        }

        if (yamlConfig["General"]) {
            if (yamlConfig["General"]["MaxNodes"])
                portduino_config.MaxNodes = (yamlConfig["General"]["MaxNodes"]).as<int>(200);
            if (yamlConfig["General"]["MaxMessageQueue"])
                portduino_config.maxtophone = (yamlConfig["General"]["MaxMessageQueue"]).as<int>(100);
            if (yamlConfig["General"]["ConfigDirectory"])
                portduino_config.config_directory =
                    hostConfigPath((yamlConfig["General"]["ConfigDirectory"]).as<std::string>(""));
            if (yamlConfig["General"]["AvailableDirectory"])
                portduino_config.available_directory = hostConfigPath(
                    (yamlConfig["General"]["AvailableDirectory"]).as<std::string>("/etc/meshtasticd/available.d/"));
            if ((yamlConfig["General"]["MACAddress"]).as<std::string>("") != "" &&
                (yamlConfig["General"]["MACAddressSource"]).as<std::string>("") != "") {
                // --check reports this as a finding against the file it came from, so
                // exiting here would kill the report before it is printed.
                if (!configCheck) {
                    std::cout << "Cannot set both MACAddress and MACAddressSource!" << std::endl;
                    exit(EXIT_FAILURE);
                }
            }
            if (checkConfigPort && yamlConfig["General"]["APIPort"]) {
                int apiPort = (yamlConfig["General"]["APIPort"]).as<int>(-1);
                if (apiPort > 1023 && apiPort < 65536) {
                    portduino_config.api_port = apiPort;
                    TCPPort = (portduino_config.api_port);
                } else {
                    portduino_config.has_api_port_rejected = true;
                    portduino_config.api_port_rejected = apiPort;
                }
            }
            if (yamlConfig["General"]["MACAddress"] || yamlConfig["General"]["MACAddressSource"]) {
                portduino_config.mac_address = (yamlConfig["General"]["MACAddress"]).as<std::string>("");
                if (portduino_config.mac_address != "") {
                    portduino_config.mac_address_explicit = true;
                    portduino_config.mac_address_source = "";
                } else if ((yamlConfig["General"]["MACAddressSource"]).as<std::string>("") != "") {
                    portduino_config.mac_address_explicit = false;
                    portduino_config.mac_address_source = (yamlConfig["General"]["MACAddressSource"]).as<std::string>("");
                    std::ifstream infile("/sys/class/net/" + portduino_config.mac_address_source + "/address");
                    std::getline(infile, portduino_config.mac_address);
                } else {
                    portduino_config.mac_address_explicit = false;
                    portduino_config.mac_address_source = "";
                }

                std::erase(portduino_config.mac_address, ':');
            }
        }
    } catch (YAML::Exception &e) {
        // The check report repeats this against the file it came from, so printing it
        // here too would only put a stray line above the report.
        if (!configCheck)
            std::cout << "*** Exception " << e.what() << std::endl;
        return false;
    }
    return true;
}
#endif // !ARCH_PORTDUINO_WASM

// Accepts `0xea618fb4` (yaml-cpp reads this as a number), `!a28e145b` (a local YAML tag on an empty
// scalar), or decimal. Node number 0 is refused: its low byte would collide with NO_RELAY_NODE.
#ifndef ARCH_PORTDUINO_WASM
bool nodeNumberFromYaml(const YAML::Node &node, uint32_t &out)
{
    if (!node.IsScalar())
        return false;

    std::string text = node.Scalar();
    bool hex = false;
    // An unquoted `!xxxxxxxx` arrives as a tag with an empty scalar; a quoted one as a string.
    if (text.empty() && node.Tag().size() > 1 && node.Tag()[0] == '!') {
        text = node.Tag().substr(1);
        hex = true;
    } else if (!text.empty() && text[0] == '!') {
        text = text.substr(1);
        hex = true;
    }
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text = text.substr(2);
        hex = true;
    }
    if (text.empty() || text.size() > (hex ? 8 : 10))
        return false;

    uint64_t value = 0;
    for (char c : text) {
        int digit;
        if (c >= '0' && c <= '9')
            digit = c - '0';
        else if (hex && c >= 'a' && c <= 'f')
            digit = c - 'a' + 10;
        else if (hex && c >= 'A' && c <= 'F')
            digit = c - 'A' + 10;
        else
            return false;
        value = value * (hex ? 16 : 10) + static_cast<uint64_t>(digit);
    }
    if (value == 0 || value > UINT32_MAX)
        return false;
    out = static_cast<uint32_t>(value);
    return true;
}
#endif // !ARCH_PORTDUINO_WASM

// https://stackoverflow.com/questions/874134/find-out-if-string-ends-with-another-string-in-c
static bool ends_with(std::string_view str, std::string_view suffix)
{
    return str.size() >= suffix.size() && str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static int base64Value(char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+' || c == '-') // '-' and '_' so a base64url-encoded key is accepted too
        return 62;
    if (c == '/' || c == '_')
        return 63;
    return -1;
}

// Decodes a 32-byte public key as the apps and the CLI print it. Anything that is not exactly 32
// bytes of canonical base64 is refused rather than zero-padded: a truncated admin key would
// silently authorize the wrong peer.
bool adminKeyFromBase64(const std::string &text, std::array<uint8_t, 32> &out)
{
    uint32_t accum = 0;
    int bits = 0;
    size_t written = 0;
    for (char c : text) {
        if (isspace(static_cast<unsigned char>(c)) || c == '=')
            continue;
        const int value = base64Value(c);
        if (value < 0)
            return false;
        accum = (accum << 6) | static_cast<uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (written >= out.size())
                return false;
            out[written++] = static_cast<uint8_t>((accum >> bits) & 0xFF);
        }
    }
    return written == out.size() && (accum & ((1u << bits) - 1)) == 0;
}

std::string adminKeyToBase64(const std::array<uint8_t, 32> &key)
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(44);
    for (size_t i = 0; i < key.size(); i += 3) {
        const size_t remaining = key.size() - i;
        uint32_t chunk = static_cast<uint32_t>(key[i]) << 16;
        if (remaining > 1)
            chunk |= static_cast<uint32_t>(key[i + 1]) << 8;
        if (remaining > 2)
            chunk |= key[i + 2];
        out += alphabet[(chunk >> 18) & 0x3F];
        out += alphabet[(chunk >> 12) & 0x3F];
        out += remaining > 1 ? alphabet[(chunk >> 6) & 0x3F] : '=';
        out += remaining > 2 ? alphabet[chunk & 0x3F] : '=';
    }
    return out;
}

static bool parseSpidevNumber(const char *&cursor, unsigned &value)
{
    if (*cursor < '0' || *cursor > '9')
        return false;
    value = 0;
    while (*cursor >= '0' && *cursor <= '9') {
        const unsigned digit = (unsigned)(*cursor - '0');
        if (value > (std::numeric_limits<unsigned>::max() - digit) / 10)
            return false;
        value = value * 10 + digit;
        ++cursor;
    }
    return true;
}

int spiHostFromDevicePath(const std::string &devicePath)
{
    std::string name = devicePath;
    const std::string devPrefix = "/dev/";
    if (name.rfind(devPrefix, 0) == 0)
        name.erase(0, devPrefix.size());

    if (name.rfind("spidev", 0) != 0)
        return -1;

    // Digit-only fields: reject signs, whitespace and overflow rather than
    // letting scanf's %u accept them.
    const char *cursor = name.c_str() + 6;
    unsigned bus = 0;
    unsigned device = 0;
    if (!parseSpidevNumber(cursor, bus) || *cursor++ != '.' || !parseSpidevNumber(cursor, device) || *cursor != '\0')
        return -1;
    // HardwareSPI turns the bus into one decimal character and the device into a
    // signed high nibble, so only 0-9 and 0-7 round-trip through it.
    if (bus > 9 || device > 7)
        return -1;
    return (int)(bus | (device << 4));
}

bool MAC_from_string(std::string mac_str, uint8_t *dmac)
{
    std::erase(mac_str, ':');
    if (mac_str.length() != 12) {
        return false;
    }
    // Validate every character is a hex digit before parsing. std::stoi
    // would otherwise skip leading whitespace and silently truncate at the
    // first non-digit, which is too lenient for a MAC address.
    for (char c : mac_str) {
        if (!isxdigit(static_cast<unsigned char>(c))) {
            return false;
        }
    }
    // Parse into a temporary so dmac is not partially modified if a later
    // byte fails. At least one caller in getMacAddr() ignores the bool
    // return, so leaving stale bytes in dmac on failure would silently
    // produce a wrong MAC.
    uint8_t tmp[6];
    try {
        for (int i = 0; i < 6; i++) {
            tmp[i] = static_cast<uint8_t>(std::stoi(mac_str.substr(i * 2, 2), nullptr, 16));
        }
    } catch (const std::exception &) {
        return false;
    }
    memcpy(dmac, tmp, 6);
    return true;
}

// Captured output beyond this is drained and dropped; nothing that reads it wants more.
static constexpr size_t EXEC_MAX_OUTPUT = 4096;

ExecResult execCommand(const char *cmd, uint32_t timeoutMs, std::string &output)
{
    output.clear();
#if defined(ARCH_PORTDUINO_WASM)
    (void)cmd; // no shell/popen in the browser - shell-outs degrade to empty
    (void)timeoutMs;
    return ExecResult::NotStarted;
#elif defined(_WIN32)
    // No process group to kill here, so the timeout is not enforced on Windows.
    (void)timeoutMs;
    FILE *pipe = popen(cmd, "r");
    if (!pipe)
        return ExecResult::NotStarted;
    std::array<char, 128> buffer;
    while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) != nullptr)
        if (output.size() < EXEC_MAX_OUTPUT)
            output += buffer.data();
    return pclose(pipe) == 0 ? ExecResult::Ok : ExecResult::Failed;
#else
    int fds[2];
    if (pipe(fds) != 0)
        return ExecResult::NotStarted;
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    // Its own process group, so a timeout can kill the whole pipeline and not just the shell.
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);

    char shell[] = "/bin/sh";
    char dashC[] = "-c";
    std::string command(cmd);
    char *argv[] = {shell, dashC, &command[0], nullptr};
    pid_t pid;
    const int spawnError = posix_spawn(&pid, shell, &actions, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    close(fds[1]);
    if (spawnError != 0) {
        close(fds[0]);
        return ExecResult::NotStarted;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    auto remainingMs = [&deadline]() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
    };

    bool timedOut = false;
    std::array<char, 256> buffer;
    while (true) {
        const auto remaining = remainingMs();
        if (remaining <= 0) {
            timedOut = true;
            break;
        }
        pollfd pfd = {fds[0], POLLIN, 0};
        const int ready = poll(&pfd, 1, static_cast<int>(remaining));
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready == 0) {
            timedOut = true;
            break;
        }
        if (ready < 0)
            break;
        const ssize_t n = read(fds[0], buffer.data(), buffer.size());
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break; // EOF: every writer has closed stdout
        if (output.size() < EXEC_MAX_OUTPUT)
            output.append(buffer.data(), std::min(static_cast<size_t>(n), EXEC_MAX_OUTPUT - output.size()));
    }
    close(fds[0]);

    // A command can close stdout and keep running, so the deadline also bounds the wait for it to exit.
    int status = 0;
    pid_t waited = 0;
    while (!timedOut) {
        waited = waitpid(pid, &status, WNOHANG);
        if (waited < 0 && errno == EINTR)
            continue;
        if (waited != 0)
            break;
        if (remainingMs() <= 0)
            timedOut = true;
        else
            usleep(5000);
    }
    if (timedOut) {
        kill(-pid, SIGKILL);
        do {
            waited = waitpid(pid, &status, 0);
        } while (waited < 0 && errno == EINTR);
        return ExecResult::TimedOut;
    }
    return waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? ExecResult::Ok : ExecResult::Failed;
#endif
}

std::string exec(const char *cmd, uint32_t timeoutMs)
{
    std::string output;
    const ExecResult result = execCommand(cmd, timeoutMs, output);
    if (result == ExecResult::TimedOut)
        LOG_WARN("Command timed out after %ums, killed: %s", static_cast<unsigned>(timeoutMs), cmd);
    else if (result == ExecResult::NotStarted)
        LOG_WARN("Command could not be started: %s", cmd);
    return output;
}

#ifndef ARCH_PORTDUINO_WASM
void readGPIOFromYaml(YAML::Node sourceNode, pinMapping &destPin, int pinDefault)
{
    if (sourceNode.IsMap()) {
        destPin.enabled = true;
        destPin.pin = sourceNode["pin"].as<int>(pinDefault);
        destPin.line = sourceNode["line"].as<int>(destPin.pin);
        destPin.gpiochip = sourceNode["gpiochip"].as<int>(portduino_config.lora_default_gpiochip);
    } else if (sourceNode) { // backwards API compatibility
        destPin.enabled = true;
        destPin.pin = sourceNode.as<int>(pinDefault);
        destPin.line = destPin.pin;
        destPin.gpiochip = portduino_config.lora_default_gpiochip;
    }
}
#endif // !ARCH_PORTDUINO_WASM
