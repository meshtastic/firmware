// SerialModule configuration validation: serialConfigIsValid() in src/modules/SerialModule.cpp.
//
// Why: an invalid serial config can take over the console UART and make the node unreachable.
// Regression guarded: override_console_serial_port accepted with a mode that writes to the
// port (DEFAULT, SIMPLE, TEXTMSG, PROTO), or rejected with a mode that is allowed there.

#include "DebugConfiguration.h"
#include "TestUtil.h"
#include <unity.h>

// Required by Unity: PlatformIO's weak defaults do not link on MinGW (PE-COFF weak externals).
void setUp(void) {}

#ifdef ARCH_PORTDUINO
#include "configuration.h"

#include "MeshRadio.h"
#include "MeshTypes.h"
#include "mesh/RadioInterface.h"
#include "modules/SerialModule.h"

// The native build has no LoRa radio, so this stands in for one whose driver claims kRadioPin.
static constexpr uint32_t kRadioPin = 47;
// A failed assertion longjmps past a stack PinRadio's destructor; don't let the next test see it.
void tearDown(void)
{
    RadioInterface::active = nullptr;
}

class PinRadio : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }
    uint32_t getPacketTime(uint32_t, bool) override { return 0; }
    bool usesPin(uint32_t pin) const override { return pin == kRadioPin; }
};

// Test that empty configuration is valid.
void test_serialConfigEmptyIsValid(void)
{
    meshtastic_ModuleConfig_SerialConfig config = {};

    TEST_ASSERT_TRUE(serialConfigIsValid(config));
}

// Test that basic enabled configuration is valid.
void test_serialConfigEnabledIsValid(void)
{
    meshtastic_ModuleConfig_SerialConfig config = {.enabled = true};

    TEST_ASSERT_TRUE(serialConfigIsValid(config));
}

// Test that configuration with override_console_serial_port and NMEA mode is valid.
void test_serialConfigWithOverrideConsoleNmeaModeIsValid(void)
{
    meshtastic_ModuleConfig_SerialConfig config = {
        .enabled = true, .mode = meshtastic_ModuleConfig_SerialConfig_Serial_Mode_NMEA, .override_console_serial_port = true};

    TEST_ASSERT_TRUE(serialConfigIsValid(config));
}

// Test that configuration with override_console_serial_port and CalTopo mode is valid.
void test_serialConfigWithOverrideConsoleCalTopoModeIsValid(void)
{
    meshtastic_ModuleConfig_SerialConfig config = {
        .enabled = true, .mode = meshtastic_ModuleConfig_SerialConfig_Serial_Mode_CALTOPO, .override_console_serial_port = true};

    TEST_ASSERT_TRUE(serialConfigIsValid(config));
}

// Test that configuration with override_console_serial_port and MS Config mode is valid.
void test_serialConfigWithOverrideConsoleMsConfigModeIsValid(void)
{
    meshtastic_ModuleConfig_SerialConfig config = {.enabled = true,
                                                   .mode = meshtastic_ModuleConfig_SerialConfig_Serial_Mode_MS_CONFIG,
                                                   .override_console_serial_port = true};

    TEST_ASSERT_TRUE(serialConfigIsValid(config));
}

// Test that configuration with override_console_serial_port and DEFAULT mode is invalid.
void test_serialConfigWithOverrideConsoleDefaultModeIsInvalid(void)
{
    meshtastic_ModuleConfig_SerialConfig config = {
        .enabled = true, .mode = meshtastic_ModuleConfig_SerialConfig_Serial_Mode_DEFAULT, .override_console_serial_port = true};

    TEST_ASSERT_FALSE(serialConfigIsValid(config));
}

// Test that configuration with override_console_serial_port and SIMPLE mode is invalid.
void test_serialConfigWithOverrideConsoleSimpleModeIsInvalid(void)
{
    meshtastic_ModuleConfig_SerialConfig config = {
        .enabled = true, .mode = meshtastic_ModuleConfig_SerialConfig_Serial_Mode_SIMPLE, .override_console_serial_port = true};

    TEST_ASSERT_FALSE(serialConfigIsValid(config));
}

// Test that configuration with override_console_serial_port and TEXTMSG mode is invalid.
void test_serialConfigWithOverrideConsoleTextMsgModeIsInvalid(void)
{
    meshtastic_ModuleConfig_SerialConfig config = {
        .enabled = true, .mode = meshtastic_ModuleConfig_SerialConfig_Serial_Mode_TEXTMSG, .override_console_serial_port = true};

    TEST_ASSERT_FALSE(serialConfigIsValid(config));
}

// Test that configuration with override_console_serial_port and PROTO mode is invalid.
void test_serialConfigWithOverrideConsoleProtoModeIsInvalid(void)
{
    meshtastic_ModuleConfig_SerialConfig config = {
        .enabled = true, .mode = meshtastic_ModuleConfig_SerialConfig_Serial_Mode_PROTO, .override_console_serial_port = true};

    TEST_ASSERT_FALSE(serialConfigIsValid(config));
}

// Test that various modes work without override_console_serial_port.
void test_serialConfigVariousModesWithoutOverrideAreValid(void)
{
    meshtastic_ModuleConfig_SerialConfig config = {.enabled = true, .override_console_serial_port = false};

    // Test DEFAULT mode
    config.mode = meshtastic_ModuleConfig_SerialConfig_Serial_Mode_DEFAULT;
    TEST_ASSERT_TRUE(serialConfigIsValid(config));

    // Test SIMPLE mode
    config.mode = meshtastic_ModuleConfig_SerialConfig_Serial_Mode_SIMPLE;
    TEST_ASSERT_TRUE(serialConfigIsValid(config));

    // Test TEXTMSG mode
    config.mode = meshtastic_ModuleConfig_SerialConfig_Serial_Mode_TEXTMSG;
    TEST_ASSERT_TRUE(serialConfigIsValid(config));

    // Test PROTO mode
    config.mode = meshtastic_ModuleConfig_SerialConfig_Serial_Mode_PROTO;
    TEST_ASSERT_TRUE(serialConfigIsValid(config));

    // Test NMEA mode
    config.mode = meshtastic_ModuleConfig_SerialConfig_Serial_Mode_NMEA;
    TEST_ASSERT_TRUE(serialConfigIsValid(config));

    // Test CALTOPO mode
    config.mode = meshtastic_ModuleConfig_SerialConfig_Serial_Mode_CALTOPO;
    TEST_ASSERT_TRUE(serialConfigIsValid(config));
}

// An enabled module whose RX or TX is a radio pin would take the pin off the radio, so it is rejected.
void test_serialConfigRadioPinIsInvalidWhenEnabled(void)
{
    PinRadio radio;
    meshtastic_ModuleConfig_SerialConfig config = {.enabled = true, .rxd = kRadioPin, .txd = 2};
    TEST_ASSERT_FALSE(serialConfigIsValid(config));

    config.rxd = 2;
    config.txd = kRadioPin;
    TEST_ASSERT_FALSE(serialConfigIsValid(config));
}

// A disabled module never opens the UART, so the same pins must still save; that is how a user backs out.
void test_serialConfigRadioPinIsValidWhenDisabled(void)
{
    PinRadio radio;
    meshtastic_ModuleConfig_SerialConfig config = {.enabled = false, .rxd = kRadioPin, .txd = kRadioPin};
    TEST_ASSERT_TRUE(serialConfigIsValid(config));
}

// Pin 0 means "use the default pins", not GPIO 0, so it never counts as a radio pin.
void test_serialConfigNonRadioPinsAreValid(void)
{
    PinRadio radio;
    meshtastic_ModuleConfig_SerialConfig config = {.enabled = true, .rxd = 2, .txd = 3};
    TEST_ASSERT_TRUE(serialConfigIsValid(config));
    TEST_ASSERT_FALSE(isRadioPin(0));
    TEST_ASSERT_TRUE(isRadioPin(kRadioPin));
}

// The check asks the live radio, so a destroyed one (a failed probe in initLoRa) no longer claims its pins.
void test_radioPinsFollowTheLiveRadio(void)
{
    TEST_ASSERT_FALSE(isRadioPin(kRadioPin));
    {
        PinRadio failedProbe;
        TEST_ASSERT_TRUE(isRadioPin(kRadioPin));
    }
    TEST_ASSERT_FALSE(isRadioPin(kRadioPin));
}

// UART pins are 8-bit, so a value above 255 would wrap onto another pin (303 lands on 47, the radio pin here).
void test_serialConfigPinAbove255IsInvalidWhenEnabled(void)
{
    PinRadio radio;
    meshtastic_ModuleConfig_SerialConfig config = {.enabled = true, .rxd = 2, .txd = kRadioPin + 256};
    TEST_ASSERT_FALSE(serialConfigIsValid(config));

    config.rxd = 256;
    config.txd = 3;
    TEST_ASSERT_FALSE(serialConfigIsValid(config));

    config.enabled = false;
    TEST_ASSERT_TRUE(serialConfigIsValid(config));

    // The console override still opens the UART on rxd/txd, so it gets no exemption.
    config = {.enabled = true,
              .rxd = 2,
              .txd = 303,
              .mode = meshtastic_ModuleConfig_SerialConfig_Serial_Mode_NMEA,
              .override_console_serial_port = true};
    TEST_ASSERT_FALSE(serialConfigIsValid(config));
}

// --- TEXTMSG payload sanitizing ---

void test_textMsgCrLfOnlyIsNotSent(void)
{
    char buf[8] = "\r\n";

    TEST_ASSERT_EQUAL_size_t(0, sanitizeTextMessagePayload(buf, 2));
}

void test_textMsgWhitespaceOnlyIsNotSent(void)
{
    char buf[16] = "  \t \r\n";

    TEST_ASSERT_EQUAL_size_t(0, sanitizeTextMessagePayload(buf, 6));
}

// The floating RX pin at boot: one noise byte must not become a message.
void test_textMsgLoneNoiseByteIsNotSent(void)
{
    char buf[8] = "\xFF";

    TEST_ASSERT_EQUAL_size_t(0, sanitizeTextMessagePayload(buf, 1));
}

void test_textMsgPlainTextUnchanged(void)
{
    char buf[16] = "hello";

    TEST_ASSERT_EQUAL_size_t(5, sanitizeTextMessagePayload(buf, 5));
    TEST_ASSERT_EQUAL_MEMORY("hello", buf, 5);
}

// The CR/LF a terminal appends to the line goes with the surrounding whitespace.
void test_textMsgSurroundingWhitespaceTrimmed(void)
{
    char buf[16] = "  hello \r\n";

    TEST_ASSERT_EQUAL_size_t(5, sanitizeTextMessagePayload(buf, 10));
    TEST_ASSERT_EQUAL_MEMORY("hello", buf, 5);
}

void test_textMsgControlCharsStripped(void)
{
    char buf[16] = "a\x01"
                   "b\x7F"
                   "c";

    TEST_ASSERT_EQUAL_size_t(3, sanitizeTextMessagePayload(buf, 5));
    TEST_ASSERT_EQUAL_MEMORY("abc", buf, 3);
}

// Interior newline and tab survive, so pasted multi-line input stays readable.
void test_textMsgInteriorNewlineAndTabKept(void)
{
    char buf[16] = "a\n\tb";

    TEST_ASSERT_EQUAL_size_t(4, sanitizeTextMessagePayload(buf, 4));
    TEST_ASSERT_EQUAL_MEMORY("a\n\tb", buf, 4);
}

// Text in someone's own language must still send, so valid multi-byte UTF-8 survives.
void test_textMsgValidUtf8Preserved(void)
{
    // "café 🌍" - é is C3 A9, the globe is F0 9F 8C 8D
    char buf[24] = "caf\xC3\xA9 \xF0\x9F\x8C\x8D";

    TEST_ASSERT_EQUAL_size_t(10, sanitizeTextMessagePayload(buf, 10));
    TEST_ASSERT_EQUAL_MEMORY("caf\xC3\xA9 \xF0\x9F\x8C\x8D", buf, 10);
}

void test_textMsgInvalidUtf8BytesDropped(void)
{
    // 0xC3 without its continuation byte, then a bare continuation byte.
    char buf[16] = "a\xC3"
                   "b\x80"
                   "c";

    TEST_ASSERT_EQUAL_size_t(3, sanitizeTextMessagePayload(buf, 5));
    TEST_ASSERT_EQUAL_MEMORY("abc", buf, 3);
}

// C2 80..C2 9F are the C1 controls; C2 A0 (no-break space) is the first printable code point after them.
void test_textMsgC1ControlsStripped(void)
{
    char buf[16] = "a\xC2\x9F"
                   "b\xC2\xA0"
                   "c";

    TEST_ASSERT_EQUAL_size_t(5, sanitizeTextMessagePayload(buf, 7));
    TEST_ASSERT_EQUAL_MEMORY("ab\xC2\xA0"
                             "c",
                             buf, 5);
}

void test_textMsgC1ControlOnlyIsNotSent(void)
{
    char buf[8] = "\xC2\x80";

    TEST_ASSERT_EQUAL_size_t(0, sanitizeTextMessagePayload(buf, 2));
}

void test_textMsgEmptyPayloadIsNotSent(void)
{
    char buf[8] = "";

    TEST_ASSERT_EQUAL_size_t(0, sanitizeTextMessagePayload(buf, 0));
}

void setup()
{
    initializeTestEnvironment();
    initRegion(); // a RadioInterface reads myRegion when it is constructed

    UNITY_BEGIN();
    RUN_TEST(test_serialConfigEmptyIsValid);
    RUN_TEST(test_serialConfigEnabledIsValid);
    RUN_TEST(test_serialConfigWithOverrideConsoleNmeaModeIsValid);
    RUN_TEST(test_serialConfigWithOverrideConsoleCalTopoModeIsValid);
    RUN_TEST(test_serialConfigWithOverrideConsoleMsConfigModeIsValid);
    RUN_TEST(test_serialConfigWithOverrideConsoleDefaultModeIsInvalid);
    RUN_TEST(test_serialConfigWithOverrideConsoleSimpleModeIsInvalid);
    RUN_TEST(test_serialConfigWithOverrideConsoleTextMsgModeIsInvalid);
    RUN_TEST(test_serialConfigWithOverrideConsoleProtoModeIsInvalid);
    RUN_TEST(test_serialConfigVariousModesWithoutOverrideAreValid);
    RUN_TEST(test_serialConfigRadioPinIsInvalidWhenEnabled);
    RUN_TEST(test_serialConfigRadioPinIsValidWhenDisabled);
    RUN_TEST(test_serialConfigNonRadioPinsAreValid);
    RUN_TEST(test_radioPinsFollowTheLiveRadio);
    RUN_TEST(test_serialConfigPinAbove255IsInvalidWhenEnabled);
    RUN_TEST(test_textMsgCrLfOnlyIsNotSent);
    RUN_TEST(test_textMsgWhitespaceOnlyIsNotSent);
    RUN_TEST(test_textMsgLoneNoiseByteIsNotSent);
    RUN_TEST(test_textMsgPlainTextUnchanged);
    RUN_TEST(test_textMsgSurroundingWhitespaceTrimmed);
    RUN_TEST(test_textMsgControlCharsStripped);
    RUN_TEST(test_textMsgInteriorNewlineAndTabKept);
    RUN_TEST(test_textMsgValidUtf8Preserved);
    RUN_TEST(test_textMsgInvalidUtf8BytesDropped);
    RUN_TEST(test_textMsgC1ControlsStripped);
    RUN_TEST(test_textMsgC1ControlOnlyIsNotSent);
    RUN_TEST(test_textMsgEmptyPayloadIsNotSent);
    exit(UNITY_END());
}
#else
void tearDown(void) {}

void setup()
{
    initializeTestEnvironment();
    LOG_WARN("This test requires the ARCH_PORTDUINO variant");
    UNITY_BEGIN();
    exit(UNITY_END());
}
#endif
void loop() {}
