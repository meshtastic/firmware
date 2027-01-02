#ifndef ARCH_PORTDUINO_WASM

#include "WisBlockConfig.h"
#include "PortduinoGlue.h"
#include <algorithm>
#include <cctype>
#include <iostream>
#include <map>
#include <set>

extern bool configCheck;

namespace
{

YAML::Node placement;
bool havePlacement = false;
std::string placementFile;
std::string mainFile;
std::map<std::string, std::vector<std::string>> sectionFiles;
std::vector<WisBlockFinding> findings;

const std::set<std::string> kSlotMetaKeys = {"Type"};
const std::set<std::string> kExclusivePathSignals = {"SPI_CS", "UART"};
const std::map<std::string, std::set<std::string>> kSlotSignals = {
    {"io", {"SPI_CS", "I2C", "UART", "AIN0", "AIN1", "IO1", "IO2", "IO3", "IO4", "IO5", "IO6", "IO7", "RESET"}},
    {"sensor", {"SPI_CS", "I2C", "UART", "GPIO1", "GPIO2"}},
    {"i2c", {"I2C"}},
};

bool isSlotSignal(const YAML::Node &slot, const std::string &s)
{
    if (kSlotMetaKeys.count(s))
        return false;
    if (slot[s])
        return true;
    const auto standard = kSlotSignals.find(slot["Type"].as<std::string>(""));
    return standard != kSlotSignals.end() && standard->second.count(s);
}

void error(const std::string &message)
{
    findings.push_back({true, message});
}

void warn(const std::string &message)
{
    findings.push_back({false, message});
}

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

std::string joinPath(const std::string &dir, const std::string &name)
{
    if (dir.empty() || dir.back() == '/')
        return dir + name;
    return dir + "/" + name;
}

bool loadYaml(const std::string &path, YAML::Node &out, const std::string &what)
{
    try {
        out = YAML::LoadFile(path);
        return true;
    } catch (const std::exception &e) {
        error(what + " file " + path + " could not be read: " + e.what());
        return false;
    }
}

bool parseBridge(const YAML::Node &value, bool &closed)
{
    if (!value.IsScalar())
        return false;
    const std::string s = lower(value.as<std::string>(""));
    if (s == "closed" || s == "true" || s == "on") {
        closed = true;
        return true;
    }
    if (s == "open" || s == "false" || s == "off") {
        closed = false;
        return true;
    }
    return false;
}

bool isNumber(const std::string &s)
{
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c); });
}

bool isName(const std::string &s)
{
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isalnum(c) || c == '-'; });
}

bool checkName(const std::string &what, const std::string &name)
{
    if (isName(name))
        return true;
    error(what + " '" + name + "' is not a name; use letters, digits and -");
    return false;
}

bool mentionsSignal(const YAML::Node &node, const YAML::Node &slot)
{
    if (node.IsScalar()) {
        return isSlotSignal(slot, node.as<std::string>(""));
    }
    if (node.IsSequence())
        for (const auto &item : node)
            if (mentionsSignal(item, slot))
                return true;
    if (node.IsMap())
        for (const auto &entry : node)
            if (mentionsSignal(entry.second, slot))
                return true;
    return false;
}

struct Signal {
    enum Kind { kMissing, kUnconnected, kInvalid, kGpio, kPath, kNamedNet } kind = kMissing;
    YAML::Node value;
    std::string via;
};

class Resolver
{
  public:
    bool run();

  private:
    std::map<std::string, bool> bridges;
    std::map<std::string, std::set<std::string>> uses;
    YAML::Node merged{YAML::NodeType::Map};
    std::string hostName;
    YAML::Node hostPins;
    YAML::Node hostBuses;

    bool isBridgeChoice(const YAML::Node &node) const;
    Signal resolve(const YAML::Node &slot, const std::string &slotName, const std::string &signal);
    void recordUse(const std::string &signal, const Signal &resolved, const std::string &owner);
    YAML::Node substitute(const YAML::Node &node, const YAML::Node &slot, const std::string &slotName, const std::string &owner,
                          bool &drop);
    void mergeSection(const std::string &section, const YAML::Node &body, const std::string &owner);
    void placeModule(const YAML::Node &carrierSlots, const std::string &slotName, const YAML::Node &placed);
    bool overridesFit(const YAML::Node &module, const YAML::Node &slot, const std::map<std::string, YAML::Node> &overrides,
                      const std::string &where);
};

bool Resolver::isBridgeChoice(const YAML::Node &node) const
{
    if (!node.IsMap() || node.size() == 0)
        return false;
    for (const auto &entry : node)
        if (!bridges.count(entry.first.as<std::string>("")))
            return false;
    return true;
}

Signal Resolver::resolve(const YAML::Node &slot, const std::string &slotName, const std::string &signal)
{
    Signal out;
    YAML::Node value = slot[signal];
    if (!value)
        return out;

    if (isBridgeChoice(value)) {
        std::vector<std::string> closed;
        std::string all;
        for (const auto &entry : value) {
            const std::string bridge = entry.first.as<std::string>("");
            all += (all.empty() ? "" : "/") + bridge;
            if (bridges[bridge])
                closed.push_back(bridge);
        }
        if (closed.empty()) {
            out.kind = Signal::kUnconnected;
            out.via = all;
            return out;
        }
        if (closed.size() > 1) {
            error(slotName + "." + signal + ": solder bridges " + closed[0] + " and " + closed[1] +
                  " are both closed, which joins two host lines together");
            out.kind = Signal::kInvalid;
            return out;
        }
        out.via = closed[0];
        value = value[closed[0]];
    }

    if (!value.IsScalar()) {
        out.kind = Signal::kUnconnected;
        return out;
    }
    const std::string s = value.as<std::string>("");
    if (isNumber(s)) {
        const YAML::Node line = hostPins[s];
        if (!line) {
            error(slotName + "." + signal + " is on header pin " + s + ", which host " + hostName + " does not map");
            out.kind = Signal::kInvalid;
            return out;
        }
        out.kind = Signal::kGpio;
        out.value = YAML::Clone(line);
    } else if (hostBuses[s]) {
        out.kind = Signal::kPath;
        out.value = YAML::Clone(hostBuses[s]);
    } else {
        out.kind = Signal::kNamedNet;
        out.value = YAML::Clone(value);
    }
    return out;
}

void Resolver::recordUse(const std::string &signal, const Signal &resolved, const std::string &owner)
{
    std::string key;
    if (resolved.kind == Signal::kGpio) {
        if (resolved.value.IsMap()) {
            const std::string chip = resolved.value["gpiochip"].as<std::string>("0");
            const std::string line = resolved.value["line"].as<std::string>(resolved.value["pin"].as<std::string>("?"));
            key = "gpiochip" + chip + " line " + line;
        } else {
            key = "GPIO" + resolved.value.as<std::string>("");
        }
    } else if (resolved.kind == Signal::kPath && kExclusivePathSignals.count(signal)) {
        key = resolved.value.as<std::string>("");
    }
    if (!key.empty())
        uses[key].insert(owner);
}

YAML::Node Resolver::substitute(const YAML::Node &node, const YAML::Node &slot, const std::string &slotName,
                                const std::string &owner, bool &drop)
{
    drop = false;
    if (node.IsScalar()) {
        const std::string s = node.as<std::string>("");
        if (!isSlotSignal(slot, s))
            return YAML::Clone(node);
        const Signal resolved = resolve(slot, slotName, s);
        recordUse(s, resolved, owner + " " + slotName + "." + s);
        switch (resolved.kind) {
        case Signal::kGpio:
        case Signal::kPath:
            return resolved.value;
        case Signal::kNamedNet:
            error(owner + " needs " + slotName + "." + s + " on the host, but " +
                  (resolved.via.empty() ? std::string("the carrier") : resolved.via) + " routes it to " +
                  resolved.value.as<std::string>("") + ", which host " + hostName + " does not provide");
            drop = true;
            return node;
        case Signal::kInvalid:
            drop = true;
            return node;
        default:
            warn(owner + ": " + slotName + "." + s + " is not connected" +
                 (resolved.via.empty() ? std::string("") : " (" + resolved.via + " open)") + ", so the setting is left out");
            drop = true;
            return node;
        }
    }
    if (node.IsSequence()) {
        YAML::Node out(YAML::NodeType::Sequence);
        for (const auto &item : node) {
            bool dropItem = false;
            YAML::Node value = substitute(item, slot, slotName, owner, dropItem);
            if (!dropItem)
                out.push_back(value);
        }
        return out;
    }
    if (node.IsMap()) {
        YAML::Node out(YAML::NodeType::Map);
        for (const auto &entry : node) {
            bool dropEntry = false;
            YAML::Node value = substitute(entry.second, slot, slotName, owner, dropEntry);
            if (!dropEntry)
                out[entry.first.as<std::string>("")] = value;
        }
        return out;
    }
    return YAML::Clone(node);
}

void Resolver::mergeSection(const std::string &section, const YAML::Node &body, const std::string &owner)
{
    if (!merged[section]) {
        merged[section] = body;
        return;
    }
    if (section == "Lora") {
        error(owner + " brings a second LoRa radio. One meshtasticd drives one radio; run a second instance "
                      "for the other slot");
        return;
    }
    if (!body.IsMap() || !merged[section].IsMap()) {
        error(owner + " and an earlier module both set " + section);
        return;
    }
    for (const auto &entry : body) {
        const std::string key = entry.first.as<std::string>("");
        YAML::Node existing = merged[section][key];
        if (!existing) {
            merged[section][key] = entry.second;
        } else if (existing.IsSequence() && entry.second.IsSequence()) {
            for (const auto &item : entry.second)
                existing.push_back(item);
        } else if (YAML::Dump(existing) != YAML::Dump(entry.second)) {
            error(owner + " sets " + section + "." + key + " to " + YAML::Dump(entry.second) + ", but an earlier module set " +
                  YAML::Dump(existing));
        }
    }
}

bool listsSetting(const YAML::Node &module, const std::string &setting)
{
    for (const auto &listed : module["WisBlock"]["Settings"])
        if (listed.as<std::string>("") == setting)
            return true;
    return false;
}

bool Resolver::overridesFit(const YAML::Node &module, const YAML::Node &slot, const std::map<std::string, YAML::Node> &overrides,
                            const std::string &where)
{
    bool fit = true;
    for (const auto &entry : overrides) {
        const std::string &section = entry.first;
        const YAML::Node body = module[section];
        if (section == "Meta" || section == "WisBlock" || !body || !body.IsMap()) {
            error(where + "." + section + ": the module has no " + section + " settings");
            fit = false;
            continue;
        }
        if (!entry.second.IsMap()) {
            error(where + "." + section + " must map settings to values");
            fit = false;
            continue;
        }
        for (const auto &setting : entry.second) {
            const std::string key = setting.first.as<std::string>("");
            if (!body[key]) {
                error(where + "." + section + "." + key + ": the module has no such setting");
                fit = false;
            } else if (mentionsSignal(body[key], slot)) {
                error(where + "." + section + "." + key + " is wired by the slot and cannot be set here");
                fit = false;
            } else if (!listsSetting(module, section + "." + key)) {
                error(where + "." + section + "." + key + " cannot be set in a placement");
                fit = false;
            }
        }
    }
    return fit;
}

void Resolver::placeModule(const YAML::Node &carrierSlots, const std::string &slotName, const YAML::Node &placed)
{
    const std::string where = "WisBlock.Slots." + slotName;
    std::map<std::string, YAML::Node> overrides;
    std::string moduleName;
    if (placed.IsScalar()) {
        moduleName = placed.as<std::string>("");
    } else if (placed.IsMap() && placed["Module"] && placed["Module"].IsScalar()) {
        moduleName = placed["Module"].as<std::string>("");
        for (const auto &entry : placed)
            if (entry.first.as<std::string>("") != "Module")
                overrides[entry.first.as<std::string>("")] = entry.second;
    } else {
        error(where + " must name a module, or be a map with a Module key");
        return;
    }
    if (!checkName(where, moduleName))
        return;

    const YAML::Node slot = carrierSlots[slotName];
    if (!slot || !slot.IsMap()) {
        error("slot '" + slotName + "' does not exist on this carrier");
        return;
    }

    YAML::Node module;
    const std::string path = joinPath(portduino_config.available_directory, "wisblock/module-" + lower(moduleName) + ".yaml");
    if (!loadYaml(path, module, "module " + moduleName))
        return;

    const std::string owner = moduleName;
    const std::string slotType = slot["Type"].as<std::string>("");
    const std::string moduleType = module["WisBlock"]["Type"].as<std::string>("");
    if (slotType != moduleType) {
        error(moduleName + (moduleType.empty() ? std::string(" has no WisBlock.Type") : " is for " + moduleType + " slots") +
              ", but " + slotName + " is a " + slotType + " slot");
        return;
    }
    if (!overridesFit(module, slot, overrides, where))
        return;
    const YAML::Node targets = module["WisBlock"]["Targets"];
    if (targets) {
        bool supported = false;
        if (targets.IsSequence())
            for (const auto &target : targets)
                supported = supported || target.as<std::string>("") == "meshtasticd";
        if (!supported) {
            error(moduleName + " in " + slotName + ": " + moduleName + " is not supported in a meshtasticd build");
            return;
        }
    }
    const YAML::Node hosts = module["WisBlock"]["Hosts"];
    if (hosts) {
        bool listed = false;
        if (hosts.IsSequence())
            for (const auto &host : hosts)
                listed = listed || host.as<std::string>("") == hostName;
        if (!listed) {
            error(moduleName + " in " + slotName + ": " + moduleName + " is not supported on host " + hostName);
            return;
        }
    }
    const YAML::Node reserves = module["WisBlock"]["Reserves"];
    if (reserves && !reserves.IsSequence())
        error(moduleName + ": WisBlock.Reserves must be a list");
    for (const auto &reserved : reserves) {
        const std::string signal = reserved.as<std::string>("");
        if (!isSlotSignal(slot, signal)) {
            error(moduleName + ": WisBlock.Reserves names " + signal + ", which is not a " + slotType + " slot signal");
            continue;
        }
        if (slot[signal])
            recordUse(signal, resolve(slot, slotName, signal), owner + " " + slotName + "." + signal);
    }

    for (const auto &entry : module) {
        const std::string section = entry.first.as<std::string>("");
        if (section == "Meta" || section == "WisBlock")
            continue;
        bool drop = false;
        YAML::Node body = substitute(entry.second, slot, slotName, owner, drop);
        const auto overridden = overrides.find(section);
        if (overridden != overrides.end() && body.IsMap())
            for (const auto &setting : overridden->second)
                body[setting.first.as<std::string>("")] = YAML::Clone(setting.second);
        if (!drop)
            mergeSection(section, body, owner + " in " + slotName);
    }
}

bool Resolver::run()
{
    if (!placement.IsMap()) {
        error("WisBlock must map Host, Carrier and Slots");
        return false;
    }
    const std::string carrierName = placement["Carrier"].as<std::string>("");
    if (carrierName.empty()) {
        error("WisBlock.Carrier is not set");
        return false;
    }

    hostName = placement["Host"].as<std::string>("");
    if (hostName.empty()) {
        error("WisBlock.Host is not set");
        return false;
    }
    const bool carrierNamed = checkName("WisBlock.Carrier", carrierName);
    const bool hostNamed = checkName("WisBlock.Host", hostName);
    if (!carrierNamed || !hostNamed)
        return false;

    YAML::Node carrier;
    const std::string path = joinPath(portduino_config.available_directory, "wisblock/carrier-" + lower(carrierName) + ".yaml");
    if (!loadYaml(path, carrier, "carrier " + carrierName))
        return false;

    YAML::Node host;
    const std::string hostPath = joinPath(portduino_config.available_directory, "wisblock/host-" + lower(hostName) + ".yaml");
    if (!loadYaml(hostPath, host, "host " + hostName))
        return false;

    const std::string header = carrier["Carrier"]["Header"].as<std::string>("");
    if (header != host["Host"]["Header"].as<std::string>("")) {
        error("carrier " + carrierName + " plugs into a " + (header.empty() ? std::string("unnamed") : header) +
              " header, which host " + hostName + " does not have");
        return false;
    }
    hostPins = host["Host"]["Pins"];
    hostBuses = host["Host"]["Buses"];

    for (const auto &entry : carrier["Carrier"]["SolderBridges"]) {
        bool closed = false;
        const std::string name = entry.first.as<std::string>("");
        if (!parseBridge(entry.second, closed))
            error("carrier " + carrierName + ": solder bridge " + name + " default is neither open nor closed");
        bridges[name] = closed;
    }
    for (const auto &entry : placement["SolderBridges"]) {
        bool closed = false;
        const std::string name = entry.first.as<std::string>("");
        if (!bridges.count(name))
            error("WisBlock.SolderBridges." + name + " is not a solder bridge on carrier " + carrierName);
        else if (!parseBridge(entry.second, closed))
            error("WisBlock.SolderBridges." + name + " must be open or closed");
        else
            bridges[name] = closed;
    }

    const YAML::Node carrierSlots = carrier["Carrier"]["Slots"];
    const YAML::Node slots = placement["Slots"];
    if (slots && !slots.IsNull() && !slots.IsMap())
        error("WisBlock.Slots must map slot names to modules");
    else if (!slots || slots.size() == 0)
        warn("WisBlock.Slots places no module");
    else
        for (const auto &entry : slots)
            placeModule(carrierSlots, entry.first.as<std::string>(""), entry.second);

    for (const auto &use : uses) {
        if (use.second.size() < 2)
            continue;
        std::string owners;
        for (const auto &owner : use.second)
            owners += (owners.empty() ? "" : ", ") + owner;
        error(use.first + " is wired to more than one signal in use: " + owners);
    }

    for (const auto &entry : merged) {
        const std::string section = entry.first.as<std::string>("");
        auto setElsewhere = sectionFiles.find(section);
        if (setElsewhere == sectionFiles.end())
            continue;
        for (const auto &file : setElsewhere->second)
            if (file != mainFile || placementFile == mainFile)
                error(section + " is set in " + file + " as well as by the WisBlock modules; take it out of that file");
    }

    for (const auto &finding : findings)
        if (finding.error)
            return false;
    return applyConfig(merged);
}

} // namespace

void wisblockNoteFile(const YAML::Node &doc, const std::string &file)
{
    if (mainFile.empty())
        mainFile = file;
    if (!doc.IsMap())
        return;
    for (const auto &entry : doc) {
        const std::string section = entry.first.as<std::string>("");
        const bool empty = entry.second.IsNull() || (entry.second.IsMap() && entry.second.size() == 0);
        if (section != "WisBlock" && section != "Meta" && !empty)
            sectionFiles[section].push_back(file);
    }
    if (!doc["WisBlock"])
        return;
    if (havePlacement && placementFile != file)
        error("WisBlock is set in " + file + " as well as in " + placementFile + "; keep one placement");
    placement = YAML::Clone(doc["WisBlock"]);
    placementFile = file;
    havePlacement = true;
}

bool wisblockResolve()
{
    if (!havePlacement)
        return true;
    Resolver resolver;
    const bool ok = resolver.run();
    if (!configCheck)
        for (const auto &finding : findings)
            std::cout << "WisBlock: " << (finding.error ? "ERROR " : "WARN ") << finding.message << std::endl;
    return ok;
}

const std::vector<WisBlockFinding> &wisblockFindings()
{
    return findings;
}

const std::string &wisblockSourceFile()
{
    return placementFile;
}

#endif
