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
    };

    struct CoachInput {
        std::string primaryId;
        int64_t sessionId = 0;
        int playlistId = -1;
        std::vector<Match> session, baseline;
    };

    struct TrendsInput {
        std::string primaryId;
        std::vector<Match> matches;
    };

    struct DuoInput {
        std::string primaryId;
        std::vector<Match> matches;
        std::vector<PersonRecord> people;
    };

    struct WrappedInput {
        std::string primaryId;
        SeasonSummary summary;
        std::vector<Match> matches;
    };

    struct CoachFinding {
        std::string id;
        int severity = 0;
        std::string headline, detail, practice;
        float value = 0, baseline = 0;
        int sampleMatches = 0;
    };

    struct CoachReport {
        bool locked = true;
        int sessionMatches = 0, baselineMatches = 0;
        std::string playlist;
        std::vector<CoachFinding> findings;
        std::string emptyReason;
    };

    struct Metrics {
        std::optional<float> winRate, goalsFor, goalsAgainst, mmrChange;
        std::optional<float> kickoffWinRate, kickoffGoalsAgainst, possessionShare;
        std::optional<float> zeroBoostShare, stolenBigPads, stolenSmallPads, ownThirdShare;
        std::optional<float> aerialShare, hardHitShare, supersonicShare, slowShare, demosTaken;
        std::optional<float> lateWinRate, overtimeWinRate, afterLossStreakWinRate, lateSessionWinRate;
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

    struct PartyResult {
        std::vector<Teammate> teammates;
        int playlistId = -1, wins = 0, losses = 0;
        Metrics together, delta;
        std::string summary;
    };

    struct DuoReport {
        bool locked = true;
        std::vector<PartyResult> duos, trios;
        std::string emptyReason;
    };

    struct WrappedFull {
        bool locked = true;
        SeasonSummary summary;
        int bestWinStreak = 0, goals = 0, saves = 0, assists = 0;
        float hours = 0;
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
