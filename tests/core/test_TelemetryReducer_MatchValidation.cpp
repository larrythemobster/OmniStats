#include <gtest/gtest.h>
#include "core/reducer/TelemetryReducer.hpp"
#include "core/state/SessionState.hpp"
#include "core/config/Config.hpp"
#include "utils/Storage.hpp"
#include "core/config/Constants.hpp"
#include "../network/ScriptedRanks.hpp"
#include "core/effects/EffectRouter.hpp"
#include "network/telemetry/TelemetryEvents.hpp"
#include <nlohmann/json.hpp>

namespace {
    struct TestState : public SessionState {
        struct GameProxy : public MatchState {
            mutable std::shared_mutex mutex;
        };
        GameProxy game;
        ReducerContext ctx = MakeReducerContext();

        bool startNewSessionLocked(int64_t endedAtUnix) {
            return game.StartNewSession(endedAtUnix);
        }

        SideEffects Reduce(std::string_view eventName, const nlohmann::json& data) {
            ctx = MakeReducerContext();
            auto ev = TelemetryEvents::ParseEventFromJson(eventName, data.is_string() ? data.get<std::string>() : data.dump());
            if (!ev) return SideEffects{};
            SideEffects effects = ::TelemetryReducer::ReduceInPlace(game, *ev, ctx).effects;
            return effects;
        }
    };

    struct TestTelemetryReducer : public ::TelemetryReducer {
        std::shared_ptr<TestState> state;
        explicit TestTelemetryReducer(std::shared_ptr<TestState> s) : state(std::move(s)) {}
        SideEffects Reduce(std::string_view eventName, const nlohmann::json& data) {
            return state->Reduce(eventName, data);
        }
        SideEffects ConfirmPendingDestroyedMatch(const std::string& matchGuid, bool won, const ReducerContext& c = {}) {
            return ::TelemetryReducer::ConfirmPendingDestroyedMatch(state->game, matchGuid, won, c.nowMs > 0 ? c : state->ctx);
        }
        void OnTelemetryDisconnected() {
            ::TelemetryReducer::OnTelemetryDisconnected(state->game);
        }
    };
} // namespace

#define SessionState TestState
#define TelemetryReducer TestTelemetryReducer
#include <memory>

namespace {
    void StartRankedOnesMatch(
        TelemetryReducer& reducer,
        const std::shared_ptr<SessionState>& state,
        const std::string& matchGuid,
        int localScore,
        int opponentScore,
        bool startRound = true,
        bool spectator = false,
        bool emitMatchCreated = true) {
        state->game.myPrimaryId = "Steam|1";
        state->game.roster["Steam|1"] =
            PlayerData{
                .primaryId = "Steam|1",
                .name = "P1",
                .team = 0,
                .mmr = 1200,
                .playlists = {{"1v1", 1200}},
                .playlistMatches = {{"1v1", 50}}};
        if (emitMatchCreated) {
            reducer.Reduce(
                std::string(Constants::EVT_MATCH_CREATED),
                nlohmann::json{{"MatchGuid", matchGuid}});
        }
        reducer.Reduce(
            std::string(Constants::EVT_UPDATE_STATE),
            nlohmann::json{
                {"Game",
                 {{"Arena", "Stadium_P"},
                  {"PlaylistId", 10},
                  {"bReplay", false},
                  {"bSpectator", spectator},
                  {"Teams",
                   nlohmann::json::array(
                       {{{"TeamNum", 0}, {"Score", localScore}},
                        {{"TeamNum", 1},
                         {"Score", opponentScore}}})}}},
                {"Players",
                 nlohmann::json::array(
                     {{{"PrimaryId", "Steam|1"},
                       {"TeamNum", 0},
                       {"Name", "P1"},
                       {"Boost", 100}},
                      {{"PrimaryId", "Steam|2"},
                       {"TeamNum", 1},
                       {"Name", "P2"}}})}});
        if (startRound) {
            reducer.Reduce(
                std::string(Constants::EVT_ROUND_STARTED),
                nlohmann::json{});
        }
    }

    void EnterGoalReplay(TelemetryReducer& reducer) {
        reducer.Reduce(
            std::string(Constants::EVT_UPDATE_STATE),
            nlohmann::json{
                {"Game",
                 {{"bReplay", true},
                  {"bSpectator", false}}}});
    }

    nlohmann::json CurrentMatchEvent(
        const std::shared_ptr<SessionState>& state,
        nlohmann::json data) {
        if (!data.contains("MatchGuid") &&
            !state->game.matchGuid.empty()) {
            data["MatchGuid"] = state->game.matchGuid;
        }
        return data;
    }
}

TEST(TelemetryReducerMatchValidation, SpectatorBugDoesNotCount) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    // 1. MatchCreated
    nlohmann::json matchCreatedData;
    matchCreatedData["MatchGuid"] = "spectator-bug-guid";
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), matchCreatedData);

    // 2. UpdateState with bSpectator = true
    nlohmann::json updateStateData;
    updateStateData["Game"]["bSpectator"] = true;
    updateStateData["Game"]["PlaylistId"] = 10;
    updateStateData["Players"] = nlohmann::json::array();

    nlohmann::json p1 = {{"PrimaryId", "Steam|1"}, {"TeamNum", 0}, {"Name", "P1"}};
    nlohmann::json p2 = {{"PrimaryId", "Steam|2"}, {"TeamNum", 1}, {"Name", "P2"}};
    updateStateData["Players"].push_back(p1);
    updateStateData["Players"].push_back(p2);

    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateData);

    // 3. MatchEnded
    nlohmann::json matchEndedData;
    matchEndedData["WinnerTeamNum"] = 0;
    SideEffects effects = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, matchEndedData));

    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);
    EXPECT_FALSE(effects.saveMatch);
    EXPECT_TRUE(state->game.lastMatchWasVoid);
    EXPECT_EQ(state->game.lastMatchVoidReason, "local_player_spectator_bug");
}

TEST(TelemetryReducerMatchValidation, RoundNeverStartedDoesNotCount) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    // 1. MatchCreated
    nlohmann::json matchCreatedData;
    matchCreatedData["MatchGuid"] = "noround-guid";
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), matchCreatedData);

    // 2. UpdateState with full lobby
    nlohmann::json updateStateData;
    updateStateData["Game"]["bSpectator"] = false;
    updateStateData["Game"]["PlaylistId"] = 10;
    updateStateData["Players"] = nlohmann::json::array();

    nlohmann::json p1 = {{"PrimaryId", "Steam|1"}, {"TeamNum", 0}, {"Name", "P1"}, {"Boost", 100}}; // Local
    nlohmann::json p2 = {{"PrimaryId", "Steam|2"}, {"TeamNum", 1}, {"Name", "P2"}};
    updateStateData["Players"].push_back(p1);
    updateStateData["Players"].push_back(p2);

    state->game.myPrimaryId = "Steam|1";

    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateData);

    // 3. MatchEnded (No RoundStarted event)
    nlohmann::json matchEndedData;
    matchEndedData["WinnerTeamNum"] = 0;

    SideEffects effects = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, matchEndedData));

    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);
    EXPECT_FALSE(effects.saveMatch);
    EXPECT_TRUE(state->game.lastMatchWasVoid);
    EXPECT_EQ(state->game.lastMatchVoidReason, "round_never_started");
}

TEST(TelemetryReducerMatchValidation, NormalWinCounts) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    // 1. MatchCreated
    nlohmann::json matchCreatedData;
    matchCreatedData["MatchGuid"] = "normal-win-guid";
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), matchCreatedData);

    // 2. UpdateState with full lobby
    nlohmann::json updateStateData;
    updateStateData["Game"]["bSpectator"] = false;
    updateStateData["Game"]["PlaylistId"] = 10;
    updateStateData["Players"] = nlohmann::json::array();

    nlohmann::json p1 = {{"PrimaryId", "Steam|1"}, {"TeamNum", 0}, {"Name", "P1"}, {"Boost", 100}}; // Local
    nlohmann::json p2 = {{"PrimaryId", "Steam|2"}, {"TeamNum", 1}, {"Name", "P2"}};
    updateStateData["Players"].push_back(p1);
    updateStateData["Players"].push_back(p2);

    state->game.myPrimaryId = "Steam|1";

    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateData);

    // 3. RoundStarted
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{});

    // 4. MatchEnded
    nlohmann::json matchEndedData;
    matchEndedData["WinnerTeamNum"] = 0; // Local team wins
    matchEndedData["Teams"] = nlohmann::json::array({nlohmann::json{{"TeamNum", 0}, {"Score", 3}},
                                                     nlohmann::json{{"TeamNum", 1}, {"Score", 2}}});

    state->game.roster["Steam|1"].playlists["1v1"] = 1200;

    SideEffects effects = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, matchEndedData));

    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);
    EXPECT_TRUE(effects.saveMatch);
    EXPECT_FALSE(state->game.lastMatchWasVoid);
    ASSERT_TRUE(effects.postMatchMmrRefresh.has_value());
    EXPECT_EQ(effects.postMatchMmrRefresh->matchGuid, "normal-win-guid");
    EXPECT_EQ(effects.postMatchMmrRefresh->playlist, "1v1");
    EXPECT_EQ(effects.postMatchMmrRefresh->previousMmr, 1200);
    EXPECT_TRUE(effects.postMatchMmrRefresh->previousMmrIsPlaylistSpecific);
    EXPECT_TRUE(effects.postMatchMmrRefresh->won);
}

TEST(TelemetryReducerMatchValidation, OnesMatchDoesNotTrackGoalParticipation) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    nlohmann::json matchCreatedData;
    matchCreatedData["MatchGuid"] = "ones-goal-participation-guid";
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), matchCreatedData);

    nlohmann::json updateStateData;
    updateStateData["Game"]["bSpectator"] = false;
    updateStateData["Game"]["PlaylistId"] = 10;
    updateStateData["Players"] = nlohmann::json::array();

    nlohmann::json p1 = {{"PrimaryId", "Steam|1"}, {"TeamNum", 0}, {"Name", "P1"}, {"Boost", 100}};
    nlohmann::json p2 = {{"PrimaryId", "Steam|2"}, {"TeamNum", 1}, {"Name", "P2"}};
    updateStateData["Players"].push_back(p1);
    updateStateData["Players"].push_back(p2);

    state->game.myPrimaryId = "Steam|1";

    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateData);
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{});

    state->game.score[0] = 2;
    state->game.score[1] = 1;
    state->game.currentMatch.goalsSelf = 2;

    nlohmann::json matchEndedData;
    matchEndedData["WinnerTeamNum"] = 0;

    SideEffects effects = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, matchEndedData));

    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_EQ(state->game.sessionTotals.teamGoals, 0);
    EXPECT_EQ(state->game.sessionTotals.goalParticipations, 0);
    EXPECT_TRUE(effects.saveMatch);
    EXPECT_FALSE(state->game.lastMatchWasVoid);
}

TEST(TelemetryReducerMatchValidation, NormalLossCounts) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    // 1. MatchCreated
    nlohmann::json matchCreatedData;
    matchCreatedData["MatchGuid"] = "normal-loss-guid";
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), matchCreatedData);

    // 2. UpdateState with full lobby
    nlohmann::json updateStateData;
    updateStateData["Game"]["bSpectator"] = false;
    updateStateData["Game"]["PlaylistId"] = 10;
    updateStateData["Players"] = nlohmann::json::array();

    nlohmann::json p1 = {{"PrimaryId", "Steam|1"}, {"TeamNum", 0}, {"Name", "P1"}, {"Boost", 100}}; // Local
    nlohmann::json p2 = {{"PrimaryId", "Steam|2"}, {"TeamNum", 1}, {"Name", "P2"}};
    updateStateData["Players"].push_back(p1);
    updateStateData["Players"].push_back(p2);

    state->game.myPrimaryId = "Steam|1";

    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateData);

    // 3. RoundStarted
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{});

    // 4. MatchEnded
    nlohmann::json matchEndedData;
    matchEndedData["WinnerTeamNum"] = 1; // Opponent team wins

    SideEffects effects = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, matchEndedData));

    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
    EXPECT_TRUE(effects.saveMatch);
    EXPECT_FALSE(state->game.lastMatchWasVoid);
    ASSERT_TRUE(effects.postMatchMmrRefresh.has_value());
    EXPECT_FALSE(effects.postMatchMmrRefresh->previousMmrIsPlaylistSpecific);
    EXPECT_FALSE(effects.postMatchMmrRefresh->won);
}

TEST(TelemetryReducerMatchValidation, DisconnectAfterValidStartCounts) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    // 1. MatchCreated
    nlohmann::json matchCreatedData;
    matchCreatedData["MatchGuid"] = "disconnect-guid";
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), matchCreatedData);

    // 2. UpdateState with full lobby (2v2)
    nlohmann::json updateStateData;
    updateStateData["Game"]["bSpectator"] = false;
    updateStateData["Game"]["PlaylistId"] = 11;
    updateStateData["Players"] = nlohmann::json::array();

    nlohmann::json p1 = {{"PrimaryId", "Steam|1"}, {"TeamNum", 0}, {"Name", "P1"}, {"Boost", 100}}; // Local
    nlohmann::json p2 = {{"PrimaryId", "Steam|2"}, {"TeamNum", 0}, {"Name", "P2"}};
    nlohmann::json p3 = {{"PrimaryId", "Steam|3"}, {"TeamNum", 1}, {"Name", "P3"}};
    nlohmann::json p4 = {{"PrimaryId", "Steam|4"}, {"TeamNum", 1}, {"Name", "P4"}};
    updateStateData["Players"].push_back(p1);
    updateStateData["Players"].push_back(p2);
    updateStateData["Players"].push_back(p3);
    updateStateData["Players"].push_back(p4);

    state->game.myPrimaryId = "Steam|1";

    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateData);

    // 3. RoundStarted
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{});

    // 4. UpdateState with one player missing (disconnect)
    nlohmann::json updateStateData2 = updateStateData;
    updateStateData2["Players"].erase(3); // Remove P4

    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateData2);

    // 5. MatchEnded
    nlohmann::json matchEndedData;
    matchEndedData["WinnerTeamNum"] = 0;

    SideEffects effects = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, matchEndedData));

    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_TRUE(effects.saveMatch);
    EXPECT_FALSE(state->game.lastMatchWasVoid);
}

TEST(TelemetryReducerMatchValidation, MatchSummaryResultSurvivesMatchDestroyed) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    nlohmann::json matchCreatedData;
    matchCreatedData["MatchGuid"] = "summary-survives-destroyed-guid";
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), matchCreatedData);

    nlohmann::json updateStateData;
    updateStateData["Game"]["bSpectator"] = false;
    updateStateData["Game"]["PlaylistId"] = 10;
    updateStateData["Players"] = nlohmann::json::array();
    updateStateData["Players"].push_back(nlohmann::json{{"PrimaryId", "Steam|1"}, {"TeamNum", 0}, {"Name", "P1"}, {"Boost", 100}});
    updateStateData["Players"].push_back(nlohmann::json{{"PrimaryId", "Steam|2"}, {"TeamNum", 1}, {"Name", "P2"}});

    state->game.myPrimaryId = "Steam|1";

    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateData);
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{});

    nlohmann::json matchEndedData;
    matchEndedData["WinnerTeamNum"] = 0;
    matchEndedData["Teams"] = nlohmann::json::array({nlohmann::json{{"TeamNum", 0}, {"Score", 3}},
                                                     nlohmann::json{{"TeamNum", 1}, {"Score", 2}}});

    reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, matchEndedData));
    reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));

    EXPECT_FALSE(state->game.inMatch);
    EXPECT_EQ(state->game.myTeam, -1);
    EXPECT_EQ(state->game.matchSummaryMyTeam, 0);
    EXPECT_EQ(state->game.matchSummaryWinnerTeam, 0);
    EXPECT_EQ(state->game.matchSummaryScore[0], 3);
    EXPECT_EQ(state->game.matchSummaryScore[1], 2);
    EXPECT_EQ(state->game.summaryMatchGeneration, state->game.activeMatchGeneration);
}

TEST(TelemetryReducerMatchValidation, ReturningPlayerCanFinishRankedMatch) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "fills-leaves-rejoins-guid"}});

    nlohmann::json updateStateDataFull;
    updateStateDataFull["Game"]["bSpectator"] = false;
    updateStateDataFull["Game"]["PlaylistId"] = 11;
    updateStateDataFull["Players"] = nlohmann::json::array({{{"PrimaryId", "Steam|1"}, {"TeamNum", 0}, {"Name", "P1"}, {"Boost", 100}},
                                                            {{"PrimaryId", "Steam|2"}, {"TeamNum", 0}, {"Name", "P2"}},
                                                            {{"PrimaryId", "Steam|3"}, {"TeamNum", 1}, {"Name", "P3"}},
                                                            {{"PrimaryId", "Steam|4"}, {"TeamNum", 1}, {"Name", "P4"}}});

    state->game.myPrimaryId = "Steam|1";

    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateDataFull);
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{});

    // Player leaves
    nlohmann::json updateStateDataLeft = updateStateDataFull;
    updateStateDataLeft["Players"].erase(3); // Remove P4
    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateDataLeft);

    // Player rejoins
    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateDataFull);

    nlohmann::json matchEndedData;
    matchEndedData["WinnerTeamNum"] = 0;
    SideEffects effects = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, matchEndedData));

    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_FALSE(state->game.lastMatchWasVoid);
}

TEST(TelemetryReducerMatchValidation, LeadingLocalForfeitIsLossNotScoreboardWin) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "early-leading-forfeit-guid", 2, 1);

    SideEffects effects = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{{"bLocalPlayerForfeit", true}}));

    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
    ASSERT_TRUE(effects.saveMatch);
    EXPECT_EQ(effects.saveSnapshot.matchGuid,
              "early-leading-forfeit-guid");
    EXPECT_EQ(effects.saveSnapshot.winnerTeam, 1);
    EXPECT_EQ(effects.saveSnapshot.myTeam, 0);
    EXPECT_FALSE(effects.pendingDestroyedMatch.has_value());
}

TEST(TelemetryReducerMatchValidation, TrailingLocalForfeitUsesExplicitLossPath) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "early-trailing-forfeit-guid", 1, 2);

    SideEffects effects = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{{"bLocalPlayerForfeit", true}}));

    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
    ASSERT_TRUE(effects.saveMatch);
    EXPECT_EQ(effects.saveSnapshot.winnerTeam, 1);
    EXPECT_EQ(effects.saveSnapshot.score[0], 1);
    EXPECT_EQ(effects.saveSnapshot.score[1], 2);
}

TEST(TelemetryReducerMatchValidation, TrailingDoublesExitSavesOneLossBeforeRankRefresh) {
    for (const int team : {0, 1}) {
        SCOPED_TRACE(team);
        auto state = std::make_shared<SessionState>();
        TelemetryReducer reducer(state);
        state->game.myPrimaryId = "Steam|1";
        reducer.Reduce(Constants::EVT_MATCH_CREATED, {{"MatchGuid", "forfeit"}});
        const int ours = team == 0 ? 1 : 2;
        const auto teams = nlohmann::json::array({{{"TeamNum", 1 - team}, {"Score", 4}}, {{"TeamNum", team}, {"Score", ours}}});
        reducer.Reduce(Constants::EVT_UPDATE_STATE, {{"Game", {{"Arena", "Stadium_P"}, {"PlaylistId", 11}, {"Teams", teams}}},
                                                     {"Players", nlohmann::json::array({{{"PrimaryId", "Steam|1"}, {"Name", "Me"}, {"TeamNum", team}},
                                                                                        {{"PrimaryId", "Steam|2"}, {"Name", "Mate"}, {"TeamNum", team}},
                                                                                        {{"PrimaryId", "Steam|3"}, {"Name", "Opponent"}, {"TeamNum", 1 - team}},
                                                                                        {{"PrimaryId", "Steam|4"}, {"Name", "Rival"}, {"TeamNum", 1 - team}}})}});
        reducer.Reduce(Constants::EVT_ROUND_STARTED, {{"MatchGuid", "forfeit"}});
        if (team == 0) EnterGoalReplay(reducer);

        const auto exit = reducer.Reduce(Constants::EVT_MATCH_DESTROYED, {{"MatchGuid", "forfeit"}});
        ASSERT_TRUE(exit.saveMatch);
        EXPECT_FALSE(exit.saveSnapshot.resultPending);
        EXPECT_EQ(exit.saveSnapshot.winnerTeam, 1 - team);
        EXPECT_EQ(exit.saveSnapshot.score[team], ours);
        EXPECT_EQ(exit.saveSnapshot.score[1 - team], 4);
        EXPECT_FALSE(exit.provisionalSaveSnapshot);
        EXPECT_FALSE(exit.pendingDestroyedMatch);
        EXPECT_TRUE(state->game.pendingDestroyedMatches.empty());
        ASSERT_TRUE(exit.postMatchMmrRefresh);
        EXPECT_EQ(exit.postMatchMmrRefresh->playlist, "2v2");
        EXPECT_FALSE(exit.postMatchMmrRefresh->won);
        EXPECT_EQ(state->game.sessionTotals.losses, 1);
        EXPECT_EQ(state->game.sessionGamemodes.at("2v2").losses, 1);

        reducer.Reduce(Constants::EVT_MATCH_CREATED, {{"MatchGuid", "next"}});
        EXPECT_FALSE(reducer.Reduce(Constants::EVT_MATCH_ENDED, {{"MatchGuid", "forfeit"}, {"WinnerTeamNum", 1 - team}}).saveMatch);
        EXPECT_FALSE(reducer.Reduce(Constants::EVT_MATCH_DESTROYED, {{"MatchGuid", "forfeit"}}).saveMatch);
        EXPECT_EQ(state->game.matchGuid, "next");
        EXPECT_FALSE(state->game.matchFinalized);
        EXPECT_EQ(state->game.sessionTotals.losses, 1);
        EXPECT_EQ(state->game.sessionTotals.wins, 0);
    }
}

TEST(TelemetryReducerMatchValidation, ReportedWinnerOrOpponentForfeitOverridesTrailingScore) {
    for (const auto& event : {nlohmann::json{{"WinnerTeamNum", 0}},
                              nlohmann::json{{"Game", {{"WinnerTeamNum", 0}}}},
                              nlohmann::json{{"bForfeit", true}, {"ForfeitTeamNum", 1}}}) {
        auto state = std::make_shared<SessionState>();
        TelemetryReducer reducer(state);
        StartRankedOnesMatch(reducer, state, "trailing-win", 1, 4);
        const auto exit = reducer.Reduce(Constants::EVT_MATCH_DESTROYED, CurrentMatchEvent(state, event));
        ASSERT_TRUE(exit.saveMatch);
        EXPECT_EQ(exit.saveSnapshot.winnerTeam, 0);
        EXPECT_EQ(state->game.sessionTotals.wins, 1);
        EXPECT_EQ(state->game.sessionTotals.losses, 0);
    }
}

TEST(TelemetryReducerMatchValidation, IncompleteScoresCannotTurnATieIntoALoss) {
    for (const auto& teams : {nlohmann::json::array({{{"TeamNum", 1}, {"Score", 4}}}),
                              nlohmann::json::array({{{"TeamNum", 0}, {"Score", -1}}, {{"TeamNum", 1}, {"Score", 4}}}),
                              nlohmann::json::array({{{"TeamNum", 0}, {"Score", 1.5}}, {{"TeamNum", 1}, {"Score", 4}}}),
                              nlohmann::json::array({{{"TeamNum", 0}, {"Score", 1}}, {{"TeamNum", 1}, {"Score", 4}}, {{"TeamNum", 1}, {"Score", 3}}})}) {
        auto state = std::make_shared<SessionState>();
        TelemetryReducer reducer(state);
        StartRankedOnesMatch(reducer, state, "incomplete", 2, 2);
        reducer.Reduce(Constants::EVT_UPDATE_STATE, {{"Game", {{"Teams", teams}, {"bReplay", true}}}});
        const auto exit = reducer.Reduce(Constants::EVT_MATCH_DESTROYED, {{"MatchGuid", "incomplete"}, {"Teams", teams}});
        ASSERT_TRUE(exit.pendingDestroyedMatch);
        EXPECT_EQ(exit.pendingDestroyedMatch->score, (std::array<int, 2>{2, 2}));
        EXPECT_FALSE(exit.saveMatch);
        EXPECT_EQ(state->game.sessionTotals.losses, 0);
    }
}

TEST(TelemetryReducerMatchValidation, TiedDestructionWaitsForTrackerThenSavesLoss) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "early-tied-forfeit-guid", 3, 3);

    SideEffects destroyed = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));

    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);
    EXPECT_FALSE(destroyed.saveMatch);
    ASSERT_TRUE(destroyed.pendingDestroyedMatch.has_value());
    EXPECT_EQ(
        destroyed.pendingDestroyedMatch->matchGuid,
        "early-tied-forfeit-guid");
    EXPECT_EQ(
        state->game.lastMatchVoidReason,
        "destroyed_pending_tracker_confirmation");

    EXPECT_FALSE(state->game.finalizedSessionMatches);
    SideEffects confirmed =
        reducer.ConfirmPendingDestroyedMatch(
            "early-tied-forfeit-guid", false);
    ASSERT_TRUE(state->game.finalizedSessionMatches);
    ASSERT_EQ(state->game.finalizedSessionMatches->size(), 1u);
    EXPECT_FALSE(state->game.finalizedSessionMatches->front().win);
    EXPECT_EQ(state->game.finalizedSessionMatches->front().matchGuid, "early-tied-forfeit-guid");
    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
    ASSERT_TRUE(confirmed.saveMatch);
    EXPECT_EQ(confirmed.saveSnapshot.winnerTeam, 1);

    SideEffects duplicate =
        reducer.ConfirmPendingDestroyedMatch(
            "early-tied-forfeit-guid", false);
    EXPECT_FALSE(duplicate.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
    EXPECT_EQ(state->game.finalizedSessionMatches->size(), 1u);
    state->game.StartNewSession(100);
    EXPECT_FALSE(state->game.finalizedSessionMatches);
}

TEST(TelemetryReducerMatchValidation, LateDestroyedConfirmationKeepsCurrentOvertimeAndPause) {
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(reducer, state, "previous-destroyed", 1, 1);
    const auto destroyed = reducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));
    ASSERT_TRUE(destroyed.pendingDestroyedMatch);

    StartRankedOnesMatch(reducer, state, "current-overtime", 2, 2);
    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE),
                   CurrentMatchEvent(state, nlohmann::json{
                                                {"Game", {{"TimeSeconds", 0}, {"bOvertime", true}}}}));
    auto& game = state->game;
    ASSERT_TRUE(game.overtimeStartedAtMs);
    const auto overtimeStartedAt = *game.overtimeStartedAtMs;
    auto context = state->ctx;
    context.nowMs = overtimeStartedAt + 1000;
    ::TelemetryReducer::ReduceInPlace(
        game, TelemetryEvents::MatchPausedEvent{.matchGuid = game.matchGuid}, context);
    context.nowMs += 2000;
    ::TelemetryReducer::ReduceInPlace(
        game, TelemetryEvents::MatchUnpausedEvent{.matchGuid = game.matchGuid}, context);

    const auto confirmed = reducer.ConfirmPendingDestroyedMatch("previous-destroyed", false, context);
    ASSERT_TRUE(confirmed.saveMatch);
    EXPECT_EQ(confirmed.saveSnapshot.matchGuid, "previous-destroyed");
    EXPECT_EQ(game.overtimeStartedAtMs, overtimeStartedAt);
    EXPECT_FLOAT_EQ(game.PausedSecondsWithin(overtimeStartedAt, context.nowMs), 2.0f);
    EXPECT_EQ(game.sessionTotals.losses, 1);
    EXPECT_FALSE(game.matchFinalized);
    EXPECT_FALSE(game.summaryMatchGeneration);
}

TEST(TelemetryReducerMatchValidation, MatchEndedFollowedByMatchDestroyedDoesNotDoubleSave) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "normal-ended-then-destroyed-guid"}});

    nlohmann::json updateStateData;
    updateStateData["Game"]["bSpectator"] = false;
    updateStateData["Game"]["PlaylistId"] = 10;
    updateStateData["Players"] = nlohmann::json::array({{{"PrimaryId", "Steam|1"}, {"TeamNum", 0}, {"Name", "P1"}, {"Boost", 100}},
                                                        {{"PrimaryId", "Steam|2"}, {"TeamNum", 1}, {"Name", "P2"}}});
    state->game.myPrimaryId = "Steam|1";

    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateData);
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{});

    state->game.score[0] = 2;
    state->game.score[1] = 1;
    state->game.localPlayerWasActive = true;

    nlohmann::json matchEndedData;
    matchEndedData["WinnerTeamNum"] = 0;
    SideEffects effects1 = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, matchEndedData));

    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_TRUE(effects1.saveMatch);
    EXPECT_FALSE(state->game.lastMatchWasVoid);

    SideEffects effects2 = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));

    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_FALSE(effects2.saveMatch);
}

TEST(TelemetryReducerMatchValidation, ConfirmationKeepsUnknownWinnerForUnknownLocalTeam) {
    for (const bool won : {false, true}) {
        auto state = std::make_shared<SessionState>();
        TelemetryReducer reducer(state);
        state->game.matchGuid = "unknown-team";
        CapturedMatch match;
        match.matchGuid = state->game.matchGuid;
        match.playlistId = 10;
        match.myTeam = -1;
        state->game.pendingDestroyedMatches.emplace(match.matchGuid, match);
        reducer.ConfirmPendingDestroyedMatch(match.matchGuid, won);
        EXPECT_EQ(state->game.matchSummaryWinnerTeam, -1);
        EXPECT_EQ(state->game.lastMatchVoidReason, "invalid_winner");
        EXPECT_TRUE(state->game.matchFinalized);
    }
}

TEST(TelemetryReducerMatchValidation, DelayedMatchEndedResolvesPendingMatchExactlyOnce) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "delayed-ended-guid", 2, 1);

    SideEffects destroyed = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));
    ASSERT_TRUE(destroyed.pendingDestroyedMatch.has_value());
    EXPECT_FALSE(destroyed.saveMatch);

    SideEffects ended = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                             {"MatchGuid", "delayed-ended-guid"},
                                                                                                             {"WinnerTeamNum", 1}}));
    ASSERT_TRUE(ended.saveMatch);
    ASSERT_TRUE(ended.resolvedDestroyedMatch.has_value());
    EXPECT_EQ(
        ended.resolvedDestroyedMatch->matchGuid,
        "delayed-ended-guid");
    EXPECT_FALSE(ended.resolvedDestroyedMatch->won);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);

    SideEffects duplicateEnded = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                                      {"MatchGuid", "delayed-ended-guid"},
                                                                                                                      {"WinnerTeamNum", 1}}));
    SideEffects duplicateDestroyed = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));
    SideEffects duplicateConfirmation =
        reducer.ConfirmPendingDestroyedMatch(
            "delayed-ended-guid", false);

    EXPECT_FALSE(duplicateEnded.saveMatch);
    EXPECT_FALSE(duplicateDestroyed.saveMatch);
    EXPECT_FALSE(duplicateConfirmation.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
}

TEST(TelemetryReducerMatchValidation, StaleMatchEndedDoesNotFinalizeNextMatch) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "stale-ended-match-a", 1, 1);

    SideEffects destroyedA = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));
    ASSERT_TRUE(destroyedA.pendingDestroyedMatch.has_value());
    SideEffects confirmedA =
        reducer.ConfirmPendingDestroyedMatch(
            "stale-ended-match-a", false);
    ASSERT_TRUE(confirmedA.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);

    StartRankedOnesMatch(
        reducer, state, "stale-ended-match-b", 0, 0);
    ASSERT_EQ(state->game.matchGuid, "stale-ended-match-b");
    ASSERT_FALSE(state->game.matchFinalized);

    SideEffects staleA = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                              {"MatchGuid", "stale-ended-match-a"},
                                                                                                              {"WinnerTeamNum", 0},
                                                                                                              {"Teams",
                                                                                                               nlohmann::json::array(
                                                                                                                   {{{"TeamNum", 0}, {"Score", 5}},
                                                                                                                    {{"TeamNum", 1}, {"Score", 0}}})}}));

    EXPECT_FALSE(staleA.saveMatch);
    EXPECT_FALSE(staleA.resolvedDestroyedMatch.has_value());
    EXPECT_EQ(state->game.matchGuid, "stale-ended-match-b");
    EXPECT_FALSE(state->game.matchFinalized);
    EXPECT_EQ(state->game.score[0], 0);
    EXPECT_EQ(state->game.score[1], 0);
    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);

    SideEffects endedB = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                              {"MatchGuid", "stale-ended-match-b"},
                                                                                                              {"WinnerTeamNum", 0},
                                                                                                              {"Teams",
                                                                                                               nlohmann::json::array(
                                                                                                                   {{{"TeamNum", 0}, {"Score", 2}},
                                                                                                                    {{"TeamNum", 1}, {"Score", 1}}})}}));

    ASSERT_TRUE(endedB.saveMatch);
    EXPECT_EQ(
        endedB.saveSnapshot.matchGuid,
        "stale-ended-match-b");
    EXPECT_EQ(endedB.saveSnapshot.winnerTeam, 0);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
}

TEST(TelemetryReducerMatchValidation, DestroyedCompetitiveMatchAppearsInHistoryWhileTrackerPending) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "pending-history-guid", 4, 2);
    state->game.regulationClockStart = 300.0f;
    state->game.regulationClockLatest = 120.0f;

    SideEffects effects = reducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        CurrentMatchEvent(state, nlohmann::json{}));

    ASSERT_TRUE(effects.pendingDestroyedMatch.has_value());
    EXPECT_FALSE(effects.saveMatch);
    ASSERT_TRUE(effects.provisionalSaveSnapshot.has_value());
    EXPECT_TRUE(effects.provisionalSaveSnapshot->resultPending);
    EXPECT_EQ(effects.provisionalSaveSnapshot->matchGuid, "pending-history-guid");
    EXPECT_EQ(effects.provisionalSaveSnapshot->playlistId, 10);
    EXPECT_EQ(effects.provisionalSaveSnapshot->score[0], 4);
    EXPECT_EQ(effects.provisionalSaveSnapshot->score[1], 2);
    EXPECT_GT(effects.provisionalSaveSnapshot->endedAtUnixMs, 0);
    EXPECT_FLOAT_EQ(effects.provisionalSaveSnapshot->durationSeconds, 180.0f);
    EXPECT_FLOAT_EQ(state->game.pendingDestroyedMatches.at("pending-history-guid").durationSeconds, 180.0f);
    EXPECT_FALSE(state->game.regulationClockStart.has_value());
    EXPECT_EQ(effects.provisionalSaveSnapshot->winnerTeam, effects.provisionalSaveSnapshot->myTeam);
    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);
}

TEST(TelemetryReducerMatchValidation, ExitAfterTheFinalWhistleIsMarkedFinished) {
    Storage::InitializeEnvironment();
    struct Case {
        int ours;
        int theirs;
        float clock;
        bool overtime;
        bool finished;
    };
    for (const auto& [ours, theirs, clock, overtime, finished] :
         {Case{3, 2, 0.0f, false, true}, Case{3, 2, 45.0f, false, false}, Case{2, 2, 0.0f, false, false},
          Case{3, 2, 0.0f, true, true}, Case{2, 2, 0.0f, true, false}}) {
        SCOPED_TRACE(testing::Message() << ours << "-" << theirs << " at " << clock << (overtime ? " OT" : ""));
        auto state = std::make_shared<SessionState>();
        TelemetryReducer reducer(state);
        StartRankedOnesMatch(reducer, state, "whistle-guid", ours, theirs);
        state->game.regulationClockStart = 300.0f;
        state->game.regulationClockLatest = clock;
        if (overtime) state->game.overtimeStartedAtMs = 1;
        const auto effects = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));
        ASSERT_TRUE(effects.pendingDestroyedMatch);
        EXPECT_EQ(effects.pendingDestroyedMatch->finishedBeforeExit, finished);
    }
}

TEST(TelemetryReducerMatchValidation, DuplicateMatchDestroyedKeepsOnePendingRecord) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "duplicate-destroyed-guid", 1, 0);

    SideEffects first = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));
    SideEffects second = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));

    ASSERT_TRUE(first.pendingDestroyedMatch.has_value());
    EXPECT_FALSE(second.pendingDestroyedMatch.has_value());
    EXPECT_FALSE(first.saveMatch);
    EXPECT_FALSE(second.saveMatch);
    ASSERT_TRUE(first.provisionalSaveSnapshot);
    EXPECT_TRUE(first.provisionalSaveSnapshot->resultPending);
    EXPECT_FALSE(second.provisionalSaveSnapshot);
    EXPECT_EQ(state->game.pendingDestroyedMatches.size(), 1u);

    SideEffects confirmed =
        reducer.ConfirmPendingDestroyedMatch(
            "duplicate-destroyed-guid", false);
    ASSERT_TRUE(confirmed.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
}

TEST(TelemetryReducerMatchValidation, DestroyedMatchConfirmedAfterSessionEndsCountsTowardItsRecap) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "ended-session-destroyed-guid", 1, 0);

    SideEffects destroyed = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));
    ASSERT_TRUE(destroyed.pendingDestroyedMatch.has_value());
    {
        std::unique_lock gameLock(state->game.mutex);
        state->game.sessionTotals.wins = 1;
        ASSERT_TRUE(state->startNewSessionLocked(1700000000));
    }

    SideEffects confirmed =
        reducer.ConfirmPendingDestroyedMatch(
            "ended-session-destroyed-guid", false);
    ASSERT_TRUE(confirmed.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);
    EXPECT_TRUE(state->game.sessionGamemodes.empty());
    EXPECT_EQ(state->game.lastSessionRecap.totals.wins, 1);
    EXPECT_EQ(state->game.lastSessionRecap.totals.losses, 1);
}

TEST(TelemetryReducerMatchValidation, DestroyedBeforeRoundStartRemainsVoid) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "unstarted-destroyed-guid", 0, 0, false);

    SideEffects effects = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));

    EXPECT_FALSE(effects.saveMatch);
    EXPECT_FALSE(effects.pendingDestroyedMatch.has_value());
    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);
    EXPECT_EQ(state->game.lastMatchVoidReason, "round_never_started");
}

TEST(TelemetryReducerMatchValidation, SpectatorAndSavedReplayDestructionRemainVoid) {
    Storage::InitializeEnvironment();

    auto spectatorState = std::make_shared<SessionState>();
    TelemetryReducer spectatorReducer(spectatorState);
    StartRankedOnesMatch(
        spectatorReducer,
        spectatorState,
        "spectator-destroyed-guid",
        0,
        0,
        true,
        true);
    SideEffects spectatorEffects = spectatorReducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        CurrentMatchEvent(spectatorState, nlohmann::json{}));
    EXPECT_FALSE(spectatorEffects.saveMatch);
    EXPECT_FALSE(
        spectatorEffects.pendingDestroyedMatch.has_value());
    EXPECT_EQ(spectatorState->game.sessionTotals.losses, 0);

    auto replayState = std::make_shared<SessionState>();
    TelemetryReducer replayReducer(replayState);
    StartRankedOnesMatch(
        replayReducer,
        replayState,
        "replay-destroyed-guid",
        0,
        0);
    replayReducer.Reduce(
        std::string(Constants::EVT_REPLAY_CREATED),
        nlohmann::json{});
    SideEffects replayEffects = replayReducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        CurrentMatchEvent(replayState, nlohmann::json{}));
    EXPECT_FALSE(replayEffects.saveMatch);
    EXPECT_FALSE(replayEffects.pendingDestroyedMatch.has_value());
    EXPECT_EQ(replayState->game.sessionTotals.losses, 0);
    EXPECT_EQ(
        replayState->game.lastMatchVoidReason,
        "non_live_replay");
}

TEST(TelemetryReducerMatchValidation, LocalDepartureCreatesUnconfirmedPendingRecord) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "departure-pending-guid", 1, 1);

    reducer.Reduce(
        std::string(Constants::EVT_UPDATE_STATE),
        nlohmann::json{
            {"Game", {{"bReplay", false}, {"bSpectator", false}}},
            {"Players",
             nlohmann::json::array(
                 {{{"PrimaryId", "Steam|2"},
                   {"TeamNum", 1},
                   {"Name", "P2"}}})}});
    SideEffects effects = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));

    ASSERT_TRUE(effects.pendingDestroyedMatch.has_value());
    EXPECT_TRUE(
        effects.pendingDestroyedMatch->localPlayerDisappeared);
    EXPECT_FALSE(effects.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);
}

TEST(TelemetryReducerMatchValidation, OpponentLeavesMidMatchButRemainsInSavedSnapshot) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "opponent-left-guid"}});

    nlohmann::json updateStateDataFull;
    updateStateDataFull["Game"]["bSpectator"] = false;
    updateStateDataFull["Game"]["PlaylistId"] = 11;
    updateStateDataFull["Players"] = nlohmann::json::array({{{"PrimaryId", "Steam|1"}, {"TeamNum", 0}, {"Name", "P1"}, {"Boost", 100}},
                                                            {{"PrimaryId", "Steam|2"}, {"TeamNum", 0}, {"Name", "P2"}},
                                                            {{"PrimaryId", "Steam|3"}, {"TeamNum", 1}, {"Name", "P3"}},
                                                            {{"PrimaryId", "Steam|4"}, {"TeamNum", 1}, {"Name", "P4"}}});

    state->game.myPrimaryId = "Steam|1";

    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateDataFull);
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{});

    EXPECT_EQ(state->game.roster.size(), 4);

    std::this_thread::sleep_for(std::chrono::milliseconds(5100));

    nlohmann::json updateStateDataLeft = updateStateDataFull;
    updateStateDataLeft["Players"].erase(3); // Remove P4
    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateDataLeft);

    EXPECT_EQ(state->game.roster.count("Steam|4"), 0);
    EXPECT_EQ(state->game.roster.size(), 3);
    EXPECT_EQ(state->game.departedRoster.count("Steam|4"), 1);

    nlohmann::json matchEndedData;
    matchEndedData["WinnerTeamNum"] = 0;
    SideEffects effects = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, matchEndedData));

    EXPECT_TRUE(effects.saveMatch);
    EXPECT_FALSE(state->game.lastMatchWasVoid);

    EXPECT_EQ(effects.saveSnapshot.roster.size(), 4);
    EXPECT_EQ(effects.saveSnapshot.roster.count("Steam|4"), 1);
}

TEST(TelemetryReducerMatchValidation, OpponentForfeitFinalizesOnceAndOwnsOneGraphPoint) {
    Storage::InitializeEnvironment();
    const ConfigData originalConfig = Config::Read();
    Config::Update([](ConfigData& config) { config.enable_mmr_tracking = true; }, false);

    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    state->game.myPrimaryId = "Steam|1";
    state->game.roster["Steam|1"].playlists["1v1"] = 1200;
    state->game.roster["Steam|1"].playlistMatches["1v1"] = 50;
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED),
                   nlohmann::json{{"MatchGuid", "opponent-forfeit-guid"}});

    nlohmann::json updateStateData;
    updateStateData["Game"] = {
        {"bSpectator", false},
        {"PlaylistId", 10},
        {"Arena", "Stadium_P"},
        {"SecondsRemaining", 240}};
    updateStateData["Players"] = nlohmann::json::array(
        {{{"PrimaryId", "Steam|1"}, {"TeamNum", 0}, {"Name", "P1"}, {"Boost", 100}},
         {{"PrimaryId", "Steam|2"}, {"TeamNum", 1}, {"Name", "P2"}}});
    state->game.myPrimaryId = "Steam|1";
    reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), updateStateData);
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{});

    // A Tracker refresh can arrive before MatchEnded. Finalization must retain
    // the snapshot captured when this GUID started, not the mutable live roster.
    state->game.roster["Steam|1"].playlists["1v1"] = 1230;
    state->game.roster["Steam|1"].playlistMatches["1v1"] = 51;

    const nlohmann::json forfeitData = {
        {"WinnerTeamNum", 0},
        {"bForfeit", true},
        {"Teams", nlohmann::json::array(
                      {{{"TeamNum", 0}, {"Score", 0}},
                       {{"TeamNum", 1}, {"Score", 0}}})}};
    SideEffects firstEffects =
        reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, forfeitData));

    ASSERT_TRUE(firstEffects.saveMatch);
    EXPECT_EQ(firstEffects.saveSnapshot.matchGuid, "opponent-forfeit-guid");
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);
    ASSERT_TRUE(firstEffects.postMatchMmrRefresh.has_value());
    EXPECT_EQ(firstEffects.postMatchMmrRefresh->playlist, "1v1");
    EXPECT_EQ(firstEffects.postMatchMmrRefresh->previousMmr, 1200);
    EXPECT_EQ(firstEffects.postMatchMmrRefresh->previousMatches, 50);
    EXPECT_TRUE(firstEffects.postMatchMmrRefresh->previousMmrIsPlaylistSpecific);
    EXPECT_TRUE(firstEffects.postMatchMmrRefresh->won);

    SideEffects duplicateEffects =
        reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));
    EXPECT_FALSE(duplicateEffects.saveMatch);
    EXPECT_FALSE(duplicateEffects.postMatchMmrRefresh.has_value());
    EXPECT_EQ(state->game.sessionTotals.wins, 1);

    SessionCore core(*state);
    ScriptedRanks ranks(core, *state);
    const auto guid = firstEffects.postMatchMmrRefresh->matchGuid;
    ranks.Prepare(std::move(firstEffects));
    ranks.Reply(guid, 1200, 50);
    const auto points = PlaylistMatchPoints(*state, "1v1");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "opponent-forfeit-guid");
    EXPECT_EQ(points[0].mmr, 1209);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_FALSE(points[0].trackerCovered);

    Config::Update([&](ConfigData& config) { config = originalConfig; }, false);
}

TEST(TelemetryReducerMatchValidation, ExplicitGuidFinalizesCurrentMatchExactlyOnce) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "explicit-current-guid", 2, 1);

    const nlohmann::json ended = {
        {"MatchGuid", "explicit-current-guid"},
        {"WinnerTeamNum", 0}};
    SideEffects first = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, ended));
    SideEffects duplicate = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, ended));

    ASSERT_TRUE(first.saveMatch);
    EXPECT_EQ(
        first.saveSnapshot.matchGuid,
        "explicit-current-guid");
    EXPECT_FALSE(duplicate.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);
}

TEST(TelemetryReducerMatchValidation, ExplicitGuidFinalizesPendingMatchWithoutTouchingNewerMatch) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "pending-explicit-a", 1, 1);
    SideEffects destroyedA = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));
    ASSERT_TRUE(destroyedA.pendingDestroyedMatch.has_value());

    StartRankedOnesMatch(
        reducer, state, "pending-explicit-b", 0, 0);
    const uint64_t generationB =
        state->game.activeMatchGeneration;

    SideEffects endedA = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                              {"MatchGuid", "pending-explicit-a"},
                                                                                                              {"WinnerTeamNum", 1}}));

    ASSERT_TRUE(endedA.saveMatch);
    ASSERT_TRUE(endedA.resolvedDestroyedMatch.has_value());
    EXPECT_EQ(
        endedA.saveSnapshot.matchGuid,
        "pending-explicit-a");
    EXPECT_EQ(
        state->game.activeMatchGeneration,
        generationB);
    EXPECT_EQ(state->game.matchGuid, "pending-explicit-b");
    EXPECT_FALSE(state->game.matchFinalized);
    EXPECT_EQ(state->game.score[0], 0);
    EXPECT_EQ(state->game.score[1], 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);

    SideEffects duplicateA =
        reducer.ConfirmPendingDestroyedMatch(
            "pending-explicit-a", false);
    EXPECT_FALSE(duplicateA.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
}

TEST(TelemetryReducerMatchValidation, MissingGuidFinalizesOnlyUnambiguousCurrentMatchExactlyOnce) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(reducer, state, "", 3, 2);

    const nlohmann::json ended = {
        {"WinnerTeamNum", 0}};
    SideEffects first = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, ended));
    SideEffects duplicate = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, ended));

    ASSERT_TRUE(first.saveMatch);
    EXPECT_FALSE(duplicate.saveMatch);
    EXPECT_FALSE(duplicate.postMatchMmrRefresh.has_value());
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);
}

TEST(TelemetryReducerMatchValidation, MissingGuidCannotCrossPendingMatchGeneration) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "ambiguous-generation-a", 1, 1);
    const uint64_t generationA =
        state->game.activeMatchGeneration;
    SideEffects destroyedA = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));
    ASSERT_TRUE(destroyedA.pendingDestroyedMatch.has_value());

    StartRankedOnesMatch(
        reducer, state, "ambiguous-generation-b", 0, 0);
    const uint64_t generationB =
        state->game.activeMatchGeneration;
    ASSERT_GT(generationB, generationA);

    SideEffects ambiguous = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{
            {"WinnerTeamNum", 0},
            {"bForfeit", true},
            {"Teams",
             nlohmann::json::array(
                 {{{"TeamNum", 0}, {"Score", 5}},
                  {{"TeamNum", 1}, {"Score", 0}}})}});

    EXPECT_FALSE(ambiguous.saveMatch);
    EXPECT_FALSE(ambiguous.postMatchMmrRefresh.has_value());
    EXPECT_FALSE(
        ambiguous.resolvedDestroyedMatch.has_value());
    EXPECT_EQ(
        state->game.activeMatchGeneration,
        generationB);
    EXPECT_EQ(state->game.matchGuid, "ambiguous-generation-b");
    EXPECT_FALSE(state->game.matchFinalized);
    EXPECT_EQ(state->game.score[0], 0);
    EXPECT_EQ(state->game.score[1], 0);
    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);

    SideEffects confirmedA =
        reducer.ConfirmPendingDestroyedMatch(
            "ambiguous-generation-a", false);
    ASSERT_TRUE(confirmedA.saveMatch);
    EXPECT_EQ(
        confirmedA.saveSnapshot.matchGuid,
        "ambiguous-generation-a");
}

TEST(TelemetryReducerMatchValidation, NormalLifecycleSavesOnceAndStartsNextGenerationCleanly) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "normal-lifecycle-a", 2, 1);
    const uint64_t generationA =
        state->game.activeMatchGeneration;

    SideEffects endedA = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                              {"MatchGuid", "normal-lifecycle-a"},
                                                                                                              {"WinnerTeamNum", 0}}));
    SideEffects destroyedA = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                                      {"MatchGuid", "normal-lifecycle-a"}}));
    ASSERT_TRUE(endedA.saveMatch);
    EXPECT_FALSE(destroyedA.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);

    StartRankedOnesMatch(
        reducer, state, "normal-lifecycle-b", 0, 0);
    EXPECT_GT(state->game.activeMatchGeneration, generationA);
    EXPECT_EQ(state->game.matchGuid, "normal-lifecycle-b");
    EXPECT_FALSE(state->game.matchFinalized);
    EXPECT_EQ(state->game.score[0], 0);
    EXPECT_EQ(state->game.score[1], 0);
}

TEST(TelemetryReducerMatchValidation, EarlyExitDelayedMissingGuidEventDoesNotFinalizeNewMatch) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "early-exit-a", 2, 2);
    SideEffects destroyedA = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));
    ASSERT_TRUE(destroyedA.pendingDestroyedMatch.has_value());

    StartRankedOnesMatch(
        reducer, state, "early-exit-b", 0, 0);
    SideEffects delayed = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{{"WinnerTeamNum", 1}});

    EXPECT_FALSE(delayed.saveMatch);
    EXPECT_FALSE(delayed.postMatchMmrRefresh.has_value());
    EXPECT_EQ(state->game.matchGuid, "early-exit-b");
    EXPECT_FALSE(state->game.matchFinalized);
    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);

    SideEffects explicitA = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                                 {"MatchGuid", "early-exit-a"},
                                                                                                                 {"WinnerTeamNum", 1}}));
    ASSERT_TRUE(explicitA.saveMatch);

    SideEffects explicitB = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                                 {"MatchGuid", "early-exit-b"},
                                                                                                                 {"WinnerTeamNum", 0}}));
    ASSERT_TRUE(explicitB.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
}

TEST(TelemetryReducerMatchValidation, RepeatedMatchCreatedDoesNotAdvanceGeneration) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "generation-repeat-a", 0, 0);
    const uint64_t generationA =
        state->game.activeMatchGeneration;

    reducer.Reduce(
        std::string(Constants::EVT_MATCH_CREATED),
        nlohmann::json{
            {"MatchGuid", "generation-repeat-a"}});
    EXPECT_EQ(
        state->game.activeMatchGeneration,
        generationA);
    EXPECT_TRUE(state->game.roundEverStarted);

    reducer.Reduce(
        std::string(Constants::EVT_MATCH_CREATED),
        nlohmann::json{
            {"MatchGuid", "generation-repeat-b"}});
    EXPECT_GT(
        state->game.activeMatchGeneration,
        generationA);
    EXPECT_FALSE(state->game.roundEverStarted);
    EXPECT_EQ(state->game.matchGuid, "generation-repeat-b");
}

TEST(TelemetryReducerMatchValidation, MissingGuidMatchCreatedPreservesActiveIdentifiedLifecycle) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "partial-created-guid", 3, 2);
    const uint64_t generation =
        state->game.activeMatchGeneration;
    state->game.currentMatch.goals = 2;
    auto localPlayer =
        state->game.roster.find("Steam|1");
    ASSERT_NE(localPlayer, state->game.roster.end());
    localPlayer->second.goals = 1;
    ASSERT_EQ(
        state->game.preMatchMmrByGuid.count(
            "partial-created-guid"),
        1u);

    reducer.Reduce(
        std::string(Constants::EVT_MATCH_CREATED),
        nlohmann::json{});

    EXPECT_EQ(
        state->game.activeMatchGeneration, generation);
    EXPECT_EQ(
        state->game.matchGuid, "partial-created-guid");
    EXPECT_TRUE(state->game.inMatch);
    EXPECT_TRUE(state->game.roundEverStarted);
    EXPECT_EQ(state->game.playlistId, 10);
    EXPECT_TRUE(state->game.localPlayerWasActive);
    EXPECT_EQ(state->game.myPrimaryId, "Steam|1");
    EXPECT_EQ(state->game.myTeam, 0);
    EXPECT_EQ(state->game.score[0], 3);
    EXPECT_EQ(state->game.score[1], 2);
    EXPECT_EQ(state->game.currentMatch.goals, 2);
    ASSERT_NE(
        state->game.roster.find("Steam|1"),
        state->game.roster.end());
    EXPECT_EQ(
        state->game.roster.at("Steam|1").goals, 1);
    ASSERT_EQ(
        state->game.preMatchMmrByGuid.count(
            "partial-created-guid"),
        1u);
    EXPECT_EQ(
        state->game.preMatchMmrByGuid
            .at("partial-created-guid")
            .playlistMmrs.at("1v1"),
        1200);

    const nlohmann::json ended = {
        {"MatchGuid", "partial-created-guid"},
        {"WinnerTeamNum", 0}};
    SideEffects first = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED), ended);
    SideEffects duplicate = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED), ended);

    ASSERT_TRUE(first.saveMatch);
    EXPECT_EQ(
        first.saveSnapshot.matchGuid,
        "partial-created-guid");
    EXPECT_FALSE(duplicate.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
}

TEST(TelemetryReducerMatchValidation, LateMatchGuidEnrichmentPreservesActiveLifecycle) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(reducer, state, "", 2, 1);
    const uint64_t generation =
        state->game.activeMatchGeneration;
    state->game.currentMatch.shots = 4;
    auto localPlayer =
        state->game.roster.find("Steam|1");
    ASSERT_NE(localPlayer, state->game.roster.end());
    localPlayer->second.saves = 2;
    ASSERT_EQ(
        state->game.preMatchMmrByGuid.count(""), 1u);

    reducer.Reduce(
        std::string(Constants::EVT_MATCH_CREATED),
        nlohmann::json{
            {"MatchGuid", "late-enriched-guid"}});

    EXPECT_EQ(
        state->game.activeMatchGeneration, generation);
    EXPECT_EQ(
        state->game.matchGuid, "late-enriched-guid");
    EXPECT_TRUE(state->game.roundEverStarted);
    EXPECT_EQ(state->game.playlistId, 10);
    EXPECT_TRUE(state->game.localPlayerWasActive);
    EXPECT_EQ(state->game.myTeam, 0);
    EXPECT_EQ(state->game.score[0], 2);
    EXPECT_EQ(state->game.score[1], 1);
    EXPECT_EQ(state->game.currentMatch.shots, 4);
    EXPECT_EQ(
        state->game.roster.at("Steam|1").saves, 2);
    EXPECT_EQ(
        state->game.preMatchMmrByGuid.count(""), 0u);
    ASSERT_EQ(
        state->game.preMatchMmrByGuid.count(
            "late-enriched-guid"),
        1u);
    EXPECT_EQ(
        state->game.preMatchMmrByGuid
            .at("late-enriched-guid")
            .playlistMatches.at("1v1"),
        50);

    SideEffects ended = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{
            {"MatchGuid", "late-enriched-guid"},
            {"WinnerTeamNum", 0}});

    ASSERT_TRUE(ended.saveMatch);
    EXPECT_EQ(
        ended.saveSnapshot.matchGuid,
        "late-enriched-guid");
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
}

TEST(TelemetryReducerMatchValidation, InactiveMissingGuidMatchCreatedStartsOfflineLifecycle) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "departed-online-guid", 2, 1);
    const uint64_t onlineGeneration =
        state->game.activeMatchGeneration;
    SideEffects endedOnline = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        CurrentMatchEvent(
            state,
            nlohmann::json{{"WinnerTeamNum", 0}}));
    reducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        CurrentMatchEvent(state, nlohmann::json{}));
    ASSERT_TRUE(endedOnline.saveMatch);
    ASSERT_FALSE(state->game.inMatch);

    StartRankedOnesMatch(reducer, state, "", 1, 2);

    EXPECT_GT(
        state->game.activeMatchGeneration,
        onlineGeneration);
    EXPECT_TRUE(state->game.matchGuid.empty());
    EXPECT_TRUE(state->game.inMatch);
    EXPECT_TRUE(state->game.roundEverStarted);
    SideEffects endedOffline = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{{"WinnerTeamNum", 1}});

    ASSERT_TRUE(endedOffline.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
}

TEST(TelemetryReducerMatchValidation, StaleRoundStartCannotValidateAnotherGame) {
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(reducer, state, "next", 0, 0, false);
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{{"MatchGuid", "prior"}});
    EXPECT_FALSE(state->game.roundActive);
    EXPECT_FALSE(state->game.roundEverStarted);
    const auto end = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED),
                                    nlohmann::json{{"MatchGuid", "next"}, {"WinnerTeamNum", 0}});
    EXPECT_FALSE(end.saveMatch);
    EXPECT_EQ(state->game.lastMatchVoidReason, "round_never_started");
}

TEST(TelemetryReducerMatchValidation, ReconnectCannotApplyMissingGuidToNewIdentifiedMatch) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "reconnect-a", 1, 1);
    reducer.OnTelemetryDisconnected();

    StartRankedOnesMatch(
        reducer, state, "reconnect-b", 0, 0);

    SideEffects staleMissing = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{{"WinnerTeamNum", 1}});

    EXPECT_FALSE(staleMissing.saveMatch);
    EXPECT_FALSE(
        staleMissing.postMatchMmrRefresh.has_value());
    EXPECT_EQ(state->game.matchGuid, "reconnect-b");
    EXPECT_FALSE(state->game.matchFinalized);
    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);

    SideEffects endedB = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{
            {"MatchGuid", "reconnect-b"},
            {"WinnerTeamNum", 0}});
    ASSERT_TRUE(endedB.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
}

TEST(TelemetryReducerMatchValidation, StaleMatchDestroyedCannotFinalizeOrDestroyNewerMatch) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "stale-destroyed-a", 1, 1);
    SideEffects destroyedA = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));
    ASSERT_TRUE(destroyedA.pendingDestroyedMatch.has_value());

    StartRankedOnesMatch(
        reducer, state, "stale-destroyed-b", 0, 0);
    const uint64_t generationB =
        state->game.activeMatchGeneration;
    SideEffects staleDestroyedA = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                                           {"MatchGuid", "stale-destroyed-a"},
                                                                                                                           {"WinnerTeamNum", 1}}));

    EXPECT_FALSE(staleDestroyedA.saveMatch);
    EXPECT_FALSE(
        staleDestroyedA.pendingDestroyedMatch.has_value());
    EXPECT_EQ(state->game.matchGuid, "stale-destroyed-b");
    EXPECT_EQ(
        state->game.activeMatchGeneration,
        generationB);
    EXPECT_TRUE(state->game.inMatch);
    EXPECT_FALSE(state->game.matchFinalized);
    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);

    SideEffects confirmedA =
        reducer.ConfirmPendingDestroyedMatch(
            "stale-destroyed-a", false);
    ASSERT_TRUE(confirmedA.saveMatch);
    EXPECT_EQ(
        confirmedA.saveSnapshot.matchGuid,
        "stale-destroyed-a");
    EXPECT_TRUE(state->game.inMatch);
    EXPECT_FALSE(state->game.matchFinalized);
}

TEST(TelemetryReducerMatchValidation, ConfirmedDestroyedMatchStillBlocksDelayedMissingGuidTerminal) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "confirmed-before-delay-a", 1, 1);

    SideEffects destroyedA = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                                      {"MatchGuid", "confirmed-before-delay-a"}}));
    ASSERT_TRUE(destroyedA.pendingDestroyedMatch.has_value());
    SideEffects confirmedA =
        reducer.ConfirmPendingDestroyedMatch(
            "confirmed-before-delay-a", false);
    ASSERT_TRUE(confirmedA.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);

    StartRankedOnesMatch(
        reducer, state, "confirmed-before-delay-b", 0, 0);
    const uint64_t generationB =
        state->game.activeMatchGeneration;
    SideEffects delayedMissing = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{
            {"WinnerTeamNum", 1},
            {"bForfeit", true},
            {"Teams",
             nlohmann::json::array(
                 {{{"TeamNum", 0}, {"Score", 0}},
                  {{"TeamNum", 1}, {"Score", 5}}})}});

    EXPECT_FALSE(delayedMissing.saveMatch);
    EXPECT_FALSE(
        delayedMissing.postMatchMmrRefresh.has_value());
    EXPECT_EQ(
        state->game.activeMatchGeneration,
        generationB);
    EXPECT_EQ(
        state->game.matchGuid,
        "confirmed-before-delay-b");
    EXPECT_TRUE(state->game.inMatch);
    EXPECT_FALSE(state->game.matchFinalized);
    EXPECT_EQ(state->game.score[0], 0);
    EXPECT_EQ(state->game.score[1], 0);
    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);

    SideEffects endedB = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                              {"MatchGuid", "confirmed-before-delay-b"},
                                                                                                              {"WinnerTeamNum", 0}}));
    ASSERT_TRUE(endedB.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
}

TEST(TelemetryReducerMatchValidation, ExplicitPendingEndKeepsBarrierAgainstMissingDuplicate) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "explicit-then-missing-a", 1, 1);
    SideEffects destroyedA = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                                      {"MatchGuid", "explicit-then-missing-a"}}));
    ASSERT_TRUE(destroyedA.pendingDestroyedMatch.has_value());

    StartRankedOnesMatch(
        reducer, state, "explicit-then-missing-b", 0, 0);
    const uint64_t generationB =
        state->game.activeMatchGeneration;
    SideEffects explicitA = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                                 {"MatchGuid", "explicit-then-missing-a"},
                                                                                                                 {"WinnerTeamNum", 1}}));
    ASSERT_TRUE(explicitA.saveMatch);
    ASSERT_TRUE(explicitA.resolvedDestroyedMatch.has_value());
    EXPECT_EQ(state->game.sessionTotals.losses, 1);

    SideEffects missingDuplicateA = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{
            {"WinnerTeamNum", 1},
            {"bForfeit", true},
            {"Teams",
             nlohmann::json::array(
                 {{{"TeamNum", 0}, {"Score", 0}},
                  {{"TeamNum", 1}, {"Score", 5}}})}});

    EXPECT_FALSE(missingDuplicateA.saveMatch);
    EXPECT_FALSE(
        missingDuplicateA.postMatchMmrRefresh.has_value());
    EXPECT_EQ(
        state->game.activeMatchGeneration,
        generationB);
    EXPECT_EQ(
        state->game.matchGuid,
        "explicit-then-missing-b");
    EXPECT_TRUE(state->game.inMatch);
    EXPECT_FALSE(state->game.matchFinalized);
    EXPECT_EQ(state->game.score[0], 0);
    EXPECT_EQ(state->game.score[1], 0);
    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);

    SideEffects endedB = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                              {"MatchGuid", "explicit-then-missing-b"},
                                                                                                              {"WinnerTeamNum", 0}}));
    ASSERT_TRUE(endedB.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
}

TEST(TelemetryReducerMatchValidation, NormalDepartureKeepsBarrierAgainstDelayedMissingDuplicate) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "normal-departure-a", 2, 1);

    SideEffects endedA = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                              {"MatchGuid", "normal-departure-a"},
                                                                                                              {"WinnerTeamNum", 0}}));
    ASSERT_TRUE(endedA.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    SideEffects destroyedA = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                                      {"MatchGuid", "normal-departure-a"}}));
    EXPECT_FALSE(destroyedA.saveMatch);

    StartRankedOnesMatch(
        reducer, state, "normal-departure-b", 0, 0);
    const uint64_t generationB =
        state->game.activeMatchGeneration;
    SideEffects delayedDuplicateA = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{
            {"WinnerTeamNum", 1},
            {"bForfeit", true},
            {"Teams",
             nlohmann::json::array(
                 {{{"TeamNum", 0}, {"Score", 0}},
                  {{"TeamNum", 1}, {"Score", 5}}})}});

    EXPECT_FALSE(delayedDuplicateA.saveMatch);
    EXPECT_FALSE(
        delayedDuplicateA.postMatchMmrRefresh.has_value());
    EXPECT_EQ(
        state->game.activeMatchGeneration,
        generationB);
    EXPECT_EQ(state->game.matchGuid, "normal-departure-b");
    EXPECT_TRUE(state->game.inMatch);
    EXPECT_FALSE(state->game.matchFinalized);
    EXPECT_EQ(state->game.score[0], 0);
    EXPECT_EQ(state->game.score[1], 0);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);

    SideEffects endedB = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{
                                                                                                              {"MatchGuid", "normal-departure-b"},
                                                                                                              {"WinnerTeamNum", 0}}));
    ASSERT_TRUE(endedB.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 2);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);
}

TEST(TelemetryReducerMatchValidation, ConsecutiveCleanGuidlessMatchesFinalizeAndDepart) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    StartRankedOnesMatch(reducer, state, "", 2, 1);
    const uint64_t generationA =
        state->game.activeMatchGeneration;
    SideEffects endedA = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{{"WinnerTeamNum", 0}}));
    SideEffects destroyedA = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));
    ASSERT_TRUE(endedA.saveMatch);
    EXPECT_FALSE(destroyedA.saveMatch);
    EXPECT_FALSE(state->game.inMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);

    StartRankedOnesMatch(reducer, state, "", 1, 2);
    const uint64_t generationB =
        state->game.activeMatchGeneration;
    ASSERT_GT(generationB, generationA);
    SideEffects endedB = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), CurrentMatchEvent(state, nlohmann::json{{"WinnerTeamNum", 1}}));
    SideEffects destroyedB = reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), CurrentMatchEvent(state, nlohmann::json{}));

    ASSERT_TRUE(endedB.saveMatch);
    EXPECT_FALSE(destroyedB.saveMatch);
    EXPECT_FALSE(state->game.inMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);

    reducer.Reduce(
        std::string(Constants::EVT_MATCH_CREATED),
        nlohmann::json{});
    EXPECT_GT(
        state->game.activeMatchGeneration,
        generationB);
    EXPECT_TRUE(state->game.inMatch);
}

TEST(TelemetryReducerMatchValidation, MissingGuidMatchCreatedAfterReconnectPreservesIdentifiedLifecycle) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    StartRankedOnesMatch(
        reducer, state, "reconnect-identified-a", 1, 1);
    const uint64_t generation =
        state->game.activeMatchGeneration;
    reducer.OnTelemetryDisconnected();
    reducer.Reduce(
        std::string(Constants::EVT_MATCH_CREATED),
        nlohmann::json{});

    EXPECT_EQ(
        state->game.activeMatchGeneration, generation);
    EXPECT_EQ(
        state->game.matchGuid, "reconnect-identified-a");
    EXPECT_TRUE(state->game.roundEverStarted);

    SideEffects missing = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{{"WinnerTeamNum", 0}});
    EXPECT_FALSE(missing.saveMatch);
    EXPECT_FALSE(state->game.matchFinalized);

    SideEffects explicitEnd = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{
            {"MatchGuid", "reconnect-identified-a"},
            {"WinnerTeamNum", 0}});
    ASSERT_TRUE(explicitEnd.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
}

TEST(TelemetryReducerMatchValidation, StaleMatchEndedVoidGuidCannotAttachToNewGuidlessMatch) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "ended-void-match-a", 0, 0, false);

    SideEffects endedA = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        CurrentMatchEvent(
            state,
            nlohmann::json{{"WinnerTeamNum", 0}}));
    EXPECT_FALSE(endedA.saveMatch);
    EXPECT_EQ(
        state->game.lastMatchVoidReason,
        "round_never_started");
    reducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        CurrentMatchEvent(state, nlohmann::json{}));

    StartRankedOnesMatch(
        reducer, state, "", 1, 0, true, false, false);
    const uint64_t generationB =
        state->game.activeMatchGeneration;
    ASSERT_TRUE(state->game.matchGuid.empty());

    SideEffects staleA = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{
            {"MatchGuid", "ended-void-match-a"},
            {"WinnerTeamNum", 1}});
    EXPECT_FALSE(staleA.saveMatch);
    EXPECT_TRUE(state->game.matchGuid.empty());
    EXPECT_EQ(
        state->game.activeMatchGeneration,
        generationB);
    EXPECT_TRUE(state->game.inMatch);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);

    SideEffects endedB = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{
            {"MatchGuid", "ended-void-match-b"},
            {"WinnerTeamNum", 0}});
    ASSERT_TRUE(endedB.saveMatch);
    EXPECT_EQ(
        endedB.saveSnapshot.matchGuid,
        "ended-void-match-b");
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
}

TEST(TelemetryReducerMatchValidation, StaleVoidedGuidCannotAttachToNewGuidlessMatch) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "voided-match-a", 0, 0, false);
    SideEffects destroyedA = reducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        CurrentMatchEvent(state, nlohmann::json{}));
    EXPECT_FALSE(destroyedA.saveMatch);
    EXPECT_EQ(
        state->game.lastMatchVoidReason,
        "round_never_started");

    StartRankedOnesMatch(
        reducer, state, "", 1, 0, true, false, false);
    const uint64_t generationB =
        state->game.activeMatchGeneration;
    ASSERT_TRUE(state->game.matchGuid.empty());

    SideEffects staleA = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{
            {"MatchGuid", "voided-match-a"},
            {"WinnerTeamNum", 1}});
    EXPECT_FALSE(staleA.saveMatch);
    EXPECT_TRUE(state->game.matchGuid.empty());
    EXPECT_EQ(
        state->game.activeMatchGeneration,
        generationB);
    EXPECT_TRUE(state->game.inMatch);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);

    SideEffects endedB = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{
            {"MatchGuid", "active-match-b"},
            {"WinnerTeamNum", 0}});
    ASSERT_TRUE(endedB.saveMatch);
    EXPECT_EQ(
        endedB.saveSnapshot.matchGuid,
        "active-match-b");
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
}

TEST(TelemetryReducerMatchValidation, TerminalGuidEnrichesArenaStartedReplayForfeit) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "", 3, 2, true, false, false);
    const uint64_t generation =
        state->game.activeMatchGeneration;
    EnterGoalReplay(reducer);

    SideEffects destroyed = reducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        nlohmann::json{
            {"MatchGuid", "late-terminal-guid"},
            {"bLocalPlayerForfeit", true}});

    ASSERT_GT(generation, 0u);
    ASSERT_TRUE(destroyed.saveMatch);
    EXPECT_EQ(
        destroyed.saveSnapshot.matchGuid,
        "late-terminal-guid");
    ASSERT_TRUE(destroyed.postMatchMmrRefresh.has_value());
    EXPECT_EQ(
        destroyed.postMatchMmrRefresh->matchGuid,
        "late-terminal-guid");
    EXPECT_TRUE(
        destroyed.postMatchMmrRefresh->provisionalImmediately);
    EXPECT_FALSE(
        destroyed.pendingDestroyedMatch.has_value());
    EXPECT_FALSE(state->game.inMatch);
    EXPECT_EQ(
        state->game.activeMatchGeneration,
        generation);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
}

TEST(TelemetryReducerMatchValidation, GoalReplayForfeitFinalizesLossImmediately) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "goal-replay-forfeit-guid", 2, 3);
    EnterGoalReplay(reducer);

    SideEffects destroyed = reducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        CurrentMatchEvent(
            state,
            nlohmann::json{{"bLocalPlayerForfeit", true}}));

    ASSERT_TRUE(destroyed.saveMatch);
    EXPECT_FALSE(destroyed.pendingDestroyedMatch.has_value());
    ASSERT_TRUE(destroyed.postMatchMmrRefresh.has_value());
    EXPECT_TRUE(
        destroyed.postMatchMmrRefresh->provisionalImmediately);
    EXPECT_EQ(
        destroyed.saveSnapshot.matchGuid,
        "goal-replay-forfeit-guid");
    EXPECT_EQ(destroyed.saveSnapshot.winnerTeam, 1);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);

    SideEffects duplicateConfirmation =
        reducer.ConfirmPendingDestroyedMatch(
            "goal-replay-forfeit-guid", false);
    EXPECT_FALSE(duplicateConfirmation.saveMatch);
}

TEST(TelemetryReducerMatchValidation, GoalReplayEndsAndNormalMatchFinalizationIsUnchanged) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "goal-replay-continues-guid", 2, 1);
    EnterGoalReplay(reducer);

    reducer.Reduce(
        std::string(Constants::EVT_GOAL_SCORED),
        nlohmann::json{});
    reducer.Reduce(
        std::string(Constants::EVT_STATFEED),
        nlohmann::json{
            {"EventName", "Save"},
            {"MainTarget",
             {{"PrimaryId", "Steam|1"}, {"Name", "P1"}}}});
    EXPECT_EQ(state->game.currentMatch.goals, 0);
    EXPECT_EQ(state->game.currentMatch.saves, 0);

    reducer.Reduce(
        std::string(Constants::EVT_UPDATE_STATE),
        nlohmann::json{
            {"Game",
             {{"bReplay", false}, {"bSpectator", false}}}});
    reducer.Reduce(
        std::string(Constants::EVT_ROUND_STARTED),
        nlohmann::json{});
    SideEffects ended = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        CurrentMatchEvent(
            state,
            nlohmann::json{{"WinnerTeamNum", 0}}));
    SideEffects destroyed = reducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        CurrentMatchEvent(state, nlohmann::json{}));

    ASSERT_TRUE(ended.saveMatch);
    EXPECT_FALSE(destroyed.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.wins, 1);
    EXPECT_EQ(state->game.sessionTotals.losses, 0);
}

TEST(TelemetryReducerMatchValidation, LeadingGoalReplayForfeitCountsExplicitLossNotScore) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "leading-replay-forfeit-guid", 4, 1);
    EnterGoalReplay(reducer);

    SideEffects destroyed = reducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        CurrentMatchEvent(
            state,
            nlohmann::json{{"bLocalPlayerForfeit", true}}));

    ASSERT_TRUE(destroyed.saveMatch);
    EXPECT_FALSE(destroyed.pendingDestroyedMatch.has_value());
    EXPECT_EQ(destroyed.saveSnapshot.score[0], 4);
    EXPECT_EQ(destroyed.saveSnapshot.score[1], 1);
    EXPECT_EQ(destroyed.saveSnapshot.winnerTeam, 1);
    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
}

TEST(TelemetryReducerMatchValidation, TiedGoalReplayForfeitFinalizesExplicitLoss) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "tied-replay-forfeit-guid", 3, 3);
    EnterGoalReplay(reducer);

    SideEffects destroyed = reducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        CurrentMatchEvent(
            state,
            nlohmann::json{{"bLocalPlayerForfeit", true}}));

    ASSERT_TRUE(destroyed.saveMatch);
    EXPECT_FALSE(destroyed.pendingDestroyedMatch.has_value());
    EXPECT_EQ(destroyed.saveSnapshot.winnerTeam, 1);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
}

TEST(TelemetryReducerMatchValidation, GoalReplayDestructionStillRejectsUnstartedRound) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer,
        state,
        "replay-unstarted-guid",
        0,
        0,
        false);
    EnterGoalReplay(reducer);

    SideEffects destroyed = reducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        CurrentMatchEvent(state, nlohmann::json{}));

    EXPECT_FALSE(destroyed.saveMatch);
    EXPECT_FALSE(destroyed.pendingDestroyedMatch.has_value());
    EXPECT_EQ(
        state->game.lastMatchVoidReason,
        "round_never_started");
    EXPECT_EQ(state->game.sessionTotals.losses, 0);
}

TEST(TelemetryReducerMatchValidation, DuplicateGoalReplayDestructionSavesOnce) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "duplicate-replay-destroyed-guid", 2, 2);
    EnterGoalReplay(reducer);

    SideEffects first = reducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        CurrentMatchEvent(
            state,
            nlohmann::json{{"bLocalPlayerForfeit", true}}));
    SideEffects duplicate = reducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        nlohmann::json{
            {"MatchGuid", "duplicate-replay-destroyed-guid"},
            {"bLocalPlayerForfeit", true}});

    ASSERT_TRUE(first.saveMatch);
    EXPECT_FALSE(first.pendingDestroyedMatch.has_value());
    EXPECT_FALSE(duplicate.pendingDestroyedMatch.has_value());
    EXPECT_FALSE(duplicate.saveMatch);
    SideEffects duplicateConfirmation =
        reducer.ConfirmPendingDestroyedMatch(
            "duplicate-replay-destroyed-guid", false);
    EXPECT_FALSE(duplicateConfirmation.saveMatch);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
}

TEST(TelemetryReducerMatchValidation, DelayedEndAfterReplayForfeitCannotDuplicateMatch) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartRankedOnesMatch(
        reducer, state, "confirmed-replay-forfeit-guid", 3, 2);
    EnterGoalReplay(reducer);

    SideEffects destroyed = reducer.Reduce(
        std::string(Constants::EVT_MATCH_DESTROYED),
        CurrentMatchEvent(
            state,
            nlohmann::json{{"bLocalPlayerForfeit", true}}));
    ASSERT_TRUE(destroyed.saveMatch);

    SideEffects delayed = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{
            {"MatchGuid", "confirmed-replay-forfeit-guid"},
            {"WinnerTeamNum", 1},
            {"bForfeit", true}});

    EXPECT_FALSE(delayed.saveMatch);
    EXPECT_FALSE(delayed.postMatchMmrRefresh.has_value());
    EXPECT_EQ(state->game.sessionTotals.wins, 0);
    EXPECT_EQ(state->game.sessionTotals.losses, 1);
}

#undef SessionState
#undef TelemetryReducer
