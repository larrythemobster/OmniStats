#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>

class WorkQueue {
  public:
    WorkQueue();
    ~WorkQueue();

    using Clock = std::chrono::steady_clock;
    void SetPeriodicTask(Clock::duration interval, std::function<void()> task,
                         std::function<Clock::time_point()> now = Clock::now);

    bool Enqueue(std::function<void()> job, bool critical = false);
    // Wait for queued, running and currently due jobs. Call from outside the worker.
    void Drain();
    // Reject new external jobs and finish queued work before returning.
    void Stop();

  private:
    bool PeriodicTaskDue() const;
    std::function<void()> m_periodicTask;
    std::function<Clock::time_point()> m_now;
    Clock::duration m_periodicInterval{};
    Clock::time_point m_nextRun{};
    std::queue<std::function<void()>> m_jobs;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::condition_variable m_drained;
    std::jthread m_worker;
    std::thread::id m_workerId;
    bool m_stop = false;
    bool m_active = false;
};
