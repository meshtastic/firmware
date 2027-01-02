#pragma once

#include "concurrency/OSThread.h"
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>

/// Runs calls made on other threads on the main loop, and waits for each one. libwebsockets serves the web API on its own
/// thread, but the PhoneAPI and everything it reaches (XModem, NodeDB, the router) belong to the main loop.
class MainLoopCalls : public concurrency::OSThread
{
    friend class MainLoopCallsTestShim; // test/test_main_loop_calls reads the queue depth
  public:
    MainLoopCalls() : concurrency::OSThread("MainLoopCalls") {}

    /// Run fn on the main loop and block until it has run. Returns false, with fn never run, if the main loop does not
    /// start it within timeoutMs. A call already running is waited for. fn must own everything it touches.
    bool run(std::function<void()> fn, uint32_t timeoutMs);

  protected:
    int32_t runOnce() override;

  private:
    struct Call {
        std::function<void()> fn;
        uint64_t seq; // order of arrival; a drain runs only the calls that arrived before it began
        bool started = false;
        bool finished = false;
    };
    std::mutex lock;
    std::condition_variable finishedCv;
    std::deque<std::shared_ptr<Call>> queue;
    uint64_t nextSeq = 0;
};
