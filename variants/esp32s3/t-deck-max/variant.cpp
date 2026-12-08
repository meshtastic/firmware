#include "variant.h"

#include <Arduino.h>
#include <Wire.h>

namespace {
constexpr uint8_t XL9555 = 0x20;

bool readRegister(uint8_t reg, uint8_t &value) {
  Wire.beginTransmission(XL9555);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0)
    return false;
  if (Wire.requestFrom(XL9555, static_cast<uint8_t>(1)) != 1)
    return false;
  const int read = Wire.read();
  if (read < 0)
    return false;
  value = static_cast<uint8_t>(read);
  return true;
}

bool writeRegister(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(XL9555);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

void writePin(uint8_t pin, bool high) {
  const uint8_t mask = 1U << (pin & 7);
  const uint8_t output = (pin < 8) ? 0x02 : 0x03;
  const uint8_t config = (pin < 8) ? 0x06 : 0x07;
  uint8_t value = 0;

  if (readRegister(output, value)) {
    value = high ? (value | mask) : (value & ~mask);
    writeRegister(output, value);
  }
  if (readRegister(config, value)) {
    writeRegister(config, value & ~mask);
  }
}
} // namespace

void earlyInitVariant() {
  pinMode(LORA_CS, OUTPUT);
  digitalWrite(LORA_CS, HIGH);
  pinMode(48, OUTPUT);
  digitalWrite(48, HIGH);
  pinMode(34, OUTPUT);
  digitalWrite(34, HIGH);
  pinMode(LORA_RESET, OUTPUT);
  digitalWrite(LORA_RESET, HIGH);

  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.beginTransmission(XL9555);
  if (Wire.endTransmission() != 0) {
    Serial.println("T-Deck Max: XL9555 not found; LoRa remains unpowered");
    return;
  }

  writePin(1, false); // LoRa power off while selecting the antenna.
  writePin(4, true);  // Internal antenna.

  for (uint8_t pin : {0, 2, 3, 5, 6, 8, 10})
    writePin(pin, false);
  writePin(7, true);
  writePin(9, true);

  writePin(1, true);
  delay(10);
  Serial.println("T-Deck Max: XL9555 LoRa power on, internal antenna");
}
