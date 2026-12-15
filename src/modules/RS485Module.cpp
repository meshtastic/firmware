#include "RS485Module.h"
#include "FSCommon.h"
#include "SPILock.h"
#include "concurrency/LockGuard.h"
#include <Arduino.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cctype>

#define RS485_CFG_PATH "/prefs/rs485_channels.json"
#define RX_TIMEOUT_MS   500

RS485Module *RS485Module::instance = nullptr;

RS485Module::RS485Module() : OSThread("RS485Mod")
{
    instance = this;
    loadConfig();
    readings.resize(channels.size());
    if (!channels.empty()) {
        const auto &ch0 = channels[0];
        if (ch0.enabled) initUart(ch0.baud, ch0.parity, ch0.stop_bits);
    }
    if (de_pin >= 0) { pinMode(de_pin, OUTPUT); deAssert(); }
    setIntervalFromNow(500);
}

int32_t RS485Module::runOnce()
{
    if (channels.empty()) return 60000;

    size_t tries = 0;
    while (tries++ < channels.size()) {
        _chIdx = (_chIdx + 1) % channels.size();
        if (channels[_chIdx].enabled) break;
    }
    const Channel &ch = channels[_chIdx];
    if (!ch.enabled) return 10000;

    initUart(ch.baud, ch.parity, ch.stop_bits);

    Reading &rd = readings[_chIdx];
    rd.timestamp = millis();
    rd.ok = false;
    rd.error_code = 0;
    rd.value = 0;
    rd.regs.clear();
    rd.raw_line[0] = '\0';

    switch (ch.proto) {
        case RS485Module::MODBUS_RTU:   pollModbus(ch, rd);  break;
        case RS485Module::ASCII_STREAM: pollAscii(ch, rd);   break;
        case RS485Module::ASCII_POLL:   pollAscii(ch, rd);   break;
        case RS485Module::RAW_HEX_POLL: pollRawHex(ch, rd);  break;
        case RS485Module::BINARY_FRAME: pollBinary(ch, rd);  break;
    }

    return (int32_t)ch.poll_ms;
}

bool RS485Module::pollModbus(const Channel &ch, Reading &rd)
{
    uint8_t req[8];
    req[0] = ch.modbus.slave_id;
    req[1] = ch.modbus.func_code;
    req[2] = (ch.modbus.start_reg >> 8) & 0xFF;
    req[3] = ch.modbus.start_reg & 0xFF;
    req[4] = (ch.modbus.num_regs >> 8) & 0xFF;
    req[5] = ch.modbus.num_regs & 0xFF;
    uint16_t crc = crc16Modbus(req, 6);
    req[6] = crc & 0xFF;
    req[7] = (crc >> 8) & 0xFF;

    if (!txBytes(req, sizeof(req))) { rd.error_code = 0xE0; return false; }
    if (ch.modbus.settle_ms) delay(ch.modbus.settle_ms);

    uint8_t resp[256];
    int rlen = rxBytes(resp, sizeof(resp), RX_TIMEOUT_MS);
    if (rlen < 5) { rd.error_code = 0xE1; return false; }

    uint16_t rxCrc = (uint16_t)resp[rlen-1] << 8 | resp[rlen-2];
    if (crc16Modbus(resp, rlen-2) != rxCrc) { rd.error_code = 0xE2; return false; }
    if (resp[1] & 0x80) { rd.error_code = resp[2]; return false; }

    uint8_t byteCount = resp[2];
    for (uint8_t i = 0; i < byteCount/2; i++) {
        uint16_t v = (uint16_t)resp[3+i*2] << 8 | resp[4+i*2];
        rd.regs.push_back(v);
    }
    if (!rd.regs.empty())
        rd.value = rd.regs[0] * ch.scale + ch.offset;
    rd.ok = true;
    return true;
}

bool RS485Module::pollAscii(const Channel &ch, Reading &rd)
{
    if (!ch.ascii.is_stream && ch.ascii.cmd[0]) {
        size_t cmdLen = strlen(ch.ascii.cmd);
        if (!txBytes((const uint8_t *)ch.ascii.cmd, cmdLen)) { rd.error_code = 0xE0; return false; }
        if (ch.ascii.settle_ms) delay(ch.ascii.settle_ms);
    }
    char term = ch.ascii.terminator ? ch.ascii.terminator : '\n';
    int n = rxLine(rd.raw_line, sizeof(rd.raw_line)-1, term, RX_TIMEOUT_MS + ch.ascii.settle_ms);
    if (n <= 0) { rd.error_code = 0xE1; return false; }
    rd.raw_line[n] = '\0';

    const char *p = rd.raw_line;
    for (uint8_t i = 0; i < ch.ascii.field_idx; i++) {
        p = strchr(p, ',');
        if (!p) { rd.error_code = 0xE3; return false; }
        p++;
    }
    while (*p == ' ' || *p == '\t') p++;
    rd.value = (float)atof(p) * ch.scale + ch.offset;
    rd.ok = true;
    return true;
}

bool RS485Module::pollRawHex(const Channel &ch, Reading &rd)
{
    uint8_t cmd[32];
    size_t cmdLen = 0;
    if (!parseHexStr(ch.raw.cmd_hex, cmd, cmdLen)) { rd.error_code = 0xE4; return false; }
    if (cmdLen > 0) {
        if (!txBytes(cmd, cmdLen)) { rd.error_code = 0xE0; return false; }
        if (ch.raw.settle_ms) delay(ch.raw.settle_ms);
    }
    uint8_t resp[256];
    int rlen = rxBytes(resp, sizeof(resp), RX_TIMEOUT_MS);
    if (rlen <= 0) { rd.error_code = 0xE1; return false; }
    if ((int)(ch.raw.resp_offset + ch.raw.resp_len) > rlen) { rd.error_code = 0xE2; return false; }
    rd.value = extractFloat(resp, ch.raw.resp_offset, ch.raw.resp_len, ch.raw.byte_order) * ch.scale + ch.offset;
    rd.ok = true;
    return true;
}

bool RS485Module::pollBinary(const Channel &ch, Reading &rd)
{
    uint8_t buf[256];
    int rlen = rxBytes(buf, sizeof(buf), RX_TIMEOUT_MS);
    if (rlen <= 0) { rd.error_code = 0xE1; return false; }

    uint8_t *frame = buf;
    int frameLen = rlen;
    if (ch.binary.start_byte) {
        uint8_t *f = (uint8_t *)memchr(buf, ch.binary.start_byte, rlen);
        if (!f) { rd.error_code = 0xE3; return false; }
        frame = f; frameLen = rlen - (int)(f - buf);
    }
    if (ch.binary.frame_len > 0 && frameLen < ch.binary.frame_len) { rd.error_code = 0xE2; return false; }
    if ((int)(ch.binary.field_offset + ch.binary.field_len) > frameLen) { rd.error_code = 0xE2; return false; }
    rd.value = extractFloat(frame, ch.binary.field_offset, ch.binary.field_len, ch.binary.byte_order) * ch.scale + ch.offset;
    rd.ok = true;
    return true;
}

void RS485Module::initUart(uint32_t baud, uint8_t parity, uint8_t stop_bits)
{
    if (baud == _currentBaud && parity == _currentParity && stop_bits == _currentStop) return;
    Serial1.end();
    uint32_t mode = SERIAL_8N1;
    if (parity == 1) mode = stop_bits == 2 ? SERIAL_8E2 : SERIAL_8E1;
    else if (parity == 2) mode = stop_bits == 2 ? SERIAL_8O2 : SERIAL_8O1;
    else if (stop_bits == 2) mode = SERIAL_8N2;
    Serial1.begin(baud, mode, rx_pin, tx_pin);
    _currentBaud = baud;
    _currentParity = parity;
    _currentStop = stop_bits;
}

bool RS485Module::txBytes(const uint8_t *buf, size_t len)
{
    deRelease(); delayMicroseconds(100);
    size_t n = Serial1.write(buf, len);
    Serial1.flush();
    deAssert();
    return n == len;
}

int RS485Module::rxBytes(uint8_t *out, size_t maxLen, uint32_t timeoutMs)
{
    uint32_t deadline = millis() + timeoutMs;
    size_t pos = 0;
    while (millis() < deadline && pos < maxLen) {
        if (Serial1.available()) {
            out[pos++] = Serial1.read();
            deadline = millis() + 10;
        }
    }
    return (int)pos;
}

int RS485Module::rxLine(char *out, size_t maxLen, char term, uint32_t timeoutMs)
{
    uint32_t deadline = millis() + timeoutMs;
    size_t pos = 0;
    while (millis() < deadline && pos < maxLen - 1) {
        if (Serial1.available()) {
            char c = Serial1.read();
            if (c == term) break;
            if (c != '\r') out[pos++] = c;
            deadline = millis() + 50;
        }
    }
    return (int)pos;
}

void RS485Module::deAssert()  { if (de_pin >= 0) digitalWrite(de_pin, LOW);  }
void RS485Module::deRelease() { if (de_pin >= 0) digitalWrite(de_pin, HIGH); }

bool RS485Module::parseHexStr(const char *s, uint8_t *out, size_t &outLen)
{
    outLen = 0;
    while (*s) {
        while (*s == ' ') s++;
        if (!*s) break;
        if (!isxdigit(s[0]) || !isxdigit(s[1])) return false;
        char tmp[3] = {s[0], s[1], 0};
        out[outLen++] = (uint8_t)strtol(tmp, nullptr, 16);
        s += 2;
    }
    return true;
}

float RS485Module::extractFloat(const uint8_t *buf, uint8_t offset, uint8_t len, uint8_t bo)
{
    uint32_t v = 0;
    for (uint8_t i = 0; i < len && i < 4; i++) {
        uint8_t b = buf[offset + (bo == 0 ? i : (len-1-i))];
        v = (v << 8) | b;
    }
    if (len == 4) { float f; memcpy(&f, &v, 4); return f; }
    return (float)v;
}

uint16_t RS485Module::crc16Modbus(const uint8_t *buf, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++)
            crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : (crc >> 1);
    }
    return crc;
}

void RS485Module::loadConfig()
{
    channels.clear();
    concurrency::LockGuard guard(spiLock);
    auto f = FSCom.open(RS485_CFG_PATH, FILE_O_READ);
    if (!f) return;
    String line;
    while (f.available()) {
        char c = f.read();
        if (c == '\n' || !f.available()) {
            if (!f.available() && c != '\n') line += c;
            if (line.startsWith("#") || line.length() < 5) { line = ""; continue; }
            Channel ch{};
            ch.scale = 1.0f; ch.stop_bits = 1;
            int pos = 0;
            auto nf = [&]() -> String { int e=line.indexOf('|',pos); String s=e<0?line.substring(pos):line.substring(pos,e); pos=e<0?(int)line.length():e+1; return s; };
            ch.idx       = (uint8_t)nf().toInt();
            ch.proto     = (uint8_t)nf().toInt();
            strncpy(ch.name, nf().c_str(), sizeof(ch.name)-1);
            strncpy(ch.unit, nf().c_str(), sizeof(ch.unit)-1);
            ch.baud      = (uint32_t)nf().toInt();
            ch.parity    = (uint8_t)nf().toInt();
            ch.stop_bits = (uint8_t)nf().toInt();
            ch.poll_ms   = (uint32_t)nf().toInt();
            ch.scale     = nf().toFloat();
            ch.offset    = nf().toFloat();
            ch.enabled   = nf().toInt() != 0;
            String extra = nf();
            int ep = 0;
            auto ef = [&]() -> String { int e=extra.indexOf('|',ep); String s=e<0?extra.substring(ep):extra.substring(ep,e); ep=e<0?(int)extra.length():e+1; return s; };
            switch (ch.proto) {
                case MODBUS_RTU:
                    ch.modbus.slave_id  =(uint8_t)ef().toInt(); ch.modbus.func_code=(uint8_t)ef().toInt();
                    ch.modbus.start_reg =(uint16_t)ef().toInt(); ch.modbus.num_regs=(uint16_t)ef().toInt();
                    ch.modbus.settle_ms =(uint16_t)ef().toInt(); break;
                case ASCII_STREAM: case ASCII_POLL: {
                    String cmd=ef(); strncpy(ch.ascii.cmd,cmd.c_str(),sizeof(ch.ascii.cmd)-1);
                    ch.ascii.settle_ms=(uint16_t)ef().toInt(); ch.ascii.field_idx=(uint8_t)ef().toInt();
                    String t=ef(); ch.ascii.terminator=t.length()?t[0]:'\n';
                    ch.ascii.is_stream=(ch.proto==ASCII_STREAM); break;}
                case RAW_HEX_POLL: {
                    String cmd=ef(); strncpy(ch.raw.cmd_hex,cmd.c_str(),sizeof(ch.raw.cmd_hex)-1);
                    ch.raw.settle_ms=(uint16_t)ef().toInt(); ch.raw.resp_offset=(uint8_t)ef().toInt();
                    ch.raw.resp_len=(uint8_t)ef().toInt(); ch.raw.byte_order=(uint8_t)ef().toInt(); break;}
                case BINARY_FRAME:
                    ch.binary.start_byte=(uint8_t)ef().toInt(); ch.binary.frame_len=(uint8_t)ef().toInt();
                    ch.binary.field_offset=(uint8_t)ef().toInt(); ch.binary.field_len=(uint8_t)ef().toInt();
                    ch.binary.byte_order=(uint8_t)ef().toInt(); ch.binary.is_stream=ef().toInt()!=0; break;
            }
            channels.push_back(ch);
            line = "";
        } else { line += c; }
    }
    f.close();
}

void RS485Module::saveConfig()
{
    concurrency::LockGuard guard(spiLock);
    if (FSCom.exists(RS485_CFG_PATH)) FSCom.remove(RS485_CFG_PATH);
    auto f = FSCom.open(RS485_CFG_PATH, FILE_O_WRITE);
    if (!f) return;
    for (const auto &ch : channels) {
        f.printf("%u|%u|%s|%s|%lu|%u|%u|%lu|%.6g|%.6g|%u|",
            ch.idx, ch.proto, ch.name, ch.unit,
            (unsigned long)ch.baud, ch.parity, ch.stop_bits,
            (unsigned long)ch.poll_ms, ch.scale, ch.offset, ch.enabled?1:0);
        switch (ch.proto) {
            case MODBUS_RTU:
                f.printf("%u|%u|%u|%u|%u",ch.modbus.slave_id,ch.modbus.func_code,ch.modbus.start_reg,ch.modbus.num_regs,ch.modbus.settle_ms); break;
            case ASCII_STREAM: case ASCII_POLL:
                f.printf("%s|%u|%u|%c",ch.ascii.cmd,ch.ascii.settle_ms,ch.ascii.field_idx,ch.ascii.terminator?ch.ascii.terminator:'\n'); break;
            case RAW_HEX_POLL:
                f.printf("%s|%u|%u|%u|%u",ch.raw.cmd_hex,ch.raw.settle_ms,ch.raw.resp_offset,ch.raw.resp_len,ch.raw.byte_order); break;
            case BINARY_FRAME:
                f.printf("%u|%u|%u|%u|%u|%u",ch.binary.start_byte,ch.binary.frame_len,ch.binary.field_offset,ch.binary.field_len,ch.binary.byte_order,ch.binary.is_stream?1:0); break;
        }
        f.println();
    }
    f.close();
}

static std::string jStr(const char *s)
{
    std::string o="\"";
    for(const char *p=s;*p;p++){if(*p=='"'||*p=='\\')o+='\\';o+=*p;}
    o+='"'; return o;
}

std::string RS485Module::jsonChannels() const
{
    std::string out="[";
    for(size_t i=0;i<channels.size();i++){
        const Channel &ch=channels[i];
        char buf[512];
        snprintf(buf,sizeof(buf),
            "{\"idx\":%u,\"proto\":%u,\"name\":%s,\"unit\":%s,"
            "\"baud\":%lu,\"parity\":%u,\"stop_bits\":%u,\"poll_ms\":%lu,"
            "\"scale\":%g,\"offset\":%g,\"enabled\":%s",
            ch.idx,ch.proto,jStr(ch.name).c_str(),jStr(ch.unit).c_str(),
            (unsigned long)ch.baud,ch.parity,ch.stop_bits,(unsigned long)ch.poll_ms,
            ch.scale,ch.offset,ch.enabled?"true":"false");
        out+=buf;
        switch(ch.proto){
            case MODBUS_RTU:
                snprintf(buf,sizeof(buf),",\"modbus\":{\"slave_id\":%u,\"func_code\":%u,\"start_reg\":%u,\"num_regs\":%u,\"settle_ms\":%u}",
                    ch.modbus.slave_id,ch.modbus.func_code,ch.modbus.start_reg,ch.modbus.num_regs,ch.modbus.settle_ms);
                out+=buf; break;
            case ASCII_STREAM: case ASCII_POLL:
                out+=",\"ascii\":{\"cmd\":"; out+=jStr(ch.ascii.cmd);
                snprintf(buf,sizeof(buf),",\"settle_ms\":%u,\"field_idx\":%u,\"is_stream\":%s}",
                    ch.ascii.settle_ms,ch.ascii.field_idx,ch.ascii.is_stream?"true":"false");
                out+=buf; break;
            case RAW_HEX_POLL:
                out+=",\"raw\":{\"cmd_hex\":"; out+=jStr(ch.raw.cmd_hex);
                snprintf(buf,sizeof(buf),",\"settle_ms\":%u,\"resp_offset\":%u,\"resp_len\":%u,\"byte_order\":%u}",
                    ch.raw.settle_ms,ch.raw.resp_offset,ch.raw.resp_len,ch.raw.byte_order);
                out+=buf; break;
            case BINARY_FRAME:
                snprintf(buf,sizeof(buf),",\"binary\":{\"start_byte\":%u,\"frame_len\":%u,\"field_offset\":%u,\"field_len\":%u,\"byte_order\":%u,\"is_stream\":%s}",
                    ch.binary.start_byte,ch.binary.frame_len,ch.binary.field_offset,
                    ch.binary.field_len,ch.binary.byte_order,ch.binary.is_stream?"true":"false");
                out+=buf; break;
        }
        out+='}';
        if(i+1<channels.size())out+=',';
    }
    out+=']'; return out;
}

std::string RS485Module::jsonReadings() const
{
    std::string out="[";
    for(size_t i=0;i<readings.size();i++){
        const Reading &rd=readings[i];
        char buf[256];
        snprintf(buf,sizeof(buf),"{\"idx\":%zu,\"ok\":%s,\"ts\":%lu,\"value\":%g,\"error_code\":%u",
            i,rd.ok?"true":"false",(unsigned long)rd.timestamp,rd.value,rd.error_code);
        out+=buf;
        if(rd.raw_line[0]){out+=",\"raw\":";out+=jStr(rd.raw_line);}
        if(!rd.regs.empty()){
            out+=",\"regs\":[";
            for(size_t j=0;j<rd.regs.size();j++){if(j)out+=',';snprintf(buf,sizeof(buf),"%u",rd.regs[j]);out+=buf;}
            out+=']';
        }
        out+='}';
        if(i+1<readings.size())out+=',';
    }
    out+=']'; return out;
}

bool RS485Module::applyConfigJson(const char *body, size_t len)
{
    auto getStr=[&](const char *src,size_t slen,const char *key)->std::string{
        std::string k=std::string("\"")+key+"\"";
        const char *p=src;
        while(p<src+slen){
            const char *f=(const char*)memmem(p,src+slen-p,k.c_str(),k.size());
            if(!f)break; p=f+k.size();
            while(p<src+slen&&(*p==' '||*p==':'))p++;
            if(p>=src+slen)break;
            bool isS=(*p=='"'); if(isS)p++;
            const char *s=p;
            while(p<src+slen&&(isS?*p!='"':(*p!=','&&*p!='}')))p++;
            return std::string(s,p-s);
        }
        return "";
    };
    auto getNum=[&](const char *s,size_t l,const char *k)->long{auto v=getStr(s,l,k);return v.empty()?0:atol(v.c_str());};
    auto getBool=[&](const char *s,size_t l,const char *k)->bool{auto v=getStr(s,l,k);return v=="true"||v=="1";};

    const char *arrStart=(const char*)memchr(body,'[',len);
    if(!arrStart)return false;
    const char *arrEnd=body+len;

    std::vector<Channel> newChs;
    uint8_t idx=0;
    const char *p=arrStart+1;
    while(p<arrEnd){
        const char *ob=(const char*)memchr(p,'{',arrEnd-p);
        if(!ob)break;
        int depth=1;const char *oe=ob+1;
        while(oe<arrEnd&&depth>0){if(*oe=='{')depth++;else if(*oe=='}')depth--;oe++;}
        if(depth!=0)break;
        size_t objLen=oe-ob;

        Channel ch{};
        ch.idx=(uint8_t)idx++;ch.scale=1.0f;ch.stop_bits=1;
        ch.proto=(uint8_t)getNum(ob,objLen,"proto");
        {auto s=getStr(ob,objLen,"name");strncpy(ch.name,s.c_str(),sizeof(ch.name)-1);}
        {auto s=getStr(ob,objLen,"unit");strncpy(ch.unit,s.c_str(),sizeof(ch.unit)-1);}
        ch.baud=(uint32_t)getNum(ob,objLen,"baud");if(!ch.baud)ch.baud=9600;
        ch.parity=(uint8_t)getNum(ob,objLen,"parity");
        ch.stop_bits=(uint8_t)getNum(ob,objLen,"stop_bits");if(!ch.stop_bits)ch.stop_bits=1;
        ch.poll_ms=(uint32_t)getNum(ob,objLen,"poll_ms");if(!ch.poll_ms)ch.poll_ms=5000;
        {auto s=getStr(ob,objLen,"scale");ch.scale=s.empty()?1.0f:(float)atof(s.c_str());}
        {auto s=getStr(ob,objLen,"offset");ch.offset=s.empty()?0.0f:(float)atof(s.c_str());}
        ch.enabled=getBool(ob,objLen,"enabled");

        const char *subKey=nullptr;
        if(ch.proto==MODBUS_RTU)subKey="modbus";
        else if(ch.proto==ASCII_STREAM||ch.proto==ASCII_POLL)subKey="ascii";
        else if(ch.proto==RAW_HEX_POLL)subKey="raw";
        else if(ch.proto==BINARY_FRAME)subKey="binary";

        if(subKey){
            std::string kk=std::string("\"")+subKey+"\"";
            const char *sf=(const char*)memmem(ob,objLen,kk.c_str(),kk.size());
            if(sf){
                const char *so=(const char*)memchr(sf,'{',ob+objLen-sf);
                if(so){
                    int d2=1;const char *se=so+1;
                    while(se<ob+objLen&&d2>0){if(*se=='{')d2++;else if(*se=='}')d2--;se++;}
                    size_t sl=se-so;
                    switch(ch.proto){
                        case MODBUS_RTU:
                            ch.modbus.slave_id=(uint8_t)getNum(so,sl,"slave_id");
                            ch.modbus.func_code=(uint8_t)getNum(so,sl,"func_code");if(!ch.modbus.func_code)ch.modbus.func_code=3;
                            ch.modbus.start_reg=(uint16_t)getNum(so,sl,"start_reg");
                            ch.modbus.num_regs=(uint16_t)getNum(so,sl,"num_regs");if(!ch.modbus.num_regs)ch.modbus.num_regs=1;
                            ch.modbus.settle_ms=(uint16_t)getNum(so,sl,"settle_ms"); break;
                        case ASCII_STREAM:case ASCII_POLL:{
                            auto s=getStr(so,sl,"cmd");strncpy(ch.ascii.cmd,s.c_str(),sizeof(ch.ascii.cmd)-1);
                            ch.ascii.settle_ms=(uint16_t)getNum(so,sl,"settle_ms");
                            ch.ascii.field_idx=(uint8_t)getNum(so,sl,"field_idx");
                            ch.ascii.is_stream=(ch.proto==ASCII_STREAM);ch.ascii.terminator='\n'; break;}
                        case RAW_HEX_POLL:{
                            auto s=getStr(so,sl,"cmd_hex");strncpy(ch.raw.cmd_hex,s.c_str(),sizeof(ch.raw.cmd_hex)-1);
                            ch.raw.settle_ms=(uint16_t)getNum(so,sl,"settle_ms");
                            ch.raw.resp_offset=(uint8_t)getNum(so,sl,"resp_offset");
                            ch.raw.resp_len=(uint8_t)getNum(so,sl,"resp_len");if(!ch.raw.resp_len)ch.raw.resp_len=2;
                            ch.raw.byte_order=(uint8_t)getNum(so,sl,"byte_order"); break;}
                        case BINARY_FRAME:
                            ch.binary.start_byte=(uint8_t)getNum(so,sl,"start_byte");
                            ch.binary.frame_len=(uint8_t)getNum(so,sl,"frame_len");
                            ch.binary.field_offset=(uint8_t)getNum(so,sl,"field_offset");
                            ch.binary.field_len=(uint8_t)getNum(so,sl,"field_len");if(!ch.binary.field_len)ch.binary.field_len=2;
                            ch.binary.byte_order=(uint8_t)getNum(so,sl,"byte_order");
                            ch.binary.is_stream=getBool(so,sl,"is_stream"); break;
                    }
                }
            }
        }
        newChs.push_back(ch);
        p=oe;
    }
    channels=newChs;
    readings.assign(channels.size(),Reading{});
    saveConfig();
    for(const auto &ch:channels){if(ch.enabled){initUart(ch.baud,ch.parity,ch.stop_bits);break;}}
    setIntervalFromNow(500);
    return true;
}
