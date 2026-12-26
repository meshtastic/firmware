#!/usr/bin/env python3
# trunk-ignore-all(ruff/F821)
# trunk-ignore-all(flake8/F821): For SConstruct imports
#
# Resolves a module placement (host, carrier, module per slot) into build-time macros.
#
#   MESHTASTIC_WISBLOCK="rak19007 IOSlot=RAK12022 SensorSlotC=RAK1904" pio run -e rak4631
# assembles a build in one line; a slot with Count: 2 takes IOSlot=A,B. The env names its host with
# custom_wisblock_host. An env can instead carry `custom_module_placement = <file>` holding the
# `WisBlock:` section meshtasticd reads. Definitions come from bin/config.d/wisblock; the macros go to
# $PROJECT_BUILD_DIR/ModulePlacement/<env>/ModulePlacement-<hash>.h, force-included, with
# WISBLOCK_PLACEMENT set, and replace a value the env's build_flags set. A module macro naming a host
# bus also brings that bus's Host.BusSetup macros. custom_wisblock_reserved and custom_wisblock_shared
# list host signals the variant drives (SIGNAL:MACRO); a module on a reserved one is refused, on a
# shared one warned. A host env must list ${wisblock_modules.lib_deps}. Trim: yes (Trim=yes in the
# one-line form) leaves out each driver class (screen, environment, motion, ...) that no placed module
# provides, and ignores every driver library in bin/module_placement_trim.yaml that no placed module
# names in WisBlock.Libraries. Modules state their firmware macros in WisBlock.Macros (a slot value, a
# host bus or a literal), the values a placement may set in WisBlock.Settings, sources under src/ the
# env filters out but the module needs in WisBlock.Sources, and the builds they work in
# (mcu, meshtasticd) in WisBlock.Targets. Variant values kept out of a placement build sit in
# #ifndef WISBLOCK_PLACEMENT and may be set by a module. With neither placement set nothing runs.
import hashlib
import os
import re
import sys

DATA_DIR = os.path.join("bin", "config.d", "wisblock")
TRIM_FILE = os.path.join("bin", "module_placement_trim.yaml")
SLOT_META_KEYS = {"Type", "Count"}
SLOT_SIGNALS = {
    "io": {"SPI_CS", "I2C", "UART", "AIN0", "AIN1", "RESET"}
    | {f"IO{n}" for n in range(1, 8)},
    "sensor": {"SPI_CS", "I2C", "UART", "GPIO1", "GPIO2"},
    "i2c": {"I2C"},
}
EXCLUSIVE_BUS_SIGNALS = {"SPI_CS", "UART"}
NAME = re.compile(r"[A-Za-z0-9-]+")
PLACEMENT_MACRO = "WISBLOCK_PLACEMENT"
MODULE_LIBRARIES = "wisblock_modules"
MACRO_NAME = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")


def _whole(value):
    return isinstance(value, int) and not isinstance(value, bool)


class PlacementError(Exception):
    def __init__(self, problems):
        super().__init__("\n".join(problems))
        self.problems = problems


def _yaml():
    import yaml

    return yaml


def _unique_loader():
    yaml = _yaml()

    class UniqueKeyLoader(yaml.SafeLoader):
        def construct_mapping(self, node, deep=False):
            seen = set()
            for key_node, _ in node.value:
                key = self.construct_object(key_node, deep=deep)
                if key in seen:
                    raise yaml.constructor.ConstructorError(
                        None, None, f"duplicate key {key}", key_node.start_mark
                    )
                seen.add(key)
            return super().construct_mapping(node, deep)

    return UniqueKeyLoader


def load_yaml(path, what, problems):
    try:
        with open(path) as f:
            data = _yaml().load(f, Loader=_unique_loader()) or {}
    except OSError as e:
        problems.append(f"{what} file {path} could not be read: {e.strerror}")
        return None
    except Exception as e:
        problems.append(f"{what} file {path} could not be read: {e}")
        return None
    if not isinstance(data, dict):
        problems.append(f"{what} file {path} is not a YAML mapping")
        return None
    return data


def trim_catalog(path=None):
    problems = []
    catalog = load_yaml(path or TRIM_FILE, "Trim catalog", problems)
    if problems:
        raise PlacementError(problems)
    return catalog.get("Classes") or {}, catalog.get("Libraries") or []


def parse_bridge(state):
    text = str(state).lower()
    if text in ("closed", "true", "on"):
        return True
    if text in ("open", "false", "off"):
        return False
    return None


def parse_switch(value):
    text = str(value).lower()
    if text in ("yes", "true", "on", "1"):
        return True
    if text in ("no", "false", "off", "0"):
        return False
    return None


def parse_signals(option):
    signals = {}
    for item in str(option or "").split():
        signal, sep, label = item.partition(":")
        if not sep or not signal or not label:
            raise PlacementError([f"'{item}' is not SIGNAL:MACRO"])
        signals[signal] = label
    return signals


class Resolver:
    def __init__(self, data_dir, mcu=False, reserved=None, shared=None, trim_file=None):
        self.data_dir = data_dir
        self.mcu = mcu
        self.classes, self.catalog = trim_catalog(trim_file) if mcu else ({}, [])
        self.macros = {}
        self.i2c_owners = []
        self.reserved = reserved or {}
        self.shared = shared or {}
        self.warnings = []
        self.provides = set()
        self.libraries = set()
        self.sources = set()
        self.problems = []
        self.bridges = {}
        self.uses = {}
        self.sections = {}
        self.host_name = ""
        self.host_pins = {}
        self.host_buses = {}
        self.bus_setup = {}

    def _error(self, message):
        self.problems.append(message)

    def _bridge_choice(self, value):
        return (
            isinstance(value, dict) and value and all(k in self.bridges for k in value)
        )

    def _resolve(self, slot, slot_name, signal):
        value = slot.get(signal)
        via = ""
        if self._bridge_choice(value):
            closed = [k for k in value if self.bridges[k]]
            if not closed:
                return {"kind": "unconnected", "via": "/".join(value)}
            if len(closed) > 1:
                self._error(
                    f"{slot_name}.{signal}: solder bridges {closed[0]} and {closed[1]} are both closed, "
                    "which joins two host lines together"
                )
                return {"kind": "invalid"}
            via = closed[0]
            value = value[via]
        if value is None or isinstance(value, (dict, list)):
            return {"kind": "unconnected", "via": via}
        key = str(value)
        if key in self.host_pins:
            return {"kind": "pin", "value": self.host_pins[key], "via": via}
        if key in self.host_buses:
            return {"kind": "bus", "value": self.host_buses[key], "via": via}
        return {"kind": "net", "value": key, "via": via}

    def _named(self, what, name):
        if NAME.fullmatch(str(name)):
            return True
        self._error(f"{what} '{name}' is not a name; use letters, digits and -")
        return False

    def _listed(self, module_name, module, key):
        value = (module.get("WisBlock") or {}).get(key)
        value = [] if value is None else value
        if isinstance(value, list):
            return value
        self._error(f"{module_name}: WisBlock.{key} must be a list")
        return []

    def _is_signal(self, text, slot):
        if text in SLOT_META_KEYS:
            return False
        return text in slot or text in SLOT_SIGNALS.get(slot.get("Type"), ())

    def _mentions_signal(self, node, slot):
        if isinstance(node, dict):
            return any(self._mentions_signal(v, slot) for v in node.values())
        if isinstance(node, list):
            return any(self._mentions_signal(v, slot) for v in node)
        return self._is_signal(str(node), slot)

    def _overrides_fit(self, module, slot, overrides, where):
        fit = True
        for section, settings in overrides.items():
            body = module.get(section)
            if section in ("Meta", "WisBlock") or not isinstance(body, dict):
                self._error(f"{where}.{section}: the module has no {section} settings")
                fit = False
                continue
            if not isinstance(settings, dict):
                self._error(f"{where}.{section} must map settings to values")
                fit = False
                continue
            listed = (module.get("WisBlock") or {}).get("Settings")
            listed = listed if isinstance(listed, list) else []
            for key, value in settings.items():
                if key not in body:
                    self._error(
                        f"{where}.{section}.{key}: the module has no such setting"
                    )
                    fit = False
                elif self._mentions_signal(body[key], slot):
                    self._error(
                        f"{where}.{section}.{key} is wired by the slot and cannot be set here"
                    )
                    fit = False
                elif f"{section}.{key}" not in listed:
                    self._error(f"{where}.{section}.{key} cannot be set in a placement")
                    fit = False
                elif isinstance(value, (dict, list)) or value is None:
                    self._error(f"{where}.{section}.{key} must be a single value")
                    fit = False
                elif _whole(body[key]) and not _whole(value):
                    self._error(f"{where}.{section}.{key} must be a whole number")
                    fit = False
        return fit

    def _use(self, key, owner):
        owners = self.uses.setdefault(key, [])
        if owner not in owners:
            owners.append(owner)

    def _substitute(self, node, slot, slot_name, owner):
        if isinstance(node, dict):
            out = {}
            for k, v in node.items():
                resolved = self._substitute(v, slot, slot_name, owner)
                if resolved is not None:
                    out[k] = resolved
            return out
        if isinstance(node, list):
            return [
                r
                for r in (self._substitute(v, slot, slot_name, owner) for v in node)
                if r is not None
            ]
        text = str(node)
        if not self._is_signal(text, slot):
            return {"kind": "literal", "value": node}
        if text not in slot:
            self._error(f"{owner}: {slot_name}.{text} is not connected")
            return None
        resolved = self._resolve(slot, slot_name, text)
        where = f"{owner} {slot_name}.{text}"
        if resolved["kind"] == "pin":
            self._use(f"GPIO{resolved['value']}", where)
            return resolved
        if resolved["kind"] == "bus":
            if text == "I2C":
                self.i2c_owners.append(f"{owner} in {slot_name}")
            if text in EXCLUSIVE_BUS_SIGNALS:
                self._use(resolved["value"], where)
            return resolved
        if resolved["kind"] == "net":
            through = resolved["via"] or "the carrier"
            self._error(
                f"{owner} needs {slot_name}.{text} on the host, but {through} routes it to "
                f"{resolved['value']}, which host {self.host_name} does not provide"
            )
        elif resolved["kind"] == "unconnected":
            bridge = f" ({resolved['via']} open)" if resolved["via"] else ""
            self._error(f"{owner}: {slot_name}.{text} is not connected{bridge}")
        return None

    def _merge(self, section, body, owner):
        if section not in self.sections:
            self.sections[section] = (body, owner)
            return
        if section == "Lora":
            self._error(f"{owner} brings a second LoRa radio")
            return
        existing, _ = self.sections[section]
        for key, value in body.items():
            if key in existing and existing[key] != value:
                self._error(
                    f"{owner} sets {section}.{key}, but an earlier module set it differently"
                )
            else:
                existing[key] = value

    def _fill(self, carrier_name, carrier_slots, slot_name, modules):
        slot = carrier_slots.get(slot_name)
        if not isinstance(slot, dict):
            self._error(f"slot '{slot_name}' does not exist on this carrier")
            return
        modules = modules if isinstance(modules, list) else [modules]
        count = slot.get("Count", 1)
        if len(modules) > count:
            self._error(
                f"carrier {carrier_name} has {count} {slot_name}, but {len(modules)} modules are placed in it"
            )
            return
        for index, module_name in enumerate(modules, 1):
            label = slot_name if count == 1 else f"{slot_name}#{index}"
            self._place(slot, label, module_name)

    def _place(self, slot, slot_name, placed):
        where = f"WisBlock.Slots.{slot_name}"
        overrides = {}
        if isinstance(placed, dict) and isinstance(placed.get("Module"), str):
            module_name = placed["Module"]
            overrides = {k: v for k, v in placed.items() if k != "Module"}
        elif isinstance(placed, (str, int)):
            module_name = placed
        else:
            self._error(f"{where} must name a module, or be a map with a Module key")
            return
        if not self._named(where, module_name):
            return
        path = os.path.join(self.data_dir, f"module-{str(module_name).lower()}.yaml")
        module = load_yaml(path, f"module {module_name}", self.problems)
        if module is None:
            return
        slot_type = slot.get("Type", "")
        module_type = (module.get("WisBlock") or {}).get("Type", "")
        if slot_type != module_type:
            kind = (
                f" is for {module_type} slots"
                if module_type
                else " has no WisBlock.Type"
            )
            self._error(f"{module_name}{kind}, but {slot_name} is a {slot_type} slot")
            return
        if not self._overrides_fit(module, slot, overrides, where):
            return
        for kind in self._listed(module_name, module, "Provides"):
            if self.mcu and kind not in self.classes:
                self._error(
                    f"{module_name}: WisBlock.Provides names {kind}, which is not one of {', '.join(self.classes)}"
                )
            else:
                self.provides.add(kind)
        for library in self._listed(module_name, module, "Libraries"):
            if self.mcu and library not in self.catalog:
                self._error(
                    f"{module_name}: WisBlock.Libraries names {library}, which is not a driver library Trim knows"
                )
            else:
                self.libraries.add(library)
        for source in self._listed(module_name, module, "Sources"):
            source = str(source)
            if (
                os.path.isabs(source)
                or re.match(r"^[A-Za-z]:|^[\\/]", source)
                or ".." in re.split(r"[\\/]", source)
            ):
                self._error(
                    f"{module_name}: WisBlock.Sources names {source}, which is not a path under src/"
                )
            else:
                self.sources.add(source)
        for signal in self._listed(module_name, module, "Reserves"):
            signal = str(signal)
            if not self._is_signal(signal, slot):
                self._error(
                    f"{module_name}: WisBlock.Reserves names {signal}, which is not a {slot_type} slot signal"
                )
            elif signal in slot:
                resolved = self._resolve(slot, slot_name, signal)
                where = f"{module_name} {slot_name}.{signal}"
                if resolved["kind"] == "pin":
                    self._use(f"GPIO{resolved['value']}", where)
                elif (
                    resolved["kind"] == "bus" and signal in EXCLUSIVE_BUS_SIGNALS
                ):
                    self._use(resolved["value"], where)
        sections = [s for s in module if s not in ("Meta", "WisBlock")]
        owner = f"{module_name} in {slot_name}"
        targets = (module.get("WisBlock") or {}).get("Targets")
        target = "mcu" if self.mcu else "meshtasticd"
        if targets is not None and (
            not isinstance(targets, list) or target not in targets
        ):
            self._error(f"{owner}: {module_name} is not supported in a {target} build")
            return
        hosts = (module.get("WisBlock") or {}).get("Hosts")
        if hosts is not None and (
            not isinstance(hosts, list) or self.host_name not in [str(h) for h in hosts]
        ):
            self._error(
                f"{owner}: {module_name} is not supported on host {self.host_name}"
            )
            return
        if self.mcu and "Lora" in sections:
            self._error(
                f"{owner}: a radio module cannot be added to a {self.host_name} build"
            )
            return
        bodies = {}
        for section in sections:
            body = module[section]
            resolved = self._substitute(body, slot, slot_name, str(module_name))
            for key, value in (overrides.get(section) or {}).items():
                resolved[key] = {"kind": "literal", "value": value}
            bodies[section] = resolved
            self._merge(section, resolved, owner)
        if self.mcu:
            self._macros(module, bodies, owner)

    def _macros(self, module, bodies, owner):
        for name, ref in ((module.get("WisBlock") or {}).get("Macros") or {}).items():
            if not MACRO_NAME.fullmatch(str(name)):
                self._error(
                    f"{owner}: WisBlock.Macros names {name}, which is not a macro name"
                )
                continue
            if isinstance(ref, (bool, int, float)):
                self._set_macro(name, ref, owner)
                continue
            ref = str(ref)
            if ref.startswith("Bus."):
                bus = ref[4:]
                if bus not in self.host_buses:
                    self._error(
                        f"{owner}: {name} needs bus {bus}, which host {self.host_name} does not provide"
                    )
                    continue
                value = self.host_buses[bus]
                for setup_name, setup_value in (self.bus_setup.get(bus) or {}).items():
                    self._set_macro(
                        str(setup_name), setup_value, f"host {self.host_name} {bus}"
                    )
            else:
                section, _, key = ref.partition(".")
                if (
                    section not in module
                    or not isinstance(module[section], dict)
                    or key not in module[section]
                ):
                    self._error(
                        f"{owner}: {name} refers to {ref}, which the module does not set"
                    )
                    continue
                resolved = (bodies.get(section) or {}).get(key)
                if resolved is None:
                    self._error(
                        f"{owner}: {name} refers to {ref}, which this slot leaves out"
                    )
                    continue
                if not isinstance(resolved, dict) or "kind" not in resolved:
                    self._error(
                        f"{owner}: {name} refers to {ref}, which is not a single value"
                    )
                    continue
                value = resolved["value"]
            self._set_macro(name, value, owner)

    def _set_macro(self, name, value, owner):
        earlier = self.macros.get(name)
        if earlier is not None and earlier[0] != value:
            self._error(
                f"{owner} sets {name} to {value}, but {earlier[1]} set it to {earlier[0]}"
            )
        elif earlier is None:
            self.macros[name] = (value, owner)

    def run(self, placement):
        carrier_name = str(placement.get("Carrier") or "")
        self.host_name = str(placement.get("Host") or "")
        if not carrier_name:
            raise PlacementError(["WisBlock.Carrier is not set"])
        if not self.host_name:
            raise PlacementError(["WisBlock.Host is not set"])
        carrier_named = self._named("WisBlock.Carrier", carrier_name)
        if not (self._named("WisBlock.Host", self.host_name) and carrier_named):
            raise PlacementError(self.problems)
        carrier = load_yaml(
            os.path.join(self.data_dir, f"carrier-{carrier_name.lower()}.yaml"),
            f"carrier {carrier_name}",
            self.problems,
        )
        host = load_yaml(
            os.path.join(self.data_dir, f"host-{self.host_name.lower()}.yaml"),
            f"host {self.host_name}",
            self.problems,
        )
        if carrier is None or host is None:
            raise PlacementError(self.problems)
        carrier = carrier.get("Carrier") or {}
        host = host.get("Host") or {}
        header = carrier.get("Header", "")
        if header != host.get("Header", ""):
            raise PlacementError(
                [
                    f"carrier {carrier_name} plugs into a {header or 'unnamed'} header, which host {self.host_name} does not have"
                ]
            )
        self.host_pins = {str(k): v for k, v in (host.get("Pins") or {}).items()}
        self.host_buses = {str(k): v for k, v in (host.get("Buses") or {}).items()}
        self.bus_setup = host.get("BusSetup") or {}

        for name, state in (carrier.get("SolderBridges") or {}).items():
            closed = parse_bridge(state)
            if closed is None:
                self._error(
                    f"carrier {carrier_name}: solder bridge {name} default is neither open nor closed"
                )
            self.bridges[name] = bool(closed)
        chosen = placement.get("SolderBridges")
        chosen = {} if chosen is None else chosen
        if not isinstance(chosen, dict):
            self._error(
                "WisBlock.SolderBridges must map bridge names to open or closed"
            )
            chosen = {}
        for name, state in chosen.items():
            closed = parse_bridge(state)
            if name not in self.bridges:
                self._error(
                    f"WisBlock.SolderBridges.{name} is not a solder bridge on carrier {carrier_name}"
                )
            elif closed is None:
                self._error(f"WisBlock.SolderBridges.{name} must be open or closed")
            else:
                self.bridges[name] = closed

        for rail, signal in (carrier.get("Power") or {}).items():
            if str(signal) in self.host_pins:
                self._use(
                    f"GPIO{self.host_pins[str(signal)]}",
                    f"carrier {carrier_name} {rail} enable ({signal})",
                )

        for signal, label in self.reserved.items():
            if signal not in self.host_pins:
                self._error(
                    f"reserved signal {signal} is not a pin on host {self.host_name}"
                )
            else:
                self._use(
                    f"GPIO{self.host_pins[signal]}",
                    f"{self.host_name} {signal} ({label})",
                )

        slots = placement.get("Slots")
        slots = {} if slots is None else slots
        if not isinstance(slots, dict):
            self._error("WisBlock.Slots must map slot names to modules")
            slots = {}
        elif not slots:
            self.warnings.append("WisBlock.Slots places no module")
        for slot_name, modules in slots.items():
            self._fill(
                carrier_name, carrier.get("Slots") or {}, str(slot_name), modules
            )

        for signal, label in self.shared.items():
            if signal not in self.host_pins:
                self._error(
                    f"shared signal {signal} is not a pin on host {self.host_name}"
                )
                continue
            owners = self.uses.get(f"GPIO{self.host_pins[signal]}", [])
            if owners:
                self.warnings.append(
                    f"{signal} (pin {self.host_pins[signal]}) is also {label} in this build: {', '.join(owners)}"
                )

        for key, owners in self.uses.items():
            if len(owners) > 1:
                self._error(
                    f"{key} is wired to more than one signal in use: {', '.join(owners)}"
                )

        if self.problems:
            raise PlacementError(self.problems)
        return self.sections


class Resolution:
    def __init__(
        self,
        macros,
        replaced,
        warnings,
        trimmed=(),
        ignored=(),
        libraries=(),
        sources=(),
    ):
        self.libraries = sorted(libraries)
        self.sources = sorted(sources)
        self.macros = macros
        self.replaced = replaced
        self.warnings = warnings
        self.trimmed = list(trimmed)
        self.ignored = list(ignored)


def resolve(
    placement_doc,
    data_dir,
    defines=(),
    fixed=None,
    reserved=None,
    shared=None,
    trim_file=None,
):
    placement = (placement_doc or {}).get("WisBlock")
    if not isinstance(placement, dict):
        raise PlacementError(["the placement file has no WisBlock section"])
    resolver = Resolver(data_dir, True, reserved, shared, trim_file)
    resolver.run(placement)
    problems = []
    macros = {name: value for name, (value, _) in resolver.macros.items()}
    if "MESHTASTIC_EXCLUDE_I2C" in defines:
        for owner in resolver.i2c_owners:
            problems.append(
                f"{owner}: needs I2C, which this env builds without (MESHTASTIC_EXCLUDE_I2C)"
            )
    for kind in sorted(resolver.provides):
        flags = resolver.classes.get(kind) or []
        if flags and all(flag in defines or flag in (fixed or {}) for flag in flags):
            problems.append(
                f"a placed module provides {kind}, which this env builds without ({', '.join(flags)})"
            )
    for macro in sorted(m for m in macros if m in (fixed or {})):
        problems.append(
            f"{macro} is defined in {fixed[macro]}, so a placement cannot set it"
        )
    trim = parse_switch(placement.get("Trim", False))
    if trim is None:
        problems.append("WisBlock.Trim must be yes or no")
    if problems:
        raise PlacementError(problems)
    replaced = sorted(m for m in macros if m in defines)
    trimmed = []
    ignored = []
    if trim:
        ignored = [lib for lib in resolver.catalog if lib not in resolver.libraries]
        for kind, flags in resolver.classes.items():
            if kind in resolver.provides:
                continue
            dropped = [f for f in flags if f not in defines and f not in (fixed or {})]
            for flag in dropped:
                macros[flag] = 1
            if dropped:
                trimmed.append(kind)
    return Resolution(
        macros,
        replaced,
        resolver.warnings,
        trimmed,
        ignored,
        resolver.libraries,
        resolver.sources,
    )


def resolve_macros(placement_doc, data_dir, defines=(), **kwargs):
    return resolve(placement_doc, data_dir, defines, **kwargs).macros


def render_header(macros, replaced=()):
    lines = ["#pragma once", "", f"#define {PLACEMENT_MACRO} 1"]
    for name in sorted(macros):
        value = macros[name]
        if isinstance(value, bool):
            value = int(value)
        if name in replaced:
            lines.append(f"#undef {name}")
        lines.append(f"#define {name} {value}")
    return "\n".join(lines) + "\n"


def module_libraries(value):
    if isinstance(value, (list, tuple)):
        return [str(v) for v in value]
    return [
        line.strip()
        for line in str(value).splitlines()
        if line.strip() and not line.strip().startswith(("#", ";"))
    ]


def _library_names(path):
    import json

    names = {os.path.basename(os.path.normpath(path))}
    try:
        with open(os.path.join(path, "library.json")) as f:
            names.add(str(json.load(f).get("name", "")))
    except (OSError, ValueError):
        pass
    try:
        with open(os.path.join(path, "library.properties"), errors="replace") as f:
            for line in f:
                if line.startswith("name="):
                    names.add(line[5:].strip())
    except OSError:
        pass
    return names


def _linked_library(path):
    import json

    try:
        with open(path) as f:
            data = json.load(f)
        uri = str(data["spec"]["uri"])
    except (OSError, ValueError, KeyError, TypeError):
        return None
    if not uri.startswith("symlink://"):
        return None
    target = uri[len("symlink://") :]
    if not os.path.isabs(target):
        target = os.path.normpath(os.path.join(str(data.get("cwd", "")), target))
    return target if os.path.isdir(target) else None


def installed_libraries(directories):
    names = set()
    for directory in directories:
        if not os.path.isdir(directory):
            continue
        for entry in os.listdir(directory):
            path = os.path.join(directory, entry)
            if entry.endswith(".pio-link") and os.path.isfile(path):
                path = _linked_library(path)
                if path is None:
                    continue
                names.add(entry[: -len(".pio-link")])
            elif not os.path.isdir(path):
                continue
            names |= _library_names(path)
    return names


def missing_module_libraries(config, env_name):
    if not config.has_section(MODULE_LIBRARIES):
        return []
    current = list(config.get(f"env:{env_name}", "lib_deps", []))
    return [
        lib
        for lib in module_libraries(config.get(MODULE_LIBRARIES, "lib_deps", ""))
        if lib not in current
    ]


def _defined_names(env):
    flags = env.GetProjectOption("build_flags", [])
    if isinstance(flags, str):
        flags = [flags]
    names = set(
        re.findall(r"-D\s*([A-Za-z_][A-Za-z0-9_]*)", " ".join(str(f) for f in flags))
    )
    unflags = env.GetProjectOption("build_unflags", [])
    if isinstance(unflags, str):
        unflags = [unflags]
    names -= set(
        re.findall(r"-D\s*([A-Za-z_][A-Za-z0-9_]*)", " ".join(str(f) for f in unflags))
    )
    for item in env.get("CPPDEFINES", []):
        names.add(
            str(item[0] if isinstance(item, (list, tuple)) else item).split("=")[0]
        )
    return names


def _variant_defines(env, project):
    flags = env.GetProjectOption("build_flags", [])
    if isinstance(flags, str):
        flags = [flags]
    found = {}
    for directory in re.findall(
        r"-I\s*(variants/\S+)", " ".join(str(f) for f in flags)
    ):
        path = os.path.join(project, directory)
        if not os.path.isdir(path):
            continue
        for name in sorted(os.listdir(path)):
            if not name.endswith(".h"):
                continue
            with open(os.path.join(path, name), errors="replace") as f:
                for macro in defines_outside_placement_guard(f.read()):
                    found.setdefault(macro, f"{directory}/{name}")
    return found


PLACEMENT_GUARD = re.compile(
    rf"(ifndef\s+{PLACEMENT_MACRO}|if\s+!\s*defined\s*\(?\s*{PLACEMENT_MACRO}\s*\)?)\s*(//.*|/\*.*)?"
)


def defines_outside_placement_guard(text):
    names = []
    guards = []
    for line in text.splitlines():
        match = re.match(r"\s*#\s*(.*)", line)
        if not match:
            continue
        directive = match.group(1).strip()
        word = directive.split()[0] if directive else ""
        if word in ("if", "ifdef", "ifndef"):
            guards.append(bool(PLACEMENT_GUARD.fullmatch(directive)))
        elif word in ("else", "elif") and guards:
            guards[-1] = False
        elif word == "endif" and guards:
            guards.pop()
        elif word == "define" and not any(guards):
            name = re.match(r"define\s+([A-Za-z_][A-Za-z0-9_]*)", directive)
            if name:
                names.append(name.group(1))
    return names


def placement_from_spec(spec, host, data_dir):
    tokens = spec.split()
    if not tokens:
        raise PlacementError(["MESHTASTIC_WISBLOCK is empty"])
    if not host:
        raise PlacementError(
            [
                "this env names no WisBlock host; set custom_wisblock_host in its [env] section"
            ]
        )
    carrier = tokens[0]
    if not NAME.fullmatch(carrier):
        raise PlacementError(
            [f"WisBlock.Carrier '{carrier}' is not a name; use letters, digits and -"]
        )
    problems = []
    data = load_yaml(
        os.path.join(data_dir, f"carrier-{carrier.lower()}.yaml"),
        f"carrier {carrier}",
        problems,
    )
    if problems:
        raise PlacementError(problems)
    bridges = (data.get("Carrier") or {}).get("SolderBridges") or {}
    slots = {}
    chosen = {}
    trim = None
    seen = set()
    for token in tokens[1:]:
        slot = None
        for part in token.split(","):
            name, sep, value = part.partition("=")
            if not sep and part and slot:
                slots[slot].append(part)
            elif sep and name in seen:
                problems.append(f"MESHTASTIC_WISBLOCK sets {name} more than once")
                break
            elif not sep or not name or not value:
                problems.append(
                    f"MESHTASTIC_WISBLOCK entry '{token}' is not Slot=Module[,Module] or Bridge=open|closed"
                )
                break
            elif name in bridges:
                seen.add(name)
                chosen[name] = value
                slot = None
            elif name == "Trim":
                seen.add(name)
                trim = value
                slot = None
            else:
                seen.add(name)
                slots.setdefault(name, []).append(value)
                slot = name
    if problems:
        raise PlacementError(problems)
    slots = {k: v[0] if len(v) == 1 else v for k, v in slots.items()}
    placement = {"Host": host, "Carrier": carrier, "Slots": slots}
    if chosen:
        placement["SolderBridges"] = chosen
    if trim is not None:
        placement["Trim"] = trim
    return {"WisBlock": placement}


def _hook(env):
    spec = os.environ.get("MESHTASTIC_WISBLOCK", "").strip()
    option = env.GetProjectOption("custom_module_placement", "")
    if not spec and not option:
        return
    if env.GetOption("clean"):
        return
    host = env.GetProjectOption("custom_wisblock_host", "")
    if spec and not option and not host:
        print(
            f"Module placement: WARN MESHTASTIC_WISBLOCK is ignored, env {env['PIOENV']} names no WisBlock host"
        )
        return
    try:
        _yaml()
    except ImportError:
        print(
            "Module placement: ERROR PyYAML is not installed in PlatformIO's Python; run "
            + env.subst("$PYTHONEXE")
            + " -m pip install pyyaml"
        )
        env.Exit(1)
    project = env["PROJECT_DIR"]
    data_dir = os.path.join(project, DATA_DIR)
    try:
        if spec and option:
            raise PlacementError(
                [
                    f"MESHTASTIC_WISBLOCK is set, but this env already names {option}; use one of them"
                ]
            )
        if spec:
            doc = placement_from_spec(spec, host, data_dir)
            source = f"MESHTASTIC_WISBLOCK={spec}"
        else:
            problems = []
            doc = load_yaml(os.path.join(project, option), "placement", problems)
            if problems:
                raise PlacementError(problems)
            section_doc = (doc or {}).get("WisBlock")
            if not isinstance(section_doc, dict):
                raise PlacementError(["the placement file has no WisBlock section"])
            named = str(section_doc.get("Host") or "")
            if named != host:
                raise PlacementError(
                    [
                        f"{option} names host '{named}', but env {env['PIOENV']} is built for '{host or 'no WisBlock host'}'"
                    ]
                )
            source = option
        result = resolve(
            doc,
            data_dir,
            _defined_names(env),
            fixed=_variant_defines(env, project),
            reserved=parse_signals(
                env.GetProjectOption("custom_wisblock_reserved", "")
            ),
            shared=parse_signals(env.GetProjectOption("custom_wisblock_shared", "")),
            trim_file=os.path.join(project, TRIM_FILE),
        )
        ignored = set(env.GetProjectConfig().get(f"env:{env['PIOENV']}", "lib_ignore", []))
        blocked = [lib for lib in result.libraries if lib in ignored]
        if blocked:
            raise PlacementError(
                [
                    f"env {env['PIOENV']} lists {lib} in lib_ignore, which a placed module needs"
                    for lib in blocked
                ]
            )
        installed = installed_libraries(env.GetLibSourceDirs())
        unavailable = [lib for lib in result.libraries if lib not in installed]
        if unavailable:
            raise PlacementError(
                [
                    f"env {env['PIOENV']} does not provide {lib}, which a placed module needs"
                    for lib in unavailable
                ]
            )
        missing = missing_module_libraries(env.GetProjectConfig(), env["PIOENV"])
        if missing:
            raise PlacementError(
                [
                    f"env {env['PIOENV']} does not depend on {lib}; add ${{{MODULE_LIBRARIES}.lib_deps}} to its lib_deps"
                    for lib in missing
                ]
            )
    except PlacementError as e:
        for problem in e.problems:
            print(f"Module placement: ERROR {problem}")
        env.Exit(1)
    for warning in result.warnings:
        print(f"Module placement: WARN {warning}")
    for macro in result.replaced:
        print(f"Module placement: {macro} replaces the env's build_flags value")
    if result.trimmed:
        print(f"Module placement: Trim leaves out {', '.join(result.trimmed)}")
    for path in result.sources:
        if not os.path.isfile(os.path.join(env.subst("$PROJECT_SRC_DIR"), path)):
            print(
                f"Module placement: ERROR WisBlock.Sources names src/{path}, which does not exist"
            )
            env.Exit(1)
    if result.sources:
        current = env.get("SRC_FILTER") or []
        if isinstance(current, str):
            current = [current]
        env.Replace(SRC_FILTER=list(current) + [f"+<{path}>" for path in result.sources])
        print(f"Module placement: builds {', '.join(result.sources)}")
    config = env.GetProjectConfig()
    section = "env:" + env["PIOENV"]
    if result.ignored:
        current = list(config.get(section, "lib_ignore", []))
        config.set(
            section,
            "lib_ignore",
            current + [lib for lib in result.ignored if lib not in current],
        )
        kept = sorted(
            set(trim_catalog(os.path.join(project, TRIM_FILE))[1]) - set(result.ignored)
        )
        print(
            f"Module placement: Trim keeps {', '.join(kept) or 'no driver library'} and ignores {len(result.ignored)} others"
        )
    text = render_header(result.macros, result.replaced)
    digest = hashlib.sha256(text.encode(), usedforsecurity=False).hexdigest()[:8]
    header = os.path.join(
        env.subst("$PROJECT_BUILD_DIR"),
        "ModulePlacement",
        env["PIOENV"],
        f"ModulePlacement-{digest}.h",
    )
    os.makedirs(os.path.dirname(header), exist_ok=True)
    with open(header, "w") as f:
        f.write(text)
    env.Append(CCFLAGS=["-include", header])
    print(f"Module placement: {source} -> {header}")


def _main(argv):
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    data_dir = os.path.join(root, DATA_DIR)
    if len(argv) == 2:
        errors = []
        document = load_yaml(argv[1], "placement", errors)
        if errors:
            raise PlacementError(errors)
    elif len(argv) >= 3:
        document = placement_from_spec(" ".join(argv[2:]), argv[1], data_dir)
    else:
        print(
            "usage: module_placement.py <placement.yaml> | <host> <carrier> [Slot=Module ...]",
            file=sys.stderr,
        )
        return 2
    result = resolve(document, data_dir, trim_file=os.path.join(root, TRIM_FILE))
    for warning in result.warnings:
        print(f"WARN {warning}", file=sys.stderr)
    sys.stdout.write(render_header(result.macros))
    return 0


try:
    Import("env")
except NameError:
    env = None

if env is not None:
    _hook(env)
elif __name__ == "__main__":
    try:
        sys.exit(_main(sys.argv))
    except PlacementError as e:
        for problem in e.problems:
            print(f"ERROR {problem}", file=sys.stderr)
        sys.exit(1)
