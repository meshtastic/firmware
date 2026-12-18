#include "MainLoopCalls.h"
#include <chrono>

// How often the main loop looks for calls: the latency a web request adds.
static constexpr int32_t POLL_INTERVAL_MS = 10;

bool MainLoopCalls::run(std::function<void()> fn, uint32_t timeoutMs)
{
    auto call = std::make_shared<Call>();
    call->fn = std::move(fn);
    std::unique_lock<std::mutex> guard(lock);
    queue.push_back(call);
    if (finishedCv.wait_for(guard, std::chrono::milliseconds(timeoutMs), [&] { return call->finished; }))
        return true;
    if (call->started) {
        finishedCv.wait(guard, [&] { return call->finished; });
        return true;
    }
    call->abandoned = true; // runOnce() drops it unrun
    return false;
}

int32_t MainLoopCalls::runOnce()
{
    for (;;) {
        std::shared_ptr<Call> call;
        {
            std::lock_guard<std::mutex> guard(lock);
            while (!queue.empty() && queue.front()->abandoned)
                queue.pop_front();
            if (queue.empty())
                break;
            call = queue.front();
            queue.pop_front();
            call->started = true;
        }
        call->fn();
        {
            std::lock_guard<std::mutex> guard(lock);
            call->finished = true;
        }
        finishedCv.notify_all();
    }
    return POLL_INTERVAL_MS;
}
