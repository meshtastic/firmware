// Ax25UiCodec in src/mesh/transport must produce standard two-address UI frames, without
// treating binary information as text or adding TNC-owned FCS/flags. These tests pin independent
// wire vectors, bounds, and strict receive policy; regressions could silently corrupt RF frames
// or interpret unsupported AX.25 traffic as Meshtastic. No firmware globals or hardware are used.
#include "mesh/transport/Ax25UiCodec.h"
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <unity.h>

#ifndef KISS_CODEC_STANDALONE
#include <Arduino.h> // Match the framework's setup()/loop() linkage.
#endif

void setUp() {}
void tearDown() {}

#if !MESHTASTIC_EXCLUDE_AX25_UI_CODEC
using Codec = meshtastic::transport::Ax25UiCodec;
using Result = Codec::Result;

static Codec::Address address(const char *text)
{
    Codec::Address result;
    TEST_ASSERT_TRUE(Codec::parseAddress(text, result));
    return result;
}

static uint8_t frame[Codec::MAX_FRAME_LENGTH + 1];
static size_t written;

static void makeFrame(const uint8_t *data = nullptr, size_t length = 0)
{
    TEST_ASSERT_EQUAL(Result::Ok,
                      Codec::encode(address("MESH"), address("N0CALL-15"), data, length, frame, sizeof(frame), written));
}

void test_known_command_vector()
{
    // Independently reproduced with Dire Wolf 1.8.1 ax25_u_frame(cr_cmd, frame_type_U_UI).
    const uint8_t expected[] = {0x9a, 0x8a, 0xa6, 0x90, 0x40, 0x40, 0xe0, 0x9c, 0x60, 0x86,
                                0x82, 0x98, 0x98, 0x7f, 0x03, 0xf0, 0x00, 0xc0, 0xdb, 0xff};
    const uint8_t data[] = {0, 0xc0, 0xdb, 0xff};
    makeFrame(data, sizeof(data));
    TEST_ASSERT_EQUAL(sizeof(expected), written);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, frame, written);
    Codec::FrameView view;
    TEST_ASSERT_EQUAL(Result::Ok, Codec::decode(expected, sizeof(expected), view));
    TEST_ASSERT_EQUAL_STRING("MESH", view.destination.callsign);
    TEST_ASSERT_EQUAL_STRING("N0CALL", view.source.callsign);
    TEST_ASSERT_EQUAL(15, view.source.ssid);
    TEST_ASSERT_TRUE(view.command);
}

void test_callsign_padding_and_ssids()
{
    for (uint8_t ssid = 0; ssid < 16; ++ssid) {
        auto source = address("ABC123");
        source.ssid = ssid;
        TEST_ASSERT_EQUAL(Result::Ok, Codec::encode(address("A"), source, nullptr, 0, frame, sizeof(frame), written));
        TEST_ASSERT_EQUAL_HEX8(0x82, frame[0]);
        for (int i = 1; i < 6; ++i)
            TEST_ASSERT_EQUAL_HEX8(0x40, frame[i]);
        TEST_ASSERT_EQUAL_HEX8(0xe0, frame[6]);
        TEST_ASSERT_EQUAL_HEX8(0x61 | (ssid << 1), frame[13]);
        Codec::FrameView view;
        TEST_ASSERT_EQUAL(Result::Ok, Codec::decode(frame, written, view));
        TEST_ASSERT_EQUAL_STRING("ABC123", view.source.callsign);
        TEST_ASSERT_EQUAL(ssid, view.source.ssid);
    }
}

void test_invalid_address_inputs()
{
    const char *invalid[] = {"",           "a",   "N0CALLL", "N0 CALL", "N0CALL-16", "N0CALL--1", "N0CALL-", "N0CALL-X",
                             "N0CALL-100", "A/B", " A",      "A ",      "A-1x",      "A-999999",  "A-+1"};
    Codec::Address parsed;
    TEST_ASSERT_FALSE(Codec::parseAddress(nullptr, parsed));
    for (auto text : invalid) {
        TEST_ASSERT_FALSE_MESSAGE(Codec::parseAddress(text, parsed), text);
        TEST_ASSERT_EQUAL_STRING("", parsed.callsign);
    }
    auto source = address("N0CALL");
    source.ssid = 16;
    TEST_ASSERT_EQUAL(Result::InvalidAddress, Codec::encode(address("MESH"), source, nullptr, 0, frame, sizeof(frame), written));
    source.ssid = 0;
    memset(source.callsign, 'A', sizeof(source.callsign));
    TEST_ASSERT_EQUAL(Result::InvalidAddress, Codec::encode(address("MESH"), source, nullptr, 0, frame, sizeof(frame), written));
}

void test_empty_and_all_binary_information()
{
    makeFrame();
    TEST_ASSERT_EQUAL(16, written);
    Codec::FrameView view;
    TEST_ASSERT_EQUAL(Result::Ok, Codec::decode(frame, written, view));
    TEST_ASSERT_EQUAL(0, view.informationLength);
    uint8_t data[256];
    for (size_t i = 0; i < sizeof(data); ++i)
        data[i] = static_cast<uint8_t>(i);
    for (size_t length = 0; length <= sizeof(data); ++length) {
        makeFrame(data, length);
        TEST_ASSERT_EQUAL(Result::Ok, Codec::decode(frame, written, view));
        TEST_ASSERT_EQUAL(length, view.informationLength);
        if (length)
            TEST_ASSERT_EQUAL_UINT8_ARRAY(data, view.information, length);
    }
}

void test_encode_bounds_do_not_write()
{
    uint8_t data[257] = {};
    memset(frame, 0xa5, sizeof(frame));
    TEST_ASSERT_EQUAL(Result::TooLong,
                      Codec::encode(address("MESH"), address("A"), data, sizeof(data), frame, sizeof(frame), written));
    TEST_ASSERT_EQUAL(0, written);
    TEST_ASSERT_EQUAL_HEX8(0xa5, frame[0]);
    TEST_ASSERT_EQUAL(Result::BufferTooSmall, Codec::encode(address("MESH"), address("A"), data, 1, frame, 16, written));
    TEST_ASSERT_EQUAL_HEX8(0xa5, frame[0]);
    TEST_ASSERT_EQUAL(Result::InvalidArgument,
                      Codec::encode(address("MESH"), address("A"), nullptr, 1, frame, sizeof(frame), written));
    TEST_ASSERT_EQUAL(Result::InvalidArgument, Codec::encode(address("MESH"), address("A"), data, 0, nullptr, 0, written));
}

void test_truncated_and_oversized_frames_clear_view()
{
    makeFrame();
    Codec::FrameView view;
    TEST_ASSERT_EQUAL(Result::Ok, Codec::decode(frame, written, view));
    for (size_t i = 0; i < 16; ++i) {
        TEST_ASSERT_EQUAL(Result::Truncated, Codec::decode(frame, i, view));
        TEST_ASSERT_NULL(view.information);
    }
    TEST_ASSERT_EQUAL(Result::TooLong, Codec::decode(frame, sizeof(frame), view));
    TEST_ASSERT_EQUAL(Result::InvalidArgument, Codec::decode(nullptr, 16, view));
}

void test_malformed_addresses()
{
    Codec::FrameView view;
    for (size_t offset : {size_t(0), size_t(7)}) {
        makeFrame();
        frame[offset] |= 1;
        TEST_ASSERT_EQUAL(Result::InvalidAddress, Codec::decode(frame, written, view));
        makeFrame();
        frame[offset] = 'a' << 1;
        TEST_ASSERT_EQUAL(Result::InvalidAddress, Codec::decode(frame, written, view));
        makeFrame();
        frame[offset] = ' ' << 1;
        TEST_ASSERT_EQUAL(Result::InvalidAddress, Codec::decode(frame, written, view));
        makeFrame();
        memset(frame + offset, 0x40, 6);
        TEST_ASSERT_EQUAL(Result::InvalidAddress, Codec::decode(frame, written, view));
        makeFrame();
        frame[offset + 6] &= ~0x20;
        TEST_ASSERT_EQUAL(Result::InvalidAddress, Codec::decode(frame, written, view));
    }
}

void test_unsupported_wire_profiles_and_response()
{
    Codec::FrameView view;
    for (size_t offset : {size_t(6), size_t(13), size_t(14), size_t(15)}) {
        makeFrame();
        frame[offset] ^= 1;
        TEST_ASSERT_EQUAL(Result::Unsupported, Codec::decode(frame, written, view));
    }
    makeFrame();
    frame[14] = 0x13;
    TEST_ASSERT_EQUAL(Result::Unsupported, Codec::decode(frame, written, view));
    makeFrame();
    frame[6] &= ~0x80;
    TEST_ASSERT_EQUAL(Result::Unsupported, Codec::decode(frame, written, view));
    frame[13] |= 0x80;
    TEST_ASSERT_EQUAL(Result::Ok, Codec::decode(frame, written, view));
    TEST_ASSERT_FALSE(view.command);
    frame[6] |= 0x80;
    TEST_ASSERT_EQUAL(Result::Unsupported, Codec::decode(frame, written, view));
}

#else
static void test_codec_excluded()
{
    TEST_IGNORE_MESSAGE("MESHTASTIC_EXCLUDE_AX25_UI_CODEC is enabled");
}
#endif

static void runTests()
{
    UNITY_BEGIN();
#if !MESHTASTIC_EXCLUDE_AX25_UI_CODEC
    RUN_TEST(test_known_command_vector);
    RUN_TEST(test_callsign_padding_and_ssids);
    RUN_TEST(test_invalid_address_inputs);
    RUN_TEST(test_empty_and_all_binary_information);
    RUN_TEST(test_encode_bounds_do_not_write);
    RUN_TEST(test_truncated_and_oversized_frames_clear_view);
    RUN_TEST(test_malformed_addresses);
    RUN_TEST(test_unsupported_wire_profiles_and_response);
#else
    RUN_TEST(test_codec_excluded);
#endif
    exit(UNITY_END());
}

#ifdef KISS_CODEC_STANDALONE
int main()
{
    runTests();
}
#else
void setup()
{
    runTests();
}
void loop() {}
#endif
