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
//   - pushes from another thread corrupting or losing entries while the main loop drains;
//   - one drain() running for as long as datagrams keep arriving, so a LAN flood holds the main loop.
#include "Arduino.h"
#include "TestUtil.h"
#include <unity.h>

#include "mesh/udp/UdpRxQueue.h"
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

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
    std::atomic<bool> cancelled{false};
    std::thread producer([&] {
        for (uint32_t i = 0; i < kCount && !cancelled; i++) {
            uint8_t data[sizeof(i)];
            memcpy(data, &i, sizeof(i));
            while (!q.push(data, sizeof(data)) && !cancelled)
                std::this_thread::yield(); // full: the main loop has not drained yet
        }
    });
    // Asserted only after the join: a failed assertion longjmps out, and the producer must not outlive q.
    uint32_t expected = 0;
    bool inOrder = true;
    uint8_t out[kMaxLen];
    size_t len = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (expected < kCount && std::chrono::steady_clock::now() < deadline) {
        if (!q.pop(out, len)) {
            std::this_thread::yield();
            continue;
        }
        uint32_t value = 0;
        if (len == sizeof(value))
            memcpy(&value, out, sizeof(value));
        if (len != sizeof(value) || value != expected) {
            inOrder = false;
            break;
        }
        expected++;
    }
    cancelled = true; // a consumer that stopped early would otherwise leave the producer retrying a full queue
    producer.join();
    TEST_ASSERT_TRUE_MESSAGE(inOrder, "a datagram arrived corrupted or out of order");
    TEST_ASSERT_EQUAL_UINT32(kCount, expected);
}

void test_drain_stops_after_one_queue_full()
{
    // Each datagram handled lets another arrive, as a flood would while the main loop decodes.
    Queue q;
    uint8_t next = 0;
    for (; next < kSlots; next++)
        TEST_ASSERT_TRUE(pushByte(q, next));
    uint8_t out[kMaxLen];
    std::vector<uint8_t> handled;
    const size_t count = q.drain(out, [&](const uint8_t *data, size_t) {
        handled.push_back(data[0]);
        if (next < 3 * kSlots) // bounded, so a drain without its cap still ends
            pushByte(q, next++);
    });

    TEST_ASSERT_EQUAL_MESSAGE(kSlots, count, "one drain must stop after a queue's worth of datagrams");
    TEST_ASSERT_EQUAL(kSlots, handled.size());
    for (uint8_t i = 0; i < kSlots; i++)
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(i, handled[i], "the drain takes the oldest first");
    size_t len = 0;
    TEST_ASSERT_TRUE_MESSAGE(q.pop(out, len), "what arrived during the drain stays queued for the next poll");
    TEST_ASSERT_EQUAL_UINT8(kSlots, out[0]);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_datagrams_come_out_in_order);
    RUN_TEST(test_full_queue_refuses_newer_and_keeps_older);
    RUN_TEST(test_too_long_datagram_is_refused);
    RUN_TEST(test_pushes_from_another_thread_arrive_in_order);
    RUN_TEST(test_drain_stops_after_one_queue_full);
    exit(UNITY_END());
}

void loop() {}
