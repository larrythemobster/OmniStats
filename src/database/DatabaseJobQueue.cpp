#include "DatabaseJobQueue.hpp"

#include <iostream>
#include <utility>

namespace database {

    DatabaseJobQueue::DatabaseJobQueue() : m_worker([this] { Run(); }) {}

    DatabaseJobQueue::~DatabaseJobQueue() {
        StopAndDrain();
    }

    bool DatabaseJobQueue::Enqueue(std::function<void()> job, Priority priority, std::string coalesceKey) {
        {
            std::lock_guard lock(m_mutex);
            if (m_stopping) {
                std::cerr << "[Database] Rejecting job during shutdown.\n";
                return false;
            }

            if (priority != Priority::Coalescable) coalesceKey.clear();
            if (!coalesceKey.empty() && m_pendingKeys.contains(coalesceKey)) return true;

            if (m_critical.size() + m_normal.size() > 100) {
                if (priority != Priority::Critical) {
                    std::cerr << "[Database] Queue full! Dropping non-critical job.\n";
                    return false;
                }
                std::cerr << "[Database] Queue full, preserving critical job.\n";
            }

            if (!coalesceKey.empty()) m_pendingKeys.insert(coalesceKey);
            auto& queue = priority == Priority::Critical ? m_critical : m_normal;
            queue.push_back({std::move(job), std::move(coalesceKey)});
        }
        m_cv.notify_one();
        return true;
    }

    void DatabaseJobQueue::ScheduleRetry(std::chrono::steady_clock::duration delay, std::function<void()> retry) {
        {
            std::lock_guard lock(m_mutex);
            if (m_finalRetry || m_drained) return;
            m_retryAt = std::chrono::steady_clock::now() + delay;
            m_retry = std::move(retry);
        }
        m_cv.notify_one();
    }

    void DatabaseJobQueue::Run() {
        while (true) {
            Job job;
            {
                std::unique_lock lock(m_mutex);
                while (!m_stopping && m_critical.empty() && m_normal.empty()) {
                    if (!m_retry) {
                        m_cv.wait(lock);
                    } else if (const auto deadline = m_retryAt; std::chrono::steady_clock::now() < deadline) {
                        m_cv.wait_until(lock, deadline);
                    } else {
                        break;
                    }
                }

                const bool idle = m_critical.empty() && m_normal.empty();
                if (m_retry && (m_stopping ? idle : std::chrono::steady_clock::now() >= m_retryAt)) {
                    m_finalRetry = m_stopping;
                    job.run = std::exchange(m_retry, {});
                } else if (idle) {
                    m_drained = true;
                    m_cv.notify_all();
                    return;
                } else {
                    auto& queue = m_critical.empty() ? m_normal : m_critical;
                    job = std::move(queue.front());
                    queue.pop_front();
                    // release before running so a request during execution can queue a fresh job
                    if (!job.coalesceKey.empty()) m_pendingKeys.erase(job.coalesceKey);
                }
            }
            try {
                job.run();
            } catch (const std::exception& e) {
                std::cerr << "[Database] Job exception: " << e.what() << "\n";
            } catch (...) {
                std::cerr << "[Database] Job exception: unknown\n";
            }
        }
    }

    void DatabaseJobQueue::StopAndDrain(std::chrono::steady_clock::duration warningAfter) {
        if (!m_worker.joinable()) return;
        {
            std::unique_lock lock(m_mutex);
            m_stopping = true;
            m_cv.notify_all();
            if (!m_cv.wait_for(lock, warningAfter, [this] { return m_drained; })) {
                std::cerr << "[Database] Writer is still draining after "
                          << std::chrono::duration_cast<std::chrono::milliseconds>(warningAfter).count() << " ms.\n";
            }
        }
        m_worker.join();
    }

} // namespace database
