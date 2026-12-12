#include "pro/ProEngine.hpp"

namespace ProEngine::Samples {
    CoachReport Coach() {
        return {.locked = false,
                .sessionMatches = 9,
                .baselineMatches = 64,
                .playlist = "Doubles",
                .findings = {
                    {"kickoff_goals_against", 3, "You gave up four goals right off kickoff.",
                     "Four of 21 lost first touches led to a goal within 10 seconds. Last month it was one in 15.",
                     "Run ten diagonal kickoffs in free play. Land facing the ball after the flip.", 0.190f, 0.067f, 9},
                    {"zero_boost", 2, "You spent twice as long on empty in losses.",
                     "You had zero boost for 18% of play in five losses and 9% in four wins.",
                     "Play one casual game using only small pads on the way back to net.", 0.18f, 0.09f, 9},
                    {"own_third", 1, "Nearly half your touches came in your own third.",
                     "You made 149 of 321 touches there, up from 34% last month.",
                     "Practice ten backboard clears to the side wall instead of the middle.", 0.464f, 0.34f, 9}}};
    }

    ProTrendsReport Trends() {
        PlaylistSeries doubles{.playlistId = 11, .playlist = "Doubles"};
        doubles.weekly = {
            {1794182400, 24, 17, {.winRate = 0.471f, .possessionShare = 0.47f, .zeroBoostShare = 0.16f}},
            {1794787200, 24, 22, {.winRate = 0.545f, .possessionShare = 0.51f, .zeroBoostShare = 0.14f}},
            {1795392000, 24, 15, {.winRate = 0.600f, .possessionShare = 0.54f, .zeroBoostShare = 0.11f}},
            {1795996800, 24, 19, {.winRate = 0.579f, .possessionShare = 0.52f, .zeroBoostShare = 0.12f}}};
        doubles.seasons = {
            {1781654400, 23, 148, {.winRate = 0.493f, .possessionShare = 0.48f, .zeroBoostShare = 0.17f}},
            {1789516800, 24, 201, {.winRate = 0.557f, .possessionShare = 0.52f, .zeroBoostShare = 0.13f}}};
        ProTrendsReport report{.locked = false};
        report.playlists.push_back(std::move(doubles));
        return report;
    }

    DuoReport Duo() {
        const Teammate sam{"sample-sam", "Sam"}, pine{"sample-pine", "Pinecone"};
        return {.locked = false,
                .duos = {{{sam}, 11, 26, 14, {.winRate = 0.65f, .goalsFor = 3.2f, .goalsAgainst = 2.4f, .kickoffWinRate = 0.54f, .possessionShare = 0.56f}, {.winRate = 0.093f, .goalsFor = 0.4f, .goalsAgainst = -0.3f, .kickoffWinRate = 0.05f, .possessionShare = 0.04f}, "You win 9 points more often with Sam. Keep queueing together."}},
                .trios = {{{sam, pine}, 13, 13, 9, {.winRate = 0.591f, .goalsFor = 2.7f, .goalsAgainst = 2.2f, .kickoffWinRate = 0.52f, .possessionShare = 0.53f}, {.winRate = 0.07f, .goalsFor = 0.2f, .goalsAgainst = -0.2f, .kickoffWinRate = 0.03f, .possessionShare = 0.02f}, "You win 7 points more often with Sam and Pinecone. Keep queueing together."}}};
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
        report.metrics = {.winRate = 0.545f, .possessionShare = 0.52f, .zeroBoostShare = 0.13f, .stolenBigPads = 2.4f, .stolenSmallPads = 6.7f, .aerialShare = 0.16f};
        report.trends = Trends();
        report.parties = Duo();
        report.findings = {{"stolen_big_pads", 2, "You stole 713 big pads this season.",
                            "You took 2.4 per match, up from 1.7 last season.",
                            "In free play, follow one corner steal with a shot before rotating back.", 2.4f, 1.7f, 297}};
        return report;
    }
}
