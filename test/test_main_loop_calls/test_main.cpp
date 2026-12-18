// Tests for MainLoopCalls (src/platform/portduino/MainLoopCalls.cpp), which runs calls made on ulfius's threads on the
// main loop for meshtasticd's REST API.
//
// Why: the REST handlers called the PhoneAPI directly from ulfius's connection threads, while the main loop and other
// connections used the same PhoneAPI, XModem state and NodeDB. Two concurrent requests could swap XModem's validated
// filename between its check and its use and write outside the node's storage. MainLoopCalls moves the work onto the
// main loop, so only one thread ever touches that state.
//
// Regressions guarded if these assertions are deleted or relaxed:
//   - a call running on the calling thread instead of the main loop (the original race);
//   - a call the main loop did not reach in time running later anyway, after its handler has answered 503 and returned;
//   - a call the main loop already started being abandoned at the timeout, so the handler answers before the work ends.
#include "Arduino.h"
#include "TestUtil.h"
#include <unity.h>

#include "platform/portduino/MainLoopCalls.h"
#include <atomic>
#include <chrono>
#include <thread>

namespace
{
class MainLoopCallsShim : public MainLoopCalls
{
  public:
    using MainLoopCalls::runOnce;
};

/// Pump the main loop until done says stop, or give up after limitMs.
template <typename Done> void pumpUntil(MainLoopCallsShim &calls, Done done, int limitMs = 5000)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(limitMs);
    while (!done() && std::chrono::steady_clock::now() < end) {
        calls.runOnce();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
} // namespace

void setUp(void) {}
void tearDown(void) {}

void test_call_from_another_thread_runs_on_the_main_loop()
{
    MainLoopCallsShim calls;
    const auto mainLoop = std::this_thread::get_id();
    std::thread::id ranOn;
    std::atomic<bool> returned{false};
    bool ok = false;

    std::thread handler([&] {
        ok = calls.run([&] { ranOn = std::this_thread::get_id(); }, 2000);
        returned = true;
    });
    pumpUntil(calls, [&] { return returned.load(); });
    handler.join();

    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_TRUE_MESSAGE(ranOn == mainLoop, "the call must run on the thread that runs the main loop");
}

void test_call_not_reached_in_time_never_runs()
{
    MainLoopCallsShim calls;
    std::atomic<bool> ran{false};
    bool ok = true;

    std::thread handler([&] { ok = calls.run([&] { ran = true; }, 50); });
    handler.join(); // nothing pumps the main loop meanwhile
    TEST_ASSERT_FALSE(ok);

    calls.runOnce(); // the main loop gets there after the handler gave up
    TEST_ASSERT_FALSE_MESSAGE(ran.load(), "an abandoned call must not run once the handler has answered");
}

void test_call_already_running_is_waited_for()
{
    MainLoopCallsShim calls;
    std::atomic<bool> finished{false};
    std::atomic<bool> returned{false};
    bool ok = false;

    std::thread handler([&] {
        ok = calls.run(
            [&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(600)); // longer than the timeout below
                finished = true;
            },
            200);
        returned = true;
    });
    pumpUntil(calls, [&] { return returned.load(); });
    handler.join();

    TEST_ASSERT_TRUE_MESSAGE(ok, "a started call must not be reported as abandoned");
    TEST_ASSERT_TRUE_MESSAGE(finished.load(), "the handler must not return before the call finished");
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_call_from_another_thread_runs_on_the_main_loop);
    RUN_TEST(test_call_not_reached_in_time_never_runs);
    RUN_TEST(test_call_already_running_is_waited_for);
    exit(UNITY_END());
}

void loop() {}
