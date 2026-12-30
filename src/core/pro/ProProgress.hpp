#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ProProgress {
    struct CoachingFinding {
        std::string id;
        int kind = 0; // ProEngine::FindingKind
        int severity = 0;
        float value = 0, baseline = 0;
        int sampleMatches = 0, baselineMatches = 0;
        std::string practice;
    };

    // One Coach report per account, playlist and session; the session is identified by its first match.
    struct CoachingReport {
        std::string account;
        int playlistId = -1;
        int64_t firstMatchId = 0, lastMatchAtUnix = 0;
        int sessionMatches = 0, baselineMatches = 0;
        int64_t savedAtUnix = 0;
        std::vector<CoachingFinding> findings;
        // Zero for legacy reports and reports without a displayed drill.
        int64_t goalShownAtUnix = 0;
    };

    enum class ChallengeStatus { Active,
                                 Completed,
                                 Failed,
                                 Cancelled };

    struct Challenge {
        int64_t id = 0;
        std::string account;
        int playlistId = -1;
        std::string metric;
        float target = 0, baseline = 0;
        int baselineMatches = 0;
        bool higherIsBetter = false;
        int games = 5;
        ChallengeStatus status = ChallengeStatus::Active;
        std::string sourceFinding;
        int64_t startedAtUnix = 0;
        std::optional<int64_t> endedAtUnix;
    };

    struct ChallengeMatch {
        int64_t challengeId = 0, matchId = 0;
        float value = 0;
        bool met = false;
        int64_t recordedAtUnix = 0;
    };

    struct RankGoal {
        std::string account;
        int playlistId = -1;
        int targetTier = 0;
        std::optional<int> targetMmr;
        int64_t updatedAtUnix = 0;
    };
}
