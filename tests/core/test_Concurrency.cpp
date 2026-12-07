#include <gtest/gtest.h>
#include "../LiveMatchStoreTestAccess.hpp"
#include "core/config/Config.hpp"
#include "utils/Storage.hpp"
#include "core/state/SessionState.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/session/SessionCore.hpp"
#include "core/reducer/TelemetryReducer.hpp"
#include "database/DatabaseManager.hpp"
#include <thread>
#include <vector>
#include <atomic>

TEST(LiveMatchStoreTest, SessionMmrSnapshotKeepsItsSeriesAndTotalsAcrossIdentityChanges) {
    SessionState state("player");
    SessionCore core(state);
    const auto before = state.liveMatch->GetSnapshot();
    auto profile = [](int mmr) {
        NormalizedProfileResult result;
        result.playlistMMRs["2v2"] = mmr;
        return ProfileResult{MMRRequest{.primaryId = "player"}, std::move(result)};
    };
    core.Process({profile(1200), SessionTimestamp::Now()});
    const auto seeded = state.liveMatch->GetSnapshot()->sessionGraph;
    core.Process({profile(1210), SessionTimestamp::Now()});
    const auto previous = state.liveMatch->GetSnapshot();
    core.Process({TelemetryEvents::MatchCreatedEvent{"graph-independent-match"}, SessionTimestamp::Now()});
    EXPECT_EQ(state.liveMatch->GetSnapshot()->sessionGraph, seeded);
    core.Process({SelectIdentity{"other"}, SessionTimestamp::Now()});
    const auto current = state.liveMatch->GetSnapshot();
    EXPECT_TRUE(before->sessionGraph->accounts.empty());
    EXPECT_EQ(previous->myPrimaryId, "player");
    EXPECT_EQ(previous->sessionGraph->mmrOwnerPrimaryId, "player");
    EXPECT_EQ(previous->sessionGraph, seeded);
    const auto* original = seeded->FindPlaylist("2v2");
    ASSERT_NE(original, nullptr);
    ASSERT_EQ(original->raw.size(), 1u);
    EXPECT_EQ(original->raw.front().mmr, 1200);
    EXPECT_EQ(previous->roster.at("player").playlists.at("2v2"), 1210);
    ASSERT_TRUE(previous->sessionTotals.rating);
    EXPECT_EQ(previous->sessionTotals.rating->ranked.status, SessionRating::Status::NoRatedMatches);
    EXPECT_EQ(current->myPrimaryId, "other");
    EXPECT_EQ(current->sessionGraph->mmrOwnerPrimaryId, "other");
    EXPECT_EQ(current->sessionGraph->Owner(), nullptr);
    ASSERT_NE(current->sessionGraph->FindAccount("player"), nullptr);
    EXPECT_EQ(current->sessionGraph->FindAccount("player")->FindPlaylist("2v2"), original);
    EXPECT_TRUE(current->sessionTotals.mmrChangeByPlaylist.empty());
}

TEST(LiveMatchStoreTest, EncountersRequireTheRequestMatchAndAccount) {
    SessionState state("player");
    SessionCore core(state);
    LiveMatchStoreTestAccess::Update(*state.liveMatch, [](MatchState& match) {
        match.activeMatchGeneration = 2;
        match.roster["opponent"] = PlayerData{.primaryId = "opponent", .team = 1};
    });
    const auto before = state.liveMatch->GetSnapshot();
    PersonRecord record;
    record.winsAgainst = 3;
    core.Process({EncounterRecord{"old", "opponent", record, 2}, SessionTimestamp::Now()});
    core.Process({EncounterRecord{"player", "opponent", record, 1}, SessionTimestamp::Now()});
    EXPECT_EQ(state.liveMatch->GetSnapshot(), before);
    core.Process({EncounterRecord{"player", "opponent", record, 2}, SessionTimestamp::Now()});
    EXPECT_FALSE(before->roster.at("opponent").hasLifetimeData);
    const auto after = state.liveMatch->GetSnapshot();
    EXPECT_TRUE(after->roster.at("opponent").hasLifetimeData);
    EXPECT_EQ(after->roster.at("opponent").lifetimeWinsAgainst, 3);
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
            LiveMatchStoreTestAccess::Update(*session->liveMatch, [&](MatchState& ms) {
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

TEST(LiveMatchStoreTest, AnalyticsOnlyEventsKeepPublishedSnapshotAndOverlaySequence) {
    LiveMatchStore store;
    LiveMatchStoreTestAccess::Update(store, [](MatchState& match) {
        match.inMatch = true;
        match.matchGuid = "active";
        match.playlistId = 11;
        match.lastMatchStartMs = 50;
        match.inGoalReplay = true;
        match.roster["Steam|A"] = PlayerData{.primaryId = "Steam|A", .team = 0};
        match.hideOverlaySequence = 1;
    });
    const auto before = store.GetSnapshot();
    ReducerContext context;
    context.nowMs = 1000;
    context.nowSeconds = 1.0;
    LiveMatchStoreTestAccess::ApplyEvent(store, TelemetryEvents::MatchPausedEvent{"active"}, context);
    EXPECT_EQ(store.GetSnapshot(), before);

    context.nowMs = 2000;
    context.nowSeconds = 2.0;
    LiveMatchStoreTestAccess::ApplyEvent(store, TelemetryEvents::MatchUnpausedEvent{"active"}, context);
    LiveMatchStoreTestAccess::ApplyEvent(store, TelemetryEvents::BoostPickupEvent{.player = {.primaryId = "Steam|A", .team = 0}, .boostType = "BoostType_Pill", .matchGuid = "active"},
                                         context);
    LiveMatchStoreTestAccess::ApplyEvent(store, TelemetryEvents::PlayerLeftEvent{"Steam|A", "Player", "active"}, context);
    LiveMatchStoreTestAccess::ApplyEvent(store, TelemetryEvents::GoalReplayWillEndEvent{}, context);
    LiveMatchStoreTestAccess::ApplyEvent(store, TelemetryEvents::ClockUpdatedSecondsEvent{42.0f}, context);
    EXPECT_EQ(store.GetSnapshot(), before);

    const auto analytics = LiveMatchStoreTestAccess::Update(store, [](MatchState& match) {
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
    LiveMatchStoreTestAccess::ApplyEvent(store, TelemetryEvents::GoalReplayEndEvent{"active"}, context);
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
    LiveMatchStoreTestAccess::Update(store, [](MatchState& match) {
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
    LiveMatchStoreTestAccess::ApplyEvent(store, update, ctx);
    const auto initial = store.GetSnapshot();
    LiveMatchStoreTestAccess::Update(store, [](MatchState& match) { match.roster.at("Steam|other").playlists["2v2"] = 1200; });
    const auto ranked = store.GetSnapshot();
    EXPECT_GT(ranked->rosterMetadataVersion, initial->rosterMetadataVersion);
    for (int i = 0; i < 30; ++i) {
        ctx.nowMs += 33;
        ctx.nowSeconds = ctx.nowMs / 1000.0;
        update.timeSeconds = 300.0f - i / 30.0f;
        update.players[0].score = 100 + i;
        LiveMatchStoreTestAccess::ApplyEvent(store, update, ctx);
    }
    const auto counters = store.GetSnapshot();
    EXPECT_GT(counters->version, ranked->version);
    EXPECT_EQ(counters->rosterMetadataVersion, ranked->rosterMetadataVersion);
    EXPECT_EQ(counters->roster.at("Steam|local").score, 129);

    update.players[1].name = "Renamed";
    LiveMatchStoreTestAccess::ApplyEvent(store, update, ctx);
    const auto renamed = store.GetSnapshot();
    EXPECT_GT(renamed->rosterMetadataVersion, counters->rosterMetadataVersion);
    update.players[1].team = 0;
    LiveMatchStoreTestAccess::ApplyEvent(store, update, ctx);
    const auto switched = store.GetSnapshot();
    EXPECT_GT(switched->rosterMetadataVersion, renamed->rosterMetadataVersion);
    update.players.pop_back();
    ctx.nowMs += 6000;
    ctx.nowSeconds = ctx.nowMs / 1000.0;
    LiveMatchStoreTestAccess::ApplyEvent(store, update, ctx);
    const auto pruned = store.GetSnapshot();
    EXPECT_EQ(pruned->roster.size(), 1u);
    EXPECT_GT(pruned->rosterMetadataVersion, switched->rosterMetadataVersion);
    LiveMatchStoreTestAccess::Update(store, [](MatchState& match) { match.ClearActiveMatchOnDisconnect(); });
    EXPECT_GT(store.GetSnapshot()->rosterMetadataVersion, pruned->rosterMetadataVersion);
}
