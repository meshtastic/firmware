// Font pack storage in a NOR flash on an nRF52840's QSPI pins, for boards that define FONTPACK_FLASH_QSPI (and PIN_QSPI_*)
// along with the slot layout FONTPACK_FLASH_BASE, FONTPACK_FLASH_SLOT_SIZE and FONTPACK_FLASH_SLOTS. Single-line commands
// only, so a chip wired as plain SPI (IO0 = MOSI, IO1 = MISO) works too: the RAK15001 on a RAK4631.
#include "graphics/fontpack/FontPacks.h"

#if HAS_FONTPACKS && defined(ARCH_NRF52) && defined(FONTPACK_FLASH_QSPI)

#include "graphics/fontpack/RawFlash.h"
#include <Arduino.h>
#include <algorithm>
#include <cstring>
#include <nrfx_qspi.h>

// The core's nrfx_config.h doesn't set it; 6 is a priority the SoftDevice leaves to the application
#ifndef NRFX_QSPI_DEFAULT_CONFIG_IRQ_PRIORITY
#define NRFX_QSPI_DEFAULT_CONFIG_IRQ_PRIORITY 6
#endif

#ifndef FONTPACK_FLASH_QSPI_SIZE
#define FONTPACK_FLASH_QSPI_SIZE (4UL * 1024 * 1024)
#endif
// FONTPACK_FLASH_POWER_PIN: a pin that is HIGH while the chip is powered, for a chip on a switched rail (WisBlock 3V3_S)
// The QSPI clock: 32 MHz divided by this (NRF_QSPI_FREQ_DIV2: 16 MHz)
#ifndef FONTPACK_FLASH_QSPI_FREQ
#define FONTPACK_FLASH_QSPI_FREQ NRF_QSPI_FREQ_DIV2
#endif

namespace graphics
{

namespace
{

// Standard SPI NOR commands
constexpr uint8_t CMD_READ_JEDEC = 0x9F;
constexpr uint8_t CMD_READ_SR1 = 0x05;
constexpr uint8_t CMD_READ_SR2 = 0x35;
constexpr uint8_t CMD_WRITE_ENABLE = 0x06;
constexpr uint8_t CMD_WRITE_SR = 0x01;
constexpr uint8_t CMD_DEEP_POWER_DOWN = 0xB9;
constexpr uint8_t CMD_RELEASE_POWER_DOWN = 0xAB;
constexpr uint32_t PAGE_SIZE = 256;
constexpr uint32_t SECTOR_SIZE = 4096;
constexpr uint32_t BUSY_TIMEOUT_MS = 1000;

class QspiRawFlash : public RawFlash
{
  public:
    bool present() override
    {
        // Settled once the chip answered, or nothing did (no chip). With its rail off, or after a failed start, there's no
        // answer yet: asked again, at most every few seconds
        if (!isPresent && !absent && (lastProbe == 0 || millis() - lastProbe >= kProbeRetryMs)) {
            lastProbe = millis() | 1;
            isPresent = wake();
            if (!isPresent && railOff() && !railOffLogged) {
                LOG_WARN("FontPacks: the flash's power rail is off, flash not checked yet");
                railOffLogged = true;
            }
        }
        return isPresent;
    }

    bool settled() override { return isPresent || absent; }

    uint32_t size() const override { return FONTPACK_FLASH_QSPI_SIZE; }
    uint32_t eraseSize() const override { return SECTOR_SIZE; }

    bool read(uint32_t addr, void *buf, uint32_t len) override
    {
        if (!wake())
            return false;
        uint8_t *out = static_cast<uint8_t *>(buf);
        while (len > 0) {
            // EasyDMA needs a word-aligned RAM buffer, address and length: read through the bounce buffer
            const uint32_t aligned = addr & ~3UL, lead = addr - aligned;
            const uint32_t n = std::min<uint32_t>(len, sizeof(bounce) - lead);
            const uint32_t span = (lead + n + 3) & ~3UL;
            if (nrfx_qspi_read(bounce, span, aligned) != NRFX_SUCCESS)
                return false;
            memcpy(out, reinterpret_cast<uint8_t *>(bounce) + lead, n);
            out += n, addr += n, len -= n;
        }
        return true;
    }

    bool write(uint32_t addr, const void *buf, uint32_t len) override
    {
        if (!wake())
            return false;
        const uint8_t *in = static_cast<const uint8_t *>(buf);
        while (len > 0) {
            // One page program at a time, padded to whole words with 0xFF (which leaves erased bytes as they are)
            const uint32_t aligned = addr & ~3UL, lead = addr - aligned;
            const uint32_t pageLeft = PAGE_SIZE - (aligned % PAGE_SIZE);
            const uint32_t n = std::min<uint32_t>(len, pageLeft - lead);
            const uint32_t span = (lead + n + 3) & ~3UL;
            memset(bounce, 0xFF, span);
            memcpy(reinterpret_cast<uint8_t *>(bounce) + lead, in, n);
            if (nrfx_qspi_write(bounce, span, aligned) != NRFX_SUCCESS || !waitReady())
                return false;
            in += n, addr += n, len -= n;
        }
        return true;
    }

    bool erase(uint32_t addr, uint32_t len) override
    {
        if (addr % SECTOR_SIZE || len % SECTOR_SIZE || !wake())
            return false;
        for (uint32_t a = addr; a < addr + len; a += SECTOR_SIZE) {
            if (nrfx_qspi_erase(NRF_QSPI_ERASE_LEN_4KB, a) != NRFX_SUCCESS || !waitReady())
                return false;
        }
        return true;
    }

    void idle() override
    {
        if (!active)
            return;
        command(CMD_DEEP_POWER_DOWN, nullptr, 0, nullptr, 0);
        release();
    }

  private:
    void clearBlockProtection(uint8_t maker, uint8_t sr1, uint8_t sr2); // by the chip's maker (its JEDEC ID)
    // cppcheck-suppress uninitMemberVarPrivate ; a DMA bounce buffer, always written before it is read
    uint32_t bounce[PAGE_SIZE / 4]; // word-aligned, in RAM
    bool active = false;
    bool checked = false;
    static constexpr uint32_t kProbeRetryMs = 5000;
    bool isPresent = false;
    uint32_t lastProbe = 0; // millis() of the last check, 0 for none
    bool railOffLogged = false;
    bool absent = false;   // no chip answered: never start the QSPI again
    uint8_t jedec[3] = {}; // the ID read at the first start, checked at every wake

    /// A custom instruction: opcode, then tx bytes, then rx bytes (at most 8 in all)
    bool command(uint8_t opcode, const uint8_t *tx, uint8_t txLen, uint8_t *rx, uint8_t rxLen)
    {
        uint8_t data[8] = {0};
        if (txLen + rxLen > sizeof(data))
            return false;
        if (tx)
            memcpy(data, tx, txLen);
        nrf_qspi_cinstr_conf_t c = NRFX_QSPI_DEFAULT_CINSTR(opcode, (nrf_qspi_cinstr_len_t)(1 + txLen + rxLen));
        c.io2_level = true; // keep WP# and HOLD# high
        c.io3_level = true;
        if (nrfx_qspi_cinstr_xfer(&c, data, data) != NRFX_SUCCESS)
            return false;
        if (rx)
            memcpy(rx, data + txLen, rxLen);
        return true;
    }

    bool waitReady()
    {
        // The status register's busy bit, read with WP# and HOLD# high. (nrfx_qspi_mem_busy_check() drives them low: a chip
        // on hold doesn't answer, and its status reads as whatever the floating line gives)
        const uint32_t start = millis();
        uint8_t sr1 = 0;
        while (!command(CMD_READ_SR1, nullptr, 0, &sr1, 1) || (sr1 & 0x01)) {
            if (millis() - start > BUSY_TIMEOUT_MS) {
                LOG_WARN("FontPacks: QSPI flash busy timeout");
                return false;
            }
        }
        return true;
    }

    /// Sends the release-from-deep-power-down command by toggling the pins (SPI mode 0), before the QSPI takes them
    void releasePowerDownByGpio()
    {
        pinMode(PIN_QSPI_IO2, OUTPUT); // WP# and HOLD# high: a low HOLD# would pause the chip
        digitalWrite(PIN_QSPI_IO2, HIGH);
        pinMode(PIN_QSPI_IO3, OUTPUT);
        digitalWrite(PIN_QSPI_IO3, HIGH);
        pinMode(PIN_QSPI_CS, OUTPUT);
        digitalWrite(PIN_QSPI_CS, HIGH);
        pinMode(PIN_QSPI_SCK, OUTPUT);
        digitalWrite(PIN_QSPI_SCK, LOW);
        pinMode(PIN_QSPI_IO0, OUTPUT);
        delayMicroseconds(1);
        digitalWrite(PIN_QSPI_CS, LOW);
        for (int bit = 7; bit >= 0; bit--) {
            digitalWrite(PIN_QSPI_IO0, (CMD_RELEASE_POWER_DOWN >> bit) & 1);
            delayMicroseconds(1);
            digitalWrite(PIN_QSPI_SCK, HIGH);
            delayMicroseconds(1);
            digitalWrite(PIN_QSPI_SCK, LOW);
        }
        digitalWrite(PIN_QSPI_CS, HIGH);
        delayMicroseconds(50); // tRES1: a few microseconds on the chips we know
    }

    /// Releases the QSPI pins, without a command: the chip lost its power
    void release()
    {
        if (!active)
            return;
        nrfx_qspi_uninit();
        // nRF52840 anomaly 122: the QSPI keeps drawing current after it is disabled
        *(volatile uint32_t *)0x40029054UL = 1;
        active = false;
    }

    static bool railOff()
    {
#ifdef FONTPACK_FLASH_POWER_PIN
        return digitalRead(FONTPACK_FLASH_POWER_PIN) == LOW;
#else
        return false;
#endif
    }

    /// Starts the QSPI and wakes the chip from deep power-down, if needed
    bool wake()
    {
#ifdef FONTPACK_FLASH_POWER_ON
        // A rail meant to stay on (a WisBlock base's 3V3_S) found off: something else switched it, switch it back on
        if (railOff()) {
            const uint32_t pin = g_ADigitalPinMap[FONTPACK_FLASH_POWER_PIN];
            LOG_WARN("FontPacks: the flash's power rail was off (pin %s), switching it on",
                     nrf_gpio_pin_dir_get(pin) == NRF_GPIO_PIN_DIR_OUTPUT ? "output low" : "an input");
            pinMode(FONTPACK_FLASH_POWER_PIN, OUTPUT);
            digitalWrite(FONTPACK_FLASH_POWER_PIN, HIGH);
            delay(10); // the chip powers up
        }
#endif
        // The rail is off (the GPS sleeps): driving the pins would feed the unpowered chip through them
        if (railOff()) {
            release();
            return false;
        }
        if (active)
            return true;
        if (absent)
            return false;
        auto pin = [](uint32_t arduinoPin) { return static_cast<uint8_t>(g_ADigitalPinMap[arduinoPin]); };
        nrfx_qspi_config_t cfg = NRFX_QSPI_DEFAULT_CONFIG(pin(PIN_QSPI_SCK), pin(PIN_QSPI_CS), pin(PIN_QSPI_IO0),
                                                          pin(PIN_QSPI_IO1), pin(PIN_QSPI_IO2), pin(PIN_QSPI_IO3));
        // Single-line read and page program: no quad-enable bit needed
        cfg.prot_if.readoc = NRF_QSPI_READOC_FASTREAD;
        cfg.prot_if.writeoc = NRF_QSPI_WRITEOC_PP;
        cfg.phy_if.sck_freq = FONTPACK_FLASH_QSPI_FREQ;
        // While it activates, the QSPI waits for the chip to report ready; a chip in deep power-down doesn't answer (the
        // lines float), so the activation can time out: wake it first, from GPIO
        releasePowerDownByGpio();
        const nrfx_err_t err = nrfx_qspi_init(&cfg, nullptr, nullptr);
        if (err != NRFX_SUCCESS) {
            LOG_WARN("FontPacks: QSPI init failed (0x%x)", (unsigned)err);
            // A timed-out activation leaves the driver marked initialised: undo it, or every later init fails
            if (err == NRFX_ERROR_TIMEOUT) {
                nrfx_qspi_uninit();
                *(volatile uint32_t *)0x40029054UL = 1; // anomaly 122
            }
            return false;
        }
        active = true;
        if (checked) {
            // Out of deep power-down: the chip must answer with its ID again, or its data would read as junk
            for (int attempt = 0;; attempt++) {
                command(CMD_RELEASE_POWER_DOWN, nullptr, 0, nullptr, 0);
                delayMicroseconds(50);
                uint8_t again[3] = {0};
                command(CMD_READ_JEDEC, nullptr, 0, again, 3);
                if (memcmp(again, jedec, 3) == 0)
                    return true;
                if (attempt == 2) {
                    LOG_WARN("FontPacks: QSPI flash doesn't wake (JEDEC %02x %02x %02x)", again[0], again[1], again[2]);
                    release();
                    return false;
                }
            }
        }
        command(CMD_RELEASE_POWER_DOWN, nullptr, 0, nullptr, 0);
        delayMicroseconds(50);
        {
            uint8_t *id = jedec, sr1 = 0, sr2 = 0;
            // A command that fails says nothing about the chip: tried again later, not taken for "no chip"
            if (!command(CMD_READ_JEDEC, nullptr, 0, id, 3)) {
                LOG_WARN("FontPacks: QSPI flash ID not read, tried again later");
                release();
                return false;
            }
            checked = true;
            command(CMD_READ_SR1, nullptr, 0, &sr1, 1);
            command(CMD_READ_SR2, nullptr, 0, &sr2, 1);
            LOG_INFO("FontPacks: QSPI flash JEDEC %02x %02x %02x, SR1 %02x SR2 %02x", id[0], id[1], id[2], sr1, sr2);
            // No chip (an optional module missing): the lines read all 0 or all 1
            if ((id[0] == 0x00 && id[1] == 0x00 && id[2] == 0x00) || (id[0] == 0xFF && id[1] == 0xFF && id[2] == 0xFF)) {
                LOG_WARN("FontPacks: no flash chip answers, packs are kept as files");
                release();
                absent = true;
                return false;
            }
            // Block protection would make writes fail silently: clear it, where the status registers are known. The second
            // byte of a status write is not the same register on every chip (a Macronix chip's configuration register,
            // with one-time bits): only the first byte is written there
            clearBlockProtection(id[0], sr1, sr2);
        }
        return true;
    }
};

void QspiRawFlash::clearBlockProtection(uint8_t maker, uint8_t sr1, uint8_t sr2)
{
    uint8_t sr[2];
    uint32_t len;
    switch (maker) {
    case 0xC2: // Macronix (MX25R): BP0-BP3 in SR bits 2-5; no SR2 (0x35 reads nothing meaningful)
        if (!(sr1 & 0x3C))
            return;
        sr[0] = sr1 & ~0x3C;
        len = 1;
        break;
    case 0xEF: // Winbond, GigaDevice, Puya: BP0-BP4 in SR1 bits 2-6, CMP in SR2 bit 6, written together
    case 0xC8:
    case 0x85:
        if (!(sr1 & 0x7C) && !(sr2 & 0x40))
            return;
        sr[0] = sr1 & 0x83;
        sr[1] = sr2 & ~0x40;
        len = 2;
        break;
    default:
        if (sr1 & 0x7C)
            LOG_WARN("FontPacks: QSPI flash (maker %02x) may be write-protected (SR1 %02x): not changed", maker, sr1);
        return;
    }
    command(CMD_WRITE_ENABLE, nullptr, 0, nullptr, 0);
    command(CMD_WRITE_SR, sr, len, nullptr, 0);
    waitReady();
    LOG_INFO("FontPacks: QSPI flash block protection cleared");
}

QspiRawFlash qspiFlash;

} // namespace

RawFlash *fontPackFlash()
{
    return &qspiFlash;
}

} // namespace graphics

#endif
