#pragma once

#include "core/game/Insights.hpp"
#include "core/game/RankBenchmark.hpp"
#include "core/pro/Entitlement.hpp"
#include "core/pro/ProProgress.hpp"
#include "core/state/AnalyticsMatchRow.hpp"
#include "core/state/MatchEvent.hpp"
#include "database/DatabaseTypes.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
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
        bool unknownLineup = false;
    };

    struct CoachInput {
        std::string primaryId;
        int64_t sessionId = 0;
        int playlistId = -1;
        std::vector<Match> session, baseline;
        std::vector<int> playlists;
        // Same-playlist matches older than the baseline window, for recurring findings.
        std::vector<Match> earlier;
        // Saved reports from earlier sessions in this playlist, newest first.
        std::vector<ProProgress::CoachingReport> saved;
        bool sessionInProgress = false;
    };

    inline constexpr int64_t WeekSeconds = 7 * 86400;

    struct WeeklyHistory {
        std::vector<ProProgress::CoachingReport> saved;
        std::vector<ProProgress::Challenge> challenges;
    };

    struct TrendsInput {
        std::string primaryId;
        std::vector<Match> matches;
        int mainPlaylist = -1;
        int64_t nowUnix = 0;
        WeeklyHistory weekly;
    };

    struct DuoOptions {
        enum class Sort { Games,
                          WinRate,
                          Recent,
                          Mmr };
        Sort sort = Sort::Games;
        int64_t sinceUnix = 0;
        int season = 0;
    };

    struct DuoInput {
        std::string primaryId;
        std::vector<Match> matches;
        DuoOptions options;
        int currentSeason = 0;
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
        // Weaknesses: sessions that flagged this, including this one, out of the sessions checked.
        int recurringSessions = 0, checkedSessions = 0;
    };

    struct RecurringProblem {
        std::string id, headline, detail;
        int sessions = 0, checkedSessions = 0;
        bool thisSession = false;
        // Games where the problem showed up vs games where it didn't.
        int hitGames = 0, avoidedGames = 0;
        std::optional<float> hitWinRate, avoidedWinRate;
    };

    enum class PracticeTrend { Pending,
                               Improved,
                               Unchanged,
                               Worse };

    struct PracticeCheck {
        std::string id, headline, detail, practice;
        int64_t givenAtUnix = 0;
        int games = 0;
        // Display units of the finding: percent for shares, per game otherwise.
        float before = 0;
        std::optional<float> since;
        PracticeTrend trend = PracticeTrend::Pending;
        int completedSessions = 0, sessionsWithinLimit = 0;
        int baselineGames = 0;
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
        std::vector<RecurringProblem> recurring;
        std::vector<PracticeCheck> practice;
        std::string coverage;
    };

    struct Metrics {
        static constexpr int MinSituationalGames = 3;
        static constexpr int MinCarSeconds = CarTelemetry::MinSampleSeconds;
        std::optional<float> winRate, goalsFor, goalsAgainst, mmrChange;
        std::optional<float> kickoffFirstTouchRate, kickoffPossessionRate, kickoffGoalsAgainst, possessionShare;
        std::optional<float> zeroBoostShare, stolenBigPads, stolenSmallPads, ownThirdShare;
        std::optional<float> aerialShare, hardHitShare, supersonicShare, slowShare, demosTaken;
        std::optional<float> lateWinRate, overtimeWinRate, afterLossStreakWinRate, lateSessionWinRate;
        int firstTouches = 0, kickoffPossessions = 0;
        int possessionGames = 0, zeroBoostGames = 0, supersonicGames = 0, aerialGames = 0, demoGames = 0;
        int oneGoalGames = 0, overtimeGames = 0;
        // Team kickoff rates average the measured games. Attempts are tracked separately.
        int firstTouchGames = 0, kickoffPossessionGames = 0;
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

    struct WeekSummary {
        int playlistId = -1, matches = 0;
        std::optional<float> winRate;
        std::optional<int> mmr, mmrChange;
        int ratings = 0;
        int wins = 0;
        std::optional<int> startMmr;
        // Every rating counted in ratings, oldest first.
        std::vector<int> mmrPoints;
    };

    struct WeeklyPlaylist {
        std::string playlist;
        WeekSummary current, previous;
    };

    struct WeeklyReport {
        std::vector<WeeklyPlaylist> playlists;
        std::vector<std::string> improvements, recurring, challenges;
        std::string focus, practice;
        int savedSessions = 0;
    };

    struct ProTrendsReport {
        static constexpr int MinPeriodGames = 5;
        bool locked = true;
        std::vector<PlaylistSeries> playlists;
        std::string emptyReason;
        WeekSummary week;
        WeeklyReport weekly;
    };

    struct PartySamples {
        int possession = 0, zeroBoost = 0, demos = 0, kickoffPossessions = 0, firstTouches = 0;
        int changes = 0, ratedOpponents = 0;
    };

    // Games with a full goal timeline where the lineup trailed or led at some point.
    struct LeadRecord {
        int measured = 0, trailed = 0, comebacks = 0, led = 0, blownLeads = 0;
    };

    struct PartyPositioning {
        int games = 0, spacingGames = 0, rotationGames = 0;
        std::optional<float> spacingMeters, lastBackShare, firstManShare, offensiveThirdShare;
    };

    struct PartyResult {
        static constexpr int MinComparisonGames = 10;
        std::vector<Teammate> teammates;
        int playlistId = -1, wins = 0, losses = 0;
        Metrics together, delta;
        std::string summary;
        Metrics without;
        int withoutGames = 0;
        int64_t lastPlayedUnix = 0;
        int overtimeWins = 0, overtimeLosses = 0, withoutOvertimeWins = 0, withoutOvertimeLosses = 0;
        PartySamples togetherSamples, withoutSamples;
        LeadRecord togetherLeads, withoutLeads;
        // Games together only. currentStreak is positive for wins, negative for losses.
        int bestWinStreak = 0, currentStreak = 0;
        std::optional<float> opponentMmr, withoutOpponentMmr;
        std::optional<float> adjustedWinRate, adjustedWithoutWinRate;
        int adjustedGames = 0, adjustedWithoutGames = 0;
        std::string opponentNote, focus;
        PartyPositioning togetherPositioning, withoutPositioning;
        int overlapGames = 0;
    };

    struct DuoReport {
        bool locked = true;
        std::vector<PartyResult> duos, trios;
        std::string emptyReason;
        int unknownLineupWins = 0, unknownLineupLosses = 0;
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
        int styleGames = 0, earlyStyleGames = 0, lateStyleGames = 0;
        int bestArenaGames = 0, worstArenaGames = 0;
        int64_t fastestGoalMatchId = 0;
    };

    struct ChallengeInput {
        std::string primaryId, findingId;
        int playlistId = -1;
        int games = 5;
        int64_t nowUnix = 0;
        // Only same-playlist matches from the 30 days before nowUnix form the baseline.
        std::vector<Match> history;
    };

    struct ChallengePlan {
        std::optional<ProProgress::Challenge> challenge;
        std::string label, unavailableReason;
        bool needsMoreMeasurements = false;
    };

    // Values are in display units: percent for shares, per game otherwise.
    struct ChallengeProgress {
        int played = 0, met = 0, remaining = 0;
        std::optional<float> average;
        ProProgress::ChallengeStatus status = ProProgress::ChallengeStatus::Active;
    };

    struct RoadmapInput {
        std::string primaryId;
        int playlistId = -1;
        // The saved goal; the next rank group when empty. Tiers index Bronze I = 1 through Supersonic Legend = 22.
        std::optional<int> targetTier;
        int64_t nowUnix = 0;
        // Only matches in this playlist from the 90 days before nowUnix are compared.
        std::vector<Match> matches;
        // Saved Coach reports for this playlist, newest first.
        std::vector<ProProgress::CoachingReport> saved;
    };

    // Values are in display units: percent for shares, per game otherwise.
    struct RoadmapFocus {
        std::string metric, label;
        std::string where, split, trend, recurring, practice;
        float yours = 0, wins = 0, losses = 0;
        int games = 0, winGames = 0, lossGames = 0, recurringSessions = 0;
        std::string comparison;
    };

    namespace Detail {
        struct RoadmapCandidates;
    }

    struct RoadmapReport {
        static constexpr int MinSplitGames = 8;
        bool locked = true;
        std::optional<int> mmr;
        std::string currentRank, targetRank;
        int currentTier = 0, targetTier = 0, suggestedTier = 0;
        bool savedTarget = false;
        std::optional<int> targetMmr, toTarget;
        int matches = 0;
        std::vector<RoadmapFocus> focus;
        std::string emptyReason;
        RankBenchmark::State community = RankBenchmark::State::None;
        std::string rankGroup;
        int communityMatches = 0;
        // Retain all eligible gaps so a late benchmark can change the top three without reading history again.
        std::shared_ptr<const Detail::RoadmapCandidates> candidates;
    };

    struct FieldMapsInput {
        std::string primaryId;
        int playlistId = -1;
        int days = 30;
        int64_t nowUnix = 0;
        std::vector<AnalyticsMatchRow> matches;
        // Match GUIDs by match id, for matches whose replay file is on this PC.
        std::unordered_map<int64_t, std::string> replays;
    };

    struct PadRate {
        BoostPad position;
        int games = 0;
        float pickupsPerGame = 0;
    };

    struct TouchMap {
        int games = 0, touches = 0;
        // Row-major from attacking left to defending right. Shares include halfway-line touches in the denominator.
        std::array<float, 9> shares{};
        float ownHalf = 0, attackingHalf = 0;
    };

    struct TimeShares {
        int games = 0;
        std::array<float, 3> shares{};
    };

    struct FieldSplit {
        int matches = 0, padGames = 0, possessionGames = 0;
        std::optional<float> teamPossession;
        std::optional<TouchMap> touches;
        std::vector<PadRate> pads;
        std::optional<TimeShares> thirds, roles;
        int mappedPickups = 0, inferredPickups = 0, unmappedPickups = 0, padGamesWithTotals = 0;
    };

    struct FieldMapsReport {
        bool locked = true;
        FieldSplit wins, losses;
        std::string takeaway;
        std::string positioningTakeaway;
    };

    // Counts per five minutes of play, or the share of decided contests won.
    struct HabitSample {
        int games = 0;
        std::optional<float> value;
        int contests = 0;
    };

    struct HabitRow {
        std::string label;
        bool share = false;
        HabitSample wins, losses;
    };

    struct KickoffRow {
        std::string label;
        int won = 0, lost = 0, neutral = 0;
    };

    struct ConcededSpot {
        // Rotated so the player attacks positive y.
        float x = 0, y = 0;
        bool aheadOfBall = false;
        std::optional<bool> atGoal;
        int64_t playedAtUnix = 0;
        std::string matchGuid;
        std::optional<ReplayClock> at;
    };

    struct ConcededReport {
        static constexpr int MaxSpots = 60;
        static constexpr int LowBoost = 20;
        int goals = 0, games = 0;
        int lastBack = 0, aheadOfBall = 0, teamAhead = 0;
        int lowBoost = 0, boostGoals = 0;
        // Most recent goals only.
        std::vector<ConcededSpot> spots;
        int lastBackGoals = 0, teamAheadGoals = 0;
        int atGoal = 0, atLastTouch = 0;
    };

    // A play that can be watched in its replay.
    struct HabitMoment {
        enum class Kind { DoubleCommit,
                          Whiff,
                          Conceded };
        Kind kind = Kind::DoubleCommit;
        std::string matchGuid;
        int64_t playedAtUnix = 0;
        bool win = false;
        int ourScore = 0, theirScore = 0;
        ReplayClock at;
        std::string text;
    };

    struct ReplayHabitsReport {
        static constexpr int MinSplitGames = 8;
        // Per kind.
        static constexpr int MaxMoments = 8;
        bool locked = true;
        int matches = 0, winGames = 0, lossGames = 0;
        bool duel = false;
        std::vector<HabitRow> decisions, mechanics;
        std::vector<KickoffRow> spawns, approaches;
        ConcededReport conceded;
        std::vector<HabitMoment> moments;
        std::string takeaway, practice;
        int totalWins = 0, totalLosses = 0;
    };

    struct ReviewInput {
        const MatchAnalytics* analytics = nullptr;
        std::span<const MatchJournalEvent> events;
        std::string_view primaryId;
        int team = -1;
    };

    enum class MomentKind { GoalFor,
                            GoalAgainst,
                            Assist,
                            Save,
                            EpicSave,
                            DemoGiven,
                            DemoTaken };

    struct ReviewMoment {
        std::string clock;
        MomentKind kind;
        std::string text;
        int importance = 0;
    };

    struct MatchReview {
        bool locked = true;
        std::vector<ReviewMoment> moments;
        std::string emptyReason;
    };

    struct ChallengeMetric {
        std::string id, label;
        bool share = false;
    };

    bool Available();
    CoachReport BuildCoachReport(const EntitlementSnapshot&, const CoachInput&);
    // The weekly report for players without Pro: this session's findings, without recurring problems or goal checks.
    CoachReport BuildFreeCoachReport(const EntitlementSnapshot&, const CoachInput&);
    ProTrendsReport BuildTrends(const EntitlementSnapshot&, const TrendsInput&);
    DuoReport BuildDuo(const EntitlementSnapshot&, const DuoInput&);
    WrappedFull BuildWrappedFull(const EntitlementSnapshot&, const WrappedInput&);
    ChallengePlan PlanChallenge(const EntitlementSnapshot&, const ChallengeInput&);
    // Returns nothing when the match can't count toward the challenge.
    std::optional<ProProgress::ChallengeMatch> ScoreChallengeMatch(const ProProgress::Challenge&, const Match&,
                                                                   const std::string& primaryId, int64_t nowUnix);
    ChallengeProgress EvaluateChallenge(const ProProgress::Challenge&, const std::vector<ProProgress::ChallengeMatch>&);
    // Accepts a challenge metric id or a Coach finding id that can start a challenge.
    std::optional<ChallengeMetric> FindChallengeMetric(std::string_view id);
    RoadmapReport BuildRoadmap(const EntitlementSnapshot&, const RoadmapInput&);
    void CompareRoadmap(const EntitlementSnapshot&, RoadmapReport&, const RankBenchmark&);
    FieldMapsReport BuildFieldMaps(const EntitlementSnapshot&, const FieldMapsInput&);
    ReplayHabitsReport BuildReplayHabits(const EntitlementSnapshot&, const FieldMapsInput&);
    MatchReview BuildMatchReview(const EntitlementSnapshot&, const ReviewInput&);

    namespace Samples {
        CoachReport Coach();
        ProTrendsReport Trends();
        DuoReport Duo();
        WrappedFull Wrapped();
        RoadmapReport Roadmap();
        FieldMapsReport FieldMaps();
        ReplayHabitsReport ReplayHabits();
        MatchReview Review();
    }
}
