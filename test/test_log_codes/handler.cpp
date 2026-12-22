// The firmware's own log routes, as this build compiled them. This file sets no flags, so LOG_CODED is defined
// here exactly when it is for src/.
#include "RedirectablePrint.h"
#include "capture.h"
#include "configuration.h"
#include "mesh-pb-constants.h"
#include "mesh/MeshService.h"
#include "mesh/StreamAPI.h"
#include <stdarg.h>

namespace
{

struct Sink : public Print {
    std::string text;
    size_t write(uint8_t c) override
    {
        text += static_cast<char>(c);
        return 1;
    }
};

struct NoStream : public Stream {
    int available() override { return 0; }
    int read() override { return -1; }
    int peek() override { return -1; }
    size_t write(uint8_t) override { return 1; }
};

// Keeps the message of the LogRecord the serial API would send.
class RecordingApi : public StreamAPI
{
  public:
    explicit RecordingApi(Stream *stream) : StreamAPI(stream) {}
    bool checkIsConnected() override { return true; }
    void emit(const char *format, va_list args) { emitLogRecord(meshtastic_LogRecord_Level_INFO, "test", format, args); }
    std::string message;

  protected:
    bool writeFrame(uint8_t *buf, size_t len, bool) override
    {
        static meshtastic_FromRadio decoded; // too large for the stack
        decoded = meshtastic_FromRadio_init_zero;
        if (pb_decode_from_bytes(buf + 4, len, &meshtastic_FromRadio_msg, &decoded))
            message = decoded.log_record.message;
        return true;
    }
};

} // namespace

bool logRoutesAreCoded()
{
#ifdef LOG_CODED
    return true;
#else
    return false;
#endif
}

std::string versionSuffix()
{
    return logRoutesAreCoded() ? std::string(" ~v") + optstr(APP_VERSION) : std::string();
}

std::string printedByConsole(const char *format, ...)
{
    Sink sink;
    RedirectablePrint printer(&sink);
    va_list args;
    va_start(args, format);
    printer.vprintf(nullptr, format, args); // no level, so no colour codes
    va_end(args);
    return sink.text;
}

std::string sentAsRecord(const char *format, ...)
{
    MeshService instance;
    MeshService *previous = service;
    service = &instance;
    std::string message;
    {
        NoStream stream;
        RecordingApi api(&stream);
        va_list args;
        va_start(args, format);
        api.emit(format, args);
        va_end(args);
        message = api.message;
    }
    service = previous;
    return message;
}
