#pragma once

#include "HistoryReadTypes.hpp"
#include "ReadModel.hpp"
#include <array>
#include <mutex>

namespace database {
    struct HistoryOverlayInput {
        struct Capture {
            std::string_view matchGuid;
            std::string_view myPrimaryId;
            int64_t endedAtUnixMs;
            int playlistId;
            bool validResult;
            int myTeam;
            int winnerTeam;
            std::array<int, 2> score;
            bool resultPending;
            const std::optional<repository::MatchRatingAttribution>& localRating;
        };
        struct Voided {
            std::string_view account;
            std::string_view matchGuid;
            int64_t endedAtUnixMs;
        };
        struct Rating {
            std::string_view account;
            std::string_view matchGuid;
            const repository::MatchRatingAttribution& attribution;
            int64_t endedAtUnixMs;
            std::optional<bool> confirmedWin;
            std::optional<bool> outcome;
        };
        std::vector<Capture> captures;
        std::optional<Voided> voided;
        std::vector<Rating> ratings;
    };

    class AcceptedHistoryOverlay {
      public:
        void Accept(const HistoryOverlayInput& input);
        ReadSnapshot<std::vector<SessionMatchSummary>> Recent(RecentMatchesKey::View key, const ReadSnapshot<std::vector<SessionMatchSummary>>& saved);
        ReadSnapshot<LifetimeMmrSeries> Lifetime(LifetimeMmrKey::View key, const ReadSnapshot<LifetimeMmrSeries>& saved);
        void Clear();

      private:
        struct HistoryFact {
            std::string account;
            std::string guid;
            std::optional<SessionMatchSummary> capture;
            std::optional<bool> win;
            std::optional<database::repository::MatchRatingAttribution> rating;
            bool voided = false;
            std::string key;
            int64_t endedAtUnixMs = 0;
        };
        std::mutex m_historyOverlayMutex;
        // Retain accepted facts even after failed writes until saved publication catches up, account changes, deletion or the display cap.
        std::vector<HistoryFact> m_recentFacts;
        std::vector<HistoryFact> m_lifetimeFacts;
        uint64_t m_recentFactRevision = 0;
        uint64_t m_recentProjectedFactRevision = 0;
        uint64_t m_recentSavedRevision = 0;
        std::optional<RecentMatchesKey> m_recentProjectionKey;
        database::ReadSnapshot<std::vector<SessionMatchSummary>> m_recentProjection;
        uint64_t m_lifetimeFactRevision = 0;
        uint64_t m_lifetimeProjectedFactRevision = 0;
        uint64_t m_lifetimeSavedRevision = 0;
        std::optional<LifetimeMmrKey> m_lifetimeProjectionKey;
        database::ReadSnapshot<LifetimeMmrSeries> m_lifetimeProjection;
    };
}
