#ifndef ARCH_PORTDUINO_WASM

#include "PeripheralConfig.h"
#include <climits>
#include <map>
#include <set>

namespace
{

struct Peripheral {
    std::string spidev;
    std::map<std::string, int> ints;
    std::map<std::string, pinMapping> pins;
};

std::map<std::string, Peripheral> peripherals;

std::string devicePath(std::string path)
{
    if (!path.empty() && path.rfind("/dev/", 0) != 0)
        path = "/dev/" + path;
    return path;
}

std::string spidevKey(const std::string &path, int host = -1)
{
    if (!path.empty())
        host = spiHostFromDevicePath(path);
    if (host < 0)
        return path;
    return "/dev/spidev" + std::to_string(host & 0x0f) + "." + std::to_string(host >> 4);
}

bool touchscreenOnSpi()
{
    return (portduino_config.touchscreenModule == xpt2046 || portduino_config.touchscreenModule == stmpe610) &&
           portduino_config.touchscreenI2CAddr == -1;
}

std::string describePin(const pinMapping &pin)
{
    return "GPIO " + std::to_string(pin.pin) + " (gpiochip" + std::to_string(pin.gpiochip) + " line " + std::to_string(pin.line) +
           ")";
}

} // namespace

bool displayOnSpi()
{
    switch (portduino_config.displayPanel) {
    case no_screen:
    case x11:
    case fb:
    case hub75:
    case virtual_screen:
        return false;
    default:
        return true;
    }
}

const std::vector<PeripheralSpec> &peripheralSpecs()
{
    static const std::vector<PeripheralSpec> specs = {
        {"MAX31865",
         {{"spidev", PeripheralValue::Spidev, true},
          {"Wires", PeripheralValue::Int, false, 2, 4},
          {"DRDY", PeripheralValue::Pin}}},
        {"LIS3DH", {{"INT1", PeripheralValue::Pin}, {"INT2", PeripheralValue::Pin}}},
    };
    return specs;
}

const PeripheralKey *peripheralKey(const std::string &section, const std::string &key)
{
    for (const auto &spec : peripheralSpecs())
        if (section == spec.section)
            for (const auto &entry : spec.keys)
                if (key == entry.name)
                    return &entry;
    return nullptr;
}

void peripheralsRead(const YAML::Node &config)
{
    for (const auto &spec : peripheralSpecs()) {
        const YAML::Node body = config[spec.section];
        if (!body || !body.IsMap())
            continue;
        Peripheral &peripheral = peripherals[spec.section];
        for (const auto &key : spec.keys) {
            const YAML::Node value = body[key.name];
            if (!value)
                continue;
            switch (key.kind) {
            case PeripheralValue::Spidev:
                peripheral.spidev = devicePath(value.as<std::string>(""));
                break;
            case PeripheralValue::Int:
                peripheral.ints[key.name] = value.as<int>(INT_MIN);
                break;
            case PeripheralValue::Pin: {
                pinMapping pin = {spec.section, key.name};
                readGPIOFromYaml(value, pin, -1);
                peripheral.pins[key.name] = pin;
                break;
            }
            }
        }
    }
}

void peripheralsEmit(YAML::Emitter &out)
{
    for (const auto &spec : peripheralSpecs()) {
        const auto found = peripherals.find(spec.section);
        if (found == peripherals.end())
            continue;
        const Peripheral &peripheral = found->second;
        out << YAML::Key << spec.section << YAML::Value << YAML::BeginMap;
        for (const auto &key : spec.keys) {
            if (key.kind == PeripheralValue::Spidev && !peripheral.spidev.empty()) {
                out << YAML::Key << key.name << YAML::Value << peripheral.spidev.substr(5);
            } else if (key.kind == PeripheralValue::Int && peripheral.ints.count(key.name)) {
                out << YAML::Key << key.name << YAML::Value << peripheral.ints.at(key.name);
            } else if (key.kind == PeripheralValue::Pin && peripheral.pins.count(key.name)) {
                const pinMapping &pin = peripheral.pins.at(key.name);
                out << YAML::Key << key.name << YAML::Value << YAML::BeginMap;
                out << YAML::Key << "pin" << YAML::Value << pin.pin;
                out << YAML::Key << "line" << YAML::Value << pin.line;
                out << YAML::Key << "gpiochip" << YAML::Value << pin.gpiochip;
                out << YAML::EndMap;
            }
        }
        out << YAML::EndMap;
    }
}

std::vector<pinMapping *> peripheralPins()
{
    std::vector<pinMapping *> pins;
    for (auto &peripheral : peripherals)
        for (auto &pin : peripheral.second.pins)
            if (pin.second.enabled)
                pins.push_back(&pin.second);
    return pins;
}

std::vector<std::string> peripheralProblems()
{
    std::vector<std::string> problems;

    for (const auto &spec : peripheralSpecs()) {
        const auto found = peripherals.find(spec.section);
        if (found == peripherals.end())
            continue;
        const Peripheral &peripheral = found->second;
        for (const auto &key : spec.keys) {
            const std::string name = std::string(spec.section) + "." + key.name;
            if (key.kind == PeripheralValue::Spidev && key.required && peripheral.spidev.empty())
                problems.push_back(std::string(spec.section) + " has no spidev, so meshtasticd cannot reach it");
            if (key.kind == PeripheralValue::Int && key.max > key.min && peripheral.ints.count(key.name)) {
                const int value = peripheral.ints.at(key.name);
                if (value < key.min || value > key.max)
                    problems.push_back(name + " must be " + std::to_string(key.min) + "-" + std::to_string(key.max));
            }
        }
    }

    std::map<std::string, std::string> spidevOwner;
    const bool loraOnSpidev = portduino_config.lora_spi_dev.rfind("/dev/spidev", 0) == 0 &&
                              portduino_config.lora_module != use_transparent && portduino_config.lora_module != use_simradio;
    if (loraOnSpidev)
        spidevOwner[spidevKey(portduino_config.lora_spi_dev)] = "Lora";
    if (displayOnSpi())
        spidevOwner.emplace(spidevKey(portduino_config.display_spi_dev, portduino_config.display_spi_dev_int), "Display");
    if (touchscreenOnSpi())
        spidevOwner.emplace(spidevKey(portduino_config.touchscreen_spi_dev, portduino_config.touchscreen_spi_dev_int),
                            "Touchscreen");
    for (const auto &peripheral : peripherals) {
        const std::string &path = peripheral.second.spidev;
        if (path.empty())
            continue;
        const auto taken = spidevOwner.emplace(spidevKey(path), peripheral.first);
        if (!taken.second)
            problems.push_back(peripheral.first + ".spidev " + path + " is also used by " + taken.first->second +
                               "; two chips cannot share one chip select");
    }

    std::map<std::string, std::string> pinOwner;
    auto claim = [&](const pinMapping &pin, const std::string &owner) -> std::string {
        const std::string byNumber = "pin " + std::to_string(pin.pin);
        const std::string byLine = std::to_string(pin.gpiochip) + "/" + std::to_string(pin.line);
        for (const auto &key : {byNumber, byLine}) {
            const auto taken = pinOwner.find(key);
            if (taken != pinOwner.end())
                return taken->second;
        }
        pinOwner[byNumber] = owner;
        pinOwner[byLine] = owner;
        return "";
    };
    const bool loraPinsUnused = portduino_config.lora_spi_dev == "ch341" || portduino_config.lora_module == use_transparent;
    for (const auto *pin : portduino_config.all_pins)
        if (pin->enabled && !(loraPinsUnused && pin->config_section == "Lora"))
            claim(*pin, pin->config_section + "." + pin->config_name);
    for (const auto &pin : portduino_config.extra_pins)
        if (pin.enabled && !(loraPinsUnused && pin.config_section == "Lora"))
            claim(pin, pin.config_section + "." + pin.config_name);
    for (const auto *pin : peripheralPins()) {
        const std::string owner = claim(*pin, pin->config_section + "." + pin->config_name);
        if (!owner.empty())
            problems.push_back(pin->config_section + "." + pin->config_name + " is " + describePin(*pin) + ", which " + owner +
                               " already uses");
    }

    return problems;
}

bool peripheralConfigured(const std::string &section)
{
    return peripherals.count(section) > 0;
}

std::string peripheralSpidev(const std::string &section)
{
    const auto found = peripherals.find(section);
    return found == peripherals.end() ? std::string() : found->second.spidev;
}

int peripheralInt(const std::string &section, const std::string &key, int fallback)
{
    const auto found = peripherals.find(section);
    if (found == peripherals.end() || !found->second.ints.count(key))
        return fallback;
    return found->second.ints.at(key);
}

const pinMapping *peripheralPin(const std::string &section, const std::string &key)
{
    const auto found = peripherals.find(section);
    if (found == peripherals.end() || !found->second.pins.count(key))
        return nullptr;
    return &found->second.pins.at(key);
}

#endif
