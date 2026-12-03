#include <gtest/gtest.h>
#include "network/api/StatsClient.hpp"
#include "network/mmr/MmrService.hpp"
#include "database/DatabaseManager.hpp"
#include "core/state/SessionState.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/config/Config.hpp"
#include "core/config/Constants.hpp"
#include "network/telemetry/TelemetryEvents.hpp"
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>

TEST(StatsClientTest, Lifecycle) {
    auto state = std::make_shared<SessionState>();
    auto fetcher = std::make_shared<MmrService>(state);
    auto db = std::make_shared<DatabaseManager>(state);
    ASSERT_TRUE(db->Initialize(":memory:"));

    StatsClient client(state, fetcher, db);

    EXPECT_NO_THROW(client.Start());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_NO_THROW(client.Stop());
}

TEST(TelemetryParserTest, StopInterruptsIdleConnectionAndPreventsLateStart) {
    const ConfigData backup = Config::Read();
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::socket peer(io);
    std::promise<void> accepted;
    auto ready = accepted.get_future();
    acceptor.async_accept(peer, [&](const asio::error_code&) { accepted.set_value(); });
    std::thread server([&] { io.run(); });
    Config::Update([&](ConfigData& c) {
        c.host = "127.0.0.1";
        c.port = acceptor.local_endpoint().port();
    },
                   false);

    TelemetryParser parser;
    parser.Start();
    std::promise<void> connected;
    auto connectedReady = connected.get_future();
    std::thread reader([&] {
        try {
            parser.ConnectAndRead({}, [&] { connected.set_value(); });
        } catch (const std::exception&) {
        }
    });
    EXPECT_EQ(ready.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    EXPECT_EQ(connectedReady.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    const auto start = std::chrono::steady_clock::now();
    parser.Stop();
    reader.join();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, std::chrono::seconds(1));
    RecordProperty("stop_us", std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
    io.stop();
    server.join();
    Config::Update([&](ConfigData& c) { c = backup; }, false);
    parser.Start();
    parser.Stop();
    EXPECT_NO_THROW(parser.ConnectAndRead({}));
}

TEST(TelemetryEventsTest, IntegerFieldsRejectOutOfRangeValues) {
    const auto parse = [](const std::string& number) {
        auto event = TelemetryEvents::ParseEventFromJson(
            Constants::EVT_BOOST_PICKUP, "{\"Player\":{\"Shortcut\":" + number + "}}");
        return event ? std::get<TelemetryEvents::BoostPickupEvent>(*event).player.shortcut : std::optional<int>{};
    };
    EXPECT_FALSE(parse("2147483648"));
    EXPECT_FALSE(parse("-2147483649"));
    EXPECT_FALSE(parse("1e100"));
    EXPECT_EQ(parse("2147483647"), (std::numeric_limits<int>::max)());
    EXPECT_EQ(parse("-2147483648"), (std::numeric_limits<int>::min)());
    EXPECT_EQ(parse("1.6"), 2);
}

class MockDiscordManager : public DiscordManager {
  public:
    MockDiscordManager(std::shared_ptr<SessionState> s) : DiscordManager(s) {}
    void PushPresenceUpdate(const DiscordPresenceSnapshot&) override {
        pushCount++;
        if (onPush) onPush();
    }
    std::function<void()> onPush;
    std::atomic<int> pushCount{0};
};

TEST(StatsClientTest, MatchEndNonBlockingAndDiscordPush) {
    auto state = std::make_shared<SessionState>();
    auto fetcher = std::make_shared<MmrService>(state);
    auto db = std::make_shared<DatabaseManager>(state);
    ASSERT_TRUE(db->Initialize(":memory:"));

    auto discord = std::make_shared<MockDiscordManager>(state);

    StatsClient client(state, fetcher, db);
    client.SetDiscordManager(discord);

    // Setup state
    state->liveMatch->Update([](MatchState& ms) {
        ms.myPrimaryId = "Steam|123";
        ms.myTeam = 0;
        ms.arenaName = "Stadium";
        ms.matchGuid = "test_guid";
        ms.inMatch = true;
        ms.roster["Steam|123"] = PlayerData{.primaryId = "Steam|123", .name = "Me", .team = 0, .mmr = 1000};
    });

    // Send match ended event
    std::string matchEndedJson = R"({"Event": "MatchEnded", "Data": {"MatchGuid": "test_guid", "WinnerTeamNum": 0}})";

    auto tStart = std::chrono::steady_clock::now();
    client.HandleLine(matchEndedJson);
    auto duration = std::chrono::steady_clock::now() - tStart;

    // Verify it returned extremely fast (non-blocking)
    EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count(), 50);

    // Verify discord push count is exactly 1
    EXPECT_EQ(discord->pushCount.load(), 1);

    // Stop client to drain side effects queue
    client.Stop();
}

TEST(StatsClientTest, DisconnectClearsPresenceAndStopInterruptsBackoff) {
    using namespace std::chrono_literals;
    auto state = std::make_shared<SessionState>();
    auto fetcher = std::make_shared<MmrService>(state);
    auto db = std::make_shared<DatabaseManager>(state);
    ASSERT_TRUE(db->Initialize(":memory:"));

    auto discord = std::make_shared<MockDiscordManager>(state);

    const ConfigData backup = Config::Read();
    Config::Update([](ConfigData& c) {
        c.host = "not_an_ip";
        c.reset_session_on_close = false;
    },
                   false);
    std::mutex disconnectMutex;
    std::condition_variable disconnectCv;
    discord->onPush = [&] {
        std::lock_guard lock(disconnectMutex);
        disconnectCv.notify_one();
    };

    StatsClient client(state, fetcher, db);
    client.SetDiscordManager(discord);

    // Seed active-match state that must not leak across a socket reconnect.
    state->liveMatch->Update([](MatchState& ms) {
        ms.inMatch = true;
        ms.matchGuid = "stale-disconnect-guid";
        ms.playlistId = 11;
        ms.legacyMaxPlayersSeen = 4;
        ms.legacyMaxTeamPlayersSeen = {2, 2};
        ms.roundEverStarted = true;
        ms.currentMatch.goals = 3;
        ms.roster["Steam|1"] = PlayerData{
            .primaryId = "Steam|1", .name = "Me", .team = 0};
    });

    client.Start();
    {
        std::unique_lock lock(disconnectMutex);
        EXPECT_TRUE(disconnectCv.wait_for(lock, 2s, [&] { return discord->pushCount.load() != 0; }));
        EXPECT_FALSE(disconnectCv.wait_for(lock, 50ms, [&] { return discord->pushCount.load() > 1; }));
    }
    const auto start = std::chrono::steady_clock::now();
    client.Stop();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, 500ms);
    RecordProperty("stop_us", std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
    EXPECT_EQ(discord->pushCount.load(), 1);
    auto snap = state->liveMatch->GetSnapshot();
    EXPECT_FALSE(snap->inMatch);
    EXPECT_TRUE(snap->matchGuid.empty());
    EXPECT_EQ(snap->playlistId, -1);
    EXPECT_EQ(snap->legacyMaxPlayersSeen, 0);
    EXPECT_EQ(snap->legacyMaxTeamPlayersSeen[0], 0);
    EXPECT_EQ(snap->legacyMaxTeamPlayersSeen[1], 0);
    EXPECT_FALSE(snap->roundEverStarted);
    EXPECT_EQ(snap->currentMatch.goals, 0);
    EXPECT_TRUE(snap->roster.empty());

    Config::Update([backup](ConfigData& c) { c = backup; }, false);
}

namespace {
    void SeedFinishedSession(SessionState& state) {
        state.history.Mutate([](auto& history) {
            history.SelectMmrOwner("Steam|1");
            history.playlists["2v2"].initialMmr = 1200;
            history.playlists["2v2"].samples = {1200.0f, 1210.0f, 1220.0f};
        });
        state.liveMatch->Update([](MatchState& ms) {
            ms.myPrimaryId = "Steam|1";
            ms.sessionTotals.wins = 2;
            ms.sessionGamemodes["2v2"] = {2, 0, 2};
        });
        state.history.Mutate([&](auto& history) { state.syncSessionMmrChangeLocked(history); });
    }

    bool WaitFor(const std::function<bool()>& predicate, std::chrono::milliseconds timeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (predicate()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return predicate();
    }
} // namespace

TEST(StatsClientTest, ClosingTheGameStartsANewSessionWhenResetIsEnabled) {
    ConfigData backup = Config::Read();
    Config::Update([](ConfigData& c) {
        c.host = "not_an_ip";
        c.reset_session_on_close = true;
        c.last_primary_id.clear();
        c.show_session_recap_on_close = false;
    },
                   false);

    auto state = std::make_shared<SessionState>();
    auto fetcher = std::make_shared<MmrService>(state);
    auto db = std::make_shared<DatabaseManager>(state);
    ASSERT_TRUE(db->Initialize(":memory:"));
    StatsClient client(state, fetcher, db);
    SeedFinishedSession(*state);
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(), R"(
        INSERT INTO Matches (id, timestamp, win, match_guid, gamemode)
        VALUES (1, '2026-01-01', 1, 'before-session-reset', '2v2');
        INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr)
        VALUES (1, 'Steam|1', 'Player', 0, 1100);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    auto& lifetime = db->LifetimeMmrModel();
    lifetime.Use(LifetimeMmrKey::View{"Steam|1", "2v2"});
    ASSERT_TRUE(WaitFor([&] { return lifetime.Read().state == database::ReadState::Ready; }, std::chrono::seconds(3)));

    client.Start();
    // With Rocket League running, the reset waits for the fifth disconnect.
    const bool reset = WaitFor([&] { return state->liveMatch->GetSnapshot()->sessionGeneration != 0; },
                               std::chrono::seconds(25));
    client.Stop();
    Config::Update([backup](ConfigData& c) { c = backup; }, false);

    ASSERT_TRUE(reset);
    auto snap = state->liveMatch->GetSnapshot();
    EXPECT_EQ(snap->sessionGeneration, 1u);
    EXPECT_EQ(snap->sessionTotals.wins, 0);
    EXPECT_TRUE(snap->sessionTotals.mmrChangeByPlaylist.empty());
    const auto history = state->history.GetSnapshot();
    EXPECT_TRUE(history->playlists.empty());
    ASSERT_TRUE(lifetime.Read().value);
    EXPECT_EQ(lifetime.Read().value->ratings, std::vector<float>{1100.0f});
    ASSERT_TRUE(snap->lastSessionRecap.valid);
    EXPECT_EQ(snap->lastSessionRecap.totals.wins, 2);
    EXPECT_EQ(snap->lastSessionRecap.totals.mmrChangeByPlaylist.at("2v2"), 20);
}

TEST(StatsClientTest, ClosingTheGameKeepsTheSessionWhenResetIsDisabled) {
    ConfigData backup = Config::Read();
    Config::Update([](ConfigData& c) {
        c.host = "not_an_ip";
        c.reset_session_on_close = false;
        c.last_primary_id.clear();
    },
                   false);

    auto state = std::make_shared<SessionState>();
    auto fetcher = std::make_shared<MmrService>(state);
    auto db = std::make_shared<DatabaseManager>(state);
    ASSERT_TRUE(db->Initialize(":memory:"));
    auto discord = std::make_shared<MockDiscordManager>(state);
    StatsClient client(state, fetcher, db);
    client.SetDiscordManager(discord);
    SeedFinishedSession(*state);

    client.Start();
    const bool disconnected = WaitFor([&] { return discord->pushCount.load() > 0; },
                                      std::chrono::seconds(5));
    client.Stop();
    Config::Update([backup](ConfigData& c) { c = backup; }, false);

    ASSERT_TRUE(disconnected);
    auto snap = state->liveMatch->GetSnapshot();
    EXPECT_EQ(snap->sessionGeneration, 0u);
    EXPECT_EQ(snap->sessionTotals.wins, 2);
    EXPECT_EQ(snap->sessionTotals.mmrChangeByPlaylist.at("2v2"), 20);
    const auto history = state->history.GetSnapshot();
    EXPECT_EQ(history->playlists.at("2v2").samples, (std::vector<float>{1200.0f, 1210.0f, 1220.0f}));
    EXPECT_EQ(history->playlists.at("2v2").initialMmr, 1200);
    EXPECT_FALSE(snap->lastSessionRecap.valid);
}

TEST(StatsClientTest, FirstEventUsesSavedReducerSettingsWithoutConfigChange) {
    const ConfigData backup = Config::Read();
    Config::Update([](ConfigData& c) {
        c.last_primary_id.clear();
        c.auto_switch_mmr_category = false;
        c.graph_follow_current_playlist = false;
        c.graph_mmr_category = "1v1";
        c.rank_progress_follow_current_playlist = false;
        c.rank_progress_mmr_category = "3v3";
    },
                   false);
    {
        auto state = std::make_shared<SessionState>();
        StatsClient client(state, nullptr, nullptr);
        const uint64_t revision = Config::Revision();
        TelemetryEvents::UpdateStateEvent event;
        event.matchGuid = "startup-config";
        event.playlistId = 11;
        event.arena = "Stadium_P";
        client.HandleEvent(event);
        EXPECT_EQ(Config::Revision(), revision);
        EXPECT_EQ(state->ui.rosterMmrCategory.load(), MmrCategory::Best);
        EXPECT_EQ(state->ui.graphMmrCategory.load(), MmrCategory::OneVOne);
        EXPECT_EQ(state->ui.rankProgressMmrCategory.load(), MmrCategory::ThreeVThree);

        Config::Update([](ConfigData& c) {
            c.graph_mmr_category = "3v3";
            c.rank_progress_mmr_category = "1v1";
        },
                       false);
        client.HandleEvent(event);
        EXPECT_EQ(state->ui.graphMmrCategory.load(), MmrCategory::ThreeVThree);
        EXPECT_EQ(state->ui.rankProgressMmrCategory.load(), MmrCategory::OneVOne);
    }
    Config::Update([&](ConfigData& c) { c = backup; }, false);
}
