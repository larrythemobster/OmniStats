#pragma once

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

template <class Predicate>
bool WaitForTestCondition(Predicate predicate) {
    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    do {
        if (predicate()) return true;
        std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return predicate();
}

class TestReleaseGate {
  public:
    void Wait() const {
        // The worker can still be waking when the test releases and destroys the gate.
        const auto state = m_state;
        std::unique_lock lock(state->mutex);
        state->timedOut = !state->wake.wait_for(lock, std::chrono::seconds(10), [&] { return state->released; });
    }

    [[nodiscard]] bool Release() const {
        std::lock_guard lock(m_state->mutex);
        m_state->released = true;
        m_state->wake.notify_one();
        return !m_state->timedOut;
    }

  private:
    struct State {
        std::mutex mutex;
        std::condition_variable wake;
        bool released = false;
        bool timedOut = false;
    };

    std::shared_ptr<State> m_state = std::make_shared<State>();
};
