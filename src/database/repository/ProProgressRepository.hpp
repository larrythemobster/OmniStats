#pragma once

#include "core/pro/ProProgress.hpp"
#include "database/sqlite/Connection.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace database::repository {

    class ProProgressRepository {
      public:
        // Replaces the saved report for the same account, playlist and session.
        static bool SaveCoachingReport(sqlite::Connection& db, const ProProgress::CoachingReport& report);
        // Newest session first.
        static std::vector<ProProgress::CoachingReport> ListCoachingReports(sqlite::Connection& db, const std::string& account,
                                                                            int playlistId, int limit, int64_t sinceUnix = 0);

        // Fails while the account already has an active challenge.
        static std::optional<int64_t> StartChallenge(sqlite::Connection& db, const ProProgress::Challenge& challenge);
        static std::optional<ProProgress::Challenge> GetActiveChallenge(sqlite::Connection& db, const std::string& account);
        // Newest first.
        static std::vector<ProProgress::Challenge> ListChallenges(sqlite::Connection& db, const std::string& account, int limit,
                                                                  int64_t endedSince = 0);
        // Counts a match once, and only while the challenge is active and has games left.
        static bool RecordChallengeMatch(sqlite::Connection& db, const ProProgress::ChallengeMatch& match);
        static std::vector<ProProgress::ChallengeMatch> ListChallengeMatches(sqlite::Connection& db, int64_t challengeId);
        // Ends an active challenge; finished challenges cannot change status.
        static bool FinishChallenge(sqlite::Connection& db, int64_t challengeId, ProProgress::ChallengeStatus status, int64_t endedAtUnix);

        static bool SetRankGoal(sqlite::Connection& db, const ProProgress::RankGoal& goal);
        static std::optional<ProProgress::RankGoal> GetRankGoal(sqlite::Connection& db, const std::string& account, int playlistId);
        static bool ClearRankGoal(sqlite::Connection& db, const std::string& account, int playlistId);
    };

} // namespace database::repository
