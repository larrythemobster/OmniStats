#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include "core/effects/SideEffects.hpp"

namespace database {
    struct HistoryOverlayInput;
}
// The input borrows from effects and must be consumed before effects are moved.
database::HistoryOverlayInput HistoryOverlayInputFromEffects(const SideEffects& effects);

class DatabaseManager;
class DiscordManager;
class MmrService;
class AccountManagerService;
class SessionState;

struct WorkTiming {
    size_t count;
    std::chrono::nanoseconds total;
    std::chrono::nanoseconds max;
};

// One worker records times; diagnostics can read them concurrently.
class WorkTimer {
  public:
    void Add(std::chrono::steady_clock::duration elapsed) {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
        m_total.fetch_add(ns, std::memory_order_relaxed);
        if (ns > m_max.load(std::memory_order_relaxed)) m_max.store(ns, std::memory_order_relaxed);
        m_count.fetch_add(1, std::memory_order_relaxed);
    }

    WorkTiming Read() const {
        return {m_count.load(std::memory_order_relaxed), std::chrono::nanoseconds(m_total.load(std::memory_order_relaxed)),
                std::chrono::nanoseconds(m_max.load(std::memory_order_relaxed))};
    }

  private:
    std::atomic<size_t> m_count{0};
    std::atomic<int64_t> m_total{0};
    std::atomic<int64_t> m_max{0};
};

class EffectRouter {
  public:
    enum Effect : size_t {
        PersistIdentity,
        ObserveAccount,
        Discord,
        FetchRanks,
        SaveSession,
        SaveMatch,
        SaveProvisional,
        UpdateSession,
        UpdateRatings,
        FetchPostMatchRank,
        RetryPostMatchRank,
        FetchEncounters,
        EffectCount
    };
    using Timings = std::array<WorkTimer, EffectCount>;

    static void Route(SideEffects&& effects,
                      const std::shared_ptr<DatabaseManager>& dbManager,
                      const std::shared_ptr<DiscordManager>& discordManager,
                      const std::shared_ptr<MmrService>& mmrFetcher,
                      const std::shared_ptr<AccountManagerService>& accountManager = {},
                      const std::shared_ptr<SessionState>& sessionState = {},
                      bool draining = false,
                      Timings* timings = nullptr);
};
