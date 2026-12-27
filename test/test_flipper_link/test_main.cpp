/*
 * What is under test: FlipperLinkBuffer and flipperLinkChunkSize() in src/nimble/FlipperLinkBuffer.h, the
 * hardware-independent half of the BLE central link to a Flipper Zero (src/nimble/FlipperLink.cpp).
 *
 * Why it is required: notifications arrive on the NimBLE task faster than the main task may drain them, so the
 * buffer can overrun. StreamAPI finds frames by scanning for 0x94C3, and recovers from a frame that lost its
 * start but not from one that lost its end: it would swallow the following frame as the missing payload. So an
 * overrun has to cost the oldest bytes. The chunk size has to respect both the negotiated MTU and the Flipper's
 * 244 byte characteristic: NimBLE truncates a write beyond the former, the Flipper rejects one beyond the latter.
 *
 * Regression guarded: an overrun that drops the newest bytes, stalls, or reorders data after the indices wrap,
 * and writes sized past either limit or underflowing on the 0 that ble_att_mtu() returns for a dropped link.
 */

#include "MeshTypes.h"
#include "TestUtil.h"
#include "nimble/FlipperLinkBuffer.h"
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

static void test_buffer_empty_readsMinusOne()
{
    FlipperLinkBuffer<4> b;
    TEST_ASSERT_EQUAL(0, b.size());
    TEST_ASSERT_EQUAL(-1, b.peek());
    TEST_ASSERT_EQUAL(-1, b.pop());
    TEST_ASSERT_EQUAL(0, b.size());
}

static void test_buffer_highByte_isNotMistakenForEmpty()
{
    FlipperLinkBuffer<4> b;
    b.push(0xFF);
    TEST_ASSERT_EQUAL(0xFF, b.peek());
    TEST_ASSERT_EQUAL(0xFF, b.pop());
    TEST_ASSERT_EQUAL(-1, b.pop());
}

static void test_buffer_acrossWrap_keepsOrder()
{
    FlipperLinkBuffer<4> b;
    uint8_t in = 0, out = 0;
    for (int round = 0; round < 10; round++) {
        for (int i = 0; i < 3; i++)
            b.push(in++);
        TEST_ASSERT_EQUAL(3, b.size());
        for (int i = 0; i < 3; i++)
            TEST_ASSERT_EQUAL(out++, b.pop());
    }
}

static void test_buffer_exactlyFull_dropsNothing()
{
    FlipperLinkBuffer<4> b;
    for (uint8_t i = 1; i <= 4; i++)
        b.push(i);
    TEST_ASSERT_EQUAL(4, b.size());
    for (uint8_t i = 1; i <= 4; i++)
        TEST_ASSERT_EQUAL(i, b.pop());
}

static void test_buffer_overrun_dropsOldest()
{
    FlipperLinkBuffer<4> b;
    for (uint8_t i = 1; i <= 6; i++)
        b.push(i);
    TEST_ASSERT_EQUAL(4, b.size());
    for (uint8_t i = 3; i <= 6; i++)
        TEST_ASSERT_EQUAL(i, b.pop());
    TEST_ASSERT_EQUAL(-1, b.pop());
}

static void test_buffer_clear_startsOver()
{
    FlipperLinkBuffer<4> b;
    for (uint8_t i = 0; i < 6; i++)
        b.push(i);
    b.clear();
    TEST_ASSERT_EQUAL(0, b.size());
    b.push(9);
    TEST_ASSERT_EQUAL(9, b.pop());
}

static void test_chunk_followsMtu_upToFlipperCap()
{
    TEST_ASSERT_EQUAL(20, flipperLinkChunkSize(23));
    TEST_ASSERT_EQUAL(243, flipperLinkChunkSize(246));
    TEST_ASSERT_EQUAL(244, flipperLinkChunkSize(247));
    TEST_ASSERT_EQUAL(244, flipperLinkChunkSize(248));
    TEST_ASSERT_EQUAL(244, flipperLinkChunkSize(517));
}

static void test_chunk_droppedLink_doesNotUnderflow()
{
    TEST_ASSERT_EQUAL(20, flipperLinkChunkSize(0));
    TEST_ASSERT_EQUAL(20, flipperLinkChunkSize(2));
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_buffer_empty_readsMinusOne);
    RUN_TEST(test_buffer_highByte_isNotMistakenForEmpty);
    RUN_TEST(test_buffer_acrossWrap_keepsOrder);
    RUN_TEST(test_buffer_exactlyFull_dropsNothing);
    RUN_TEST(test_buffer_overrun_dropsOldest);
    RUN_TEST(test_buffer_clear_startsOver);
    RUN_TEST(test_chunk_followsMtu_upToFlipperCap);
    RUN_TEST(test_chunk_droppedLink_doesNotUnderflow);
    exit(UNITY_END());
}

void loop() {}
