#if defined(SEEED_MESHPAGER_X2) && defined(X2_POWER_KEY_UI)

#include "Arduino.h"
#include "graphics/LGFX/LGFX_GENERIC.h"
#include "mesh/Throttle.h"
#include "variant.h"
#include <driver/gpio.h>
#include <esp_attr.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <initializer_list>

using namespace meshpager_x2;

namespace
{
constexpr uint32_t CHARGE_REQUEST = 0x58324348;
constexpr uint32_t SHOW_MS = 10000;
constexpr uint32_t BOOT_HOLD_MS = 5000;
// BQ25302 STAT: LOW = charging, OPEN = done, 1 Hz blink = fault. Steady means no edge for >1 blink half-period.
constexpr uint32_t STAT_STEADY_MS = 1500;
constexpr uint32_t STAT_SAMPLE_MS = 50;
constexpr uint16_t FRAME_OK = 0xFFFF;
constexpr uint16_t FRAME_FAULT = 0xF800;
RTC_NOINIT_ATTR uint32_t chargeRequest;

void drawBatteryFrame(LGFX_GENERIC &lcd, uint16_t color)
{
    lcd.fillRoundRect(100, 30, 120, 180, 8, color);
    lcd.fillRoundRect(104, 34, 112, 172, 4, 0);
    lcd.fillRect(138, 20, 44, 12, color);
}

// Only repaint segments whose color changed; repainting the whole battery flickers.
void drawBatterySegments(LGFX_GENERIC &lcd, int segments, int32_t (&shown)[4])
{
    for (int segment = 0; segment < 4; ++segment) {
        const uint16_t color = segment < segments ? 0x07E0 : 0;
        if (shown[segment] == color)
            continue;
        lcd.fillRoundRect(108, 167 - 43 * segment, 104, 35, 4, color);
        shown[segment] = color;
    }
}
} // namespace

bool x2ChargeModeRequested()
{
    const bool redirected = chargeRequest == CHARGE_REQUEST;
    chargeRequest = 0;
    if (redirected)
        return true;
    if (esp_reset_reason() != ESP_RST_POWERON)
        return false;
    for (int sample = 0; sample < 3; ++sample) {
        if (digitalRead(BUTTON_PIN) == LOW)
            return true;
        delay(5);
    }
    return false;
}

void x2RunChargeMode(bool (*readPort)(uint8_t, uint8_t &), bool (*drivePin)(uint8_t, bool))
{
    bool ready = true;
    for (uint8_t pin : {EXP_PIN_GNSS_SLEEP_INT, EXP_PIN_SEN_EN, EXP_PIN_SD_PWR_EN, EXP_PIN_GNSS_VRTC_EN, EXP_PIN_GNSS_PWR_EN,
                        EXP_PIN_PA_PWR_EN, EXP_PIN_LORA_RESET, EXP_PIN_BAT_ADC_EN})
        ready &= drivePin(pin, false);
    ready &= drivePin(EXP_PIN_BUTTON_RETURN, false);
    ready &= drivePin(EXP_PIN_LCD_PWR_EN, true);
    ready &= drivePin(EXP_PIN_LCD_RST, false);
    delay(20);
    ready &= drivePin(EXP_PIN_LCD_RST, true);
    delay(120);
    if (!ready)
        ESP.restart();

    LGFX_GENERIC lcd;
    if (!lcd.init())
        ESP.restart();
    lcd.setBrightness(0);
    lcd.setRotation(0);
    lcd.fillScreen(0);
    uint16_t frameColor = FRAME_OK;
    drawBatteryFrame(lcd, frameColor);
    int32_t shownColors[4] = {-1, -1, -1, -1};
    if (!drivePin(EXP_PIN_PWR_HOLD, false))
        ESP.restart();

    gpio_wakeup_enable((gpio_num_t)BUTTON_PIN, GPIO_INTR_HIGH_LEVEL);
    esp_sleep_enable_gpio_wakeup();

    bool armed = digitalRead(BUTTON_PIN) == LOW;
    bool held = false;
    uint32_t heldSince = 0;
    uint32_t lastStatMs = 0;
    while (true) {
        // STAT history is stale after light sleep; restart classification.
        int statLevel = -1;
        int statEdges = 0;
        uint32_t lastEdgeMs = millis();
        bool full = false;
        bool fault = false;
        const uint32_t shownAt = millis();
        int previousSegments = -1;
        bool visible = true;
        while (visible || digitalRead(BUTTON_PIN) == HIGH) {
            const bool pressed = digitalRead(BUTTON_PIN) == HIGH;
            if (!pressed)
                armed = true;
            if (armed && pressed && !held) {
                heldSince = millis();
                held = true;
            }
            if (held && pressed && Throttle::hasElapsed(heldSince, BOOT_HOLD_MS)) {
                if (drivePin(EXP_PIN_PWR_HOLD, true))
                    ESP.restart();
                held = false; // retry after another full hold
            }
            if (!pressed)
                held = false;

            if (Throttle::hasElapsed(lastStatMs, STAT_SAMPLE_MS)) {
                lastStatMs = millis();
                uint8_t status = 0;
                if (readPort(0, status)) {
                    const int level = (status >> EXP_PIN_CHARGER_STAT) & 1;
                    if (statLevel >= 0 && level != statLevel) {
                        ++statEdges;
                        lastEdgeMs = lastStatMs;
                    }
                    statLevel = level;
                    const bool steady = Throttle::hasElapsed(lastEdgeMs, STAT_STEADY_MS);
                    if (steady)
                        statEdges = 0;
                    full = steady && level;
                    fault = !steady && statEdges >= 2;
                }
            }
            if (fault != (frameColor == FRAME_FAULT)) {
                frameColor = fault ? FRAME_FAULT : FRAME_OK;
                drawBatteryFrame(lcd, frameColor); // repaints the interior too
                for (int32_t &color : shownColors)
                    color = -1;
                previousSegments = -1;
            }
            const uint32_t elapsedMs = millis() - shownAt;
            const int frame = elapsedMs / 450;
            // No level shown: the ADC reads high under charge and is not a fuel gauge. Fill loop = charging.
            const int segments = full ? 4 : (fault ? 0 : (frame % 5 + 1) % 5);
            if (segments != previousSegments) {
                drawBatterySegments(lcd, segments, shownColors);
                previousSegments = segments;
                lcd.setBrightness(visible ? BRIGHTNESS_DEFAULT : 0);
            }
            if (visible && Throttle::hasElapsed(shownAt, SHOW_MS)) {
                visible = false;
                lcd.setBrightness(0);
            }
            delay(10);
        }
        uint8_t ignored = 0;
        for (uint8_t port = 0; port < 3; ++port)
            readPort(port, ignored);
        esp_light_sleep_start();
    }
}

void x2RequestChargeMode()
{
    chargeRequest = CHARGE_REQUEST;
    ESP.restart();
}

#endif