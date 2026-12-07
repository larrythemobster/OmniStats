#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>

namespace ShutdownJoin {
    using Clock = std::chrono::steady_clock;
    inline thread_local auto shutdownDeadline = Clock::time_point::max();

    class Budget {
      public:
        explicit Budget(Clock::duration duration) noexcept
            : m_previous(shutdownDeadline) {
            shutdownDeadline = (std::min)(m_previous, Clock::now() + duration);
        }
        ~Budget() {
            shutdownDeadline = m_previous;
        }
        Budget(const Budget&) = delete;
        Budget& operator=(const Budget&) = delete;

      private:
        Clock::time_point m_previous;
    };

    inline Clock::time_point Deadline() noexcept {
        return (std::min)(shutdownDeadline, Clock::now() + std::chrono::seconds(2));
    }

    bool WaitForThread(void* handle, Clock::time_point deadline);
    void ReportDetach(const char* name, const std::atomic<const char*>* detail);
    bool AnyDetached();

    template <class Thread>
    bool JoinUntil(Thread& thread, Clock::time_point deadline, const char* name,
                   const std::atomic<const char*>* detail = nullptr) {
        if (!thread.joinable()) return true;
        if (WaitForThread(thread.native_handle(), deadline)) {
            thread.join();
            return true;
        }
        ReportDetach(name, detail);
        thread.detach();
        return false;
    }
}
