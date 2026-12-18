// Tests for UdpRxQueue (src/mesh/udp/UdpRxQueue.h), the handoff between the UDP receive task and the main loop in
// UdpMulticastHandler.
//
// Why: the UDP receive callback runs on its own thread (libuv's on meshtasticd, async_udp on ESP32). It used to decode
// the datagram and call Router::enqueueReceivedMessage() there, racing the main loop on the router's unlocked receive
// queue and the packet pool; on meshtasticd a LAN host could crash the daemon with a double free. The callback now
// only pushes the raw datagram here, and the main loop pops it.
//
// Regressions guarded if these assertions are deleted or relaxed:
//   - datagrams reordered or lost on the way to the main loop;
//   - a full queue overwriting datagrams it already holds instead of refusing the new one;
//   - a datagram longer than a slot written past it;
//   - pushes from another thread corrupting or losing entries while the main loop drains.
#include "Arduino.h"
#include "TestUtil.h"
#include <unity.h>

#include "mesh/udp/UdpRxQueue.h"
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>

namespace
{
constexpr size_t kSlots = 4;
constexpr size_t kMaxLen = 16;
using Queue = UdpRxQueue<kSlots, kMaxLen>;

bool pushByte(Queue &q, uint8_t value, size_t len = 3)
{
    uint8_t data[kMaxLen];
    memset(data, value, len);
    return q.push(data, len);
}
} // namespace

void setUp(void) {}
void tearDown(void) {}

void test_datagrams_come_out_in_order()
{
    Queue q;
    TEST_ASSERT_TRUE(pushByte(q, 1, 2));
    TEST_ASSERT_TRUE(pushByte(q, 2, 5));
    uint8_t out[kMaxLen];
    size_t len = 0;
    TEST_ASSERT_TRUE(q.pop(out, len));
    TEST_ASSERT_EQUAL(2, len);
    TEST_ASSERT_EQUAL_UINT8(1, out[0]);
    TEST_ASSERT_TRUE(q.pop(out, len));
    TEST_ASSERT_EQUAL(5, len);
    TEST_ASSERT_EQUAL_UINT8(2, out[4]);
    TEST_ASSERT_FALSE(q.pop(out, len));
}

void test_full_queue_refuses_newer_and_keeps_older()
{
    Queue q;
    for (uint8_t i = 0; i < kSlots; i++)
        TEST_ASSERT_TRUE(pushByte(q, i));
    TEST_ASSERT_FALSE_MESSAGE(pushByte(q, 99), "a full queue must refuse the new datagram");
    uint8_t out[kMaxLen];
    size_t len = 0;
    for (uint8_t i = 0; i < kSlots; i++) {
        TEST_ASSERT_TRUE(q.pop(out, len));
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(i, out[0], "the datagrams already held must come out unchanged");
    }
    TEST_ASSERT_FALSE(q.pop(out, len));
}

void test_too_long_datagram_is_refused()
{
    Queue q;
    uint8_t big[kMaxLen + 1] = {};
    TEST_ASSERT_FALSE(q.push(big, sizeof(big)));
    uint8_t out[kMaxLen];
    size_t len = 0;
    TEST_ASSERT_FALSE_MESSAGE(q.pop(out, len), "a refused datagram must not be queued");
}

void test_pushes_from_another_thread_arrive_in_order()
{
    Queue q;
    constexpr uint32_t kCount = 1000;
    std::thread producer([&] {
        for (uint32_t i = 0; i < kCount; i++) {
            uint8_t data[sizeof(i)];
            memcpy(data, &i, sizeof(i));
            while (!q.push(data, sizeof(data)))
                std::this_thread::yield(); // full: the main loop has not drained yet
        }
    });
    uint32_t expected = 0;
    uint8_t out[kMaxLen];
    size_t len = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (expected < kCount && std::chrono::steady_clock::now() < deadline) {
        if (!q.pop(out, len)) {
            std::this_thread::yield();
            continue;
        }
        uint32_t value = 0;
        TEST_ASSERT_EQUAL(sizeof(value), len);
        memcpy(&value, out, sizeof(value));
        TEST_ASSERT_EQUAL_UINT32(expected, value);
        expected++;
    }
    producer.join();
    TEST_ASSERT_EQUAL_UINT32(kCount, expected);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_datagrams_come_out_in_order);
    RUN_TEST(test_full_queue_refuses_newer_and_keeps_older);
    RUN_TEST(test_too_long_datagram_is_refused);
    RUN_TEST(test_pushes_from_another_thread_arrive_in_order);
    exit(UNITY_END());
}

void loop() {}
