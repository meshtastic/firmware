#include "MainLoopCalls.h"
#include <algorithm>
#include <chrono>

// How often the main loop looks for calls: the latency a web request adds.
static constexpr int32_t POLL_INTERVAL_MS = 10;

bool MainLoopCalls::run(std::function<void()> fn, uint32_t timeoutMs)
{
    auto call = std::make_shared<Call>();
    call->fn = std::move(fn);
    std::unique_lock<std::mutex> guard(lock);
    call->seq = nextSeq++;
    queue.push_back(call);
    if (finishedCv.wait_for(guard, std::chrono::milliseconds(timeoutMs), [&] { return call->finished; }))
        return true;
    if (call->started) {
        finishedCv.wait(guard, [&] { return call->finished; });
        return true;
    }
    // Never started, so still queued: drop it now, releasing what fn captured, rather than when a drain reaches it.
    queue.erase(std::find(queue.begin(), queue.end(), call));
    return false;
}

int32_t MainLoopCalls::runOnce()
{
    // Only the calls queued before this drain: handlers queueing faster than the calls run would otherwise hold the loop.
    // A cutoff, not a count, since a timed-out call leaves the queue mid-drain and a count would admit a later arrival.
    uint64_t cutoff;
    {
        std::lock_guard<std::mutex> guard(lock);
        cutoff = nextSeq;
    }
    for (;;) {
        std::shared_ptr<Call> call;
        {
            std::lock_guard<std::mutex> guard(lock);
            if (queue.empty() || queue.front()->seq >= cutoff)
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
