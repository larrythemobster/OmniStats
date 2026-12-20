#pragma once

#include "DatabaseJobQueue.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace database {

    enum class ReadState { Idle,
                           Loading,
                           Ready,
                           Failed };

    template <class Value>
    struct ReadSnapshot {
        ReadState state = ReadState::Idle;
        uint64_t revision = 0;
        std::shared_ptr<const Value> value;
    };

    // The owner drains the queue before destroying its slots.
    template <class Key, class Value>
    class ReadModel {
      public:
        using Clock = std::chrono::steady_clock;
        using Snapshot = ReadSnapshot<Value>;

        ReadModel(DatabaseJobQueue& queue, std::string kind, std::function<Value(const Key&)> load,
                  Clock::time_point (*now)() noexcept = Clock::now)
            : m_queue(queue), m_kind(std::move(kind)), m_load(std::move(load)), m_now(now) {}

        template <class Lookup = Key>
        Snapshot Use(const Lookup& key) {
            std::lock_guard lock(m_mutex);
            if (!m_key || !(*m_key == key)) {
                m_key.emplace(key);
                ResetAndLoad();
            } else if (m_snapshot.state == ReadState::Failed && m_now() >= m_retryAt) {
                QueueLoad();
            }
            return m_snapshot;
        }

        void Clear() {
            std::lock_guard lock(m_mutex);
            ++m_requestToken;
            m_key.reset();
            m_pending = false;
            m_failures = 0;
            m_snapshot = {};
        }

        void DiscardAndRefresh() {
            std::lock_guard lock(m_mutex);
            if (m_key) ResetAndLoad();
        }

        Snapshot Read() const {
            std::lock_guard lock(m_mutex);
            return m_snapshot;
        }

        std::optional<Key> ObservedKey() const {
            std::lock_guard lock(m_mutex);
            return m_key;
        }

        template <class Lookup = Key>
        void Invalidate(const Lookup& key) {
            if (m_queue.RefreshesSuppressed()) return;
            std::lock_guard lock(m_mutex);
            if (m_key && *m_key == key) InvalidateObserved();
        }

        void InvalidateAll() {
            if (m_queue.RefreshesSuppressed()) return;
            std::lock_guard lock(m_mutex);
            if (m_key) InvalidateObserved();
        }

      private:
        void ResetAndLoad() {
            ++m_requestToken;
            m_failures = 0;
            m_snapshot.value.reset();
            QueueLoad();
        }

        void InvalidateObserved() {
            ++m_requestToken;
            if (m_snapshot.state == ReadState::Loading)
                EnqueueLoad();
            else
                QueueLoad();
        }

        void QueueLoad() {
            m_snapshot.state = ReadState::Loading;
            ++m_snapshot.revision;
            EnqueueLoad();
        }

        void EnqueueLoad() {
            m_pending = m_queue.Enqueue([this] { Run(); }, DatabaseJobQueue::Priority::Coalescable, m_kind);
            if (!m_pending) Fail();
        }

        void Run() {
            std::unique_lock lock(m_mutex);
            if (!m_pending) return;
            m_pending = false;
            const Key key = *m_key;
            const uint64_t token = m_requestToken;
            lock.unlock();

            std::shared_ptr<const Value> value;
            try {
                value = std::make_shared<const Value>(m_load(key));
            } catch (...) {
                lock.lock();
                if (token == m_requestToken) Fail();
                throw;
            }

            lock.lock();
            if (token != m_requestToken) return;
            m_failures = 0;
            m_snapshot.value = std::move(value);
            m_snapshot.state = ReadState::Ready;
            ++m_snapshot.revision;
        }

        void Fail() {
            m_snapshot.state = ReadState::Failed;
            ++m_snapshot.revision;
            const auto delay = std::chrono::milliseconds(250) * (1 << (std::min)(m_failures, 7u));
            m_retryAt = m_now() + (std::min)(delay, std::chrono::milliseconds(30000));
            ++m_failures;
        }

        DatabaseJobQueue& m_queue;
        const std::string m_kind;
        const std::function<Value(const Key&)> m_load;
        Clock::time_point (*const m_now)() noexcept;
        mutable std::mutex m_mutex;
        std::optional<Key> m_key;
        uint64_t m_requestToken = 0;
        bool m_pending = false;
        Snapshot m_snapshot;
        Clock::time_point m_retryAt{};
        unsigned m_failures = 0;
    };

} // namespace database
