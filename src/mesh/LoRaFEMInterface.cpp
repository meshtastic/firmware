#if HAS_LORA_FEM
#include "LoRaFEMInterface.h"
#include "SafeFile.h"
#include "concurrency/LockGuard.h"
#include "power/PowerHAL.h"
#include <algorithm>

#if defined(ARCH_ESP32)
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp_sleep.h>
#endif

LoRaFEMInterface loraFEMInterface;

static constexpr const char *LNA_AUTO_STATE_FILE = "/prefs/femLnaAuto.bin";
static constexpr uint32_t LNA_AUTO_STATE_MAGIC = 0x4C4E4131; // "LNA1"

// Noise-floor rise when the LNA is switched in at a noise-limited site; measured 23-25 dB on a Heltec V4.3 at 915 MHz
static constexpr int16_t KCT8103L_LNA_GAIN_DB = 23;
static constexpr uint32_t KCT8103L_LNA_SETTLE_US = 1000;

// BQ35LORA900V1M discrete LNA on Station G3 (measured 11-12 dB rise at a noise-limited site)
static constexpr int16_t STATION_G3_LNA_GAIN_DB = 12;
static constexpr uint32_t STATION_G3_LNA_SETTLE_US = 1000;

struct PersistedLnaAuto {
    uint32_t magic;
    uint32_t lnaOn;
};

static void enableFEMPower()
{
#if defined(LORA_PA_POWER)
    bool wasOff = digitalRead(LORA_PA_POWER) != HIGH;
    digitalWrite(LORA_PA_POWER, HIGH);
    if (wasOff) {
        delay(5); // This is an arbitrary 5ms for FEM rail power-up.
    }
#endif
}

#if defined(ARCH_ESP32)
static void releasePinHold(int pin)
{
    if (pin < 0) {
        return;
    }

    gpio_num_t gpio = (gpio_num_t)pin;

#if SOC_RTCIO_HOLD_SUPPORTED
    if (rtc_gpio_is_valid_gpio(gpio)) {
        rtc_gpio_hold_dis(gpio);
        return;
    }
#endif
    if (GPIO_IS_VALID_OUTPUT_GPIO(gpio)) {
        gpio_hold_dis(gpio);
    }
}

static void releaseSleepHolds()
{
#if defined(LORA_PA_POWER)
    releasePinHold(LORA_PA_POWER);
#endif
#ifdef HELTEC_V4
    releasePinHold(LORA_KCT8103L_PA_CSD);
    releasePinHold(LORA_KCT8103L_PA_CTX);
#elif defined(USE_GC1109_PA)
    releasePinHold(LORA_GC1109_PA_EN);
    releasePinHold(LORA_GC1109_PA_TX_EN);
#elif defined(USE_KCT8103L_PA)
    releasePinHold(LORA_KCT8103L_PA_CSD);
    releasePinHold(LORA_KCT8103L_PA_CTX);
#elif defined(USE_STATION_G3_FEM)
    releasePinHold(LORA_STATION_G3_LNA_EN);
#endif
}
#endif

void LoRaFEMInterface::init(void)
{
    lna_can_control = false; // Default is uncontrollable
#if defined(RF_PA_DETECT_PIN)
    pinMode(RF_PA_DETECT_PIN, INPUT);
    high_power_pa = (digitalRead(RF_PA_DETECT_PIN) == RF_PA_HIGH_POWER_VALUE);
    LOG_INFO("Detected %s LoRa PA profile", high_power_pa ? "high-power" : "low-power");
#endif
#ifdef HELTEC_V4
    pinMode(LORA_PA_POWER, OUTPUT);
    digitalWrite(LORA_PA_POWER, HIGH);
    rtc_gpio_hold_dis((gpio_num_t)LORA_PA_POWER);
    delay(1);
    rtc_gpio_hold_dis((gpio_num_t)LORA_KCT8103L_PA_CSD);
    pinMode(LORA_KCT8103L_PA_CSD, INPUT); // detect which FEM is used
    delay(1);
    if (digitalRead(LORA_KCT8103L_PA_CSD) == HIGH) {
        // FEM is KCT8103L
        fem_type = KCT8103L_PA;
        LOG_INFO("Detected KCT8103L LoRa FEM");
        rtc_gpio_hold_dis((gpio_num_t)LORA_KCT8103L_PA_CTX);
        pinMode(LORA_KCT8103L_PA_CSD, OUTPUT);
        digitalWrite(LORA_KCT8103L_PA_CSD, HIGH);
        pinMode(LORA_KCT8103L_PA_CTX, OUTPUT);
        digitalWrite(LORA_KCT8103L_PA_CTX, LOW); // LNA enabled by default
        setLnaControl(LORA_KCT8103L_PA_CTX, LOW, KCT8103L_LNA_GAIN_DB, KCT8103L_LNA_SETTLE_US);
    } else if (digitalRead(LORA_KCT8103L_PA_CSD) == LOW) {
        // FEM is GC1109
        fem_type = GC1109_PA;
        LOG_INFO("Detected GC1109 LoRa FEM");
        // LORA_GC1109_PA_EN and LORA_KCT8103L_PA_CSD are the same pin and do not need to be repeatedly turned off and held.
        //  rtc_gpio_hold_dis((gpio_num_t)LORA_GC1109_PA_EN);
        pinMode(LORA_GC1109_PA_EN, OUTPUT);
        digitalWrite(LORA_GC1109_PA_EN, HIGH);
        pinMode(LORA_GC1109_PA_TX_EN, OUTPUT);
        digitalWrite(LORA_GC1109_PA_TX_EN, LOW);
    } else {
        fem_type = OTHER_FEM_TYPES;
    }
#elif defined(USE_GC1109_PA)
    fem_type = GC1109_PA;
    LOG_INFO("Using GC1109 LoRa FEM");
    pinMode(LORA_PA_POWER, OUTPUT);
    digitalWrite(LORA_PA_POWER, HIGH);
#if defined(ARCH_ESP32)
    rtc_gpio_hold_dis((gpio_num_t)LORA_PA_POWER);
    rtc_gpio_hold_dis((gpio_num_t)LORA_GC1109_PA_EN);
    rtc_gpio_hold_dis((gpio_num_t)LORA_GC1109_PA_TX_EN);
#endif
    delay(1);
    pinMode(LORA_GC1109_PA_EN, OUTPUT);
    digitalWrite(LORA_GC1109_PA_EN, HIGH);
    pinMode(LORA_GC1109_PA_TX_EN, OUTPUT);
    digitalWrite(LORA_GC1109_PA_TX_EN, LOW);
#elif defined(USE_KCT8103L_PA)
    fem_type = KCT8103L_PA;
    LOG_INFO("Using KCT8103L LoRa FEM");
    pinMode(LORA_PA_POWER, OUTPUT);
    digitalWrite(LORA_PA_POWER, HIGH);
#if defined(ARCH_ESP32)
    rtc_gpio_hold_dis((gpio_num_t)LORA_PA_POWER);
    rtc_gpio_hold_dis((gpio_num_t)LORA_KCT8103L_PA_CSD);
    rtc_gpio_hold_dis((gpio_num_t)LORA_KCT8103L_PA_CTX);
#endif
    delay(1);
    pinMode(LORA_KCT8103L_PA_CSD, OUTPUT);
    digitalWrite(LORA_KCT8103L_PA_CSD, HIGH);
    pinMode(LORA_KCT8103L_PA_CTX, OUTPUT);
    digitalWrite(LORA_KCT8103L_PA_CTX, LOW); // LNA enabled by default
    setLnaControl(LORA_KCT8103L_PA_CTX, LOW, KCT8103L_LNA_GAIN_DB, KCT8103L_LNA_SETTLE_US);
#elif defined(USE_KCT8103L_PA_ONLY)
    fem_type = KCT8103L_PA;
    pinMode(LORA_KCT8103L_EN, OUTPUT);
    digitalWrite(LORA_KCT8103L_EN, HIGH);
    delay(1);
    pinMode(LORA_KCT8103L_TX_RX, OUTPUT);
    digitalWrite(LORA_KCT8103L_TX_RX, LOW);
#elif defined(USE_STATION_G3_FEM)
    fem_type = STATION_G3_FEM;
    LOG_INFO("Using Station G3 LoRa FEM");
#if defined(ARCH_ESP32)
    releasePinHold(LORA_STATION_G3_LNA_EN);
#endif
    pinMode(LORA_STATION_G3_LNA_EN, INPUT_PULLDOWN);
    delay(1);
    if (digitalRead(LORA_STATION_G3_LNA_EN) == HIGH) {
        LOG_INFO("Station G3 LNA P jumper installed; LNA hardware-disabled");
    } else {
        pinMode(LORA_STATION_G3_LNA_EN, OUTPUT);
        digitalWrite(LORA_STATION_G3_LNA_EN, LOW); // LNA enabled by default (Active LOW)
        setLnaControl(LORA_STATION_G3_LNA_EN, LOW, STATION_G3_LNA_GAIN_DB, STATION_G3_LNA_SETTLE_US);
    }
#endif
}

void LoRaFEMInterface::setSleepModeEnable(void)
{
#if defined(ARCH_ESP32)
    releaseSleepHolds();
#endif

#ifdef HELTEC_V4
    if (fem_type == GC1109_PA) {
        /*
         * Do not switch the power on and off frequently.
         * After turning off LORA_GC1109_PA_EN, the power consumption has dropped to the uA level.
         */
        digitalWrite(LORA_GC1109_PA_EN, LOW);
        digitalWrite(LORA_GC1109_PA_TX_EN, LOW);
    } else if (fem_type == KCT8103L_PA) {
        // shutdown the PA
        digitalWrite(LORA_KCT8103L_PA_CSD, LOW);
        digitalWrite(LORA_PA_POWER, LOW);
    }
#elif defined(USE_GC1109_PA)
    digitalWrite(LORA_GC1109_PA_EN, LOW);
    digitalWrite(LORA_GC1109_PA_TX_EN, LOW);
#elif defined(USE_KCT8103L_PA)
    // shutdown the PA
    digitalWrite(LORA_KCT8103L_PA_CSD, LOW);
    digitalWrite(LORA_PA_POWER, LOW);
#elif defined(USE_KCT8103L_PA_ONLY)
    // shutdown the PA
    digitalWrite(LORA_KCT8103L_EN, LOW);
#elif defined(USE_STATION_G3_FEM)
    if (lna_can_control) {
        digitalWrite(LORA_STATION_G3_LNA_EN, HIGH);
    }
#endif
}

void LoRaFEMInterface::setTxModeEnable(void)
{
#if defined(ARCH_ESP32)
    releaseSleepHolds();
#endif

#ifdef HELTEC_V4
    if (fem_type == GC1109_PA) {
        digitalWrite(LORA_GC1109_PA_EN, HIGH);    // CSD=1: Chip enabled
        digitalWrite(LORA_GC1109_PA_TX_EN, HIGH); // CPS: 1=full PA, 0=bypass (for RX, CPS is don't care)
    } else if (fem_type == KCT8103L_PA) {
        enableFEMPower();
        digitalWrite(LORA_KCT8103L_PA_CSD, HIGH);
        digitalWrite(LORA_KCT8103L_PA_CTX, HIGH);
    }
#elif defined(USE_GC1109_PA)
    digitalWrite(LORA_GC1109_PA_EN, HIGH);    // CSD=1: Chip enabled
    digitalWrite(LORA_GC1109_PA_TX_EN, HIGH); // CPS: 1=full PA, 0=bypass (for RX, CPS is don't care)
#elif defined(USE_KCT8103L_PA)
    enableFEMPower();
    digitalWrite(LORA_KCT8103L_PA_CSD, HIGH);
    digitalWrite(LORA_KCT8103L_PA_CTX, HIGH);
#elif defined(USE_KCT8103L_PA_ONLY)
    enableFEMPower();
    digitalWrite(LORA_KCT8103L_TX_RX, HIGH);
#elif defined(USE_STATION_G3_FEM)
    if (lna_can_control) {
        digitalWrite(LORA_STATION_G3_LNA_EN, HIGH);
    }
#endif
}

void LoRaFEMInterface::setRxModeEnable(void)
{
#if defined(ARCH_ESP32)
    releaseSleepHolds();
#endif

#ifdef HELTEC_V4
    if (fem_type == GC1109_PA) {
        digitalWrite(LORA_GC1109_PA_EN, HIGH); // CSD=1: Chip enabled
        digitalWrite(LORA_GC1109_PA_TX_EN, LOW);
    } else if (fem_type == KCT8103L_PA) {
        enableFEMPower();
        digitalWrite(LORA_KCT8103L_PA_CSD, HIGH);
    }
#elif defined(USE_GC1109_PA)
    digitalWrite(LORA_GC1109_PA_EN, HIGH); // CSD=1: Chip enabled
    digitalWrite(LORA_GC1109_PA_TX_EN, LOW);
#elif defined(USE_KCT8103L_PA)
    enableFEMPower();
    digitalWrite(LORA_KCT8103L_PA_CSD, HIGH);
#elif defined(USE_KCT8103L_PA_ONLY)
    enableFEMPower();
    digitalWrite(LORA_KCT8103L_TX_RX, LOW);
#endif
    setRxLnaPath(lna_enabled);
}

void LoRaFEMInterface::setRxModeEnableWhenMCUSleep(void)
{
#if defined(ARCH_ESP32)
    releaseSleepHolds();
#endif

#ifdef HELTEC_V4
    // Keep FEM rail powered during deep sleep so LoRa RX wake can work (GC1109 keeps LNA active; KCT8103L uses RX bypass).
    // Set PA_POWER HIGH (overrides SX126xInterface::sleep() shutdown), then latch with RTC hold so the state survives deep sleep.
    enableFEMPower();
    rtc_gpio_hold_en((gpio_num_t)LORA_PA_POWER);
    if (fem_type == GC1109_PA) {
        digitalWrite(LORA_GC1109_PA_EN, HIGH);
        rtc_gpio_hold_en((gpio_num_t)LORA_GC1109_PA_EN);
        gpio_pulldown_en((gpio_num_t)LORA_GC1109_PA_TX_EN);
    } else if (fem_type == KCT8103L_PA) {
        digitalWrite(LORA_KCT8103L_PA_CSD, HIGH);
        rtc_gpio_hold_en((gpio_num_t)LORA_KCT8103L_PA_CSD);
        digitalWrite(LORA_KCT8103L_PA_CTX, HIGH); // RX bypass while MCU sleeps
        rtc_gpio_hold_en((gpio_num_t)LORA_KCT8103L_PA_CTX);
    }
#elif defined(USE_GC1109_PA)
    enableFEMPower();
    digitalWrite(LORA_GC1109_PA_EN, HIGH);
#if defined(ARCH_ESP32)
    rtc_gpio_hold_en((gpio_num_t)LORA_PA_POWER);
    rtc_gpio_hold_en((gpio_num_t)LORA_GC1109_PA_EN);
    gpio_pulldown_en((gpio_num_t)LORA_GC1109_PA_TX_EN);
#endif
#elif defined(USE_KCT8103L_PA)
    enableFEMPower();
    digitalWrite(LORA_KCT8103L_PA_CSD, HIGH);
    digitalWrite(LORA_KCT8103L_PA_CTX, HIGH); // RX bypass while MCU sleeps
#if defined(ARCH_ESP32)
    rtc_gpio_hold_en((gpio_num_t)LORA_PA_POWER);
    rtc_gpio_hold_en((gpio_num_t)LORA_KCT8103L_PA_CSD);
    rtc_gpio_hold_en((gpio_num_t)LORA_KCT8103L_PA_CTX);
#endif
#elif defined(USE_KCT8103L_PA_ONLY)
    enableFEMPower();
    digitalWrite(LORA_KCT8103L_TX_RX, LOW);
#elif defined(USE_STATION_G3_FEM)
    if (lna_can_control) {
        digitalWrite(LORA_STATION_G3_LNA_EN, lna_enabled ? LOW : HIGH);
#if defined(ARCH_ESP32)
        rtc_gpio_hold_en((gpio_num_t)LORA_STATION_G3_LNA_EN);
#endif
    }
#endif
}

void LoRaFEMInterface::setLnaMode(meshtastic_Config_LoRaConfig_FEM_LNA_Mode mode)
{
    if (mode != meshtastic_Config_LoRaConfig_FEM_LNA_Mode_AUTO) {
        lna_auto = false;
        lna_enabled = mode != meshtastic_Config_LoRaConfig_FEM_LNA_Mode_DISABLED;
        return;
    }
    // Re-applying an unchanged config must not discard the measurement in progress
    if (!lna_auto) {
        lna_auto = true;
        bool savedLnaOn;
        if (loadLnaAutoDecision(savedLnaOn)) {
            lna_enabled = savedLnaOn;
            LOG_INFO("FEM LNA auto: starting %s, as last decided", lna_enabled ? "in" : "bypassed");
        }
        lna_auto_selector.reset(lna_enabled);
    }
}

bool LoRaFEMInterface::loadLnaAutoDecision(bool &lnaOn)
{
#ifdef FSCom
    concurrency::LockGuard g(spiLock);
    auto file = FSCom.open(LNA_AUTO_STATE_FILE, FILE_O_READ);
    if (!file)
        return false;
    PersistedLnaAuto state{};
    const bool readOk = file.read(reinterpret_cast<uint8_t *>(&state), sizeof(state)) == sizeof(state);
    file.close();
    if (!readOk || state.magic != LNA_AUTO_STATE_MAGIC || state.lnaOn > 1)
        return false;
    lnaOn = state.lnaOn;
    lna_auto_saved = state.lnaOn;
    return true;
#else
    return false;
#endif
}

void LoRaFEMInterface::saveLnaAutoDecision(void)
{
#ifdef FSCom
    if (!lna_auto || lna_auto_saved == (int8_t)lna_enabled || !powerHAL_isPowerLevelSafe())
        return;
    spiLock->lock();
    FSCom.mkdir("/prefs");
    spiLock->unlock();
    const PersistedLnaAuto state{LNA_AUTO_STATE_MAGIC, lna_enabled};
    auto file = SafeFile(LNA_AUTO_STATE_FILE, true);
    const size_t written = file.write(reinterpret_cast<const uint8_t *>(&state), sizeof(state));
    if (file.close() && written == sizeof(state))
        lna_auto_saved = lna_enabled;
    else
        LOG_WARN("FEM LNA auto: saving the decision failed");
#endif
}

void LoRaFEMInterface::setLnaControl(uint8_t pin, uint8_t onLevel, int16_t gainDb, uint32_t settleUs)
{
    lna_can_control = true;
    lna_pin = pin;
    lna_on_level = onLevel;
    lna_gain_db = gainDb;
    lna_settle_us = settleUs;
    lna_auto_selector = LnaAutoSelector(gainDb);
}

void LoRaFEMInterface::setRxLnaPath(bool lnaOn)
{
    if (lna_can_control) {
#if defined(ARCH_ESP32)
        releasePinHold(lna_pin);
#endif
        digitalWrite(lna_pin, lnaOn ? lna_on_level : !lna_on_level);
    }
}

bool LoRaFEMInterface::addLnaAutoSample(int16_t rssiLnaOn, int16_t rssiLnaOff)
{
    const bool windowDone = lna_auto_selector.addSample(rssiLnaOn, rssiLnaOff);
    lna_enabled = lna_auto_selector.isLnaOn();
    return windowDone;
}

namespace
{
struct FemGainTable {
    const uint16_t *gains = nullptr;
    uint16_t count = 0;
};

FemGainTable getFemGainTable(LoRaFEMType femType)
{
#ifdef HELTEC_V4
    static constexpr uint16_t gc1109_tx_gain[] = {11, 11, 11, 11, 11, 11, 11, 11, 11, 11, 11,
                                                  11, 11, 11, 11, 11, 10, 10, 9,  9,  8,  7};
    static constexpr uint16_t kct8103l_tx_gain[] = {13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13,
                                                    13, 13, 13, 12, 12, 11, 11, 10, 9,  8,  7};
    if (femType == GC1109_PA) {
        return {gc1109_tx_gain, static_cast<uint16_t>(sizeof(gc1109_tx_gain) / sizeof(gc1109_tx_gain[0]))};
    }
    if (femType == KCT8103L_PA) {
        return {kct8103l_tx_gain, static_cast<uint16_t>(sizeof(kct8103l_tx_gain) / sizeof(kct8103l_tx_gain[0]))};
    }
    return {};
#elif defined(ARCH_PORTDUINO)
    (void)femType;
    return {portduino_config.tx_gain_lora, portduino_config.num_pa_points};
#else
    (void)femType;
    static const uint16_t tx_gain[NUM_PA_POINTS] = {TX_GAIN_LORA};
    return {tx_gain, NUM_PA_POINTS};
#endif
}
} // namespace

int8_t LoRaFEMInterface::powerConversion(int8_t loraOutputPower, bool logInfo)
{
#if defined(RF_PA_DETECT_PIN)
    if (!high_power_pa) {
        return loraOutputPower;
    }
#endif
    const FemGainTable table = getFemGainTable(fem_type);
    if (!table.gains || table.count == 0) {
        return loraOutputPower;
    }
    int16_t adjusted = loraOutputPower;
    for (int radio_dbm = 0; radio_dbm < table.count; radio_dbm++) {
        if (((radio_dbm + table.gains[radio_dbm]) > loraOutputPower) ||
            ((radio_dbm == (table.count - 1)) && ((radio_dbm + table.gains[radio_dbm]) <= loraOutputPower))) {
            // we've exceeded the power limit, or hit the max we can do
            if (logInfo) {
                LOG_INFO("Requested Tx power: %d dBm; Device LoRa Tx gain: %d dB", loraOutputPower, table.gains[radio_dbm]);
            }
            adjusted = static_cast<int16_t>(loraOutputPower) - static_cast<int16_t>(table.gains[radio_dbm]);
            break;
        }
    }
    return static_cast<int8_t>(std::clamp<int16_t>(adjusted, -128, 127));
}

int16_t LoRaFEMInterface::estimateRadiatedPower(int8_t chipPower) const
{
#if defined(RF_PA_DETECT_PIN)
    if (!high_power_pa) {
        return chipPower;
    }
#endif
    const FemGainTable table = getFemGainTable(fem_type);
    if (!table.gains || table.count == 0) {
        return chipPower;
    }
    const int idx = std::clamp<int>(chipPower, 0, static_cast<int>(table.count) - 1);
    return static_cast<int16_t>(chipPower) + static_cast<int16_t>(table.gains[idx]);
}

#endif
