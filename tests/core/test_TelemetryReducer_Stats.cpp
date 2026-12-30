#include <gtest/gtest.h>
#include <algorithm>
#include "core/reducer/TelemetryReducer.hpp"
#include "core/state/SessionState.hpp"
#include "core/config/Constants.hpp"
#include "utils/Storage.hpp"
#include "network/telemetry/MatchSummary.hpp"
#include "network/telemetry/TelemetryEvents.hpp"
#include <nlohmann/json.hpp>
#include "core/state/LiveMatchSnapshot.hpp"

namespace {
    struct TestState : public SessionState {
        struct GameProxy : public MatchState {
            mutable std::shared_mutex mutex;
        };
        GameProxy game;
        ReducerContext ctx = MakeReducerContext();
        bool clockOverridden = false;

        bool startNewSessionLocked(int64_t endedAtUnix) {
            return game.StartNewSession(endedAtUnix);
        }

        SideEffects Reduce(const std::string& eventName, const nlohmann::json& data) {
            if (clockOverridden) {
                const int64_t nowMs = ctx.nowMs;
                const double nowSeconds = ctx.nowSeconds;
                ctx = MakeReducerContext();
                ctx.nowMs = nowMs;
                ctx.nowSeconds = nowSeconds;
            } else {
                ctx = MakeReducerContext();
            }
            auto ev = TelemetryEvents::ParseEventFromJson(eventName, data.is_string() ? data.get<std::string>() : data.dump());
            if (!ev) return SideEffects{};
            return ::TelemetryReducer::ReduceInPlace(game, *ev, ctx).effects;
        }
    };

    struct TestTelemetryReducer : public ::TelemetryReducer {
        std::shared_ptr<TestState> state;
        std::function<std::chrono::steady_clock::time_point()> clockFn;
        explicit TestTelemetryReducer(std::shared_ptr<TestState> s) : state(std::move(s)) {}
        void SetClockForTests(std::function<std::chrono::steady_clock::time_point()> fn) {
            clockFn = std::move(fn);
        }
        SideEffects Reduce(const std::string& eventName, const nlohmann::json& data) {
            if (clockFn) {
                const auto tp = clockFn();
                state->clockOverridden = true;
                state->ctx.nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count();
                state->ctx.nowSeconds = std::chrono::duration<double>(tp.time_since_epoch()).count();
            }
            return state->Reduce(eventName, data);
        }
    };
} // namespace

#define SessionState TestState
#define TelemetryReducer TestTelemetryReducer
#include <memory>
#include <thread>
#include <chrono>

TEST(TelemetryReducerStats, CountsEpicSaveAsSave) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    state->game.inMatch = true;

    {
        std::unique_lock<std::shared_mutex> lock(state->game.mutex);
        state->game.myPrimaryId = "Steam|1";
        state->game.roster["Steam|1"] = PlayerData{
            .primaryId = "Steam|1",
            .name = "P1",
            .team = 0};
    }

    nlohmann::json statFeedData;
    statFeedData["EventName"] = "EpicSave";
    statFeedData["Player"] = {
        {"PrimaryId", "Steam|1"},
        {"Name", "P1"}};

    reducer.Reduce(std::string(Constants::EVT_STATFEED), statFeedData);

    std::shared_lock<std::shared_mutex> lock(state->game.mutex);
    EXPECT_EQ(state->game.currentMatch.saves, 1);
    EXPECT_EQ(state->game.currentMatch.savesSelf, 1);
    ASSERT_TRUE(state->game.roster.count("Steam|1"));
    EXPECT_EQ(state->game.roster["Steam|1"].saves, 1);
}

TEST(TelemetryReducerStats, AttributesNameOnlyEventPayloadsToRosterPlayersByNameAndTeam) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    state->game.inMatch = true;

    {
        std::unique_lock<std::shared_mutex> lock(state->game.mutex);
        state->game.myPrimaryId = "Steam|1";
        state->game.roster["Steam|1"] = PlayerData{.primaryId = "Steam|1", .name = "Me", .team = 0};
        state->game.roster["Epic|2"] = PlayerData{.primaryId = "Epic|2", .name = "Twin", .team = 0};
        state->game.roster["PS4|3"] = PlayerData{.primaryId = "PS4|3", .name = "Twin", .team = 1};
        state->game.roster["Unknown|Bot"] = PlayerData{.primaryId = "Unknown|Bot", .name = "Bot", .team = 1};
    }

    const auto statfeed = [&](const char* eventName, const char* name, int team) {
        nlohmann::json data;
        data["EventName"] = eventName;
        data["MainTarget"] = {{"Name", name}, {"Shortcut", 1}, {"TeamNum", team}};
        reducer.Reduce(std::string(Constants::EVT_STATFEED), data);
    };
    statfeed("Shot", "Me", 0);
    statfeed("Save", "Twin", 1);
    statfeed("Assist", "Twin", 0);
    statfeed("Demolish", "Bot", 1);

    nlohmann::json goal;
    goal["GoalSpeed"] = 80.0;
    goal["Scorer"] = {{"Name", "Me"}, {"Shortcut", 1}, {"TeamNum", 0}};
    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED), goal);

    nlohmann::json ambiguous;
    ambiguous["EventName"] = "Shot";
    ambiguous["MainTarget"] = {{"Name", "Twin"}};
    reducer.Reduce(std::string(Constants::EVT_STATFEED), ambiguous);

    std::shared_lock<std::shared_mutex> lock(state->game.mutex);
    EXPECT_EQ(state->game.roster["Steam|1"].shots, 1);
    EXPECT_EQ(state->game.roster["Steam|1"].goals, 1);
    EXPECT_EQ(state->game.currentMatch.shotsSelf, 1);
    EXPECT_EQ(state->game.currentMatch.goalsSelf, 1);
    EXPECT_EQ(state->game.roster["PS4|3"].saves, 1);
    EXPECT_EQ(state->game.roster["PS4|3"].shots, 0);
    EXPECT_EQ(state->game.roster["Epic|2"].assists, 1);
    EXPECT_EQ(state->game.roster["Epic|2"].shots, 0);
    EXPECT_EQ(state->game.roster["Unknown|Bot"].demos, 1);
    EXPECT_EQ(state->game.currentMatch.shots, 2);
}

TEST(TelemetryReducerStats, CapturesScoreboardScoreFromUpdateStateAndLeavesUnseenScoresUnknown) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    const auto update = [&](int myScore) {
        reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE),
                       nlohmann::json{{"Game", {{"Arena", "Stadium_P"}, {"bReplay", false}, {"bSpectator", false}}},
                                      {"Players",
                                       {{{"PrimaryId", "Steam|1"}, {"Name", "Me"}, {"TeamNum", 0}, {"Score", myScore}},
                                        {{"PrimaryId", "Epic|2"}, {"Name", "Opp"}, {"TeamNum", 1}}}}});
    };
    update(120);
    update(412);

    std::shared_lock<std::shared_mutex> lock(state->game.mutex);
    ASSERT_TRUE(state->game.roster.count("Steam|1"));
    EXPECT_EQ(state->game.roster["Steam|1"].score, 412);
    ASSERT_TRUE(state->game.roster.count("Epic|2"));
    EXPECT_EQ(state->game.roster["Epic|2"].score, -1);
    EXPECT_TRUE(state->game.departedRoster.empty());
}

TEST(TelemetryReducerStats, AddsDemoedSelfToSessionTotalsOnMatchEnd) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    {
        std::unique_lock<std::shared_mutex> lock(state->game.mutex);
        state->game.myPrimaryId = "Steam|1";
        state->game.myTeam = 0;
        state->game.inMatch = true;
        state->game.roundEverStarted = true;
        state->game.localPlayerWasActive = true;
        state->game.playlistId = 10;
        state->game.roster["Steam|1"] = PlayerData{
            .primaryId = "Steam|1",
            .name = "P1",
            .team = 0};
        state->game.roster["Steam|2"] = PlayerData{
            .primaryId = "Steam|2",
            .name = "P2",
            .team = 1};
    }

    nlohmann::json statFeedData;
    statFeedData["EventName"] = "Demolish";
    statFeedData["MainTarget"] = {
        {"PrimaryId", "Steam|2"},
        {"Name", "P2"}};
    statFeedData["SecondaryTarget"] = {
        {"PrimaryId", "Steam|1"},
        {"Name", "P1"}};
    reducer.Reduce(std::string(Constants::EVT_STATFEED), statFeedData);

    nlohmann::json matchEndedData;
    matchEndedData["WinnerTeamNum"] = 0;
    reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), matchEndedData);

    std::shared_lock<std::shared_mutex> lock(state->game.mutex);
    EXPECT_EQ(state->game.currentMatch.demoedSelf, 1);
    EXPECT_EQ(state->game.sessionTotals.demoed, 1);
}

TEST(TelemetryReducerStats, SessionDemolitionsDoNotDoubleCountFinalizedMatch) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    {
        std::unique_lock<std::shared_mutex> lock(state->game.mutex);
        state->game.myPrimaryId = "Steam|1";
        state->game.myTeam = 0;
        state->game.inMatch = true;
        state->game.roundEverStarted = true;
        state->game.localPlayerWasActive = true;
        state->game.playlistId = 10;
        state->game.sessionTotals.demos = 5;
        state->game.sessionTotals.demoed = 4;
        state->game.currentMatch.demosSelf = 3;
        state->game.currentMatch.demoedSelf = 2;
        state->game.roster["Steam|1"] = PlayerData{
            .primaryId = "Steam|1",
            .name = "P1",
            .team = 0};
        state->game.roster["Steam|2"] = PlayerData{
            .primaryId = "Steam|2",
            .name = "P2",
            .team = 1};

        const DemolitionCounts liveCounts =
            CalculateSessionDemolitionCounts(
                state->game.sessionTotals,
                state->game.currentMatch,
                state->game.matchFinalized);
        EXPECT_EQ(liveCounts.demos, 8);
        EXPECT_EQ(liveCounts.demoed, 6);
    }

    nlohmann::json matchEndedData;
    matchEndedData["WinnerTeamNum"] = 0;
    reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), matchEndedData);

    std::shared_lock<std::shared_mutex> lock(state->game.mutex);
    ASSERT_TRUE(state->game.matchFinalized);
    const DemolitionCounts finalCounts =
        CalculateSessionDemolitionCounts(
            state->game.sessionTotals,
            state->game.currentMatch,
            state->game.matchFinalized);
    EXPECT_EQ(state->game.sessionTotals.demos, 8);
    EXPECT_EQ(state->game.sessionTotals.demoed, 6);
    EXPECT_EQ(finalCounts.demos, 8);
    EXPECT_EQ(finalCounts.demoed, 6);
}

TEST(TelemetryReducerStats, SessionBoostUsesOnlyLocalPlayerAndFinalizesOnce) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    {
        std::unique_lock<std::shared_mutex> lock(state->game.mutex);
        state->game.myPrimaryId = "Steam|1";
        state->game.myTeam = 0;
        state->game.matchGuid = "boost-finalize-guid";
        state->game.inMatch = true;
        state->game.roundEverStarted = true;
        state->game.localPlayerWasActive = true;
        state->game.playlistId = 10;
        state->game.sessionTotals.boostPickedUp = 10;
        state->game.currentMatch.boostPickedUp = 125;
        state->game.currentMatch.boostPickedUpSelf = 25;
        state->game.roster["Steam|1"] = PlayerData{
            .primaryId = "Steam|1", .name = "P1", .team = 0};
        state->game.roster["Steam|2"] = PlayerData{
            .primaryId = "Steam|2", .name = "P2", .team = 1};

        EXPECT_EQ(
            CalculateSessionBoostPickedUp(
                state->game.sessionTotals,
                state->game.currentMatch,
                false),
            35);
    }

    SideEffects effects = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{{"MatchGuid", "boost-finalize-guid"},
                       {"WinnerTeamNum", 0}});

    ASSERT_TRUE(effects.saveMatch);
    std::shared_lock<std::shared_mutex> lock(state->game.mutex);
    EXPECT_EQ(state->game.sessionTotals.boostPickedUp, 35);
    EXPECT_EQ(
        CalculateSessionBoostPickedUp(
            state->game.sessionTotals,
            state->game.currentMatch,
            state->game.matchFinalized),
        35);
}

TEST(TelemetryReducerStats, VoidedMatchDoesNotLeakLiveBoostIntoSessionTotal) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    {
        std::unique_lock<std::shared_mutex> lock(state->game.mutex);
        state->game.myPrimaryId = "Steam|1";
        state->game.myTeam = 0;
        state->game.matchGuid = "boost-void-guid";
        state->game.inMatch = true;
        state->game.playlistId = 10;
        state->game.roundEverStarted = true;
        state->game.localPlayerWasActive = false; // forces a void result
        state->game.sessionTotals.boostPickedUp = 10;
        state->game.currentMatch.boostPickedUp = 125;
        state->game.currentMatch.boostPickedUpSelf = 25;
        state->game.roster["Steam|1"] = PlayerData{
            .primaryId = "Steam|1", .name = "P1", .team = 0};
    }

    SideEffects effects = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{{"MatchGuid", "boost-void-guid"},
                       {"WinnerTeamNum", 0}});

    EXPECT_FALSE(effects.saveMatch);
    std::shared_lock<std::shared_mutex> lock(state->game.mutex);
    EXPECT_EQ(state->game.sessionTotals.boostPickedUp, 10);
}

TEST(TelemetryReducerStats, LifecycleEventsWriteSteadyClockTimestampsAndGoalReplayFlags) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "vis-guid-1"}});
    const int64_t matchStartMs = state->game.lastMatchStartMs;
    EXPECT_GT(matchStartMs, 0);
    EXPECT_EQ(state->game.firstCountdownOfMatchMs, 0);
    EXPECT_EQ(state->game.lastCountdownMs, 0);
    EXPECT_EQ(state->game.lastGoalMs, 0);
    EXPECT_EQ(state->game.lastMatchEndMs, 0);
    EXPECT_EQ(state->game.lastPodiumMs, 0);
    EXPECT_FALSE(state->game.inGoalReplay);

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    reducer.Reduce(std::string(Constants::EVT_MATCH_INITIALIZED), nlohmann::json{{"MatchGuid", "vis-guid-1"}});
    const int64_t firstCountdownMs = state->game.firstCountdownOfMatchMs;
    EXPECT_GE(firstCountdownMs, matchStartMs);
    EXPECT_EQ(state->game.lastCountdownMs, firstCountdownMs);

    // First UpdateState with Arena during initial countdown must preserve UI timestamps.
    reducer.Reduce(
        std::string(Constants::EVT_UPDATE_STATE),
        nlohmann::json{{"Game", {{"Arena", "Stadium_P"}, {"bReplay", false}, {"bSpectator", false}}}});
    EXPECT_EQ(state->game.lastMatchStartMs, matchStartMs);
    EXPECT_EQ(state->game.firstCountdownOfMatchMs, firstCountdownMs);

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    reducer.Reduce(std::string(Constants::EVT_COUNTDOWN_BEGIN), nlohmann::json{{"MatchGuid", "vis-guid-1"}});
    const int64_t round1CountdownMs = state->game.lastCountdownMs;
    EXPECT_EQ(state->game.firstCountdownOfMatchMs, firstCountdownMs);
    EXPECT_GE(round1CountdownMs, firstCountdownMs);

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{{"MatchGuid", "vis-guid-1"}});
    EXPECT_EQ(state->game.firstCountdownOfMatchMs, firstCountdownMs);
    EXPECT_EQ(state->game.lastCountdownMs, round1CountdownMs);

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED), nlohmann::json{{"MatchGuid", "vis-guid-1"}});
    const int64_t goalMs = state->game.lastGoalMs;
    EXPECT_GE(goalMs, round1CountdownMs);

    reducer.Reduce(std::string(Constants::EVT_GOAL_REPLAY_START), nlohmann::json{{"MatchGuid", "vis-guid-1"}});
    EXPECT_TRUE(state->game.inGoalReplay);

    // GoalReplayWillEnd is not a clear.
    reducer.Reduce(std::string(Constants::EVT_GOAL_REPLAY_WILL_END), nlohmann::json{{"MatchGuid", "vis-guid-1"}});
    EXPECT_TRUE(state->game.inGoalReplay);

    reducer.Reduce(std::string(Constants::EVT_GOAL_REPLAY_END), nlohmann::json{{"MatchGuid", "vis-guid-1"}});
    EXPECT_FALSE(state->game.inGoalReplay);

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{{"MatchGuid", "vis-guid-1"}, {"WinnerTeamNum", 0}});
    const int64_t matchEndMs = state->game.lastMatchEndMs;
    EXPECT_GE(matchEndMs, goalMs);
    EXPECT_FALSE(state->game.inGoalReplay);

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    reducer.Reduce(std::string(Constants::EVT_PODIUM_START), nlohmann::json{{"MatchGuid", "vis-guid-1"}});
    const int64_t podiumMs = state->game.lastPodiumMs;
    EXPECT_GE(podiumMs, matchEndMs);
    EXPECT_EQ(state->game.matchSummaryStartMs, podiumMs);
}

TEST(TelemetryReducerStats, SkippedGoalReplayClearsOnCountdownRoundMatchEndDestroyAndNewMatch) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "replay-clear-1"}});

    // Skipped replay cleared by next CountdownBegin.
    reducer.Reduce(std::string(Constants::EVT_GOAL_REPLAY_START), nlohmann::json{});
    EXPECT_TRUE(state->game.inGoalReplay);
    reducer.Reduce(std::string(Constants::EVT_COUNTDOWN_BEGIN), nlohmann::json{});
    EXPECT_FALSE(state->game.inGoalReplay);

    // Cleared by RoundStarted.
    reducer.Reduce(std::string(Constants::EVT_GOAL_REPLAY_START), nlohmann::json{});
    EXPECT_TRUE(state->game.inGoalReplay);
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{});
    EXPECT_FALSE(state->game.inGoalReplay);

    // Cleared by MatchEnded.
    reducer.Reduce(std::string(Constants::EVT_GOAL_REPLAY_START), nlohmann::json{});
    EXPECT_TRUE(state->game.inGoalReplay);
    reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED), nlohmann::json{{"MatchGuid", "replay-clear-1"}, {"WinnerTeamNum", 0}});
    EXPECT_FALSE(state->game.inGoalReplay);

    // Cleared by MatchDestroyed on an active match.
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "replay-clear-2"}});
    reducer.Reduce(std::string(Constants::EVT_GOAL_REPLAY_START), nlohmann::json{});
    EXPECT_TRUE(state->game.inGoalReplay);
    reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), nlohmann::json{{"MatchGuid", "replay-clear-2"}});
    EXPECT_FALSE(state->game.inGoalReplay);
    EXPECT_EQ(state->game.firstCountdownOfMatchMs, 0);

    // Cleared by new match while a goal replay is active in the prior match.
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "replay-clear-3"}});
    reducer.Reduce(std::string(Constants::EVT_GOAL_REPLAY_START), nlohmann::json{});
    EXPECT_TRUE(state->game.inGoalReplay);
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "replay-clear-4"}});
    EXPECT_FALSE(state->game.inGoalReplay);
}

TEST(TelemetryReducerStats, FirstCountdownFallbacksAndResetPerMatch) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    // Fallback 1: no MatchInitialized -> first CountdownBegin sets firstCountdownOfMatchMs.
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "fb-guid-1"}});
    reducer.Reduce(std::string(Constants::EVT_COUNTDOWN_BEGIN), nlohmann::json{{"MatchGuid", "fb-guid-1"}});
    const int64_t firstCd1 = state->game.firstCountdownOfMatchMs;
    ASSERT_GT(firstCd1, 0);
    EXPECT_EQ(state->game.lastCountdownMs, firstCd1);

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    reducer.Reduce(std::string(Constants::EVT_COUNTDOWN_BEGIN), nlohmann::json{{"MatchGuid", "fb-guid-1"}});
    EXPECT_EQ(state->game.firstCountdownOfMatchMs, firstCd1);
    EXPECT_GT(state->game.lastCountdownMs, firstCd1);

    // Fallback 2: new match via MatchDestroyed + RoundStarted with no countdown events.
    reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), nlohmann::json{{"MatchGuid", "fb-guid-1"}});
    EXPECT_EQ(state->game.firstCountdownOfMatchMs, 0);

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{{"MatchGuid", "fb-guid-2"}});
    const int64_t firstCd2 = state->game.firstCountdownOfMatchMs;
    EXPECT_GT(firstCd2, firstCd1);
    EXPECT_EQ(state->game.lastCountdownMs, firstCd2);

    // Reset via new GUID arriving on CountdownBegin without MatchCreated.
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    reducer.Reduce(std::string(Constants::EVT_COUNTDOWN_BEGIN), nlohmann::json{{"MatchGuid", "fb-guid-3"}});
    const int64_t firstCd3 = state->game.firstCountdownOfMatchMs;
    EXPECT_GT(firstCd3, firstCd2);
    EXPECT_EQ(state->game.lastGoalMs, 0);
}

TEST(TelemetryReducerStats, RejectedOrDuplicateTerminalEventsDoNotRestartVisibilityWindows) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "vis-term-1"}});
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{{"MatchGuid", "vis-term-1"}});

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{{"MatchGuid", "vis-term-1"}, {"WinnerTeamNum", 0}});
    const int64_t endMs = state->game.lastMatchEndMs;
    ASSERT_GT(endMs, 0);

    // Match-winning goal replay after MatchEnded (e.g. OT golden goal) still sets inGoalReplay
    // for the current match, while stale/other GUIDs are rejected.
    reducer.Reduce(std::string(Constants::EVT_GOAL_REPLAY_START), nlohmann::json{{"MatchGuid", "other-stale-guid"}});
    EXPECT_FALSE(state->game.inGoalReplay);

    reducer.Reduce(std::string(Constants::EVT_GOAL_REPLAY_START), nlohmann::json{{"MatchGuid", "vis-term-1"}});
    EXPECT_TRUE(state->game.inGoalReplay);
    reducer.Reduce(std::string(Constants::EVT_GOAL_REPLAY_END), nlohmann::json{{"MatchGuid", "vis-term-1"}});
    EXPECT_FALSE(state->game.inGoalReplay);

    // PodiumStart also clears an active post-MatchEnded goal replay and stamps lastPodiumMs.
    reducer.Reduce(std::string(Constants::EVT_GOAL_REPLAY_START), nlohmann::json{{"MatchGuid", "vis-term-1"}});
    EXPECT_TRUE(state->game.inGoalReplay);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    reducer.Reduce(std::string(Constants::EVT_PODIUM_START), nlohmann::json{{"MatchGuid", "vis-term-1"}});
    EXPECT_FALSE(state->game.inGoalReplay);
    const int64_t podiumMs = state->game.lastPodiumMs;
    ASSERT_GE(podiumMs, endMs);

    // Duplicate MatchEnded and PodiumStart for the already-finalized match must not overwrite timestamps.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{{"MatchGuid", "vis-term-1"}, {"WinnerTeamNum", 0}});
    EXPECT_EQ(state->game.lastMatchEndMs, endMs);

    reducer.Reduce(std::string(Constants::EVT_PODIUM_START), nlohmann::json{{"MatchGuid", "vis-term-1"}});
    EXPECT_EQ(state->game.lastPodiumMs, podiumMs);
    EXPECT_EQ(state->game.matchSummaryStartMs, podiumMs);

    // Late GoalScored for the finalized match must still be ignored.
    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED), nlohmann::json{{"MatchGuid", "vis-term-1"}});
    EXPECT_EQ(state->game.lastGoalMs, 0);

    // MatchDestroyed clears an active post-MatchEnded goal replay, and once inMatch == false
    // any late GoalReplayStart, MatchEnded, or PodiumStart is rejected.
    reducer.Reduce(std::string(Constants::EVT_GOAL_REPLAY_START), nlohmann::json{{"MatchGuid", "vis-term-1"}});
    EXPECT_TRUE(state->game.inGoalReplay);
    reducer.Reduce(std::string(Constants::EVT_MATCH_DESTROYED), nlohmann::json{{"MatchGuid", "vis-term-1"}});
    ASSERT_FALSE(state->game.inMatch);
    EXPECT_FALSE(state->game.inGoalReplay);

    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    reducer.Reduce(std::string(Constants::EVT_GOAL_REPLAY_START), nlohmann::json{{"MatchGuid", "vis-term-1"}});
    EXPECT_FALSE(state->game.inGoalReplay);
    reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{{"MatchGuid", "vis-late-guid"}, {"WinnerTeamNum", 0}});
    reducer.Reduce(std::string(Constants::EVT_PODIUM_START), nlohmann::json{{"MatchGuid", "vis-late-guid"}});
    EXPECT_EQ(state->game.lastMatchEndMs, endMs);
    EXPECT_EQ(state->game.lastPodiumMs, podiumMs);
}

TEST(TelemetryReducerStats, AuthoritativeUpdateStateCountersOverrideStatfeedAndAbsentFieldsFallBack) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "override-guid-1"}});
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{{"MatchGuid", "override-guid-1"}});
    {
        std::unique_lock<std::shared_mutex> lock(state->game.mutex);
        state->game.myPrimaryId = "Steam|1";
        state->game.myTeam = 0;
        state->game.roster["Steam|1"] = PlayerData{.primaryId = "Steam|1", .name = "Me", .team = 0};
        state->game.roster["Epic|2"] = PlayerData{.primaryId = "Epic|2", .name = "Opp", .team = 1};
    }

    reducer.Reduce(std::string(Constants::EVT_STATFEED),
                   nlohmann::json{{"EventName", "Shot"}, {"MainTarget", {{"Name", "Me"}, {"PrimaryId", "Steam|1"}, {"TeamNum", 0}}}});
    reducer.Reduce(std::string(Constants::EVT_STATFEED),
                   nlohmann::json{{"EventName", "Assist"}, {"MainTarget", {{"Name", "Me"}, {"PrimaryId", "Steam|1"}, {"TeamNum", 0}}}});
    reducer.Reduce(std::string(Constants::EVT_STATFEED),
                   nlohmann::json{{"EventName", "Save"}, {"MainTarget", {{"Name", "Opp"}, {"PrimaryId", "Epic|2"}, {"TeamNum", 1}}}});

    {
        std::shared_lock<std::shared_mutex> lock(state->game.mutex);
        EXPECT_EQ(state->game.roster["Steam|1"].shots, 1);
        EXPECT_EQ(state->game.roster["Steam|1"].assists, 1);
        EXPECT_EQ(state->game.currentMatch.shotsSelf, 1);
        EXPECT_EQ(state->game.currentMatch.assistsSelf, 1);
        EXPECT_EQ(state->game.roster["Epic|2"].saves, 1);
    }

    // Assists (Steam|1) and Saves (Epic|2) are absent and must keep statfeed values.
    reducer.Reduce(
        std::string(Constants::EVT_UPDATE_STATE),
        nlohmann::json{{"Game", {{"Arena", "Stadium_P"}, {"bReplay", false}, {"bSpectator", false}, {"PlaylistId", 11}}},
                       {"Players",
                        {{{"PrimaryId", "Steam|1"},
                          {"Name", "Me"},
                          {"TeamNum", 0},
                          {"Goals", 2},
                          {"Shots", 4},
                          {"Touches", 32},
                          {"CarTouches", 28},
                          {"Score", 420}},
                         {{"PrimaryId", "Epic|2"},
                          {"Name", "Opp"},
                          {"TeamNum", 1},
                          {"Touches", 19},
                          {"CarTouches", 15},
                          {"Score", 180}}}}});

    {
        std::shared_lock<std::shared_mutex> lock(state->game.mutex);
        const auto& me = state->game.roster["Steam|1"];
        EXPECT_EQ(me.goals, 2);
        EXPECT_EQ(me.shots, 4);
        EXPECT_EQ(me.assists, 1);
        EXPECT_EQ(state->game.currentMatch.goalsSelf, 2);
        EXPECT_EQ(state->game.currentMatch.shotsSelf, 4);
        EXPECT_EQ(state->game.currentMatch.assistsSelf, 1);
        ASSERT_TRUE(me.touches.has_value());
        EXPECT_EQ(*me.touches, 32);
        ASSERT_TRUE(me.carTouches.has_value());
        EXPECT_EQ(*me.carTouches, 28);
        EXPECT_EQ(me.score, 420);

        const auto& opp = state->game.roster["Epic|2"];
        EXPECT_EQ(opp.saves, 1);
        ASSERT_TRUE(opp.touches.has_value());
        EXPECT_EQ(*opp.touches, 19);
        ASSERT_TRUE(opp.carTouches.has_value());
        EXPECT_EQ(*opp.carTouches, 15);
        EXPECT_EQ(opp.score, 180);
    }

    SideEffects endEffects = reducer.Reduce(
        std::string(Constants::EVT_MATCH_ENDED),
        nlohmann::json{{"MatchGuid", "override-guid-1"}, {"WinnerTeamNum", 0}});

    EXPECT_TRUE(endEffects.saveMatch);
    ASSERT_TRUE(endEffects.saveSnapshot.roster.count("Steam|1"));
    ASSERT_TRUE(endEffects.saveSnapshot.roster["Steam|1"].touches.has_value());
    EXPECT_EQ(*endEffects.saveSnapshot.roster["Steam|1"].touches, 32);
    ASSERT_TRUE(endEffects.saveSnapshot.roster["Steam|1"].carTouches.has_value());
    EXPECT_EQ(*endEffects.saveSnapshot.roster["Steam|1"].carTouches, 28);

    ASSERT_TRUE(endEffects.saveSnapshot.roster.count("Epic|2"));
    ASSERT_TRUE(endEffects.saveSnapshot.roster["Epic|2"].touches.has_value());
    EXPECT_EQ(*endEffects.saveSnapshot.roster["Epic|2"].touches, 19);
    ASSERT_TRUE(endEffects.saveSnapshot.roster["Epic|2"].carTouches.has_value());
    EXPECT_EQ(*endEffects.saveSnapshot.roster["Epic|2"].carTouches, 15);
}

namespace {
    void SendClock(TelemetryReducer& reducer, float clock, bool overtime) {
        reducer.Reduce(
            std::string(Constants::EVT_UPDATE_STATE),
            nlohmann::json{{"Game",
                            {{"Arena", "Stadium_P"},
                             {"bReplay", false},
                             {"bSpectator", false},
                             {"bOvertime", overtime},
                             {"PlaylistId", 11},
                             {"TimeSeconds", clock}}},
                           {"Players",
                            {{{"PrimaryId", "Steam|1"}, {"Name", "Me"}, {"TeamNum", 0}},
                             {{"PrimaryId", "Epic|2"}, {"Name", "Opp"}, {"TeamNum", 1}}}}});
    }

    void StartTimedMatch(TelemetryReducer& reducer, SessionState& state, const std::string& guid) {
        reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", guid}});
        {
            std::unique_lock<std::shared_mutex> lock(state.game.mutex);
            state.game.myPrimaryId = "Steam|1";
            state.game.myTeam = 0;
            state.game.playlistId = 10;
            state.game.roster["Steam|1"] = PlayerData{.primaryId = "Steam|1", .name = "Me", .team = 0};
            state.game.roster["Epic|2"] = PlayerData{.primaryId = "Epic|2", .name = "Opp", .team = 1};
        }
        reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), nlohmann::json{{"MatchGuid", guid}});
    }
} // namespace

TEST(TelemetryReducerStats, RegulationDurationFollowsGameClockNotWallTime) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    auto now = std::chrono::steady_clock::time_point{std::chrono::seconds(2000)};
    reducer.SetClockForTests([&]() { return now; });

    StartTimedMatch(reducer, *state, "regular-guid-1");
    SendClock(reducer, 300.0f, false);
    now += std::chrono::seconds(200);
    SendClock(reducer, 150.0f, false);
    // Goal replays and kickoff countdowns add wall time while the clock is frozen.
    now += std::chrono::seconds(60);
    SendClock(reducer, 150.0f, false);
    now += std::chrono::seconds(160);
    SendClock(reducer, 0.0f, false);

    SideEffects endEffects = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED),
                                            nlohmann::json{{"MatchGuid", "regular-guid-1"}, {"WinnerTeamNum", 0}});

    EXPECT_TRUE(endEffects.saveMatch);
    EXPECT_NEAR(endEffects.saveSnapshot.durationSeconds, 300.0f, 0.01f);
    EXPECT_FLOAT_EQ(endEffects.saveSnapshot.overtimeSeconds, 0.0f);
    EXPECT_FLOAT_EQ(state->game.matchSummaryOvertimeSeconds, 0.0f);
}

TEST(TelemetryReducerStats, ForfeitDurationIsClockElapsed) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);

    StartTimedMatch(reducer, *state, "forfeit-guid-1");
    SendClock(reducer, 300.0f, false);
    SendClock(reducer, 172.0f, false);

    SideEffects endEffects = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED),
                                            nlohmann::json{{"MatchGuid", "forfeit-guid-1"}, {"WinnerTeamNum", 0}});

    EXPECT_TRUE(endEffects.saveMatch);
    EXPECT_NEAR(endEffects.saveSnapshot.durationSeconds, 128.0f, 0.01f);
}

TEST(TelemetryReducerStats, OvertimeAddsUnpausedTimeAfterFlip) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    auto now = std::chrono::steady_clock::time_point{std::chrono::seconds(1000)};
    reducer.SetClockForTests([&]() { return now; });

    StartTimedMatch(reducer, *state, "timing-guid-1");
    SendClock(reducer, 300.0f, false);
    now += std::chrono::seconds(400);
    SendClock(reducer, 0.0f, false);
    SendClock(reducer, 0.0f, true);
    EXPECT_TRUE(state->game.bOvertime);

    now += std::chrono::seconds(20);
    reducer.Reduce(std::string(Constants::EVT_MATCH_PAUSED), nlohmann::json{});
    now += std::chrono::seconds(15);
    reducer.Reduce(std::string(Constants::EVT_MATCH_UNPAUSED), nlohmann::json{});
    now += std::chrono::seconds(25);

    SideEffects endEffects = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED),
                                            nlohmann::json{{"MatchGuid", "timing-guid-1"}, {"WinnerTeamNum", 0}});

    EXPECT_TRUE(endEffects.saveMatch);
    EXPECT_NEAR(endEffects.saveSnapshot.overtimeSeconds, 45.0f, 0.01f);
    EXPECT_NEAR(endEffects.saveSnapshot.durationSeconds, 345.0f, 0.01f);
    EXPECT_NEAR(state->game.matchSummaryOvertimeSeconds, 45.0f, 0.01f);
    const auto summary = MatchSummary::Build(endEffects.saveSnapshot);
    ASSERT_TRUE(summary);
    EXPECT_EQ(summary->at("duration_s"), 345);
}

namespace {
    nlohmann::json GoalEvent(nlohmann::json speed, const std::string& scorerId, const std::string& guid = {}) {
        nlohmann::json goal;
        if (!speed.is_null()) goal["GoalSpeed"] = std::move(speed);
        goal["Scorer"] = {{"PrimaryId", scorerId}, {"Name", scorerId}};
        if (!guid.empty()) goal["MatchGuid"] = guid;
        return goal;
    }

    std::shared_ptr<SessionState> StateWithLocalPlayer() {
        Storage::InitializeEnvironment();
        auto state = std::make_shared<SessionState>();
        std::unique_lock<std::shared_mutex> lock(state->game.mutex);
        state->game.myPrimaryId = "Steam|1";
        return state;
    }
}

TEST(TelemetryReducerStats, LastGoalSpeedFollowsEveryGoalWhileMaxKeepsTheFastest) {
    auto state = StateWithLocalPlayer();
    TelemetryReducer reducer(state);
    const std::string goal(Constants::EVT_GOAL_SCORED);

    reducer.Reduce(goal, GoalEvent(150.0, "Steam|1"));
    {
        std::shared_lock<std::shared_mutex> lock(state->game.mutex);
        EXPECT_FLOAT_EQ(state->game.lastGoalSpeed, 150.0f);
        EXPECT_FLOAT_EQ(state->game.lastGoalSpeedSelf, 150.0f);
        EXPECT_FLOAT_EQ(state->game.currentMatch.maxGoalSpeed, 150.0f);
    }

    // A slower goal by someone else replaces the lobby value but not the max or your own last goal.
    reducer.Reduce(goal, GoalEvent(120.0, "Epic|2"));
    {
        std::shared_lock<std::shared_mutex> lock(state->game.mutex);
        EXPECT_FLOAT_EQ(state->game.lastGoalSpeed, 120.0f);
        EXPECT_FLOAT_EQ(state->game.lastGoalSpeedSelf, 150.0f);
        EXPECT_FLOAT_EQ(state->game.currentMatch.maxGoalSpeed, 150.0f);
    }

    reducer.Reduce(goal, GoalEvent(110.0, "Steam|1"));
    reducer.Reduce(goal, GoalEvent(171.5, "Steam|1"));
    std::shared_lock<std::shared_mutex> lock(state->game.mutex);
    EXPECT_FLOAT_EQ(state->game.lastGoalSpeed, 171.5f);
    EXPECT_FLOAT_EQ(state->game.lastGoalSpeedSelf, 171.5f);
    EXPECT_FLOAT_EQ(state->game.currentMatch.maxGoalSpeed, 171.5f);
    EXPECT_FLOAT_EQ(state->game.currentMatch.maxGoalSpeedSelf, 171.5f);
}

TEST(TelemetryReducerStats, FreeplayGoalSurvivesMatchStartAndReturnToMenu) {
    auto state = StateWithLocalPlayer();
    TelemetryReducer reducer(state);

    // Freeplay goals carry no match GUID.
    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED), GoalEvent(156.0, "Steam|1"));
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "ranked-guid-1"}});
    {
        std::shared_lock<std::shared_mutex> lock(state->game.mutex);
        EXPECT_TRUE(state->game.inMatch);
        EXPECT_FLOAT_EQ(state->game.currentMatch.maxGoalSpeed, 0.0f);
        EXPECT_FLOAT_EQ(state->game.lastGoalSpeed, 156.0f);
        EXPECT_FLOAT_EQ(state->game.lastGoalSpeedSelf, 156.0f);
    }

    {
        std::unique_lock<std::shared_mutex> lock(state->game.mutex);
        state->game.ClearActiveMatchOnDisconnect();
    }
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "ranked-guid-2"}});
    std::shared_lock<std::shared_mutex> lock(state->game.mutex);
    EXPECT_FLOAT_EQ(state->game.lastGoalSpeed, 156.0f);
    EXPECT_FLOAT_EQ(state->game.lastGoalSpeedSelf, 156.0f);
}

TEST(TelemetryReducerStats, InvalidAndStaleGoalSpeedsAreIgnored) {
    auto state = StateWithLocalPlayer();
    TelemetryReducer reducer(state);
    const std::string goal(Constants::EVT_GOAL_SCORED);
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "active-guid"}});
    reducer.Reduce(goal, GoalEvent(140.0, "Steam|1", "active-guid"));

    for (nlohmann::json bad : {nlohmann::json("fast"), nlohmann::json(-5.0), nlohmann::json(0.0), nlohmann::json(nullptr)})
        reducer.Reduce(goal, GoalEvent(bad, "Steam|1", "active-guid"));
    // A late event tagged with another match must not replace the current value.
    reducer.Reduce(goal, GoalEvent(99.0, "Steam|1", "some-other-guid"));

    std::shared_lock<std::shared_mutex> lock(state->game.mutex);
    EXPECT_FLOAT_EQ(state->game.lastGoalSpeed, 140.0f);
    EXPECT_FLOAT_EQ(state->game.lastGoalSpeedSelf, 140.0f);
    EXPECT_FLOAT_EQ(state->game.currentMatch.maxGoalSpeedSelf, 140.0f);
}

TEST(TelemetryReducerStats, SessionResetClearsLastGoalSpeed) {
    auto state = StateWithLocalPlayer();
    TelemetryReducer reducer(state);
    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED), GoalEvent(133.0, "Steam|1"));

    std::unique_lock<std::shared_mutex> gameLock(state->game.mutex);
    state->startNewSessionLocked(0);
    EXPECT_FLOAT_EQ(state->game.lastGoalSpeed, 0.0f);
    EXPECT_FLOAT_EQ(state->game.lastGoalSpeedSelf, 0.0f);
}

TEST(TelemetryReducerStats, OtherMatchGoalCannotMutateActiveMatchStats) {
    auto state = StateWithLocalPlayer();
    TelemetryReducer reducer(state);
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), nlohmann::json{{"MatchGuid", "current"}});
    state->game.roster["Steam|1"] = PlayerData{.primaryId = "Steam|1", .name = "P1", .team = 0};
    auto current = GoalEvent(100.0, "Steam|1", "current");
    current["GoalTime"] = 12.0;
    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED), current);
    auto stale = GoalEvent(180.0, "Steam|1", "previous");
    stale["GoalTime"] = 2.0;
    const auto effects = reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED), stale);

    EXPECT_EQ(state->game.currentMatch.goals, 1);
    EXPECT_EQ(state->game.currentMatch.goalsSelf, 1);
    EXPECT_FLOAT_EQ(state->game.currentMatch.maxGoalSpeed, 100.0f);
    EXPECT_FLOAT_EQ(state->game.currentMatch.fastestGoalTime, 12.0f);
    EXPECT_EQ(state->game.roster.at("Steam|1").goals, 1);
    EXPECT_FLOAT_EQ(state->game.roster.at("Steam|1").maxGoalSpeed, 100.0f);
    EXPECT_FLOAT_EQ(state->game.roster.at("Steam|1").fastestGoalTime, 12.0f);
    EXPECT_FALSE(effects.pushDiscord);
}

TEST(TelemetryReducerStats, BoostCountsSmallPadsButNotKickoffOrDemolitionRefills) {
    auto state = StateWithLocalPlayer();
    TelemetryReducer reducer(state);
    const auto sample = [&](int boost) {
        reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), nlohmann::json{
                                                                     {"Players", {{{"PrimaryId", "Steam|1"}, {"Name", "P1"}, {"TeamNum", 0}, {"Boost", boost}}}}});
    };
    reducer.Reduce(std::string(Constants::EVT_MATCH_CREATED), {{"MatchGuid", "boost-refills"}});
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), {{"MatchGuid", "boost-refills"}});
    sample(21);
    sample(33);
    EXPECT_EQ(state->game.currentMatch.boostPickedUpSelf, 12);
    reducer.Reduce(std::string(Constants::EVT_STATFEED), {{"EventName", "Demolish"},
                                                          {"MainTarget", {{"PrimaryId", "Steam|2"}, {"Name", "P2"}}},
                                                          {"SecondaryTarget", {{"PrimaryId", "Steam|1"}, {"Name", "P1"}}}});
    sample(0);
    sample(33);
    sample(45);
    EXPECT_EQ(state->game.currentMatch.boostPickedUpSelf, 24);
    sample(0);
    reducer.Reduce(std::string(Constants::EVT_COUNTDOWN_BEGIN), {{"MatchGuid", "boost-refills"}});
    sample(33);
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), {{"MatchGuid", "boost-refills"}});
    sample(33);
    sample(45);
    EXPECT_EQ(state->game.currentMatch.boostPickedUpSelf, 36);
    EXPECT_EQ(state->game.currentMatch.boostPickedUp, 36);
}

TEST(TelemetryReducerStats, LiveAndDetailedBoostAgreeAcrossImplicitZeroAndRespawn) {
    auto state = StateWithLocalPlayer();
    TelemetryReducer reducer(state);
    auto now = std::chrono::steady_clock::time_point{std::chrono::seconds(1000)};
    reducer.SetClockForTests([&]() { return now; });
    StartTimedMatch(reducer, *state, "boost-zero");
    const auto sample = [&](nlohmann::json p) {
        now += std::chrono::milliseconds(100);
        p["PrimaryId"] = "Steam|1";
        p["Name"] = "Me";
        p["TeamNum"] = 0;
        reducer.Reduce(std::string(Constants::EVT_UPDATE_STATE), {{"Players", nlohmann::json::array({p})}});
    };
    sample({{"bHasCar", true}, {"Boost", 20}});
    sample(nlohmann::json::object());
    sample({{"bHasCar", true}, {"Boost", 20}});
    sample({{"bHasCar", true}});
    sample({{"bHasCar", true}, {"Boost", 12}});
    EXPECT_EQ(state->game.currentMatch.boostPickedUpSelf, 12);
    sample({{"bDemolished", true}});
    sample({{"bHasCar", true}, {"Boost", 33}});
    reducer.Reduce(std::string(Constants::EVT_STATFEED), {{"EventName", "Demolish"},
                                                          {"MainTarget", {{"PrimaryId", "Epic|2"}}},
                                                          {"SecondaryTarget", {{"PrimaryId", "Steam|1"}}}});
    sample({{"bHasCar", true}, {"Boost", 33}});
    sample({{"bHasCar", true}, {"Boost", 45}});
    EXPECT_EQ(state->game.currentMatch.boostPickedUpSelf, 24);
    const auto analytics = state->game.analytics.Snapshot();
    const auto* player = analytics.FindPlayer("Steam|1");
    ASSERT_NE(player, nullptr);
    ASSERT_TRUE(player->car);
    EXPECT_EQ(player->car->boostCollected, 24);
    EXPECT_EQ(player->car->boostUsed, 20);
    EXPECT_NEAR(player->car->zeroBoostSeconds, 0.1f, 0.001f);
}

TEST(TelemetryReducerStats, JournalCapturesVerifiedEventsAndExcludesStaleAndFreeplayEvents) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    // Pre-match/freeplay events must never be attached to a later ranked match.
    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED),
                   nlohmann::json{{"GoalSpeed", 70.0}, {"Scorer", {{"Name", "Me"}}}});
    StartTimedMatch(reducer, *state, "journal-live-1");
    SendClock(reducer, 217.0f, false);

    const nlohmann::json shot = {
        {"MatchGuid", "journal-live-1"}, {"EventName", "Shot"}, {"EventId", "shot-1"}, {"MainTarget", {{"PrimaryId", "Steam|1"}, {"Name", "Me"}}}};
    reducer.Reduce(std::string(Constants::EVT_STATFEED), shot);
    reducer.Reduce(std::string(Constants::EVT_STATFEED), shot); // retried with same native identifier

    nlohmann::json stale = shot;
    stale["MatchGuid"] = "different-match";
    stale["EventId"] = "shot-stale";
    reducer.Reduce(std::string(Constants::EVT_STATFEED), stale);

    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED),
                   nlohmann::json{{"MatchGuid", "journal-live-1"}, {"GoalSpeed", 112.0}, {"Scorer", {{"PrimaryId", "Steam|1"}, {"Name", "Me"}}}});
    const auto end = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED),
                                    nlohmann::json{{"MatchGuid", "journal-live-1"}, {"WinnerTeamNum", 0}});
    ASSERT_TRUE(end.saveMatch);
    ASSERT_EQ(end.saveSnapshot.events.size(), 2u);
    EXPECT_EQ(end.saveSnapshot.events[0].type, "shot");
    ASSERT_TRUE(end.saveSnapshot.events[0].matchClockSeconds);
    EXPECT_DOUBLE_EQ(*end.saveSnapshot.events[0].matchClockSeconds, 217.0);
    EXPECT_EQ(end.saveSnapshot.events[1].type, "goal");
    ASSERT_TRUE(end.saveSnapshot.events[1].ballSpeed);
    EXPECT_DOUBLE_EQ(*end.saveSnapshot.events[1].ballSpeed, 112.0);
    EXPECT_EQ(end.saveSnapshot.events[1].actorId, "Steam|1");
    EXPECT_EQ(end.saveSnapshot.roster.at("Steam|1").shots, 1);
    EXPECT_EQ(end.saveSnapshot.localStats.shotsSelf, 1);
    EXPECT_EQ(end.saveSnapshot.localStats.shots, 1);
    EXPECT_EQ(state->game.sessionTotals.shots, 1);
    EXPECT_EQ(state->game.sessionTotals.shotsTotal, 1);
    ASSERT_TRUE(end.saveSnapshot.analytics);
    const auto* player = end.saveSnapshot.analytics->FindPlayer("Steam|1");
    ASSERT_NE(player, nullptr);
    EXPECT_EQ(player->StatEvent("Shot"), 1);
}

TEST(TelemetryReducerStats, JournalLimitDoesNotDisableCountingOrDeduplication) {
    auto state = StateWithLocalPlayer();
    TelemetryReducer reducer(state);
    StartTimedMatch(reducer, *state, "full-journal");
    state->game.matchEvents.resize(512);
    nlohmann::json shot{{"MatchGuid", "other"}, {"EventName", "Shot"}, {"EventId", "s"}, {"MainTarget", {{"PrimaryId", "Steam|1"}}}};
    reducer.Reduce(std::string(Constants::EVT_STATFEED), shot);
    EXPECT_EQ(state->game.currentMatch.shots, 0);
    shot["MatchGuid"] = "full-journal";
    reducer.Reduce(std::string(Constants::EVT_STATFEED), shot);
    reducer.Reduce(std::string(Constants::EVT_STATFEED), shot);
    EXPECT_EQ(state->game.currentMatch.shotsSelf, 1);
    shot.erase("EventId");
    reducer.Reduce(std::string(Constants::EVT_STATFEED), shot);
    reducer.Reduce(std::string(Constants::EVT_STATFEED), shot);
    EXPECT_EQ(state->game.currentMatch.shotsSelf, 3);
    EXPECT_EQ(state->game.matchEvents.size(), 512u);
}

TEST(TelemetryReducerStats, JournalClockUsesRemainingTimeNotGoalTimeAndIgnoresStaleSamples) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    auto now = std::chrono::steady_clock::time_point{std::chrono::seconds(3000)};
    reducer.SetClockForTests([&]() { return now; });
    StartTimedMatch(reducer, *state, "journal-clock-1");
    SendClock(reducer, 217.0f, false);

    const nlohmann::json scorer = {{"PrimaryId", "Steam|1"}, {"Name", "Me"}};
    now += std::chrono::seconds(2);
    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED),
                   nlohmann::json{{"MatchGuid", "journal-clock-1"}, {"EventId", "g1"}, {"GoalTime", 60.0}, {"GoalSpeed", 95.53}, {"Scorer", scorer}});
    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED),
                   nlohmann::json{{"MatchGuid", "journal-clock-1"}, {"EventId", "g2"}, {"GoalTime", 60.0}, {"SecondsRemaining", 150.0}, {"Scorer", scorer}});
    now += std::chrono::seconds(10);
    reducer.Reduce(std::string(Constants::EVT_STATFEED),
                   nlohmann::json{{"MatchGuid", "journal-clock-1"}, {"EventName", "Shot"}, {"EventId", "s1"}, {"MainTarget", scorer}});

    const auto end = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED),
                                    nlohmann::json{{"MatchGuid", "journal-clock-1"}, {"WinnerTeamNum", 0}});
    ASSERT_TRUE(end.saveMatch);
    ASSERT_EQ(end.saveSnapshot.events.size(), 3u);
    ASSERT_TRUE(end.saveSnapshot.events[0].matchClockSeconds);
    EXPECT_DOUBLE_EQ(*end.saveSnapshot.events[0].matchClockSeconds, 217.0);
    ASSERT_TRUE(end.saveSnapshot.events[0].ballSpeed);
    EXPECT_DOUBLE_EQ(*end.saveSnapshot.events[0].ballSpeed, 95.53);
    ASSERT_TRUE(end.saveSnapshot.events[1].matchClockSeconds);
    EXPECT_DOUBLE_EQ(*end.saveSnapshot.events[1].matchClockSeconds, 150.0);
    EXPECT_FALSE(end.saveSnapshot.events[2].matchClockSeconds.has_value());
}

TEST(TelemetryReducerStats, SavedMatchCarriesAnalyticsScopedToThatMatch) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    auto now = std::chrono::steady_clock::time_point{std::chrono::seconds(5000)};
    reducer.SetClockForTests([&]() { return now; });
    const auto hit = [&](const char* guid, const char* name, int team) {
        reducer.Reduce(std::string(Constants::EVT_BALL_HIT),
                       nlohmann::json{{"MatchGuid", guid},
                                      {"Players", {{{"Name", name}, {"TeamNum", team}}}},
                                      {"Ball", {{"PostHitSpeed", 88.0}, {"Location", {{"X", 0}, {"Y", 3000}, {"Z", 93}}}}}});
    };

    hit("", "Me", 0);
    StartTimedMatch(reducer, *state, "analytics-1");
    SendClock(reducer, 300.0f, false);
    hit("analytics-1", "Me", 0);
    for (int i = 0; i < 20; ++i) {
        now += std::chrono::milliseconds(100);
        SendClock(reducer, 300.0f - 0.1f * static_cast<float>(i + 1), false);
    }
    hit("other-match", "Opp", 1);
    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED),
                   nlohmann::json{{"MatchGuid", "analytics-1"},
                                  {"Scorer", {{"Name", "Me"}, {"TeamNum", 0}}},
                                  {"Assister", {{"Name", "Opp"}, {"TeamNum", 1}}}});
    const auto end = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED),
                                    nlohmann::json{{"MatchGuid", "analytics-1"}, {"WinnerTeamNum", 0}});

    ASSERT_TRUE(end.saveMatch);
    ASSERT_TRUE(end.saveSnapshot.analytics.has_value());
    const MatchAnalytics& a = *end.saveSnapshot.analytics;
    const auto* me = a.FindPlayer("Steam|1");
    ASSERT_NE(me, nullptr);
    EXPECT_EQ(me->hits, 1);
    EXPECT_EQ(me->hitsByThird[2], 1);
    EXPECT_EQ(a.FindPlayer("Epic|2")->hits, 0);
    EXPECT_NEAR(a.playSeconds, 2.0f, 0.05f);
    ASSERT_EQ(a.goals.size(), 1u);
    EXPECT_EQ(a.goals[0].scorerId, "Steam|1");
    EXPECT_TRUE(a.EndedEarly());
    ASSERT_FALSE(end.saveSnapshot.events.empty());
    EXPECT_EQ(end.saveSnapshot.events.back().type, "goal");
    EXPECT_EQ(end.saveSnapshot.events.back().secondaryName, "Opp");

    StartTimedMatch(reducer, *state, "analytics-2");
    SendClock(reducer, 300.0f, false);
    now += std::chrono::milliseconds(100);
    SendClock(reducer, 299.9f, false);
    const auto second = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED),
                                       nlohmann::json{{"MatchGuid", "analytics-2"}, {"WinnerTeamNum", 1}});
    ASSERT_TRUE(second.saveSnapshot.analytics.has_value());
    EXPECT_TRUE(second.saveSnapshot.analytics->goals.empty());
    EXPECT_EQ(second.saveSnapshot.analytics->FindPlayer("Steam|1")->hits, 0);
}

TEST(TelemetryReducerStats, KickoffFirstHitKeepsMatchMinimumAcrossCountdowns) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    auto now = std::chrono::steady_clock::time_point{std::chrono::seconds(6000)};
    reducer.SetClockForTests([&]() { return now; });
    const auto hit = [&](const char* guid, const char* id, int team) {
        reducer.Reduce(std::string(Constants::EVT_BALL_HIT),
                       nlohmann::json{{"MatchGuid", guid},
                                      {"Players", {{{"PrimaryId", id}, {"TeamNum", team}}}},
                                      {"Ball", {{"PostHitSpeed", 88.0}}}});
    };
    StartTimedMatch(reducer, *state, "kickoff-timing");
    SendClock(reducer, 300.0f, false);
    const auto& stats = state->game.currentMatch;
    EXPECT_FALSE(stats.kickoffFirstTouchSecondsSelf);
    EXPECT_FALSE(stats.kickoffFirstTouchSecondsOthers);

    now += std::chrono::milliseconds(1000);
    hit("other-match", "Epic|2", 1);
    EXPECT_FALSE(stats.kickoffFirstTouchSecondsOthers);
    now += std::chrono::milliseconds(950);
    hit("kickoff-timing", "Epic|2", 1);
    EXPECT_EQ(stats.kickoffFirstTouchSecondsOthers, 1.95f);
    now += std::chrono::milliseconds(100);
    hit("kickoff-timing", "Steam|1", 0);
    EXPECT_FALSE(stats.kickoffFirstTouchSecondsSelf);

    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED),
                   nlohmann::json{{"MatchGuid", "kickoff-timing"},
                                  {"Scorer", {{"PrimaryId", "Steam|1"}, {"TeamNum", 0}}}});
    reducer.Reduce(std::string(Constants::EVT_COUNTDOWN_BEGIN), {{"MatchGuid", "kickoff-timing"}});
    now += std::chrono::seconds(1);
    hit("kickoff-timing", "Epic|2", 1);
    EXPECT_EQ(stats.kickoffFirstTouchSecondsOthers, 1.95f);
    now += std::chrono::seconds(2);
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), {{"MatchGuid", "kickoff-timing"}});
    now += std::chrono::milliseconds(1200);
    hit("kickoff-timing", "Steam|1", 0);
    EXPECT_EQ(stats.kickoffFirstTouchSecondsSelf, 1.2f);
    EXPECT_EQ(stats.kickoffFirstTouchSecondsOthers, 1.95f);

    reducer.Reduce(std::string(Constants::EVT_COUNTDOWN_BEGIN), {{"MatchGuid", "kickoff-timing"}});
    now += std::chrono::seconds(3);
    reducer.Reduce(std::string(Constants::EVT_ROUND_STARTED), {{"MatchGuid", "kickoff-timing"}});
    now += std::chrono::milliseconds(2340);
    hit("kickoff-timing", "Epic|2", 1);
    EXPECT_EQ(stats.kickoffFirstTouchSecondsSelf, 1.2f);
    EXPECT_EQ(stats.kickoffFirstTouchSecondsOthers, 1.95f);

    const auto end = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED),
                                    nlohmann::json{{"MatchGuid", "kickoff-timing"}, {"WinnerTeamNum", 0}});
    ASSERT_TRUE(end.saveMatch);
    ASSERT_TRUE(end.saveSnapshot.analytics.has_value());
    const auto& kickoffs = end.saveSnapshot.analytics->kickoffs;
    ASSERT_EQ(kickoffs.size(), 3u);
    ASSERT_TRUE(kickoffs[0].firstTouchSeconds.has_value());
    ASSERT_TRUE(kickoffs[1].firstTouchSeconds.has_value());
    EXPECT_FLOAT_EQ(*kickoffs[0].firstTouchSeconds, 1.95f);
    EXPECT_FLOAT_EQ(*kickoffs[1].firstTouchSeconds, 1.2f);
    ASSERT_TRUE(kickoffs[2].firstTouchSeconds.has_value());
    EXPECT_FLOAT_EQ(*kickoffs[2].firstTouchSeconds, 2.34f);
    StartTimedMatch(reducer, *state, "next-kickoff-match");
    EXPECT_FALSE(stats.kickoffFirstTouchSecondsSelf);
    EXPECT_FALSE(stats.kickoffFirstTouchSecondsOthers);
}

TEST(TelemetryReducerStats, SharedKickoffCreditsBothPlayersInEitherOrder) {
    Storage::InitializeEnvironment();
    for (bool localFirst : {false, true}) {
        SCOPED_TRACE(localFirst);
        auto state = std::make_shared<SessionState>();
        TelemetryReducer reducer(state);
        auto now = std::chrono::steady_clock::time_point{std::chrono::seconds(6000)};
        reducer.SetClockForTests([&]() { return now; });
        StartTimedMatch(reducer, *state, "shared");
        SendClock(reducer, 300.0f, false);
        auto hitters = nlohmann::json::array({{{"Name", "Me"}, {"Shortcut", 1}, {"TeamNum", 0}},
                                              {{"Name", "Opp"}, {"Shortcut", 5}, {"TeamNum", 1}}});
        if (!localFirst) std::swap(hitters[0], hitters[1]);
        now += std::chrono::milliseconds(2540);
        reducer.Reduce(std::string(Constants::EVT_BALL_HIT), {{"MatchGuid", "shared"}, {"Players", hitters}});
        const auto& stats = state->game.currentMatch;
        EXPECT_EQ(stats.kickoffFirstTouchSecondsSelf, 2.54f);
        EXPECT_EQ(stats.kickoffFirstTouchSecondsOthers, 2.54f);
        state->game.SelectLocalIdentity("Epic|2");
        EXPECT_EQ(stats.kickoffFirstTouchSecondsSelf, 2.54f);
        EXPECT_EQ(stats.kickoffFirstTouchSecondsOthers, 2.54f);

        now += std::chrono::milliseconds(16);
        reducer.Reduce(std::string(Constants::EVT_BALL_HIT), {{"MatchGuid", "shared"}, {"Players", hitters}});
        const auto saved = MatchAnalyticsFromJson(MatchAnalyticsToJson(state->game.analytics.Snapshot()));
        ASSERT_TRUE(saved);
        ASSERT_EQ(saved->kickoffs.size(), 1u);
        EXPECT_EQ(saved->kickoffs.front().firstTouchSeconds, 2.54f);
        for (const auto* id : {"Steam|1", "Epic|2"}) {
            ASSERT_NE(saved->FindPlayer(id), nullptr);
            EXPECT_EQ(saved->FindPlayer(id)->firstTouches, 1);
            EXPECT_TRUE(saved->kickoffs.front().HasFirstTouchBy(id));
        }
        for (int team : {0, 1}) {
            const auto counts = saved->KickoffsFor(team);
            EXPECT_EQ(counts.firstTouches, 1);
            EXPECT_EQ(counts.firstTouchesWon, 1);
        }
    }
}

TEST(TelemetryReducerStats, RepeatedLocalHitterIsNotALobbyFirstTouch) {
    MatchState state;
    state.myPrimaryId = "Steam|1";
    state.analytics.OnRoundStarted(10.0);
    const auto* kickoff = state.analytics.OnBallHit({.hitters = {{.primaryId = "Steam|1"}, {.primaryId = "Steam|1"}}}, 11.5);
    ASSERT_NE(kickoff, nullptr);
    state.RecordKickoffTouch(*kickoff);
    EXPECT_EQ(state.currentMatch.kickoffFirstTouchSecondsSelf, 1.5f);
    EXPECT_FALSE(state.currentMatch.kickoffFirstTouchSecondsOthers);
    EXPECT_EQ(state.analytics.Snapshot().FindPlayer("Steam|1")->firstTouches, 1);
}

TEST(TelemetryReducerStats, KickoffTimesFollowTheIdentifiedPlayer) {
    MatchState state;
    state.analytics.OnRoundStarted(1.0);
    state.analytics.OnBallHit({.hitters = {{.primaryId = "Steam|1"}}}, 2.25);
    state.analytics.OnRoundStarted(10.0);
    state.analytics.OnBallHit({.hitters = {{.primaryId = "Epic|2"}}}, 11.5);
    state.analytics.OnRoundStarted(20.0);
    state.SelectLocalIdentity("Steam|1");
    EXPECT_EQ(state.currentMatch.kickoffFirstTouchSecondsSelf, 1.25f);
    EXPECT_EQ(state.currentMatch.kickoffFirstTouchSecondsOthers, 1.5f);
    state.SelectLocalIdentity("Epic|2");
    EXPECT_EQ(state.currentMatch.kickoffFirstTouchSecondsSelf, 1.5f);
    EXPECT_EQ(state.currentMatch.kickoffFirstTouchSecondsOthers, 1.25f);
}

TEST(TelemetryReducerStats, GoalReplayEchoOutsideReplayIsNotASecondGoal) {
    Storage::InitializeEnvironment();
    auto state = std::make_shared<SessionState>();
    TelemetryReducer reducer(state);
    StartTimedMatch(reducer, *state, "echo-1");
    SendClock(reducer, 200.0f, false);
    const nlohmann::json goal{{"MatchGuid", "echo-1"}, {"EventId", "goal-1"}, {"GoalSpeed", 90.0}, {"Scorer", {{"Name", "Me"}, {"TeamNum", 0}}}};
    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED), goal);
    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED), goal);
    // A skipped replay can end before any UpdateState reports bReplay, so the echo arrives in live state.
    reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED),
                   nlohmann::json{{"MatchGuid", "echo-1"},
                                  {"GoalSpeed", 0.0},
                                  {"Scorer", {{"Name", ""}, {"Shortcut", 0}, {"TeamNum", 0}}},
                                  {"ImpactLocation", {{"X", 10.0}, {"Y", 5200.0}, {"Z", 120.0}}}});
    {
        std::shared_lock lock(state->game.mutex);
        EXPECT_EQ(state->game.currentMatch.goals, 1);
        EXPECT_EQ(state->game.currentMatch.goalsSelf, 1);
    }
    const auto end = reducer.Reduce(std::string(Constants::EVT_MATCH_ENDED),
                                    nlohmann::json{{"MatchGuid", "echo-1"}, {"WinnerTeamNum", 0}});
    ASSERT_TRUE(end.saveMatch);
    EXPECT_EQ(std::count_if(end.saveSnapshot.events.begin(), end.saveSnapshot.events.end(),
                            [](const MatchJournalEvent& e) { return e.type == "goal"; }),
              1);
    ASSERT_TRUE(end.saveSnapshot.analytics.has_value());
    ASSERT_EQ(end.saveSnapshot.analytics->goals.size(), 1u);
    ASSERT_TRUE(end.saveSnapshot.analytics->goals[0].location.has_value());
    EXPECT_FLOAT_EQ(end.saveSnapshot.analytics->goals[0].location->y, 5200.0f);
}

#undef TelemetryReducer
#undef SessionState

TEST(MatchStateRestructuring, ResetKeepsLifecycleAndSessionData) {
    MatchState state;
    state.matchGuid = "active-guid";
    state.activeMatchGeneration = 7;
    state.myPrimaryId = "local";
    state.sessionTotals.wins = 3;
    state.pendingDestroyedMatches.emplace("pending", CapturedMatch{});
    state.finalizedMatchGuids.insert("finalized");
    state.missingGuidAssociationBlockedByReconnect = true;
    state.summaryMatchGeneration = 7;
    state.summarySequence = 3;
    state.score = {2, 1};
    state.roster["local"] = PlayerData{};
    state.lastGoalMs = 99;

    state.ResetMatch("new arena");
    LiveMatchSnapshot snapshot(state);
    EXPECT_TRUE(snapshot.inMatch);
    EXPECT_EQ(snapshot.arenaName, "new arena");
    EXPECT_EQ(snapshot.score[0], 0);
    EXPECT_TRUE(snapshot.roster.empty());
    EXPECT_EQ(snapshot.lastGoalMs, 0);
    EXPECT_FALSE(snapshot.summaryMatchGeneration);
    EXPECT_EQ(snapshot.summarySequence, 3u);
    EXPECT_EQ(snapshot.hideOverlaySequence, 1u);
    EXPECT_EQ(snapshot.matchGuid, "active-guid");
    EXPECT_EQ(snapshot.activeMatchGeneration, 7);
    EXPECT_EQ(snapshot.sessionTotals.wins, 3);
    EXPECT_TRUE(state.pendingDestroyedMatches.contains("pending"));
    EXPECT_TRUE(state.finalizedMatchGuids.contains("finalized"));
    EXPECT_TRUE(state.missingGuidAssociationBlockedByReconnect);

    state.ClearActiveMatchOnDisconnect();
    EXPECT_FALSE(state.inMatch);
    EXPECT_TRUE(state.matchGuid.empty());
    EXPECT_EQ(state.myPrimaryId, "local");
    EXPECT_EQ(state.sessionTotals.wins, 3);
    EXPECT_TRUE(state.pendingDestroyedMatches.contains("pending"));
    EXPECT_TRUE(state.finalizedMatchGuids.contains("finalized"));
    EXPECT_TRUE(state.missingGuidAssociationBlockedByReconnect);
}

TEST(MatchStateRestructuring, JournalAndCaptureUseInjectedUnixTime) {
    MatchState state;
    state.inMatch = true;
    state.matchGuid = "clock-test";
    ReducerContext context;
    context.nowMs = 1000;
    context.nowSeconds = 1.0;
    context.nowUnix = 1700000000;
    context.nowUnixMs = 1700000000123LL;
    const auto event = TelemetryEvents::ParseEventFromJson(
        std::string(Constants::EVT_STATFEED),
        nlohmann::json{{"MatchGuid", "clock-test"}, {"EventName", "Shot"}}.dump());
    ASSERT_TRUE(event.has_value());
    ::TelemetryReducer::ReduceInPlace(state, *event, context);
    ASSERT_EQ(state.matchEvents.size(), 1u);
    EXPECT_EQ(state.matchEvents.front().observedAtUnixMs, context.nowUnixMs);
    EXPECT_EQ(::TelemetryReducer::CaptureMatch(state).endedAtUnixMs, context.nowUnixMs);
}

namespace {
    struct BallEventFixture : ::testing::Test {
        std::shared_ptr<TestState> state = std::make_shared<TestState>();
        TestTelemetryReducer reducer{state};
        std::chrono::steady_clock::time_point now{std::chrono::seconds(1000)};

        void SetUp() override {
            Storage::InitializeEnvironment();
            reducer.SetClockForTests([this] { return now; });
            state->game.inMatch = true;
            state->game.matchGuid = "ball-events";
            state->game.playlistId = 11;
            state->game.myPrimaryId = "Steam|1";
            state->game.roster["Steam|1"] = PlayerData{.primaryId = "Steam|1", .name = "Me", .team = 0};
            state->game.roster["Epic|2"] = PlayerData{.primaryId = "Epic|2", .name = "Rival", .team = 1};
        }

        static nlohmann::json Player(const char* name, int team) {
            return {{"Name", name}, {"Shortcut", 1}, {"TeamNum", team}};
        }
        void Wait(int ms) {
            now += std::chrono::milliseconds(ms);
        }
        void Crossbar(const char* name, int team, double force) {
            reducer.Reduce(std::string(Constants::EVT_CROSSBAR_HIT),
                           {{"MatchGuid", "ball-events"}, {"ImpactForce", force}, {"BallLastTouch", {{"Player", Player(name, team)}}}});
        }
        void Shot(const char* name, int team) {
            reducer.Reduce(std::string(Constants::EVT_STATFEED),
                           {{"MatchGuid", "ball-events"}, {"EventName", "Shot"}, {"MainTarget", Player(name, team)}});
        }
        void Goal(nlohmann::json scorer, nlohmann::json toucher) {
            reducer.Reduce(std::string(Constants::EVT_GOAL_SCORED),
                           {{"MatchGuid", "ball-events"}, {"GoalSpeed", 80.0}, {"Scorer", std::move(scorer)}, {"BallLastTouch", {{"Player", std::move(toucher)}, {"Speed", 70.0}}}});
        }
        size_t Journaled(std::string_view type) const {
            return static_cast<size_t>(std::ranges::count(state->game.matchEvents, type, &MatchJournalEvent::type));
        }
    };
}

TEST_F(BallEventFixture, CrossbarContactsFromOneHitCountOnce) {
    const auto& match = state->game.currentMatch;
    Crossbar("Me", 0, 549);
    Crossbar("Me", 0, 549);
    Wait(26);
    Crossbar("Me", 0, -991);
    EXPECT_EQ(match.crossbarsSelf, 1);
    EXPECT_FLOAT_EQ(match.maxImpactForceSelf, 991.0f);

    Wait(2900);
    Crossbar("Me", 0, 400);
    Wait(2900);
    Crossbar("Me", 0, 400);
    EXPECT_EQ(match.crossbarsSelf, 1);

    Wait(3001);
    Crossbar("Me", 0, 400);
    EXPECT_EQ(match.crossbarsSelf, 2);

    Wait(100);
    Crossbar("Rival", 1, 1200);
    EXPECT_EQ(match.crossbarsSelf, 2);
    EXPECT_EQ(match.crossbars, 3);
    EXPECT_EQ(Journaled("crossbar"), 3u);
}

TEST_F(BallEventFixture, RestingBallAndReplaysAreNotCrossbarHits) {
    for (int i = 0; i < 20; ++i) {
        Crossbar("Me", 0, -8);
        Wait(500);
    }
    state->game.inGoalReplay = true;
    Crossbar("Me", 0, 1500);
    state->game.inGoalReplay = false;
    state->game.inReplay = true;
    Crossbar("Me", 0, 1500);
    state->game.inReplay = false;
    EXPECT_EQ(state->game.currentMatch.crossbars, 0);
    EXPECT_FLOAT_EQ(state->game.currentMatch.maxImpactForce, 0.0f);

    Crossbar("Me", 0, 1500);
    EXPECT_EQ(state->game.currentMatch.crossbars, 1);
}

TEST_F(BallEventFixture, OwnGoalNeedsADefendersTouchWithoutARecentShot) {
    const auto& match = state->game.currentMatch;
    Goal(Player("Rival", 1), Player("Me", 0));
    EXPECT_EQ(match.ownGoals, 1);
    EXPECT_EQ(match.ownGoalsSelf, 1);
    EXPECT_EQ(match.goals, 1);
    EXPECT_EQ(Journaled("own_goal"), 1u);

    Wait(20000);
    Goal(Player("Me", 0), Player("Rival", 1));
    EXPECT_EQ(match.ownGoals, 2);
    EXPECT_EQ(match.ownGoalsSelf, 1);

    Wait(20000);
    Shot("Rival", 1);
    Wait(1200);
    Goal(Player("Rival", 1), Player("Me", 0));
    EXPECT_EQ(match.ownGoals, 2) << "a failed save is not an own goal";

    Wait(20000);
    Goal(Player("Rival", 1), Player("Rival", 1));
    EXPECT_EQ(match.ownGoals, 2) << "the scorer touched it last";

    Goal(Player("Rival", 1), nlohmann::json::object());
    EXPECT_EQ(match.ownGoals, 2) << "nobody is known to have touched it";

    Goal(Player("", 1), Player("Me", 0));
    EXPECT_EQ(match.ownGoals, 2) << "the replay repeat is not another goal";

    Shot("Rival", 1);
    Wait(4001);
    Goal(Player("Rival", 1), Player("Me", 0));
    EXPECT_EQ(match.ownGoalsSelf, 2);
}
