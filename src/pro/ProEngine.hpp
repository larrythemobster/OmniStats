#pragma once

#include "core/game/Insights.hpp"
#include "core/pro/Entitlement.hpp"
#include "core/state/AnalyticsMatchRow.hpp"
#include "database/DatabaseTypes.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ProEngine {
    struct Teammate {
        std::string primaryId, name;
    };

    struct Match {
        AnalyticsMatchRow row;
        int64_t sessionId = 0;
        int season = 0;
        MatchMmrContext mmr;
        std::vector<Teammate> teammates;
        std::string matchGuid;
    };

    struct CoachInput {
        std::string primaryId;
        int64_t sessionId = 0;
        int playlistId = -1;
        std::vector<Match> session, baseline;
        std::vector<int> playlists;
    };

    struct TrendsInput {
        std::string primaryId;
        std::vector<Match> matches;
    };

    struct DuoOptions {
        enum class Sort { Games,
                          WinRate,
                          Recent };
        Sort sort = Sort::Games;
        int64_t sinceUnix = 0;
    };

    struct DuoInput {
        std::string primaryId;
        std::vector<Match> matches;
        std::vector<PersonRecord> people;
        DuoOptions options;
    };

    struct WrappedInput {
        std::string primaryId;
        SeasonSummary summary;
        std::vector<Match> matches;
    };

    enum class FindingKind { Strength,
                             Weakness,
                             Improvement };

    struct CoachFinding {
        std::string id;
        int severity = 0;
        std::string headline, detail, practice;
        float value = 0, baseline = 0;
        int sampleMatches = 0;
        FindingKind kind = FindingKind::Weakness;
        int baselineMatches = 0;
    };

    struct CoachReport {
        static constexpr int MinSessionGames = 5;
        static constexpr int MinBaselineGames = 20;
        bool locked = true;
        int sessionMatches = 0, baselineMatches = 0;
        std::string playlist;
        std::vector<CoachFinding> findings;
        std::string emptyReason;
        std::string observation, progress;
    };

    struct Metrics {
        std::optional<float> winRate, goalsFor, goalsAgainst, mmrChange;
        std::optional<float> kickoffFirstTouchRate, kickoffPossessionRate, kickoffGoalsAgainst, possessionShare;
        std::optional<float> zeroBoostShare, stolenBigPads, stolenSmallPads, ownThirdShare;
        std::optional<float> aerialShare, hardHitShare, supersonicShare, slowShare, demosTaken;
        std::optional<float> lateWinRate, overtimeWinRate, afterLossStreakWinRate, lateSessionWinRate;
        int firstTouches = 0, kickoffPossessions = 0;
        int possessionGames = 0, zeroBoostGames = 0, supersonicGames = 0, aerialGames = 0, demoGames = 0;
    };

    struct TrendPoint {
        int64_t startsAtUnix = 0;
        int season = 0, matches = 0;
        Metrics metrics;
    };

    struct PlaylistSeries {
        int playlistId = -1;
        std::string playlist;
        std::vector<TrendPoint> weekly, seasons;
    };

    struct ProTrendsReport {
        bool locked = true;
        std::vector<PlaylistSeries> playlists;
        std::string emptyReason;
    };

    struct PartySamples {
        int possession = 0, zeroBoost = 0, demos = 0, kickoffPossessions = 0, firstTouches = 0;
    };

    struct PartyResult {
        std::vector<Teammate> teammates;
        int playlistId = -1, wins = 0, losses = 0;
        Metrics together, delta;
        std::string summary;
        Metrics without;
        int withoutGames = 0;
        int64_t lastPlayedUnix = 0;
        int overtimeWins = 0, overtimeLosses = 0, withoutOvertimeWins = 0, withoutOvertimeLosses = 0;
        PartySamples togetherSamples, withoutSamples;
    };

    struct DuoReport {
        bool locked = true;
        std::vector<PartyResult> duos, trios;
        std::string emptyReason;
    };

    struct WrappedFull {
        bool locked = true;
        SeasonSummary summary;
        int bestWinStreak = 0;
        std::optional<int> goals, saves, assists;
        std::optional<float> hours;
        std::optional<float> fastestGoalKph;
        std::string playstyle;
        Metrics metrics;
        std::vector<CoachFinding> findings;
        ProTrendsReport trends;
        DuoReport parties;
        std::string emptyReason;
        std::string playstyleEarly, playstyleLate, bestArena, worstArena;
        std::vector<TrendPoint> months;
    };

    bool Available();
    CoachReport BuildCoachReport(const EntitlementSnapshot&, const CoachInput&);
    ProTrendsReport BuildTrends(const EntitlementSnapshot&, const TrendsInput&);
    DuoReport BuildDuo(const EntitlementSnapshot&, const DuoInput&);
    WrappedFull BuildWrappedFull(const EntitlementSnapshot&, const WrappedInput&);

    namespace Samples {
        CoachReport Coach();
        ProTrendsReport Trends();
        DuoReport Duo();
        WrappedFull Wrapped();
    }
}
