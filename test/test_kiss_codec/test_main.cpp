// KissCodec/KissParser in src/mesh/transport must preserve arbitrary bytes across stream
// boundaries with bounded storage. Tests guard delimiter/type escaping (including port 12),
// partial escape state, and recovery so one corrupt/oversize frame cannot poison the next.
// These are pure codec tests; no Portduino state, TCP sockets, or radios are initialized.
#include "mesh/transport/KissCodec.h"
#include <cstdlib>
#include <cstring>
#include <unity.h>

#ifndef KISS_CODEC_STANDALONE
#include <Arduino.h> // Match the framework's setup()/loop() linkage.
#endif

void setUp() {}
void tearDown() {}

#if !MESHTASTIC_EXCLUDE_KISS_CODEC
using Codec = meshtastic::transport::KissCodec;
using Parser = meshtastic::transport::KissParser;
using Event = Parser::Event;

void test_independent_kiss_vector()
{
    const uint8_t payload[] = {0, 0xc0, 0xdb, 0xff};
    const uint8_t expected[] = {0xc0, 0x00, 0x00, 0xdb, 0xdc, 0xdb, 0xdd, 0xff, 0xc0};
    uint8_t encoded[16], storage[16];
    size_t written;
    TEST_ASSERT_EQUAL(Codec::Result::Ok, Codec::encode(0, payload, sizeof(payload), encoded, sizeof(encoded), written));
    TEST_ASSERT_EQUAL(sizeof(expected), written);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, encoded, written);
    Parser parser(storage, sizeof(storage));
    for (size_t i = 0; i < written; ++i)
        TEST_ASSERT_EQUAL(i + 1 == written ? Event::Frame : Event::None, parser.feed(expected[i]));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(payload, parser.data(), parser.size());
}

void test_all_bytes_all_ports_every_split_and_repeated_frames()
{
    uint8_t payload[256], encoded[520], storage[256];
    for (size_t i = 0; i < sizeof(payload); ++i)
        payload[i] = static_cast<uint8_t>(i);
    for (uint8_t port = 0; port < 16; ++port) {
        size_t written;
        TEST_ASSERT_EQUAL(Codec::Result::Ok, Codec::encode(port, payload, sizeof(payload), encoded, sizeof(encoded), written));
        for (size_t split = 0; split <= written; ++split) {
            Parser parser(storage, sizeof(storage));
            unsigned frames = 0;
            for (int repetition = 0; repetition < 3; ++repetition) {
                for (size_t begin = 0, end = split, part = 0; part < 2; begin = split, end = written, ++part) {
                    for (size_t i = begin; i < end; ++i) {
                        Event event = parser.feed(encoded[i]);
                        if (event == Event::Frame) {
                            ++frames;
                            TEST_ASSERT_EQUAL(port, parser.port());
                            TEST_ASSERT_EQUAL(sizeof(payload), parser.size());
                            TEST_ASSERT_EQUAL_UINT8_ARRAY(payload, parser.data(), parser.size());
                        } else {
                            TEST_ASSERT_EQUAL(Event::None, event);
                        }
                    }
                }
            }
            TEST_ASSERT_EQUAL(3, frames);
        }
    }
}

void test_empty_delimiters_and_type_only_frame()
{
    Parser parser(nullptr, 0);
    TEST_ASSERT_EQUAL(Event::None, parser.feed(0x00));
    TEST_ASSERT_EQUAL(Event::None, parser.feed(0xc0));
    TEST_ASSERT_EQUAL(Event::None, parser.feed(0xc0));
    TEST_ASSERT_EQUAL(Event::None, parser.feed(0x30));
    TEST_ASSERT_EQUAL(Event::Frame, parser.feed(0xc0));
    TEST_ASSERT_EQUAL(3, parser.port());
    TEST_ASSERT_EQUAL(0, parser.size());
    TEST_ASSERT_EQUAL(Event::None, parser.feed(0xc0));
}

void test_malformed_command_escape_and_oversize_recovery()
{
    uint8_t storage[2];
    Parser parser(storage, sizeof(storage));
    const uint8_t prefixes[][6] = {
        {0xc0, 0x01, 1, 2, 3, 4}, {0xc0, 0, 0xdb, 0x01, 0, 0}, {0xc0, 0, 1, 2, 3, 4}, {0xc0, 0, 0xdb, 0xc0, 0xc0, 0xc0}};
    const Event expected[] = {Event::UnsupportedCommand, Event::MalformedEscape, Event::Oversized, Event::MalformedEscape};
    for (size_t n = 0; n < 4; ++n) {
        parser.reset();
        unsigned errors = 0;
        for (uint8_t b : prefixes[n]) {
            Event event = parser.feed(b);
            if (event != Event::None) {
                TEST_ASSERT_EQUAL(expected[n], event);
                ++errors;
            }
        }
        TEST_ASSERT_EQUAL(1, errors);
        const uint8_t good[] = {0xc0, 0x20, 0xdb, 0xdc, 0xdb, 0xdd, 0xc0};
        for (size_t i = 0; i < sizeof(good); ++i)
            TEST_ASSERT_EQUAL(i + 1 == sizeof(good) ? Event::Frame : Event::None, parser.feed(good[i]));
        TEST_ASSERT_EQUAL(2, parser.size());
        TEST_ASSERT_EQUAL(2, parser.port());
        TEST_ASSERT_EQUAL_HEX8(0xc0, storage[0]);
        TEST_ASSERT_EQUAL_HEX8(0xdb, storage[1]);
    }
}

void test_encoder_capacity_and_arguments()
{
    const uint8_t payload[] = {0xc0, 0xdb};
    uint8_t encoded[8];
    size_t written;
    for (size_t capacity = 0; capacity < 8; ++capacity) {
        memset(encoded, 0xa5, sizeof(encoded));
        TEST_ASSERT_EQUAL(Codec::Result::BufferTooSmall, Codec::encode(12, payload, 2, encoded, capacity, written));
        TEST_ASSERT_EQUAL(0, written);
        TEST_ASSERT_EQUAL_HEX8(0xa5, encoded[0]);
    }
    TEST_ASSERT_EQUAL(Codec::Result::Ok, Codec::encode(12, payload, 2, encoded, sizeof(encoded), written));
    TEST_ASSERT_EQUAL(8, written);
    TEST_ASSERT_EQUAL(Codec::Result::InvalidArgument, Codec::encode(16, payload, 2, encoded, sizeof(encoded), written));
    TEST_ASSERT_EQUAL(Codec::Result::InvalidArgument, Codec::encode(0, nullptr, 2, encoded, sizeof(encoded), written));
    TEST_ASSERT_EQUAL(Codec::Result::InvalidArgument, Codec::encode(0, payload, 2, nullptr, 0, written));
    TEST_ASSERT_EQUAL(Codec::Result::BufferTooSmall, Codec::encode(0, payload, SIZE_MAX, encoded, sizeof(encoded), written));
}

void test_random_stream_bounded_and_recovers()
{
    struct Storage {
        uint8_t before = 0x55;
        uint8_t bytes[32];
        uint8_t after = 0xaa;
    } storage;
    Parser parser(storage.bytes, sizeof(storage.bytes));
    uint32_t random = 0x584b25;
    for (unsigned i = 0; i < 200000; ++i) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        Event event = parser.feed(static_cast<uint8_t>(random));
        if (event == Event::Frame)
            TEST_ASSERT_LESS_OR_EQUAL(sizeof(storage.bytes), parser.size());
    }
    TEST_ASSERT_EQUAL_HEX8(0x55, storage.before);
    TEST_ASSERT_EQUAL_HEX8(0xaa, storage.after);
    parser.feed(0xc0);
    parser.feed(0);
    parser.feed(42);
    TEST_ASSERT_EQUAL(Event::Frame, parser.feed(0xc0));
    TEST_ASSERT_EQUAL(1, parser.size());
    TEST_ASSERT_EQUAL(42, parser.data()[0]);
}

#else
static void test_codec_excluded()
{
    TEST_IGNORE_MESSAGE("MESHTASTIC_EXCLUDE_KISS_CODEC is enabled");
}
#endif

static void runTests()
{
    UNITY_BEGIN();
#if !MESHTASTIC_EXCLUDE_KISS_CODEC
    RUN_TEST(test_independent_kiss_vector);
    RUN_TEST(test_all_bytes_all_ports_every_split_and_repeated_frames);
    RUN_TEST(test_empty_delimiters_and_type_only_frame);
    RUN_TEST(test_malformed_command_escape_and_oversize_recovery);
    RUN_TEST(test_encoder_capacity_and_arguments);
    RUN_TEST(test_random_stream_bounded_and_recovers);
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
