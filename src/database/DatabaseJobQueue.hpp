#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>

namespace database {

    class DatabaseJobQueue {
      public:
        enum class Priority { Critical,
                              Normal,
                              Coalescable };

        DatabaseJobQueue();
        ~DatabaseJobQueue();
        DatabaseJobQueue(const DatabaseJobQueue&) = delete;
        DatabaseJobQueue& operator=(const DatabaseJobQueue&) = delete;

        [[nodiscard]] bool Enqueue(std::function<void()> job, Priority priority = Priority::Normal, std::string coalesceKey = {});
        void ScheduleRetry(std::chrono::steady_clock::duration delay, std::function<void()> retry);
        void StopAndDrain(std::chrono::steady_clock::duration warningAfter = std::chrono::seconds(10));
        void SuppressRefreshes() {
            m_suppressRefreshes.store(true, std::memory_order_relaxed);
        }
        bool RefreshesSuppressed() const {
            return m_suppressRefreshes.load(std::memory_order_relaxed);
        }

      private:
        struct Job {
            std::function<void()> run;
            std::string coalesceKey;
        };

        void Run();

        std::deque<Job> m_critical;
        std::deque<Job> m_normal;
        std::unordered_set<std::string> m_pendingKeys;
        std::mutex m_mutex;
        std::condition_variable m_cv;
        bool m_stopping = false;
        bool m_drained = false;
        bool m_finalRetry = false;
        std::chrono::steady_clock::time_point m_retryAt;
        std::function<void()> m_retry;
        std::atomic<bool> m_suppressRefreshes{false};
        std::jthread m_worker;
    };

} // namespace database
