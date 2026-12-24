#pragma once

#include <atomic>

// The worker only reports init's result. The main task owns setup, timeout and teardown.
class NimbleStartup
{
    enum class State { Idle, Waiting, Ready, Failed, TimedOut };
    std::atomic<State> state{State::Idle};

  public:
    bool begin()
    {
        State expected = State::Idle;
        return state.compare_exchange_strong(expected, State::Waiting);
    }

    bool waiting() const { return state.load() == State::Waiting; }

    void complete(bool success)
    {
        State expected = State::Waiting;
        state.compare_exchange_strong(expected, success ? State::Ready : State::Failed);
    }

    bool finish()
    {
        State expected = State::Waiting;
        if (state.compare_exchange_strong(expected, State::TimedOut))
            return false;
        expected = State::Ready;
        return state.compare_exchange_strong(expected, State::Idle);
    }

    bool canRelease() const
    {
        const auto current = state.load();
        return current == State::Idle || current == State::Failed;
    }
};
