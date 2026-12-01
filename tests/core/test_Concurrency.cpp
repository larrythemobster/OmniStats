#include <gtest/gtest.h>
#include "core/config/Config.hpp"
#include "utils/Storage.hpp"
#include "core/state/SessionState.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/reducer/TelemetryReducer.hpp"
#include "database/DatabaseManager.hpp"
#include <thread>
#include <vector>
#include <atomic>

TEST(HistoryStoreTest, MutationPublishesSnapshotAndPreservesPreviousSnapshot) {
    stores::HistoryStore history;
    const auto before = history.GetSnapshot();

    const int result = history.Mutate([](stores::HistoryData& data) {
        data.playlists["2v2"].initialMmr = 1200;
        data.playlists["2v2"].samples = {1200.0f, 1210.0f};
        data.showLifetimeGraph = true;
        return data.playlists.at("2v2").initialMmr.value_or(0) + 10;
    });

    const auto after = history.GetSnapshot();
    EXPECT_EQ(result, 1210);
    EXPECT_EQ(after->playlists.at("2v2").initialMmr, 1200);
    ASSERT_EQ(after->playlists.at("2v2").samples.size(), 2u);
    EXPECT_FLOAT_EQ(after->playlists.at("2v2").samples.back(), 1210.0f);
    EXPECT_TRUE(after->showLifetimeGraph);
    EXPECT_GT(after->version, before->version);
    EXPECT_TRUE(before->playlists.empty());
    EXPECT_FALSE(before->showLifetimeGraph);

    history.SetShowLifetimeGraph(false);
    const auto toggled = history.GetSnapshot();
    EXPECT_FALSE(toggled->showLifetimeGraph);
    EXPECT_GT(toggled->version, after->version);
    EXPECT_TRUE(after->showLifetimeGraph);
}

TEST(ConcurrencyTest, LiveWritersPublishWhileTelemetryIsRunning) {
    LiveMatchStore store;
    store.Update([](MatchState& state) {
        state.inMatch = true;
        state.matchGuid = "active";
        state.roster["player"] = PlayerData{.primaryId = "player", .team = 1};
    });
    const auto before = store.GetSnapshot();
    std::atomic<bool> started{false};
    std::atomic<bool> stop{false};
    std::thread telemetry([&] {
        ReducerContext context;
        store.ApplyEvent(TelemetryEvents::ClockUpdatedSecondsEvent{42.0f}, context);
        started.store(true);
        while (!stop.load()) {
            store.ApplyEvent(TelemetryEvents::ClockUpdatedSecondsEvent{42.0f}, context);
        }
    });
    while (!started.load())
        std::this_thread::yield();

    store.SetLocalPrimaryId("player");
    store.UpdateRosterMmr("player", {{"2v2", 1200}}, {{"2v2", 50}});
    store.UpdatePlayerLifetimeData("previous-account", "player", 9, 9, 9, 9);
    const auto rejected = store.GetSnapshot();
    store.UpdatePlayerLifetimeData("player", "player", 1, 2, 3, 4);
    const auto published = store.GetSnapshot();
    stop.store(true);
    telemetry.join();

    EXPECT_EQ(published->myPrimaryId, "player");
    EXPECT_EQ(published->myTeam, 1);
    ASSERT_TRUE(published->roster.count("player"));
    EXPECT_FALSE(rejected->roster.at("player").hasLifetimeData);
    EXPECT_EQ(published->roster.at("player").playlists.at("2v2"), 1200);
    EXPECT_TRUE(published->roster.at("player").hasLifetimeData);
    EXPECT_EQ(published->roster.at("player").lifetimeWinsAgainst, 3);
    ASSERT_TRUE(published->preMatchMmrByGuid.count("active"));
    EXPECT_EQ(published->preMatchMmrByGuid.at("active").playlistMatches.at("2v2"), 50);
    EXPECT_TRUE(before->myPrimaryId.empty());
    EXPECT_TRUE(before->preMatchMmrByGuid.empty());
}

TEST(ConcurrencyTest, ConfigConcurrentReadWrite) {
    // Ensure data directory exists and set initial port in valid range
    Storage::InitializeEnvironment();
    Config::Update([](ConfigData& c) { c.port = 1000; });
    std::atomic<bool> running{true};

    // Writer thread
    std::thread writer([&running]() {
        int i = 0;
        while (running) {
            Config::Update([i](ConfigData& c) { c.port = 1000 + (i % 1000); });
            std::this_thread::yield();
            i++;
        }
    });

    // Reader threads
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&running]() {
            while (running) {
                ConfigData d = Config::Read();
                EXPECT_GE(d.port, 1000);
                EXPECT_LT(d.port, 2000);
                std::this_thread::yield();
            }
        });
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    running = false;

    writer.join();
    for (auto& r : readers) {
        r.join();
    }
}

TEST(ConcurrencyTest, SessionStateConcurrentRoster) {
    auto session = std::make_shared<SessionState>();
    std::atomic<bool> running{true};

    // Writer thread
    std::thread writer([&running, session]() {
        int i = 0;
        while (running) {
            std::string id = "steam|" + std::to_string(i % 10);
            session->liveMatch->Update([&](MatchState& ms) {
                ms.roster[id] = PlayerData{
                    .primaryId = id,
                    .name = "Player" + std::to_string(i % 10),
                    .team = i % 2};
            });
            std::this_thread::yield();
            i++;
        }
    });

    // Reader threads
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&running, session]() {
            while (running) {
                auto snap = session->liveMatch->GetSnapshot();
                for (const auto& [id, p] : snap->roster) {
                    EXPECT_FALSE(id.empty());
                    EXPECT_FALSE(p.name.empty());
                }
                std::this_thread::yield();
            }
        });
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    running = false;

    writer.join();
    for (auto& r : readers) {
        r.join();
    }
}

TEST(LiveMatchStoreTest, AnalyticsOnlyEventsKeepPublishedSnapshotAndPreserveEffects) {
    LiveMatchStore store;
    store.Update([](MatchState& match) {
        match.inMatch = true;
        match.matchGuid = "active";
        match.playlistId = 11;
        match.lastMatchStartMs = 50;
        match.inGoalReplay = true;
        match.roster["Steam|A"] = PlayerData{.primaryId = "Steam|A", .team = 0};
        match.hideOverlayRequested = true;
    });
    const auto before = store.GetSnapshot();
    ReducerContext context;
    context.nowMs = 1000;
    context.nowSeconds = 1.0;
    const auto paused = store.ApplyEvent(TelemetryEvents::MatchPausedEvent{"active"}, context);
    ASSERT_TRUE(paused.uiUpdate);
    EXPECT_TRUE(paused.uiUpdate->matchReset);
    EXPECT_EQ(paused.uiUpdate->lastMatchStartMs, 50);
    EXPECT_EQ(store.GetSnapshot(), before);

    context.nowMs = 2000;
    context.nowSeconds = 2.0;
    const auto unpaused = store.ApplyEvent(TelemetryEvents::MatchUnpausedEvent{"active"}, context);
    ASSERT_TRUE(unpaused.uiUpdate);
    EXPECT_FALSE(unpaused.uiUpdate->matchReset);
    store.ApplyEvent(TelemetryEvents::BoostPickupEvent{
                         .player = {.primaryId = "Steam|A", .team = 0},
                         .boostType = "BoostType_Pill",
                         .matchGuid = "active"},
                     context);
    store.ApplyEvent(TelemetryEvents::PlayerLeftEvent{"Steam|A", "Player", "active"}, context);
    store.ApplyEvent(TelemetryEvents::GoalReplayWillEndEvent{}, context);
    store.ApplyEvent(TelemetryEvents::ClockUpdatedSecondsEvent{42.0f}, context);
    EXPECT_EQ(store.GetSnapshot(), before);

    const auto analytics = store.Update([](MatchState& match) {
        EXPECT_EQ(match.currentReducerNowMs, 2000);
        EXPECT_EQ(match.pauseIntervals.size(), 1u);
        EXPECT_FALSE(match.currentPauseStartMs);
        return match.analytics.Snapshot();
    });
    EXPECT_EQ(analytics.pauses, 1);
    EXPECT_EQ(analytics.departures.size(), 1u);
    const auto* player = analytics.FindPlayer("Steam|A");
    ASSERT_NE(player, nullptr);
    ASSERT_TRUE(player->car);
    EXPECT_EQ(player->car->bigPads, 1);

    const auto prior = store.GetSnapshot();
    store.ApplyEvent(TelemetryEvents::GoalReplayEndEvent{"active"}, context);
    const auto after = store.GetSnapshot();
    EXPECT_NE(after, prior);
    EXPECT_FALSE(after->inGoalReplay);
    EXPECT_TRUE(before->inGoalReplay);
}

TEST(LiveMatchStoreTest, DepartedPlayersAreArchivedOnlyUntilTheyReturn) {
    MatchState state;
    state.inMatch = true;
    state.matchGuid = "archive";
    state.playlistId = 11;
    state.myPrimaryId = "Steam|local";
    ReducerContext ctx;
    ctx.nowMs = 1000;
    ctx.nowSeconds = 1.0;
    TelemetryEvents::UpdateStateEvent update;
    update.matchGuid = "archive";
    update.players = {
        {.primaryId = "Steam|local", .name = "Local", .team = 0, .score = 50},
        {.primaryId = "Steam|opponent", .name = "Opponent", .team = 1, .score = 100}};
    TelemetryReducer::ReduceInPlace(state, update, ctx);
    ASSERT_EQ(state.roster.size(), 2u);
    EXPECT_TRUE(state.departedRoster.empty());
    state.roster.at("Steam|opponent").playlists["2v2"] = 1200;

    update.players.pop_back();
    ctx.nowMs = 6001;
    ctx.nowSeconds = 6.001;
    TelemetryReducer::ReduceInPlace(state, update, ctx);
    EXPECT_EQ(state.roster.count("Steam|opponent"), 0u);
    ASSERT_EQ(state.departedRoster.count("Steam|opponent"), 1u);
    const auto captured = TelemetryReducer::CaptureMatch(state);
    ASSERT_EQ(captured.roster.size(), 2u);
    EXPECT_EQ(captured.roster.at("Steam|opponent").score, 100);
    EXPECT_EQ(captured.roster.at("Steam|opponent").playlists.at("2v2"), 1200);

    update.players.push_back({.primaryId = "Steam|opponent", .name = "Returned", .team = 1, .score = 200});
    ctx.nowMs = 7000;
    ctx.nowSeconds = 7.0;
    TelemetryReducer::ReduceInPlace(state, update, ctx);
    EXPECT_TRUE(state.departedRoster.empty());
    const auto returned = TelemetryReducer::CaptureMatch(state);
    ASSERT_EQ(returned.roster.size(), 2u);
    EXPECT_EQ(returned.roster.at("Steam|opponent").score, 200);
    EXPECT_EQ(returned.roster.at("Steam|opponent").name, "Returned");

    update.players.pop_back();
    ctx.nowMs = 13000;
    ctx.nowSeconds = 13.0;
    TelemetryReducer::ReduceInPlace(state, update, ctx);
    ASSERT_EQ(state.departedRoster.size(), 1u);
    state.ResetMatch("DFH Stadium");
    EXPECT_TRUE(state.departedRoster.empty());
    EXPECT_TRUE(state.roster.empty());
}

TEST(LiveMatchStoreTest, RosterMetadataRevisionIgnoresClockAndCounterUpdates) {
    LiveMatchStore store;
    store.Update([](MatchState& match) {
        match.inMatch = true;
        match.matchGuid = "metadata";
        match.playlistId = 11;
        match.myPrimaryId = "Steam|local";
    });
    ReducerContext ctx;
    ctx.nowMs = 1000;
    ctx.nowSeconds = 1.0;
    TelemetryEvents::UpdateStateEvent update;
    update.matchGuid = "metadata";
    update.players = {
        {.primaryId = "Steam|local", .name = "Local", .team = 0, .score = 50},
        {.primaryId = "Steam|other", .name = "Other", .team = 1, .score = 100}};
    store.ApplyEvent(update, ctx);
    const auto initial = store.GetSnapshot();
    store.UpdateRosterMmr("Steam|other", {{"2v2", 1200}}, {});
    const auto ranked = store.GetSnapshot();
    EXPECT_GT(ranked->rosterMetadataVersion, initial->rosterMetadataVersion);
    for (int i = 0; i < 30; ++i) {
        ctx.nowMs += 33;
        ctx.nowSeconds = ctx.nowMs / 1000.0;
        update.timeSeconds = 300.0f - i / 30.0f;
        update.players[0].score = 100 + i;
        store.ApplyEvent(update, ctx);
    }
    const auto counters = store.GetSnapshot();
    EXPECT_GT(counters->version, ranked->version);
    EXPECT_EQ(counters->rosterMetadataVersion, ranked->rosterMetadataVersion);
    EXPECT_EQ(counters->roster.at("Steam|local").score, 129);

    update.players[1].name = "Renamed";
    store.ApplyEvent(update, ctx);
    const auto renamed = store.GetSnapshot();
    EXPECT_GT(renamed->rosterMetadataVersion, counters->rosterMetadataVersion);
    update.players[1].team = 0;
    store.ApplyEvent(update, ctx);
    const auto switched = store.GetSnapshot();
    EXPECT_GT(switched->rosterMetadataVersion, renamed->rosterMetadataVersion);
    update.players.pop_back();
    ctx.nowMs += 6000;
    ctx.nowSeconds = ctx.nowMs / 1000.0;
    store.ApplyEvent(update, ctx);
    const auto pruned = store.GetSnapshot();
    EXPECT_EQ(pruned->roster.size(), 1u);
    EXPECT_GT(pruned->rosterMetadataVersion, switched->rosterMetadataVersion);
    store.ClearActiveMatchOnDisconnect();
    EXPECT_GT(store.GetSnapshot()->rosterMetadataVersion, pruned->rosterMetadataVersion);
}
