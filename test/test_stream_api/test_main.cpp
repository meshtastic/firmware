// StreamAPI framing and phone handshake.
//
// Why: a framing or handshake regression breaks every serial/TCP client.
// Regression guarded: a handshake packet fit, or a delivered packet rewritten after send.

#include "MeshTypes.h"
#include "SerialConsole.h"
#include "TestUtil.h"
#include "UptimeClock.h"
#include "configuration.h"
#include "gps/RTC.h"
#include "mesh-pb-constants.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "mesh/StreamAPI.h"
#include "mesh/StreamFrameWriter.h"
#include "mesh/api/ServerAPI.cpp"
#include "platform/portduino/PortduinoGlue.h"
#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <deque>
#include <fstream>
#include <limits>
#include <unity.h>
#include <vector>

/// Output-only stream whose write quotas deterministically simulate backpressure.
class ScriptedStream : public Stream
{
  public:
    /// Report that no input bytes are queued.
    int available() override { return 0; }
    /// Return end-of-input for the output-only stream.
    int read() override { return -1; }
    /// Return end-of-input without consuming data.
    int peek() override { return -1; }
    /// Report the configured output capacity.
    int availableForWrite() override { return availableCapacity; }

    /// Route single-byte writes through the quota-aware buffer writer.
    size_t write(uint8_t value) override { return write(&value, 1); }

    /// Accept at most the next scripted quota and capture accepted bytes.
    size_t write(const uint8_t *buffer, size_t size) override
    {
        requestedLengths.push_back(size);
        size_t quota = size;
        if (!writeQuotas.empty()) {
            quota = writeQuotas.front();
            writeQuotas.pop_front();
        }
        size_t accepted = std::min(quota, size);
        output.insert(output.end(), buffer, buffer + accepted);
        return accepted;
    }

    /// Record flush calls without changing captured output.
    void flush() override { flushCount++; }

    /// Set the maximum bytes accepted by the next write call.
    void queueWrite(size_t quota) { writeQuotas.push_back(quota); }

    int availableCapacity = std::numeric_limits<int>::max();
    unsigned flushCount = 0;
    std::deque<size_t> writeQuotas;
    std::vector<size_t> requestedLengths;
    std::vector<uint8_t> output;
};

/// Print sink that records bytes emitted by the real SerialConsole.
class RecordingPrint : public Print
{
  public:
    /// Capture one output byte.
    size_t write(uint8_t value) override
    {
        output.push_back(value);
        return 1;
    }

    std::vector<uint8_t> output;
};

/// Installs a MeshService for a test and restores the previous global service.
class ScopedMeshService
{
  public:
    /// Install the scoped service.
    ScopedMeshService() : previous(service) { service = &instance; }
    /// Restore the prior service after StreamAPI fixtures are destroyed.
    ~ScopedMeshService() { service = previous; }

  private:
    MeshService instance;
    MeshService *previous;
};

/// Exposes generic StreamAPI hooks and records frame-write behavior.
class StreamAPITestShim : public StreamAPI
{
  public:
    /// Construct the shim over a scripted stream.
    explicit StreamAPITestShim(Stream *stream) : StreamAPI(stream) {}

    /// Keep connection-timeout handling inactive during tests.
    bool checkIsConnected() override { return true; }

    /// Invoke the generic transport implementation rather than this shim's capture hook.
    bool writeBaseFrame(uint8_t *buf, size_t len, bool bestEffort = false) { return StreamAPI::writeFrame(buf, len, bestEffort); }

    bool finishReady = true;
    bool allowWrite = true;
    unsigned finishCalls = 0;
    unsigned frameWriteCalls = 0;
    unsigned failureCalls = 0;
    size_t failedFrameLen = 0;
    size_t failedWrittenLen = 0;
    std::vector<uint8_t> capturedPayload;

  protected:
    /// Record the pending-frame gate and return its configured state.
    bool finishPendingFrame() override
    {
        finishCalls++;
        return finishReady;
    }

    /// Apply the configured generic write-readiness result.
    bool canWriteFrame(size_t) override { return allowWrite; }

    /// Capture generic short-write failure metadata.
    void onFrameWriteFailed(size_t frameLen, size_t writtenLen) override
    {
        failureCalls++;
        failedFrameLen = frameLen;
        failedWrittenLen = writtenLen;
    }

    /// Capture one encoded PhoneAPI payload without writing it.
    bool writeFrame(uint8_t *buf, size_t len, bool bestEffort) override
    {
        (void)bestEffort;
        frameWriteCalls++;
        capturedPayload.assign(buf + 4, buf + 4 + len);
        return false;
    }
};

/// TCP client stand-in for ServerAPI. ServerAPI copies the client it is handed, so the scripted
/// stream and the link state sit behind pointers that every copy shares.
class MockTcpClient : public Stream
{
  public:
    /// Bind the mock to shared scripted output and link state.
    MockTcpClient(ScriptedStream *backing, bool *linkUp) : backing(backing), linkUp(linkUp) {}

    /// Forward input queries to the scripted stream.
    int available() override { return backing->available(); }
    /// Forward reads to the scripted stream.
    int read() override { return backing->read(); }
    /// Forward peeks to the scripted stream.
    int peek() override { return backing->peek(); }
    /// Forward the scripted output capacity.
    int availableForWrite() override { return backing->availableForWrite(); }
    /// Forward single-byte writes to the scripted stream.
    size_t write(uint8_t value) override { return backing->write(value); }
    /// Forward buffer writes so the scripted quota applies.
    size_t write(const uint8_t *buffer, size_t size) override { return backing->write(buffer, size); }
    /// Forward flushes to the scripted stream.
    void flush() override { backing->flush(); }

    /// Report the shared link state ServerAPI gates writes on.
    bool connected() const { return *linkUp; }
    /// Drop the shared link, as a real client.stop() would.
    void stop() { *linkUp = false; }

  private:
    ScriptedStream *backing;
    bool *linkUp;
};

/// Exposes ServerAPI's transport hooks so backpressure can be driven directly.
class ServerAPIShim : public ServerAPI<MockTcpClient>
{
  public:
    /// Construct the shim over a mock TCP client.
    explicit ServerAPIShim(MockTcpClient &tcpClient) : ServerAPI<MockTcpClient>(tcpClient) {}

    using ServerAPI<MockTcpClient>::finishPendingFrame;
    using ServerAPI<MockTcpClient>::hasRetainedFrame;
    using ServerAPI<MockTcpClient>::writeFrame;
};

/// Minimal PhoneAPI transport for config-stream tests.
class PhoneAPITestShim : public PhoneAPI
{
  protected:
    bool checkIsConnected() override { return true; }
};

/// Exposes the hasPendingOutput() inputs used by idle-sleep gating.
class PendingOutputStreamAPI : public StreamAPI
{
  public:
    /// Construct the shim over a scripted stream.
    explicit PendingOutputStreamAPI(Stream *stream) : StreamAPI(stream) {}

    /// Keep connection-timeout handling inactive during tests.
    bool checkIsConnected() override { return true; }

    /// Set the transport-writability gate normally controlled by first client contact.
    void setCanWrite(bool value) { canWrite = value; }

    bool retainedFrame = false;

  protected:
    /// Report the scripted retained-frame state.
    bool hasRetainedFrame() override { return retainedFrame; }
};

/// Exposes framed-log hooks and records best-effort writes.
class LogHookStreamAPI : public StreamAPI
{
  public:
    /// Construct the log shim over a scripted stream.
    explicit LogHookStreamAPI(Stream *stream) : StreamAPI(stream) {}

    /// Keep connection-timeout handling inactive during tests.
    bool checkIsConnected() override { return true; }

    /// Encode a formatted log through StreamAPI's production log path.
    void emitTestLog(const char *format, ...)
    {
        va_list args;
        va_start(args, format);
        emitLogRecord(logLevel, "test", format, args);
        va_end(args);
    }

    meshtastic_LogRecord_Level logLevel = meshtastic_LogRecord_Level_INFO;
    bool allowLogEncoding = false;
    unsigned frameWriteCalls = 0;
    bool lastBestEffort = false;
    std::vector<uint8_t> lastPayload;

  protected:
    /// Apply the configured log-encoding gate.
    bool canEncodeLogRecord() override { return allowLogEncoding; }

    /// Record the encoded log and whether it was marked best-effort.
    bool writeFrame(uint8_t *buf, size_t len, bool bestEffort) override
    {
        frameWriteCalls++;
        lastBestEffort = bestEffort;
        lastPayload.assign(buf + 4, buf + 4 + len); // Payload follows the 4-byte frame header
        return true;
    }
};

/// Assert byte-for-byte equality between expected and captured stream output.
static void assertBytesEqual(const std::vector<uint8_t> &expected, const std::vector<uint8_t> &actual)
{
    TEST_ASSERT_EQUAL_UINT(expected.size(), actual.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected.data(), actual.data(), expected.size());
}

/// Verify retries append only the unwritten tail and reproduce the frame exactly once.
void test_frame_writer_continues_only_unwritten_tail()
{
    ScriptedStream stream;
    StreamFrameWriter writer;
    std::vector<uint8_t> frame = {0x94, 0xc3, 0x00, 0x06, 1, 2, 3, 4, 5, 6};
    stream.queueWrite(3);
    stream.queueWrite(2);
    stream.queueWrite(frame.size());

    TEST_ASSERT_FALSE(writer.writeFrame(stream, frame.data(), frame.size(), false));
    TEST_ASSERT_FALSE(writer.isIdle());
    TEST_ASSERT_FALSE(writer.finishPendingFrame(stream));
    TEST_ASSERT_FALSE(writer.isIdle());
    TEST_ASSERT_TRUE(writer.finishPendingFrame(stream));
    TEST_ASSERT_TRUE(writer.isIdle());

    std::vector<size_t> expectedRequests = {10, 7, 5};
    TEST_ASSERT_EQUAL_UINT(expectedRequests.size(), stream.requestedLengths.size());
    TEST_ASSERT_EQUAL_UINT64_ARRAY(expectedRequests.data(), stream.requestedLengths.data(), expectedRequests.size());
    assertBytesEqual(frame, stream.output);
    TEST_ASSERT_EQUAL_UINT(0, stream.flushCount);
}

/// Verify a replacement session receives a complete old frame before its new frame.
void test_frame_writer_completes_retained_tail_before_new_session_frame()
{
    ScriptedStream stream;
    StreamFrameWriter writer;
    std::vector<uint8_t> oldFrame = {0x94, 0xc3, 0x00, 0x03, 0xa1, 0xa2, 0xa3};
    std::vector<uint8_t> newFrame = {0x94, 0xc3, 0x00, 0x02, 0xb1, 0xb2};
    stream.queueWrite(3);
    stream.queueWrite(oldFrame.size());
    stream.queueWrite(newFrame.size());

    TEST_ASSERT_FALSE(writer.writeFrame(stream, oldFrame.data(), oldFrame.size(), false));
    TEST_ASSERT_FALSE(writer.isIdle());

    // A replacement client starts without discarding the accepted old prefix.
    TEST_ASSERT_TRUE(writer.writeFrame(stream, newFrame.data(), newFrame.size(), false));
    TEST_ASSERT_TRUE(writer.isIdle());

    std::vector<uint8_t> expected = oldFrame;
    expected.insert(expected.end(), newFrame.begin(), newFrame.end());
    assertBytesEqual(expected, stream.output);
}

/// Verify a required main frame remains ordered behind a partial log frame.
void test_frame_writer_defers_main_behind_partial_log()
{
    ScriptedStream stream;
    StreamFrameWriter writer;
    std::vector<uint8_t> logFrame = {0x94, 0xc3, 0x00, 0x02, 0xa1, 0xa2};
    std::vector<uint8_t> mainFrame = {0x94, 0xc3, 0x00, 0x03, 0xb1, 0xb2, 0xb3};
    stream.queueWrite(2);
    stream.queueWrite(0);
    stream.queueWrite(logFrame.size());
    stream.queueWrite(mainFrame.size());

    TEST_ASSERT_FALSE(writer.writeFrame(stream, logFrame.data(), logFrame.size(), true));
    TEST_ASSERT_FALSE(writer.isIdle());
    TEST_ASSERT_FALSE(writer.writeFrame(stream, mainFrame.data(), mainFrame.size(), false));
    TEST_ASSERT_FALSE(writer.isIdle());
    TEST_ASSERT_FALSE(writer.finishPendingFrame(stream));
    TEST_ASSERT_FALSE(writer.isIdle());
    TEST_ASSERT_TRUE(writer.finishPendingFrame(stream));
    TEST_ASSERT_TRUE(writer.isIdle());

    std::vector<uint8_t> expected = logFrame;
    expected.insert(expected.end(), mainFrame.begin(), mainFrame.end());
    assertBytesEqual(expected, stream.output);
    TEST_ASSERT_EQUAL_UINT(4, stream.requestedLengths.size());
    TEST_ASSERT_EQUAL_UINT(0, stream.flushCount);
}

/// Verify best-effort output starts only when the complete frame fits.
void test_frame_writer_rejects_best_effort_without_full_capacity()
{
    ScriptedStream stream;
    StreamFrameWriter writer;
    std::vector<uint8_t> frame = {0x94, 0xc3, 0x00, 0x02, 1, 2};
    stream.availableCapacity = frame.size() - 1;

    TEST_ASSERT_FALSE(writer.writeFrame(stream, frame.data(), frame.size(), true));
    TEST_ASSERT_TRUE(writer.isIdle());
    TEST_ASSERT_EQUAL_UINT(0, stream.requestedLengths.size());

    stream.availableCapacity = frame.size();
    TEST_ASSERT_TRUE(writer.writeFrame(stream, frame.data(), frame.size(), true));
    TEST_ASSERT_TRUE(writer.isIdle());
    TEST_ASSERT_EQUAL_UINT(1, stream.requestedLengths.size());
    assertBytesEqual(frame, stream.output);
}

/// Verify each zero-progress continuation makes one bounded write attempt.
void test_frame_writer_zero_progress_is_one_bounded_attempt()
{
    ScriptedStream stream;
    StreamFrameWriter writer;
    std::vector<uint8_t> frame = {0x94, 0xc3, 0x00, 0x02, 1, 2};
    stream.queueWrite(1);
    stream.queueWrite(0);
    stream.queueWrite(0);
    stream.queueWrite(frame.size());

    TEST_ASSERT_FALSE(writer.writeFrame(stream, frame.data(), frame.size(), false));
    TEST_ASSERT_EQUAL_UINT(1, stream.requestedLengths.size());
    TEST_ASSERT_FALSE(writer.finishPendingFrame(stream));
    TEST_ASSERT_EQUAL_UINT(2, stream.requestedLengths.size());
    TEST_ASSERT_FALSE(writer.finishPendingFrame(stream));
    TEST_ASSERT_EQUAL_UINT(3, stream.requestedLengths.size());
    TEST_ASSERT_TRUE(writer.finishPendingFrame(stream));
    TEST_ASSERT_EQUAL_UINT(4, stream.requestedLengths.size());
    assertBytesEqual(frame, stream.output);
}

/// Verify generic StreamAPI framing and successful-write flush behavior.
void test_stream_api_full_write_frames_and_flushes()
{
    ScopedMeshService scopedService;
    ScriptedStream stream;
    StreamAPITestShim api(&stream);
    uint8_t frame[7] = {0, 0, 0, 0, 0x11, 0x22, 0x33};

    TEST_ASSERT_TRUE(api.writeBaseFrame(frame, 3));

    std::vector<uint8_t> expected = {0x94, 0xc3, 0x00, 0x03, 0x11, 0x22, 0x33};
    assertBytesEqual(expected, stream.output);
    TEST_ASSERT_EQUAL_UINT(1, stream.requestedLengths.size());
    TEST_ASSERT_EQUAL_UINT(1, stream.flushCount);
    TEST_ASSERT_EQUAL_UINT(0, api.failureCalls);
}

/// Verify generic transports report short writes without flushing or retrying.
void test_stream_api_short_write_reports_failure_without_flush()
{
    ScopedMeshService scopedService;
    ScriptedStream stream;
    StreamAPITestShim api(&stream);
    uint8_t frame[7] = {0, 0, 0, 0, 0x11, 0x22, 0x33};
    stream.queueWrite(5);

    TEST_ASSERT_FALSE(api.writeBaseFrame(frame, 3));

    TEST_ASSERT_EQUAL_UINT(1, stream.requestedLengths.size());
    TEST_ASSERT_EQUAL_UINT(0, stream.flushCount);
    TEST_ASSERT_EQUAL_UINT(1, api.failureCalls);
    TEST_ASSERT_EQUAL_UINT(7, api.failedFrameLen);
    TEST_ASSERT_EQUAL_UINT(5, api.failedWrittenLen);
}

/// Verify retained output blocks PhoneAPI from dequeuing the next payload.
void test_stream_api_finishes_pending_before_advancing_phone_api()
{
    ScopedMeshService scopedService;
    ScriptedStream stream;
    StreamAPITestShim api(&stream);
    api.sendConfigComplete();
    api.sendNotification(meshtastic_LogRecord_Level_WARNING, 42, "still queued",
                         meshtastic_ClientNotification_NotificationType_UNSET);
    api.finishReady = false;

    api.runOncePart(nullptr, 0);
    TEST_ASSERT_EQUAL_UINT(1, api.finishCalls);
    TEST_ASSERT_EQUAL_UINT(0, api.frameWriteCalls);

    api.finishReady = true;
    api.runOncePart(nullptr, 0);
    TEST_ASSERT_EQUAL_UINT(2, api.finishCalls);
    TEST_ASSERT_EQUAL_UINT(1, api.frameWriteCalls);

    meshtastic_FromRadio decoded = meshtastic_FromRadio_init_zero;
    TEST_ASSERT_TRUE(
        pb_decode_from_bytes(api.capturedPayload.data(), api.capturedPayload.size(), &meshtastic_FromRadio_msg, &decoded));
    TEST_ASSERT_EQUAL_UINT(meshtastic_FromRadio_clientNotification_tag, decoded.which_payload_variant);
    TEST_ASSERT_EQUAL_UINT32(42, decoded.clientNotification.reply_id);
}

/// Verify framed logs honor the encoding gate and use best-effort writes.
void test_stream_api_gates_logs_and_marks_them_best_effort()
{
    ScopedMeshService scopedService;
    ScriptedStream stream;
    LogHookStreamAPI api(&stream);

    api.emitTestLog("blocked %u", 1U);
    TEST_ASSERT_EQUAL_UINT(0, api.frameWriteCalls);

    api.allowLogEncoding = true;
    api.emitTestLog("allowed %u", 2U);
    TEST_ASSERT_EQUAL_UINT(1, api.frameWriteCalls);
    TEST_ASSERT_TRUE(api.lastBestEffort);
}

/// StreamAPI::emitLogRecord() must encode a log line that holds invalid UTF-8.
///
/// Why: nanopb refuses to encode an invalid string (PB_VALIDATE_UTF8), and pb_encode_to_bytes() logs that failure. On
/// FreeRTOS the caller already holds the non-recursive log mutex, so every task hung at its next log line (issue #12538).
/// Regression guarded: dropping the sanitizeUtf8() call loses the record. The native build has no such mutex, so this
/// does not cover the recursion guard in RedirectablePrint::log(). The bytes are a Waypoint's id field from a
/// ThinkNode M1 that hung.
void test_stream_api_encodes_log_with_invalid_utf8()
{
    ScopedMeshService scopedService;
    ScriptedStream stream;
    LogHookStreamAPI api(&stream);
    api.allowLogEncoding = true;

    api.emitTestLog("msg=%s end", "\x08\xb9\xdb\xe9\xe9\x09");
    TEST_ASSERT_EQUAL_UINT(1, api.frameWriteCalls);
    TEST_ASSERT_GREATER_THAN_UINT(0, api.lastPayload.size());
    static meshtastic_FromRadio decoded; // Too large for the stack
    decoded = meshtastic_FromRadio_init_zero;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(api.lastPayload.data(), api.lastPayload.size(), &meshtastic_FromRadio_msg, &decoded));
    TEST_ASSERT_EQUAL_STRING("msg=\x08????\x09 end", decoded.log_record.message);

    // Valid multi-byte text is left alone
    api.emitTestLog("caf\xc3\xa9");
    decoded = meshtastic_FromRadio_init_zero;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(api.lastPayload.data(), api.lastPayload.size(), &meshtastic_FromRadio_msg, &decoded));
    TEST_ASSERT_EQUAL_STRING("caf\xc3\xa9", decoded.log_record.message);
}

/// StreamAPI::emitLogRecord() must leave the rest of the record alone when a message is longer than its buffer.
///
/// Why: vsnprintf() returns the length the whole message would have had. Used as an index to strip the ending newline, it
/// lands past the message, on the fields behind it. DEBUG is stored as 10, the same byte as a newline.
/// Regression guarded: without the length check, a DEBUG line of exactly this length arrives with its level cleared.
/// The second half holds the check's other side: the longest line that fits still loses its newline.
void test_stream_api_long_log_keeps_its_level()
{
    ScopedMeshService scopedService;
    ScriptedStream stream;
    LogHookStreamAPI api(&stream);
    api.allowLogEncoding = true;
    api.logLevel = meshtastic_LogRecord_Level_DEBUG;
    static meshtastic_FromRadio decoded; // Too large for the stack
    const size_t messageSize = sizeof(decoded.log_record.message);

    // The last character of the uncut message would fall on the first byte of the level, which holds DEBUG's 10 on
    // a little-endian machine, as every target is
    const std::string longText(offsetof(meshtastic_LogRecord, level) + 1, 'x');
    api.emitTestLog("%s", longText.c_str());
    decoded = meshtastic_FromRadio_init_zero;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(api.lastPayload.data(), api.lastPayload.size(), &meshtastic_FromRadio_msg, &decoded));
    TEST_ASSERT_EQUAL_INT(meshtastic_LogRecord_Level_DEBUG, decoded.log_record.level);
    TEST_ASSERT_EQUAL_UINT(messageSize - 2, strlen(decoded.log_record.message));

    const std::string fits(messageSize - 3, 'y');
    api.emitTestLog("%s\n", fits.c_str());
    decoded = meshtastic_FromRadio_init_zero;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(api.lastPayload.data(), api.lastPayload.size(), &meshtastic_FromRadio_msg, &decoded));
    TEST_ASSERT_EQUAL_STRING(fits.c_str(), decoded.log_record.message);
}

/// Formats through RedirectablePrint::vprintf(), the console's route.
static std::string printedByConsole(const char *format, ...)
{
    RecordingPrint sink;
    RedirectablePrint printer(&sink);
    va_list args;
    va_start(args, format);
    printer.vprintf(nullptr, format, args); // no level, so no colour codes
    va_end(args);
    return std::string(sink.output.begin(), sink.output.end());
}

/// keepLogOnOneLine() (src/meshUtils.cpp), on the console and the serial API record.
///
/// Why: anyone on the mesh can send a text that holds a line break. Logged as it came, the rest of the text is a line of
/// its own and can be written to look like any log line.
/// Regression guarded: without the call on a route, that route prints the break. The format's own line breaks must stay,
/// so replacing every one is wrong too. The Bluetooth and syslog routes make the same call but are not covered here.
/// The Portduino trace file has a case of its own below.
void test_log_line_break_in_value_stays_on_one_line()
{
    const char *const text = "hi\r\nERROR | forged\n";
    TEST_ASSERT_EQUAL_STRING("msg=hi##ERROR | forged#\n", printedByConsole("msg=%s\n", text).c_str());
    TEST_ASSERT_EQUAL_STRING("first\nsecond x\n", printedByConsole("first\nsecond %s\n", "x").c_str());
    TEST_ASSERT_EQUAL_STRING("own end x\n\n", printedByConsole("own end %s\n\n", "x").c_str());
    // The console ends a line it cuts with a line break of its own, also when the format has none
    const std::string tooLong(600, 'x');
    TEST_ASSERT_EQUAL_STRING((std::string(510, 'x') + "\n").c_str(), printedByConsole("%s", tooLong.c_str()).c_str());

    ScopedMeshService scopedService;
    ScriptedStream stream;
    LogHookStreamAPI api(&stream);
    api.allowLogEncoding = true;
    static meshtastic_FromRadio decoded; // Too large for the stack
    api.emitTestLog("msg=%s\n", text);
    decoded = meshtastic_FromRadio_init_zero;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(api.lastPayload.data(), api.lastPayload.size(), &meshtastic_FromRadio_msg, &decoded));
    TEST_ASSERT_EQUAL_STRING("msg=hi##ERROR | forged#", decoded.log_record.message);

    // Cut right after a line break: the format's own was lost with the rest, so this one is the value's
    const std::string cut = std::string(sizeof(decoded.log_record.message) - 3, 'x') + "\n";
    api.emitTestLog("%s\n", (cut + "forged").c_str());
    decoded = meshtastic_FromRadio_init_zero;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(api.lastPayload.data(), api.lastPayload.size(), &meshtastic_FromRadio_msg, &decoded));
    TEST_ASSERT_EQUAL_STRING((cut.substr(0, cut.size() - 1) + "#").c_str(), decoded.log_record.message);
}

/// RedirectablePrint::log() writes TRACE lines to Portduino's trace file before any other route sees them.
///
/// Regression guarded: without its own keepLogOnOneLine() call, a line break in a value starts a new line in the file.
void test_log_line_break_in_value_stays_on_one_line_in_trace_file()
{
    char path[] = "/tmp/meshtastic_trace_XXXXXX";
    const int fd = mkstemp(path);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);
    const std::string oldName = portduino_config.traceFilename;
    portduino_config.traceFilename = path;
    traceFile.open(path);
    console->log(MESHTASTIC_LOG_LEVEL_TRACE, "msg=%s", "hi\nforged");
    traceFile.close();
    portduino_config.traceFilename = oldName;

    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    unlink(path);
    TEST_ASSERT_EQUAL_STRING("msg=hi#forged", line.c_str());
}

/// Verify the real SerialConsole emits no unframed bytes in protobuf mode.
void test_serial_console_suppresses_raw_output_in_protobuf_mode()
{
    RecordingPrint sink;
    const bool oldHasLora = config.has_lora;
    const bool oldHasSecurity = config.has_security;
    const bool oldSerialEnabled = config.security.serial_enabled;
    const bool oldDebugLogApiEnabled = config.security.debug_log_api_enabled;

    config.has_lora = true;
    config.has_security = true;
    config.security.serial_enabled = true;
    config.security.debug_log_api_enabled = false;
    console->setDestination(&sink);

    console->write('A');
    const bool rawBeforeProtobuf = sink.output.size() == 1 && sink.output[0] == 'A';
    sink.output.clear();

    const uint8_t emptyToRadio = 0;
    console->handleToRadio(&emptyToRadio, 0);
    console->write('B');
    console->write('\n');
    console->log(MESHTASTIC_LOG_LEVEL_ERROR, "must stay framed");
    const bool emptyAfterProtobuf = sink.output.empty();

    console->setDestination(&Serial);
    config.has_lora = oldHasLora;
    config.has_security = oldHasSecurity;
    config.security.serial_enabled = oldSerialEnabled;
    config.security.debug_log_api_enabled = oldDebugLogApiEnabled;

    TEST_ASSERT_TRUE(rawBeforeProtobuf);
    TEST_ASSERT_TRUE(emptyAfterProtobuf);
}

// Build a phone->radio ADMIN_APP packet carrying `admin`, with an arbitrary wire `from`.
static meshtastic_MeshPacket makeAdminPacket(NodeNum from, const meshtastic_AdminMessage &admin)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = from;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_ADMIN_APP;
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_AdminMessage_msg, &admin);
    return p;
}

// The lockdown admin gate must decide on the connection's authorization, not the wire `from`. A
// client that sets from != 0 previously skipped the gate, so an unauthorized connection could run
// admin. classifyLocalAdminPacket ignores `from`, so the same spoofed packet is still dropped.
static void test_lockdown_admin_gate_ignores_wire_from(void)
{
    meshtastic_AdminMessage setter = meshtastic_AdminMessage_init_zero;
    setter.which_payload_variant = meshtastic_AdminMessage_set_owner_tag;
    meshtastic_MeshPacket spoofed = makeAdminPacket(0x12345678, setter); // from != 0, the bypass

    meshtastic_AdminMessage out;
    TEST_ASSERT_EQUAL_MESSAGE((int)PhoneAPI::LocalAdminGate::DropUnauthorized,
                              (int)PhoneAPI::classifyLocalAdminPacket(spoofed, /*adminAuthorized=*/false, out),
                              "unauthorized admin with from != 0 must still be dropped");
    // Control: an authorized connection's identical packet passes through.
    TEST_ASSERT_EQUAL_MESSAGE((int)PhoneAPI::LocalAdminGate::AuthorizedPassThrough,
                              (int)PhoneAPI::classifyLocalAdminPacket(spoofed, /*adminAuthorized=*/true, out),
                              "authorized admin must not be dropped");

    // lockdown_auth is the authentication itself, so it is delivered inline regardless of from/auth.
    meshtastic_AdminMessage la = meshtastic_AdminMessage_init_zero;
    la.which_payload_variant = meshtastic_AdminMessage_lockdown_auth_tag;
    meshtastic_MeshPacket authPkt = makeAdminPacket(0x99, la);
    TEST_ASSERT_EQUAL((int)PhoneAPI::LocalAdminGate::LockdownAuth,
                      (int)PhoneAPI::classifyLocalAdminPacket(authPkt, /*adminAuthorized=*/false, out));

    // A non-admin packet is outside the gate entirely.
    meshtastic_MeshPacket text = meshtastic_MeshPacket_init_zero;
    text.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    text.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    TEST_ASSERT_EQUAL((int)PhoneAPI::LocalAdminGate::NotAdmin,
                      (int)PhoneAPI::classifyLocalAdminPacket(text, /*adminAuthorized=*/false, out));
}

// An ADMIN_APP packet whose payload is not a decodable AdminMessage must fall through to the
// normal reject path (NotAdmin), never be acted on as an admin command. The authorized control
// proves the decode-failure check runs before the auth branch, so it can't pass for the wrong reason.
static void test_lockdown_admin_gate_rejects_undecodable_admin(void)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_ADMIN_APP;
    // Length-delimited field (tag 0x0A) claiming 16 bytes with none following: pb_decode fails.
    p.decoded.payload.bytes[0] = 0x0A;
    p.decoded.payload.bytes[1] = 0x10;
    p.decoded.payload.size = 2;

    meshtastic_AdminMessage out;
    TEST_ASSERT_EQUAL_MESSAGE((int)PhoneAPI::LocalAdminGate::NotAdmin,
                              (int)PhoneAPI::classifyLocalAdminPacket(p, /*adminAuthorized=*/false, out),
                              "undecodable ADMIN_APP payload must fall through to the reject path");
    TEST_ASSERT_EQUAL_MESSAGE((int)PhoneAPI::LocalAdminGate::NotAdmin,
                              (int)PhoneAPI::classifyLocalAdminPacket(p, /*adminAuthorized=*/true, out),
                              "undecodable ADMIN_APP payload must not pass through even when authorized");
}

static void test_want_config_includes_status_message_module_config(void)
{
    ScopedMeshService scopedService;
    NodeDB testNodeDB;
    NodeDB *const savedNodeDB = nodeDB;
    nodeDB = &testNodeDB;
    const auto savedModuleConfig = moduleConfig;
    moduleConfig.has_statusmessage = true;
    strncpy(moduleConfig.statusmessage.node_status, "Ready", sizeof(moduleConfig.statusmessage.node_status) - 1);
    moduleConfig.statusmessage.node_status[sizeof(moduleConfig.statusmessage.node_status) - 1] = '\0';

    meshtastic_ToRadio request = meshtastic_ToRadio_init_zero;
    request.which_payload_variant = meshtastic_ToRadio_want_config_id_tag;
    request.want_config_id = SPECIAL_NONCE_ONLY_CONFIG;
    uint8_t requestBytes[meshtastic_ToRadio_size];
    const size_t requestSize = pb_encode_to_bytes(requestBytes, sizeof(requestBytes), &meshtastic_ToRadio_msg, &request);

    PhoneAPITestShim api;
    api.handleToRadio(requestBytes, requestSize);

    bool foundStatusMessageConfig = false;
    for (unsigned i = 0; i < 64 && !foundStatusMessageConfig; ++i) {
        uint8_t responseBytes[meshtastic_FromRadio_size];
        const size_t responseSize = api.getFromRadio(responseBytes);
        meshtastic_FromRadio response = meshtastic_FromRadio_init_zero;
        TEST_ASSERT_TRUE(pb_decode_from_bytes(responseBytes, responseSize, &meshtastic_FromRadio_msg, &response));
        if (response.which_payload_variant == meshtastic_FromRadio_moduleConfig_tag &&
            response.moduleConfig.which_payload_variant == meshtastic_ModuleConfig_statusmessage_tag) {
            foundStatusMessageConfig = true;
            TEST_ASSERT_EQUAL_STRING("Ready", response.moduleConfig.payload_variant.statusmessage.node_status);
        }
    }

    api.close();
    moduleConfig = savedModuleConfig;
    nodeDB = savedNodeDB;
    TEST_ASSERT_TRUE(foundStatusMessageConfig);
}

/// Queue a packet as Router::dispatchReceived would have, before any time source existed.
static void queuePendingTimePlaceholderPacket(NodeNum from, uint32_t placeholderUptimeSecs)
{
    meshtastic_MeshPacket pending = meshtastic_MeshPacket_init_zero;
    pending.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    pending.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    pending.from = from;
    pending.to = NODENUM_BROADCAST;
    pending.rx_time = placeholderUptimeSecs; // computeRxTimeStamp() stamps Time::getUptimeSecs()
    pending.has_rx_time = false;
    service->sendToPhone(packetPool.allocCopy(pending));
}

static void startHandshake(PhoneAPI &api)
{
    meshtastic_ToRadio request = meshtastic_ToRadio_init_zero;
    request.which_payload_variant = meshtastic_ToRadio_want_config_id_tag;
    request.want_config_id = SPECIAL_NONCE_ONLY_CONFIG;
    uint8_t requestBytes[meshtastic_ToRadio_size];
    const size_t requestSize = pb_encode_to_bytes(requestBytes, sizeof(requestBytes), &meshtastic_ToRadio_msg, &request);
    api.handleToRadio(requestBytes, requestSize);
}

/// Drain the config stream looking for the first packet from `from`; false if never delivered.
static bool drainHandshakeForPacketFrom(PhoneAPITestShim &api, NodeNum from, meshtastic_MeshPacket &outPacket)
{
    for (unsigned i = 0; i < 256; ++i) {
        uint8_t responseBytes[meshtastic_FromRadio_size];
        const size_t responseSize = api.getFromRadio(responseBytes);
        if (responseSize == 0)
            return false;
        meshtastic_FromRadio response = meshtastic_FromRadio_init_zero;
        TEST_ASSERT_TRUE(pb_decode_from_bytes(responseBytes, responseSize, &meshtastic_FromRadio_msg, &response));
        if (response.which_payload_variant == meshtastic_FromRadio_packet_tag && response.packet.from == from) {
            outPacket = response.packet;
            return true;
        }
    }
    return false;
}

// Scratch NodeDB for the config-dump stream; restored by tearDown() rather than RAII
// because a failed TEST_ASSERT longjmps out of the test without running destructors.
static NodeDB *scratchNodeDB = nullptr;
static NodeDB *savedNodeDB = nullptr;

/// Install a scratch NodeDB; tearDown() restores the previous one after any test outcome.
static void installScratchNodeDB()
{
    savedNodeDB = nodeDB;
    scratchNodeDB = new NodeDB();
    nodeDB = scratchNodeDB;
}

// SerialConsole::runOnce gates its INT32_MAX idle sleep on hasPendingOutput(): pending while
// output is queued or retained (#11164 bounded drain), clear when drained or pre-contact.
static void test_stream_api_pending_output_tracks_queue_and_retained_frame(void)
{
    ScopedMeshService scopedService;
    installScratchNodeDB();
    ScriptedStream stream;
    PendingOutputStreamAPI api(&stream);

    // Nothing queued and no client yet: an idle console must be allowed to sleep.
    TEST_ASSERT_FALSE(api.hasPendingOutput());

    // A client that has not yet spoken (canWrite false) must not force polling,
    // even with a full config dump queued behind the gate.
    startHandshake(api);
    api.setCanWrite(false);
    TEST_ASSERT_FALSE(api.hasPendingOutput());

    // Once writable, the queued dump is pending output until fully drained.
    api.setCanWrite(true);
    TEST_ASSERT_TRUE(api.hasPendingOutput());
    unsigned drained = 0;
    for (unsigned i = 0; i < 512 && api.hasPendingOutput(); ++i) {
        uint8_t responseBytes[meshtastic_FromRadio_size];
        if (api.getFromRadio(responseBytes) != 0)
            drained++;
    }
    TEST_ASSERT_GREATER_THAN_UINT(0, drained);
    TEST_ASSERT_FALSE_MESSAGE(api.hasPendingOutput(), "pending output must clear once the dump is drained");

    // A transport-retained partial frame alone keeps the drain alive.
    api.retainedFrame = true;
    TEST_ASSERT_TRUE(api.hasPendingOutput());
    api.retainedFrame = false;
    TEST_ASSERT_FALSE(api.hasPendingOutput());

    api.close();
}

/// Swaps in a scratch NodeDB and the injected clock, restoring both plus the RTC on destruction.
/// Unity's TEST_ASSERT longjmps out on failure, so cleanup must not live at the end of the test.
class ScopedTimeFixture
{
  public:
    ScopedTimeFixture(uint32_t startMillis) : previous(nodeDB)
    {
        resetRTCStateForTests();
        Time::resetMonotonicForTests(); // uptime-seconds placeholders assume no carried wrap
        nodeDB = &instance;
        Time::setTestMillis(startMillis);
    }
    ~ScopedTimeFixture()
    {
        nodeDB = previous;
        Time::useRealClock();
        resetRTCStateForTests();
    }

  private:
    NodeDB instance;
    NodeDB *previous;
};

// Time given at the start of the handshake, before the queued packet is drained: reconciliation
// (fired by the RTC quality crossing hook in RTC.cpp) rewrites the placeholder in place.
static void test_time_given_at_handshake_start_reconciles_queued_packet(void)
{
    ScopedMeshService scopedService;
    ScopedTimeFixture timeFixture(5000);

    const NodeNum sender = 0x12345678;
    queuePendingTimePlaceholderPacket(sender, 2); // "received" at uptime 2s, 3s before the fixture's 5000ms now

    PhoneAPITestShim api;
    startHandshake(api);

    struct timeval networkTime;
    networkTime.tv_sec = time(NULL) + SEC_PER_DAY;
    networkTime.tv_usec = 0;
    TEST_ASSERT_EQUAL_INT(RTCSetResultSuccess, perhapsSetRTC(RTCQualityFromNet, &networkTime));

    meshtastic_MeshPacket delivered;
    TEST_ASSERT_TRUE_MESSAGE(drainHandshakeForPacketFrom(api, sender, delivered),
                             "queued packet was not delivered during the handshake");
    TEST_ASSERT_TRUE(delivered.has_rx_time);
    TEST_ASSERT_UINT32_WITHIN(2, (uint32_t)networkTime.tv_sec - 3, delivered.rx_time);

    api.close();
}

// Time given at the end - after the queued packet already left via the handshake: the delivered
// copy keeps its unresolved placeholder, since reconciliation can only rewrite what's still queued.
static void test_time_given_at_handshake_end_does_not_rewrite_already_sent_packet(void)
{
    ScopedMeshService scopedService;
    ScopedTimeFixture timeFixture(5000);

    const NodeNum sender = 0x12345678;
    queuePendingTimePlaceholderPacket(sender, 2);

    PhoneAPITestShim api;
    startHandshake(api);

    // rx_time is proto3 optional, so has_rx_time false omits it from the wire entirely: the
    // decoded copy reads back 0 and the placeholder itself never left the device.
    meshtastic_MeshPacket delivered;
    TEST_ASSERT_TRUE_MESSAGE(drainHandshakeForPacketFrom(api, sender, delivered),
                             "queued packet was not delivered during the handshake");
    TEST_ASSERT_FALSE(delivered.has_rx_time);
    TEST_ASSERT_EQUAL_UINT32(0u, delivered.rx_time);

    // Time-giving transaction happens only now, at the end of the handshake.
    struct timeval networkTime;
    networkTime.tv_sec = time(NULL) + SEC_PER_DAY;
    networkTime.tv_usec = 0;
    TEST_ASSERT_EQUAL_INT(RTCSetResultSuccess, perhapsSetRTC(RTCQualityFromNet, &networkTime));

    api.close();
}

// The NodeDB half of the same transition: a node heard while the clock was untrusted gets no
// last_heard at all (the arrival instant waits in the RAM sidecar as uptime seconds), and the
// clock-valid hook backfills it to the real epoch of the sighting - so the phone reads
// "last heard: unknown" only until time arrives, never a boot-relative value.
static void test_node_heard_before_time_gets_last_heard_backfilled(void)
{
    ScopedMeshService scopedService;
    ScopedTimeFixture timeFixture(5000);

    const NodeNum sender = 0x22334455;
    meshtastic_MeshPacket heard = meshtastic_MeshPacket_init_zero;
    heard.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    heard.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    heard.from = sender;
    heard.to = NODENUM_BROADCAST;
    heard.rx_time = 2; // uptime-seconds placeholder: "arrived at uptime 2s"
    heard.has_rx_time = false;
    nodeDB->updateFrom(heard);

    const meshtastic_NodeInfoLite *info = nodeDB->getMeshNode(sender);
    TEST_ASSERT_NOT_NULL(info);
    TEST_ASSERT_EQUAL_UINT32(0u, info->last_heard); // absent, never a boot-relative stamp

    struct timeval networkTime;
    networkTime.tv_sec = time(NULL) + SEC_PER_DAY;
    networkTime.tv_usec = 0;
    TEST_ASSERT_EQUAL_INT(RTCSetResultSuccess, perhapsSetRTC(RTCQualityFromNet, &networkTime));

    // Heard at uptime 2s, clock arrived at uptime 5s: the sighting dates to nowEpoch - 3.
    TEST_ASSERT_UINT32_WITHIN(2, (uint32_t)networkTime.tv_sec - 3, info->last_heard);
}

// Uptime zero is a valid arrival instant during the first second of boot. It must not be confused
// with an absent sidecar record when network time arrives.
static void test_node_heard_during_first_uptime_second_gets_last_heard_backfilled(void)
{
    ScopedMeshService scopedService;
    ScopedTimeFixture timeFixture(500);

    const NodeNum sender = 0x33445566;
    TEST_ASSERT_NOT_NULL(nodeDB->getOrCreateMeshNode(sender));
    meshtastic_MeshPacket heard = meshtastic_MeshPacket_init_zero;
    heard.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    heard.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    heard.from = sender;
    heard.to = NODENUM_BROADCAST;
    heard.rx_time = 0; // received during uptime second zero
    heard.has_rx_time = false;
    nodeDB->updateFrom(heard);

    const meshtastic_NodeInfoLite *info = nodeDB->getMeshNode(sender);
    TEST_ASSERT_NOT_NULL(info);
    TEST_ASSERT_EQUAL_UINT32(0u, info->last_heard);

    struct timeval networkTime;
    networkTime.tv_sec = time(NULL) + SEC_PER_DAY;
    networkTime.tv_usec = 0;
    TEST_ASSERT_EQUAL_INT(RTCSetResultSuccess, perhapsSetRTC(RTCQualityFromNet, &networkTime));

    TEST_ASSERT_UINT32_WITHIN(1, (uint32_t)networkTime.tv_sec, info->last_heard);
}

// A socket that momentarily cannot take a whole frame is ordinary TCP backpressure, not a dead
// peer. ServerAPI used to treat the resulting short write as fatal and tear the session down
// ("TCP client write short (0/107 bytes), closing API service"), which dropped every client a
// few seconds into a 200-node NodeDB dump (#11822). This pins the replacement contract: the
// unwritten tail is retained, the link stays up, and only that tail is re-offered next pass.
void test_server_api_short_write_retains_tail_and_keeps_link()
{
    ScopedMeshService scopedService;
    ScriptedStream stream;
    bool linkUp = true;
    MockTcpClient client(&stream, &linkUp);
    ServerAPIShim api(client);

    uint8_t frame[7] = {0, 0, 0, 0, 0x11, 0x22, 0x33};
    stream.queueWrite(4); // header fits, payload does not
    stream.queueWrite(3);

    TEST_ASSERT_FALSE(api.writeFrame(frame, 3, false));
    TEST_ASSERT_TRUE(api.hasRetainedFrame());
    TEST_ASSERT_TRUE(linkUp);

    TEST_ASSERT_TRUE(api.finishPendingFrame());
    TEST_ASSERT_FALSE(api.hasRetainedFrame());
    TEST_ASSERT_TRUE(linkUp);

    std::vector<uint8_t> expected = {0x94, 0xc3, 0x00, 0x03, 0x11, 0x22, 0x33};
    assertBytesEqual(expected, stream.output);
    std::vector<size_t> expectedRequests = {7, 3};
    TEST_ASSERT_EQUAL_UINT(expectedRequests.size(), stream.requestedLengths.size());
    TEST_ASSERT_EQUAL_UINT64_ARRAY(expectedRequests.data(), stream.requestedLengths.data(), expectedRequests.size());
}

/// Unity per-test setup; fixtures are local to each test.
void setUp(void) {}
/// Unity per-test teardown; restores state that a failed assert's longjmp would leak.
void tearDown(void)
{
    if (scratchNodeDB) {
        nodeDB = savedNodeDB;
        delete scratchNodeDB;
        scratchNodeDB = nullptr;
    }
}

/// Initialize the native environment and run the stream regression suite.
void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_frame_writer_continues_only_unwritten_tail);
    RUN_TEST(test_frame_writer_completes_retained_tail_before_new_session_frame);
    RUN_TEST(test_frame_writer_defers_main_behind_partial_log);
    RUN_TEST(test_frame_writer_rejects_best_effort_without_full_capacity);
    RUN_TEST(test_frame_writer_zero_progress_is_one_bounded_attempt);
    RUN_TEST(test_stream_api_full_write_frames_and_flushes);
    RUN_TEST(test_stream_api_short_write_reports_failure_without_flush);
    RUN_TEST(test_stream_api_finishes_pending_before_advancing_phone_api);
    RUN_TEST(test_stream_api_gates_logs_and_marks_them_best_effort);
    RUN_TEST(test_stream_api_encodes_log_with_invalid_utf8);
    RUN_TEST(test_stream_api_long_log_keeps_its_level);
    RUN_TEST(test_log_line_break_in_value_stays_on_one_line);
    RUN_TEST(test_log_line_break_in_value_stays_on_one_line_in_trace_file);
    RUN_TEST(test_server_api_short_write_retains_tail_and_keeps_link);
    RUN_TEST(test_lockdown_admin_gate_ignores_wire_from);
    RUN_TEST(test_lockdown_admin_gate_rejects_undecodable_admin);
    RUN_TEST(test_want_config_includes_status_message_module_config);
    RUN_TEST(test_stream_api_pending_output_tracks_queue_and_retained_frame);
    RUN_TEST(test_time_given_at_handshake_start_reconciles_queued_packet);
    RUN_TEST(test_time_given_at_handshake_end_does_not_rewrite_already_sent_packet);
    RUN_TEST(test_node_heard_before_time_gets_last_heard_backfilled);
    RUN_TEST(test_node_heard_during_first_uptime_second_gets_last_heard_backfilled);
    // usingProtobufs intentionally has no reset path, so this must run last.
    RUN_TEST(test_serial_console_suppresses_raw_output_in_protobuf_mode);
    exit(UNITY_END());
}

/// Unused Arduino loop required by the native Unity runner.
void loop() {}
