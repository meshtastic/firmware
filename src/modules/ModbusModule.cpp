#include "ModbusModule.h"
#include "FSCommon.h"
#include "SPILock.h"
#include "concurrency/LockGuard.h"
#include <Arduino.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>

#define MODBUS_PATH "/prefs/modbus.json"
#define MODBUS_RESP_TIMEOUT_MS 500

ModbusModule *ModbusModule::instance = nullptr;

ModbusModule::ModbusModule() : OSThread("Modbus")
{
    instance = this;
    loadConfig();
    // Initialise UART1 if enabled
    if (cfg.enabled) {
        if (cfg.de_pin >= 0) { pinMode(cfg.de_pin, OUTPUT); deAssert(); }
        Serial1.begin(cfg.baud, SERIAL_8N1, cfg.rx_pin, cfg.tx_pin);
    }
    disable(); // runOnce() will re-enable when needed
    setIntervalFromNow(cfg.enabled ? cfg.interval_ms : 60000UL);
}

int32_t ModbusModule::runOnce()
{
    if (!cfg.enabled) return 60000;

    // Build request frame: addr, fc, reg_hi, reg_lo, count_hi, count_lo, crc_lo, crc_hi
    uint8_t req[8];
    req[0] = cfg.slave_id;
    req[1] = cfg.func_code;
    req[2] = (cfg.start_reg >> 8) & 0xFF;
    req[3] = cfg.start_reg & 0xFF;
    req[4] = (cfg.num_regs >> 8) & 0xFF;
    req[5] = cfg.num_regs & 0xFF;
    uint16_t crc = crc16(req, 6);
    req[6] = crc & 0xFF;
    req[7] = (crc >> 8) & 0xFF;

    uint8_t resp[256];
    last.ok = false;
    last.regs.clear();
    last.timestamp = millis();

    if (!txFrame(req, sizeof(req))) {
        last.error_code = 0xE0; // TX failure
        return cfg.interval_ms;
    }

    int rlen = rxFrame(resp, sizeof(resp), MODBUS_RESP_TIMEOUT_MS);
    if (rlen < 5) {
        last.error_code = 0xE1; // timeout / short frame
        return cfg.interval_ms;
    }

    // Verify CRC
    uint16_t rxCrc = (uint16_t)resp[rlen - 1] << 8 | resp[rlen - 2];
    if (crc16(resp, rlen - 2) != rxCrc) {
        last.error_code = 0xE2; // CRC mismatch
        return cfg.interval_ms;
    }

    // Check for Modbus exception
    if (resp[1] & 0x80) {
        last.error_code = resp[2];
        return cfg.interval_ms;
    }

    // Parse register values
    uint8_t byteCount = resp[2];
    uint8_t numRegs = byteCount / 2;
    for (uint8_t i = 0; i < numRegs; i++) {
        uint16_t val = (uint16_t)resp[3 + i * 2] << 8 | resp[4 + i * 2];
        last.regs.push_back(val);
    }
    last.ok = true;
    last.error_code = 0;
    return cfg.interval_ms;
}

bool ModbusModule::txFrame(uint8_t *buf, size_t len)
{
    if (cfg.de_pin >= 0) { digitalWrite(cfg.de_pin, HIGH); delayMicroseconds(100); }
    size_t written = Serial1.write(buf, len);
    Serial1.flush();
    deAssert();
    return written == len;
}

int ModbusModule::rxFrame(uint8_t *out, size_t maxLen, uint32_t timeoutMs)
{
    uint32_t deadline = millis() + timeoutMs;
    size_t pos = 0;
    while (millis() < deadline && pos < maxLen) {
        if (Serial1.available()) {
            out[pos++] = Serial1.read();
            deadline = millis() + 10; // extend on new byte
        }
    }
    return (int)pos;
}

uint16_t ModbusModule::crc16(const uint8_t *buf, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++) {
            if (crc & 0x0001) crc = (crc >> 1) ^ 0xA001;
            else              crc >>= 1;
        }
    }
    return crc;
}

void ModbusModule::deAssert()  { if (cfg.de_pin >= 0) digitalWrite(cfg.de_pin, LOW); }
void ModbusModule::deRelease() { if (cfg.de_pin >= 0) digitalWrite(cfg.de_pin, HIGH); }

// --- Persistence ---

void ModbusModule::loadConfig()
{
    concurrency::LockGuard guard(spiLock);
    auto f = FSCom.open(MODBUS_PATH, FILE_O_READ);
    if (!f) return;
    // Simple key=value parser avoids pulling in ArduinoJson
    String line;
    while (f.available()) {
        char c = f.read();
        if (c == '\n' || !f.available()) {
            if (!f.available() && c != '\n') line += c;
            int eq = line.indexOf('=');
            if (eq > 0) {
                String k = line.substring(0, eq);
                String v = line.substring(eq + 1);
                k.trim(); v.trim();
                if (k == "enabled")     cfg.enabled     = v == "1";
                else if (k == "slave")  cfg.slave_id    = (uint8_t)v.toInt();
                else if (k == "fc")     cfg.func_code   = (uint8_t)v.toInt();
                else if (k == "start")  cfg.start_reg   = (uint16_t)v.toInt();
                else if (k == "count")  cfg.num_regs    = (uint16_t)v.toInt();
                else if (k == "intv")   cfg.interval_ms = (uint32_t)v.toInt();
                else if (k == "baud")   cfg.baud        = (uint32_t)v.toInt();
                else if (k == "de")     cfg.de_pin      = (int8_t)v.toInt();
                else if (k == "tx")     cfg.tx_pin      = (int8_t)v.toInt();
                else if (k == "rx")     cfg.rx_pin      = (int8_t)v.toInt();
            }
            line = "";
        } else {
            line += c;
        }
    }
    f.close();
}

void ModbusModule::saveConfig()
{
    concurrency::LockGuard guard(spiLock);
    if (FSCom.exists(MODBUS_PATH)) FSCom.remove(MODBUS_PATH);
    auto f = FSCom.open(MODBUS_PATH, FILE_O_WRITE);
    if (!f) return;
    f.print("enabled="); f.println(cfg.enabled ? 1 : 0);
    f.print("slave=");   f.println(cfg.slave_id);
    f.print("fc=");      f.println(cfg.func_code);
    f.print("start=");   f.println(cfg.start_reg);
    f.print("count=");   f.println(cfg.num_regs);
    f.print("intv=");    f.println(cfg.interval_ms);
    f.print("baud=");    f.println(cfg.baud);
    f.print("de=");      f.println(cfg.de_pin);
    f.print("tx=");      f.println(cfg.tx_pin);
    f.print("rx=");      f.println(cfg.rx_pin);
    f.close();
}

// --- JSON helpers ---

std::string ModbusModule::jsonConfig() const
{
    char buf[256];
    snprintf(buf, sizeof(buf),
        "{\"enabled\":%s,\"slave_id\":%u,\"func_code\":%u,"
        "\"start_reg\":%u,\"num_regs\":%u,\"interval_ms\":%lu,"
        "\"baud\":%lu,\"de_pin\":%d,\"tx_pin\":%d,\"rx_pin\":%d}",
        cfg.enabled ? "true" : "false",
        cfg.slave_id, cfg.func_code,
        cfg.start_reg, cfg.num_regs, (unsigned long)cfg.interval_ms,
        (unsigned long)cfg.baud, cfg.de_pin, cfg.tx_pin, cfg.rx_pin);
    return buf;
}

std::string ModbusModule::jsonReading() const
{
    std::string out = "{\"ok\":";
    out += last.ok ? "true" : "false";
    out += ",\"ts\":";
    char tmp[32]; snprintf(tmp, sizeof(tmp), "%lu", (unsigned long)last.timestamp); out += tmp;
    out += ",\"error_code\":"; snprintf(tmp, sizeof(tmp), "%u", last.error_code); out += tmp;
    out += ",\"regs\":[";
    for (size_t i = 0; i < last.regs.size(); i++) {
        if (i) out += ',';
        snprintf(tmp, sizeof(tmp), "%u", last.regs[i]); out += tmp;
    }
    out += "]}";
    return out;
}

bool ModbusModule::applyConfigJson(const char *body, size_t len)
{
    // Minimal JSON field parser — no dependencies
    auto getVal = [&](const char *key) -> std::string {
        std::string k = std::string("\"") + key + "\"";
        const char *p = body;
        while (p < body + len) {
            const char *f = strstr(p, k.c_str());
            if (!f || f >= body + len) break;
            p = f + k.size();
            while (p < body + len && (*p == ' ' || *p == ':')) p++;
            if (p >= body + len) break;
            bool isStr = (*p == '"');
            if (isStr) p++;
            const char *start = p;
            while (p < body + len && (isStr ? *p != '"' : (*p != ',' && *p != '}'))) p++;
            return std::string(start, p - start);
        }
        return "";
    };

    std::string v;
    v = getVal("enabled");     if (!v.empty()) cfg.enabled     = (v == "true" || v == "1");
    v = getVal("slave_id");    if (!v.empty()) cfg.slave_id    = (uint8_t)atoi(v.c_str());
    v = getVal("func_code");   if (!v.empty()) cfg.func_code   = (uint8_t)atoi(v.c_str());
    v = getVal("start_reg");   if (!v.empty()) cfg.start_reg   = (uint16_t)atoi(v.c_str());
    v = getVal("num_regs");    if (!v.empty()) cfg.num_regs    = (uint16_t)atoi(v.c_str());
    v = getVal("interval_ms"); if (!v.empty()) cfg.interval_ms = (uint32_t)atoi(v.c_str());
    v = getVal("baud");        if (!v.empty()) cfg.baud        = (uint32_t)atoi(v.c_str());
    v = getVal("de_pin");      if (!v.empty()) cfg.de_pin      = (int8_t)atoi(v.c_str());
    v = getVal("tx_pin");      if (!v.empty()) cfg.tx_pin      = (int8_t)atoi(v.c_str());
    v = getVal("rx_pin");      if (!v.empty()) cfg.rx_pin      = (int8_t)atoi(v.c_str());

    saveConfig();

    // Re-init UART if pin/baud changed
    Serial1.end();
    if (cfg.enabled) {
        if (cfg.de_pin >= 0) { pinMode(cfg.de_pin, OUTPUT); deAssert(); }
        Serial1.begin(cfg.baud, SERIAL_8N1, cfg.rx_pin, cfg.tx_pin);
        setIntervalFromNow(cfg.interval_ms);
    }
    return true;
}
