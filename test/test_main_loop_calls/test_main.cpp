// Tests for MainLoopCalls (src/platform/portduino/MainLoopCalls.cpp), which runs calls made on the web server's thread on the
// main loop for meshtasticd's REST API.
//
// Why: the REST handlers called the PhoneAPI directly from the web server's connection threads, while the main loop and other
// connections used the same PhoneAPI, XModem state and NodeDB. Two concurrent requests could swap XModem's validated
// filename between its check and its use and write outside the node's storage. MainLoopCalls moves the work onto the
// main loop, so only one thread ever touches that state.
//
// Regressions guarded if these assertions are deleted or relaxed:
//   - a call running on the calling thread instead of the main loop (the original race);
//   - a call the main loop did not reach in time running later anyway, after its handler has answered 503 and returned;
//   - a call that timed out staying queued, holding its request body or response buffer until a drain reaches it;
//   - a call the main loop already started being abandoned at the timeout, so the handler answers before the work ends;
//   - one runOnce() running calls queued while it drains, so REST clients that keep queueing hold the main loop;
//   - the same through a call that times out mid-drain: counting the calls present at the start, rather than cutting
//     off by arrival, let a later arrival take the timed-out call's place in that drain.
//
// Completion is read in the handler the moment run() returns: by the time the test thread looks, pumpUntil() has sat
// in runOnce() until the call ended, so a run() that returned early would go unnoticed.
#include "Arduino.h"
#include "TestUtil.h"
#include <unity.h>

#include "platform/portduino/MainLoopCalls.h"
#include <atomic>
#include <chrono>
#include <thread>

class MainLoopCallsTestShim : public MainLoopCalls
{
  public:
    using MainLoopCalls::runOnce;
    size_t queued()
    {
        std::lock_guard<std::mutex> guard(lock);
        return queue.size();
    }
};

namespace
{
/// Spin until done says stop, or give up after limitMs.
template <typename Done> bool waitFor(Done done, int limitMs = 5000)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(limitMs);
    while (!done() && std::chrono::steady_clock::now() < end)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return done();
}

/// Pump the main loop until done says stop, or give up after limitMs.
template <typename Done> void pumpUntil(MainLoopCallsTestShim &calls, Done done, int limitMs = 5000)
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
    static MainLoopCallsTestShim calls; // static: an OSThread, and a failed assert longjmps past its destructor
    const auto mainLoop = std::this_thread::get_id();
    std::thread::id ranOn;
    std::atomic<bool> finished{false};
    std::atomic<bool> returned{false};
    bool ok = false;
    bool finishedAtReturn = false;

    std::thread handler([&] {
        ok = calls.run(
            [&] {
                ranOn = std::this_thread::get_id();
                finished = true;
            },
            2000);
        finishedAtReturn = finished.load();
        returned = true;
    });
    pumpUntil(calls, [&] { return returned.load(); });
    handler.join();

    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_TRUE_MESSAGE(finishedAtReturn, "run() must not return before the call has run");
    TEST_ASSERT_TRUE_MESSAGE(ranOn == mainLoop, "the call must run on the thread that runs the main loop");
}

void test_call_not_reached_in_time_never_runs()
{
    static MainLoopCallsTestShim calls;
    std::atomic<bool> ran{false};
    bool ok = true;
    bool ranAtReturn = true;
    auto captured = std::make_shared<int>(0); // stands in for a request body the call owns

    std::thread handler([&, captured] {
        ok = calls.run([&ran, captured] { ran = true; }, 50);
        ranAtReturn = ran.load();
    });
    handler.join(); // nothing pumps the main loop meanwhile
    TEST_ASSERT_FALSE(ok);
    TEST_ASSERT_FALSE_MESSAGE(ranAtReturn, "a call the main loop never reached cannot have run");
    TEST_ASSERT_EQUAL_MESSAGE(0, calls.queued(), "a call that timed out must leave the queue at once");
    TEST_ASSERT_EQUAL_MESSAGE(1, captured.use_count(), "a call that timed out must release what it captured");

    calls.runOnce(); // the main loop gets there after the handler gave up
    TEST_ASSERT_FALSE_MESSAGE(ran.load(), "an abandoned call must not run once the handler has answered");
}

void test_call_already_running_is_waited_for()
{
    static MainLoopCallsTestShim calls;
    std::atomic<bool> finished{false};
    std::atomic<bool> returned{false};
    bool ok = false;
    bool finishedAtReturn = false;

    std::thread handler([&] {
        ok = calls.run(
            [&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(600)); // longer than the timeout below
                finished = true;
            },
            200);
        finishedAtReturn = finished.load();
        returned = true;
    });
    pumpUntil(calls, [&] { return returned.load(); });
    handler.join();

    TEST_ASSERT_TRUE_MESSAGE(ok, "a started call must not be reported as abandoned");
    TEST_ASSERT_TRUE_MESSAGE(finishedAtReturn, "the handler must not return before the call finished");
}

void test_call_queued_during_a_drain_waits_for_the_next_one()
{
    static MainLoopCallsTestShim calls;
    std::atomic<bool> secondRan{false};
    std::thread second;

    std::thread first([&] {
        calls.run(
            [&] {
                // On the main loop, mid-drain: another handler queues a call, as a REST client would.
                second = std::thread([&] { calls.run([&] { secondRan = true; }, 5000); });
                waitFor([&] { return calls.queued() == 1; });
            },
            5000);
    });
    const bool firstQueued = waitFor([&] { return calls.queued() == 1; });
    calls.runOnce();
    const bool secondRanInFirstDrain = secondRan.load();
    calls.runOnce();
    const bool secondRanInNextDrain = secondRan.load();
    first.join();
    second.join();

    TEST_ASSERT_TRUE(firstQueued);
    TEST_ASSERT_FALSE_MESSAGE(secondRanInFirstDrain, "a drain must stop at the calls queued when it started");
    TEST_ASSERT_TRUE_MESSAGE(secondRanInNextDrain, "the call left queued runs on the next pass");
}

void test_call_timing_out_mid_drain_does_not_admit_a_later_one()
{
    static MainLoopCallsTestShim calls;
    std::atomic<bool> laterRan{false};
    std::atomic<bool> slowReturned{false};
    std::thread later;

    std::thread first([&] {
        calls.run(
            [&] {
                // Mid-drain: the second call times out and leaves the queue, then a third one arrives.
                waitFor([&] { return slowReturned.load(); });
                later = std::thread([&] { calls.run([&] { laterRan = true; }, 5000); });
                waitFor([&] { return calls.queued() == 1; });
            },
            5000);
    });
    waitFor([&] { return calls.queued() == 1; });
    std::thread slow([&] {
        calls.run([] {}, 300);
        slowReturned = true;
    });
    const bool bothQueued = waitFor([&] { return calls.queued() == 2; });
    calls.runOnce();
    const bool laterRanInFirstDrain = laterRan.load();
    calls.runOnce();
    const bool laterRanInNextDrain = laterRan.load();
    first.join();
    slow.join();
    later.join();

    TEST_ASSERT_TRUE(bothQueued);
    TEST_ASSERT_FALSE_MESSAGE(laterRanInFirstDrain, "a call arriving mid-drain must wait even when one timed out");
    TEST_ASSERT_TRUE_MESSAGE(laterRanInNextDrain, "the call left queued runs on the next pass");
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_call_from_another_thread_runs_on_the_main_loop);
    RUN_TEST(test_call_not_reached_in_time_never_runs);
    RUN_TEST(test_call_already_running_is_waited_for);
    RUN_TEST(test_call_queued_during_a_drain_waits_for_the_next_one);
    RUN_TEST(test_call_timing_out_mid_drain_does_not_admit_a_later_one);
    exit(UNITY_END());
}

void loop() {}
