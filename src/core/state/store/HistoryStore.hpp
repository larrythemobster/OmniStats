#pragma once

#include "core/state/StoreSnapshots.hpp"
#include <atomic>
#include <memory>
#include <mutex>
#include <string_view>
#include <type_traits>
#include <utility>

namespace stores {

    struct HistoryData : HistorySnapshot {
        void SelectMmrOwner(const std::string& primaryId);
        void ResetSessionMmr();
    };

    class HistoryStore {
      public:
        HistoryStore();
        ~HistoryStore() = default;

        HistoryStore(const HistoryStore&) = delete;
        HistoryStore& operator=(const HistoryStore&) = delete;

        std::shared_ptr<const HistorySnapshot> GetSnapshot() const;

        template <class F>
        auto Mutate(F&& f) -> std::invoke_result_t<F, HistoryData&> {
            using Result = std::invoke_result_t<F, HistoryData&>;
            static_assert(!std::is_reference_v<Result>);
            std::lock_guard lock(m_mutex);
            if constexpr (std::is_void_v<Result>) {
                std::forward<F>(f)(m_data);
                PublishCurrentLocked();
            } else {
                Result result = std::forward<F>(f)(m_data);
                PublishCurrentLocked();
                return result;
            }
        }

        void SelectMmrOwner(const std::string& primaryId);
        void ResetSessionMmr();
        std::shared_ptr<const HistorySnapshot> ReconcilePendingRecentMatches(
            std::string_view account, const std::vector<SessionMatchSummary>& saved);
        void AddPendingRecentMatch(SessionMatchSummary match);
        void SetShowLifetimeGraph(bool show);
        void SetGraphAccount(const std::string& primaryId, bool showLifetime = false);

      private:
        void PublishCurrentLocked();
        std::mutex m_mutex;
        HistoryData m_data;
        std::atomic<std::shared_ptr<const HistorySnapshot>> m_snapshot;
    };

} // namespace stores
