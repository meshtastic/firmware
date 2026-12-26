#pragma once

#include <stdint.h>

// Pure SY6970 (T-Deck Max charger) conversions, kept free of I2C and of the vendor XPowersLib.
// Power.cpp owns the register reads; these helpers turn a register value into a verdict.

// REG0B[4:3] charge phase, in the order XPowersLib's ChargeStatus enum declares it.
enum Sy6970ChargeState : uint8_t {
    SY6970_CHARGE_STATE_NO_CHARGE = 0,
    SY6970_CHARGE_STATE_PRE_CHARGE = 1,
    SY6970_CHARGE_STATE_FAST_CHARGE = 2,
    SY6970_CHARGE_STATE_DONE = 3,
    SY6970_CHARGE_STATE_UNKNOWN = 4, // read failure; the register itself only encodes 0..3
};

/// Only a phase that pushes current into the pack. The vendor predicate also counts DONE, which
/// would paint a charging bolt on a full battery.
inline bool sy6970ChargeStateIsActive(uint8_t state)
{
    return state == SY6970_CHARGE_STATE_PRE_CHARGE || state == SY6970_CHARGE_STATE_FAST_CHARGE;
}

/// A negative read result is a failed transfer, not a phase.
inline uint8_t sy6970ChargeStateFromRegister(int raw)
{
    if (raw < 0)
        return SY6970_CHARGE_STATE_UNKNOWN;
    return static_cast<uint8_t>((raw >> 3) & 0x03);
}

/// REG0E battery voltage: 20 mV steps above a 2.304 V base, zero code means no reading. A failed
/// read is rejected first; masking it would turn -1 into 0x7F and report 4844 mV.
inline uint16_t sy6970BatteryVoltageMv(int raw)
{
    if (raw < 0)
        return 0;
    const uint8_t code = raw & 0x7F;
    if (code == 0)
        return 0;
    return code * 20 + 2304;
}
