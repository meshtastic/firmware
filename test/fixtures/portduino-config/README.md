# Portduino config fixtures

Input files for `bin/test-config-check.sh`, which drives a built `meshtasticd`
binary and asserts what `meshtasticd --check` reports about each one. Every file
here is referenced by name from that script, so renaming one means editing it too.

The theme is configuration that is accepted by the YAML parser but does not mean
what it looks like it means - the failures that otherwise only show up as a radio
that never transmits.

Each file carries a comment header naming its planted fault and what the checker is
expected to say about it, so a fixture can be read on its own. One assertion,
`malformed-indent.yaml`'s reported line number, counts those header lines - editing
that file's comments means updating the expected line in the script.

These files are exempt from `trunk fmt` (see `.trunk/trunk.yaml`): prettier rejects
the duplicate keys and bad indentation that are the entire point of them.

## Valid, one per radio module family

These must each report zero errors and zero warnings, and must resolve to the
module named in the file. A silent fallback to `sim` would otherwise pass.

| File                 | Module   | Family     |
| -------------------- | -------- | ---------- |
| `module-rf95.yaml`   | `RF95`   | SX127x     |
| `module-sx1262.yaml` | `sx1262` | SX126x     |
| `module-sx1268.yaml` | `sx1268` | SX126x     |
| `module-llcc68.yaml` | `LLCC68` | SX126x     |
| `module-sx1280.yaml` | `sx1280` | SX128x     |
| `module-lr1110.yaml` | `lr1110` | LR11xx     |
| `module-lr1120.yaml` | `lr1120` | LR11xx     |
| `module-lr1121.yaml` | `lr1121` | LR11xx     |
| `module-sim.yaml`    | `sim`    | simulated  |
| `module-auto.yaml`   | `auto`   | autodetect |

`valid.yaml` is a minimal SX126x config, and `empty-sections.yaml` (`Lora:` with
no body) exists to prove the checker does not invent a finding for it.

## Module naming

Names are matched exactly and are not consistently cased - `RF95` and `LLCC68`
are upper, `sx1262` and `lr1121` lower.

| File                     | Expected                                            |
| ------------------------ | --------------------------------------------------- |
| `module-unknown.yaml`    | `sx1263` is refused, and the valid set is listed.   |
| `module-wrong-case.yaml` | `llcc68` is refused with a "did you mean" for case. |

## LR11xx rfswitch table

| File                           | Expected                                                          |
| ------------------------------ | ----------------------------------------------------------------- |
| `rfswitch-valid.yaml`          | A full seven-mode table on an `lr1121` is clean.                  |
| `rfswitch-partial.yaml`        | Legal, but the omitted modes are named - they are driven all-LOW. |
| `rfswitch-bad-pin.yaml`        | `DIO9` is a real pin name but not a switch pin on an `lr1121`.    |
| `rfswitch-row-length.yaml`     | Rows shorter and longer than the declared pin count.              |
| `rfswitch-bad-level.yaml`      | `high` and `On`: anything not exactly `HIGH` is silently LOW.     |
| `rfswitch-no-pins.yaml`        | No `pins` list, so no switch pin is ever driven.                  |
| `rfswitch-too-many-pins.yaml`  | Six pins declared; only the first five are read.                  |
| `rfswitch-not-a-map.yaml`      | `rfswitch_table` given a scalar.                                  |
| `rfswitch-unknown-mode.yaml`   | `MODE_TRANSMIT` is not a mode.                                    |
| `rfswitch-stranded-modes.yaml` | A `MODE_` row one level out, sitting under `Lora:` doing nothing. |
| `rfswitch-auto-partial.yaml`   | **Silence guard** - under `auto` the omitted modes are not named. |
| `rfswitch-inert-table.yaml`    | **Silence guard** - an sx1262's rows are not judged individually. |

`rfswitch-partial.yaml` is legal but noted: the omitted modes are driven all-LOW.
`module-mismatch-lr11xx.yaml` (LR11xx with no table - cannot transmit) and
`module-mismatch-sx126x.yaml` (a table on a radio that never applies one) cover
the module/table disagreement in both directions.

Both silence guards exist because a mode list is only meaningful once the radio is known.
Under `Module: auto` the part has not been probed, so naming the omitted modes against the
union of both families would advise adding `MODE_TX_HP`, `MODE_GNSS` and `MODE_WIFI` rows to
what may turn out to be an LR20x0. On a module that applies no table at all, singling out one
row as ignored would imply the others are used, when the single `module-mismatch-sx126x.yaml`
warning already says the whole table is inert.

## LR20x0 rfswitch table and interrupt DIO

The table is handed to an LR20x0 as well as an LR11xx, and the two parts have neither the
same modes nor the same switch pins, so which findings are correct depends on the module.

| File                                    | Expected                                                                        |
| --------------------------------------- | ------------------------------------------------------------------------------- |
| `rfswitch-lr2021.yaml`                  | Clean. `MODE_RX_HF` is a real mode here, and `IRQ_DIO_NUM` keeps the IRQ clear. |
| `rfswitch-lr2021-irq-collision.yaml`    | `IRQ_DIO_NUM: 5` names a pin the table also drives as a switch line.            |
| `rfswitch-lr2021-irq-default.yaml`      | The same collision reached by omitting the key: the radio default is DIO5.      |
| `rfswitch-lr2021-irq-clear.yaml`        | **False-positive guard** - DIO5 as the IRQ, table on DIO6/7/8, is clean.        |
| `rfswitch-lr2021-irq-all-low.yaml`      | DIO5 listed in `pins` but driven LOW everywhere: still a collision.             |
| `rfswitch-lr2021-irq-out-of-range.yaml` | `IRQ_DIO_NUM: 3` is outside DIO5-DIO11, so it is discarded and DIO5 is used.    |
| `rfswitch-lr2021-irq-alias.yaml`        | `LR2021_IRQ_DIO_NUM` alongside `IRQ_DIO_NUM`: the older spelling does nothing.  |
| `rfswitch-lr2021-no-table.yaml`         | An LR20x0 with no table cannot transmit, same as an LR11xx without one.         |
| `rfswitch-lr2021-wrong-mode.yaml`       | `MODE_TX_HP` and `MODE_GNSS` are LR11xx modes an LR20x0 does not have.          |

`begin()` needs only SPI and BUSY, so a radio whose interrupt lands on a switch pin still
reports init success and then never receives a packet.

An out-of-range `IRQ_DIO_NUM` is refused twice, in `loadConfig()` and again in the driver before
it reaches RadioLib, so the checker judges it per file: by the time the merged config is built a
rejected value and an absent key look the same.

Why `-irq-all-low` is a fault and `-irq-clear` is not: `LR2021::config()` (from `begin()`)
points the IRQ DIO at `FUNCTION_IRQ`, then `setRfSwitchTable()` calls `setDioFunction(...,
FUNCTION_RF_SWITCH)` for every non-NC pin in the list whatever the levels are, and nothing
re-asserts the IRQ function afterwards. Listing the pin is what breaks it, not driving it.

`rfswitch-lr2021.yaml` also carries `LR2021_MAX_POWER` and `LR2021_MAX_POWER_HF` in a case
that must stay at zero warnings, so dropping either from the checker's schema fails it.

## TCXO probing (`Lora.TCXO_OPTIONAL`)

A variant declares "a TCXO may or may not be fitted" at compile time with `TCXO_OPTIONAL`.
A Portduino carrier cannot: the same `meshtasticd` binary runs on hardware populated either
way, so the statement arrives as YAML and is answered at runtime.

| File                               | Expected                                                                               |
| ---------------------------------- | -------------------------------------------------------------------------------------- |
| `tcxo-optional.yaml`               | Clean. No Vref given, so the TCXO attempt uses the 1.6 V radio default.                |
| `tcxo-optional-sx1262.yaml`        | Clean. Another family, explicit Vref, which is the one reported.                       |
| `tcxo-optional-unsupported.yaml`   | An SX128x has no TCXO reference to probe for, so the key is inert.                     |
| `tcxo-optional-contradiction.yaml` | `DIO3_TCXO_VOLTAGE: false` asks for DIO3 to be left alone; the probe drives it anyway. |

With the probe asked for and no voltage given, the driver tries the radio default rather
than skipping the TCXO attempt - otherwise there is nothing to fall back _from_.

## PA gain table (`TX_GAIN_LORA`)

Two shapes are accepted and they fail differently. A list is read element-by-element
with `.as<int>()` and NO fallback, so one bad entry throws and meshtasticd will not
start. A bare scalar is read as `.as<int>(0)` and merely falls back to 0. The table
is `uint16_t[22]`, so extra points are dropped and out-of-range values wrap.

| File                         | Expected                                                                  |
| ---------------------------- | ------------------------------------------------------------------------- |
| `txgain-scalar.yaml`         | **Clean, and a regression guard** - an earlier checker called this fatal. |
| `value-type-fatal-list.yaml` | A non-numeric list entry: throws, so meshtasticd will not start.          |
| `txgain-out-of-range.yaml`   | `-5` and `70000` wrap to a different gain than written.                   |
| `txgain-too-many.yaml`       | 25 points; everything past the 22nd is dropped.                           |

## Value types, ranges and units

| File                             | Expected                                                                                                                                                |
| -------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `value-type-fatal.yaml`          | `Logging.AsciiLogs` is the other no-fallback read: a bad value stops meshtasticd starting.                                                              |
| `value-type-silent.yaml`         | Wrong-typed values where the read has a default: silently replaced, so the setting does nothing.                                                        |
| `tcxo-millivolts.yaml`           | `DIO3_TCXO_VOLTAGE` is in VOLTS and multiplied by 1000, so `1800` silently asks for 1800V. Write `1.8`.                                                 |
| `port-out-of-range.yaml`         | `APIPort` outside 1024-65535 is silently ignored; `Webserver.Port` has no guard at all.                                                                 |
| `webserver-http-port.yaml`       | `Webserver.HTTPPort` out of range is an error; `HTTPBindAll` is a known key.                                                                            |
| `webserver-http-port-alone.yaml` | `HTTPPort` without `Port` is a warning: the web server never starts, so nothing listens.                                                                |
| `statusmessage-long.yaml`        | Copied into a `char[80]`, so it is safe but silently shortened to 79 characters.                                                                        |
| `configdir-missing.yaml`         | **Crash regression guard** - an unreadable `ConfigDirectory` used to abort meshtasticd (and `--check`) with SIGABRT via an uncaught `filesystem_error`. |

## Bluetooth

BLE support is compiled in only when sdbus-c++ is present, so a valid `Bluetooth:`
section is clean on a BLE build and reports the build-time gap as a warning on a
non-BLE build. The assertions only test what holds either way.

| File                         | Expected                                                                                         |
| ---------------------------- | ------------------------------------------------------------------------------------------------ |
| `bluetooth.yaml`             | The section parses, both keys are known, and no error is invented.                               |
| `bluetooth-bad-enabled.yaml` | `Enabled: maybe` is read with a fallback: silently replaced by `false`, so BLE never turns on.   |
| `bluetooth-bad-adapter.yaml` | `hci1junk` passes the MAC fallback but is not a BlueZ object path, so BLE silently never starts. |

## Serial module (`SerialModule`)

| File                             | Expected                                                                                         |
| -------------------------------- | ------------------------------------------------------------------------------------------------ |
| `serial-module.yaml`             | A `pty:` path is clean, `--output-yaml` writes it back, and that output loads clean again.       |
| `serial-module-append/`          | A `config.d` file with a `SerialModule` section but no `Path` keeps the path from `config.yaml`. |
| `serial-module-unknown-key.yaml` | `Baud` is a module setting, not a host one, so it is ignored. One warning.                       |

## Admin keys (`Security.AdminKeys`)

The host's config is the authority on who may administer the node: it is root-owned,
so unlike the persisted protobuf an already-authorized remote cannot rewrite it. Only
the first three keys fit `config.security.admin_key`; the rest are authorized from
this list alone.

| File                        | Expected                                                                                            |
| --------------------------- | --------------------------------------------------------------------------------------------------- |
| `adminkeys.yaml`            | Two keys, clean.                                                                                    |
| `adminkeys-bad.yaml`        | A key three characters short of 32 bytes. Read without a fallback, so meshtasticd refuses the file. |
| `adminkeys-not-a-list.yaml` | One key written as a scalar: nothing in it would be read, so the file is refused.                   |

A short or mistyped key is an error rather than a dropped entry because it would
authorize something other than what was written - and a file whose only admin key is
unreadable would otherwise boot a node nobody can administer.

`adminkeys-append/` is a whole tree: a `config.yaml` with one key pointing at a
`config.d/` holding two more. Admin keys are the one list that appends across files
rather than the last file winning, so an operator can drop in one file per admin.
`config.yaml` is always loaded first, so the effective list is deterministic and
`--output-yaml` can assert it by value.

## Command sensors (`Sensors`)

Each entry runs a shell command and puts the number it prints into the named
`EnvironmentMetrics` field. An entry meshtasticd cannot place stops it, rather than
booting a node that silently never reports that reading.

| File                      | Expected                                                                                               |
| ------------------------- | ------------------------------------------------------------------------------------------------------ |
| `sensors.yaml`            | Three sensors, one an air-quality type, two Types in mixed case. Clean apart from the info line.       |
| `sensors-bad-type.yaml`   | `humidity` is not a field name, so the file is refused and the valid types are listed.                 |
| `sensors-not-a-list.yaml` | One sensor written as a mapping, not a one-item list: nothing would be read, so refused.               |
| `sensors-warnings.yaml`   | Non-numeric and `.inf` `Scale` (both read as 1), an unknown key, one Type listed twice. Four warnings. |
| `sensors-empty.yaml`      | A bare `Sensors:` with its entries commented out is skipped like any empty section.                    |

`sensors-append/` mirrors `adminkeys-append/`: sensors append across files, so one
file per sensor in `config.d/` works, and `--output-yaml` asserts both by value.

## MAC address

The MAC no longer determines NodeNum - that comes from the public key - but a MAC
that fails to apply still falls through to the BlueZ and LoRa-serial fallbacks, and
if those yield nothing meshtasticd exits with "Blank MAC Address not allowed!".

| File                      | Expected                                                                                                                                    |
| ------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------- |
| `mac-conflict.yaml`       | Both `MACAddress` and `MACAddressSource`; meshtasticd refuses.                                                                              |
| `mac-malformed.yaml`      | `AA:BB:CC` is under 12 hex digits, so it is silently dropped.                                                                               |
| `mac-source-missing.yaml` | Names an interface with no `/sys/class/net/<n>/address`. Warning, not an error: it is machine-dependent and may be checked on another host. |

## Joystick buttons

`Input.JoystickButtons` is keyed by action, not by button, so an action can name a
single evdev code or a list of them and every one of those buttons drives it.

| File                        | Expected                                                                                                              |
| --------------------------- | --------------------------------------------------------------------------------------------------------------------- |
| `joystick-buttons.yaml`     | **Clean, and a regression guard** - four actions, two of them with several codes. One warning: the gamepad is absent. |
| `joystick-buttons-bad.yaml` | Three silent no-ops: an action name nothing reads, an evdev name where a code belongs, one code claimed twice.        |

## Displays, touchscreens and input devices

Settings that load without complaint and leave the screen blank or a device unread. The
`input-*` fixtures lean on `/dev/null`, which exists on every Linux host, rather than on
hardware.

| File                                 | Expected                                                                                 |
| ------------------------------------ | ---------------------------------------------------------------------------------------- |
| `display-spi-ok.yaml`                | **Clean, and a regression guard** - a full SPI panel, with `Rotate` as a boolean.        |
| `display-rotate-integer.yaml`        | Warning: `Display.Rotate` is true/false, and the hint names `OffsetRotate` for the turn. |
| `touchscreen-rotate-boolean.yaml`    | Warning: `Touchscreen.Rotate` is a number, and the hint says it is not true/false.       |
| `display-panel-unknown.yaml`         | Error: a `Panel` name nothing recognises, so there is no display.                        |
| `display-panel-wrong-case.yaml`      | Error naming the correct spelling.                                                       |
| `display-spi-incomplete.yaml`        | Error for the missing size, warning for the missing `DC` pin.                            |
| `display-spidev-malformed.yaml`      | Warning: the bus number silently stays 0.                                                |
| `touchscreen-i2c-no-address.yaml`    | Warning: an I2C controller with no `I2CAddr` is set up as SPI.                           |
| `touchscreen-module-wrong-case.yaml` | Warning naming the correct spelling.                                                     |
| `input-device-missing.yaml`          | Warning: the node does not exist, so the keyboard is silently off.                       |
| `input-device-not-evdev.yaml`        | Warnings: `/dev/null` is not an evdev node, and cannot be grabbed.                       |
| `input-pointer-x11.yaml`             | Warning: `PointerDevice` is not handed to the X11 display driver.                        |

## Arcade Bonnet buttons

`Input.ArcadeBonnetButtons` has the same shape as `JoystickButtons`, but names buttons as
printed on the bonnet (`1A`-`1F`) instead of by evdev code.

| File                     | Expected                                                                                                                  |
| ------------------------ | ------------------------------------------------------------------------------------------------------------------------- |
| `arcade-bonnet.yaml`     | **Clean** - hex address, mixed-case names, single and list forms.                                                         |
| `arcade-bonnet-bad.yaml` | Four silent no-ops: an address outside 0x20-0x27, an unknown action, a button the bonnet doesn't have, one claimed twice. |

## CH341 USB-SPI adapters

`spidev: ch341` is a different hardware model, not a variant of the same one. The Lora
pins become indexes on the adapter and are driven by the usermode USB driver -
`portduinoSetup()` skips `initGPIOPin()` for every one of them - so nothing is claimed
from a gpiochip. This is also the only shape that works on Windows and macOS, which have
no gpiochip, `gpiodetect` or `gpioinfo` to check anything against.

| File                  | Expected                                                                      |
| --------------------- | ----------------------------------------------------------------------------- |
| `usb-ch341.yaml`      | Clean, and the report lists adapter pins rather than resolved gpiochip lines. |
| `ch341-gpiochip.yaml` | A gpiochip and line mapping alongside `ch341`: read, stored, and never used.  |

## Structure

| File                      | Expected                                                                                                                                               |
| ------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `duplicate-key.yaml`      | yaml-cpp keeps the FIRST duplicate, so the later value is lost.                                                                                        |
| `nonmap-section.yaml`     | `Lora: invalid` - a known section whose body cannot be read.                                                                                           |
| `unknown-section.yaml`    | A top-level section meshtasticd never reads.                                                                                                           |
| `stranded-key.yaml`       | `spidev` left at the top level instead of inside a section.                                                                                            |
| `top-level-list.yaml`     | Document root is a sequence.                                                                                                                           |
| `empty-file.yaml`         | No content: comments only, which parse to a null document. A warning, not an error.                                                                    |
| `malformed-indent.yaml`   | Will not parse; the report must still name the file and line.                                                                                          |
| `pin-unknown-subkey.yaml` | A pin mapping accepts only `pin`, `gpiochip` and `line`.                                                                                               |
| `pin-unreadable.yaml`     | A non-numeric pin resolves to -1 and trips an assertion at startup.                                                                                    |
| `hub75-unknown-key.yaml`  | An unknown `Display.HUB75` option. On a build without rgbmatrix this also reports the missing HUB75 support, so the test asserts only the unknown key. |

## Across a config directory

`configd-conflict/` is a whole tree: a `config.yaml` pointing at a `config.d/`
holding two more `Lora:` sections. It covers the trap that a key not repeated in
the last-loaded file is reset to its default - here `config.yaml` sets
`DIO3_TCXO_VOLTAGE: 1800` and the effective configuration ends up without it.
The load order within `config.d/` comes from the filesystem, so the report warns
rather than assuming alphabetical order.

`rfswitch-last-wins/` covers `Lora.rfswitch_table` across two `config.d/` files. It
follows the same "last file loaded wins" rule as every other `Lora:` key - the loader
resets a table's pins and mode rows before applying a replacement, so an earlier
file's `MODE_RX` setting cannot leak through a later file that omits it. `--check`
reports this as the standard cross-file-overlap info, not a special-cased error.

`rfswitch-replace/` pins the replacement itself rather than the diagnostic. Which of
two `config.d/` files wins is up to the filesystem, so the fixture above cannot assert
the effective table by value; here the losing table sits in `config.yaml`, which is
always loaded before `config.d/`, and the winner is therefore deterministic. The loser
is the wider of the two - four pins and three mode rows, all `HIGH` - so any carryover
appears as a surviving pin, a surviving mode row, or a `HIGH` that should be `LOW`.
`--output-yaml` is what reports it: the `--check` report says no more than `set`.

## Peripheral sections (`MAX31865`, `LIS3DH`)

Chips that meshtasticd reaches by its own spidev or GPIO lines, read from the table in
`src/platform/portduino/PeripheralConfig.cpp`.

| File                                         | Expected                                                                     |
| -------------------------------------------- | ---------------------------------------------------------------------------- |
| `peripheral-clean.yaml`                      | Both sections echo back beside a radio; clean.                               |
| `peripheral-spidev-on-radio.yaml`            | MAX31865 on the radio's spidev; refused.                                     |
| `peripheral-pin-on-radio.yaml`               | LIS3DH INT1 on the radio IRQ; refused, also on a normal boot.                |
| `peripheral-wires-out-of-range.yaml`         | MAX31865 Wires: 5; refused.                                                  |
| `peripheral-no-spidev.yaml`                  | MAX31865 without a spidev; refused.                                          |
| `peripheral-ch341-enable-pin.yaml`           | A CH341 radio's Enable_Pins leave GPIO4 to LIS3DH INT1; clean.               |
| `peripheral-spidev-high-bus.yaml`            | MAX31865 on spidev10.0 passes; the 0-9 limit is display-only.                |
| `peripheral-spidev-on-implicit-display.yaml` | MAX31865 on spidev0.0, which an SPI display without a spidev opens; refused. |
| `peripheral-spidev-zero-padded.yaml`         | Display on spidev00.0 and MAX31865 on spidev0.0, one chip select; refused.   |
| `peripheral-spidev-on-display.yaml`          | MAX31865 on the display's spidev; refused.                                   |

## WisBlock carrier and modules (`WisBlock`)

`wisblock/` holds placements of the RAK6421 carrier on a host board. Each sets `AvailableDirectory` to
`bin/config.d/` relative to that directory, so they resolve against the carrier and module
files that ship rather than copies, and are run from there.

| File                                          | Expected                                                                             |
| --------------------------------------------- | ------------------------------------------------------------------------------------ |
| `wisblock/rak6421-gateway.yaml`               | Radio and SHTC3 resolve to pins, spidev and I2C; clean.                              |
| `wisblock/rak6421-rtd-slot2.yaml`             | Radio on spidev0.0, MAX31865 on spidev0.1 and SHTC3 resolve; clean.                  |
| `wisblock/rak6421-rak1904-slot-a.yaml`        | LIS3DH INT1/INT2 resolve to GPIO6/GPIO12 beside a slot 2 radio; clean.               |
| `wisblock/rak6421-rak1904-int-on-radio.yaml`  | LIS3DH INT2 lands on the slot 1 radio enable pin; refused.                           |
| `wisblock/rak6421-empty-lora-section.yaml`    | An empty `Lora:` beside the placement is not a conflict; clean.                      |
| `wisblock/rak6421-config-d-placement/`        | The packaged placement in config.d overrides `Module: auto`; clean.                  |
| `wisblock/rak6421-slot2-sb21-open.yaml`       | SB21 cut: slot 2 loses Reset with a warning, IRQ and Busy stay.                      |
| `wisblock/rak6421-dual-radio.yaml`            | Second radio refused, and GPIO24 shared by slot 1 Busy and slot 2 Reset.             |
| `wisblock/rak6421-wrong-slot-type.yaml`       | An IO module in a sensor slot.                                                       |
| `wisblock/rak6421-bridge-short.yaml`          | SB17 and SB18 both closed on IO5; one error, no extra unconnected warning.           |
| `wisblock/rak6421-flat-lora-too/config.yaml`  | A flat RAK6421 LoRa config left in `config.d/` next to a placement; refused.         |
| `wisblock/rak6421-lora-next-to-wisblock.yaml` | A `Lora` section in the same file as the placement; refused.                         |
| `wisblock/rak6421-rtd-wires-4.yaml`           | The placement sets the RAK12022 to 4 wires; clean.                                   |
| `wisblock/rak6421-setting-wired-by-slot.yaml` | A slot-wired line, an unknown setting, an absent section and `Lora.Module`; refused. |
| `wisblock/wisblock-not-a-map.yaml`            | `WisBlock` given as a scalar; refused without a crash.                               |
| `wisblock/rak6421-empty-lora-map.yaml`        | An empty `Lora: {}` beside the placement is not a conflict; clean.                   |
| `wisblock/rak6421-module-path.yaml`           | A module name holding a path; refused before any file is read.                       |
| `wisblock/rak6421-no-slots.yaml`              | Every slot commented out; warned.                                                    |
| `wisblock/rak6421-two-placements/`            | A placement in config.yaml and another in config.d; refused.                         |

## Running these as a normal boot

`malformed-indent.yaml`, `nonmap-section.yaml`, `module-unknown.yaml`,
`mac-conflict.yaml`, `hub75-unknown-key.yaml`, `adminkeys-bad.yaml`,
`adminkeys-not-a-list.yaml`, `sensors-bad-type.yaml`, `sensors-not-a-list.yaml`,
`peripheral-pin-on-radio.yaml` and `wisblock/rak6421-dual-radio.yaml` are also run _without_ `--check`,
where each must be rejected with a non-zero exit. That is the guard on `--check`
mode not having quietly made the normal path permissive. No other fixture is run
that way: a config meshtasticd accepts makes it boot a node and block.
