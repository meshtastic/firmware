// Unit tests for the FLRC/GFSK fast presets that need no radio: FLRC fragmentation and reassembly
// (src/mesh/FlrcFraming.h) and the GFSK/FLRC airtime formulas (src/mesh/FastModem.h, FlrcFraming.h).
#include "Arduino.h"
#include "TestUtil.h"
#include "mesh/FastModem.h"
#include "mesh/FlrcFraming.h"
#include <cstdint>
#include <cstring>
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

static const uint32_t STALE_MS = 30;

static void fillPacket(uint8_t *p, size_t len, uint8_t seed)
{
    for (size_t i = 0; i < len; i++)
        p[i] = (uint8_t)(seed + i * 7);
}

// Feed one frame through a copy, as the radio does: the receive buffer is overwritten by each frame
static flrc::Reassembler::Result feed(flrc::Reassembler &r, const uint8_t *frame, size_t frameLen, uint8_t *rx, size_t &rxLen,
                                      uint32_t now)
{
    memcpy(rx, frame, frameLen);
    rxLen = frameLen;
    return r.accept(rx, rxLen, now, STALE_MS);
}

static void test_fragmentCount_boundaries()
{
    TEST_ASSERT_EQUAL_UINT8(1, flrc::fragmentCount(1));
    TEST_ASSERT_EQUAL_UINT8(1, flrc::fragmentCount(126)); // 126 + 1-byte header = 127
    TEST_ASSERT_EQUAL_UINT8(2, flrc::fragmentCount(127));
    TEST_ASSERT_EQUAL_UINT8(2, flrc::fragmentCount(250)); // 2 x (125 + 2) = 2 x 127
    TEST_ASSERT_EQUAL_UINT8(3, flrc::fragmentCount(251));
    TEST_ASSERT_EQUAL_UINT8(3, flrc::fragmentCount(255));
}

static void test_everyFrameFitsAndSharesAreEqual()
{
    uint8_t packet[255], frame[flrc::MAX_FRAME];
    fillPacket(packet, sizeof(packet), 1);
    for (size_t len = 1; len <= sizeof(packet); len++) {
        uint8_t count = flrc::fragmentCount(len);
        TEST_ASSERT_TRUE(count >= 1 && count <= flrc::MAX_FRAGMENTS);
        size_t total = 0;
        for (uint8_t i = 0; i < count; i++) {
            size_t frameLen = flrc::buildFrame(frame, packet, len, count, i, 5, 0x42);
            TEST_ASSERT_TRUE(frameLen <= flrc::MAX_FRAME);
            if (count > 1)
                TEST_ASSERT_TRUE(frameLen >= 6); // equal shares: no fragment falls under FLRC's 6-byte minimum
            total += frameLen - (count == 1 ? 1 : 2);
        }
        TEST_ASSERT_EQUAL_UINT32(len, total);
    }
}

static void test_splitThenReassemble_roundTrip()
{
    const size_t lens[] = {1, 100, 126, 127, 200, 250, 251, 255};
    uint8_t packet[255], frame[flrc::MAX_FRAME], rx[256];
    for (size_t l : lens) {
        flrc::Reassembler r;
        fillPacket(packet, l, (uint8_t)l);
        uint8_t count = flrc::fragmentCount(l);
        size_t rxLen = 0;
        for (uint8_t i = 0; i < count; i++) {
            size_t frameLen = flrc::buildFrame(frame, packet, l, count, i, 3, 0x10);
            auto res = feed(r, frame, frameLen, rx, rxLen, 100 + i * 12);
            TEST_ASSERT_EQUAL(i + 1 < count ? flrc::Reassembler::PARTIAL : flrc::Reassembler::COMPLETE, res);
        }
        TEST_ASSERT_EQUAL_UINT32(l, rxLen);
        TEST_ASSERT_EQUAL_MEMORY(packet, rx, l);
        TEST_ASSERT_FALSE(r.expectingMore(200));
    }
}

static void test_secondSenderDoesNotWipeReassemblyInProgress()
{
    uint8_t a[200], b[200], fa0[flrc::MAX_FRAME], fa1[flrc::MAX_FRAME], fb0[flrc::MAX_FRAME], fb1[flrc::MAX_FRAME], rx[256];
    fillPacket(a, sizeof(a), 0x11);
    fillPacket(b, sizeof(b), 0x77);
    size_t la0 = flrc::buildFrame(fa0, a, sizeof(a), 2, 0, 1, 0xA1);
    size_t la1 = flrc::buildFrame(fa1, a, sizeof(a), 2, 1, 1, 0xA1);
    size_t lb0 = flrc::buildFrame(fb0, b, sizeof(b), 2, 0, 1, 0xB2); // same tag, other packet id
    size_t lb1 = flrc::buildFrame(fb1, b, sizeof(b), 2, 1, 1, 0xB2);

    flrc::Reassembler r;
    size_t rxLen = 0;
    TEST_ASSERT_EQUAL(flrc::Reassembler::PARTIAL, feed(r, fa0, la0, rx, rxLen, 0));
    TEST_ASSERT_TRUE(r.expectingMore(5));
    // B starts in A's gap: dropped, and A keeps going
    TEST_ASSERT_EQUAL(flrc::Reassembler::DROPPED, feed(r, fb0, lb0, rx, rxLen, 5));
    TEST_ASSERT_EQUAL(flrc::Reassembler::DROPPED, feed(r, fb1, lb1, rx, rxLen, 8));
    TEST_ASSERT_EQUAL(flrc::Reassembler::COMPLETE, feed(r, fa1, la1, rx, rxLen, 12));
    TEST_ASSERT_EQUAL_UINT32(sizeof(a), rxLen);
    TEST_ASSERT_EQUAL_MEMORY(a, rx, sizeof(a));
}

static void test_mismatchedTagOrIdLeavesReassemblyIntact()
{
    uint8_t a[180], f0[flrc::MAX_FRAME], f1[flrc::MAX_FRAME], wrongTag[flrc::MAX_FRAME], wrongId[flrc::MAX_FRAME], rx[256];
    fillPacket(a, sizeof(a), 0x33);
    size_t l0 = flrc::buildFrame(f0, a, sizeof(a), 2, 0, 4, 0x20);
    size_t l1 = flrc::buildFrame(f1, a, sizeof(a), 2, 1, 4, 0x20);
    size_t lt = flrc::buildFrame(wrongTag, a, sizeof(a), 2, 1, 5, 0x20);
    size_t li = flrc::buildFrame(wrongId, a, sizeof(a), 2, 1, 4, 0x21);

    flrc::Reassembler r;
    size_t rxLen = 0;
    TEST_ASSERT_EQUAL(flrc::Reassembler::PARTIAL, feed(r, f0, l0, rx, rxLen, 0));
    TEST_ASSERT_EQUAL(flrc::Reassembler::DROPPED, feed(r, wrongTag, lt, rx, rxLen, 3));
    TEST_ASSERT_EQUAL(flrc::Reassembler::DROPPED, feed(r, wrongId, li, rx, rxLen, 4));
    TEST_ASSERT_TRUE(r.expectingMore(5));
    TEST_ASSERT_EQUAL(flrc::Reassembler::COMPLETE, feed(r, f1, l1, rx, rxLen, 11));
    TEST_ASSERT_EQUAL_MEMORY(a, rx, sizeof(a));
}

static void test_staleReassemblyGivesWayToNewPacket()
{
    uint8_t a[200], b[200], fa0[flrc::MAX_FRAME], fa1[flrc::MAX_FRAME], fb0[flrc::MAX_FRAME], fb1[flrc::MAX_FRAME], rx[256];
    fillPacket(a, sizeof(a), 0x01);
    fillPacket(b, sizeof(b), 0x02);
    size_t la0 = flrc::buildFrame(fa0, a, sizeof(a), 2, 0, 1, 0xA1);
    size_t la1 = flrc::buildFrame(fa1, a, sizeof(a), 2, 1, 1, 0xA1);
    size_t lb0 = flrc::buildFrame(fb0, b, sizeof(b), 2, 0, 2, 0xB2);
    size_t lb1 = flrc::buildFrame(fb1, b, sizeof(b), 2, 1, 2, 0xB2);

    flrc::Reassembler r;
    size_t rxLen = 0;
    TEST_ASSERT_EQUAL(flrc::Reassembler::PARTIAL, feed(r, fa0, la0, rx, rxLen, 0));
    TEST_ASSERT_FALSE(r.expectingMore(STALE_MS + 1)); // A's second fragment never came
    TEST_ASSERT_EQUAL(flrc::Reassembler::PARTIAL, feed(r, fb0, lb0, rx, rxLen, STALE_MS + 1));
    TEST_ASSERT_EQUAL(flrc::Reassembler::DROPPED, feed(r, fa1, la1, rx, rxLen, STALE_MS + 5)); // A's late tail
    TEST_ASSERT_EQUAL(flrc::Reassembler::COMPLETE, feed(r, fb1, lb1, rx, rxLen, STALE_MS + 12));
    TEST_ASSERT_EQUAL_MEMORY(b, rx, sizeof(b));
}

static void test_sameSenderRestartReplacesItsOwnPacket()
{
    // A retransmission of the packet in progress (same id and tag) starts over rather than being dropped
    uint8_t a[200], f0[flrc::MAX_FRAME], f1[flrc::MAX_FRAME], rx[256];
    fillPacket(a, sizeof(a), 0x44);
    size_t l0 = flrc::buildFrame(f0, a, sizeof(a), 2, 0, 6, 0x30);
    size_t l1 = flrc::buildFrame(f1, a, sizeof(a), 2, 1, 6, 0x30);
    flrc::Reassembler r;
    size_t rxLen = 0;
    TEST_ASSERT_EQUAL(flrc::Reassembler::PARTIAL, feed(r, f0, l0, rx, rxLen, 0));
    TEST_ASSERT_EQUAL(flrc::Reassembler::PARTIAL, feed(r, f0, l0, rx, rxLen, 10));
    TEST_ASSERT_EQUAL(flrc::Reassembler::COMPLETE, feed(r, f1, l1, rx, rxLen, 20));
    TEST_ASSERT_EQUAL_UINT32(sizeof(a), rxLen);
    TEST_ASSERT_EQUAL_MEMORY(a, rx, sizeof(a));
}

static void test_outOfOrderAndMalformedFramesAreRejected()
{
    uint8_t a[200], f1[flrc::MAX_FRAME], rx[256];
    fillPacket(a, sizeof(a), 0x55);
    size_t l1 = flrc::buildFrame(f1, a, sizeof(a), 2, 1, 1, 0x01);
    flrc::Reassembler r;
    size_t rxLen = 0;
    TEST_ASSERT_EQUAL(flrc::Reassembler::DROPPED, feed(r, f1, l1, rx, rxLen, 0)); // a tail with no head

    const uint8_t tooShort[1] = {0x00};
    TEST_ASSERT_EQUAL(flrc::Reassembler::INVALID, feed(r, tooShort, sizeof(tooShort), rx, rxLen, 1));
    uint8_t tooLong[flrc::MAX_FRAME + 1] = {0};
    TEST_ASSERT_EQUAL(flrc::Reassembler::INVALID, feed(r, tooLong, sizeof(tooLong), rx, rxLen, 2));
    const uint8_t headerOnly[2] = {0x88, 0x01}; // fragment 0 of 2 with no payload after the id byte
    TEST_ASSERT_EQUAL(flrc::Reassembler::DROPPED, feed(r, headerOnly, sizeof(headerOnly), rx, rxLen, 3));
    const uint8_t badIndex[3] = {0x80 | (2 << 5) | (1 << 3), 0x01, 0xAA}; // index 2 of a 2-fragment packet
    TEST_ASSERT_EQUAL(flrc::Reassembler::DROPPED, feed(r, badIndex, sizeof(badIndex), rx, rxLen, 4));
    const uint8_t whole[3] = {0x00, 0xAB, 0xCD};
    TEST_ASSERT_EQUAL(flrc::Reassembler::COMPLETE, feed(r, whole, sizeof(whole), rx, rxLen, 5));
    TEST_ASSERT_EQUAL_UINT32(2, rxLen);
    TEST_ASSERT_EQUAL_HEX8(0xAB, rx[0]);
    TEST_ASSERT_EQUAL_HEX8(0xCD, rx[1]);
}

static void test_gfskAirtime_perChip()
{
    // SX126x GFSK_MEDIUM: 32-bit preamble, 8-bit length field, 50 kb/s, 100-byte payload
    // 32 + 32 + 8 + 800 + 16 = 888 bits -> 17.76 ms
    TEST_ASSERT_EQUAL_UINT32(17760, gfskPacketTimeUs(100, 50, 32, 8));
    // SX128x GFSK_LONG: 24-bit preamble, 9-bit length field, 250 kb/s: 881 bits -> 3.524 ms
    TEST_ASSERT_EQUAL_UINT32(3524, gfskPacketTimeUs(100, 250, 24, 9));
    // SX126x NFSK: 128-bit preamble. 100 bytes: 984 bits; the whole 255-byte frame: 2224 bits
    TEST_ASSERT_UINT32_WITHIN(1, 205000, gfskPacketTimeUs(100, 4.8f, 128, 8));
    TEST_ASSERT_UINT32_WITHIN(1, 3177143, gfskPacketTimeUs(255, 0.7f, 128, 8));
    // Rounded up, never down
    TEST_ASSERT_EQUAL_UINT32(1, gfskPacketTimeUs(0, 1000000, 24, 9));
}

static void test_flrcFrameAirtime()
{
    // FLRC_TURBO, 1300 kb/s, CR 1/1, 127-byte frame: 101 uncoded + 1032 bits -> 871 us
    TEST_ASSERT_EQUAL_UINT32(871, flrc::frameTimeUs(127, 1300, 1, 1, 32));
    // FLRC_MEDIUM, 650 kb/s, CR 1/2: 101 + (1032 + 6) * 2 bits -> 3349 us
    TEST_ASSERT_EQUAL_UINT32(3349, flrc::frameTimeUs(127, 650, 1, 2, 32));
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_fragmentCount_boundaries);
    RUN_TEST(test_everyFrameFitsAndSharesAreEqual);
    RUN_TEST(test_splitThenReassemble_roundTrip);
    RUN_TEST(test_secondSenderDoesNotWipeReassemblyInProgress);
    RUN_TEST(test_mismatchedTagOrIdLeavesReassemblyIntact);
    RUN_TEST(test_staleReassemblyGivesWayToNewPacket);
    RUN_TEST(test_sameSenderRestartReplacesItsOwnPacket);
    RUN_TEST(test_outOfOrderAndMalformedFramesAreRejected);
    RUN_TEST(test_gfskAirtime_perChip);
    RUN_TEST(test_flrcFrameAirtime);
    exit(UNITY_END());
}

void loop() {}
