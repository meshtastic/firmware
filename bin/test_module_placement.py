#!/usr/bin/env python3
"""Tests for bin/module_placement.py. Run from the repository root: python3 bin/test_module_placement.py."""

import configparser
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

import yaml

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
DATA = os.path.join(ROOT, "bin", "config.d", "wisblock")
FIXTURES = os.path.join(ROOT, "test", "fixtures", "portduino-config", "wisblock")

spec = importlib.util.spec_from_file_location(
    "module_placement", os.path.join(ROOT, "bin", "module_placement.py")
)
mp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mp)
mp.TRIM_FILE = os.path.join(ROOT, "bin", "module_placement_trim.yaml")


def env_options(ini, env):
    parser = configparser.ConfigParser(interpolation=None)
    parser.read(os.path.join(ROOT, ini))
    return parser[f"env:{env}"]


def placement(host, carrier, slots):
    return {"WisBlock": {"Host": host, "Carrier": carrier, "Slots": slots}}


class McuPlacementTest(unittest.TestCase):
    def macros(self, doc, defines=()):
        return mp.resolve_macros(doc, DATA, defines)

    def problems(self, doc, defines=()):
        with self.assertRaises(mp.PlacementError) as caught:
            self.macros(doc, defines)
        return "\n".join(caught.exception.problems)

    def test_io_and_sensor_modules_resolve_to_core_pins(self):
        macros = self.macros(
            placement(
                "rak4631", "rak19007", {"IOSlot": "RAK12022", "SensorSlotC": "RAK1904"}
            )
        )
        self.assertEqual(macros["MAX31865_CS"], 26)
        self.assertEqual(macros["MAX31865_SPI"], "SPI1")
        self.assertEqual(macros["MAX31865_WIRES"], 3)
        self.assertEqual(
            sorted(macros), ["MAX31865_CS", "MAX31865_SPI", "MAX31865_WIRES"]
        )

    def test_the_same_module_follows_its_slot(self):
        # LIS3DH INT lines have no reader in the firmware, so they are reserved, not emitted.
        resolver = mp.Resolver(DATA, True)
        resolver.run(
            placement("rak4631", "rak19003", {"SensorSlotD": "RAK1904"})["WisBlock"]
        )
        self.assertEqual(resolver.uses["GPIO9"], ["RAK1904 SensorSlotD.GPIO2"])
        self.assertEqual(resolver.uses["GPIO10"], ["RAK1904 SensorSlotD.GPIO1"])

    def test_parallel_io_slots_cannot_both_take_an_spi_module(self):
        text = self.problems(
            placement("rak4631", "rak19001", {"IOSlot": ["RAK12022", "RAK12022"]})
        )
        self.assertIn(
            "GPIO26 is wired to more than one signal in use: RAK12022 IOSlot#1.SPI_CS, RAK12022 IOSlot#2.SPI_CS",
            text,
        )

    def test_a_signal_the_carrier_leaves_out_is_not_connected(self):
        # SensorSlotB on a RAK19007 has no UART line. A module naming UART there must be refused,
        # not handed to the build as the text "UART".
        with tempfile.TemporaryDirectory() as data:
            for name in os.listdir(DATA):
                shutil.copy(os.path.join(DATA, name), data)
            with open(os.path.join(data, "module-uart-int.yaml"), "w") as f:
                f.write("WisBlock:\n  Type: sensor\nLIS3DH:\n  INT1: UART\n")
            with self.assertRaises(mp.PlacementError) as caught:
                mp.resolve_macros(
                    placement("rak4631", "rak19007", {"SensorSlotB": "uart-int"}), data
                )
        self.assertIn(
            "uart-int: SensorSlotB.UART is not connected", caught.exception.problems
        )

    def test_a_rak3312_sets_up_its_connector_spi_only_for_a_module_that_uses_it(self):
        self.assertEqual(
            self.macros(placement("rak3312", "rak19007", {"SensorSlotC": "RAK1904"})),
            {},
        )
        self.assertEqual(
            self.macros(placement("rak3312", "rak19007", {"IOSlot": "RAK12022"})),
            {
                "MAX31865_CS": 12,
                "MAX31865_SPI": "WisBlockSPI",
                "MAX31865_WIRES": 3,
                "WISBLOCK_SPI_PORT": "HSPI",
                "WISBLOCK_SPI_SCK": 13,
                "WISBLOCK_SPI_MISO": 10,
                "WISBLOCK_SPI_MOSI": 11,
            },
        )

    def test_a_module_needs_a_bus_the_host_has(self):
        with tempfile.TemporaryDirectory() as data:
            for name in os.listdir(DATA):
                shutil.copy(os.path.join(DATA, name), data)
            with open(os.path.join(data, "host-rak3312.yaml")) as f:
                host = yaml.safe_load(f)
            del host["Host"]["Buses"]["SPI"]
            with open(os.path.join(data, "host-rak3312.yaml"), "w") as f:
                yaml.safe_dump(host, f)
            with self.assertRaises(mp.PlacementError) as caught:
                mp.resolve_macros(
                    placement("rak3312", "rak19007", {"IOSlot": "RAK12022"}), data
                )
        self.assertIn(
            "RAK12022 in IOSlot: MAX31865_SPI needs bus SPI, which host rak3312 does not provide",
            caught.exception.problems,
        )

    def test_a_placement_header_marks_the_build_as_a_placement(self):
        self.assertEqual(
            "#pragma once\n\n#define WISBLOCK_PLACEMENT 1\n", mp.render_header({})
        )

    def test_module_libraries_come_from_one_shared_section(self):
        parser = configparser.ConfigParser(interpolation=None)
        parser.read(os.path.join(ROOT, "platformio.ini"))
        shared = mp.module_libraries(parser["wisblock_modules"]["lib_deps"])
        self.assertEqual(
            shared,
            [
                "https://github.com/adafruit/Adafruit_MAX31865/archive/refs/tags/1.6.2.zip",
                "zinggjm/GxEPD2@1.6.9",
            ],
        )
        for ini, env in (
            ("variants/nrf52840/rak4631/platformio.ini", "rak4631"),
            ("variants/esp32s3/rak3312/platformio.ini", "rak3312"),
            ("variants/nrf52840/rak3401_1watt/platformio.ini", "rak3401-1watt"),
            ("variants/nrf52840/rak3401_lr2021/platformio.ini", "rak3401-lr2021"),
        ):
            self.assertIn(
                "${wisblock_modules.lib_deps}", env_options(ini, env)["lib_deps"], env
            )

    def test_a_rak3312_io2_is_the_3v3_s_enable(self):
        self.assertIn(
            "GPIO14 is wired to more than one signal in use: carrier rak19007 3V3_S enable (IO2), RAK1904 SensorSlotA.GPIO1",
            self.problems(placement("rak3312", "rak19007", {"SensorSlotA": "RAK1904"})),
        )

    def test_a_rak3401_radio_keeps_the_io_slot_lines(self):
        options = env_options(
            "variants/nrf52840/rak3401_1watt/platformio.ini", "rak3401-1watt"
        )
        reserved = mp.parse_signals(options["custom_wisblock_reserved"])
        self.assertEqual(
            mp.resolve(
                placement("rak3401", "rak19007", {"SensorSlotD": "RAK1901"}),
                DATA,
                reserved=reserved,
            ).macros,
            {},
        )
        with self.assertRaises(mp.PlacementError) as caught:
            mp.resolve(
                placement("rak3401", "rak19007", {"SensorSlotC": "RAK1904"}),
                DATA,
                reserved=reserved,
            )
        self.assertIn(
            "GPIO4 is wired to more than one signal in use: rak3401 IO4 (SX126X_RESET), RAK1904 SensorSlotC.GPIO1",
            caught.exception.problems,
        )

    def test_a_sensor_with_one_int_on_both_lines_reserves_both(self):
        resolver = mp.Resolver(DATA, True)
        resolver.run(
            placement("rak4631", "rak19003", {"SensorSlotC": "RAK1902"})["WisBlock"]
        )
        self.assertEqual(resolver.uses["GPIO4"], ["RAK1902 SensorSlotC.GPIO1"])
        self.assertEqual(resolver.uses["GPIO21"], ["RAK1902 SensorSlotC.GPIO2"])
        self.assertIn(
            "GPIO34 is wired to more than one signal in use: carrier rak19007 3V3_S enable (IO2), RAK1903 SensorSlotA.GPIO1",
            self.problems(placement("rak4631", "rak19007", {"SensorSlotA": "RAK1903"})),
        )

    def test_an_oled_goes_on_the_i2c_header(self):
        for carrier in ("rak19001", "rak19003", "rak19007"):
            self.assertEqual(
                self.macros(placement("rak4631", carrier, {"I2CHeader": "RAK1921"})), {}
            )
        self.assertIn(
            "RAK1921 is for i2c slots, but SensorSlotA is a sensor slot",
            self.problems(placement("rak4631", "rak19007", {"SensorSlotA": "RAK1921"})),
        )

    def test_trim_leaves_out_the_classes_no_module_provides(self):
        doc = placement(
            "rak4631", "rak19007", {"SensorSlotC": "RAK1906", "I2CHeader": "RAK1921"}
        )
        self.assertEqual(mp.resolve(doc, DATA).trimmed, [])
        doc["WisBlock"]["Trim"] = True
        result = mp.resolve(doc, DATA, {"MESHTASTIC_EXCLUDE_HEALTH_TELEMETRY"})
        self.assertEqual(result.trimmed, ["air-quality", "power", "motion"])
        self.assertNotIn("MESHTASTIC_EXCLUDE_SCREEN", result.macros)
        self.assertNotIn("MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR", result.macros)
        self.assertNotIn("MESHTASTIC_EXCLUDE_HEALTH_TELEMETRY", result.macros)
        self.assertEqual(result.macros["MESHTASTIC_EXCLUDE_ACCELEROMETER"], 1)
        self.assertNotIn("Adafruit BME680 Library", result.ignored)
        self.assertIn("Adafruit LPS2X", result.ignored)
        self.assertIn("Adafruit LIS3DH", result.ignored)
        self.assertEqual(len(result.ignored), len(mp.trim_catalog()[1]) - 1)

    def test_the_trim_catalog_matches_the_last_hand_written_one(self):
        classes, libraries = mp.trim_catalog()
        self.assertEqual(len(libraries), 48)
        self.assertEqual(len(set(libraries)), 48)
        self.assertEqual(
            classes["motion"],
            ["MESHTASTIC_EXCLUDE_ACCELEROMETER", "MESHTASTIC_EXCLUDE_MAGNETOMETER"],
        )

    def test_a_macro_comes_from_the_module_definition(self):
        with tempfile.TemporaryDirectory() as root:
            data = os.path.join(root, "config.d", "wisblock")
            shutil.copytree(DATA, data)
            with open(os.path.join(data, "module-int-macro.yaml"), "w") as f:
                f.write(
                    "WisBlock:\n  Type: sensor\n  Macros:\n    MY_INT: LIS3DH.INT1\n"
                    "    MY_BUS: Bus.I2C1\n    MY_GAP: LIS3DH.INT3\nLIS3DH:\n  INT1: GPIO1\n"
                )
            with self.assertRaises(mp.PlacementError) as caught:
                mp.resolve(
                    placement("rak4631", "rak19007", {"SensorSlotC": "int-macro"}), data
                )
        self.assertIn(
            "int-macro in SensorSlotC: MY_GAP refers to LIS3DH.INT3, which the module does not set",
            caught.exception.problems,
        )
        with tempfile.TemporaryDirectory() as root:
            data = os.path.join(root, "config.d", "wisblock")
            shutil.copytree(DATA, data)
            with open(os.path.join(data, "module-int-macro.yaml"), "w") as f:
                f.write(
                    "WisBlock:\n  Type: sensor\n  Macros:\n    MY_INT: LIS3DH.INT1\n"
                    "    MY_BUS: Bus.I2C1\nLIS3DH:\n  INT1: GPIO1\n"
                )
            macros = mp.resolve_macros(
                placement("rak4631", "rak19007", {"SensorSlotC": "int-macro"}), data
            )
        self.assertEqual(macros, {"MY_INT": 4, "MY_BUS": "Wire"})

    def test_every_module_library_is_one_trim_knows(self):
        for name in sorted(os.listdir(DATA)):
            if name.startswith("module-"):
                with open(os.path.join(DATA, name)) as f:
                    block = (yaml.safe_load(f) or {}).get("WisBlock") or {}
                for library in block.get("Libraries") or []:
                    self.assertIn(library, mp.trim_catalog()[1], name)

    def test_trim_takes_yes_or_no(self):
        doc = placement("rak4631", "rak19007", {"I2CHeader": "RAK1921"})
        doc["WisBlock"]["Trim"] = "maybe"
        with self.assertRaises(mp.PlacementError) as caught:
            mp.resolve(doc, DATA)
        self.assertIn("WisBlock.Trim must be yes or no", caught.exception.problems)
        spec = mp.placement_from_spec(
            "rak19007 I2CHeader=RAK1921 Trim=yes", "rak4631", DATA
        )
        self.assertEqual(spec["WisBlock"]["Trim"], "yes")
        self.assertEqual(spec["WisBlock"]["Slots"], {"I2CHeader": "RAK1921"})

    def test_a_slot_takes_no_more_modules_than_the_carrier_has(self):
        text = self.problems(
            placement("rak4631", "rak19007", {"IOSlot": ["RAK12022", "RAK12022"]})
        )
        self.assertIn(
            "carrier rak19007 has 1 IOSlot, but 2 modules are placed in it", text
        )

    def test_a_placement_sets_a_module_setting(self):
        macros = self.macros(
            placement(
                "rak4631",
                "rak19007",
                {"IOSlot": {"Module": "RAK12022", "MAX31865": {"Wires": 4}}},
            )
        )
        self.assertEqual(macros["MAX31865_WIRES"], 4)
        self.assertEqual(macros["MAX31865_CS"], 26)

    def test_a_placement_cannot_set_a_wired_line_or_an_unknown_setting(self):
        found = self.problems(
            placement(
                "rak4631",
                "rak19007",
                {
                    "IOSlot": {
                        "Module": "RAK12022",
                        "MAX31865": {"DRDY": 5, "Bias": 1},
                        "LIS3DH": {"INT1": 6},
                    }
                },
            )
        )
        self.assertIn(
            "WisBlock.Slots.IOSlot.MAX31865.DRDY is wired by the slot and cannot be set here",
            found,
        )
        self.assertIn(
            "WisBlock.Slots.IOSlot.MAX31865.Bias: the module has no such setting", found
        )
        self.assertIn(
            "WisBlock.Slots.IOSlot.LIS3DH: the module has no LIS3DH settings", found
        )
        found = self.problems(
            placement(
                "rak4631",
                "rak19007",
                {"SensorSlotC": {"Module": "RAK1904", "I2C": {"I2CDevice": "x"}}},
            )
        )
        self.assertIn(
            "WisBlock.Slots.SensorSlotC.I2C.I2CDevice is wired by the slot", found
        )

    def test_a_setting_takes_a_single_value(self):
        found = self.problems(
            placement(
                "rak4631",
                "rak19007",
                {"IOSlot": {"Module": "RAK12022", "MAX31865": {"Wires": [4]}}},
            )
        )
        self.assertIn(
            "WisBlock.Slots.IOSlot.MAX31865.Wires must be a single value", found
        )

    def test_a_module_key_that_lists_names_must_be_a_list(self):
        # A bare string would otherwise be read one character at a time.
        with tempfile.TemporaryDirectory() as data:
            for name in os.listdir(DATA):
                shutil.copy(os.path.join(DATA, name), data)
            with open(os.path.join(data, "module-one-line.yaml"), "w") as f:
                f.write("WisBlock:\n  Type: sensor\n  Reserves: GPIO1\n")
            with self.assertRaises(mp.PlacementError) as caught:
                mp.resolve_macros(
                    placement("rak4631", "rak19007", {"SensorSlotC": "one-line"}), data
                )
        self.assertEqual(
            ["one-line: WisBlock.Reserves must be a list"], caught.exception.problems
        )

    def test_a_placement_that_is_not_a_mapping_is_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "placement.yaml")
            with open(path, "w") as f:
                f.write("- WisBlock\n")
            problems = []
            self.assertIsNone(mp.load_yaml(path, "placement", problems))
        self.assertEqual([f"placement file {path} is not a YAML mapping"], problems)

    def test_a_true_value_is_written_as_1(self):
        self.assertIn("#define FLAG 1\n", mp.render_header({"FLAG": True}))

    def test_the_command_line_finds_its_data_from_any_directory(self):
        with tempfile.TemporaryDirectory() as tmp:
            run = subprocess.run(
                [
                    sys.executable,
                    os.path.join(ROOT, "bin", "module_placement.py"),
                    "rak4631",
                    "rak19007",
                    "IOSlot=RAK12022",
                ],
                cwd=tmp,
                capture_output=True,
                text=True,
            )
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("#define MAX31865_CS 26", run.stdout)

    def test_a_whole_number_setting_takes_a_whole_number(self):
        found = self.problems(
            placement(
                "rak4631",
                "rak19007",
                {"IOSlot": {"Module": "RAK12022", "MAX31865": {"Wires": 3.5}}},
            )
        )
        self.assertIn(
            "WisBlock.Slots.IOSlot.MAX31865.Wires must be a whole number", found
        )

    def test_a_line_a_module_reserves_and_uses_counts_once(self):
        with tempfile.TemporaryDirectory() as data:
            for name in os.listdir(DATA):
                shutil.copy(os.path.join(DATA, name), data)
            with open(os.path.join(data, "module-reserve-and-use.yaml"), "w") as f:
                f.write(
                    "WisBlock:\n  Type: sensor\n  Reserves: [GPIO1]\nLIS3DH:\n  INT1: GPIO1\n"
                )
            resolver = mp.Resolver(data, True)
            resolver.run(
                placement("rak4631", "rak19007", {"SensorSlotC": "reserve-and-use"})[
                    "WisBlock"
                ]
            )
        self.assertEqual(
            resolver.uses["GPIO4"], ["reserve-and-use SensorSlotC.GPIO1"]
        )

    def test_slots_given_as_a_list_are_refused(self):
        self.assertIn(
            "WisBlock.Slots must map slot names to modules",
            self.problems(placement("rak4631", "rak19007", [])),
        )

    def test_a_rak3401_lr2021_keeps_io3_for_the_rf_switch(self):
        options = env_options(
            "variants/nrf52840/rak3401_lr2021/platformio.ini", "rak3401-lr2021"
        )
        self.assertEqual(
            mp.parse_signals(options["custom_wisblock_reserved"])["IO3"],
            "LR2021_POWER_EN",
        )

    def test_a_rak14000_brings_the_panel_and_its_three_buttons(self):
        macros = self.macros(placement("rak4631", "rak19007", {"IOSlot": "RAK14000"}))
        self.assertEqual(
            macros,
            {
                "MESHTASTIC_USE_EINK_UI": 1,
                "EINK_DISPLAY_MODEL": "GxEPD2_213_BN",
                "EINK_WIDTH": 250,
                "EINK_HEIGHT": 122,
                "PIN_EINK_CS": 26,
                "PIN_EINK_DC": 17,
                "PIN_EINK_BUSY": 4,
                "PIN_EINK_RES": -1,
                "PIN_BUTTON2": 21,
                "PIN_BUTTON1": 9,
                "DOWN_BUTTON_PIN": 10,
                "DOWN_BUTTON_ACTIVE_LOW": True,
                "DOWN_BUTTON_ACTIVE_PULLUP": True,
            },
        )

    def test_a_rak14000_is_limited_to_the_hosts_its_driver_supports(self):
        for host in ("rak3401", "rak3312"):
            with self.assertRaises(mp.PlacementError) as caught:
                mp.resolve(placement(host, "rak19007", {"IOSlot": "RAK14000"}), DATA)
            self.assertEqual(
                [f"RAK14000 in IOSlot: RAK14000 is not supported on host {host}"],
                caught.exception.problems,
            )

    def test_a_module_source_stays_under_src(self):
        with tempfile.TemporaryDirectory() as data:
            for name in os.listdir(DATA):
                shutil.copy(os.path.join(DATA, name), data)
            with open(os.path.join(data, "module-escape.yaml"), "w") as f:
                f.write(
                    "WisBlock:\n  Type: sensor\n  Sources: [../bin/x.cpp, /tmp/y.cpp, '..\\x.cpp', 'C:\\y.cpp']\n"
                )
            with self.assertRaises(mp.PlacementError) as caught:
                mp.resolve_macros(
                    placement("rak4631", "rak19007", {"SensorSlotC": "escape"}), data
                )
        self.assertEqual(
            [
                "escape: WisBlock.Sources names ../bin/x.cpp, which is not a path under src/",
                "escape: WisBlock.Sources names /tmp/y.cpp, which is not a path under src/",
                "escape: WisBlock.Sources names ..\\x.cpp, which is not a path under src/",
                "escape: WisBlock.Sources names C:\\y.cpp, which is not a path under src/",
            ],
            caught.exception.problems,
        )

    def test_every_module_source_exists(self):
        for name in sorted(os.listdir(DATA)):
            if name.startswith("module-"):
                with open(os.path.join(DATA, name)) as f:
                    block = (yaml.safe_load(f) or {}).get("WisBlock") or {}
                for source in block.get("Sources") or []:
                    self.assertTrue(
                        os.path.isfile(os.path.join(ROOT, "src", source)), source
                    )

    def test_a_module_limited_to_mcu_builds_is_refused_for_meshtasticd(self):
        resolver = mp.Resolver(DATA)
        with self.assertRaises(mp.PlacementError) as caught:
            resolver.run(
                placement("raspberry-pi", "rak6421", {"IOExtSlot1": "RAK14000"})[
                    "WisBlock"
                ]
            )
        self.assertEqual(
            [
                "RAK14000 in IOExtSlot1: RAK14000 is not supported in a meshtasticd build"
            ],
            caught.exception.problems,
        )

    def test_a_variant_value_kept_out_of_placement_builds_can_be_placed(self):
        with open(os.path.join(ROOT, "variants/nrf52840/rak4631/variant.h")) as f:
            names = mp.defines_outside_placement_guard(f.read())
        self.assertIn("RAK4630", names)
        for name in (
            "PIN_BUTTON1",
            "PIN_BUTTON2",
            "PIN_EINK_CS",
            "PIN_BUZZER",
            "PIN_GPS_PPS",
            "DETECTION_SENSOR_EN",
            "AQ_SET_PIN",
            "MAX31865_CS",
        ):
            self.assertNotIn(name, names)
        self.assertEqual(
            ["A", "C"],
            mp.defines_outside_placement_guard(
                "#define A 1\n#ifndef WISBLOCK_PLACEMENT\n#define B 1\n#else\n#define C 1\n#endif\n"
            ),
        )

    def test_a_repeated_key_in_a_placement_is_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "placement.yaml")
            with open(path, "w") as f:
                f.write(
                    "WisBlock:\n  Slots:\n    IOSlot: RAK12022\n    SensorSlotC: RAK1904\n    IOSlot: RAK14000\n"
                )
            problems = []
            self.assertIsNone(mp.load_yaml(path, "placement", problems))
        self.assertEqual(1, len(problems))
        self.assertIn("duplicate key IOSlot", problems[0])

    def test_solder_bridges_given_as_a_list_are_refused(self):
        doc = placement("raspberry-pi", "rak6421", {})
        doc["WisBlock"]["SolderBridges"] = []
        with self.assertRaises(mp.PlacementError) as caught:
            mp.Resolver(DATA).run(doc["WisBlock"])
        self.assertIn(
            "WisBlock.SolderBridges must map bridge names to open or closed",
            caught.exception.problems,
        )

    def test_two_modules_on_one_spi_chip_select_path_conflict(self):
        doc = placement(
            "raspberry-pi",
            "rak6421",
            {"IOExtSlot1": "RAK12022", "IOExtSlot2": "RAK12022"},
        )
        doc["WisBlock"]["SolderBridges"] = {"SB32": "closed", "SB33": "open"}
        with self.assertRaises(mp.PlacementError) as caught:
            mp.Resolver(DATA).run(doc["WisBlock"])
        self.assertIn("spidev0.0 is wired to more than one signal in use", "\n".join(caught.exception.problems))

    def test_an_empty_map_where_a_list_belongs_is_refused(self):
        with tempfile.TemporaryDirectory() as data:
            for name in os.listdir(DATA):
                shutil.copy(os.path.join(DATA, name), data)
            with open(os.path.join(data, "module-empty-map.yaml"), "w") as f:
                f.write("WisBlock:\n  Type: sensor\n  Reserves: {}\n")
            with self.assertRaises(mp.PlacementError) as caught:
                mp.resolve_macros(
                    placement("rak4631", "rak19007", {"SensorSlotC": "empty-map"}), data
                )
        self.assertEqual(
            ["empty-map: WisBlock.Reserves must be a list"], caught.exception.problems
        )

    def test_a_reserved_uart_counts_as_taken(self):
        with tempfile.TemporaryDirectory() as data:
            for name in os.listdir(DATA):
                shutil.copy(os.path.join(DATA, name), data)
            with open(os.path.join(data, "module-uart-io.yaml"), "w") as f:
                f.write("WisBlock:\n  Type: io\n  Reserves: [UART]\n")
            with open(os.path.join(data, "module-uart-sensor.yaml"), "w") as f:
                f.write("WisBlock:\n  Type: sensor\n  Reserves: [UART]\n")
            with self.assertRaises(mp.PlacementError) as caught:
                mp.resolve_macros(
                    placement(
                        "rak4631",
                        "rak19007",
                        {"IOSlot": "uart-io", "SensorSlotA": "uart-sensor"},
                    ),
                    data,
                )
        self.assertIn(
            "Serial1 is wired to more than one signal in use: uart-io IOSlot.UART, uart-sensor SensorSlotA.UART",
            caught.exception.problems,
        )

    def test_a_module_whose_driver_the_env_leaves_out_is_refused(self):
        self.assertIn(
            "a placed module provides environment, which this env builds without (MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR)",
            self.problems(
                placement("rak4631", "rak19007", {"SensorSlotD": "RAK1906"}),
                {"MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR"},
            ),
        )
        self.assertIn(
            "a placed module provides motion, which this env builds without (MESHTASTIC_EXCLUDE_ACCELEROMETER, MESHTASTIC_EXCLUDE_MAGNETOMETER)",
            self.problems(
                placement("rak4631", "rak19007", {"SensorSlotC": "RAK1904"}),
                {"MESHTASTIC_EXCLUDE_ACCELEROMETER", "MESHTASTIC_EXCLUDE_MAGNETOMETER"},
            ),
        )

    def test_a_class_left_out_in_part_still_takes_its_module(self):
        self.assertEqual(
            {},
            self.macros(
                placement("rak4631", "rak19007", {"SensorSlotC": "RAK1904"}),
                {"MESHTASTIC_EXCLUDE_MAGNETOMETER"},
            ),
        )

    def test_a_symlinked_library_counts_as_installed(self):
        with tempfile.TemporaryDirectory() as root:
            source = os.path.join(root, "src-lis3dh")
            os.makedirs(source)
            with open(os.path.join(source, "library.properties"), "w") as f:
                f.write("name=Adafruit LIS3DH\n")
            libdeps = os.path.join(root, "libdeps")
            os.makedirs(libdeps)
            with open(os.path.join(libdeps, "lis3dh.pio-link"), "w") as f:
                json.dump(
                    {"cwd": root, "spec": {"name": "lis3dh", "uri": "symlink://src-lis3dh"}},
                    f,
                )
            with open(os.path.join(libdeps, "gone.pio-link"), "w") as f:
                json.dump({"cwd": root, "spec": {"uri": "symlink://missing"}}, f)
            names = mp.installed_libraries([libdeps])
        self.assertEqual({"lis3dh", "src-lis3dh", "Adafruit LIS3DH"}, names)

    def test_a_flag_the_env_unflags_is_not_defined(self):
        class Env(dict):
            def GetProjectOption(self, name, default=None):
                return {
                    "build_flags": [
                        "-DMESHTASTIC_EXCLUDE_HEALTH_TELEMETRY=1 -D RAK_4631"
                    ],
                    "build_unflags": ["-DMESHTASTIC_EXCLUDE_HEALTH_TELEMETRY=1"],
                }.get(name, default)

        self.assertEqual({"RAK_4631"}, mp._defined_names(Env()))

    def test_installed_libraries_go_by_folder_and_manifest_name(self):
        with tempfile.TemporaryDirectory() as libdeps:
            os.makedirs(os.path.join(libdeps, "INA3221"))
            with open(os.path.join(libdeps, "INA3221", "library.properties"), "w") as f:
                f.write("name=INA3221_RT\nversion=0.4.2\n")
            os.makedirs(os.path.join(libdeps, "GxEPD2"))
            with open(os.path.join(libdeps, "GxEPD2", "library.json"), "w") as f:
                f.write('{"name": "GxEPD2"}')
            names = mp.installed_libraries([libdeps, os.path.join(libdeps, "none")])
        self.assertEqual({"INA3221", "INA3221_RT", "GxEPD2"}, names)

    def test_a_name_holding_a_path_is_refused(self):
        found = self.problems(
            placement("rak4631", "rak19007", {"IOSlot": "../wisblock/module-rak12022"})
        )
        self.assertIn(
            "WisBlock.Slots.IOSlot '../wisblock/module-rak12022' is not a name", found
        )
        self.assertNotIn("could not be read", found)
        found = self.problems(placement("rak4631", "../rak19007", {}))
        self.assertIn("WisBlock.Carrier '../rak19007' is not a name", found)

    def test_the_3v3_s_enable_line_is_reserved(self):
        text = self.problems(
            placement("rak4631", "rak19007", {"SensorSlotB": "RAK1904"})
        )
        self.assertIn(
            "carrier rak19007 3V3_S enable (IO2), RAK1904 SensorSlotB.GPIO2", text
        )

    def test_a_radio_module_is_refused_on_an_mcu_build(self):
        text = self.problems(placement("rak4631", "rak19007", {"IOSlot": "RAK13300"}))
        self.assertIn("a radio module cannot be added to a rak4631 build", text)

    def test_a_module_in_the_wrong_kind_of_slot_is_refused(self):
        text = self.problems(
            placement("rak4631", "rak19007", {"SensorSlotA": "RAK12022"})
        )
        self.assertIn(
            "RAK12022 is for io slots, but SensorSlotA is a sensor slot", text
        )

    def test_a_slot_the_carrier_lacks_is_refused(self):
        text = self.problems(placement("rak4631", "rak19003", {"IOSlot": "RAK12022"}))
        self.assertIn("slot 'IOSlot' does not exist on this carrier", text)

    def test_a_carrier_for_another_header_is_refused(self):
        text = self.problems(
            placement("raspberry-pi", "rak19007", {"IOSlot": "RAK12022"})
        )
        self.assertIn(
            "plugs into a wisblock-core header, which host raspberry-pi does not have",
            text,
        )

    def test_a_placement_replaces_a_value_the_env_sets(self):
        result = mp.resolve(
            placement(
                "rak4631",
                "rak19007",
                {"IOSlot": {"Module": "RAK12022", "MAX31865": {"Wires": 4}}},
            ),
            DATA,
            {"MAX31865_CS", "MAX31865_SPI", "MAX31865_WIRES"},
        )
        self.assertEqual(
            result.replaced, ["MAX31865_CS", "MAX31865_SPI", "MAX31865_WIRES"]
        )
        self.assertIn(
            "#undef MAX31865_WIRES\n#define MAX31865_WIRES 4\n",
            mp.render_header(result.macros, result.replaced),
        )

    def test_a_macro_the_variant_defines_is_refused(self):
        with self.assertRaises(mp.PlacementError) as caught:
            mp.resolve(
                placement("rak4631", "rak19007", {"IOSlot": "RAK12022"}),
                DATA,
                fixed={"MAX31865_CS": "variants/x/variant.h"},
            )
        self.assertIn(
            "MAX31865_CS is defined in variants/x/variant.h, so a placement cannot set it",
            caught.exception.problems,
        )

    def test_a_module_on_a_reserved_signal_is_refused(self):
        with self.assertRaises(mp.PlacementError) as caught:
            mp.resolve(
                placement("rak4631", "rak19007", {"IOSlot": "RAK12022"}),
                DATA,
                reserved={"IO6": "AQ_SET_PIN"},
            )
        self.assertIn(
            "GPIO10 is wired to more than one signal in use: rak4631 IO6 (AQ_SET_PIN), RAK12022 IOSlot.IO6",
            caught.exception.problems,
        )

    def test_a_module_on_a_shared_signal_is_warned(self):
        result = mp.resolve(
            placement("rak4631", "rak19007", {"SensorSlotC": "RAK1904"}),
            DATA,
            shared={"IO3": "PIN_BUZZER", "IO5": "PIN_BUTTON1"},
        )
        self.assertEqual(
            result.warnings,
            [
                "IO3 (pin 21) is also PIN_BUZZER in this build: RAK1904 SensorSlotC.GPIO2"
            ],
        )

    def test_an_empty_placement_is_warned(self):
        result = mp.resolve(placement("rak4631", "rak19007", {}), DATA)
        self.assertEqual(result.macros, {})
        self.assertEqual(result.warnings, ["WisBlock.Slots places no module"])

    def test_a_signal_list_must_pair_signal_and_macro(self):
        self.assertEqual(
            mp.parse_signals("AIN0:BATTERY_PIN IO3:PIN_BUZZER"),
            {"AIN0": "BATTERY_PIN", "IO3": "PIN_BUZZER"},
        )
        with self.assertRaises(mp.PlacementError):
            mp.parse_signals("AIN0")

    def test_an_i2c_module_is_refused_where_i2c_is_excluded(self):
        text = self.problems(
            placement("rak4631", "rak19007", {"SensorSlotC": "RAK1901"}),
            {"MESHTASTIC_EXCLUDE_I2C"},
        )
        self.assertIn("needs I2C, which this env builds without", text)


class OneLineSpecTest(unittest.TestCase):
    def test_a_spec_becomes_the_same_placement(self):
        doc = mp.placement_from_spec(
            "rak19007 IOSlot=RAK12022 SensorSlotC=RAK1904", "rak4631", DATA
        )
        self.assertEqual(
            doc,
            placement(
                "rak4631", "rak19007", {"IOSlot": "RAK12022", "SensorSlotC": "RAK1904"}
            ),
        )

    def test_a_comma_list_fills_a_slot_with_a_count(self):
        doc = mp.placement_from_spec(
            "rak19001 IOSlot=RAK12022,RAK13300 SensorSlotC=RAK1904", "rak4631", DATA
        )
        self.assertEqual(
            doc["WisBlock"]["Slots"],
            {"IOSlot": ["RAK12022", "RAK13300"], "SensorSlotC": "RAK1904"},
        )

    def test_a_solder_bridge_is_told_apart_from_a_slot(self):
        doc = mp.placement_from_spec(
            "rak6421 IOExtSlot2=RAK13300 SB21=open,SB22=closed", "raspberry-pi", DATA
        )
        self.assertEqual(doc["WisBlock"]["Slots"], {"IOExtSlot2": "RAK13300"})
        self.assertEqual(
            doc["WisBlock"]["SolderBridges"], {"SB21": "open", "SB22": "closed"}
        )

    def test_an_env_without_a_host_is_refused(self):
        with self.assertRaises(mp.PlacementError) as caught:
            mp.placement_from_spec("rak19007 IOSlot=RAK12022", "", DATA)
        self.assertIn("custom_wisblock_host", caught.exception.problems[0])

    def test_a_carrier_holding_a_path_is_refused_before_a_file_is_read(self):
        with self.assertRaises(mp.PlacementError) as caught:
            mp.placement_from_spec("../wisblock/carrier-rak19007", "rak4631", DATA)
        self.assertEqual(
            [
                "WisBlock.Carrier '../wisblock/carrier-rak19007' is not a name; use letters, digits and -"
            ],
            caught.exception.problems,
        )

    def test_a_key_given_twice_is_refused(self):
        for spec in (
            "rak19007 Trim=yes Trim=no",
            "rak19007 IOSlot=RAK12022 IOSlot=RAK14000",
        ):
            with self.assertRaises(mp.PlacementError) as caught:
                mp.placement_from_spec(spec, "rak4631", DATA)
            self.assertIn("more than once", caught.exception.problems[0], spec)

    def test_a_malformed_entry_is_refused(self):
        with self.assertRaises(mp.PlacementError) as caught:
            mp.placement_from_spec("rak19007 IOSlot", "rak4631", DATA)
        self.assertIn("is not Slot=Module", caught.exception.problems[0])


class SameRulesAsMeshtasticdTest(unittest.TestCase):
    """The resolver rules match WisBlockConfig.cpp; these reuse its fixtures and its messages."""

    def run_fixture(self, name):
        with open(os.path.join(FIXTURES, name)) as f:
            doc = yaml.safe_load(f)
        with self.assertRaises(mp.PlacementError) as caught:
            mp.Resolver(DATA).run(doc["WisBlock"])
        return "\n".join(caught.exception.problems)

    def test_a_misspelled_bridge_state_is_refused(self):
        with self.assertRaises(mp.PlacementError) as caught:
            mp.Resolver(DATA).run(
                {
                    "Host": "raspberry-pi",
                    "Carrier": "rak6421",
                    "Slots": {"IOExtSlot2": "RAK13300"},
                    "SolderBridges": {"SB21": "opne"},
                }
            )
        self.assertIn(
            "WisBlock.SolderBridges.SB21 must be open or closed",
            caught.exception.problems,
        )

    def test_two_closed_bridges_on_one_line(self):
        self.assertIn(
            "solder bridges SB17 and SB18 are both closed",
            self.run_fixture("rak6421-bridge-short.yaml"),
        )

    def test_a_second_radio_and_the_shared_gpio24(self):
        text = self.run_fixture("rak6421-dual-radio.yaml")
        self.assertIn("brings a second LoRa radio", text)
        self.assertIn("GPIO24 is wired to more than one signal in use", text)

    def test_a_sensor_interrupt_on_a_radio_pin(self):
        text = self.run_fixture("rak6421-rak1904-int-on-radio.yaml")
        self.assertIn(
            "GPIO12 is wired to more than one signal in use: RAK13300 IOExtSlot1.IO2, RAK1904 SensorSlotA.GPIO1",
            text,
        )


if __name__ == "__main__":
    unittest.main()
