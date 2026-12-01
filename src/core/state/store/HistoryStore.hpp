#pragma once

#include "core/state/StoreSnapshots.hpp"
#include <atomic>
#include <memory>
#include <mutex>
#include <type_traits>
#include <utility>

namespace stores {

    struct HistoryData : HistorySnapshot {
        void SelectMmrOwner(const std::string& primaryId);
        void ResetSessionMmr();
        void InvalidateLifetimeMmr();
        void InvalidateRecentMatches(bool loaded = false);

        uint64_t recentRequestId = 0;
        std::string recentAccount;
        int recentLimit = 0;
        bool recentSelectionSet = false;

        uint64_t lifetimeRequestId = 0;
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
        uint64_t RequestLifetimeMmr(const std::string& account, const std::string& playlist);
        std::optional<uint64_t> LifetimeMmrRefreshRequest(const std::string& account, const std::string& playlist);
        void PublishLifetimeMmr(uint64_t requestId, std::vector<int64_t> x, std::vector<float> y, std::vector<bool> estimated = {});
        uint64_t RequestRecentMatches(const std::string& account, int limit);
        std::optional<uint64_t> RecentMatchesRefreshRequest(const std::string& account, int limit, bool activeAccount = false);
        void PublishRecentMatches(uint64_t requestId, std::vector<SessionMatchSummary> matches);
        void AddPendingRecentMatch(SessionMatchSummary match);
        void SetShowLifetimeGraph(bool show);
        void SetGraphAccount(const std::string& primaryId, bool showLifetime = false);

      private:
        void PublishCurrentLocked();
        uint64_t RequestRecentMatchesLocked(const std::string& account, int limit);
        uint64_t RequestLifetimeMmrLocked(const std::string& account, const std::string& playlist);
        std::mutex m_mutex;
        HistoryData m_data;
        std::atomic<std::shared_ptr<const HistorySnapshot>> m_snapshot;
    };

} // namespace stores
