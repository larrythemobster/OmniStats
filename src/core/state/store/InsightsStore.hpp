#pragma once

#include "core/state/StoreSnapshots.hpp"
#include "core/state/store/SnapshotStore.hpp"
#include <string>
#include <vector>

namespace stores {

    class InsightsStore : public SnapshotStore<InsightsSnapshot> {
      public:
        InsightsStore() = default;
        ~InsightsStore() = default;

        InsightsStore(const InsightsStore&) = delete;
        InsightsStore& operator=(const InsightsStore&) = delete;

        uint64_t RequestInsights(const std::string& pid);
        void PublishInsights(uint64_t requestId, std::string pid,
                             std::vector<PersonRecord> inPeople,
                             std::vector<MatchOutcome> inOutcomes,
                             std::vector<MatchMmrContext> inMmrContext,
                             std::vector<SessionRecap> inSessions,
                             std::vector<AnalyticsMatchRow> inAnalyticsMatches);

        void UpdateSessions(const std::string& pid, std::vector<SessionRecap> inSessions);

      private:
        uint64_t m_requestId = 0;
        std::string m_requestedAccount;
    };

} // namespace stores
