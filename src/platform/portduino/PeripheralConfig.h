#pragma once

#ifndef ARCH_PORTDUINO_WASM

#include "PortduinoGlue.h"
#include "yaml-cpp/yaml.h"
#include <string>
#include <vector>

enum class PeripheralValue { Spidev, Int, Pin };

struct PeripheralKey {
    const char *name;
    PeripheralValue kind;
    bool required = false;
    int min = 0;
    int max = 0;
};

struct PeripheralSpec {
    const char *section;
    std::vector<PeripheralKey> keys;
};

const std::vector<PeripheralSpec> &peripheralSpecs();
const PeripheralKey *peripheralKey(const std::string &section, const std::string &key);

void peripheralsRead(const YAML::Node &config);
std::vector<pinMapping *> peripheralPins();
std::vector<std::string> peripheralProblems();

bool displayOnSpi();
bool peripheralConfigured(const std::string &section);
std::string peripheralSpidev(const std::string &section);
int peripheralInt(const std::string &section, const std::string &key, int fallback);
const pinMapping *peripheralPin(const std::string &section, const std::string &key);

#endif
