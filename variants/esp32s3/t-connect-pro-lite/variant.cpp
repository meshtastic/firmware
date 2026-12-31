#include "variant.h"
#include <Arduino.h>
#include <driver/gpio.h>

void earlyInitVariant()
{
    // Preload the inactive levels before enabling outputs, including the active-low relay.
    gpio_set_level(static_cast<gpio_num_t>(EXT_NOTIFY_OUT), 1);
    pinMode(EXT_NOTIFY_OUT, OUTPUT);
    gpio_set_level(static_cast<gpio_num_t>(LORA_CS), 1);
    pinMode(LORA_CS, OUTPUT);
    gpio_set_level(static_cast<gpio_num_t>(ETH_CS_PIN), 1);
    pinMode(ETH_CS_PIN, OUTPUT);
}
