#include "pro/ProEngine.hpp"
#include "pro/ProInputs.hpp"

namespace ProEngine::Samples {
    FieldMapsReport FieldMaps() {
        FieldMapsReport report{.locked = false,
                               .wins = {41, 32, 39, 0.54f, TouchMap{41, 900, {0.12f, 0.18f, 0.11f, 0.09f, 0.15f, 0.08f, 0.08f, 0.12f, 0.07f}, 0.40f, 0.56f}},
                               .losses = {31, 24, 30, 0.47f, TouchMap{31, 700, {0.07f, 0.09f, 0.08f, 0.09f, 0.16f, 0.08f, 0.13f, 0.19f, 0.11f}, 0.57f, 0.39f}},
                               .takeaway = "You made 56% of your touches in their half in 41 wins vs 39% in 31 losses (+17.0 pp)."};
        report.wins.thirds = TimeShares{32, {0.32f, 0.34f, 0.34f}};
        report.losses.thirds = TimeShares{24, {0.41f, 0.33f, 0.26f}};
        report.wins.roles = TimeShares{32, {0.47f, 0.44f, 0}};
        report.losses.roles = TimeShares{24, {0.51f, 0.40f, 0}};
        report.positioningTakeaway = "You spent 9.0 percentage points more time in the defensive third in losses than in wins.";
        constexpr BoostPad half[] = {{0, -4240}, {-1792, -4184}, {1792, -4184}, {-3072, -4096, true}, {3072, -4096, true}, {-940, -3308}, {940, -3308}, {0, -2816}, {-3584, -2484}, {3584, -2484}, {-1788, -2300}, {1788, -2300}, {-2048, -1036}, {0, -1024}, {2048, -1036}, {-3584, 0, true}, {-1024, 0}};
        for (const float direction : {-1.0f, 1.0f}) {
            for (const auto& pad : half) {
                const BoostPad position{pad.x * direction, pad.y * direction, pad.big};
                const float rate = pad.big ? 2.5f : pad.x == 0 ? 1.25f
                                                               : 0.5f;
                report.wins.pads.push_back({position, report.wins.padGames, rate + (position.y > 0 ? 0.25f : 0.5f)});
                report.losses.pads.push_back({position, report.losses.padGames, rate + (position.y < 0 ? 1.0f : -0.25f)});
            }
        }
        for (auto* side : {&report.wins, &report.losses}) {
            for (const auto& pad : side->pads)
                side->mappedPickups += static_cast<int>(pad.pickupsPerGame * pad.games);
            side->padGamesWithTotals = side->padGames;
            side->inferredPickups = 3;
            side->unmappedPickups = 2;
        }
        return report;
    }

    ReplayHabitsReport ReplayHabits() {
        ReplayHabitsReport report{.locked = false, .matches = 72, .winGames = 32, .lossGames = 24, .totalWins = 41, .totalLosses = 31};
        const auto row = [](const char* label, float wins, float losses, bool share = false) {
            return HabitRow{label, share, {32, wins, share ? 250 : 0}, {24, losses, share ? 200 : 0}};
        };
        report.decisions = {row("Whiffs", 2.1f, 3.4f), row("Beaten to the ball", 3.6f, 4.2f),
                            row("Possible double commits", 0.9f, 1.5f), row("50/50s won", 0.56f, 0.47f, true), row("Opponent big pads", 5.2f, 4.1f)};
        report.mechanics = {row("Speed flips", 4.3f, 3.9f), row("Half flips", 2.6f, 2.4f), row("Wavedashes", 1.7f, 1.4f), row("Flicks", 0.6f, 0.4f),
                            row("Air dribbles", 0.3f, 0.2f), row("Flip resets", 0.09f, 0.04f), row("Ceiling shots", 0.03f, 0.0f)};
        report.spawns = {{"Diagonal", 58, 41, 12}, {"Off-center", 29, 33, 7}, {"Straight back", 17, 14, 4}};
        report.approaches = {{"Speed flip", 71, 52, 14}, {"Diagonal flip", 24, 25, 6}, {"Front flip", 9, 11, 3}};
        report.conceded = {.goals = 20, .games = 11, .lastBack = 8, .aheadOfBall = 10, .teamAhead = 4, .lowBoost = 9, .boostGoals = 18, .lastBackGoals = 18, .teamAheadGoals = 16, .atGoal = 5, .atLastTouch = 15};
        using Kind = HabitMoment::Kind;
        const int64_t today = std::time(nullptr);
        for (int i = 0; i < 20; ++i) {
            auto& spot = report.conceded.spots.emplace_back();
            spot.x = i % 2 ? 700.0f : -900.0f;
            spot.y = i % 4 < 2 ? 1200.0f : -4300.0f;
            spot.aheadOfBall = spot.y > 0;
            spot.atGoal = i % 4 == 3;
            spot.playedAtUnix = today - (10 - i / 2) * 86400LL;
            spot.at = ReplayClock{0, i % 2 ? 32 : 205};
        }
        const auto moment = [&](Kind kind, int daysAgo, bool win, int ours, int theirs, int clock, const char* text) {
            report.moments.push_back({kind, {}, today - daysAgo * 86400LL, win, ours, theirs, {0, clock}, text});
        };
        moment(Kind::DoubleCommit, 1, false, 3, 5, 220, "Possible double commit and whiff. Your teammate got the touch.");
        moment(Kind::DoubleCommit, 1, false, 3, 5, 47, "Possible double commit. Neither player got the touch.");
        moment(Kind::DoubleCommit, 2, true, 4, 2, 131, "Possible double commit. You got the touch.");
        moment(Kind::Whiff, 1, false, 3, 5, 188, "You missed the ball");
        moment(Kind::Whiff, 2, true, 4, 2, 64, "You missed the ball");
        moment(Kind::Conceded, 1, false, 3, 5, 205, "At scorer's last touch: behind the ball, 8 boost");
        moment(Kind::Conceded, 1, false, 3, 5, 32, "At goal: last back, 34 boost");
        moment(Kind::Conceded, 2, true, 4, 2, 205, "At scorer's last touch: ahead of the ball, 12 boost");
        report.takeaway = "Whiffs: 3.4 per 5 minutes in 24 losses vs 2.1 in 32 wins.";
        report.practice = "Line your car up earlier and only jump or flip when you know you will reach the ball.";
        return report;
    }

    MatchReview Review() {
        return {.locked = false,
                .moments = {
                    {"4:32", MomentKind::GoalAgainst, "Conceded 6 s after kickoff. Opponents won possession.", 85},
                    {"3:51", MomentKind::EpicSave, "You made an epic save.", 65},
                    {"2:08", MomentKind::Assist, "Your assist tied the game at 1-1.", 80},
                    {"1:43", MomentKind::DemoGiven, "You demoed an opponent.", 25},
                    {"0:27", MomentKind::GoalFor, "You scored to take the lead, 2-1.", 90},
                    {"0:09", MomentKind::GoalAgainst, "Conceded 3 s after you were demoed. Opponents tied it at 2-2.", 95},
                    {"OT 0:16", MomentKind::GoalFor, "You scored in overtime.", 100}}};
    }

    ProChallengeState Challenge() {
        return {.challenge = {.playlistId = 11, .metric = "zero_boost", .target = 12, .baseline = 14, .baselineMatches = 64, .games = 10},
                .progress = {.played = 6, .met = 4, .remaining = 4, .average = 11.0f}};
    }

    CoachReport Coach() {
        return {.locked = false,
                .sessionMatches = 9,
                .baselineMatches = 64,
                .playlist = "Doubles",
                .findings = {
                    {"possession", 3, "Team possession: 57% (+9.0 pp)",
                     "9 games vs 48% over your last 30 days (64 games).", "", 57, 48, 9, FindingKind::Strength, 64},
                    {"own_third", 3, "Touches in your own third: 46% (+12.0 pp)",
                     "9 games vs 34% over your last 30 days (64 games).",
                     "Practice ten defensive clears to the side wall instead of the middle.", 46, 34, 9, FindingKind::Weakness, 64, 4, 8},
                    {"zero_boost", 2, "Time on zero boost: 9% (-5.0 pp)",
                     "9 games vs 14% over your last 30 days (64 games).", "", 9, 14, 9, FindingKind::Improvement, 64}},
                .recurring = {{"own_third", "Touches in your own third", "Flagged in 4 of your last 8 sessions, including this one. You won 41% of 29 games with touches in your "
                                                                         "own third above your 36% average and 58% of 33 games at or below it.",
                               4, 8, true, 29, 33, 0.41f, 0.58f},
                              {"tilt", "Win rate after two straight losses", "Flagged in 3 of your last 8 sessions. You won 36% of 14 games after two straight losses and 55% of "
                                                                             "48 other games.",
                               3, 8, false, 14, 48, 0.36f, 0.55f}},
                .practice = {{"zero_boost", "Time on zero boost", "9% in 21 games since this goal vs 14% in the 30 days before it (-5.0 pp).", "Play one casual game using only small pads on the way back to net.", 1795737600, 21, 14.0f, 9.0f, PracticeTrend::Improved}}};
    }

    ProTrendsReport Trends() {
        PlaylistSeries doubles{.playlistId = 11, .playlist = "Doubles"};
        const auto point = [](int64_t start, int season, int games, float win, float goals, float first, float control,
                              float possession, float zero, float aerial, float sonic, float demos) {
            return TrendPoint{start, season, games, {.winRate = win, .goalsFor = goals, .kickoffFirstTouchRate = first, .kickoffPossessionRate = control, .possessionShare = possession, .zeroBoostShare = zero, .aerialShare = aerial, .supersonicShare = sonic, .demosTaken = demos, .firstTouches = games * 6, .kickoffPossessions = games * 6, .possessionGames = games, .zeroBoostGames = games, .supersonicGames = games, .aerialGames = games, .demoGames = games, .firstTouchGames = games, .kickoffPossessionGames = games}};
        };
        doubles.weekly = {
            point(1794182400, 24, 17, 0.471f, 2.3f, 0.55f, 0.43f, 0.47f, 0.16f, 0.13f, 0.11f, 2.1f),
            point(1794787200, 24, 22, 0.545f, 2.8f, 0.51f, 0.48f, 0.51f, 0.14f, 0.14f, 0.13f, 1.8f),
            point(1795392000, 24, 15, 0.600f, 3.1f, 0.57f, 0.53f, 0.54f, 0.11f, 0.17f, 0.16f, 1.3f),
            point(1795996800, 24, 19, 0.579f, 2.9f, 0.56f, 0.51f, 0.52f, 0.12f, 0.16f, 0.15f, 1.5f)};
        doubles.seasons = {
            point(1781654400, 23, 148, 0.493f, 2.5f, 0.51f, 0.46f, 0.48f, 0.17f, 0.12f, 0.12f, 1.9f),
            point(1789516800, 24, 201, 0.557f, 2.9f, 0.54f, 0.50f, 0.52f, 0.13f, 0.16f, 0.15f, 1.6f)};
        ProTrendsReport report{.locked = false};
        report.playlists.push_back(std::move(doubles));
        report.week = {11, 19, 11.0f / 19, 1262, 32, 19, 11, 1230, {1230, 1239, 1230, 1221, 1230, 1239, 1248, 1239, 1230, 1239, 1248, 1257, 1248, 1239, 1248, 1257, 1248, 1253, 1262}};
        report.weekly.playlists = {
            {"Doubles", report.week, {11, 15, 0.6f, 1230, 24, 15, 9, 1206}},
            {"Standard",
             {13, 12, 7.0f / 12, 1148, 17, 12, 7, 1131, {1131, 1140, 1131, 1122, 1131, 1140, 1131, 1140, 1149, 1140, 1139, 1148}},
             {13, 10, 0.5f, 1131, -2, 10, 5, 1133}}};
        report.weekly.improvements = {"Doubles · Time on zero boost fell from 16% in 15 games to 12% in 19 games (-4.0 pp)."};
        report.weekly.savedSessions = 4;
        report.weekly.recurring = {"Doubles · Coach flagged touches in your own third in 3 of 4 saved sessions."};
        report.weekly.challenges = {"Standard · Team possession · Met the target of at least 52% over 5 games."};
        report.weekly.focus = "Doubles · Touches in your own third";
        report.weekly.practice = "Practice ten defensive clears to the side wall instead of the middle.";
        return report;
    }

    DuoReport Duo() {
        const Teammate sam{"sample-sam", "Sam"}, pine{"sample-pine", "Pinecone"};
        PartyResult duo{{sam}, 11, 26, 14, {.winRate = 0.65f, .goalsFor = 3.2f, .goalsAgainst = 2.4f, .kickoffFirstTouchRate = 0.59f, .kickoffPossessionRate = 0.54f, .possessionShare = 0.56f, .zeroBoostShare = 0.11f, .demosTaken = 1.2f}, {.winRate = 0.12f, .goalsFor = 0.4f, .goalsAgainst = -0.3f, .kickoffFirstTouchRate = 0.08f, .kickoffPossessionRate = 0.05f, .possessionShare = 0.04f, .zeroBoostShare = -0.03f, .demosTaken = -0.4f}, "Win rate 65% together vs 53% without.", {.winRate = 0.53f, .goalsFor = 2.8f, .goalsAgainst = 2.7f, .kickoffFirstTouchRate = 0.51f, .kickoffPossessionRate = 0.49f, .possessionShare = 0.52f, .zeroBoostShare = 0.14f, .demosTaken = 1.6f}, 100, 1796083200, 5, 2, 9, 8, {40, 40, 40, 240, 240}, {100, 100, 100, 600, 600}};
        PartyResult trio{{sam, pine}, 13, 13, 9, {.winRate = 0.591f, .goalsFor = 2.7f, .goalsAgainst = 2.2f, .kickoffFirstTouchRate = 0.54f, .kickoffPossessionRate = 0.52f, .possessionShare = 0.53f, .zeroBoostShare = 0.12f, .demosTaken = 1.4f}, {.winRate = 0.071f, .goalsFor = 0.2f, .goalsAgainst = -0.2f, .kickoffFirstTouchRate = 0.04f, .kickoffPossessionRate = 0.03f, .possessionShare = 0.02f, .zeroBoostShare = -0.01f, .demosTaken = -0.2f}, "Win rate 59% together vs 52% without.", {.winRate = 0.52f, .goalsFor = 2.5f, .goalsAgainst = 2.4f, .kickoffFirstTouchRate = 0.50f, .kickoffPossessionRate = 0.49f, .possessionShare = 0.51f, .zeroBoostShare = 0.13f, .demosTaken = 1.6f}, 50, 1795996800, 3, 2, 5, 5, {22, 22, 22, 132, 132}, {50, 50, 50, 300, 300}};
        for (auto* lineup : {&duo, &trio}) {
            lineup->together.firstTouchGames = lineup->together.kickoffPossessionGames = lineup->wins + lineup->losses;
            lineup->without.firstTouchGames = lineup->without.kickoffPossessionGames = lineup->withoutGames;
        }
        duo.together.mmrChange = 81.0f;
        duo.without.mmrChange = 36.0f;
        duo.delta.mmrChange = 1.85f;
        duo.togetherSamples.changes = 36;
        duo.withoutSamples.changes = 90;
        duo.opponentMmr = 1255.0f;
        duo.withoutOpponentMmr = 1198.0f;
        duo.togetherSamples.ratedOpponents = 38;
        duo.withoutSamples.ratedOpponents = 96;
        duo.adjustedWinRate = 0.67f;
        duo.adjustedWithoutWinRate = 0.51f;
        duo.adjustedGames = 35;
        duo.adjustedWithoutGames = 88;
        duo.overlapGames = 30;
        duo.opponentNote = "Opponents averaged 57 MMR higher when you played together.";
        duo.focus = "Touches in your own third: 46% (+12.0 pp). 40 games together vs 100 without. Practice ten defensive clears to the side wall instead of the middle.";
        duo.togetherLeads = {.measured = 40, .trailed = 17, .comebacks = 8, .led = 29, .blownLeads = 4};
        duo.withoutLeads = {.measured = 100, .trailed = 52, .comebacks = 15, .led = 63, .blownLeads = 14};
        duo.bestWinStreak = 6;
        duo.currentStreak = 3;
        duo.togetherPositioning = {32, 32, 32, 26.4f, 0.46f, 0.49f, 0.35f};
        duo.withoutPositioning = {79, 79, 79, 24.1f, 0.51f, 0.43f, 0.29f};
        trio.togetherPositioning = {17, 17, 17, 31.1f, 0.34f, 0.32f, 0.31f};
        trio.withoutPositioning = {39, 39, 39, 28.2f, 0.29f, 0.37f, 0.33f};
        trio.togetherLeads = {.measured = 22, .trailed = 11, .comebacks = 4, .led = 15, .blownLeads = 3};
        trio.withoutLeads = {.measured = 50, .trailed = 26, .comebacks = 8, .led = 31, .blownLeads = 7};
        trio.bestWinStreak = 4;
        trio.currentStreak = -1;
        return {.locked = false, .duos = {std::move(duo)}, .trios = {std::move(trio)}, .unknownLineupWins = 2, .unknownLineupLosses = 1};
    }

    WrappedFull Wrapped() {
        WrappedFull report{.locked = false};
        report.summary.season = {24, 1789516800, 1797206399, "sample"};
        report.summary.endExclusive = 1797206400;
        report.summary.wins = 162;
        report.summary.losses = 135;
        report.summary.winRate = 162.0 / 297;
        report.summary.hasMatches = true;
        report.summary.playlists["2v2"] = {112, 89, 84, false, 1312, "Champion II"};
        report.summary.playlists["3v3"] = {50, 46, 21, false, 1148, "Champion I"};
        report.summary.peakMmr = 1312;
        report.summary.peakPlaylist = "2v2";
        report.summary.peakRank = "Champion II";
        report.summary.totalMmrChange = 105;
        report.bestWinStreak = 8;
        report.goals = 236;
        report.saves = 319;
        report.assists = 127;
        report.hours = 27.8f;
        report.fastestGoalKph = 128.4f;
        report.playstyle = "pad_thief";
        report.playstyleEarly = "ball_chaser";
        report.playstyleLate = "pad_thief";
        report.bestArena = "Mannfield";
        report.worstArena = "Neo Tokyo";
        report.months = {{1790812800, 24, 96, {.winRate = 0.51f}}, {1793491200, 24, 118, {.winRate = 0.55f}}, {1796083200, 24, 83, {.winRate = 0.58f}}};
        report.metrics = {.winRate = 0.545f, .kickoffFirstTouchRate = 0.54f, .kickoffPossessionRate = 0.51f, .possessionShare = 0.52f, .zeroBoostShare = 0.13f, .stolenBigPads = 2.4f, .stolenSmallPads = 6.7f, .aerialShare = 0.16f, .firstTouches = 1798, .kickoffPossessions = 1762};
        report.metrics.firstTouchGames = 297;
        report.metrics.kickoffPossessionGames = 294;
        report.trends = Trends();
        report.parties = Duo();
        report.findings = {{"stolen_pads", 2, "Opponent big pads taken: 2.8 per game",
                            "149 games vs 2.0 per game in the first half of the season (148 games).",
                            "", 2.8f, 2.0f, 149, FindingKind::Strength, 148}};
        return report;
    }

    RoadmapReport Roadmap() {
        RoadmapReport report{.locked = false,
                             .mmr = 1262,
                             .currentRank = "Champion II Div III",
                             .targetRank = "Grand Champion I",
                             .currentTier = 17,
                             .targetTier = 19,
                             .suggestedTier = 19,
                             .targetMmr = 1435,
                             .toTarget = 173,
                             .matches = 72,
                             .community = RankBenchmark::State::Ready,
                             .rankGroup = "grand_champion",
                             .communityMatches = 1840};
        report.focus = {
            {"own_third", "Touches in your own third", "Your average: 38% over 72 games.", "Losses: 43% (31 games). Wins: 34% (41 games).",
             "Last 10 games: 36%. Previous 62 games: 39%.", "Coach flagged this in 4 of your last 8 saved sessions.",
             "Practice ten defensive clears to the side wall instead of the middle.", 38, 34, 43, 72, 41, 31, 4},
            {"zero_boost", "Time on zero boost", "Your average: 14% over 72 games.", "Losses: 17% (31 games). Wins: 12% (41 games).",
             "Last 10 games: 12%. Previous 62 games: 15%.", "", "Play one casual game using only small pads on the way back to net.", 14, 12, 17, 72, 41, 31, 0,
             "Median: 10%. Middle 50%: 7% to 13%. You're 4 percentage points above the median."},
            {"kickoff_possession", "Team possession 3s after kickoff", "Your average: 48% over 70 games and 420 kickoffs. Each game counts equally.", "Losses: 42% (30 games). Wins: 52% (40 games).",
             "Last 10 games: 50%. Previous 60 games: 48%.", "", "Drill one kickoff per spawn in free play. Land facing the ball after the flip.", 48, 52, 42, 70, 40, 30, 0,
             "Median: 50%. Middle 50%: 33% to 67%. You're 2 percentage points below the median."}};
        return report;
    }
}
