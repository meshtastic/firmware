#include "configuration.h"

#ifdef LM20MESHNODE

#include "concurrency/OSThread.h"
#include <Wire.h>

// nPM1300 setup for the LM20MeshNode (https://github.com/cvaldess/LM20MeshNode).
//
// The board starts with what the PMIC does on its own: BUCK2 (3.3 V main rail, VSET2) on, BUCK1 (GNSS rail,
// VSET1 grounded) off, battery charger disabled. Here the firmware takes over the GNSS rail, the USB input limit and
// the charger. Register addresses are 16 bit, instance base address in the high byte (nPM1300 Product Specification
// v1.3). BUCK2 is left on its VSET2 pin setting, so nothing here can move the MCU's own supply.

namespace
{
constexpr uint8_t NPM1300_ADDR = 0x6B;

constexpr uint16_t MAIN_EVENTSVBUSIN0SET = 0x0016;   // latched VBUS events, read
constexpr uint16_t MAIN_EVENTSVBUSIN0CLR = 0x0017;   // write 1 to clear
constexpr uint16_t MAIN_EVENTSVBUSIN1SET = 0x001A;   // latched thermal and USB-C CC events, read
constexpr uint16_t MAIN_EVENTSVBUSIN1CLR = 0x001B;   // write 1 to clear
constexpr uint16_t VBUSIN_TASKUPDATEILIMSW = 0x0200; // 1: switch from VBUSINILIMSTARTUP (100 mA) to VBUSINILIM0
constexpr uint16_t VBUSIN_VBUSINILIM0 = 0x0201;
constexpr uint16_t BCHARGER_BCHGENABLESET = 0x0304;
constexpr uint16_t BCHARGER_BCHGENABLECLR = 0x0305;
constexpr uint16_t BCHARGER_BCHGISETMSB = 0x0308;
constexpr uint16_t BCHARGER_BCHGISETLSB = 0x0309;
constexpr uint16_t BCHARGER_BCHGVTERM = 0x030C;
constexpr uint16_t BCHARGER_BCHGVTERMR = 0x030D;
constexpr uint16_t BUCK_BUCK1NORMVOUT = 0x0408;
constexpr uint16_t BUCK_BUCKENCTRL = 0x040C;
constexpr uint16_t BUCK_BUCKSWCTRLSEL = 0x040F;

constexpr uint8_t EVENTVBUSDETECTED = 1 << 0;   // EVENTSVBUSIN0
constexpr uint8_t EVENTCC1STATECHANGE = 1 << 4; // EVENTSVBUSIN1
constexpr uint8_t EVENTCC2STATECHANGE = 1 << 5; // EVENTSVBUSIN1
constexpr uint8_t VBUSINILIM_500MA = 5;
constexpr uint8_t VTERM_4V20 = 8;
constexpr uint8_t VTERM_4V00 = 4;
constexpr uint8_t BUCK1NORMVOUT_3V3 = 23;
constexpr uint8_t BUCKENCTRL_BUCK1_GPIO0 = 1;  // BUCK1 follows GPIO0 (P1.05, PIN_GPS_EN), not inverted
constexpr uint8_t BUCKSWCTRLSEL_BUCK1_REG = 1; // BUCK1 voltage from BUCK1NORMVOUT; BUCK2 stays on VSET2

// How often Npm1300VbusWatch reads the PMIC's latched VBUS and CC events.
constexpr int32_t VBUS_WATCH_INTERVAL_MS = 5000;

static_assert(NPM1300_CHARGE_CURRENT_MA >= 32 && NPM1300_CHARGE_CURRENT_MA <= 800 && NPM1300_CHARGE_CURRENT_MA % 2 == 0,
              "nPM1300 charge current: 32 to 800 mA in 2 mA steps");

bool npm1300Write(uint16_t reg, uint8_t value)
{
    Wire.beginTransmission(NPM1300_ADDR);
    Wire.write(static_cast<uint8_t>(reg >> 8));
    Wire.write(static_cast<uint8_t>(reg & 0xFF));
    Wire.write(value);
    return Wire.endTransmission() == 0;
}

bool npm1300Read(uint16_t reg, uint8_t &value)
{
    Wire.beginTransmission(NPM1300_ADDR);
    Wire.write(static_cast<uint8_t>(reg >> 8));
    Wire.write(static_cast<uint8_t>(reg & 0xFF));
    if (Wire.endTransmission(false) != 0 || Wire.requestFrom(NPM1300_ADDR, static_cast<size_t>(1)) != 1)
        return false;
    value = Wire.read();
    return true;
}

// USB input limit 500 mA instead of the 100 mA startup limit. The PMIC goes back to the startup limit each time VBUS
// is unplugged and plugged in again, so Npm1300VbusWatch calls this again after every reconnect.
bool applyVbusLimit()
{
    return npm1300Write(VBUSIN_VBUSINILIM0, VBUSINILIM_500MA) && npm1300Write(VBUSIN_TASKUPDATEILIMSW, 1);
}

// Restores the 500 mA USB input limit after each VBUS reconnect and each USB source detection (a change on CC1 or
// CC2). The PMIC latches those events in its event registers; its INTEN registers only choose which events drive a
// GPIO as an interrupt. PMIC_INT (GPIO1 to P1.06) is not set up, so the latched events are polled, and a reconnect
// between two runs is still seen. A failed restore is retried on every run until it succeeds.
class Npm1300VbusWatch : public concurrency::OSThread
{
  public:
    explicit Npm1300VbusWatch(bool retry) : OSThread("nPM1300Vbus"), pending(retry), warned(retry) {}

  protected:
    int32_t runOnce() override
    {
        uint8_t vbusEvents = 0;
        uint8_t ccEvents = 0;
        if (npm1300Read(MAIN_EVENTSVBUSIN0SET, vbusEvents) && npm1300Read(MAIN_EVENTSVBUSIN1SET, ccEvents)) {
            vbusEvents &= EVENTVBUSDETECTED;
            ccEvents &= EVENTCC1STATECHANGE | EVENTCC2STATECHANGE;
            // Cleared before the limit is written, so a reconnect during the writes latches again for the next run.
            // An event that fails to clear stays latched and only brings one more restore.
            if (vbusEvents)
                npm1300Write(MAIN_EVENTSVBUSIN0CLR, vbusEvents);
            if (ccEvents)
                npm1300Write(MAIN_EVENTSVBUSIN1CLR, ccEvents);
            pending |= vbusEvents || ccEvents;
        }

        if (pending) {
            pending = !applyVbusLimit();
            if (!pending)
                LOG_DEBUG("nPM1300: USB input limit set to 500 mA");
            else if (!warned)
                LOG_WARN("nPM1300: USB input limit not set, retrying every %d s", VBUS_WATCH_INTERVAL_MS / 1000);
            warned = pending;
        }
        return VBUS_WATCH_INTERVAL_MS;
    }

  private:
    bool pending; // a reconnect or a failed write left the limit to restore
    bool warned;  // the current run of failures has been logged
};
} // namespace

void lateInitVariant()
{
    // Each chain below stops at the first write the PMIC does not acknowledge, so no write runs on top of an earlier
    // one that failed.

    // GNSS rail: 3.3 V, switched by GPIO0. GPIO0 is an input after reset, driven by the MCU's PIN_GPS_EN, so
    // the GPS code powers the receiver on and off; it probes the receiver later, from its own thread.
    // The voltage first, so BUCK1 never starts at its 1.2 V default.
    const bool gnssOk = npm1300Write(BUCK_BUCK1NORMVOUT, BUCK1NORMVOUT_3V3) &&
                        npm1300Write(BUCK_BUCKSWCTRLSEL, BUCKSWCTRLSEL_BUCK1_REG) &&
                        npm1300Write(BUCK_BUCKENCTRL, BUCKENCTRL_BUCK1_GPIO0);

    const bool vbusOk = applyVbusLimit();

    // Charger: 1S LiPo, 4.20 V (4.00 V in the warm region), on-board 10 kOhm NTC (ADCNTCRSEL reset value).
    // The charge current may only change with the charger disabled (Product Specification 6.2.3), and the charger
    // is enabled only once every setting is in. No retry. A failed write after the disable leaves the charger off
    // until the next boot. If the disable itself fails, the charger's state is unknown: an MCU-only reset does not
    // reset the PMIC, so it may still be charging with the previous boot's settings.
    const bool chargerDisabled = npm1300Write(BCHARGER_BCHGENABLECLR, 1);
    const bool chargerOk = chargerDisabled && npm1300Write(BCHARGER_BCHGISETMSB, NPM1300_CHARGE_CURRENT_MA / 4) &&
                           npm1300Write(BCHARGER_BCHGISETLSB, (NPM1300_CHARGE_CURRENT_MA / 2) & 1) &&
                           npm1300Write(BCHARGER_BCHGVTERM, VTERM_4V20) && npm1300Write(BCHARGER_BCHGVTERMR, VTERM_4V00) &&
                           npm1300Write(BCHARGER_BCHGENABLESET, 1);

    if (gnssOk && vbusOk && chargerOk)
        LOG_INFO("nPM1300: GNSS rail 3.3 V on GPIO0, USB input 500 mA, charger on at %d mA", NPM1300_CHARGE_CURRENT_MA);
    else
        LOG_WARN("nPM1300 (0x%x) did not acknowledge a write: GNSS rail %s, USB input limit %s, charger %s", NPM1300_ADDR,
                 gnssOk ? "set" : "NOT set", vbusOk ? "set" : "NOT set",
                 chargerOk ? "on" : (chargerDisabled ? "off" : "state unknown"));

    new Npm1300VbusWatch(!vbusOk);
}

#endif
